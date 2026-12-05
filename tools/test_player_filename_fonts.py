"""Verify Thai filenames render as distinct glyphs in the actual player list.

Run with python -I; all media, executable copies, settings and screenshots stay
in TEMP. --media is read-only and copied before opening a GUI window.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np
from test_gpu_rendering import Session, key, resize, user
from test_music_player import click, move


def fingerprint(path):
    stat = path.stat()
    return dict(size=stat.st_size, modified_ns=stat.st_mtime_ns,
                sha256=hashlib.sha256(path.read_bytes()).hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--media", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-filename-fonts-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    folder = root / "media"
    folder.mkdir()
    exact_name = "พร จันทพร - ปูหนีบอีปิ (Cut Ver.).mp3"
    original = fingerprint(args.media) if args.media else None
    source = folder / exact_name
    if args.media:
        shutil.copy2(args.media, source)
    else:
        subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                        "sine=frequency=440:duration=60", str(source)], check=True,
                       capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
    # Without a Thai font these two equal-length labels become exactly the same
    # sequence of fallback glyphs. Pixel comparison detects that in the real UI.
    shutil.copy2(source, folder / "กกก.mp3")
    shutil.copy2(source, folder / "มมม.mp3")
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    try:
        for device in ("hardware", "warp"):
            with Session(exe, source, root, device, no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                resize(session.hwnd, 1000, 720)
                key(session.hwnd, 32)
                key(session.hwnd, ord("L"))
                move(session, 100, 70)
                image = session.shot("thai-filenames")
                height, width = image.shape[:2]
                scale = user.GetDpiForWindow(session.hwnd) / 96
                sidebar = min(round(280*scale), width*.4)
                x = round(width-sidebar+26*scale)
                header, row = round(40*scale), round(32*scale)
                label_width = round(110*scale)
                masks = []
                for index in (0, 2):
                    area = image[header+index*row:header+(index+1)*row, x:x+label_width]
                    masks.append(np.all(area > 185, axis=2))
                difference = int(np.count_nonzero(masks[0] != masks[1]))
                check(f"{device}: Thai letters render distinctly instead of fallback boxes",
                      difference > 20*scale*scale, different_pixels=difference)
                move(session, width-round(sidebar/2), header+row+row//2)
                tooltip = session.shot("thai-full-name-tooltip")
                check(f"{device}: full-name tooltip appears", np.count_nonzero(image != tooltip) > 100)
                bar = round(50*scale)
                click(session, bar//2, height-bar//2)  # กกก.mp3
                move(session, 100, 70)
                first = session.shot("thai-audio-name-ko-kai")
                click(session, round(2.5*bar), height-bar//2)
                click(session, round(2.5*bar), height-bar//2)  # มมม.mp3
                move(session, 100, 70)
                second = session.shot("thai-audio-name-mo-ma")
                # The caption area is below the spectrum; both names have three
                # Thai letters and the same extension, so missing glyphs match.
                left_width = round(width-sidebar)
                first_text = np.all(first[round(height*.75):height-bar, :left_width] > 185, axis=2)
                second_text = np.all(second[round(height*.75):height-bar, :left_width] > 185, axis=2)
                difference = int(np.count_nonzero(first_text != second_text))
                check(f"{device}: audio canvas also renders distinct Thai letters",
                      difference > 20*scale*scale, different_pixels=difference)
    finally:
        if args.media:
            check("original media bytes and modification time unchanged", original == fingerprint(args.media))
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(root, flush=True)
    if not all(item["passed"] for item in report["checks"]):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
