"""Check real Windows taskbar playback progress with an isolated player.

Run with python -I. Media, settings, executable copies and screenshots stay in
TEMP. A visible Windows taskbar and an interactive desktop are required.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import time
import wave

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np
from PIL import ImageGrab
from test_gpu_rendering import Session, focus_window, key, resize, title, user
from test_music_player import click

user.FindWindowW.argtypes = [W.LPCWSTR, W.LPCWSTR]
user.FindWindowW.restype = W.HWND
user.GetWindowRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
user.ShowWindow.argtypes = [W.HWND, C.c_int]
user.RegisterWindowMessageW.argtypes = [W.LPCWSTR]
user.RegisterWindowMessageW.restype = W.UINT


def yellow(image):
    rgb = image.astype(int)
    return (rgb[:, :, 0] > 150) & (rgb[:, :, 1] > 110) & (
        np.minimum(rgb[:, :, 0], rgb[:, :, 1]) - rgb[:, :, 2] > 70)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"],
                        default=["hardware", "warp"])
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-taskbar-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    media = root / "media"
    media.mkdir()
    for name in ("a.wav", "b.wav"):
        with wave.open(str(media / name), "wb") as output:
            output.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
            output.writeframes(bytes(48000 * 4 * 20))
    broken = root / "broken"
    broken.mkdir()
    (broken / "bad.wav").write_bytes(b"intentionally invalid media")
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])
    print(f"Report: {root / 'report.json'}", flush=True)

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    try:
        for device in args.devices:
            environment = {"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}
            with Session(exe, media / "a.wav", root, device, no_ui=False,
                         env_overrides=environment) as session:
                resize(session.hwnd, 1000, 720)
                taskbar = user.FindWindowW("Shell_TrayWnd", None)
                rect = W.RECT()
                if not taskbar or not user.GetWindowRect(taskbar, C.byref(rect)):
                    raise RuntimeError("Windows taskbar is unavailable")

                def shot(name, minimized=False):
                    if not minimized:
                        session.require_foreground()
                    image = ImageGrab.grab(bbox=(rect.left, rect.top, rect.right, rect.bottom))
                    image.save(session.directory / f"taskbar-{name}.png")
                    return np.asarray(image)

                scale = user.GetDpiForWindow(session.hwnd) / 96
                bar = 50 * scale

                def seek(ratio):
                    click(session, round(4 * bar + (1000 - 5 * bar) * ratio), round(720 - bar / 2))
                    time.sleep(.4)  # Allow Shell's progress animation to settle.

                initial = shot("initial")
                key(session.hwnd, 32)
                seek(.95)
                paused95 = shot("paused-95")
                # Locate the player's new yellow fill; static app icons are unchanged.
                changed = np.max(np.abs(paused95.astype(int) - initial.astype(int)), axis=2) > 25
                ys, xs = np.where(yellow(paused95) & changed)
                check(f"{device}: paused media has yellow taskbar progress", len(xs) > 0)
                if not len(xs):
                    raise RuntimeError("player progress is not visible on the taskbar")
                region = np.s_[max(0, int(ys.min()) - 1):min(paused95.shape[0], int(ys.max()) + 2),
                               max(0, int(xs.min()) - 2):min(paused95.shape[1], int(xs.max()) + 8)]
                seek(.6)
                paused60 = shot("paused-60")
                filled95 = int(yellow(paused95[region]).sum())
                filled60 = int(yellow(paused60[region]).sum())
                check(f"{device}: seek changes the taskbar fill", 0 < filled60 < filled95 * .85,
                      filled60=filled60, filled95=filled95)
                time.sleep(.7)
                frozen = shot("paused-frozen")
                check(f"{device}: paused progress stays frozen", np.array_equal(paused60[region], frozen[region]))
                session.require_foreground()
                message = user.RegisterWindowMessageW("TaskbarButtonCreated")
                if not message or not user.PostMessageW(session.hwnd, message, 0, 0):
                    raise C.WinError(C.get_last_error())
                time.sleep(.4)
                recreated = shot("recreated")
                check(f"{device}: button recreation restores paused progress",
                      np.array_equal(paused60[region], recreated[region]))
                key(session.hwnd, 32)
                resumed = shot("resumed")
                check(f"{device}: resume clears the yellow state", not yellow(resumed[region]).any())
                session.require_foreground()
                user.ShowWindow(session.hwnd, 6)  # Intentional SW_MINIMIZE; no input while minimized.
                time.sleep(.5)  # Foreground handoff completes after the minimize animation.
                foreground = user.GetForegroundWindow()
                try:
                    minimized_a = shot("minimized-a", minimized=True)
                    time.sleep(2.5)
                    minimized_b = shot("minimized-b", minimized=True)
                finally:
                    if user.GetForegroundWindow() != foreground:
                        session.focus_lost = True
                        raise RuntimeError("foreground changed during minimize test; stopping interaction")
                    user.ShowWindow(session.hwnd, 9)
                    if not focus_window(session.hwnd):
                        raise RuntimeError("cannot restore the test window's foreground")
                key(session.hwnd, 36)  # Home
                home = shot("home")
                seek(.8)
                key(session.hwnd, 35)  # End -> automatic next file
                next_file = shot("next")
                check(f"{device}: automatic playback opens the next file", title(session.hwnd).startswith("b.wav -"))
                seek(.8)
                key(session.hwnd, 35)  # Last item EOF -> clear progress
                time.sleep(.4)
                ended = shot("end")

                def progress_pixels(image):
                    rgb = image[region].astype(int)
                    return int((rgb.max(axis=2) - rgb.min(axis=2) > 45).sum())

                minimized_start, minimized_end = progress_pixels(minimized_a), progress_pixels(minimized_b)
                check(f"{device}: minimized playback continues updating progress", minimized_end > minimized_start,
                      before=minimized_start, after=minimized_end)
                check(f"{device}: Home resets progress", progress_pixels(home) < progress_pixels(resumed) * .3)
                check(f"{device}: same-duration next file resets progress", progress_pixels(next_file) < progress_pixels(resumed) * .3)
                key(session.hwnd, 32)
                seek(.6)
                replay = shot("replay")
                check(f"{device}: replay restores progress", progress_pixels(replay) > 0)
                session.close()
                log = (session.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                check(f"{device}: taskbar calls succeed", "任务栏进度初始化失败" not in log and "任务栏进度更新失败" not in log)

            with Session(exe, broken / "bad.wav", root, f"{device}-broken", no_ui=False,
                         env_overrides=environment) as session:
                resize(session.hwnd, 1000, 720)
                session.require_foreground()
                image = ImageGrab.grab(bbox=(rect.left, rect.top, rect.right, rect.bottom))
                image.save(session.directory / "taskbar-broken.png")
                # With uncombined buttons, the longer filename can move the taskbar
                # icon. Compare the cleared indicator after allowing that translation.
                failed = np.asarray(image).astype(int)
                cleared = ended[region].astype(int)
                left = region[1].start
                width = cleared.shape[1]
                difference = min(float(np.abs(cleared - failed[region[0], x:x + width]).mean())
                                 for x in range(max(0, left - 100), min(failed.shape[1] - width, left + 100) + 1))
                check(f"{device}: EOF matches a fresh failed file with no progress",
                      progress_pixels(resumed) > 0 and difference < 6, mean_rgb_difference=difference)
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 0 if report["checks"] and all(item["passed"] for item in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
