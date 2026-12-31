"""Verify large-image decode limits with isolated binaries and reports in TEMP.

Use --corpus for read-only real images; --gigapixel generates a grayscale PNG
above 2^31 pixels using streaming compression without allocating the source.
"""

import argparse
import ctypes as ct
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

REPO = Path(__file__).resolve().parents[1]


class MemoryInfo(ct.Structure):
    _fields_ = [("cb", ct.c_ulong), ("page_faults", ct.c_ulong)] + [
        (name, ct.c_size_t) for name in ("peak_working_set", "working_set", "peak_paged_pool",
                                        "paged_pool", "peak_nonpaged_pool", "nonpaged_pool",
                                        "pagefile", "peak_pagefile")]


def png(width, height, rows=None, color=0):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    result = bytearray(b"\x89PNG\r\n\x1a\n")
    result.extend(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, color, 0, 0, 0)))
    if rows is not None:
        compressor = zlib.compressobj(1)
        pending = bytearray()
        for row in rows:
            pending.extend(compressor.compress(row))
            if len(pending) >= 1024 * 1024:
                result.extend(chunk(b"IDAT", pending))
                pending.clear()
        pending.extend(compressor.flush())
        result.extend(chunk(b"IDAT", pending))
    result.extend(chunk(b"IEND", b""))
    return result


