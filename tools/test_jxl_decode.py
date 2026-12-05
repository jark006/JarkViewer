"""Check lossless RGB, grayscale and alpha JXL pixels in isolated viewer windows."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, resize, title, key


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-jxl-test-"))
    root.mkdir(parents=True, exist_ok=True)
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg with libjxl is required")
    y, x = np.indices((49, 67))
    rgb = np.stack((x * 3, y * 5, (x + y) * 2), axis=2).astype(np.uint8)
    gray = ((x * 3 + y * 2) % 256).astype(np.uint8)
    alpha = np.full((49, 67, 4), (0, 255, 0, 0), dtype=np.uint8)
    alpha[8:41, 12:55] = (210, 40, 80, 255)
    report = []
    old_appdata = os.environ.get("APPDATA")
    (root / "appdata").mkdir(exist_ok=True)
    os.environ["APPDATA"] = str(root / "appdata")
    try:
        for name, pixels, fmt in (("rgb", rgb, "rgb24"), ("gray", gray, "gray"), ("alpha", alpha, "rgba")):
            source, encoded = root / f"{name}.png", root / f"{name}.jxl"
            Image.fromarray(pixels).save(source)
            subprocess.run([ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", str(source),
                            "-frames:v", "1", "-c:v", "libjxl", "-distance", "0", "-effort", "3",
                            "-pix_fmt", fmt, str(encoded)], check=True, timeout=30)
            with Session(args.exe.resolve(), encoded, root, f"viewer-{name}", one_to_one=True) as s:
                resize(s.hwnd, 640, 480)
                if not title(s.hwnd).endswith("100%"):
                    key(s.hwnd, ord("5"))
                shot = s.shot("original-pixels")
                # Odd image dimensions may place the centre on either adjacent screen pixel.
                origin_x, origin_y = (shot.shape[1] - 67) // 2, (shot.shape[0] - 49) // 2
                if name == "alpha":
                    actual = shot[origin_y + 16:origin_y + 33, origin_x + 20:origin_x + 47].astype(int)
                    error = int(np.max(np.abs(actual - [210, 40, 80])))
                    hidden = shot[origin_y + 2:origin_y + 6, origin_x + 2:origin_x + 8].astype(int)
                    passed = error <= 1 and int(np.max(hidden.max(axis=2) - hidden.min(axis=2))) <= 2
                else:
                    expected = rgb if name == "rgb" else np.repeat(gray[:, :, None], 3, axis=2)
                    expected = expected[10:39, 14:53].astype(int)
                    error = min(int(np.max(np.abs(shot[origin_y + 10 + dy:origin_y + 39 + dy,
                                                       origin_x + 14 + dx:origin_x + 53 + dx].astype(int) - expected)))
                                for dx in (0, 1) for dy in (0, 1))
                    passed = error <= 1
                report.append(dict(name=name, passed=passed, max_rgb_error=error))
                print(f"{'PASS' if passed else 'FAIL'} {name}: max RGB error={error}", flush=True)
    finally:
        if old_appdata is None:
            os.environ.pop("APPDATA", None)
        else:
            os.environ["APPDATA"] = old_appdata
        (root / "report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if len(report) == 3 and all(item["passed"] for item in report) else 1


if __name__ == "__main__":
    raise SystemExit(main())
