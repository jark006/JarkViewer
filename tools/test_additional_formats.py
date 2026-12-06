"""新增图像格式的像素、动画、缩略图及损坏输入回归；全部产物置于 TEMP。

python -I tools/test_additional_formats.py
"""
import ctypes as ct
import argparse
import gzip
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
import zlib
import warnings

import numpy as np
from PIL import Image

REPO = Path(__file__).resolve().parents[1]


def png(pixels):
    stream = io.BytesIO()
    Image.fromarray(pixels).save(stream, "PNG")
    return stream.getvalue()


def paint_zip(pixels, mime, *, duplicate=False, merged=True):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as archive:
        archive.writestr("mimetype", mime)
        if merged:
            archive.writestr("mergedimage.png", png(pixels), compress_type=zipfile.ZIP_DEFLATED)
        archive.writestr("preview.png", png(np.full((2, 2, 4), 255, np.uint8)))
        archive.writestr("Thumbnails/thumbnail.png", png(np.zeros((2, 2, 4), np.uint8)))
        if duplicate:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", UserWarning)
                archive.writestr("mergedimage.png", png(pixels))
    return stream.getvalue()


def prop(kind, value):
    if isinstance(value, int):
        value = struct.pack(">I", value & 0xffffffff)
    return struct.pack(">II", kind, len(value)) + value


