"""CUR/ANI/ICNS 生成语料回归，所有产物与程序副本置于 TEMP。

python -I tools/test_icon_decode.py
"""
import ctypes as ct
import importlib.util
import io
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image

REPO = Path(__file__).resolve().parents[1]


def encoded(image, fmt="PNG"):
    stream = io.BytesIO()
    image.save(stream, format=fmt)
    return stream.getvalue()


def cursor(payload, side=16, kind=2):
    first_field, second_field = (1, 32) if kind == 1 else (7, 9)
    return struct.pack("<HHHBBBBHHII", 0, kind, 1, side, side, 0, 0, first_field, second_field, len(payload), 22) + payload


def chunk(tag, data, big=False):
    return tag + struct.pack(">I" if big else "<I", len(data) + (8 if big else 0)) + data + (b"" if big else b"\0" * (len(data) % 2))


def ani(icons, sequence=(1, 0, 1), rates=(3, 6, 9)):
    body = b"ACON" + chunk(b"anih", struct.pack("<9I", 36, len(icons), len(sequence), 0, 0, 0, 0, 6, 3))
    body += chunk(b"rate", struct.pack(f"<{len(rates)}I", *rates))
    body += chunk(b"seq ", struct.pack(f"<{len(sequence)}I", *sequence))
    body += chunk(b"LIST", b"fram" + b"".join(chunk(b"icon", icon) for icon in icons))
    return b"RIFF" + struct.pack("<I", len(body)) + body


def icns(*entries):
    body = b"".join(chunk(tag, data, True) for tag, data in entries)
    return b"icns" + struct.pack(">I", len(body) + 8) + body


