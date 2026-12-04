"""EXIF actions must repaint idle pictures without another mouse/resize event."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, resize, title, user
import numpy as np
from PIL import Image

user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]


def move(session, x, y):
    session.require_foreground()
    point = W.POINT(x, y)
    user.ClientToScreen(session.hwnd, C.byref(point))
    user.SetCursorPos(point.x, point.y)
    user.PostMessageW(session.hwnd, 0x200, 0, (y << 16) | x)
    time.sleep(.1)
    session.require_foreground()


def toggle(session, action):
    session.require_foreground()
    if action == "middle":
        user.PostMessageW(session.hwnd, 0x207, 0x10, (360 << 16) | 640)
        user.PostMessageW(session.hwnd, 0x208, 0, (360 << 16) | 640)
    else:
        key = 9 if action == "TAB" else ord("I")
        user.PostMessageW(session.hwnd, 0x100, key, 0)
        user.PostMessageW(session.hwnd, 0x101, key, 0)
    # No mouse move or explicit WM_PAINT to rescue a missing presentation request.
    time.sleep(.18)


def wheel(session, x, y, delta):
    session.require_foreground()
    point = W.POINT(x, y)
    user.ClientToScreen(session.hwnd, C.byref(point))
    user.PostMessageW(session.hwnd, 0x20a, (delta & 65535) << 16,
                      ((point.y & 65535) << 16) | (point.x & 65535))
    time.sleep(.18)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"], default=["hardware", "warp"])
    parser.add_argument("--rates", nargs="+", default=["60", "320"])
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-exif-refresh-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    image = np.empty((1000, 1600, 3), dtype=np.uint8)
    image[:, :, 0] = np.arange(1600, dtype=np.uint16)[None, :] // 7
    image[:, :, 1] = np.arange(1000, dtype=np.uint16)[:, None] // 5
    image[:, :, 2] = 130
    exif = Image.Exif()
    exif[271] = "Refresh test camera"
    exif[272] = "Idle EXIF regression"
    exif[37510] = b"ASCII\x00\x00\x00" + "\n".join(f"Line {i:03}: metadata scroll contents" for i in range(100)).encode()
    image_path = root / "metadata.jpg"
    Image.fromarray(image).save(image_path, quality=98, exif=exif)
    report = dict(checks=[])

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    try:
        for device in args.devices:
            for rate in args.rates:
                case = f"{device}-{rate}Hz"
                env = {"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else "",
                       "JARKVIEWER_TEST_REFRESH_RATE": rate}
                with Session(args.exe.resolve(), image_path, root, case, no_ui=False, env_overrides=env) as session:
                    resize(session.hwnd, 1280, 720)
                    move(session, 640, 360)
                    baseline = session.shot("initial-hidden")
                    panel = np.s_[25:695, 25:305]
                    for action in ("TAB", "I", "middle"):
                        toggle(session, action)
                        shown = session.shot(f"{action}-shown")
                        difference = float(np.abs(shown[panel].astype(float) - baseline[panel]).mean())
                        check(f"{case}/{action}: idle action shows EXIF immediately", difference > 5, mean_delta=difference)
                        toggle(session, action)
                        hidden = session.shot(f"{action}-hidden")
                        check(f"{case}/{action}: action hides EXIF immediately",
                              np.abs(hidden[panel].astype(float) - baseline[panel]).mean() < .5)
                    toggle(session, "I")
                    move(session, 160, 400)
                    before = session.shot("before-scroll")
                    before_title = title(session.hwnd)
                    wheel(session, 160, 400, -120)
                    after = session.shot("after-scroll")
                    check(f"{case}: wheel scrolls EXIF text",
                          np.abs(before[200:680, 25:305].astype(float) - after[200:680, 25:305]).mean() > 1)
                    check(f"{case}: EXIF wheel does not zoom canvas", title(session.hwnd) == before_title)
                    move(session, 640, 360)
                    previous_zoom = re.findall(r"\d+%", title(session.hwnd))[-1]
                    wheel(session, 640, 360, 120)
                    check(f"{case}: canvas wheel updates zoom immediately",
                          re.findall(r"\d+%", title(session.hwnd))[-1] != previous_zoom)
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if all(result["passed"] for result in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
