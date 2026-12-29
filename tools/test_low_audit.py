#!/usr/bin/env python3
"""在 TEMP 副本验证 Low 审计涉及的格式、音频尾部及 PE 版本资源。"""

import ctypes as ct
import importlib.util
import json
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image

REPO = Path(__file__).resolve().parents[1]


def load_helpers(name):
    spec = importlib.util.spec_from_file_location(name, REPO / "tools" / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def version_resource(path, file_type, languages):
    resource = REPO / path.stem / (path.stem + ".rc")
    version_match = re.search(r"FILEVERSION\s+([0-9,]+)", resource.read_text(encoding="utf-16"))
    assert version_match, resource
    expected_version = version_match[1].replace(",", ".")
    version = ct.WinDLL("version")
    version.GetFileVersionInfoSizeW.argtypes = [ct.c_wchar_p, ct.POINTER(ct.c_uint32)]
    version.GetFileVersionInfoSizeW.restype = ct.c_uint32
    version.GetFileVersionInfoW.argtypes = [ct.c_wchar_p, ct.c_uint32, ct.c_uint32, ct.c_void_p]
    version.VerQueryValueW.argtypes = [ct.c_void_p, ct.c_wchar_p, ct.POINTER(ct.c_void_p), ct.POINTER(ct.c_uint32)]
    size = version.GetFileVersionInfoSizeW(str(path), None)
    assert size, path
    data = ct.create_string_buffer(size)
    assert version.GetFileVersionInfoW(str(path), 0, size, data)
    value, length = ct.c_void_p(), ct.c_uint32()
    assert version.VerQueryValueW(data, "\\", ct.byref(value), ct.byref(length))
    fixed = ct.cast(value, ct.POINTER(ct.c_uint32))
    assert fixed[0] == 0xFEEF04BD and fixed[9] == file_type
    for language in languages:
        for field in ("FileVersion", "ProductVersion"):
            query = f"\\StringFileInfo\\{language:04x}04b0\\{field}"
            assert version.VerQueryValueW(data, query, ct.byref(value), ct.byref(length)), query
            assert ct.wstring_at(value) == expected_version, query
    binary = path.read_bytes()
    offset = binary.find(b"RSDS")
    assert offset >= 0, "PE 缺少 CodeView 调试记录"
    pdb = binary[offset + 24:].split(b"\0", 1)[0].decode("utf-8")
    assert pdb == path.with_suffix(".pdb").name, pdb


def main():
    sys.dont_write_bytecode = True
    root = Path(tempfile.mkdtemp(prefix="jv-low-audit-"))
    print(root, flush=True)
    for name in ("JarkViewer.exe", "JarkThumbnailProvider.dll"):
        shutil.copy2(REPO / "x64/Release" / name, root / name)
    exe = root / "JarkViewer.exe"
    helpers = load_helpers("test_psd_decode")
    ct.OleDLL("ole32").CoInitialize(None)
    thumb = helpers.thumbnail_decoder(root / "JarkThumbnailProvider.dll")
    results = []

    def image(name, data, expected=None, sniff=None, animated=False):
        path = root / name
        path.write_bytes(data)
        report = helpers.run(exe, root, name + "-decode", [path])
        if sniff:
            assert f"sniff={sniff}" in report, report
        assert ("[Animated]" in report) == animated, report
        if expected is not None:
            actual = thumb(data)
            assert actual is not None and np.array_equal(actual, expected), (name, actual)
            out = root / (name + "-png")
            helpers.run(exe, root, name + "-convert", ["--batch", "--to", "png", "--out-dir", out, path])
            actual = np.asarray(Image.open(out / (path.stem + ".png")).convert("RGBA"))
            assert np.array_equal(actual, expected), (name, actual)
        results.append(name)

    expected = np.array([[[255, 0, 0, 255], [0, 255, 0, 255]],
                         [[0, 0, 255, 255], [255, 255, 255, 255]]], np.uint8)
    floats = expected[::-1, :, :3].astype(np.float32) / 255
    for endian, scale in (("<", "-1"), (">", "1")):
        for newline in ("\n", "\r\n"):
            header = newline.join(("PF", "2 2", scale, "")).encode()
            image(f"pfm-{ord(endian)}-{len(newline)}.pfm", header + floats.astype(endian + "f4").tobytes(), expected, "PFM")
    for scale in ("nan", "inf", "0"):
        data = f"PF\n2 2\n{scale}\n".encode() + floats.tobytes()
        assert thumb(data) is None, scale
        path = root / (scale + ".pfm")
        path.write_bytes(data)
        helpers.run(exe, root, scale, [path], expected_exit=1)
        results.append("reject-pfm-" + scale)

    pcx = bytearray(128)
    pcx[:4] = bytes((10, 5, 1, 8))
    pcx[65] = 3
    struct.pack_into("<H", pcx, 66, 1)
    image("one-pixel.pcx", bytes(pcx) + bytes((120, 80, 40)), np.array([[[120, 80, 40, 255]]], np.uint8), "PCX")
    svg = b'<svg xmlns="http://www.w3.org/2000/svg" width="2" height="2"><rect width="2" height="2" fill="red"/></svg>'
    for index, prefix in enumerate((b"<!-- comment -->\n", b"<!DOCTYPE svg>\n", b'<?xml version="1.0"?>\n<!-- comment -->\n')):
        image(f"svg-prefix-{index}.dat", prefix + svg, sniff="SVG")
        assert thumb(prefix + svg) is not None
    # 内部实体属于现有 SVG 解析器的能力边界；嗅探仍需识别根元素，并干净失败。
    subset = root / "svg-doctype-subset.dat"
    subset.write_bytes(b'<!DOCTYPE svg [<!ENTITY sample "a>b">]>\n' + svg)
    assert "sniff=SVG" in helpers.run(exe, root, "svg-subset", [subset], expected_exit=1)
    results.append("svg-subset-sniff-and-clean-failure")
    for data in (b"<!-- <svg> -->plain text", b"<svgOther/>", b"<!-- unterminated <svg>"):
        assert thumb(data) is None
        results.append("reject-false-svg")

    # DDS DX10: TEXTURE3D、depth=1；查看器应交付静态图。
    dds = bytearray(148)
    dds[:4] = b"DDS "
    struct.pack_into("<7I", dds, 4, 124, 0x80100F, 2, 2, 8, 1, 1)
    struct.pack_into("<II4s", dds, 76, 32, 4, b"DX10")
    struct.pack_into("<II", dds, 108, 0x1000, 0x200000)
    struct.pack_into("<5I", dds, 128, 28, 4, 0, 1, 0)
    image("single-slice.dds", bytes(dds) + expected.tobytes(), expected, "DDS")

    # 从 44.1kHz 转 48kHz，精确核对 EOF 尾部样本；缺少 swr 排空会少约 17 帧。
    wave = root / "resampled.wav"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                    "sine=frequency=440:sample_rate=44100:duration=1", "-ac", "2", str(wave)],
                   check=True, creationflags=subprocess.CREATE_NO_WINDOW, timeout=30)
    reference = subprocess.run(["ffmpeg", "-v", "error", "-i", str(wave), "-ar", "48000", "-ac", "2", "-f", "s16le", "-"],
                               check=True, stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW, timeout=30).stdout
    report = helpers.run(exe, root, "audio-tail", [wave], expected_exit=1)
    samples = re.search(r"(\d+) audio samples", report)
    assert samples and int(samples[1]) == len(reference) // 4, report
    results.append("audio-tail-exact-samples")
    version_resource(exe, 1, (0x804, 0x404, 0x409, 0x411, 0x412, 0x419, 0x40c, 0x407, 0x40a, 0x416, 0x439))
    version_resource(root / "JarkThumbnailProvider.dll", 2, (0x409,))
    results.append("PE-version-and-private-PDB-path")
    (root / "report.json").write_text(json.dumps({"passed": results}, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"PASS: {len(results)} cases", flush=True)


if __name__ == "__main__":
    main()
