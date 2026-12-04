"""Real Win32 border-drag regression; captures are taken before mouse release.

Uses foreground-protected input and screen captures that do not send WM_PAINT.
Executable copies, settings, generated media and reports stay in TEMP.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, key, resize, user
import numpy as np
from PIL import Image, ImageDraw, ImageGrab


class MouseInput(C.Structure):
    _fields_ = [("dx", W.LONG), ("dy", W.LONG), ("data", W.DWORD),
                ("flags", W.DWORD), ("time", W.DWORD), ("extra", C.c_size_t)]


class Input(C.Structure):
    _fields_ = [("type", W.DWORD), ("mouse", MouseInput)]


class GuiInfo(C.Structure):
    _fields_ = [("size", W.DWORD), ("flags", W.DWORD)] + [
        (name, W.HWND) for name in ("active", "focus", "capture", "menu", "move", "caret")
    ] + [("rect", W.RECT)]


user.SendInput.argtypes = [W.UINT, C.POINTER(Input), C.c_int]
user.GetGUIThreadInfo.argtypes = [W.DWORD, C.POINTER(GuiInfo)]
user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]
user.GetDpiForWindow.argtypes = [W.HWND]


def mouse_button(session, down):
    if down:
        session.require_foreground()
    event = Input(type=0, mouse=MouseInput(flags=2 if down else 4))
    if user.SendInput(1, C.byref(event), C.sizeof(Input)) != 1:
        raise C.WinError(C.get_last_error())


def sizing(session):
    owner = W.DWORD()
    thread = user.GetWindowThreadProcessId(session.hwnd, C.byref(owner))
    info = GuiInfo(size=C.sizeof(GuiInfo))
    if not user.GetGUIThreadInfo(thread, C.byref(info)):
        raise C.WinError(C.get_last_error())
    return bool(info.flags & 2) and info.move == session.hwnd


def screen(session, name):
    session.require_foreground()
    rect = W.RECT()
    user.GetClientRect(session.hwnd, C.byref(rect))
    origin = W.POINT()
    user.ClientToScreen(session.hwnd, C.byref(origin))
    image = ImageGrab.grab(bbox=(origin.x, origin.y, origin.x + rect.right, origin.y + rect.bottom),
                           all_screens=True)
    image.save(session.directory / f"{name}.png")
    return np.asarray(image.convert("RGB"))


def generate(root):
    source = Image.new("RGB", (1400, 900), (36, 40, 45))
    ImageDraw.Draw(source).ellipse((450, 200, 950, 700), fill=(220, 40, 60))
    source.save(root / "image.png")
    cover = Image.new("RGB", (640, 480), (220, 40, 60))
    ImageDraw.Draw(cover).rectangle((330, 90, 410, 170), fill=(250, 240, 210))
    cover.save(root / "cover.jpg")

    def ffmpeg(*args):
        subprocess.run(["ffmpeg", "-y", "-v", "error", *map(str, args)], check=True,
                       capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)

    ffmpeg("-f", "lavfi", "-i", "aevalsrc=0.15*(0.6+0.4*sin(2*PI*t))*sin(2*PI*440*t):s=48000:d=30",
           "-i", root / "cover.jpg", "-map", "0:a", "-map", "1:v", "-c:v", "mjpeg",
           "-disposition:v", "attached_pic", root / "music.mp3")
    ffmpeg("-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=30", "-c:v", "libx264", "-preset",
           "ultrafast", "-pix_fmt", "yuv420p", root / "video.mp4")
    return {"image": root / "image.png", "music": root / "music.mp3", "video": root / "video.mp4"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"], default=["hardware", "warp"])
    parser.add_argument("--rates", nargs="+", default=["60", "320"])
    parser.add_argument("--kinds", nargs="+", choices=["music", "video", "image"], default=["music", "video", "image"])
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = Path(tempfile.mkdtemp(prefix="jv-live-resize-"))
    media = generate(root)
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **details):
        report["checks"].append(dict(name=name, passed=bool(passed), **details))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {details}", flush=True)

    try:
        for device in args.devices:
            for rate in args.rates:
                for kind in args.kinds:
                    case = f"{device}-{rate}-{kind}"
                    with Session(exe, media[kind], root, case, no_ui=False,
                                 env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else "",
                                                "JARKVIEWER_TEST_REFRESH_RATE": rate}) as session:
                        resize(session.hwnd, 1000, 720)
                        if kind != "image":
                            key(session.hwnd, 32)
                            key(session.hwnd, ord("I"))
                        baseline = screen(session, "initial")
                        rect = W.RECT()
                        user.GetWindowRect(session.hwnd, C.byref(rect))
                        x, y = rect.right - 3, rect.bottom - 3
                        session.require_foreground()
                        user.SetCursorPos(x, y)
                        mouse_button(session, True)
                        held = True
                        try:
                            time.sleep(.15)
                            check(f"{case}: entered actual Win32 sizing loop", sizing(session))
                            if not sizing(session):
                                raise RuntimeError("border drag did not enter the modal sizing loop")
                            for step, (dx, dy) in enumerate(((-220, -130), (-80, 60), (-170, -70))):
                                session.require_foreground()
                                user.SetCursorPos(x + dx, y + dy)
                                time.sleep(.3)
                                snap = screen(session, f"held-{step}")
                                check(f"{case}: dimensions change before release",
                                      snap.shape != baseline.shape and sizing(session), size=list(snap.shape))
                            last = screen(session, "last-held-paused")
                            if kind == "music":
                                bar = round(50 * user.GetDpiForWindow(session.hwnd) / 96)
                                # Stay clear of Windows 11's rounded window corners.
                                column = last.shape[1] - 40
                                bottom = last[-5, column].astype(float)
                                rows = np.all(np.abs(last[:, column].astype(float) - bottom) < 6, axis=1)
                                height = 0
                                for value in rows[::-1]:
                                    if not value:
                                        break
                                    height += 1
                                check(f"{case}: progress control keeps its DPI height during drag",
                                      abs(height - bar) <= 3, actual=height, expected=bar)
                            mouse_button(session, False)
                            held = False
                            time.sleep(.25)
                            after = screen(session, "released-paused")
                            difference = float(np.abs(last.astype(float) - after).mean()) if last.shape == after.shape else 999
                            check(f"{case}: held layout already matches released layout", difference < .7,
                                  pixel_delta=difference)
                        finally:
                            if held:
                                # Release our synthetic button without moving the cursor;
                                # never continue a drag after foreground ownership is lost.
                                mouse_button(session, False)

                        if kind != "image":
                            key(session.hwnd, 32)
                            user.GetWindowRect(session.hwnd, C.byref(rect))
                            session.require_foreground()
                            user.SetCursorPos(rect.right-3, rect.bottom-3)
                            mouse_button(session, True)
                            try:
                                time.sleep(.15)
                                check(f"{case}: playing resize enters modal loop", sizing(session))
                                first = screen(session, "held-playing-a")
                                time.sleep(.55)
                                second = screen(session, "held-playing-b")
                                delta = float(np.abs(first.astype(float) - second).mean())
                                check(f"{case}: playback/animation continues while border is held", delta > .02,
                                      pixel_delta=delta)
                            finally:
                                mouse_button(session, False)
                            key(session.hwnd, 32)
                        check(f"{case}: process remains alive", session.proc.poll() is None)
                        if kind == "image" and rate == "320":
                            # Keep the app's timer pump active while closing, without
                            # a system sizing loop canceling itself on loss of focus.
                            session.require_foreground()
                            user.PostMessageW(session.hwnd, 0x231, 0, 0)  # WM_ENTERSIZEMOVE
                            time.sleep(.08)
                            session.close()
                            check(f"{case}: closing with an active timer reclaims callbacks", session.proc.returncode == 0)
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if report["checks"] and all(x["passed"] for x in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