def main():
    sys.dont_write_bytecode = True
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=REPO / "x64/Release/JarkViewer.exe")
    parser.add_argument("--corpus", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--gigapixel", action="store_true")
    parser.add_argument("--alpha-gui", action="store_true", help="Serial hardware/WARP transparent-image zoom and pan tests")
    parser.add_argument("--baseline", type=Path, help="Optional earlier exe for the transparent-image memory comparison")
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-large-budget-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    exe = root / "JarkViewer.exe"
    shutil.copy2(args.exe, exe)
    dll = root / "JarkThumbnailProvider.dll"
    shutil.copy2(args.exe.parent / dll.name, dll)
    checks = []
    psapi = ct.WinDLL("psapi", use_last_error=True)
    psapi.GetProcessMemoryInfo.argtypes = [ct.c_void_p, ct.c_void_p, ct.c_ulong]

    def run(name, image=None, budget=None, expected=True, flags=(), size=None):
        report = root / (name + ".txt")
        env = os.environ.copy()
        env.pop("JARKVIEWER_DECODE_BUDGET_MIB", None)
        if budget is not None:
            env["JARKVIEWER_DECODE_BUDGET_MIB"] = str(budget)
        arguments = [str(exe), "--probe", *flags, "--out", str(report)]
        if image:
            arguments.append(str(image))
        before = image.stat() if image else None
        digest = hashlib.sha256(image.read_bytes()).hexdigest() if image else None
        started = time.monotonic()
        peak = 0
        with (root / (name + "-stderr.txt")).open("wb") as errors:
            process = subprocess.Popen(arguments, cwd=root, env=env, stdout=subprocess.DEVNULL,
                                       stderr=errors, creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                while process.poll() is None:
                    memory = MemoryInfo(cb=ct.sizeof(MemoryInfo))
                    if psapi.GetProcessMemoryInfo(ct.c_void_p(int(process._handle)), ct.byref(memory), memory.cb):
                        peak = max(peak, memory.peak_working_set)
                    if time.monotonic() - started > 300:
                        raise TimeoutError(name)
                    time.sleep(.02)
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()
        text = report.read_text(encoding="utf-8-sig", errors="replace") if report.exists() else ""
        unchanged = not image or (before.st_mtime_ns == image.stat().st_mtime_ns and
            digest == hashlib.sha256(image.read_bytes()).hexdigest())
        success = process.returncode == 0 and bool(text) and "[FAIL]" not in text and "0 failed" in text if image else \
            process.returncode == 0 and bool(text) and "[FAIL]" not in text
        passed = success == expected and unchanged and bool(text)
        if size:
            passed = passed and size in text
        if not expected:
            passed = passed and process.returncode == 1 and peak < 1024 ** 3 and time.monotonic() - started < 30
        item = dict(name=name, passed=passed, code=process.returncode, seconds=time.monotonic()-started,
                    peak_working_set_bytes=peak, input=str(image) if image else None,
                    sha256=digest, unchanged=unchanged, report=str(report))
        checks.append(item)
        (root / "report.json").write_text(json.dumps(dict(executable_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
            checks=checks), ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"{'PASS' if passed else 'FAIL'} {name}: code={process.returncode}, {item['seconds']:.3f}s, peak={peak/1024**2:.1f} MiB", flush=True)

    run("resample", flags=("--resample-test",))
    bad = root / "oversized.ppm"
    bad.write_bytes(b"P6\n2147483647 2147483647\n255\n")
    run("overflow-pnm", bad, expected=False)
    bad = root / "oversized.png"
    bad.write_bytes(png(1048577, 1, [b"\0" + bytes(1048577)]))
    run("oversized-edge-png", bad, expected=False)
    # Enough compressed pixels for both decoders to see a real, otherwise valid PNG.
    bad = root / "over-budget.png"
    row = b"\0" + bytes(16384 * 3)
    bad.write_bytes(png(16384, 16384, (row for _ in range(16384)), color=2))
    run("over-budget-png", bad, budget=512, expected=False)
    truncated = root / "truncated.png"
    # WIC tolerates missing trailing pixel data; an incomplete IHDR is unambiguous.
    truncated.write_bytes(png(32, 32, (b"\0" + bytes(32) for _ in range(32)))[:20])
    run("truncated-png", truncated, expected=False)
    invalid = root / "invalid-color.png"
    invalid.write_bytes(png(32, 32, (b"\0" + bytes(32) for _ in range(32)), color=7))
    run("invalid-color-png", invalid, expected=False)
    spec = importlib.util.spec_from_file_location("psd_helpers", REPO / "tools/test_psd_decode.py")
    helpers = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helpers)
    ct.OleDLL("ole32").CoInitialize(None)
    thumbnail = helpers.thumbnail_decoder(dll)
    checks.append(dict(name="Shell over-budget PNG", passed=thumbnail(bad.read_bytes(), edge=128) is None))

    if args.corpus:
        for index, image in enumerate(sorted(args.corpus.iterdir())):
            if image.is_file():
                run(f"real-{index}", image)
                run(f"real-small-budget-{index}", image, budget=512, expected=False)
    if args.gigapixel:
        large = root / "above-int32.png"
        row = b"\0" + bytes(65536)
        large.write_bytes(png(65536, 32769, (row for _ in range(32769))))
        run("above-int32-pixels", large, size="65536x32769")
    if args.alpha_gui:
        import numpy as np
        from PIL import Image

        transparent = root / "transparent-17001x2049.png"
        source = np.empty((2049, 17001, 4), dtype=np.uint8)
        x = np.arange(17001)
        for y in range(2049):
            source[y, :, 0] = (x // 7 + y // 13) % 251
            source[y, :, 1] = (x // 11 + y // 9) % 247
            source[y, :, 2] = (x // 17 + y // 5) % 239
            source[y, :, 3] = np.where((x // 113 + y // 97) % 3 == 0, 0, 96)
        Image.fromarray(source).save(transparent, compress_level=1)
        del source
        versions = [("baseline", args.baseline.resolve())] if args.baseline else []
        versions.append(("current", args.exe.resolve()))
        peaks = {}
        for version, executable in versions:
            for warp in (False, True):
                name = f"alpha-{version}-{'warp' if warp else 'hardware'}"
                output = root / name
                command = [sys.executable, "-I", str(REPO / "tools/test_large_image.py"),
                    "--exe", str(executable), "--image", str(transparent), "--size", "17001x2049",
                    "--enlarge", "--out", str(output)]
                if warp:
                    command.append("--warp")
                with (root / (name + ".log")).open("wb") as log:
                    result = subprocess.run(command, cwd=REPO, stdout=log, stderr=subprocess.STDOUT, timeout=300)
                metadata = json.loads((output / "report.json").read_text(encoding="utf-8"))
                passed = result.returncode == 0 and metadata.get("input_unchanged") and metadata.get("pan_passed")
                peak = metadata.get("peak_working_set_bytes", 0)
                peaks[version, warp] = peak
                checks.append(dict(name=name, passed=bool(passed), code=result.returncode,
                    peak_working_set_bytes=peak, report=str(output / "report.json")))
                print(f"{'PASS' if passed else 'FAIL'} {name}: peak={peak/1024**2:.1f} MiB", flush=True)
                if not passed:
                    (root / "report.json").write_text(json.dumps(dict(
                        executable_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=checks),
                        ensure_ascii=False, indent=2), encoding="utf-8")
                    return 1
        if args.baseline:
            for warp in (False, True):
                before, after = peaks.get(("baseline", warp), 0), peaks.get(("current", warp), 0)
                checks.append(dict(name=f"alpha memory reduction warp={warp}",
                    passed=bool(before and after and after < before * .8), before_bytes=before, after_bytes=after))
    (root / "report.json").write_text(json.dumps(dict(executable_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
        checks=checks), ensure_ascii=False, indent=2), encoding="utf-8")
    print(root / "report.json", flush=True)
    return 0 if all(item["passed"] for item in checks) else 1


if __name__ == "__main__":
    raise SystemExit(main())
