"""Preserved media timestamps and skipping shared leading gaps regression.

Run with python -I. Generated media, executable/settings copies and reports stay
in TEMP. --real-media is opened read-only, with hashes checked before and after.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np
from test_gpu_rendering import Session, key, resize, title, user
from test_music_player import click, move


def fingerprint(path):
    stat = path.stat()
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(8 << 20), b""):
            digest.update(block)
    return dict(size=stat.st_size, modified_ns=stat.st_mtime_ns, sha256=digest.hexdigest())


def generate(root):
    cases = []
    for name, video, audio, video_delay, audio_delay, offset, suffix in (
        ("zero", True, True, 0, 0, 0, "mp4"),
        ("video-late", True, True, .1, 0, 10, "mp4"),
        ("audio-late", True, True, 0, .5, 10, "mp4"),
        ("video-only", True, False, 0, 0, 10, "mp4"),
        ("audio-only", False, True, 0, 0, 10, "m4a"),
        ("offset-mkv", True, True, 0, 0, 6, "mkv"),
        ("offset-webm", True, False, 0, 0, 6, "webm"),
        ("offset-mka", False, True, 0, 0, 6, "mka"),
    ):
        folder = root / name
        folder.mkdir()
        path = folder / (name + "." + suffix)
        command = ["ffmpeg", "-y", "-v", "error"]
        seconds = 2 if suffix in ("mkv", "webm", "mka") else 3
        if video:
            command += ["-f", "lavfi", "-i", f"testsrc2=s=320x180:r=30:d={seconds}"]
        if audio:
            command += ["-f", "lavfi", "-i", f"sine=frequency=660:sample_rate=48000:duration={seconds}"]
        if video:
            command += ["-vf", f"setpts=PTS+{video_delay}/TB", "-g", "30", "-pix_fmt", "yuv420p"]
            if suffix == "webm":
                command += ["-c:v", "libvpx-vp9", "-deadline", "realtime"]
            else:
                command += ["-c:v", "libx264", "-preset", "ultrafast", "-bf", "0"]
        if audio:
            codec = "pcm_s16le" if suffix in ("mkv", "mka") else "aac"
            command += ["-af", f"asetpts=PTS+{audio_delay}/TB", "-c:a", codec]
        command += ["-output_ts_offset", str(offset), str(path)]
        subprocess.run(command, check=True, capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
        cases.append(path)
    return cases


def reference(path):
    result = subprocess.run(["ffprobe", "-v", "error", "-read_intervals", "%+2", "-show_streams",
                             "-show_format", "-show_frames", "-show_entries",
                             "format=format_name,start_time,duration:stream=index,codec_type,start_time:"
                             "stream_disposition=attached_pic:frame=stream_index,pts_time",
                             "-of", "json", str(path)], capture_output=True, check=True,
                            creationflags=subprocess.CREATE_NO_WINDOW)
    data = json.loads(result.stdout)
    selected = [stream for stream in data["streams"] if stream["codec_type"] in ("video", "audio")
                and not stream.get("disposition", {}).get("attached_pic")]
    start = max(0, int(min(float(stream.get("start_time", 0)) for stream in selected)*1000+.0001))
    if data["format"]["format_name"] == "matroska,webm":
        # Container duration can already include the leading interval. Compare against packets.
        packet_result = subprocess.run(["ffprobe", "-v", "error", "-show_packets", "-show_entries",
                                        "packet=stream_index,pts_time,duration_time", "-of", "json", str(path)],
                                       capture_output=True, check=True, creationflags=subprocess.CREATE_NO_WINDOW)
        indices = {stream["index"] for stream in selected}
        packets = json.loads(packet_result.stdout)["packets"]
        end = round(1000 * max(float(packet["pts_time"]) + float(packet.get("duration_time", 0))
                               for packet in packets if packet["stream_index"] in indices and "pts_time" in packet))
    else:
        end = int((float(data["format"].get("start_time", 0))+float(data["format"]["duration"]))*1000+.0001)
    first = {}
    for stream in selected:
        pts = [float(frame["pts_time"]) for frame in data["frames"]
               if frame["stream_index"] == stream["index"] and "pts_time" in frame]
        first[stream["codec_type"]] = round(min(pts)*1000) if pts else -1
    return dict(start_ms=start, end_ms=end, video_pts_ms=first.get("video", -1), audio_pts_ms=first.get("audio", -1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--real-media", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-timeline-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    exe = args.exe.resolve()
    cases = generate(root)
    offset_mkv = next(path for path in cases if path.suffix == ".mkv")
    next_video = offset_mkv.with_name("zz-next.mp4")
    shutil.copy2(cases[0], next_video)
    original = fingerprint(args.real_media) if args.real_media else None
    if args.real_media:
        cases.append(args.real_media.resolve())
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])
    probe = root / "probe"
    probe.mkdir()
    shutil.copy2(exe, probe / "JarkViewer.exe")

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    try:
        for number, path in enumerate(cases):
            expected = reference(path)
            output = root / f"timeline-{number}.txt"
            result = subprocess.run([str(probe / "JarkViewer.exe"), "--probe", "--timeline-test", str(path),
                                     "--out", str(output)], cwd=probe, timeout=120,
                                    capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
            text = output.read_text(encoding="utf-8")
            match = re.search(r"timeline: start_ms=(-?\d+) end_ms=(-?\d+) video_pts_ms=(-?\d+) audio_pts_ms=(-?\d+)", text)
            check(f"{path.name}: native timeline controls", result.returncode == 0 and "FAIL" not in text,
                  report=str(output))
            if match:
                actual = dict(zip(expected, map(int, match.groups())))
                check(f"{path.name}: preserves ffprobe timestamps and timeline bounds",
                      all(abs(actual[k]-expected[k]) <= 2 for k in expected), actual=actual, expected=expected)
            else:
                check(f"{path.name}: native timing report present", False)

        for device in ("hardware", "warp"):
            path = cases[1]
            expected = reference(path)
            with Session(exe, path, root, device, no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                resize(session.hwnd, 1000, 720)
                key(session.hwnd, 32)
                move(session, 100, 70)
                paused = session.shot("paused-at-original-timestamp")
                height, width = paused.shape[:2]
                scale = user.GetDpiForWindow(session.hwnd)/96
                bar = round(50*scale)
                left, right = 3*bar, width-bar
                move(session, width//2, height-bar//2)
                template = session.shot("progress-template")
                played = template[height-3,left+2].astype(float)
                unplayed = template[height-3,right-2].astype(float)

                def position(image):
                    line = image[height-3,left:right].astype(float)
                    return float((np.linalg.norm(line-played, axis=1)<np.linalg.norm(line-unplayed, axis=1)).mean())

                click(session, left+2, height-bar//2)
                first = session.shot("clicked-leading-gap")
                floor = expected["start_ms"]/expected["end_ms"]
                check(f"{device}: progress click skips the leading gap", position(first) >= floor-.03)
                key(session.hwnd, 0x24)
                home = session.shot("home-skips-leading-gap")
                check(f"{device}: Home skips the leading gap", abs(position(home)-floor)<.03)
                key(session.hwnd, 32)
                key(session.hwnd, 0x25)
                rewind = session.shot("rewind-skips-leading-gap")
                check(f"{device}: rewind stays beyond the leading gap", position(rewind) >= floor-.03)

            mkv_reference = reference(offset_mkv)
            playback_seconds = (mkv_reference["end_ms"] - mkv_reference["start_ms"]) / 1000
            launched = time.monotonic()
            with Session(exe, offset_mkv, root, device+"-offset-mkv", no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                deadline = launched + playback_seconds + 2
                while time.monotonic() < deadline and not title(session.hwnd).startswith(next_video.name + " -"):
                    session.require_foreground()
                    time.sleep(.025)
                elapsed = time.monotonic() - launched
                check(f"{device}: nonzero MKV reaches next file at packet EOF",
                      title(session.hwnd).startswith(next_video.name + " -") and playback_seconds-.25 <= elapsed,
                      expected_seconds=playback_seconds, elapsed_seconds=round(elapsed, 3))

            if args.real_media:
                with Session(exe, args.real_media.resolve(), root, device+"-real", no_ui=False,
                             env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                    resize(session.hwnd, 1000, 720)
                    move(session, 100, 70)
                    time.sleep(2)
                    image = session.shot("real-picture-within-first-seconds")
                    h, w = image.shape[:2]
                    area = image[round(h*.25):round(h*.65), round(w*.2):round(w*.8)]
                    check(f"{device}: real 4K picture appears without ten-second wait",
                          area.mean()>15 and area.std()>10, mean=float(area.mean()), std=float(area.std()))
    finally:
        if args.real_media:
            check("real media bytes and modification time unchanged", original == fingerprint(args.real_media))
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(root, flush=True)
    if not all(item["passed"] for item in report["checks"]):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