def xcf(width, height, layers, *, version=12, compression=2, precision=150, base=0, palette=None, icc=b""):
    """按 GNOME 的 XCF 规格写独立样本，包含 64×64 分块和 32/64 位偏移。"""
    data = bytearray(b"gimp xcf " + (b"file" if version == 0 else f"v{version:03}".encode()) + b"\0")
    data.extend(struct.pack(">III", width, height, base))
    if version >= 4:
        data.extend(struct.pack(">I", precision))
    data.extend(prop(17, bytes([compression])))
    if palette is not None:
        data.extend(prop(1, struct.pack(">I", len(palette)) + bytes(np.asarray(palette, np.uint8).flat)))
    if icc:
        name = b"icc-profile\0"
        data.extend(prop(21, struct.pack(">I", len(name)) + name + struct.pack(">II", 1, len(icc)) + icc))
    data.extend(prop(0, b""))
    ptrfmt = ">Q" if version >= 11 else ">I"

    def pointer(value=0):
        pos = len(data)
        data.extend(struct.pack(ptrfmt, value))
        return pos

    def patch(pos):
        struct.pack_into(ptrfmt, data, pos, len(data))

    def raster(image, empty=False):
        image = np.asarray(image)
        if image.ndim == 2:
            image = image[..., None]
        h, w, channels = image.shape
        sample_types = {1: np.uint8, 2: ">u2", 3: ">u4", 5: ">f2", 6: ">f4", 7: ">f8"}
        group = precision // 100
        if group in (1, 2, 3):
            maxval = {1: 255, 2: 65535, 3: 4294967295}[group]
            values = np.rint(image.astype(np.float64) / 255 * maxval).astype(sample_types[group])
        else:
            values = (image.astype(np.float64) / 255).astype(sample_types[group])
        data.extend(struct.pack(">III", w, h, channels * values.dtype.itemsize))
        level = pointer()
        pointer()
        patch(level)
        data.extend(struct.pack(">II", w, h))
        if empty:
            pointer()
            return
        offsets = [pointer() for _ in range(((w + 63) // 64) * ((h + 63) // 64))]
        pointer()
        index = 0
        for y in range(0, h, 64):
            for x in range(0, w, 64):
                patch(offsets[index])
                index += 1
                raw = values[y:y+64, x:x+64].tobytes()
                if compression == 2:
                    data.extend(zlib.compress(raw))
                elif compression == 1:
                    bpp = channels * values.dtype.itemsize
                    planes = np.frombuffer(raw, np.uint8).reshape(-1, bpp)
                    for plane in planes.T:
                        data.extend(b"\x80" + struct.pack(">H", len(plane)) + plane.tobytes())
                else:
                    data.extend(raw)

    offsets = [pointer() for _ in layers]
    pointer()
    pointer()
    for offset, layer in zip(offsets, layers):
        patch(offset)
        pixels = layer.get("pixels")
        h, w = pixels.shape[:2] if pixels is not None else (height, width)
        data.extend(struct.pack(">IIII", w, h, layer.get("type", base * 2 + 1), 2) + b"L\0")
        data.extend(prop(8, int(layer.get("visible", True))))
        data.extend(prop(7, layer.get("mode", 0)))
        data.extend(prop(6, layer.get("opacity", 255)))
        data.extend(prop(15, struct.pack(">ii", *layer.get("offset", (0, 0)))))
        if "path" in layer:
            data.extend(prop(30, struct.pack(">" + "I" * len(layer["path"]), *layer["path"])))
        if pixels is None:
            data.extend(prop(29, b""))
        data.extend(prop(0, b""))
        hierarchy, mask = pointer(), pointer()
        if pixels is not None:
            patch(hierarchy)
            raster(pixels, layer.get("empty", False))
        if "mask" in layer:
            patch(mask)
            mh, mw = layer["mask"].shape
            data.extend(struct.pack(">III", mw, mh, 2) + b"M\0" + prop(0, b""))
            channel = pointer()
            patch(channel)
            raster(layer["mask"])
    return bytes(data)


def chunk(kind, data):
    return struct.pack("<IH", len(data) + 6, kind) + data


def sprite_layer(*, flags=1, kind=0, level=0, blend=0, opacity=255, tileset=0):
    body = struct.pack("<6HB3xH", flags, kind, level, 0, 0, blend, opacity, 1) + b"L"
    if kind == 2:
        body += struct.pack("<I", tileset)
    return chunk(0x2004, body)


def sprite_cel(pixels=None, *, layer=0, offset=(0, 0), opacity=255, z=0, linked=None, raw=False):
    kind = 1 if linked is not None else 0 if raw else 2
    body = struct.pack("<HhhBHh5x", layer, *offset, opacity, kind, z)
    if linked is not None:
        body += struct.pack("<H", linked)
    else:
        h, w = pixels.shape[:2]
        payload = pixels.tobytes()
        body += struct.pack("<HH", w, h) + (payload if raw else zlib.compress(payload))
    return chunk(0x2005, body)


def sprite(frames, *, width=17, height=11, depth=32, flags=3, transparent=0):
    data = bytearray(128)
    struct.pack_into("<I5H", data, 0, 0, 0xa5e0, len(frames), width, height, depth)
    struct.pack_into("<I", data, 14, flags)
    struct.pack_into("<H", data, 18, 100)
    data[28] = transparent
    for duration, chunks in frames:
        body = b"".join(chunks)
        data.extend(struct.pack("<IHHH2xI", len(body) + 16, 0xf1fa, len(chunks), duration, 0) + body)
    struct.pack_into("<I", data, 0, len(data))
    return bytes(data)


def ktx(pixels):
    h, w = pixels.shape[:2]
    rows = pixels.tobytes()
    return b"\xabKTX 11\xbb\r\n\x1a\n" + struct.pack("<13I", 0x04030201, 0x1401, 1, 0x1908, 0x8058, 0x1908,
        w, h, 0, 0, 1, 1, 0) + struct.pack("<I", len(rows)) + rows


def vtf(pixels, pixel_format=0, payload=None):
    h, w = pixels.shape[:2]
    header = bytearray(80)
    header[:4] = b"VTF\0"
    struct.pack_into("<IIIHHIHH", header, 4, 7, 2, 80, w, h, 0, 1, 0)
    struct.pack_into("<IBIBBH", header, 52, pixel_format, 1, 0xffffffff, 0, 0, 1)
    return bytes(header) + (pixels.tobytes() if payload is None else payload)


def compressed_ktx(internal, block, base=0x1908):
    return b"\xabKTX 11\xbb\r\n\x1a\n" + struct.pack("<13I", 0x04030201, 0, 1, 0, internal, base,
        4, 4, 0, 0, 1, 1, 0) + struct.pack("<I", len(block)) + block


def metafile(enhanced=True):
    from ctypes import wintypes as wt
    gdi = ct.WinDLL("gdi32")
    gdi.CreateEnhMetaFileW.argtypes = [ct.c_void_p, wt.LPCWSTR, ct.POINTER(wt.RECT), wt.LPCWSTR]
    gdi.CreateEnhMetaFileW.restype = ct.c_void_p
    gdi.CreateMetaFileW.argtypes = [wt.LPCWSTR]
    gdi.CreateMetaFileW.restype = ct.c_void_p
    gdi.CloseEnhMetaFile.argtypes = gdi.CloseMetaFile.argtypes = [ct.c_void_p]
    gdi.CloseEnhMetaFile.restype = gdi.CloseMetaFile.restype = ct.c_void_p
    for name in ("GetEnhMetaFileBits", "GetMetaFileBitsEx"):
        getattr(gdi, name).argtypes = [ct.c_void_p, wt.UINT, ct.c_void_p]
    gdi.GetStockObject.argtypes = [ct.c_int]
    gdi.GetStockObject.restype = ct.c_void_p
    gdi.SelectObject.argtypes = [ct.c_void_p, ct.c_void_p]
    gdi.SelectObject.restype = ct.c_void_p
    gdi.CreateSolidBrush.argtypes = [wt.DWORD]
    gdi.CreateSolidBrush.restype = ct.c_void_p
    for name in ("DeleteEnhMetaFile", "DeleteMetaFile", "DeleteObject"):
        getattr(gdi, name).argtypes = [ct.c_void_p]
    gdi.Rectangle.argtypes = [ct.c_void_p, ct.c_int, ct.c_int, ct.c_int, ct.c_int]
    gdi.SetMapMode.argtypes = [ct.c_void_p, ct.c_int]
    gdi.SetWindowExtEx.argtypes = gdi.SetViewportExtEx.argtypes = [ct.c_void_p, ct.c_int, ct.c_int, ct.c_void_p]
    rect = wt.RECT(0, 0, 450, 291)
    dc = gdi.CreateEnhMetaFileW(None, None, ct.byref(rect), None) if enhanced else gdi.CreateMetaFileW(None)
    assert dc
    gdi.SetMapMode(dc, 8)
    gdi.SetWindowExtEx(dc, 17, 11, None)
    gdi.SetViewportExtEx(dc, 17, 11, None)
    brush = gdi.CreateSolidBrush(200 | 150 << 8 | 100 << 16)
    gdi.SelectObject(dc, brush)
    gdi.SelectObject(dc, gdi.GetStockObject(8))  # NULL_PEN
    # EMF 记录的设备物理 DPI 随机器变化；让色块覆盖 frame，避免把边界舍入当解码差异。
    assert gdi.Rectangle(dc, -17, -11, 34, 22)
    handle = gdi.CloseEnhMetaFile(dc) if enhanced else gdi.CloseMetaFile(dc)
    getter = gdi.GetEnhMetaFileBits if enhanced else gdi.GetMetaFileBitsEx
    count = getter(handle, 0, None)
    buffer = ct.create_string_buffer(count)
    assert getter(handle, count, buffer) == count
    (gdi.DeleteEnhMetaFile if enhanced else gdi.DeleteMetaFile)(handle)
    gdi.DeleteObject(brush)
    if enhanced:
        return buffer.raw
    header = struct.pack("<IHhhhhHI", 0x9ac6cdd7, 0, 0, 0, 17, 11, 96, 0)
    checksum = 0
    for word in struct.unpack("<10H", header):
        checksum ^= word
    return header + struct.pack("<H", checksum) + buffer.raw


def assert_pixels(actual, expected, name, tolerance=2):
    assert actual is not None and actual.shape == expected.shape, (name, None if actual is None else actual.shape, expected.shape)
    delta = int(np.max(np.abs(actual.astype(int) - expected.astype(int))))
    assert delta <= tolerance, (name, delta, actual[0, 0], expected[0, 0])


def native_bridge(root):
    vc_root = Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Microsoft Visual Studio/18/Community/VC/Tools/MSVC"
    vc = max(path for path in vc_root.iterdir() if (path / "bin/Hostx64/x64/cl.exe").exists())
    kits = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)")) / "Windows Kits/10"
    sdk = max(path.name for path in (kits / "Include").iterdir() if (path / "um/windows.h").exists())
    env = os.environ.copy()
    env["INCLUDE"] = ";".join(map(str, [vc / "include", *[kits / "Include" / sdk / folder for folder in ("ucrt", "shared", "um", "winrt")]]))
    env["LIB"] = ";".join(map(str, [vc / "lib/x64", kits / "Lib" / sdk / "um/x64", kits / "Lib" / sdk / "ucrt/x64"]))
    env["PATH"] = str(vc / "bin/Hostx64/x64") + ";" + env.get("PATH", "")
    arguments = [str(vc / "bin/Hostx64/x64/cl.exe"), "/nologo", "/std:c++latest", "/utf-8", "/EHsc", "/MT", "/LD", "/O2",
        "/I" + str(REPO / "JarkViewer/include"), str(REPO / "tools/additional_formats_bridge.cpp")]
    arguments += [str(REPO / "JarkViewer/src" / name) for name in ("AdditionalImageFormats.cpp", "XcfDecoder.cpp", "AsepriteDecoder.cpp")]
    arguments += ["/link", "/OUT:" + str(root / "decoder_bridge.dll"), str(REPO / "JarkViewer/libopencv/zlib.lib"), str(REPO / "JarkViewer/lib/lcms2.lib"), "gdi32.lib"]
    build = subprocess.run(arguments, env=env, cwd=root, timeout=180,
        creationflags=subprocess.CREATE_NO_WINDOW, capture_output=True)
    (root / "bridge-build.txt").write_bytes(build.stdout + build.stderr)
    assert build.returncode == 0, root / "bridge-build.txt"
    dll = ct.CDLL(str(root / "decoder_bridge.dll"))
    decode = dll.decode_frame
    decode.argtypes = [ct.c_void_p, ct.c_size_t, ct.c_size_t, ct.c_void_p, ct.c_size_t,
        ct.POINTER(ct.c_uint32), ct.POINTER(ct.c_uint32), ct.POINTER(ct.c_int)]
    decode.restype = ct.c_int

    def frame(data, index=0):
        source = ct.create_string_buffer(data)
        pixels = ct.create_string_buffer(1 << 20)
        width, height, duration = ct.c_uint32(), ct.c_uint32(), ct.c_int()
        count = decode(source, len(data), index, pixels, len(pixels), ct.byref(width), ct.byref(height), ct.byref(duration))
        assert count > 0, ("native decode rejected", index)
        result = np.frombuffer(pixels.raw[:width.value * height.value * 4], np.uint8).reshape(height.value, width.value, 4)
        return result[..., [2, 1, 0, 3]].copy(), duration.value, count

    frame.dll = dll
    render = dll.render_metafile
    render.argtypes = [ct.c_void_p, ct.c_size_t, ct.c_uint32, ct.c_uint32, ct.c_double, ct.c_double,
        ct.c_double, ct.c_double, ct.c_int, ct.c_void_p, ct.c_size_t]
    render.restype = ct.c_int

    def region(data, size, rect, rotation=0):
        source = ct.create_string_buffer(data)
        pixels = ct.create_string_buffer(size[0] * size[1] * 4)
        assert render(source, len(data), *size, *rect, rotation, pixels, len(pixels)) == 1
        return np.frombuffer(pixels.raw, np.uint8).reshape(size[1], size[0], 4)[..., [2, 1, 0, 3]].copy()

    frame.region = region
    return frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for kind in ("xcf", "aseprite", "ktx", "vtf"):
        parser.add_argument(f"--{kind}-corpus", type=Path)
    parser.add_argument("--alias-jxr", type=Path)
    parser.add_argument("--alias-heif", type=Path)
    parser.add_argument("--gui", action="store_true", help="串行打开 TEMP 隔离窗口，验证原图接管和矢量缩放")
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="jv-additional-formats-"))
    print(root, flush=True)
    for name in ("JarkViewer.exe", "JarkThumbnailProvider.dll"):
        shutil.copy2(REPO / "x64/Release" / name, root / name)
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("psd_helpers", REPO / "tools/test_psd_decode.py")
    helpers = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helpers)
    ct.OleDLL("ole32").CoInitialize(None)
    thumb = helpers.thumbnail_decoder(root / "JarkThumbnailProvider.dll")
    frame = native_bridge(root)
    opaque = np.zeros((11, 17, 4), np.uint8)
    opaque[:] = [200, 150, 100, 255]
    pixels = opaque.copy()
    pixels[0, 0] = [40, 80, 120, 0]
    pixels[1, 2] = [40, 80, 120, 128]
    cases = {
        "drawing.kra": (paint_zip(pixels, "application/x-krita"), pixels),
        "drawing.ora": (paint_zip(pixels, "image/openraster"), pixels),
        "rgba.ktx": (ktx(pixels), pixels),
        "rgba.vtf": (vtf(pixels), pixels),
    }
    svg = b'<svg xmlns="http://www.w3.org/2000/svg" width="17" height="11"><rect width="17" height="11" fill="#c89664"/></svg>'
    cases["drawing.svgz"] = (gzip.compress(svg), opaque)
    cases["drawing.emf"] = (metafile(), opaque)
    cases["drawing.wmf"] = (metafile(False), opaque)
    cases["drawing.emz"] = (gzip.compress(cases["drawing.emf"][0]), opaque)
    cases["drawing.wmz"] = (gzip.compress(cases["drawing.wmf"][0]), opaque)
    cases["bc1.ktx"] = (compressed_ktx(0x83f1, struct.pack("<HHI", 0xf800, 0, 0)), np.full((4, 4, 4), [255, 0, 0, 255], np.uint8))
    cases["bc6h.ktx"] = (compressed_ktx(0x8e8f, b"\0" * 16), np.full((4, 4, 4), [0, 0, 0, 255], np.uint8))
    midgray = np.full((4, 4, 4), [128, 128, 128, 255], np.uint8)
    srgb = bytearray(ktx(midgray))
    struct.pack_into("<I", srgb, 28, 0x8c43)
    cases["srgb.ktx"] = (bytes(srgb), midgray)
    cases["srgb-bc1.ktx"] = (compressed_ktx(0x8c4d, struct.pack("<HHI", 0x8410, 0, 0)), np.full((4, 4, 4), [132, 130, 132, 255], np.uint8))
    # 三色块每行取索引 0,3,3,0。索引 3 在 RGB 中是不透明黑，在 RGBA 中是透明黑。
    bc1_block = struct.pack("<HHI", 0x8410, 0xffff, 0x3c3c3c3c)
    bc1_formats = (("bc1-rgb.ktx", 0x83f0, 0x1907), ("bc1-srgb.ktx", 0x8c4c, 0x1907),
                   ("bc1-rgba.ktx", 0x83f1, 0x1908), ("bc1-srgba.ktx", 0x8c4d, 0x1908))
    for name, internal, base in bc1_formats:
        expected = np.full((4, 4, 4), [132, 130, 132, 255], np.uint8)
        expected[:, 1:3] = [0, 0, 0, 255 if base == 0x1907 else 0]
        cases[name] = (compressed_ktx(internal, bc1_block, base), expected)
    red = np.full((11, 17, 4), [255, 0, 0, 255], np.uint8)
    cases["rgb565.vtf"] = (vtf(red, 4, b"\x1f\0" * (17 * 11)), red)
    cases["bgr565.vtf"] = (vtf(red, 17, b"\0\xf8" * (17 * 11)), red)
    cases["alpha.vtf"] = (vtf(pixels, 8, b"\x80" * (17 * 11)), np.full((11, 17, 4), [0, 0, 0, 128], np.uint8))
    for version, precision in ((0, 150), (12, 150), (12, 250), (12, 350), (12, 550), (12, 650), (12, 750)):
        for compression in (0, 1, 2):
            name = f"xcf-v{version}-p{precision}-c{compression}.xcf"
            cases[name] = (xcf(17, 11, [{"pixels": pixels}], version=version, precision=precision, compression=compression), pixels)
    tiled = np.tile(pixels, (7, 5, 1))[:67, :65].copy()
    cases["tiled.xcf"] = (xcf(65, 67, [{"pixels": tiled}]), tiled)
    gray = np.full((11, 17, 2), [160, 128], np.uint8)
    expected_gray = np.full((11, 17, 4), [160, 160, 160, 128], np.uint8)
    cases["gray.xcf"] = (xcf(17, 11, [{"pixels": gray}], base=1), expected_gray)
    mask = np.full((11, 17), 128, np.uint8)
    masked = opaque.copy()
    masked[..., 3] = 128
    cases["masked.xcf"] = (xcf(17, 11, [{"pixels": opaque, "mask": mask}]), masked)
    top = np.full((11, 17, 4), [128, 64, 32, 255], np.uint8)
    multiplied = np.full((11, 17, 4), [100, 38, 13, 255], np.uint8)
    cases["multiply.xcf"] = (xcf(17, 11, [{"pixels": top, "mode": 3}, {"pixels": opaque}]), multiplied)
    cases["group.xcf"] = (xcf(17, 11, [{"pixels": None, "opacity": 128}, {"pixels": opaque, "path": [0, 0]}]), masked)
    linear_values = np.full((11, 17, 4), [128, 128, 128, 255], np.uint8)
    cases["linear.xcf"] = (xcf(17, 11, [{"pixels": linear_values}], precision=200), np.full((11, 17, 4), [188, 188, 188, 255], np.uint8))
    pal = chunk(0x2019, struct.pack("<III8x", 2, 0, 1) + struct.pack("<H4B", 0, 0, 0, 0, 255) + struct.pack("<H4B", 0, 200, 150, 100, 255))
    indices = np.ones((11, 17), np.uint8)
    cases["indexed.aseprite"] = (sprite([(80, [sprite_layer(), pal, sprite_cel(indices)])], depth=8), opaque)
    cases["indexed.xcf"] = (xcf(17, 11, [{"pixels": indices[..., None], "type": 4}], base=2, palette=[[0, 0, 0], [200, 150, 100]]), opaque)
    # GIMP 合法空层：首个 tile 指针为零，后面没有像素数据。
    cases["empty.xcf"] = (xcf(17, 11, [{"pixels": pixels, "empty": True}]), np.zeros_like(pixels))
    single = sprite([(80, [sprite_layer(), sprite_cel(pixels)])])
    cases["rgba.aseprite"] = (single, pixels)
    cases["rgba.ase"] = (single, pixels)
    cases["gray.aseprite"] = (sprite([(80, [sprite_layer(), sprite_cel(gray)])], depth=16), expected_gray)
    linear_gray = np.full((11, 17, 2), [128, 255], np.uint8)
    gray_profile = helpers.linear_gray_icc()
    profile_chunk = chunk(0x2007, struct.pack("<HHI8xI", 2, 0, 0, len(gray_profile)) + gray_profile)
    srgb_gray = np.full((11, 17, 4), [188, 188, 188, 255], np.uint8)
    cases["gray-icc.aseprite"] = (sprite([(80, [sprite_layer(), profile_chunk, sprite_cel(linear_gray)])], depth=16), srgb_gray)
    cases["gray-icc.xcf"] = (xcf(17, 11, [{"pixels": linear_gray}], base=1, icc=gray_profile), srgb_gray)
    cases["gray-linear-icc.xcf"] = (xcf(17, 11, [{"pixels": linear_gray}], base=1, precision=200, icc=gray_profile), srgb_gray)
    cases["multiply.aseprite"] = (sprite([(80, [sprite_layer(), sprite_layer(blend=1), sprite_cel(opaque), sprite_cel(top, layer=1)])]), multiplied)
    cases["group.aseprite"] = (sprite([(80, [sprite_layer(kind=1, opacity=128), sprite_layer(level=1), sprite_cel(opaque, layer=1)])]), masked)
    animation = sprite([(80, [sprite_layer(), sprite_cel(pixels)]), (160, [sprite_cel(linked=0, offset=(-1, 0))])])
    cases["linked.aseprite"] = (animation, pixels)
    changed_palette = chunk(0x2019, struct.pack("<III8x", 2, 1, 1) + struct.pack("<H4B", 0, 20, 40, 220, 255))
    palette_animation = sprite([(80, [sprite_layer(), pal, sprite_cel(indices)]), (160, [changed_palette, sprite_cel(linked=0)])], depth=8)
    cases["palette-linked.aseprite"] = (palette_animation, opaque)
    pattern = np.array([[[255, 0, 0, 255], [0, 255, 0, 255]], [[0, 0, 255, 255], [255, 255, 0, 255]]], np.uint8)
    tiles = np.concatenate([np.zeros_like(pattern), pattern], axis=0)
    packed_tiles = zlib.compress(tiles.tobytes())
    tileset = chunk(0x2023, struct.pack("<IIIHHh14xH", 0, 6, 2, 2, 2, 1, 1) + b"T" + struct.pack("<I", len(packed_tiles)) + packed_tiles)
    tile_ids = struct.pack("<4I", 1, 1 | 0x80000000, 1 | 0x40000000, 1 | 0x20000000)
    tile_cel = chunk(0x2005, struct.pack("<HhhBHh5xHHH4I10x", 0, 0, 0, 255, 3, 0, 2, 2, 32,
        0x1fffffff, 0x80000000, 0x40000000, 0x20000000) + zlib.compress(tile_ids))
    tile_expected = np.zeros((4, 4, 4), np.uint8)
    tile_expected[:2, :2] = pattern
    tile_expected[:2, 2:] = pattern[:, ::-1]
    tile_expected[2:, :2] = pattern[::-1]
    tile_expected[2:, 2:] = pattern.transpose(1, 0, 2)
    cases["tilemap.aseprite"] = (sprite([(80, [sprite_layer(kind=2), tileset, tile_cel])], width=4, height=4), tile_expected)
    # 内容识别必须先于文件名，包括 ZIP 与 gzip；每类增加错扩展名和无扩展名。
    originals = list(cases.items())
    for index, name in enumerate(("drawing.kra", "drawing.svgz", "rgba.ktx", "rgba.vtf", "tiled.xcf", "rgba.aseprite")):
        cases[f"wrong-{index}.jpg"] = cases[name]
        cases[f"unnamed-{index}"] = cases[name]
    paths = []
    for name, (data, expected) in cases.items():
        path = root / name
        path.write_bytes(data)
        paths.append(path)
        premult = expected.copy()
        premult[..., :3] = (premult[..., :3].astype(np.uint16) * premult[..., 3:4] + 127) // 255
        assert_pixels(thumb(data, edge=max(expected.shape[:2])), premult, name)
        if data.startswith(b"gimp xcf ") or data[4:6] == b"\xe0\xa5":
            actual, duration, count = frame(data)
            # 全透明像素的隐藏 RGB 在合成时可以归零，不参与可见像素比较。
            reference = expected.copy()
            reference[reference[..., 3] == 0] = 0
            assert_pixels(actual, reference, name + " native")
    linked_expected = np.zeros_like(pixels)
    linked_expected[:, :-1] = pixels[:, 1:]
    actual, duration, count = frame(animation, 1)
    assert_pixels(actual, linked_expected, "linked second frame")
    assert duration == 160 and count == 2
    actual, duration, count = frame(palette_animation, 1)
    assert_pixels(actual, np.full((11, 17, 4), [20, 40, 220, 255], np.uint8), "palette change on linked cel")
    for rotation in range(4):
        w, h = (11, 17) if rotation & 1 else (17, 11)
        assert_pixels(frame.region(cases["drawing.emf"][0], (w * 4, h * 4), (0, 0, w, h), rotation),
            np.full((h * 4, w * 4, 4), [200, 150, 100, 255], np.uint8), f"EMF rotated detail {rotation}")
    exe = root / "JarkViewer.exe"

    def run(label, arguments):
        report = root / (label + ".txt")
        result = subprocess.run([str(exe), "--probe", *map(str, arguments), "--out", str(report)], cwd=root,
            timeout=180, creationflags=subprocess.CREATE_NO_WINDOW, capture_output=True)
        text = report.read_text("utf-8-sig") if report.exists() else ""
        assert result.returncode == 0, (label, result.returncode, text, result.stderr[-1000:])
        return text

    text = run("probe", [*paths, "--full"])
    assert "frames=2" in text and "total=240ms" in text, text
    assert "sniff=Krita/OpenRaster" in text and "sniff=Gzip" in text and "sniff=XCF" in text, text
    outputs = root / "exports"
    # 同名不同扩展名放在独立批次中，避免测试自己的输出重名冲突。
    for index, (name, (data, expected)) in enumerate(originals):
        destination = outputs / str(index)
        run(f"batch-{index}", ["--batch", root / name, "--to", "png", "--out-dir", destination])
        actual = np.asarray(Image.open(destination / (Path(name).stem + ".png")).convert("RGBA"))
        flattened = np.asarray(Image.alpha_composite(Image.new("RGBA", (expected.shape[1], expected.shape[0]), "white"), Image.fromarray(expected)))
        assert_pixels(actual, flattened, name)
    # MIME CRC 错误 / 合成图缺失时不能把同包里的 JPEG 图层当成功图片。
    paint_failures = []
    jpeg = io.BytesIO()
    Image.fromarray(opaque).convert("RGB").save(jpeg, "JPEG")
    for merged in (True, False):
        package = io.BytesIO(paint_zip(pixels, "application/x-krita", merged=merged))
        with zipfile.ZipFile(package, "a") as archive:
            archive.writestr("layer.jpg", jpeg.getvalue())
        data = bytearray(package.getvalue())
        if merged:
            struct.pack_into("<I", data, archive.start_dir + 16, 0)
        paint_failures.append(bytes(data))
    bad = [*paint_failures, gzip.compress(svg)[:-2], gzip.compress(svg) + b"garbage", gzip.compress(b"not SVG"),
        paint_zip(pixels, "application/x-krita", merged=False),
        paint_zip(pixels, "image/openraster", duplicate=True),
        ktx(pixels)[:-1], vtf(pixels)[:-1], single[:-1], animation[:-1], cases["drawing.emf"][0][:-1], cases["drawing.wmf"][0][:-1],
        xcf(17, 11, [{"pixels": pixels, "mode": 24}]),
        xcf(17, 11, [{"pixels": pixels}])[:26] + struct.pack(">I", 450) + xcf(17, 11, [{"pixels": pixels}])[30:]]
    for index, data in enumerate(bad):
        assert thumb(data) is None, f"malformed-{index} accepted"
        path = root / f"bad-{index}.xcf"
        path.write_bytes(data)
        report = root / f"bad-{index}.txt"
        result = subprocess.run([str(exe), "--probe", str(path), "--full", "--out", str(report)], cwd=root,
            timeout=30, creationflags=subprocess.CREATE_NO_WINDOW, capture_output=True)
        assert result.returncode != 0 and "FAILED" in report.read_text("utf-8-sig"), index

    real = []
    for kind in ("xcf", "aseprite", "ktx", "vtf"):
        directory = getattr(args, f"{kind}_corpus")
        if directory is None:
            continue
        for path in sorted(directory.glob(f"*.{kind}")):
            before = (path.stat().st_mtime_ns, path.read_bytes())
            data = before[1]
            if kind in ("xcf", "aseprite"):
                actual, duration, count = frame(data)
                for index in range(1, count):
                    frame(data, index)
                first = thumb(data, edge=max(actual.shape[:2]))
                premult = actual.copy()
                premult[..., :3] = (actual[..., :3].astype(np.uint16) * actual[..., 3:4] + 127) // 255
                assert_pixels(first, premult, path.name)
                real.append({"path": str(path), "frames": count, "passed": True})
                run("real-" + kind + "-" + path.stem, [path, "--full"])
            elif kind == "vtf":
                reference = path.parent / ("test_load_cython_" + path.stem.removeprefix("sample_") + ".png")
                if not reference.exists():
                    continue
                expected = np.asarray(Image.open(reference).convert("RGBA"))
                premult = expected.copy()
                premult[..., :3] = (expected[..., :3].astype(np.uint16) * expected[..., 3:4] + 127) // 255
                assert_pixels(thumb(data, edge=max(expected.shape[:2])), premult, path.name)
                real.append({"path": str(path), "reference": str(reference), "passed": True})
                run("real-vtf-" + path.stem, [path, "--full"])
            else:
                fields = struct.unpack_from("<13I", data, 12)
                internal = fields[4]
                unsupported = bool(fields[8] or fields[9]) or internal == 0x8d64 or 0x9270 <= internal <= 0x9279 or 0x93b0 <= internal <= 0x93dd
                actual = thumb(data, edge=128)
                assert (actual is None) == unsupported, path.name
                real.append({"path": str(path), "rejected": unsupported, "passed": True})
                if not unsupported:
                    run("real-ktx-" + path.stem, [path, "--full"])
            assert before == (path.stat().st_mtime_ns, path.read_bytes()), path
    for kind, extensions in (("jxr", ("wdp", "hdp")), ("heif", ("hif",))):
        path = getattr(args, f"alias_{kind}")
        if path is None:
            continue
        before = (path.stat().st_mtime_ns, path.read_bytes())
        copies = [root / ("alias-source-" + kind + path.suffix)]
        copies += [root / ("alias-" + ext + "." + ext) for ext in extensions]
        for copy in copies:
            copy.write_bytes(before[1])
        run("aliases-" + kind, [*copies, "--full"])
        destination = root / ("alias-exports-" + kind)
        run("alias-batch-" + kind, ["--batch", *copies, "--to", "png", "--out-dir", destination])
        reference = np.asarray(Image.open(destination / (copies[0].stem + ".png")).convert("RGBA"))
        for copy in copies[1:]:
            assert_pixels(np.asarray(Image.open(destination / (copy.stem + ".png")).convert("RGBA")), reference, copy.name, tolerance=0)
        assert before == (path.stat().st_mtime_ns, path.read_bytes()), path
        real.append({"path": str(path), "aliases": extensions, "passed": True})

    gui_results = []
    if args.gui:
        spec = importlib.util.spec_from_file_location("gui_helpers", REPO / "tools/test_gpu_rendering.py")
        gui = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gui)
        for name, _, _ in bc1_formats:
            with gui.Session(exe, root / name, root, "gui-" + name.replace(".", "-"), one_to_one=True) as session:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline and " 4x4 (" not in gui.title(session.hwnd):
                    session.require_foreground()
                    time.sleep(.05)
                assert " 4x4 (" in gui.title(session.hwnd), gui.title(session.hwnd)
                screenshot = np.asarray(session.shot("bc1-alpha"))
                cy, cx = np.array(screenshot.shape[:2]) // 2
                center = screenshot[cy, cx, :3].tolist()
                if cases[name][1][2, 2, 3] == 255:
                    assert center == [0, 0, 0], (name, center)
                else:
                    assert center in ([40, 40, 40], [60, 60, 60]), (name, center)
                gui_results.append({"name": name, "title": gui.title(session.hwnd), "center_rgb": center})
        for name in ("drawing.kra", "drawing.ora", "tiled.xcf", "rgba.aseprite", "rgba.ktx", "rgba.vtf", "drawing.svgz", "drawing.emf", "drawing.wmf"):
            expected = cases[name][1]
            with gui.Session(exe, root / name, root, "gui-" + name.replace(".", "-"), one_to_one=True) as session:
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline and f"{expected.shape[1]}" not in gui.title(session.hwnd):
                    time.sleep(.05)
                assert str(expected.shape[1]) in gui.title(session.hwnd), gui.title(session.hwnd)
                session.require_foreground()
                shot = session.shot("loaded")
                assert shot is not None
                screenshot = np.asarray(shot)
                cy, cx = np.array(screenshot.shape[:2]) // 2
                assert np.max(np.abs(screenshot[cy-1:cy+2, cx-1:cx+2, :3].astype(int) - [200, 150, 100])) <= 2, name
                if name in ("drawing.svgz", "drawing.emf", "drawing.wmf"):
                    for _ in range(8):
                        gui.key(session.hwnd, 0x26)  # Up: zoom around the client-area center.
                    time.sleep(.5)
                    enlarged = np.asarray(session.shot("zoomed"))
                    cy, cx = np.array(enlarged.shape[:2]) // 2
                    assert np.max(np.abs(enlarged[cy-1:cy+2, cx-1:cx+2, :3].astype(int) - [200, 150, 100])) <= 2, name
                gui_results.append({"name": name, "title": gui.title(session.hwnd)})
    (root / "report.json").write_text(json.dumps({"passed": len(cases), "rejected": len(bad), "real": real, "gui": gui_results, "output": str(root)}, indent=2), "utf-8")
    print(f"PASS: {len(cases)} image cases, {len(bad)} rejected inputs; {root / 'report.json'}", flush=True)


if __name__ == "__main__":
    main()
