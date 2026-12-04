"""Simulate unavailable graphics hardware with WARP; record actual CPU and frame rate.

Run with python -I. This restricts the application device; Windows/DWM still use
the desktop's adapter. All executable copies, settings, media and reports stay in TEMP.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, corpus, key, resize, title
import numpy as np


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--corpus", type=Path)
    parser.add_argument("--pipelines", nargs="+", choices=["auto", "shader", "cpu", "baseline"],
                        default=["auto"])
    parser.add_argument("--seconds", type=float, default=5)
    parser.add_argument("--benchmark-only", action="store_true")
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-nogpu-test-"))
    root.mkdir(parents=True, exist_ok=True)
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    data = corpus(args.corpus.resolve() if args.corpus else root / "corpus")
    for name, size, rate in [("720p30", "1280x720", 30), ("1080p60", "1920x1080", 60)]:
        video = data / f"{name}.mp4"
        if not video.exists():
            subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                            f"testsrc2=size={size}:rate={rate}:duration=30", "-an", "-c:v", "libx264",
                            "-preset", "ultrafast", "-crf", "24", "-pix_fmt", "yuv420p", str(video)],
                           check=True, timeout=180)
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                  logical_cpus=os.cpu_count(), corpus=str(data), checks=[], pipelines={})

    def check(name, passed, **metrics):
        report["checks"].append(dict(name=name, passed=bool(passed), **metrics))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {metrics}", flush=True)

    try:
        for pipeline in args.pipelines:
            env = {"JARKVIEWER_D3D_DRIVER": "hardware-unavailable" if pipeline == "auto" else "warp",
                   "JARKVIEWER_CPU_CANVAS": {"cpu": "1", "shader": "0"}.get(pipeline, "")}
            if pipeline == "baseline":
                env["JARKVIEWER_D3D_DRIVER"] = ""
            hardware = pipeline != "baseline"  # WARP must decline hardware decoding even when enabled
            results = {}
            report["pipelines"][pipeline] = results

            if not args.benchmark_only:
                with Session(exe, data / "fine-checker.png", root, f"{pipeline}-downscale",
                             smooth=False, env_overrides=env) as s:
                    resize(s.hwnd, 640, 480)
                    pixels = s.shot("downscale")[160:320, 240:400, 0]
                    check(f"{pipeline}: downscale antialiases with smoothing disabled",
                          105 < pixels.mean() < 150 and pixels.std() < 12,
                          mean=float(pixels.mean()), std=float(pixels.std()))
                    s.close()
                    log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                    if pipeline != "baseline":
                        check(f"{pipeline}: WARP is the actual device", "WARP software" in log)
                    if pipeline == "auto":
                        check("hardware failure falls back automatically", "模拟硬件设备不可用" in log)
                for smooth in (False, True):
                    with Session(exe, data / "checker.png", root, f"{pipeline}-enlarge-{smooth}",
                                 smooth=smooth, env_overrides=env) as s:
                        resize(s.hwnd, 960, 720)
                        pixels = s.shot("enlarge")[270:450, 360:600, 0]
                        middle = float(((pixels > 16) & (pixels < 239)).mean())
                        check(f"{pipeline}: enlargement follows smoothing={smooth}",
                              middle > .025 if smooth else middle < .01, intermediate_fraction=middle)
                with Session(exe, data / "checker.png", root, f"{pipeline}-100", one_to_one=True,
                             env_overrides=env) as s:
                    resize(s.hwnd, 640, 480)
                    pixels = s.shot("100")[220:260, 290:350, 0]
                    check(f"{pipeline}: 100% exact pixels", ((pixels > 5) & (pixels < 250)).mean() < .01
                          and (pixels < 5).mean() > .1 and (pixels > 250).mean() > .1)
                with Session(exe, data / "alpha.png", root, f"{pipeline}-alpha", env_overrides=env) as s:
                    resize(s.hwnd, 640, 640)
                    pixels = s.shot("checkerboard").astype(int)
                    patch = pixels[100:200, 100:200]
                    check(f"{pipeline}: transparent checkerboard retained",
                          (patch.max(axis=2) - patch.min(axis=2)).max() < 3 and
                          len(np.unique(patch[:, :, 0])) >= 2)
                    check(f"{pipeline}: alpha has no hidden green fringe",
                          (pixels[200:440, 200:440, 1] - pixels[200:440, 200:440, 2]).max() < 4)
                with Session(exe, data / "quadrants.png", root, f"{pipeline}-rotations", one_to_one=True,
                             env_overrides=env) as s:
                    resize(s.hwnd, 640, 480)
                    colors = np.array([[[255, 0, 0], [0, 255, 0]], [[0, 0, 255], [255, 255, 0]]])
                    for rotation in range(4):
                        width, height = (96, 128) if rotation & 1 else (128, 96)
                        pixels = s.shot(f"rotation-{rotation}")
                        sampled = np.array([[pixels[240-height//4, 320-width//4], pixels[240-height//4, 320+width//4]],
                                            [pixels[240+height//4, 320-width//4], pixels[240+height//4, 320+width//4]]])
                        check(f"{pipeline}: rotation {rotation*90} exact colors",
                              np.max(np.abs(sampled.astype(int)-np.rot90(colors, -rotation))) <= 2)
                        key(s.hwnd, ord("E"))

            with Session(exe, data / "fine-checker.png", root, f"{pipeline}-idle", no_ui=False,
                         env_overrides=env) as s:
                resize(s.hwnd, 1280, 720)
                results["idle_image"] = s.cpu(args.seconds)
                print(f"{pipeline} idle CPU: {results['idle_image']['all_cpu_percent']:.2f}%", flush=True)
            for name, fps in [("720p30", 30), ("1080p60", 60), ("4k60", 60)]:
                with Session(exe, data / f"{name}.mp4", root, f"{pipeline}-{name}", hardware=hardware,
                             no_ui=False, env_overrides=env) as s:
                    resize(s.hwnd, 1280, 720)
                    first = s.shot("playing-start")
                    playing = s.cpu(args.seconds)
                    last = s.shot("playing-end")
                    check(f"{pipeline}/{name}: video advances", np.abs(first.astype(float)-last).mean() > 1)
                    key(s.hwnd, 0x20)
                    paused = s.cpu(2)
                    resize(s.hwnd, 960, 540)
                    check(f"{pipeline}/{name}: paused resize renders video",
                          s.shot("paused-resize")[150:390, 200:760].std() > 20)
                    key(s.hwnd, 0x24)
                    check(f"{pipeline}/{name}: paused seek renders video", s.shot("seek-start").std() > 20)
                    s.close()
                    log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                    presentation = re.search(r"video_frames=(\d+) playing_ms=(\d+) paused_ms=(\d+) pts_ms=(\d+)", log)
                    presented_fps = 1000 * int(presentation[1]) / int(presentation[2]) if presentation and int(presentation[2]) else 0
                    totals = list(re.finditer(r"gpu_frames=(\d+) cpu_frames=(\d+) hw_readbacks=(\d+)", log))
                    total = max(totals, key=lambda match: int(match[2]), default=None)
                    check(f"{pipeline}/{name}: CPU decoding without hardware readback", total is not None and
                          int(total[1]) == 0 and int(total[2]) > 0 and int(total[3]) == 0)
                    if pipeline != "baseline":
                        check(f"{pipeline}/{name}: software adapter declines hardware decoding",
                              "WARP/software adapter" in log and "GPU direct d3d11va" not in log)
                    check(f"{pipeline}/{name}: no Present failure", "Present 失败" not in log)
                    results[name] = dict(playing=playing, paused=paused, source_fps=fps,
                                         presented_fps=presented_fps, frame_rate_ratio=presented_fps/fps,
                                         log=str(s.directory / "JarkViewer.log"))
                    print(f"{pipeline} {name}: CPU {playing['all_cpu_percent']:.2f}%, "
                          f"presented {presented_fps:.2f}/{fps} fps, paused CPU {paused['all_cpu_percent']:.2f}%", flush=True)
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if all(check["passed"] for check in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
