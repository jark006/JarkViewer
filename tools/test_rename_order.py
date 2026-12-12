"""重命名回归：原浏览顺序、缩放/平移/旋转、缓存复用、失败保持和重开排序。

python -I tools/test_rename_order.py --exe x64/Release/JarkViewer.exe --out <TEMP新报告目录>
使用独立 exe/设置与合成图片，在硬件和 WARP 下串行执行；不操作真实语料。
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
import traceback

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import capture_client, close_modal_window, require_foreground, wait_modal_window
from test_gpu_rendering import Session, focus_window, key, title, user


def press(hwnd, code, ctrl=False):
    require_foreground(hwnd)
    if ctrl:
        user.keybd_event(0x11, 0, 0, 0)
    try:
        user.keybd_event(code, 0, 0, 0)
        time.sleep(0.04)
        user.keybd_event(code, 0, 2, 0)
    finally:
        if ctrl:
            user.keybd_event(0x11, 0, 2, 0)
    time.sleep(0.15)


def type_text(hwnd, text):
    for char in text:
        require_foreground(hwnd)
        user.PostMessageW(hwnd, 0x0102, ord(char), 0)
    time.sleep(0.15)


def wait_for(predicate, message, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise RuntimeError(message)


def rename_dialog(session, name):
    owner = session.hwnd
    press(owner, ord("R"), ctrl=True)
    child = wait_modal_window(session.proc.pid, owner)
    session.hwnd = child
    time.sleep(0.2)
    press(child, ord("A"), ctrl=True)
    type_text(child, name)
    press(child, 0x0D)
    return owner, child


def rename(session, path):
    owner, child = rename_dialog(session, path.stem)
    wait_for(lambda: user.GetForegroundWindow() == owner and path.exists(), f"rename failed: {path}")
    session.hwnd = owner
    wait_for(lambda: path.name in title(owner), "renamed filename missing from title")
    if not focus_window(owner):
        raise RuntimeError("viewer did not regain foreground after rename")
    time.sleep(0.2)


def reopen(session, path):
    owner = session.hwnd
    press(owner, ord("O"), ctrl=True)
    wait_for(lambda: user.GetForegroundWindow() not in (None, 0, owner), "open dialog missing")
    dialog = user.GetForegroundWindow()
    dialog_process = wt.DWORD()
    user.GetWindowThreadProcessId(dialog, ct.byref(dialog_process))
    dialog_owner = user.GetWindow(dialog, 4)
    if dialog_process.value == session.proc.pid:
        if dialog_owner != owner or user.IsWindowEnabled(owner):
            raise RuntimeError("native open dialog is not owned by the viewer")
    elif dialog_owner != owner:
        title_buffer, class_buffer = ct.create_unicode_buffer(256), ct.create_unicode_buffer(128)
        user.GetWindowTextW(dialog, title_buffer, len(title_buffer))
        user.GetClassNameW(dialog, class_buffer, len(class_buffer))
        owner_process = wt.DWORD()
        if dialog_owner:
            user.GetWindowThreadProcessId(dialog_owner, ct.byref(owner_process))
        raise RuntimeError(
            f"external file manager open dialog owner mismatch: dialog_hwnd={int(dialog)}, "
            f"is_window={bool(user.IsWindow(dialog))}, dialog_pid={dialog_process.value}, "
            f"owner_hwnd={int(dialog_owner or 0)}, owner_pid={owner_process.value}, "
            f"expected_owner={int(owner)}, title={title_buffer.value!r}, class={class_buffer.value!r}"
        )
    session.hwnd = dialog
    time.sleep(0.4)
    # 标准/ RustyFiles 对话框均可用 Alt+N 聚焦文件名。
    require_foreground(dialog)
    user.keybd_event(0x12, 0, 0, 0)
    user.keybd_event(ord("N"), 0, 0, 0)
    user.keybd_event(ord("N"), 0, 2, 0)
    user.keybd_event(0x12, 0, 2, 0)
    time.sleep(0.2)

    class GuiThreadInfo(ct.Structure):
        _fields_ = [("size", wt.DWORD), ("flags", wt.DWORD), ("active", wt.HWND),
                    ("focus", wt.HWND), ("capture", wt.HWND), ("menu", wt.HWND),
                    ("move", wt.HWND), ("caret", wt.HWND), ("rect", wt.RECT)]

    info = GuiThreadInfo(size=ct.sizeof(GuiThreadInfo))
    if not user.GetGUIThreadInfo(0, ct.byref(info)) or not info.focus:
        raise RuntimeError("open filename focus missing")
    if dialog_process.value == session.proc.pid:
        filename = ct.create_unicode_buffer(str(path))
        user.SendMessageW(info.focus, 0x000C, 0, ct.addressof(filename))
    else:
        press(dialog, ord("A"), ctrl=True)
        for char in str(path):
            require_foreground(dialog)
            user.PostMessageW(info.focus, 0x0102, ord(char), 0)
            time.sleep(0.005)
    press(dialog, 0x0D)
    wait_for(lambda: user.GetForegroundWindow() == owner and path.name in title(owner), "reopen failed")
    session.hwnd = owner


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-rename-"))
    root.mkdir(parents=True, exist_ok=True)
    print(f"Artifacts: {root}", flush=True)
    user.SendMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
    user.SendMessageW.restype = wt.LPARAM
    kernel = ct.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ct.c_void_p,
                                  wt.DWORD, wt.DWORD, wt.HANDLE]
    kernel.CreateFileW.restype = wt.HANDLE
    kernel.CloseHandle.argtypes = [wt.HANDLE]
    checks = []

    def check(ok, name, **details):
        checks.append(dict(ok=bool(ok), name=name, **details))
        print(f"{'PASS' if ok else 'FAIL'} {name}", flush=True)
        if not ok:
            raise AssertionError(name)

    def expect_current(session, name, index):
        wait_for(lambda: name in title(session.hwnd) and f"[{index}/3]" in title(session.hwnd),
                 f"expected {name} at {index}, got {title(session.hwnd)}")
        check(f"[{index}/3]" in title(session.hwnd), f"{session.directory.name}: {name} 位于原序号 {index}",
              title=title(session.hwnd))

    def same_canvas(before, after):
        # DWM 在工具窗前后台切换时会重绘客户区四角的圆角阴影，采样画布内部。
        return before.shape == after.shape and np.array_equal(before[16:-16, 16:-16], after[16:-16, 16:-16])

    error = None
    try:
        for pipeline in ("hardware", "warp"):
            inputs = root / f"inputs-{pipeline}"
            inputs.mkdir()
            y, x = np.indices((1000, 1600))
            for index in range(1, 4):
                pixels = np.stack(((x // 6 + index * 40) % 256, (y // 4 + index * 60) % 256,
                                   ((x + y) // 8 + index * 20) % 256), axis=2).astype(np.uint8)
                Image.fromarray(pixels).save(inputs / f"00{index}.png")
            hashes = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs.iterdir()}
            environment = {"JARKVIEWER_D3D_DRIVER": "warp"} if pipeline == "warp" else {}
            with Session(args.exe.resolve(), inputs / "001.png", root, pipeline, no_ui=False,
                         env_overrides=environment) as session:
                owner = session.hwnd
                expect_current(session, "001.png", 1)
                key(owner, ord("5"))
                key(owner, 0x26)
                key(owner, ord("Q"))
                key(owner, ord("D"))
                key(owner, ord("S"))
                time.sleep(0.3)
                before_title = title(owner)
                before = capture_client(owner, session.directory / "view-before.png")
                log = session.directory / "JarkViewer.log"
                before_uploads = log.read_text(encoding="utf-8").count("GPU 画布：上传源图")
                renamed = inputs / "zzz.png"
                rename(session, renamed)
                expect_current(session, "zzz.png", 1)
                after = capture_client(owner, session.directory / "view-after.png")
                check(before_title.replace("001.png", "zzz.png") == title(owner),
                      f"{pipeline}: 改名保持倍率和旋转状态")
                check(same_canvas(before, after), f"{pipeline}: 改名前后画布内部像素完全一致（含平移）")
                after_log = log.read_text(encoding="utf-8")
                check(after_log.count("GPU 画布：上传源图") == before_uploads and "retained=true pending=false" in after_log,
                      f"{pipeline}: 改名复用当前图和 GPU 纹理")

                # 撤销用于视图保持断言的临时旋转；导航会先询问是否应用方向。
                key(owner, ord("E"))
                # 不额外补 Ctrl，直接验证弹窗关闭后的方向键，防止隐藏按键状态回归。
                if not focus_window(owner):
                    raise RuntimeError("viewer did not regain keyboard focus after rename")
                press(owner, 0x27)
                expect_current(session, "002.png", 2)
                rename(session, inputs / "000.png")
                expect_current(session, "000.png", 2)
                press(owner, 0x27)
                expect_current(session, "003.png", 3)
                press(owner, 0x25)
                expect_current(session, "000.png", 2)
                press(owner, 0x25)
                expect_current(session, "zzz.png", 1)
                time.sleep(0.3)
                caption = title(owner)
                view = capture_client(owner, session.directory / "failure-before.png")

                # 同名校验失败时弹窗保留；取消不改变列表或画面。
                parent, child = rename_dialog(session, "003")
                check(user.GetForegroundWindow() == child and not (inputs / "001.png").exists(),
                      f"{pipeline}: 同名文件拒绝覆盖且重命名弹窗保留")
                close_modal_window(child, parent)
                session.hwnd = owner
                check(title(owner) == caption, f"{pipeline}: 取消失败的改名保持当前序号")

                # 文件共享权限使真实磁盘改名失败，验证失败路径也不重置视图/缓存。
                handle = kernel.CreateFileW(str(renamed), 0x80000000, 1, None, 3, 0x80, None)
                if handle == ct.c_void_p(-1).value:
                    raise ct.WinError(ct.get_last_error())
                try:
                    parent, child = rename_dialog(session, "locked")
                    wait_for(lambda: user.GetForegroundWindow() != child, "rename failure message missing")
                    message = user.GetForegroundWindow()
                    process = wt.DWORD()
                    user.GetWindowThreadProcessId(message, ct.byref(process))
                    if process.value != session.proc.pid or message == owner:
                        raise RuntimeError("rename error dialog is not owned by test process")
                    press(message, 0x0D)
                    wait_for(lambda: user.GetForegroundWindow() == owner, "rename error did not return to viewer")
                    session.hwnd = owner
                finally:
                    kernel.CloseHandle(handle)
                after = capture_client(owner, session.directory / "failure-after.png")
                check(title(owner) == caption and same_canvas(view, after) and renamed.exists()
                      and not (inputs / "locked.png").exists(), f"{pipeline}: 磁盘改名失败保持文件、顺序和画布")
                current_log = log.read_text(encoding="utf-8")
                check(not any("loading: " in line and line.endswith(("zzz.png", "000.png"))
                              for line in current_log.splitlines()), f"{pipeline}: 改名及往返翻页没有重新解码改名图片")

                reopen(session, renamed)
                expect_current(session, "zzz.png", 3)
                press(owner, 0x24)
                expect_current(session, "000.png", 1)
                press(owner, 0x27)
                expect_current(session, "003.png", 2)
            check(session.proc.returncode == 0, f"{pipeline}: 正常退出")
            for original_name, final_name in (("001.png", "zzz.png"), ("002.png", "000.png"), ("003.png", "003.png")):
                check(hashlib.sha256((inputs / final_name).read_bytes()).hexdigest() == hashes[original_name],
                      f"{pipeline}: {final_name} 文件字节保持不变")
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"
        traceback.print_exc()
    finally:
        (root / "report.json").write_text(json.dumps(dict(checks=checks, error=error,
            exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest()), ensure_ascii=False, indent=2), encoding="utf-8")
    return 1 if error or any(not item["ok"] for item in checks) else 0


if __name__ == "__main__":
    raise SystemExit(main())
