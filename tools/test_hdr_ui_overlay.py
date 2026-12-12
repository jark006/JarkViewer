"""Check SDR UI contrast over a bright HDR image in the real viewer window."""

import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import time
import zlib

from PIL import Image
import numpy as np

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, key, resize, title, user

user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]


def write_pq_png(path, nits, width=1280, height=800):
    m1 = 2610 / 16384
    m2 = 2523 / 32
    c1 = 3424 / 4096
    c2 = 2413 / 128
    c3 = 2392 / 128
    value = (nits / 10000) ** m1
    code = round(65535 * ((c1 + c2 * value) / (1 + c3 * value)) ** m2)

    def chunk(name, data):
        return (struct.pack(">I", len(data)) + name + data +
                struct.pack(">I", zlib.crc32(name + data)))

    header = struct.pack(">IIBBBBB", width, height, 16, 2, 0, 0, 0)
    row = b"\0" + struct.pack(">HHH", code, code, code) * width
    pixels = zlib.compress(row * height)
    path.write_bytes(
        b"\x89PNG\r\n\x1a\n" +
        chunk(b"IHDR", header) +
        chunk(b"cICP", bytes((9, 16, 0, 1))) +
        chunk(b"IDAT", pixels) +
        chunk(b"IEND", b"")
    )


def move(session, x, y):
    session.require_foreground()
    point = W.POINT(x, y)
    if not user.ClientToScreen(session.hwnd, C.byref(point)):
        raise C.WinError(C.get_last_error())
    user.SetCursorPos(point.x, point.y)
    user.PostMessageW(session.hwnd, 0x0200, 0, ((y & 65535) << 16) | (x & 65535))
    time.sleep(0.2)
    session.require_foreground()


def patch_brightness(image, bounds):
    x0, y0, x1, y1 = bounds
    patch = image[y0:y1, x0:x1]
    assert patch.size, bounds
    return float(patch.mean())


