"""Actual-window regression for edge icons when a GPU image is otherwise idle.

Each case starts with all overlays hidden, so an unrelated repaint cannot hide
a missing presentation request. Executables, settings, images and captures use TEMP.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, key, resize, title, user
import numpy as np
from PIL import Image

user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]
user.SetForegroundWindow.argtypes = [W.HWND]
user.GetDpiForWindow.argtypes = [W.HWND]


def move(session, x, y):
    session.require_foreground()
    hwnd = session.hwnd
    point = W.POINT(x, y)
    if not user.ClientToScreen(hwnd, C.byref(point)):
        raise C.WinError(C.get_last_error())
    user.SetCursorPos(point.x, point.y)
    user.PostMessageW(hwnd, 0x0200, 0, ((y & 65535) << 16) | (x & 65535))
    time.sleep(.18)
    session.require_foreground()


def hide(session, width, height):
    move(session, width // 2, height // 2)


def click(session, x, y):
    move(session, x, y)
    hwnd = session.hwnd
    point = (y << 16) | x
    user.PostMessageW(hwnd, 0x0201, 1, point)
    user.PostMessageW(hwnd, 0x0202, 0, point)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"], default=["hardware", "warp"])
    parser.add_argument("--animated-only", action="store_true", help="only check the paused animation control bar")
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-edge-hover-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    data = root / "images"
    data.mkdir()
    for index, name in enumerate(("a", "b", "c")):
        Image.new("RGB", (1280, 800), (64 + index * 12, 90, 130)).save(data / f"{name}.png")
    animated = root / "animated"
    animated.mkdir()
    frames = [Image.new("RGB", (1280, 800), color) for color in ((90, 120, 160), (150, 80, 100))]
    frames[0].save(animated / "paused.gif", save_all=True, append_images=frames[1:], duration=1000, loop=0)
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **details):
        report["checks"].append(dict(name=name, passed=bool(passed), **details))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {details}", flush=True)

    def check_restored(session, case):
        cursor = W.POINT()
        user.GetCursorPos(C.byref(cursor))
        check(f"{case}: original cursor restored", not session.cursor_saved or
              (cursor.x, cursor.y) == (session.original_cursor.x, session.original_cursor.y))
        if session.original_foreground and user.IsWindow(session.original_foreground):
            check(f"{case}: original foreground restored", user.GetForegroundWindow() == session.original_foreground)

    try:
        for device in args.devices:
            for width, height in (() if args.animated_only else ((960, 600), (640, 640))):
                case = f"{device}-{width}x{height}"
                env = {"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else "",
                       "JARKVIEWER_CPU_CANVAS": ""}
                with Session(exe, data / "b.png", root, case, no_ui=False, env_overrides=env) as session:
                    resize(session.hwnd, width, height)
                    client = W.RECT()
                    user.GetClientRect(session.hwnd, C.byref(client))
                    width, height = client.right, client.bottom
                    scale = user.GetDpiForWindow(session.hwnd) / 96
                    icon_width = int(round(50 * scale))
                    for name, right, center, icon_height in (
                        ("rotate-left", False, .125, 50), ("previous", False, .5, 100),
                        ("print", False, .875, 50), ("rotate-right", True, .125, 50),
                        ("next", True, .5, 100), ("settings", True, .875, 50),
                    ):
                        hide(session, width, height)
                        baseline = session.shot(f"{name}-hidden")
                        x0 = width - icon_width if right else 0
                        pixels_high = int(round(icon_height * scale))
                        y0 = int(round(height * center - pixels_high / 2))
                        region = np.s_[y0:y0 + pixels_high, x0:x0 + icon_width]
                        move(session, width - 5 if right else 5, int(height * center))
                        shown = session.shot(f"{name}-shown")
                        delta = np.abs(shown[region].astype(float) - baseline[region])
                        check(f"{case}/{name}: idle hover shows icon", delta.mean() > 1 and
                              (delta.max(axis=2) > 12).sum() > 20, mean_delta=float(delta.mean()))
                        # Static top center has no animation bar; it must also clear the old icon.
                        move(session, width // 2, 5)
                        hidden = session.shot(f"{name}-left")
                        check(f"{case}/{name}: leaving hides icon",
                              np.abs(hidden[region].astype(float) - baseline[region]).mean() < .2)

                    hide(session, width, height)
                    baseline = session.shot("strip-hidden")
                    move(session, width // 2, height - 20)
                    strip = session.shot("strip-visible")
                    check(f"{case}: preview strip still appears",
                          np.abs(strip[height - int(100 * scale):].astype(float) -
                                 baseline[height - int(100 * scale):]).mean() > 2)
                    hide(session, width, height)
                    if width == 960:
                        click(session, 5, height // 2)
                        deadline = time.monotonic() + 5
                        while "a.png" not in title(session.hwnd) and time.monotonic() < deadline:
                            time.sleep(.05)
                        check(f"{case}: previous button still changes image", "a.png" in title(session.hwnd))
                        click(session, width - 5, height // 2)
                        deadline = time.monotonic() + 5
                        while "b.png" not in title(session.hwnd) and time.monotonic() < deadline:
                            time.sleep(.05)
                        check(f"{case}: next button still changes image", "b.png" in title(session.hwnd))
                check_restored(session, case)
            env = {"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else "",
                   "JARKVIEWER_CPU_CANVAS": ""}
            with Session(exe, animated / "paused.gif", root, f"{device}-paused-gif", no_ui=False,
                         env_overrides=env) as session:
                deadline = time.monotonic() + 10
                while "1280x800" not in title(session.hwnd) and time.monotonic() < deadline:
                    time.sleep(.05)
                key(session.hwnd, ord("K"))
                resize(session.hwnd, 960, 600)
                hide(session, 960, 600)
                baseline = session.shot("paused-hidden")
                time.sleep(1.1)  # longer than a frame delay, not just two shots within one frame
                unchanged = session.shot("paused-still")
                check(f"{device}: GIF is paused before hover", np.array_equal(baseline, unchanged))
                scale = user.GetDpiForWindow(session.hwnd) / 96
                left = int(round((960 - 200 * scale) / 2))
                region = np.s_[:int(round(50 * scale)), left:left + int(round(200 * scale))]
                move(session, 480, 5)
                shown = session.shot("paused-bar-shown")
                check(f"{device}: paused GIF hover shows control bar",
                      np.abs(shown[region].astype(float)-baseline[region]).mean() > 1)
                move(session, 480, 300)
                hidden = session.shot("paused-bar-hidden")
                check(f"{device}: leaving hides paused GIF bar", np.array_equal(baseline, hidden))
            check_restored(session, f"{device}-paused-gif")
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if all(item["passed"] for item in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
