"""看图快捷键 GUI 回归：加减键缩放、方括号翻页、F1 帮助、F2 重命名、F3/F4 无动作。

python -I tools/test_viewer_shortcuts.py --exe x64/Release/JarkViewer.exe
硬件/WARP 串行执行；独立 TEMP 程序、设置和合成图片，真实输入前核对前台。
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
from PIL import Image, ImageDraw

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import capture_client, close_modal_window, modal_windows, require_foreground, select_settings_tab, wait_modal_window
from test_gpu_rendering import Session, title, user
from test_jpeg_quality import type_text, wait_for


def press(hwnd, code, shift=False, ctrl=False):
    require_foreground(hwnd)
    modifiers = ([0x11] if ctrl else []) + ([0x10] if shift else [])
    try:
        for modifier in modifiers:
            user.keybd_event(modifier, 0, 0, 0)
        user.keybd_event(code, 0, 0, 0)
        time.sleep(0.05)
        user.keybd_event(code, 0, 2, 0)
    finally:
        for modifier in reversed(modifiers):
            user.keybd_event(modifier, 0, 2, 0)
    time.sleep(0.25)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-shortcuts-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print(f"Artifacts: {root}", flush=True)
    checks = []

    def check(ok, name, **details):
        checks.append(dict(ok=bool(ok), name=name, **details))
        print(f"{'PASS' if ok else 'FAIL'} {name}", flush=True)
        if not ok:
            raise AssertionError(name)

    error = None
    try:
        for driver in ("hardware", "warp"):
            inputs = root / f"inputs-{driver}"
            inputs.mkdir()
            for index in range(1, 4):
                image = Image.new("RGB", (2400, 1800), (30 + index * 20, 75, 120))
                ImageDraw.Draw(image).rectangle((1180, 880, 1219, 919), fill=(255, 0, 0))
                image.save(inputs / f"00{index}.png")
            hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs.iterdir()}
            environment = {"JARKVIEWER_D3D_DRIVER": "warp"} if driver == "warp" else {}
            with Session(args.exe.resolve(), inputs / "002.png", root, driver, smooth=False,
                         one_to_one=True, no_ui=False, env_overrides=environment) as session:
                owner = session.hwnd

                def current(filename, index):
                    wait_for(lambda: filename in title(owner) and f"[{index}/3]" in title(owner),
                             f"expected {filename} at {index}, got {title(owner)}")
                    check(True, f"{driver}: {filename} 序号 {index}")

                current("002.png", 2)
                press(owner, 0xdb)  # [
                current("001.png", 1)
                press(owner, 0xdd)  # ]
                current("002.png", 2)
                press(owner, 0xdd)
                current("003.png", 3)
                press(owner, 0xdb)
                current("002.png", 2)
                # 原有方向键、PgUp/PgDn 翻页映射继续有效。
                for code, filename, index in [(0x25, "001.png", 1), (0x27, "002.png", 2),
                                               (0x21, "001.png", 1), (0x22, "002.png", 2)]:
                    press(owner, code)
                    current(filename, index)

                rect = wt.RECT()
                user.GetClientRect(owner, ct.byref(rect))
                center = (np.array([rect.right, rect.bottom]) - 1) / 2
                # 鼠标在偏心位置，防止把“以鼠标为锚”误当成键盘中心缩放。
                press(owner, ord("5"))  # 切图后从适应窗口切到 1:1，保证像素标记足够大。
                point = wt.POINT(180, 170)
                require_foreground(owner)
                user.ClientToScreen(owner, ct.byref(point))
                user.SetCursorPos(point.x, point.y)
                press(owner, ord("A"))
                press(owner, ord("S"))

                def marker(name):
                    pixels = capture_client(owner, session.directory / f"{name}.png")
                    red = (pixels[:, :, 0] > 220) & (pixels[:, :, 1] < 40) & (pixels[:, :, 2] < 40)
                    ys, xs = np.where(red)
                    if len(xs) < 500:
                        raise RuntimeError(f"marker not visible: {name}")
                    return np.array([xs, ys])

                before = marker("zoom-panned")
                check(np.all(np.abs(before.mean(axis=1) - center) > 40), f"{driver}: 缩放前两轴已平移")
                for code, shift, direction, name in [(0x26, False, 1, "up"), (0x28, False, -1, "down"),
                        (0xbb, False, 1, "equals"), (0xbd, False, -1, "minus"),
                        (0xbb, True, 1, "plus"), (0xbd, False, -1, "minus-after-plus"),
                        (0x6b, False, 1, "numpad-plus"), (0x6d, False, -1, "numpad-minus")]:
                    press(owner, code, shift=shift)
                    after = marker(f"zoom-{name}")
                    old_size, new_size = np.ptp(before, axis=1) + 1, np.ptp(after, axis=1) + 1
                    expected = center + (before.mean(axis=1) - center) * new_size / old_size
                    error_pixels = float(np.max(np.abs(after.mean(axis=1) - expected)))
                    check(np.all((new_size - old_size) * direction > 0) and error_pixels <= 4,
                          f"{driver}: {name} 缩放方向与窗口中心锚点", max_error=error_pixels)
                    before = after

                canvas = capture_client(owner, session.directory / "before-unbound.png")
                before_title = title(owner)
                for code, name in [(0x72, "F3"), (0x73, "F4")]:
                    press(owner, code)
                    after = capture_client(owner, session.directory / f"after-{name}.png")
                    check(title(owner) == before_title and user.GetForegroundWindow() == owner and
                          not modal_windows(session.proc.pid, owner) and
                          np.array_equal(canvas[16:-16, 16:-16], after[16:-16, 16:-16]),
                          f"{driver}: {name} 不打开工具或改变画布")

                press(owner, 0x70)  # F1 → 帮助
                child = wait_modal_window(session.proc.pid, owner)
                session.hwnd = child
                time.sleep(0.25)
                scale = user.GetDpiForWindow(child) / 96
                # 标题栏处无客户区悬停；避免标签悬停底色干扰默认页比对。
                def park_pointer():
                    require_foreground(child)
                    point = wt.POINT(round(300 * scale), -round(15 * scale))
                    user.ClientToScreen(child, ct.byref(point))
                    user.SetCursorPos(point.x, point.y)
                    time.sleep(0.15)

                park_pointer()
                help_default = capture_client(child, session.directory / "F1-default.png")
                select_settings_tab(child, 0)
                park_pointer()
                general = capture_client(child, session.directory / "general.png")
                select_settings_tab(child, 2)
                park_pointer()
                help_selected = capture_client(child, session.directory / "help-selected.png")
                area = np.s_[round(55 * scale):-round(20 * scale), round(20 * scale):-round(20 * scale)]
                check(np.array_equal(help_default[area], help_selected[area]) and
                      not np.array_equal(help_default[area], general[area]), f"{driver}: F1 默认打开帮助页")
                close_modal_window(child, owner)
                session.hwnd = owner

                for code, ctrl, name in [(0x71, False, "F2"), (ord("R"), True, "Ctrl-R")]:
                    press(owner, code, ctrl=ctrl)
                    child = wait_modal_window(session.proc.pid, owner)
                    session.hwnd = child
                    press(child, ord("A"), ctrl=True)
                    type_text(child, "cancelled[+]-")
                    capture_client(child, session.directory / f"rename-{name}.png")
                    press(child, 0x1b)
                    wait_for(lambda: user.GetForegroundWindow() == owner, "rename cancel did not restore owner")
                    session.hwnd = owner
                    current("002.png", 2)
                    check((inputs / "002.png").exists(), f"{driver}: {name} 可打开并取消重命名")

                press(owner, 0x71)
                child = wait_modal_window(session.proc.pid, owner)
                session.hwnd = child
                press(child, ord("A"), ctrl=True)
                new_stem = "002-[+]-renamed"
                type_text(child, new_stem)
                press(child, 0x0d)
                renamed = inputs / f"{new_stem}.png"
                wait_for(lambda: renamed.exists() and user.GetForegroundWindow() == owner, "F2 rename failed")
                session.hwnd = owner
                current(renamed.name, 2)
                check(not (inputs / "002.png").exists() and hashlib.sha256(renamed.read_bytes()).hexdigest() ==
                      hashes["002.png"], f"{driver}: F2 实际重命名成功且保留原文件字节")
                hashes[renamed.name] = hashes.pop("002.png")
                check({p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs.iterdir()} == hashes,
                      f"{driver}: 全部生成输入仅改变指定文件名")
            check(session.proc.returncode == 0, f"{driver}: 正常退出")
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"
        print(error, flush=True)
        traceback.print_exc()
    finally:
        report = dict(checks=checks, error=error, exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest())
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 1 if error or any(not item["ok"] for item in checks) else 0


if __name__ == "__main__":
    raise SystemExit(main())
