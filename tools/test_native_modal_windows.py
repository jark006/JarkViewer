"""独立原生模态窗口回归：首次点击、五类窗口、四个设置页、关闭、输入阻止与重开。

python -I tools/test_native_modal_windows.py --exe x64/Release/JarkViewer.exe
程序、设置、生成图片、截图和报告均在 TEMP；真实输入前检查前台，结束恢复焦点和鼠标。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
import json
from pathlib import Path
import sys
import tempfile
from threading import Event, Thread
import time

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import capture_client, close_modal_window, modal_windows, require_foreground, select_settings_tab, wait_modal_window
from test_gpu_rendering import BitmapInfo, Session, gdi, key, resize, title, user


gdi.BitBlt.argtypes = [wt.HDC, ct.c_int, ct.c_int, ct.c_int, ct.c_int,
                      wt.HDC, ct.c_int, ct.c_int, wt.DWORD]
user.ClientToScreen.argtypes = [wt.HWND, ct.POINTER(wt.POINT)]
user.GetDpiForWindow.argtypes = [wt.HWND]
user.WindowFromPoint.argtypes = [wt.POINT]
user.WindowFromPoint.restype = wt.HWND


def sample_resize_frames(hwnd, stop, reference, edge):
    """直接采样桌面上的固定控件或客户区内边缘。"""
    user.SetThreadDpiAwarenessContext(ct.c_void_p(-4))
    screen = user.GetDC(None)
    memory = gdi.CreateCompatibleDC(screen)
    width, height = {"right": (12, 256), "bottom": (256, 12)}.get(edge, (128, 96))
    info = BitmapInfo(size=40, width=width, height=-height, planes=1, bits=32)
    bits = ct.c_void_p()
    bitmap = gdi.CreateDIBSection(screen, ct.byref(info), 0, ct.byref(bits), None, 0)
    if not bitmap:
        gdi.DeleteDC(memory)
        user.ReleaseDC(None, screen)
        raise ct.WinError(ct.get_last_error())
    previous = gdi.SelectObject(memory, bitmap)
    samples = []
    try:
        pixels = np.ctypeslib.as_array((ct.c_uint8 * (width * height * 4)).from_address(bits.value))
        rgb = pixels.reshape(height, width, 4)[:, :, :3]
        start = time.perf_counter()
        while not stop.is_set():
            require_foreground(hwnd)
            origin, client = wt.POINT(), wt.RECT()
            user.ClientToScreen(hwnd, ct.byref(origin))
            user.GetClientRect(hwnd, ct.byref(client))
            x, y = origin.x + 28, origin.y + 28
            if edge == "right":
                x, y = origin.x + client.right - width, origin.y + (client.bottom - height) // 2
            elif edge == "bottom":
                x, y = origin.x + (client.right - width) * 3 // 4, origin.y + client.bottom - height
            if not gdi.BitBlt(memory, 0, 0, width, height, screen, x, y, 0x00cc0020):
                raise ct.WinError(ct.get_last_error())
            dark = np.max(rgb, axis=2) <= 6
            if edge:
                # 截图期间边框可能又移动了一次，丢掉可能录到非客户区的样本。
                now, rect = wt.POINT(), wt.RECT()
                user.ClientToScreen(hwnd, ct.byref(now))
                user.GetClientRect(hwnd, ct.byref(rect))
                if (now.x, now.y, rect.right, rect.bottom) != (origin.x, origin.y, client.right, client.bottom):
                    continue
                axis = 0 if edge == "right" else 1
                bright = np.min(rgb, axis=2) >= 249
                extreme_ratio = max(dark.mean(axis=axis).max(), bright.mean(axis=axis).max())
            else:
                extreme_ratio = dark.mean()
            samples.append((round((time.perf_counter() - start) * 1000, 2), client.right, client.bottom,
                            round(float(extreme_ratio), 4),
                            int(np.count_nonzero(np.any(rgb != reference, axis=2))) if reference is not None else None))
            stop.wait(0.002)
    finally:
        gdi.SelectObject(memory, previous)
        gdi.DeleteObject(bitmap)
        gdi.DeleteDC(memory)
        user.ReleaseDC(None, screen)
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--geometry-only", action="store_true", help="定向验证原生拖动、缩放与嵌套保存对话框")
    mode.add_argument("--resize-edges", action="store_true", help="在深浅主题下采样设置窗缩小时的内边缘")
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="JarkViewer-native-modal-"))
    source = root / "01.png"
    Image.new("RGB", (397, 293), (30, 90, 150)).save(source)
    Image.new("RGB", (421, 311), (160, 80, 40)).save(root / "02.png")
    digest = hashlib.sha256(source.read_bytes()).hexdigest()
    results = []
    print(f"Artifacts: {root}", flush=True)

    def check(ok, name, **details):
        results.append({"name": name, "ok": bool(ok), **details})
        (root / "results.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
        if not ok:
            raise RuntimeError(f"{name}: {details}")
        print(f"PASS {name}", flush=True)

    user.GetWindowRect.argtypes = [wt.HWND, ct.POINTER(wt.RECT)]
    user.SendMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
    user.SendMessageW.restype = wt.LPARAM

    def first_click(session, owner):
        def move(hwnd, x, y):
            require_foreground(hwnd)
            point = wt.POINT(round(x), round(y))
            if not user.ClientToScreen(hwnd, ct.byref(point)) or not user.SetCursorPos(point.x, point.y):
                raise ct.WinError(ct.get_last_error())
            time.sleep(0.15)
            return point

        require_foreground(owner)
        user.ShowWindow(owner, 3)  # 最大化后，右下角的设置入口位于居中的子窗口之外。
        time.sleep(0.4)
        rect = wt.RECT()
        user.GetClientRect(owner, ct.byref(rect))
        scale = user.GetDpiForWindow(owner) / 96
        entry = move(owner, rect.right - 10 * scale, rect.bottom * 0.875)
        require_foreground(owner)
        user.mouse_event(2, 0, 0, 0, 0)
        try:
            child = wait_modal_window(session.proc.pid, owner)
            session.hwnd = child
            check(user.WindowFromPoint(entry) != child, f"{session.directory.name}: 打开设置的按键在子窗口外松开")
        finally:
            user.mouse_event(4, 0, 0, 0, 0)

        scale = user.GetDpiForWindow(child) / 96
        move(child, 3 * scale, 62 * scale)
        before = capture_client(child, session.directory / "first-click-before.png")
        x, y, radius = round(28 * scale), round(62 * scale), round(5 * scale)
        move(child, x, y)
        require_foreground(child)
        user.mouse_event(2, 0, 0, 0, 0)
        try:
            time.sleep(0.08)
        finally:
            user.mouse_event(4, 0, 0, 0, 0)
        time.sleep(0.15)
        move(child, 3 * scale, 62 * scale)
        after = capture_client(child, session.directory / "first-click-after.png")
        check(np.any(before[y-radius:y+radius, x-radius:x+radius] != after[y-radius:y+radius, x-radius:x+radius]),
              f"{session.directory.name}: 首次点击即切换设置复选框")
        close_modal_window(child, owner)
        session.hwnd = owner

    def geometry(hwnd, name, session, owner):
        scale = user.GetDpiForWindow(hwnd) / 96

        def drag(start, delta, action, edge=None):
            sample = action != "move"
            require_foreground(hwnd)
            user.SetCursorPos(*start)
            time.sleep(0.2)
            reference = None
            if sample and name == "settings" and not edge:
                # 左上角的标签和复选框在常规页改尺寸时位置固定，可用来识别旧帧拉伸。
                before = capture_client(hwnd, session.directory / f"{name}-{action}-before.png")
                reference = before[28:124, 28:156, ::-1]
            user.mouse_event(2, 0, 0, 0, 0)
            stop = Event()
            samples, errors = [], []

            def sample_during_drag():
                try:
                    samples.extend(sample_resize_frames(hwnd, stop, reference, edge))
                except Exception as exc:
                    errors.append(exc)

            sampler = Thread(target=sample_during_drag) if sample else None
            if sampler:
                sampler.start()
            try:
                steps = 36 if sample else 8
                for step in range(1, steps + 1):
                    require_foreground(hwnd)
                    user.SetCursorPos(round(start[0] + delta[0] * step / steps),
                                      round(start[1] + delta[1] * step / steps))
                    time.sleep(0.027 if sample else 0.04)
                time.sleep(0.2)
                shot = capture_client(hwnd, session.directory / f"{name}-{action}-held.png")
            finally:
                stop.set()
                user.mouse_event(4, 0, 0, 0, 0)
                if sampler:
                    sampler.join()
                time.sleep(0.15)
            if errors:
                raise errors[0]
            if sample:
                (session.directory / f"{name}-{action}-samples.json").write_text(
                    json.dumps(samples), encoding="utf-8")
                changed_sizes = len({(w, h) for _, w, h, _, _ in samples})
                if edge:
                    blocks = sum(ratio >= 0.25 for _, _, _, ratio, _ in samples)
                    check(len(samples) >= 30 and changed_sizes >= 8 and blocks == 0,
                          f"{session.directory.name}/{action}: 内边缘无黑白色块",
                          samples=len(samples), sizes=changed_sizes, blocks=blocks)
                else:
                    black = sum(ratio >= 0.98 for _, _, _, ratio, _ in samples)
                    check(len(samples) >= 30 and changed_sizes >= 8 and black == 0,
                          f"{name}/{action}: 连续缩放中未采到黑帧", samples=len(samples), sizes=changed_sizes, black=black)
                if reference is not None:
                    max_changed = max(changed for _, _, _, _, changed in samples)
                    check(max_changed == 0, f"{name}/{action}: 固定控件保持原像素大小",
                          max_changed_pixels=max_changed)
            return shot

        def hit(x, y):
            return user.SendMessageW(hwnd, 0x84, 0, (x & 0xffff) | ((y & 0xffff) << 16))

        outer = wt.RECT()
        user.GetWindowRect(hwnd, ct.byref(outer))
        start = (round((outer.left + outer.right) / 2), round(outer.top + 16 * scale))
        check(hit(*start) == 2, f"{name}: 原生标题栏命中")
        before = (outer.left, outer.top)
        drag(start, (35 * scale, 25 * scale), "move")
        user.GetWindowRect(hwnd, ct.byref(outer))
        check(outer.left > before[0] and outer.top > before[1], f"{name}: 标题栏拖动移动 HWND")
        if args.resize_edges:
            mid_x, mid_y = (outer.left + outer.right) // 2, (outer.top + outer.bottom) // 2
            for side, start, delta, hit_code, edge in [
                ("left", (outer.left + 4, mid_y), (36 * scale, 0), 10, "right"),
                ("right", (outer.right - 4, mid_y), (-36 * scale, 0), 11, "right"),
                ("bottom", (mid_x, outer.bottom - 4), (0, -54 * scale), 15, "bottom"),
            ]:
                check(hit(*start) == hit_code, f"{session.directory.name}/{side}: 系统缩放边框命中")
                drag(start, delta, f"shrink-{side}", edge)
                if not user.SetWindowPos(hwnd, None, outer.left, outer.top,
                                        outer.right - outer.left, outer.bottom - outer.top, 0x0014):
                    raise ct.WinError(ct.get_last_error())
                time.sleep(0.25)
            return
        if name != "rename":
            start = (outer.right - 4, outer.bottom - 4)
            check(hit(*start) == 17, f"{name}: 系统缩放边框命中")
            before = wt.RECT()
            user.GetClientRect(hwnd, ct.byref(before))
            shot = drag(start, (-30 * scale, -50 * scale), "shrink")
            after = wt.RECT()
            user.GetClientRect(hwnd, ct.byref(after))
            # 打印窗口宽度可能已到整行控件的最小值，仍须允许高度变化并在松手前刷新。
            check(after.right <= before.right and after.bottom < before.bottom and shot.std() > 1,
                  f"{name}: 松手前客户区已按新尺寸绘制", before=[before.right, before.bottom],
                  after=[after.right, after.bottom])
            user.GetWindowRect(hwnd, ct.byref(outer))
            drag((outer.right - 4, outer.bottom - 4), (before.right - after.right, before.bottom - after.bottom), "grow")
            restored = wt.RECT()
            user.GetClientRect(hwnd, ct.byref(restored))
            check(restored.right == before.right and restored.bottom == before.bottom,
                  f"{name}: 放大后恢复原客户区尺寸")
        check(not user.IsWindowEnabled(owner), f"{name}: 移动和缩放期间主窗口仍被禁用")
        if name == "editor":
            require_foreground(hwnd)
            user.keybd_event(0x11, 0, 0, 0)
            user.keybd_event(ord("S"), 0, 0, 0)
            user.keybd_event(ord("S"), 0, 2, 0)
            user.keybd_event(0x11, 0, 2, 0)
            dialog = wait_modal_window(session.proc.pid, hwnd)
            session.hwnd = dialog
            check(not user.IsWindowEnabled(owner) and not user.IsWindowEnabled(hwnd), "保存对话框禁用编辑窗口与主窗口")
            close_modal_window(dialog, hwnd)
            session.hwnd = hwnd
            check(not user.IsWindowEnabled(owner) and user.IsWindowEnabled(hwnd), "取消保存只恢复编辑窗口")

    pipelines = [(pipeline, theme, ui_mode)
                 for pipeline in ("hardware", "warp")
                 for theme, ui_mode in ([("dark", 2), ("light", 1)] if args.resize_edges else [("", 2)])]
    for pipeline, theme, ui_mode in pipelines:
        if args.resize_edges:
            environment = {"JARKVIEWER_D3D_DRIVER": "warp"} if pipeline == "warp" else {}
            environment["JARKVIEWER_TEST_REFRESH_RATE"] = "10"
            with Session(args.exe.resolve(), source, root, f"{pipeline}-{theme}", no_ui=False,
                         env_overrides=environment, ui_mode=ui_mode) as session:
                owner = session.hwnd
                key(owner, 0x70)
                child = wait_modal_window(session.proc.pid, owner)
                session.hwnd = child
                select_settings_tab(child, 0)
                geometry(child, "settings", session, owner)
                close_modal_window(child, owner)
                session.hwnd = owner
            check(session.proc.returncode == 0, f"{session.directory.name}: 主窗口正常退出",
                  exit_code=session.proc.returncode)
            continue
        environment = {"JARKVIEWER_D3D_DRIVER": "warp"} if pipeline == "warp" else {}
        if args.geometry_only:
            # 给桌面采样留出窗口已变尺寸、应用尚未提交新帧的时间。
            environment["JARKVIEWER_TEST_REFRESH_RATE"] = "10"
        with Session(args.exe.resolve(), source, root, pipeline, no_ui=False, env_overrides=environment) as session:
            owner = session.hwnd
            if not args.geometry_only:
                first_click(session, owner)
            resize(owner, 500, 360)  # 子窗口尺寸必须独立于较小的主客户区。
            for name, shortcut, ctrl, settings_tab in [("settings", 0x70, False, 0), ("association", 0x70, False, 1),
                                         ("help", 0x70, False, 2), ("about", 0x70, False, 3),
                                         ("print", ord("P"), True, None), ("editor", ord("E"), True, None),
                                         ("batch", ord("B"), True, None), ("rename", 0x71, False, None)]:
                if args.geometry_only and name in ("association", "help", "about"):
                    continue
                for iteration in range(1 if args.geometry_only else 2):
                    require_foreground(owner)
                    if ctrl:
                        user.keybd_event(0x11, 0, 0, 0)
                    user.keybd_event(shortcut, 0, 0, 0)
                    user.keybd_event(shortcut, 0, 2, 0)
                    if ctrl:
                        user.keybd_event(0x11, 0, 2, 0)
                    child = wait_modal_window(session.proc.pid, owner)
                    session.hwnd = child
                    if settings_tab is not None:
                        select_settings_tab(child, settings_tab)
                    style = user.GetWindowLongW(child, -16) & 0xffffffff
                    check(child != owner and style & 0x00c80000 == 0x00c80000 and not style & 0x40000000,
                          f"{pipeline}/{name}/{iteration}: 独立 HWND 与系统标题栏/关闭菜单")
                    check(len(modal_windows(session.proc.pid, owner)) == 1,
                          f"{pipeline}/{name}/{iteration}: 仅一个工具窗口")
                    rect = wt.RECT()
                    user.GetClientRect(child, ct.byref(rect))
                    if name != "rename":
                        check(rect.right > 500, f"{pipeline}/{name}: 尺寸不受主窗口限制", width=rect.right)
                    before = title(owner)
                    owner_style = user.GetWindowLongW(owner, -16)
                    user.PostMessageW(owner, 0x0100, 0x27, 0)
                    user.PostMessageW(owner, 0x0101, 0x27, 0)
                    user.PostMessageW(owner, 0x0111, 1009, 0)  # ContextMenu::toggleFullScreen
                    time.sleep(0.2)
                    check(not user.IsWindowEnabled(owner) and title(owner) == before and
                          user.GetWindowLongW(owner, -16) == owner_style,
                          f"{pipeline}/{name}/{iteration}: 主窗口禁用且翻页输入被阻止")
                    time.sleep(0.2)
                    shot = capture_client(child, session.directory / f"{name}-{iteration}.png")
                    check(shot.std() > 1, f"{pipeline}/{name}/{iteration}: 客户区实际显示控件")
                    if args.geometry_only:
                        geometry(child, name, session, owner)
                    if iteration == 0:
                        close_modal_window(child, owner)
                    else:
                        # Alt+F4 的系统关闭命令交给原生 HWND；其它窗口覆盖 ESC。
                        if name in ("print", "rename"):
                            require_foreground(child)
                            user.PostMessageW(child, 0x0112, 0xf060, 0)
                        else:
                            key(child, 0x1b)
                        deadline = time.monotonic() + 10
                        while not user.IsWindowEnabled(owner) and time.monotonic() < deadline:
                            time.sleep(0.05)
                        check(user.IsWindowEnabled(owner) and not user.IsWindowVisible(child),
                              f"{pipeline}/{name}: ESC/系统关闭恢复主窗口")
                        require_foreground(owner)
                    session.hwnd = owner
                    key(owner, 0x27)
                    check(title(owner) != before, f"{pipeline}/{name}/{iteration}: 关闭后翻页生效")
                    key(owner, 0x25)
                    check(source.name in title(owner) and "397x293" in title(owner),
                          f"{pipeline}/{name}/{iteration}: 主图正常恢复", title=title(owner))
        check(session.proc.returncode == 0, f"{pipeline}: 主窗口正常退出", exit_code=session.proc.returncode)
    check(hashlib.sha256(source.read_bytes()).hexdigest() == digest, "原图保持不变")
    print(f"PASS {len(results)} checks; artifacts: {root}", flush=True)


if __name__ == "__main__":
    main()
