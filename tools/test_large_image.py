"""Measure original-image opening and zoom/pan responsiveness using an isolated exe.

Run with python -I. The input is read-only; settings, logs and screenshots stay in TEMP.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import time

import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, title, user, MemoryInfo, psapi


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--size", required=True, help="Original dimensions, e.g. 43890x38875")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--warp", action="store_true")
    parser.add_argument("--expect-single-decode", action="store_true")
    parser.add_argument("--no-smoothing", action="store_true", help="Compare nearest-neighbour enlargement")
    parser.add_argument("--enlarge", action="store_true", help="Also test 200%%/400%% and enlarged panning")
    parser.add_argument("--enlarge-only", action="store_true", help="Skip the low-zoom sequence")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-large-image-"))
    root.mkdir(parents=True, exist_ok=True)
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    image = args.image.resolve()
    before = image.stat()
    digest = hashlib.sha256(image.read_bytes()).hexdigest()
    # Avoid unrelated multi-gigapixel neighbours affecting this single-image comparison.
    input_dir = root / "input"
    input_dir.mkdir(exist_ok=True)
    isolated_image = input_dir / image.name
    shutil.copy2(image, isolated_image)
    # Session's exe isolation must also protect the legacy migration location.
    (root / "appdata").mkdir(exist_ok=True)
    report = dict(image=str(image), input_sha256=digest, warp=args.warp,
                  smoothing_enabled=not args.no_smoothing, zooms=[])
    original_appdata = os.environ.get("APPDATA")
    os.environ["APPDATA"] = str(root / "appdata")
    try:
        start = time.monotonic()
        env = {"JARKVIEWER_STARTUP_TRACE": str(root / "startup.txt"),
               "JARKVIEWER_D3D_DRIVER": "", "JARKVIEWER_CPU_CANVAS": ""}
        if args.warp:
            env["JARKVIEWER_D3D_DRIVER"] = "hardware-unavailable"
        with Session(args.exe.resolve(), isolated_image, root, "viewer", smooth=not args.no_smoothing,
                     no_ui=False, env_overrides=env) as s:
            deadline = start + args.timeout
            # The filename itself can contain the dimensions; require the metadata suffix.
            original_size = re.compile(r"\s" + re.escape(args.size) + r"\s\(")
            while not original_size.search(title(s.hwnd)):
                s.require_foreground()
                if s.proc.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"original image did not become ready: {title(s.hwnd)}")
                time.sleep(.05)
            report["initial_title"] = title(s.hwnd)
            s.shot("fit")
            report["open_seconds"] = time.monotonic() - start
            print(f"Original image ready in {report['open_seconds']:.3f}s", flush=True)
            # Exercise low zooms where an oversized source previously needed full-image scans.
            # Wait for the final target, including levels sharing an integer title percentage.
            width, height = map(int, args.size.split("x"))
            client = W.RECT()
            user.GetClientRect(s.hwnd, C.byref(client))
            base = 1 << 16
            fit = min(client.right * base // width, client.bottom * base // height)
            levels = sorted({int((1 << power) * 1.148698354997035 ** step)
                             for power in range(10, 23) for step in range(5) if power < 22 or step == 0} | {fit})
            zoom_index = levels.index(fit)
            steps = [(ord("5"), 1)] if args.enlarge_only else [(0x26, 3)] * 8 + [(ord("5"), 1)]
            if args.enlarge or args.enlarge_only:
                steps += [(0x26, 5), (0x26, 5), (0x28, 5), (0x28, 5)]
            for index, (vk, count) in enumerate(steps):
                s.require_foreground()
                old = title(s.hwnd)
                begin = time.monotonic()
                if vk == 0x26:
                    zoom_index = min(zoom_index + count, len(levels) - 1)
                elif vk == 0x28:
                    zoom_index = max(zoom_index - count, 0)
                else:
                    zoom_index = levels.index(base)
                expected_percent = levels[zoom_index] * 100 // base
                for _ in range(count):
                    user.PostMessageW(s.hwnd, 0x0100, vk, 0)
                    user.PostMessageW(s.hwnd, 0x0101, vk, 0)
                last, stable = old, begin
                deadline = begin + args.timeout
                while True:
                    s.require_foreground()
                    current, now = title(s.hwnd), time.monotonic()
                    if current != last:
                        last, stable = current, now
                    if re.search(r"\s" + str(expected_percent) + r"%$", current) and now - stable >= .15:
                        break
                    if now >= deadline:
                        raise RuntimeError(f"zoom did not settle: {old} -> {current}")
                    time.sleep(.02)
                s.shot(f"zoom-{index}")
                elapsed = time.monotonic() - begin
                report["zooms"].append(dict(key=vk, count=count, seconds=elapsed, title=current))
                print(f"Zoom {index}: {elapsed:.3f}s {current}", flush=True)
                if expected_percent == 400 and (args.enlarge or args.enlarge_only):
                    before_enlarged_pan = s.shot("enlarged-before-pan")
                    begin_pan = time.monotonic()
                    for _ in range(20):
                        s.require_foreground()
                        user.PostMessageW(s.hwnd, 0x0100, ord("D"), 0)
                        user.PostMessageW(s.hwnd, 0x0101, ord("D"), 0)
                        time.sleep(.05)
                    time.sleep(.3)
                    after_enlarged_pan = s.shot("enlarged-after-pan")
                    report["enlarged_pan_seconds"] = time.monotonic() - begin_pan
                    report["enlarged_pan_pixel_change"] = float(np.abs(
                        before_enlarged_pan.astype(float) - after_enlarged_pan).mean())
                    for _ in range(20):
                        s.require_foreground()
                        user.PostMessageW(s.hwnd, 0x0100, ord("A"), 0)
                        user.PostMessageW(s.hwnd, 0x0101, ord("A"), 0)
                        time.sleep(.05)
                    time.sleep(.3)
            # Pan at 100% and check pixels actually move.
            time.sleep(.2)
            before_pan = s.shot("before-pan")
            start_cpu = time.monotonic()
            for _ in range(20):
                s.require_foreground()
                user.PostMessageW(s.hwnd, 0x0100, ord("D"), 0)
                user.PostMessageW(s.hwnd, 0x0101, ord("D"), 0)
                time.sleep(.05)
            time.sleep(.3)
            after_pan = s.shot("after-pan")
            report["pan_seconds"] = time.monotonic() - start_cpu
            report["pan_pixel_change"] = float(np.abs(before_pan.astype(float) - after_pan).mean())
            report["pan_passed"] = report["pan_pixel_change"] > .1
            memory = MemoryInfo(cb=C.sizeof(MemoryInfo))
            if not psapi.GetProcessMemoryInfo(W.HANDLE(int(s.proc._handle)), C.byref(memory), memory.cb):
                raise C.WinError(C.get_last_error())
            report["working_set_bytes"] = memory.working_set
            report["peak_working_set_bytes"] = memory.peak_working_set
            s.close()
            log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
            report["gpu_uploads"] = len(re.findall("GPU 画布：上传源图", log))
            report["full_decode_count"] = len(re.findall(r"loading: ", log))
            report["decoded_thumbnail_provided"] = "巨幅缩略图：复用已解码显示层级" in log
            report["warp_verified"] = "WARP software" in log and "模拟硬件设备不可用" in log
            report["cpu_canvas_verified"] = "D3D11 画布路径：CPU canvas" in log
            report["persisted_smoothing_flag"] = bool((s.directory / "JarkViewer.db").read_bytes()[1210])
            if report["persisted_smoothing_flag"] != report["smoothing_enabled"]:
                raise RuntimeError("smoothing setting was not retained")
            if args.warp and not (report["warp_verified"] and report["cpu_canvas_verified"]):
                raise RuntimeError("hardware-unavailable simulation did not use WARP + CPU canvas")
            if args.expect_single_decode and report["full_decode_count"] != 1:
                raise RuntimeError("thumbnail fallback decoded the full image again")
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        after = image.stat()
        report["input_unchanged"] = before.st_mtime_ns == after.st_mtime_ns and before.st_size == after.st_size \
            and digest == hashlib.sha256(image.read_bytes()).hexdigest()
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        if original_appdata is None:
            os.environ.pop("APPDATA", None)
        else:
            os.environ["APPDATA"] = original_appdata
        print(f"Report: {root / 'report.json'}", flush=True)
    passed = report.get("pan_passed") and report["input_unchanged"]
    if args.enlarge or args.enlarge_only:
        passed = passed and report.get("enlarged_pan_pixel_change", 0) > .1
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
