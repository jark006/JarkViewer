"""查看器旋转应用到文件的 GUI 回归。

python -I tools/test_rotation_save.py --exe x64/Release/JarkViewer.exe --out <TEMP新目录>
只在 TEMP 生成 JPEG 和隔离程序副本；验证切图/关闭时的应用、放弃与取消，以及重开方向。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import time

from PIL import Image, ImageDraw

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import require_foreground, wait_modal_window
from test_gpu_rendering import Session, focus_window, title, user
from test_viewer_shortcuts import press


IDYES, IDNO, IDCANCEL = 6, 7, 2
WM_CLOSE, WM_COMMAND = 0x0010, 0x0111
user.IsWindow.argtypes = [wt.HWND]
user.IsWindow.restype = wt.BOOL


def image_hash(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def exif_orientation(path):
    with Image.open(path) as image:
        return image.getexif().get(274, 1)


def wait_for(predicate, description, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise RuntimeError(f"timeout waiting for {description}")


def make_corpus(root):
    root.mkdir()
    for index, color in ((1, (30, 80, 140)), (2, (100, 45, 130))):
        image = Image.new("RGB", (600, 400), color)
        draw = ImageDraw.Draw(image)
        draw.rectangle((20, 20, 160, 110), fill=(250, 20, 30))
        draw.rectangle((440, 275, 580, 375), fill=(20, 240, 35))
        image.save(root / f"0{index}.jpg", quality=92)


def wait_title(hwnd, filename, index, count=2):
    wait_for(lambda: filename in title(hwnd) and f"[{index}/{count}]" in title(hwnd),
             f"{filename} [{index}/{count}], actual title={title(hwnd)}")


def click_dialog_button(dialog, index, count):
    require_foreground(dialog)
    rect, point = wt.RECT(), wt.POINT()
    if not user.GetClientRect(dialog, ct.byref(rect)):
        raise RuntimeError("cannot read dialog client area")
    user.ClientToScreen(dialog, ct.byref(point))
    scale = user.GetDpiForWindow(dialog) / 96
    width = 100 * scale
    gap = 10 * scale
    padding = 14 * scale
    row_width = count * width + max(0, count - 1) * gap
    x = point.x + round(rect.right - padding - row_width + index * (width + gap) + width / 2)
    y = point.y + rect.bottom - round(26 * scale)
    user.SetCursorPos(x, y)
    time.sleep(0.1)
    user.mouse_event(2, 0, 0, 0, 0)
    time.sleep(0.06)
    user.mouse_event(4, 0, 0, 0, 0)
    time.sleep(0.3)


def process_windows(pid):
    found = []
    callback_type = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    @callback_type
    def visit(hwnd, _):
        process = wt.DWORD()
        user.GetWindowThreadProcessId(hwnd, ct.byref(process))
        if process.value == pid:
            text = ct.create_unicode_buffer(512)
            user.GetWindowTextW(hwnd, text, len(text))
            found.append(dict(hwnd=int(hwnd), owner=int(user.GetWindow(hwnd, 4) or 0),
                              visible=bool(user.IsWindowVisible(hwnd)), enabled=bool(user.IsWindowEnabled(hwnd)),
                              title=text.value))
        return True

    user.EnumWindows(visit, 0)
    return found


def answer_prompt(process, owner, button):
    dialog = wait_modal_window(process.pid, owner)
    client = wt.RECT()
    if not user.GetClientRect(dialog, ct.byref(client)):
        raise RuntimeError("cannot measure themed prompt")
    if client.right >= 700 or client.bottom >= 300:
        raise AssertionError(f"themed prompt is not compact: {client.right}x{client.bottom}")
    style = user.GetWindowLongW(dialog, -16) & 0xffffffff
    if style & (0x00040000 | 0x00010000):
        raise AssertionError(f"themed prompt still has native resize/maximize styles: 0x{style:08X}")
    click_dialog_button(dialog, {IDYES: 0, IDNO: 1, IDCANCEL: 2}[button], 3)
    if button == IDCANCEL:
        wait_for(lambda: user.IsWindowEnabled(owner) and process.poll() is None,
                 "cancel restores viewer")
        require_foreground(owner)
    else:
        wait_for(lambda: not user.IsWindowVisible(dialog), "rotation prompt closes")
    return dialog


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--external-only", action="store_true", help="only run the external-change error case")
    parser.add_argument("--ui-mode", type=int, choices=(1, 2), default=2, help="1=light, 2=dark")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-rotation-save-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print(f"Artifacts: {root}", flush=True)
    checks = []

    def check(ok, name, **details):
        checks.append(dict(ok=bool(ok), name=name, **details))
        (root / "report.json").write_text(json.dumps(checks, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"{'PASS' if ok else 'FAIL'} {name}: {details}", flush=True)
        if not ok:
            raise AssertionError(name)

    try:
        for driver in (() if args.external_only else ("hardware", "warp")):
            corpus = root / f"inputs-{driver}"
            make_corpus(corpus)
            one, two = corpus / "01.jpg", corpus / "02.jpg"
            original_hash = image_hash(one)
            environment = {"JARKVIEWER_D3D_DRIVER": "warp"} if driver == "warp" else {}
            with Session(args.exe.resolve(), one, root, f"{driver}-navigation", smooth=False,
                         one_to_one=True, no_ui=False, rotate_animation=False,
                         env_overrides=environment, ui_mode=args.ui_mode) as session:
                owner = session.hwnd
                wait_title(owner, "01.jpg", 1)

                # No：放弃当前旋转并继续切图；源文件哈希保持不变。
                press(owner, ord("E"))
                press(owner, 0xdd)  # ]
                answer_prompt(session.proc, owner, IDNO)
                wait_title(owner, "02.jpg", 2)
                check(image_hash(one) == original_hash and exif_orientation(one) == 1,
                      f"{driver}: 切图选择否后丢弃旋转")

                # 取消：留在原图；反向旋转抵消临时状态，不留下提示再退出。
                press(owner, 0xdb)  # [
                wait_title(owner, "01.jpg", 1)
                press(owner, ord("Q"))
                press(owner, 0xdd)
                answer_prompt(session.proc, owner, IDCANCEL)
                wait_title(owner, "01.jpg", 1)
                check(image_hash(one) == original_hash and user.IsWindow(owner),
                      f"{driver}: 切图选择取消后停留且文件未改")
                press(owner, ord("E"))  # 撤销刚才的临时 Q 旋转

                # Yes：只改 EXIF，随后返回该图时按写入方向解码为竖图。
                press(owner, ord("E"))
                press(owner, 0xdd)
                answer_prompt(session.proc, owner, IDYES)
                wait_title(owner, "02.jpg", 2)
                check(exif_orientation(one) == 6 and image_hash(one) != original_hash,
                      f"{driver}: 切图选择是后写入 EXIF 方向")
                press(owner, 0xdb)
                wait_for(lambda: "01.jpg" in title(owner) and "400x600" in title(owner),
                         f"{driver}: 重开后按 EXIF 方向显示，实际标题={title(owner)}")
                check(True, f"{driver}: 重开静态 JPEG 应用 EXIF 方向")
                press(owner, ord("E"))
                press(owner, 0xdd)
                answer_prompt(session.proc, owner, IDYES)
                wait_title(owner, "02.jpg", 2)
                check(exif_orientation(one) == 3,
                      f"{driver}: 已应用方向基础上再次旋转可继续累计")

        for answer, expected_orientation, should_remain in (() if args.external_only else (
            (IDYES, 6, False), (IDNO, 1, False), (IDCANCEL, 1, True),
        )):
            corpus = root / f"exit-{answer}"
            make_corpus(corpus)
            one = corpus / "01.jpg"
            before = image_hash(one)
            with Session(args.exe.resolve(), one, root, f"exit-case-{answer}", smooth=False,
                         one_to_one=True, no_ui=False, rotate_animation=False,
                         ui_mode=args.ui_mode) as session:
                owner = session.hwnd
                wait_title(owner, "01.jpg", 1)
                press(owner, ord("E"))
                require_foreground(owner)
                user.PostMessageW(owner, WM_CLOSE, 0, 0)
                answer_prompt(session.proc, owner, answer)
                if should_remain:
                    check(user.IsWindow(owner) and session.proc.poll() is None,
                          "退出选择取消后窗口仍打开")
                    press(owner, ord("Q"))  # 抵消临时旋转，确保测试收尾不会再询问。
                    require_foreground(owner)
                    user.PostMessageW(owner, WM_CLOSE, 0, 0)
                    session.proc.wait(timeout=10)
                    check(exif_orientation(one) == expected_orientation and image_hash(one) == before,
                          "退出取消后放弃旋转再关闭，文件保持原样")
                else:
                    session.proc.wait(timeout=10)
                    check(exif_orientation(one) == expected_orientation,
                          f"退出选择 {('是' if answer == IDYES else '否')} 后的 EXIF 方向")
                    if answer == IDNO:
                        check(image_hash(one) == before, "退出选择否后源文件字节未变")

        corpus = root / "external-change"
        make_corpus(corpus)
        one = corpus / "01.jpg"
        with Session(args.exe.resolve(), one, root, "external-change-case", smooth=False,
                     one_to_one=True, no_ui=False, rotate_animation=False,
                     ui_mode=args.ui_mode) as session:
            owner = session.hwnd
            wait_title(owner, "01.jpg", 1)
            press(owner, ord("E"))
            Image.new("RGB", (520, 300), (15, 180, 210)).save(one, quality=78)
            externally_updated = image_hash(one)
            user.PostMessageW(owner, WM_CLOSE, 0, 0)
            dialog = wait_modal_window(session.proc.pid, owner)
            click_dialog_button(dialog, 0, 3)
            try:
                error_dialog = wait_modal_window(session.proc.pid, owner)
            except Exception as error:
                raise RuntimeError(f"{error}; windows={process_windows(session.proc.pid)}") from error
            click_dialog_button(error_dialog, 0, 1)
            wait_for(lambda: user.IsWindowEnabled(owner), "external-change error closes")
            check(session.proc.poll() is None and image_hash(one) == externally_updated,
                  "文件被外部修改后拒绝以旧视图覆盖")
            if not focus_window(owner):
                raise RuntimeError("cannot restore viewer foreground after the rotation error dialog")
            press(owner, ord("Q"))  # 撤销测试旋转，再正常结束隔离实例。
            user.PostMessageW(owner, WM_CLOSE, 0, 0)
            session.proc.wait(timeout=10)

        print(json.dumps({"checks": checks, "passed": sum(c["ok"] for c in checks),
                          "failed": sum(not c["ok"] for c in checks)}, ensure_ascii=False))
        return 0
    except Exception as error:
        print(f"FAIL {error}", flush=True)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
