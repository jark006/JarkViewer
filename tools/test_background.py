"""设置背景回归：系统菜单、后台静态图准备、旋转/透明/格式与生命周期。

python -I tools/test_background.py --exe x64/Release/JarkViewer.exe
硬件/WARP 串行运行，所有 exe、设置和输出位于 TEMP。
使用仅测试的请求记录模式，绝不修改真实桌面、锁屏、注册表或系统个性化选项。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
from io import BytesIO
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import traceback
import zipfile

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import InputState, capture_client, require_foreground, wait_modal_window
from test_gpu_rendering import Session, title, user
from test_jpeg_quality import wait_for
from test_viewer_shortcuts import press


def popup(pid):
    windows = []
    callback_type = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    @callback_type
    def visit(hwnd, _):
        process = wt.DWORD()
        name = ct.create_unicode_buffer(128)
        user.GetWindowThreadProcessId(hwnd, ct.byref(process))
        user.GetClassNameW(hwnd, name, len(name))
        if process.value == pid and user.IsWindowVisible(hwnd) and name.value == "#32768":
            windows.append(hwnd)
        return True

    user.EnumWindows(visit, 0)
    return windows


def read_request(path):
    return dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-background-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print(f"Artifacts: {root}", flush=True)
    user.SendMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
    user.SendMessageW.restype = wt.LPARAM
    user.GetSubMenu.argtypes = [wt.HMENU, ct.c_int]
    user.GetSubMenu.restype = wt.HMENU
    user.GetMenuItemCount.argtypes = [wt.HMENU]
    user.GetMenuStringW.argtypes = [wt.HMENU, wt.UINT, wt.LPWSTR, ct.c_int, wt.UINT]
    user.GetMenuState.argtypes = [wt.HMENU, wt.UINT, wt.UINT]
    user.GetMenuState.restype = wt.UINT
    user.GetMenuItemRect.argtypes = [wt.HWND, wt.HMENU, wt.UINT, ct.POINTER(wt.RECT)]
    checks = []
    state = InputState()

    def check(ok, name, **details):
        checks.append(dict(ok=bool(ok), name=name, **details))
        print(f"{'PASS' if ok else 'FAIL'} {name}", flush=True)
        if not ok:
            raise AssertionError(name)

    def background_menu(session):
        owner = session.hwnd
        press(owner, 0x5d)  # Menu key: native context menu
        menu_window = wait_for(lambda: popup(session.proc.pid), "context menu not visible")[0]
        handle = user.SendMessageW(menu_window, 0x01e1, 0, 0)  # MN_GETHMENU
        for index in range(user.GetMenuItemCount(handle)):
            text = ct.create_unicode_buffer(256)
            user.GetMenuStringW(handle, index, text, len(text), 0x400)  # MF_BYPOSITION
            if text.value == "Set as background":
                return owner, handle, index, user.GetSubMenu(handle, index)
        raise RuntimeError("background submenu missing")

    def export(session, target, expected):
        directory = session.directory / "backgrounds"
        prior = set(directory.glob("*.request.txt"))
        owner, handle, index, submenu = background_menu(session)
        check(not (user.GetMenuState(handle, index, 0x400) & 3), f"{session.directory.name}: 有效图片菜单可用")
        entries = []
        for i in range(user.GetMenuItemCount(submenu)):
            text = ct.create_unicode_buffer(256)
            user.GetMenuStringW(submenu, i, text, len(text), 0x400)
            entries.append(text.value)
        check(entries == ["Desktop wallpaper", "Lock screen background"],
              f"{session.directory.name}: 桌面/锁屏入口完整")
        # 按系统菜单的实际屏幕矩形展开和点击，避开分隔符/禁用项的键盘导航差异。
        rect = wt.RECT()
        if not user.GetMenuItemRect(owner, handle, index, ct.byref(rect)):
            raise ct.WinError(ct.get_last_error())
        require_foreground(owner)
        user.SetCursorPos((rect.left + rect.right) // 2, (rect.top + rect.bottom) // 2)
        wait_for(lambda: len(popup(session.proc.pid)) == 2, "background submenu did not expand")
        selected = 1 if target == "lock" else 0
        if not user.GetMenuItemRect(owner, submenu, selected, ct.byref(rect)):
            raise ct.WinError(ct.get_last_error())
        require_foreground(owner)
        user.SetCursorPos((rect.left + rect.right) // 2, (rect.top + rect.bottom) // 2)
        time.sleep(0.15)
        user.mouse_event(2, 0, 0, 0, 0)
        try:
            time.sleep(0.06)
        finally:
            user.mouse_event(4, 0, 0, 0, 0)
        requests = wait_for(lambda: set(directory.glob("*.request.txt")) - prior, "background request missing")
        request = read_request(next(iter(requests)))
        check(request["target"] == target, f"{session.directory.name}: 菜单分派 {target}", request=request)
        with Image.open(request["image"]) as output:
            check(np.array_equal(np.asarray(output.convert("RGB")), expected),
                  f"{session.directory.name}: {target} 完整图像/旋转/像素正确", size=output.size)
        wait_for(lambda: "background:" in (session.directory / "JarkViewer.log").read_text(encoding="utf-8"),
                 "background completion log missing")
        time.sleep(0.4)
        capture_client(owner, session.directory / f"{target}-finished-{len(prior)}.png")
        return request

    error = None
    try:
        probe_dir = root / "probe"
        probe_dir.mkdir()
        binary = probe_dir / "JarkViewer.exe"
        shutil.copy2(args.exe.resolve(), binary)
        report = probe_dir / "background.txt"
        probe = subprocess.run([binary, "--probe", "--background-test", "--out-dir", probe_dir / "fixtures",
                                "--out", report], cwd=probe_dir, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=60)
        check(probe.returncode == 0 and "[FAIL]" not in report.read_text(encoding="utf-8"), "无界面背景准备自检")

        inputs = root / "inputs"
        inputs.mkdir()
        pixels = np.zeros((80, 120, 3), dtype=np.uint8)
        pixels[:40, :60] = (220, 40, 50)
        pixels[:40, 60:] = (30, 150, 70)
        pixels[40:, :60] = (40, 80, 210)
        pixels[40:, 60:] = (240, 200, 40)
        source = inputs / "原始图片.png"
        Image.fromarray(pixels).save(source)
        alpha = np.zeros((80, 120, 4), dtype=np.uint8)
        alpha[:, :, 1] = 255
        alpha[10:70, 20:100] = (200, 0, 100, 128)
        Image.fromarray(alpha).save(inputs / "透明.png")
        # 独立 PNG/JPEG/LIVP 与 SVG 都应走原图解码，不能把 Windows 不认识的格式直接传给系统。
        buffer = BytesIO()
        Image.fromarray(pixels).save(buffer, format="JPEG", quality=95)
        jpeg = buffer.getvalue()
        with zipfile.ZipFile(inputs / "实况.livp", "w") as archive:
            archive.writestr("photo.jpg", jpeg)
            archive.writestr("video.mov", b"embedded video fixture")
        with Image.open(BytesIO(jpeg)) as decoded:
            jpeg_pixels = np.asarray(decoded.convert("RGB"))
        (inputs / "矢量.svg").write_text('<svg xmlns="http://www.w3.org/2000/svg" width="120" height="80">'
                                      '<rect width="120" height="80" fill="#c86432"/></svg>', encoding="utf-8")
        first_frame = Image.fromarray(pixels).convert("P", palette=Image.Palette.ADAPTIVE)
        first_frame.save(inputs / "动图.gif", save_all=True, append_images=[Image.new("RGB", (120, 80), "black")],
                         duration=300, loop=0)
        first_frame_pixels = np.asarray(first_frame.convert("RGB"))
        tagged = Image.fromarray(pixels)
        exif = Image.Exif()
        exif[274] = 6
        tagged.save(inputs / "EXIF方向.jpg", quality=95, exif=exif)
        with Image.open(inputs / "EXIF方向.jpg") as decoded:
            oriented = np.rot90(np.asarray(decoded.convert("RGB")), -1)
        broken = inputs / "损坏.jpg"
        broken.write_bytes(b"broken image")
        hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs.iterdir()}
        for driver in ("hardware", "warp"):
            directory = root / driver
            env = {"JARKVIEWER_BACKGROUND_TEST_DIRECTORY": str(directory / "backgrounds")}
            if driver == "warp":
                env["JARKVIEWER_D3D_DRIVER"] = "warp"
            with Session(args.exe.resolve(), source, root, driver, no_ui=False,
                         env_overrides=env) as session:
                state.track(session.proc.pid)
                press(session.hwnd, ord("E"))  # 90° 顺时针，导出必须跟随旋转。
                request = export(session, "desktop", np.rot90(pixels, -1))
                check(request["rotation"] == "3", f"{driver}: 旋转记录正确")
                export(session, "lock", np.rot90(pixels, -1))
                # 重复应用必须生成不同名称，避开锁屏按文件名缓存。
                second = export(session, "lock", np.rot90(pixels, -1))
                check(request["image"] != second["image"], f"{driver}: 重复设置使用独立持久图片")
                for turns in (2, 1):
                    press(session.hwnd, ord("E"))
                    press(session.hwnd, 0xbb)
                    press(session.hwnd, ord("A"))
                    export(session, "desktop", np.rot90(pixels, turns))
            check(session.proc.returncode == 0, f"{driver}: 正常退出")

        for name, path, expected in [
                ("alpha", inputs / "透明.png", np.where(alpha[:, :, 3:4] == 0, 255,
                    (alpha[:, :, :3].astype(np.uint16) * 128 + 255 * 127 + 255) >> 8).astype(np.uint8)),
                ("livp", inputs / "实况.livp", jpeg_pixels),
                ("gif", inputs / "动图.gif", first_frame_pixels),
                ("exif", inputs / "EXIF方向.jpg", oriented),
                ("svg", inputs / "矢量.svg", np.full((80, 120, 3), (200, 100, 50), dtype=np.uint8))]:
            directory = root / name
            with Session(args.exe.resolve(), path, root, name, no_ui=False,
                         env_overrides={"JARKVIEWER_BACKGROUND_TEST_DIRECTORY": str(directory / "backgrounds")}) as session:
                state.track(session.proc.pid)
                export(session, "desktop", expected)
            check(session.proc.returncode == 0, f"{name}: 正常退出")

        directory = root / "denied"
        with Session(args.exe.resolve(), source, root, "denied", no_ui=False,
                     env_overrides={"JARKVIEWER_BACKGROUND_TEST_DIRECTORY": str(directory / "backgrounds"),
                                    "JARKVIEWER_BACKGROUND_TEST_DENIED": "1"}) as session:
            state.track(session.proc.pid)
            owner = session.hwnd
            # 菜单入口的正确分派已在前面验证；直接投同一命令，固定模拟系统拒绝后的清理分支。
            user.PostMessageW(owner, 0x0111, 1024, 0)  # ContextMenu::setDesktopBackground
            dialog = wait_modal_window(session.proc.pid, owner)
            session.hwnd = dialog
            time.sleep(0.3)
            capture_client(dialog, session.directory / "denied.png")
            text = []
            enum_child = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

            @enum_child
            def visit_text(hwnd, _):
                buf = ct.create_unicode_buffer(2048)
                user.GetWindowTextW(hwnd, buf, len(buf))
                text.append(buf.value)
                return True

            user.EnumChildWindows(dialog, visit_text, 0)
            check("0x80070005" in "\n".join(text), "系统拒绝时显示失败与原始错误码")
            press(dialog, 0x0d)
            wait_for(lambda: user.GetForegroundWindow() == owner, "error dialog did not return to viewer")
            session.hwnd = owner
            check(not list((directory / "backgrounds").iterdir()), "系统拒绝后清理本次输出，未保留伪成功记录")

        # 失败占位的背景选项必须置灰，不能把提示画面设为背景。
        directory = root / "broken"
        with Session(args.exe.resolve(), broken, root, "broken", no_ui=False,
                     env_overrides={"JARKVIEWER_BACKGROUND_TEST_DIRECTORY": str(directory / "backgrounds")}) as session:
            state.track(session.proc.pid)
            owner, handle, index, _ = background_menu(session)
            check(bool(user.GetMenuState(handle, index, 0x400) & 3), "损坏图片禁用背景菜单")
            press(owner, 0x1b)
            check(not (directory / "backgrounds").exists(), "损坏输入未生成背景图片")

        check({p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs.iterdir()} == hashes,
              "全部源文件保持不变")
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"
        print(error, flush=True)
        traceback.print_exc()
    finally:
        state.restore()
        report = dict(checks=checks, error=error, exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest())
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 1 if error or any(not c["ok"] for c in checks) else 0


if __name__ == "__main__":
    raise SystemExit(main())