def transparent_sprite_sample(alpha, x, y, width, height):
    """Pick a clear 3x3 source-pixel patch near the sprite center."""
    sprite = alpha[y:y + height, x:x + width]
    candidates = []
    for source_y in range(1, height - 1):
        for source_x in range(1, width - 1):
            if np.all(sprite[source_y - 1:source_y + 2, source_x - 1:source_x + 2] == 0):
                distance = (source_x - width / 2) ** 2 + (source_y - height / 2) ** 2
                candidates.append((distance, source_x, source_y))
    if not candidates:
        raise AssertionError(f"sprite has no transparent sample area: {(x, y, width, height)}")
    _, source_x, source_y = min(candidates)
    return source_x, source_y


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")

    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-hdr-ui-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    images = root / "images"
    images.mkdir()
    for index, nits in enumerate((800, 950, 1100, 1250, 1400)):
        write_pq_png(images / f"bright-{index}.png", nits)

    report = dict(checks=[])
    resource = Path(__file__).resolve().parents[1] / "JarkViewer/file/mainRes.png"
    with Image.open(resource) as sheet:
        sprite_alpha = np.asarray(sheet.convert("RGBA"))[:, :, 3]

    def check(name, image, baseline, bounds, baseline_bounds=None):
        value = patch_brightness(image, bounds)
        background = patch_brightness(baseline, baseline_bounds or bounds)
        passed = background > 210 and value < 115
        report["checks"].append(dict(name=name, passed=passed, overlay=round(value, 2),
                                     canvas=round(background, 2)))
        print(f"{'PASS' if passed else 'FAIL'} {name}: overlay={value:.1f}, canvas={background:.1f}", flush=True)

    def check_transparent(name, image, baseline, bounds):
        value = patch_brightness(image, bounds)
        background = patch_brightness(baseline, bounds)
        passed = background > 210 and abs(value - background) < 24
        report["checks"].append(dict(name=name, passed=passed, overlay=round(value, 2),
                                     canvas=round(background, 2)))
        print(f"{'PASS' if passed else 'FAIL'} {name}: overlay={value:.1f}, canvas={background:.1f}", flush=True)

    try:
        with Session(
            args.exe.resolve(),
            images / "bright-2.png",
            root,
            "viewer",
            no_ui=False,
            switch_animation=0,
            env_overrides={"JARKVIEWER_TEST_HDR_DISPLAY": "1,1500,200"},
            hdr_display=True,
            navigator=True,
        ) as session:
            resize(session.hwnd, 960, 640)
            key(session.hwnd, ord("5"))
            assert title(session.hwnd).endswith("100%"), title(session.hwnd)
            client = W.RECT()
            if not user.GetClientRect(session.hwnd, C.byref(client)):
                raise C.WinError(C.get_last_error())
            width, height = client.right, client.bottom
            scale = user.GetDpiForWindow(session.hwnd) / 96
            report["hdrEnabled"] = any(
                "R16G16B16A16_FLOAT scRGB" in line
                for line in (session.directory / "JarkViewer.log").read_text(
                    encoding="utf-8", errors="replace"
                ).splitlines()
            )
            if not report["hdrEnabled"]:
                raise AssertionError("HDR swap chain was not activated")

            move(session, width // 2, height // 2)
            idle = session.shot("idle")

            edge_buttons = (
                ("rotate-left", 5, height // 8, False, 0, 0, 50, 50),
                ("previous", 5, height // 2, False, 100, 0, 50, 100),
                ("printer", 5, height * 7 // 8, False, 0, 50, 50, 50),
                ("settings", width - 5, height * 7 // 8, True, 50, 50, 50, 50),
                ("next", width - 5, height // 2, True, 150, 0, 50, 100),
                ("rotate-right", width - 5, height // 8, True, 50, 0, 50, 50),
            )
            for name, x, center_y, right_edge, sprite_x, sprite_y, sprite_w, sprite_h in edge_buttons:
                move(session, x, center_y)
                shown = session.shot(name)
                icon_width = round(sprite_w * scale)
                icon_height = round(sprite_h * scale)
                icon_x = width - icon_width if right_edge else 0
                icon_y = round(center_y - sprite_h * scale * 0.5)
                source_x, source_y = transparent_sprite_sample(
                    sprite_alpha, sprite_x, sprite_y, sprite_w, sprite_h)
                sample_x = round(icon_x + (source_x + 0.5) * scale)
                sample_y = round(icon_y + (source_y + 0.5) * scale)
                check_transparent(f"{name} button leaves the HDR image visible", shown, idle,
                                  (sample_x - 1, sample_y - 1, sample_x + 2, sample_y + 2))
                icon = shown[icon_y:icon_y + icon_height, icon_x:icon_x + icon_width]
                idle_icon = idle[icon_y:icon_y + icon_height, icon_x:icon_x + icon_width]
                changed_pixels = int(np.count_nonzero(np.any(icon != idle_icon, axis=2)))
                if changed_pixels < 20:
                    raise AssertionError(f"{name} icon was not visibly drawn ({changed_pixels} changed pixels)")
                move(session, width // 2, height // 2)

            strip_x = round(64 * scale)
            strip_y = height - round(20 * scale)
            move(session, width // 2, strip_y)
            strip = session.shot("preview-strip")
            check("preview strip isolates the HDR image", strip, idle,
                  (strip_x, strip_y, strip_x + 6, strip_y + 6))

            move(session, width // 2, height // 2)
            overview_x = width - round(248 * scale)
            overview_y = height - round(147 * scale)
            check("overview panel isolates the HDR image", idle, idle,
                  (overview_x, overview_y, overview_x + 6, overview_y + 6),
                  (overview_x - 20, overview_y, overview_x - 14, overview_y + 6))

            key(session.hwnd, ord("I"))
            exif = session.shot("exif")
            panel_x = round(12 * scale + (width - 24 * scale) / 4) - round(5 * scale)
            panel_y = height - round(40 * scale)
            check("EXIF panel isolates the HDR image", exif, idle,
                  (panel_x, panel_y, panel_x + 5, panel_y + 5))

    finally:
        (root / "report.json").write_text(
            json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8"
        )
        print(f"Report: {root / 'report.json'}", flush=True)

    return int(any(not item["passed"] for item in report["checks"]))


if __name__ == "__main__":
    raise SystemExit(main())
