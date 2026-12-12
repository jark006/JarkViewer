"""JPEG 质量 GUI 回归：编辑另存/覆盖、批量转换/缩放、PNG 保真与最小窗口。

python -I tools/test_jpeg_quality.py --exe x64/Release/JarkViewer.exe --out <TEMP报告目录>
使用独立 exe、设置和合成图片；真实输入前核对前台，结束恢复鼠标与原前台。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
from io import BytesIO
import json
from pathlib import Path
import sys
import tempfile
import time
import traceback

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import capture_client, close_modal_window, require_foreground, wait_modal_window
from test_gpu_rendering import Session, focus_window, resize, user


def press(hwnd, code, ctrl=False, alt=False):
    require_foreground(hwnd)
    modifiers = ([0x11] if ctrl else []) + ([0x12] if alt else [])
    try:
        for modifier in modifiers:
            user.keybd_event(modifier, 0, 0, 0)
        user.keybd_event(code, 0, 0, 0)
        time.sleep(0.04)
        user.keybd_event(code, 0, 2, 0)
    finally:
        for modifier in reversed(modifiers):
            user.keybd_event(modifier, 0, 2, 0)
    time.sleep(0.12)


def type_text(hwnd, text):
    # WM_CHAR 只投给已聚焦的测试控件，不改系统剪贴板。
    for char in text:
        require_foreground(hwnd)
        user.PostMessageW(hwnd, 0x0102, ord(char), 0)
    time.sleep(0.15)


def click(hwnd, x, y, ctrl=False):
    require_foreground(hwnd)
    point = wt.POINT(round(x), round(y))
    user.ClientToScreen(hwnd, ct.byref(point))
    user.SetCursorPos(point.x, point.y)
    if ctrl:
        user.keybd_event(0x11, 0, 0, 0)
    try:
        time.sleep(0.12)
        require_foreground(hwnd)
        user.mouse_event(2, 0, 0, 0, 0)
        time.sleep(0.06)
        user.mouse_event(4, 0, 0, 0, 0)
    finally:
        if ctrl:
            user.keybd_event(0x11, 0, 2, 0)
    time.sleep(0.15)


def wait_for(predicate, message, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.05)
    raise RuntimeError(message)


def quality_slider(hwnd, directory, name, sidebar=False):
    pixels = capture_client(hwnd, directory / f"{name}.png")
    scale = user.GetDpiForWindow(hwnd) / 96
    left = round(pixels.shape[1] - 250 * scale) if sidebar else round(16 * scale)
    right = pixels.shape[1] - round(18 * scale) if sidebar else round(220 * scale)
    area = pixels[:, left:right].astype(np.int16)
    blue = (area[:, :, 2] > area[:, :, 0] + 30) & (area[:, :, 1] > area[:, :, 0] + 10)
    rows = np.flatnonzero(blue.sum(axis=1) > 5 * scale)
    if not len(rows):
        raise RuntimeError(f"quality slider not found: {name}")
    groups = np.split(rows, np.flatnonzero(np.diff(rows) > 1) + 1)
    group = groups[-1]
    if np.mean(group) < pixels.shape[0] / 2:
        raise RuntimeError(f"quality control is not visible: {name}")
    return (left + right) / 2, float(np.mean(group)), scale


def set_quality(hwnd, location, quality):
    x, y, _ = location
    click(hwnd, x, y, ctrl=True)
    press(hwnd, ord("A"), ctrl=True)
    type_text(hwnd, str(quality))
    press(hwnd, 0x0D)


def save_as(session, editor, path, png=False):
    press(editor, ord("S"), ctrl=True)
    dialog = wait_for(lambda: user.GetForegroundWindow() if user.GetForegroundWindow() != editor else None,
                      "save dialog missing")
    process = wt.DWORD()
    user.GetWindowThreadProcessId(dialog, ct.byref(process))
    owner = user.GetWindow(dialog, 4)
    owner_process = wt.DWORD()
    if owner:
        user.GetWindowThreadProcessId(owner, ct.byref(owner_process))
    if process.value != session.proc.pid or user.IsWindowEnabled(editor):
        title = ct.create_unicode_buffer(256)
        class_name = ct.create_unicode_buffer(128)
        user.GetWindowTextW(dialog, title, len(title))
        user.GetClassNameW(dialog, class_name, len(class_name))
        # RustyFiles may host the system save dialog in its own process. Its modal
        # window remains valid when it is owned by and disables this editor.
        if owner != editor or owner_process.value != session.proc.pid or user.IsWindowEnabled(editor):
            raise RuntimeError(
                f"save dialog ownership mismatch: dialog_pid={process.value}, expected={session.proc.pid}, "
                f"owner_pid={owner_process.value}, owner_hwnd={int(owner or 0)}, "
                f"editor_enabled={bool(user.IsWindowEnabled(editor))}, "
                f"title={title.value!r}, class={class_name.value!r}"
            )
    time.sleep(0.5)  # Win32 common dialog 建窗后仍会延迟创建文件名控件。
    # Windows 中英文保存对话框均以 Alt+N 聚焦文件名，避免混淆地址栏/搜索框。
    press(dialog, ord("N"), alt=True)
    class GuiThreadInfo(ct.Structure):
        _fields_ = [("size", wt.DWORD), ("flags", wt.DWORD), ("active", wt.HWND),
                    ("focus", wt.HWND), ("capture", wt.HWND), ("menu", wt.HWND),
                    ("move", wt.HWND), ("caret", wt.HWND), ("caret_rect", wt.RECT)]

    info = GuiThreadInfo(size=ct.sizeof(GuiThreadInfo))
    if not user.GetGUIThreadInfo(0, ct.byref(info)) or not info.focus:
        raise RuntimeError("save filename focus missing")
    edit = info.focus
    require_foreground(dialog)
    filename = ct.create_unicode_buffer(str(path))
    if process.value == session.proc.pid:
        user.SendMessageW(edit, 0x000C, 0, ct.addressof(filename))
    else:
        # RustyFiles hosts the modal save window outside the app. Its custom
        # filename field does not implement the native EDIT WM_SETTEXT contract.
        press(dialog, ord("A"), ctrl=True)
        for char in str(path):
            require_foreground(dialog)
            user.PostMessageW(edit, 0x0102, ord(char), 0)
            time.sleep(0.005)
    if png:
        rect = wt.RECT()
        user.GetClientRect(dialog, ct.byref(rect))
        scale = user.GetDpiForWindow(dialog) / 96
        if process.value == session.proc.pid:
            click(dialog, rect.right - 20 * scale, rect.bottom - 118 * scale)
            press(dialog, 0x24)  # JPG
            press(dialog, 0x28)  # PNG
            press(dialog, 0x0D)
        else:
            # RustyFiles uses a custom bottom-row type selector instead of the
            # standard common-dialog control placement.
            click(dialog, rect.right * 0.43, rect.bottom * 0.92)
            selector = user.GetForegroundWindow()
            selector_process = wt.DWORD()
            user.GetWindowThreadProcessId(selector, ct.byref(selector_process))
            if selector_process.value != process.value:
                raise RuntimeError("RustyFiles file-type selector is not owned by its save window")
            press(selector, 0x24)  # JPG
            press(selector, 0x28)  # PNG
            press(selector, 0x0D)
    capture_client(dialog, session.directory / (path.stem + "-dialog.png"))
    if png and process.value != session.proc.pid:
        rect = wt.RECT()
        user.GetClientRect(dialog, ct.byref(rect))
        click(dialog, rect.right * 0.715, rect.bottom * 0.92)  # RustyFiles 保存按钮
    else:
        press(dialog, 0x0D)
    wait_for(lambda: path.exists() and user.GetForegroundWindow() == editor, f"save failed: {path}")


def jpeg_details(path):
    with Image.open(path) as image:
        image.load()
        return dict(size=path.stat().st_size, dimensions=image.size, tables=image.quantization)


def expected_tables(quality):
    encoded = BytesIO()
    Image.new("RGB", (16, 16)).save(encoded, format="JPEG", quality=quality)
    encoded.seek(0)
    with Image.open(encoded) as image:
        return image.quantization


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--batch-only", action="store_true", help="只重跑批处理界面验证")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-jpeg-quality-"))
    root.mkdir(parents=True, exist_ok=True)
    print(f"Artifacts: {root}", flush=True)
    user.SendMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
    user.SendMessageW.restype = wt.LPARAM
    checks = []

    def check(ok, name, **details):
        checks.append(dict(ok=bool(ok), name=name, **details))
        print(f"{'PASS' if ok else 'FAIL'} {name}", flush=True)
        if not ok:
            raise AssertionError(name)

    def open_tool(session, code):
        owner = session.hwnd
        if user.GetForegroundWindow() != owner and not focus_window(owner):
            raise RuntimeError("cannot reacquire the isolated viewer before opening the editor")
        press(owner, ord(code), ctrl=True)
        child = wait_modal_window(session.proc.pid, owner)
        session.hwnd = child
        time.sleep(0.3)
        return owner, child

    # 既含渐变又含细节，低质量与高质量的体积差异不依赖真实用户语料。
    inputs = root / "inputs"
    inputs.mkdir()
    rng = np.random.default_rng(73)
    pixels = rng.integers(0, 128, (384, 512, 3), dtype=np.uint8)
    pixels += np.arange(512, dtype=np.uint16)[None, :, None].astype(np.uint8) // 2
    image = Image.fromarray(pixels)
    source = inputs / "source.png"
    image.save(source)
    original = hashlib.sha256(source.read_bytes()).hexdigest()
    error = None
    try:
        if not args.batch_only:
            test_editor(args.exe.resolve(), source, root, pixels, image, inputs, check, open_tool)

        with Session(args.exe.resolve(), source, root, "batch", no_ui=False) as session:
            owner, batch = open_tool(session, "B")
            scale = user.GetDpiForWindow(batch) / 96
            capture_client(batch, session.directory / "batch-default.png")
            click(batch, 100 * scale, 327 * scale)
            press(batch, 0x24)
            press(batch, 0x28)
            press(batch, 0x0D)
            location = quality_slider(batch, session.directory, "batch-jpeg")
            set_quality(batch, location, 45)
            capture_client(batch, session.directory / "batch-quality.png")
            resize(batch, round(640 * scale), round(460 * scale))
            time.sleep(0.3)
            rect = wt.RECT()
            user.GetClientRect(batch, ct.byref(rect))
            point = wt.POINT(round(400 * scale), rect.bottom - round(35 * scale))
            user.ClientToScreen(batch, ct.byref(point))
            require_foreground(batch)
            user.SetCursorPos(point.x, point.y)
            user.mouse_event(0x0800, 0, 0, ct.c_uint32(-1200).value, 0)
            time.sleep(0.3)
            location = quality_slider(batch, session.directory, "batch-minimum")
            set_quality(batch, location, 45)
            # 输出到输入同目录、扩展名不同；只包含本次生成的合成图片。
            click(batch, 80 * scale, location[1] + 117 * scale)
            result = inputs / "source.jpg"
            wait_for(result.exists, "batch JPEG output missing")
            check(jpeg_details(result)["tables"] == expected_tables(45), "批处理最小窗口可调整 JPEG 质量并执行转换")
            close_modal_window(batch, owner)
            session.hwnd = owner

        scale_inputs = root / "scale-inputs"
        scale_inputs.mkdir()
        scaled = scale_inputs / "resize.jpg"
        image.save(scaled, quality=95)
        with Session(args.exe.resolve(), scaled, root, "batch-scale", no_ui=False) as session:
            owner, batch = open_tool(session, "B")
            scale = user.GetDpiForWindow(batch) / 96
            click(batch, 150 * scale, 283 * scale)
            time.sleep(0.4)
            location = quality_slider(batch, session.directory, "batch-scale-quality")
            set_quality(batch, location, 55)
            click(batch, 28 * scale, location[1] + 36 * scale)  # 覆盖生成的 JPEG 副本
            click(batch, 80 * scale, location[1] + 117 * scale)
            wait_for(lambda: jpeg_details(scaled)["tables"] == expected_tables(55), "batch scale quality missing")
            check(jpeg_details(scaled)["dimensions"] == (1920, 1440), "批量缩放 JPEG 同时应用尺寸与质量")
            close_modal_window(batch, owner)
            session.hwnd = owner

        webp_inputs = root / "webp-inputs"
        webp_inputs.mkdir()
        webp_source = webp_inputs / "source.png"
        image.save(webp_source)
        with Session(args.exe.resolve(), webp_source, root, "batch-webp", no_ui=False) as session:
            owner, batch = open_tool(session, "B")
            scale = user.GetDpiForWindow(batch) / 96
            click(batch, 100 * scale, 327 * scale)
            press(batch, 0x24)
            press(batch, 0x28)
            press(batch, 0x28)
            press(batch, 0x0D)
            location = quality_slider(batch, session.directory, "batch-webp")
            sizes = {}
            for quality in (20, 90):
                set_quality(batch, location, quality)
                click(batch, 80 * scale, location[1] + 117 * scale)
                result = webp_inputs / "source.webp"
                wait_for(result.exists, "batch WebP output missing")
                with Image.open(result) as decoded:
                    decoded.load()
                    check(decoded.size == image.size, f"批量 WebP 质量 {quality} 输出可解码")
                sizes[quality] = result.stat().st_size
                result.rename(webp_inputs / f"quality-{quality}.webp")
            check(sizes[20] < sizes[90], "批量 WebP 较低质量生成较小文件", sizes=sizes)
            close_modal_window(batch, owner)
            session.hwnd = owner

        check(hashlib.sha256(source.read_bytes()).hexdigest() == original, "输入 PNG 字节保持不变")
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"
        print(error, flush=True)
        traceback.print_exc()
    finally:
        report = dict(checks=checks, error=error, exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest())
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 1 if error or any(not item["ok"] for item in checks) else 0


def test_editor(exe, source, root, pixels, image, inputs, check, open_tool):
    with Session(exe, source, root, "editor", no_ui=False) as session:
        owner, editor = open_tool(session, "E")
        location = quality_slider(editor, session.directory, "editor-default", sidebar=True)
        outputs = {}
        for quality in (35, 90, 0, 150):
            set_quality(editor, location, quality)
            path = session.directory / f"quality-{quality}.jpg"
            save_as(session, editor, path)
            details = jpeg_details(path)
            selected = max(1, min(100, quality))
            check(details["tables"] == expected_tables(selected), f"编辑另存 JPEG 质量 {quality} → {selected}",
                  bytes=details["size"])
            outputs[selected] = details
        check(outputs[35]["size"] < outputs[90]["size"], "较低 JPEG 质量生成较小文件")
        png = session.directory / "lossless.png"
        save_as(session, editor, png, png=True)
        with Image.open(png) as decoded:
            check(np.array_equal(np.asarray(decoded.convert("RGB")), pixels), "JPEG 质量不改变 PNG 输出像素")
        resize(editor, round(840 * location[2]), round(520 * location[2]))
        time.sleep(0.3)
        # 最小高度时侧栏可滚动，滚到输出区核对质量输入仍可操作。
        rect = wt.RECT()
        user.GetClientRect(editor, ct.byref(rect))
        point = wt.POINT(round(rect.right - 100 * location[2]), round(rect.bottom - 80 * location[2]))
        user.ClientToScreen(editor, ct.byref(point))
        user.SetCursorPos(point.x, point.y)
        require_foreground(editor)
        minimum = None
        last_error = None
        # Touchpad/system settings may reverse wheel direction. Try both ways
        # to bring the bottom output controls into the visible sidebar region.
        for delta in (-1200, 1200):
            require_foreground(editor)
            user.mouse_event(0x0800, 0, 0, ct.c_uint32(delta).value, 0)
            time.sleep(0.3)
            try:
                minimum = quality_slider(editor, session.directory, "editor-minimum", sidebar=True)
                break
            except RuntimeError as exc:
                last_error = exc
        if minimum is None:
            # A scrollbar page click is independent of the system's natural-wheel direction.
            rect = wt.RECT()
            user.GetClientRect(editor, ct.byref(rect))
            click(editor, rect.right - 18 * location[2], rect.bottom - 35 * location[2])
            try:
                minimum = quality_slider(editor, session.directory, "editor-minimum", sidebar=True)
            except RuntimeError as exc:
                last_error = exc
        if minimum is None:
            raise last_error
        set_quality(editor, minimum, 60)
        minimum_file = session.directory / "minimum.jpg"
        save_as(session, editor, minimum_file)
        check(jpeg_details(minimum_file)["tables"] == expected_tables(60), "编辑器最小窗口可调整质量并保存")
        close_modal_window(editor, owner)
        session.hwnd = owner

    # 覆盖只针对生成的副本，确认与另存为使用同一质量参数。
    overwrite = inputs / "overwrite.jpg"
    image.save(overwrite, quality=95)
    with Session(exe, overwrite, root, "overwrite", no_ui=False) as session:
        owner, editor = open_tool(session, "E")
        location = quality_slider(editor, session.directory, "overwrite-default", sidebar=True)
        set_quality(editor, location, 40)
        click(editor, location[0], location[1] + 108 * location[2])
        confirm = wait_for(lambda: user.GetForegroundWindow() if user.GetForegroundWindow() != editor else None,
                           "overwrite confirmation missing")
        capture_client(confirm, session.directory / "overwrite-confirm.png")
        process = wt.DWORD()
        user.GetWindowThreadProcessId(confirm, ct.byref(process))
        dialog_owner = user.GetWindow(confirm, 4)
        class_name = ct.create_unicode_buffer(128)
        user.GetClassNameW(confirm, class_name, len(class_name))
        if process.value != session.proc.pid or dialog_owner not in (editor, owner):
            raise RuntimeError(
                f"overwrite confirmation ownership mismatch: dialog_pid={process.value}, expected={session.proc.pid}, "
                f"owner_hwnd={int(dialog_owner or 0)}, editor_hwnd={int(editor)}, main_hwnd={int(owner)}, "
                f"editor_enabled={bool(user.IsWindowEnabled(editor))}, "
                f"class={class_name.value!r}"
            )
        require_foreground(confirm)
        if class_name.value == "ImGui Platform":
            rect = wt.RECT()
            user.GetClientRect(confirm, ct.byref(rect))
            click(confirm, rect.right * 0.5, rect.bottom * 0.70)  # 第一个按钮“是”，只确认生成副本。
        else:
            if user.IsWindowEnabled(editor):
                raise RuntimeError("native overwrite dialog did not disable its editor owner")
            user.SendMessageW(confirm, 0x0111, 6, 0)  # IDYES，仅确认生成的图片副本。
        wait_for(lambda: user.GetForegroundWindow() in (editor, owner), "overwrite confirmation did not close")
        if user.GetForegroundWindow() != editor and not focus_window(editor):
            raise RuntimeError("cannot restore the editor after overwrite confirmation")
        wait_for(lambda: jpeg_details(overwrite)["tables"] == expected_tables(40), "overwrite bytes not ready")
        check(jpeg_details(overwrite)["tables"] == expected_tables(40), "覆盖原文件使用所选 JPEG 质量")
        close_modal_window(editor, owner)
        session.hwnd = owner



if __name__ == "__main__":
    raise SystemExit(main())