def main():
    root = Path(tempfile.mkdtemp(prefix="jv-icons-"))
    print(root, flush=True)
    for name in ("JarkViewer.exe", "JarkThumbnailProvider.dll"):
        shutil.copy2(REPO / "x64/Release" / name, root / name)
    exe = root / "JarkViewer.exe"
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("psd_helpers", REPO / "tools/test_psd_decode.py")
    helpers = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helpers)
    ct.OleDLL("ole32").CoInitialize(None)
    thumb = helpers.thumbnail_decoder(root / "JarkThumbnailProvider.dll")
    first = Image.new("RGBA", (16, 16), (220, 40, 80, 255))
    first.putpixel((0, 0), (0, 0, 0, 0))
    first.putpixel((1, 0), (100, 60, 20, 128))
    second = Image.new("RGBA", (16, 16), (20, 80, 240, 255))
    cur = cursor(encoded(first))
    # 32 位 DIB 像素为 bottom-up，AND 掩码独立存储。
    dib = struct.pack("<IiiHHIIiiII", 40, 16, 32, 1, 32, 0, 1024, 0, 0, 0, 0)
    dib += np.asarray(first)[::-1, :, [2, 1, 0, 3]].tobytes() + b"\0" * 64
    rgb = Image.new("RGBA", (16, 16), (50, 100, 150, 255))
    mask = bytes([128, 0] + [255] * 254)
    expected_rgb = np.asarray(rgb).copy()
    expected_rgb[..., 3] = np.frombuffer(mask, np.uint8).reshape(16, 16)
    # ICNS RLE：每个颜色通道两个 128 像素 run，和 PackBits 的控制码不同。
    rle = b"".join(bytes([253, value, 253, value]) for value in (50, 100, 150))
    cases = {
        "windows.ico": (cursor(encoded(first), kind=1), np.asarray(first)),
        "png.cur": (cur, np.asarray(first)),
        "dib.cur": (cursor(dib), np.asarray(first)),
        "modern.icns": (icns((b"icp4", encoded(first))), np.asarray(first)),
        "rle.icns": (icns((b"s8mk", mask), (b"is32", rle)), expected_rgb),
        "rgb.icns": (icns((b"is32", bytes([50, 100, 150]) * 256), (b"s8mk", mask)), expected_rgb),
        "raw.icns": (icns((b"is32", bytes([0, 50, 100, 150]) * 256), (b"s8mk", mask)), expected_rgb),
        "mono.icns": (icns((b"ics#", b"\xff" * 32 + b"\xff" * 32)), np.array(Image.new("RGBA", (16, 16), "black"))),
    }
    try:
        jp2 = encoded(first.convert("RGB"), "JPEG2000")
        cases["jp2.icns"] = (icns((b"icp4", jp2)), np.asarray(first.convert("RGB").convert("RGBA")))
    except OSError:
        jp2 = None
    paths = []
    native_icons = 0
    icns_thumbnails = 0
    for name, (data, expected) in cases.items():
        path = root / name
        path.write_bytes(data)
        paths.append(path)
        actual = thumb(data)
        if path.suffix in (".ico", ".cur"):
            assert actual is None, f"provider handled Windows icon: {name}"
            native_icons += 1
            continue
        assert actual is not None, name
        # Shell 的 DIB 输出为预乘 alpha。
        premult = expected.copy()
        premult[..., :3] = (premult[..., :3].astype(np.uint16) * premult[..., 3:4] + 127) // 255
        assert np.max(np.abs(actual.astype(int) - premult.astype(int))) <= 1, name
        icns_thumbnails += 1
    animation = ani([cur, cursor(encoded(second))])
    (root / "sequence.ani").write_bytes(animation)
    paths.append(root / "sequence.ani")
    assert thumb(animation) is None, "provider handled Windows ANI"
    native_icons += 1
    tga = encoded(second.convert("RGB"), "TGA")
    assert tga[:4] == b"\0\0\x02\0"
    assert np.array_equal(thumb(tga), np.asarray(second)), "TGA shares the CUR prefix"
    # 内容嗅探必须覆盖错扩展名与无扩展名。
    for name, data in (("cursor.jpg", cur), ("icon", cases["modern.icns"][0]), ("animation.png", animation)):
        (root / name).write_bytes(data)
        paths.append(root / name)
    report = root / "probe.txt"
    result = subprocess.run([str(exe), "--probe", *map(str, paths), "--full", "--out", str(report)], cwd=root,
                            timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    assert result.returncode == 0, report.read_text("utf-8-sig")
    text = report.read_text("utf-8-sig")
    assert text.count("[Animated]") == 2 and text.count("total=300ms") == 2, text
    assert "sniff=CUR" in text and "sniff=ICNS" in text and "frames=3" in text, text
    outputs = root / "exports"
    result = subprocess.run([str(exe), "--probe", "--batch", *map(str, paths[:len(cases) + 1]), "--to", "png",
                             "--out-dir", str(outputs), "--out", str(root / "batch.txt")], cwd=root,
                            timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
    assert result.returncode == 0, (root / "batch.txt").read_text("utf-8-sig")
    for name, (_, expected) in cases.items():
        actual = np.asarray(Image.open(outputs / (Path(name).stem + ".png")).convert("RGBA"))
        flattened = expected.copy()
        alpha = expected[..., 3:4].astype(np.uint32)
        flattened[..., :3] = (expected[..., :3].astype(np.uint32) * alpha + 255 * (255 - alpha) + 127) // 255
        flattened[..., 3] = 255
        assert actual.shape == flattened.shape and np.max(np.abs(actual.astype(int) - flattened.astype(int))) <= 1, name
    assert np.array_equal(np.asarray(Image.open(outputs / "sequence.png").convert("RGBA")), np.asarray(second))
    bad = [animation[:-1], ani([cur], (3,), (6,)), icns((b"is32", b"\xff")), cases["modern.icns"][0][:-1],
           cursor(b"x"), b"icns\xff\xff\xff\xff"]
    for index, data in enumerate(bad):
        assert thumb(data) is None, f"bad {index}"
        path = root / f"bad-{index}.{'ani' if index < 2 else 'icns'}"
        path.write_bytes(data)
        result = subprocess.run([str(exe), "--probe", str(path), "--full", "--out", str(root / f"bad-{index}.txt")],
                                cwd=root, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW)
        assert result.returncode != 0, f"bad input accepted: {index}"
    (root / "result.json").write_text(json.dumps({"passed": True, "viewer_pixel_cases": len(cases) + 1,
                                                "icns_thumbnails": icns_thumbnails, "native_icons": native_icons,
                                                "bad_cases": len(bad), "jpeg2000": jp2 is not None}, indent=2), encoding="utf-8")
    print("PASS", flush=True)


if __name__ == "__main__":
    main()
