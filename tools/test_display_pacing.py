"""Capture real drag presents with PresentMon, including simulated display clocks.

All GUI interaction requires foreground ownership. A rate override changes only
the application deadline; it does not change the real display mode.
"""

import argparse
import csv
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, C, W, user, key, resize, title
import numpy as np
from PIL import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--presentmon", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--rates", nargs="+", default=["actual", "60", "320"])
    parser.add_argument("--resize", action="store_true", help="measure an audio player while its border is held in the Win32 sizing loop")
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-display-pacing-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    image = np.empty((2400, 3200, 3), np.uint8)
    image[:, :, 0] = (np.arange(3200, dtype=np.uint16)[None, :] // 13).astype(np.uint8)
    image[:, :, 1] = (np.arange(2400, dtype=np.uint16)[:, None] // 10).astype(np.uint8)
    image[:, :, 2] = 90
    Image.fromarray(image).save(root / "pan.png")
    if args.resize:
        from test_live_resize import generate, mouse_button, sizing
        media = generate(root)["music"]
    else:
        media = root / "pan.png"
    user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]
    results = []
    try:
        for rate in args.rates:
            if rate != "actual" and (not math.isfinite(float(rate)) or float(rate) <= 0):
                raise ValueError("rate must be actual or a positive frequency")
            env = {"JARKVIEWER_TEST_REFRESH_RATE": "" if rate == "actual" else rate}
            with Session(args.exe.resolve(), media, root, rate, no_ui=False,
                         one_to_one=not args.resize, env_overrides=env) as session:
                resize(session.hwnd, 1280, 720)
                if not args.resize and not title(session.hwnd).endswith("100%"):
                    key(session.hwnd, ord("5"))
                session.require_foreground()
                origin = W.POINT()
                user.ClientToScreen(session.hwnd, C.byref(origin))
                user.SetCursorPos(origin.x + 640, origin.y + 360)
                user.PostMessageW(session.hwnd, 0x200, 0, (360 << 16) | 640)
                time.sleep(.3)
                capture = root / f"{rate}.csv"
                with (root / f"{rate}-presentmon.txt").open("wb") as log:
                    recorder = subprocess.Popen([str(args.presentmon.resolve()), "--process_id", str(session.proc.pid),
                        "--output_file", str(capture), "--session_name", f"JvPacing-{session.proc.pid}",
                        "--timed", "7", "--terminate_after_timed", "--terminate_on_proc_exit", "--no_console_stats",
                        "--no_track_input", "--no_track_gpu", "--v1_metrics"], stdout=log, stderr=subprocess.STDOUT,
                        creationflags=subprocess.CREATE_NO_WINDOW)
                    resize_button_held = False
                    try:
                        time.sleep(1)
                        if recorder.poll() is not None:
                            raise RuntimeError("PresentMon could not start; see its log")
                        session.require_foreground()
                        if args.resize:
                            border = W.RECT()
                            user.GetWindowRect(session.hwnd, C.byref(border))
                            user.SetCursorPos(border.right - 3, border.bottom - 3)
                            mouse_button(session, True)
                            resize_button_held = True
                        else:
                            user.PostMessageW(session.hwnd, 0x201, 1, (360 << 16) | 640)
                        time.sleep(.1)
                        if args.resize and not sizing(session):
                            raise RuntimeError("real border drag did not enter the modal loop")
                        started = time.perf_counter()
                        events = 0
                        while time.perf_counter() - started < 5:
                            session.require_foreground()
                            elapsed = time.perf_counter() - started
                            if not args.resize:
                                x = 640 + int(180 * math.sin(elapsed * math.tau * 1.8))
                                y = 360 + int(70 * math.sin(elapsed * math.tau * 2.3))
                                user.SetCursorPos(origin.x + x, origin.y + y)
                                user.PostMessageW(session.hwnd, 0x200, 1, (y << 16) | x)
                            events += 1
                            time.sleep(max(0, started + events / 500 - time.perf_counter()))
                        recorder.wait(timeout=10)
                    finally:
                        if args.resize and resize_button_held:
                            mouse_button(session, False)
                        elif not args.resize:
                            user.PostMessageW(session.hwnd, 0x202, 0, (360 << 16) | 640)
                        if recorder.poll() is None:
                            recorder.wait(timeout=10)
                rows = [{k.lower(): v for k, v in row.items()} for row in
                        csv.DictReader(capture.open(encoding="utf-8-sig"))]
                intervals = [float(row["msbetweenpresents"]) for row in rows
                             if 0 < float(row["msbetweenpresents"]) < 100]
                displayed = [float(row["msbetweendisplaychange"]) for row in rows if row["dropped"] == "0"
                             and 0 < float(row["msbetweendisplaychange"]) < 100]
                if not intervals:
                    raise RuntimeError("no present events captured; capture is unverified")
                timing = (session.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                configured = re.findall(r"rate=([0-9.]+)Hz interval=([0-9.]+)ms", timing)
                if not configured:
                    raise RuntimeError("application did not report its display timing")
                target, interval = map(float, configured[-1])
                fps = 1000 / float(np.mean(intervals))
                result = dict(rate=rate, configured_hz=target, configured_interval_ms=interval,
                    mode="modal resize hold" if args.resize else "image pan",
                    submitted_fps=fps, displayed_fps=1000 / float(np.mean(displayed)) if displayed else None,
                    presents=len(rows), dropped=sum(row["dropped"] == "1" for row in rows),
                    within_clock_limit=fps <= target * 1.05, hardware_keeps_up=fps >= target * .9)
                results.append(result)
                print(json.dumps(result, indent=2), flush=True)
    finally:
        (root / "report.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if all(result["within_clock_limit"] for result in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
