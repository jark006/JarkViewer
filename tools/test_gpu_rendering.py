"""Actual-window sampling/alpha regressions and repeatable process CPU measurements.

Run with python -I. Every executable, settings file, corpus and capture lives in TEMP.
CPU is reported both as core seconds and as a fraction of all logical processors.
The benchmark includes rendering; the existing --playback-test only measures delivery.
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
import struct
import subprocess
import tempfile
import time

import numpy as np
from PIL import Image


user = C.WinDLL("user32", use_last_error=True)
gdi = C.WinDLL("gdi32", use_last_error=True)
kernel = C.WinDLL("kernel32", use_last_error=True)
psapi = C.WinDLL("psapi", use_last_error=True)
ENUM = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
user.EnumWindows.argtypes = [ENUM, W.LPARAM]
user.GetWindowThreadProcessId.argtypes = [W.HWND, C.POINTER(W.DWORD)]
user.IsWindowVisible.argtypes = [W.HWND]
user.GetClientRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
user.GetWindowRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
user.GetWindowTextW.argtypes = [W.HWND, W.LPWSTR, C.c_int]
user.GetWindowLongW.argtypes = [W.HWND, C.c_int]
user.AdjustWindowRectEx.argtypes = [C.POINTER(W.RECT), W.DWORD, W.BOOL, W.DWORD]
user.SetWindowPos.argtypes = [W.HWND, W.HWND, C.c_int, C.c_int, C.c_int, C.c_int, W.UINT]
user.PostMessageW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
user.ShowWindow.argtypes = [W.HWND, C.c_int]
user.PrintWindow.argtypes = [W.HWND, W.HDC, W.UINT]
user.GetForegroundWindow.restype = W.HWND
user.SetForegroundWindow.argtypes = [W.HWND]
user.SetForegroundWindow.restype = W.BOOL
user.BringWindowToTop.argtypes = [W.HWND]
user.IsWindow.argtypes = [W.HWND]
user.GetCursorPos.argtypes = [C.POINTER(W.POINT)]
user.SetCursorPos.argtypes = [C.c_int, C.c_int]
user.AttachThreadInput.argtypes = [W.DWORD, W.DWORD, W.BOOL]
user.PeekMessageW.argtypes = [C.POINTER(W.MSG), W.HWND, W.UINT, W.UINT, W.UINT]
kernel.GetCurrentThreadId.restype = W.DWORD
user.GetDC.argtypes = [W.HWND]
user.GetDC.restype = W.HDC
user.ReleaseDC.argtypes = [W.HWND, W.HDC]
gdi.CreateCompatibleDC.argtypes = [W.HDC]
gdi.CreateCompatibleDC.restype = W.HDC
gdi.SelectObject.argtypes = [W.HDC, W.HANDLE]
gdi.SelectObject.restype = W.HANDLE
gdi.DeleteObject.argtypes = [W.HANDLE]
gdi.DeleteDC.argtypes = [W.HDC]
kernel.GetProcessTimes.argtypes = [W.HANDLE] + [C.POINTER(W.FILETIME)] * 4


class BitmapInfo(C.Structure):
    _fields_ = [("size", W.DWORD), ("width", W.LONG), ("height", W.LONG),
                ("planes", W.WORD), ("bits", W.WORD), ("compression", W.DWORD),
                ("image_size", W.DWORD), ("xppm", W.LONG), ("yppm", W.LONG),
                ("used", W.DWORD), ("important", W.DWORD), ("colors", W.DWORD * 3)]


class MemoryInfo(C.Structure):
    _fields_ = [("cb", W.DWORD), ("faults", W.DWORD)] + [
        (name, C.c_size_t) for name in ("peak_working_set", "working_set", "peak_paged", "paged",
                                      "peak_nonpaged", "nonpaged", "pagefile", "peak_pagefile")]


gdi.CreateDIBSection.argtypes = [W.HDC, C.POINTER(BitmapInfo), W.UINT,
                               C.POINTER(C.c_void_p), W.HANDLE, W.DWORD]
gdi.CreateDIBSection.restype = W.HBITMAP
psapi.GetProcessMemoryInfo.argtypes = [W.HANDLE, C.POINTER(MemoryInfo), W.DWORD]


def window(pid):
    found = []

    @ENUM
    def callback(hwnd, _):
        owner = W.DWORD()
        user.GetWindowThreadProcessId(hwnd, C.byref(owner))
        if owner.value == pid and user.IsWindowVisible(hwnd):
            rect = W.RECT()
            user.GetClientRect(hwnd, C.byref(rect))
            found.append(((rect.right - rect.left) * (rect.bottom - rect.top), hwnd))
        return True

    user.EnumWindows(callback, 0)
    return max(found, default=(0, None))[1]


def focus_window(hwnd):
    """Acquire foreground without typing into another application or changing global policy."""
    if not hwnd or not user.IsWindow(hwnd):
        return False
    message = W.MSG()
    user.PeekMessageW(C.byref(message), None, 0, 0, 0)  # create this thread's input queue
    current = kernel.GetCurrentThreadId()
    owner = W.DWORD()
    target = user.GetWindowThreadProcessId(hwnd, C.byref(owner))
    foreground = user.GetWindowThreadProcessId(user.GetForegroundWindow(), C.byref(owner))
    attached = []
    try:
        for thread in dict.fromkeys((foreground, target)):
            if thread and thread != current and user.AttachThreadInput(current, thread, True):
                attached.append(thread)
        user.BringWindowToTop(hwnd)
        user.SetForegroundWindow(hwnd)
    finally:
        for thread in reversed(attached):
            user.AttachThreadInput(current, thread, False)
    return user.GetForegroundWindow() == hwnd


def title(hwnd):
    buf = C.create_unicode_buffer(2048)
    user.GetWindowTextW(hwnd, buf, len(buf))
    return buf.value


def resize(hwnd, width, height):
    if user.GetForegroundWindow() != hwnd:
        raise RuntimeError("test window lost foreground; refusing resize interaction")
    user.ShowWindow(hwnd, 9)
    rect = W.RECT(0, 0, width, height)
    user.AdjustWindowRectEx(C.byref(rect), user.GetWindowLongW(hwnd, -16) & 0xffffffff,
                           False, user.GetWindowLongW(hwnd, -20) & 0xffffffff)
    if not user.SetWindowPos(hwnd, None, 30, 30, rect.right - rect.left,
                             rect.bottom - rect.top, 0x0044):
        raise C.WinError(C.get_last_error())
    time.sleep(0.6)


def capture(hwnd, path):
    rect = W.RECT()
    user.GetClientRect(hwnd, C.byref(rect))
    width, height = rect.right, rect.bottom
    dc = user.GetDC(hwnd)
    memdc = gdi.CreateCompatibleDC(dc)
    info = BitmapInfo(size=40, width=width, height=-height, planes=1, bits=32)
    bits = C.c_void_p()
    bitmap = gdi.CreateDIBSection(dc, C.byref(info), 0, C.byref(bits), None, 0)
    if not bitmap:
        raise C.WinError(C.get_last_error())
    previous = gdi.SelectObject(memdc, bitmap)
    try:
        if not user.PrintWindow(hwnd, memdc, 3):
            raise RuntimeError("PrintWindow failed")
        image = Image.frombytes("RGB", (width, height), C.string_at(bits, width * height * 4),
                                "raw", "BGRX")
        image.save(path)
        return np.asarray(image)
    finally:
        gdi.SelectObject(memdc, previous)
        gdi.DeleteObject(bitmap)
        gdi.DeleteDC(memdc)
        user.ReleaseDC(hwnd, dc)


def key(hwnd, vk):
    if user.GetForegroundWindow() != hwnd:
        raise RuntimeError("test window lost foreground; refusing keyboard interaction")
    user.PostMessageW(hwnd, 0x0100, vk, 0)
    user.PostMessageW(hwnd, 0x0101, vk, 0)
    time.sleep(0.4)


def settings(path, smooth=True, hardware=True, one_to_one=False, switch_animation=0, rotate_animation=False,
             ui_mode=2):
    data = bytearray(4096)
    data[:17] = b"JarkViewerSetting"
    struct.pack_into("<4iI3I", data, 32, 30, 30, 830, 630, 1, 100, 100, 1)
    data[66] = one_to_one
    data[67] = 0  # showNavigator: hide navigator, leave image pixels unobstructed
    data[68] = rotate_animation
    data[71] = 1
    struct.pack_into("<I", data, 72, switch_animation)
    struct.pack_into("<III", data, 80, 5, ui_mode, 2)  # slideshow seconds, theme, English
    data[1210] = smooth
    data[1211] = hardware
    extensions = b"png,bmp,gif,svg"
    data[3296:3296 + len(extensions)] = extensions
    path.write_bytes(data)


class Session:
    def __init__(self, exe, media, root, name, smooth=True, hardware=True, one_to_one=False,
                 no_ui=True, switch_animation=0, rotate_animation=False, env_overrides=None, ui_mode=2):
        # Helpers may be imported by a separate regression runner; keep Win32/GDI
        # coordinates physical even when that runner did not call main().
        user.SetThreadDpiAwarenessContext.argtypes = [C.c_void_p]
        user.SetThreadDpiAwarenessContext(C.c_void_p(-4))
        self.original_foreground = user.GetForegroundWindow()
        self.original_cursor = W.POINT()
        self.cursor_saved = bool(user.GetCursorPos(C.byref(self.original_cursor)))
        self.focus_lost = False
        self.directory = root / name
        self.directory.mkdir()
        self.exe = self.directory / "JarkViewer.exe"
        shutil.copy2(exe, self.exe)
        settings(self.directory / "JarkViewer.db", smooth, hardware, one_to_one, switch_animation, rotate_animation,
                 ui_mode)
        env = dict(os.environ, TEMP=str(self.directory), TMP=str(self.directory), JARKVIEWER_LOG="1")
        env.pop("JARKVIEWER_NO_UI", None)
        if no_ui:
            env["JARKVIEWER_NO_UI"] = "1"
        if env_overrides:
            env.update(env_overrides)
        self.proc = subprocess.Popen([str(self.exe), str(media)], cwd=self.directory, env=env,
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        deadline = time.monotonic() + 15
        self.hwnd = None
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"process exited during startup: {self.proc.returncode}")
            self.hwnd = window(self.proc.pid)
            if self.hwnd:
                break
            time.sleep(0.05)
        if not self.hwnd:
            self.close()
            raise RuntimeError("window not found")
        if not focus_window(self.hwnd):
            self.focus_lost = True
            self.close()
            raise RuntimeError("cannot focus test window; no mouse input was sent")
        user.SetCursorPos(1, 1)
        # Require original-image takeover, not the progressive thumbnail.
        if media.suffix.lower() in (".png", ".bmp"):
            with Image.open(media) as source:
                expected = f"{source.width}"
            while time.monotonic() < deadline and expected not in title(self.hwnd):
                time.sleep(0.05)
            if expected not in title(self.hwnd):
                self.close()
                raise RuntimeError(f"original image not ready: {title(self.hwnd)}")
        time.sleep(0.5)

    def close(self):
        if self.proc.poll() is None:
            # Respect user intervention: if another window gained focus during the
            # test, do not steal it back or overwrite the user's new cursor position.
            if not self.focus_lost and self.hwnd and user.GetForegroundWindow() == self.hwnd:
                if self.original_foreground and user.IsWindow(self.original_foreground):
                    focus_window(self.original_foreground)
                if self.cursor_saved:
                    user.SetCursorPos(self.original_cursor.x, self.original_cursor.y)
            if self.hwnd:
                user.PostMessageW(self.hwnd, 0x0010, 0, 0)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=10)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def shot(self, name):
        self.require_foreground()
        return capture(self.hwnd, self.directory / f"{name}.png")

    def require_foreground(self):
        if user.GetForegroundWindow() != self.hwnd:
            self.focus_lost = True
            raise RuntimeError("test window lost foreground; stopping GUI interaction")

    def cpu(self, seconds):
        self.require_foreground()
        def cpu_seconds():
            times = [W.FILETIME() for _ in range(4)]
            if not kernel.GetProcessTimes(W.HANDLE(int(self.proc._handle)), *(C.byref(v) for v in times)):
                raise C.WinError(C.get_last_error())
            return sum((v.dwHighDateTime << 32) + v.dwLowDateTime for v in times[2:]) / 1e7

        start_cpu, start_wall = cpu_seconds(), time.monotonic()
        samples = []
        smi = shutil.which("nvidia-smi")
        deadline = start_wall + seconds
        while time.monotonic() < deadline:
            if smi:
                try:
                    output = subprocess.run([smi, "--query-gpu=utilization.gpu,utilization.decoder,memory.used,power.draw",
                                             "--format=csv,noheader,nounits"], capture_output=True,
                                            text=True, timeout=2, creationflags=subprocess.CREATE_NO_WINDOW)
                    if output.returncode == 0:
                        samples.append([[float(value.strip()) for value in line.split(",")]
                                        for line in output.stdout.strip().splitlines()])
                except (ValueError, subprocess.TimeoutExpired, OSError):
                    pass  # optional telemetry, never substitute it for pixel/CPU assertions
            time.sleep(max(0, min(1, deadline - time.monotonic())))
        elapsed, used = time.monotonic() - start_wall, cpu_seconds() - start_cpu
        self.require_foreground()
        memory = MemoryInfo(cb=C.sizeof(MemoryInfo))
        psapi.GetProcessMemoryInfo(W.HANDLE(int(self.proc._handle)), C.byref(memory), C.sizeof(memory))
        if self.proc.poll() is not None:
            raise RuntimeError("process exited during CPU measurement")
        result = dict(wall_seconds=elapsed, cpu_core_seconds=used, single_core_percent=100 * used / elapsed,
                      all_cpu_percent=100 * used / elapsed / (os.cpu_count() or 1),
                      working_set_mib=memory.working_set / 1048576)
        if samples:
            # This is adapter-wide telemetry, including the desktop and other programs.
            result["adapter_samples"] = samples
            result["adapter_mean_gpu_decode_percent_memory_mib_power_watts"] = np.mean(samples, axis=0).tolist()
        return result


def corpus(root):
    if not root.resolve().is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("generated --corpus must be inside TEMP")
    root.mkdir(exist_ok=True)
    y, x = np.indices((2048, 2048))
    Image.fromarray((((x + y) & 1) * 255).astype(np.uint8)).save(root / "fine-checker.png")
    y, x = np.indices((96, 128))
    Image.fromarray((((x // 8 + y // 8) & 1) * 255).astype(np.uint8)).save(root / "checker.png")
    rgba = np.zeros((128, 128, 4), dtype=np.uint8)
    rgba[:, :, 1] = 255  # hidden green must never bleed into the visible red edge
    rgba[40:88, 40:88] = (255, 0, 0, 255)
    Image.fromarray(rgba).save(root / "alpha.png")
    quadrants = np.zeros((96, 128, 3), dtype=np.uint8)
    quadrants[:48, :64] = (255, 0, 0)
    quadrants[:48, 64:] = (0, 255, 0)
    quadrants[48:, :64] = (0, 0, 255)
    quadrants[48:, 64:] = (255, 255, 0)
    Image.fromarray(quadrants).save(root / "quadrants.png")
    wide = np.zeros((40, 33000, 3), dtype=np.uint8)
    wide[:] = (220, 70, 40)
    Image.fromarray(wide).save(root / "wide.png")
    # Exceed the single-texture limit with distinct quadrants, including odd dimensions.
    large = np.empty((1201, 17001, 3), dtype=np.uint8)
    large[:600, :8500] = (255, 0, 0)
    large[:600, 8500:] = (0, 255, 0)
    large[600:, :8500] = (0, 0, 255)
    large[600:, 8500:] = (255, 255, 0)
    Image.fromarray(large).save(root / "oversize-quadrants.png")
    video = root / "4k60.mp4"
    if not video.exists():
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                        "testsrc2=size=3840x2160:rate=60:duration=30", "-an", "-c:v", "libx264",
                        "-preset", "ultrafast", "-crf", "24", "-pix_fmt", "yuv420p", str(video)],
                       check=True, timeout=180)
    return root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--corpus", type=Path)
    parser.add_argument("--benchmark-only", action="store_true")
    parser.add_argument("--seconds", type=float, default=5)
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    # Old migration code can remove this legacy file even for an isolated executable.
    legacy = Path(os.environ["APPDATA"]) / "JarkViewer.db"
    if legacy.exists():
        raise RuntimeError(f"legacy settings migration would touch user data: {legacy}")
    try:
        user.SetProcessDpiAwarenessContext(C.c_void_p(-4))
    except AttributeError:
        pass
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-gpu-test-"))
    root.mkdir(parents=True, exist_ok=True)
    temp = Path(tempfile.gettempdir()).resolve()
    if not root.is_relative_to(temp):
        raise RuntimeError("--out must be inside TEMP")
    exe = args.exe.resolve()
    data = corpus(args.corpus.resolve() if args.corpus else root / "corpus")
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                  logical_cpus=os.cpu_count(), corpus=str(data), checks=[], benchmarks={})

    def check(name, condition, **metrics):
        report["checks"].append(dict(name=name, passed=bool(condition), **metrics))
        print(f"{'PASS' if condition else 'FAIL'} {name}: {metrics}", flush=True)

    try:
        if not args.benchmark_only:
            with Session(exe, data / "fine-checker.png", root, "downscale-nearest-setting", smooth=False) as s:
                resize(s.hwnd, 640, 480)
                shot = s.shot("downscale")[160:320, 240:400, 0]
                check("downscale anti-aliases with smoothing disabled", 105 < shot.mean() < 150
                      and shot.std() < 12, mean=float(shot.mean()), std=float(shot.std()))
            for smooth in (False, True):
                with Session(exe, data / "checker.png", root, f"enlarge-{smooth}", smooth=smooth) as s:
                    resize(s.hwnd, 960, 720)
                    shot = s.shot("enlarge")[270:450, 360:600, 0]
                    middle = float(((shot > 16) & (shot < 239)).mean())
                    check(f"enlarge follows smoothing={smooth}", middle > 0.025 if smooth else middle < 0.01,
                          intermediate_fraction=middle)
            with Session(exe, data / "checker.png", root, "one-to-one", one_to_one=True) as s:
                resize(s.hwnd, 640, 480)
                shot = s.shot("one-to-one")[220:260, 290:350, 0]
                check("100 percent preserves exact pixels", float(((shot > 5) & (shot < 250)).mean()) < 0.01
                      and (shot < 5).mean() > 0.1 and (shot > 250).mean() > 0.1,
                      intermediate_fraction=float(((shot > 5) & (shot < 250)).mean()))
            with Session(exe, data / "quadrants.png", root, "rotations", one_to_one=True) as s:
                resize(s.hwnd, 640, 480)
                colors = np.array([[[255, 0, 0], [0, 255, 0]], [[0, 0, 255], [255, 255, 0]]])
                for rotation in range(4):
                    width, height = (96, 128) if rotation & 1 else (128, 96)
                    shot = s.shot(f"rotation-{rotation}")
                    samples = np.array([[shot[240 - height // 4, 320 - width // 4], shot[240 - height // 4, 320 + width // 4]],
                                        [shot[240 + height // 4, 320 - width // 4], shot[240 + height // 4, 320 + width // 4]]])
                    error = int(np.max(np.abs(samples.astype(int) - np.rot90(colors, -rotation))))
                    check(f"GPU rotation {rotation * 90} degrees", error <= 2, max_rgb_error=error)
                    key(s.hwnd, ord("E"))
            with Session(exe, data / "quadrants.png", root, "rotation-animation", one_to_one=True,
                         rotate_animation=True) as s:
                resize(s.hwnd, 640, 480)
                user.PostMessageW(s.hwnd, 0x0100, ord("E"), 0)
                user.PostMessageW(s.hwnd, 0x0101, ord("E"), 0)
                sizes = []
                for frame in range(6):
                    time.sleep(.02)
                    shot = s.shot(f"rotating-{frame}").astype(int)
                    mask = shot.max(axis=2) - shot.min(axis=2) > 64
                    ys, xs = np.where(mask)
                    sizes.append([int(xs.max() - xs.min() + 1), int(ys.max() - ys.min() + 1)])
                check("GPU rotation has intermediate angles", any(width > 133 or height > 133 for width, height in sizes),
                      colored_bounds=sizes)
                time.sleep(.2)
                shot = s.shot("rotation-landed")
                samples = np.array([[shot[208, 296], shot[208, 344]], [shot[272, 296], shot[272, 344]]])
                check("GPU rotation animation preserves final 100 percent pixels",
                      np.max(np.abs(samples.astype(int) - np.rot90(colors, -1))) <= 2)
                s.close()
                log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                check("GPU rotation animation exercises asynchronous path", "GPU 旋转动画" in log)
            with Session(exe, data / "alpha.png", root, "alpha") as s:
                resize(s.hwnd, 640, 640)
                shot = s.shot("checkerboard")
                transparent = shot[100:200, 100:200].astype(int)
                gray = np.max(transparent, axis=2) - np.min(transparent, axis=2)
                check("transparent checkerboard remains visible", gray.max() < 3
                      and len(np.unique(transparent[:, :, 0])) >= 2,
                      gray_chroma=int(gray.max()), gray_levels=len(np.unique(transparent[:, :, 0])))
                region = shot[200:440, 200:440].astype(int)
                check("hidden green does not bleed through alpha", int((region[:, :, 1] - region[:, :, 2]).max()) < 4,
                      green_excess=int((region[:, :, 1] - region[:, :, 2]).max()))
            with Session(exe, data / "wide.png", root, "oversize", one_to_one=True) as s:
                resize(s.hwnd, 640, 480)
                before = s.shot("initial-fit")
                # Extremely wide images can start fitted despite the 1:1 preference;
                # explicitly toggle the actual view rather than assuming startup policy.
                if abs(float(before[235:245, 310:330, 0].mean()) - 220) > 8:
                    key(s.hwnd, ord("5"))
                center = s.shot("wide")[235:245, 310:330].mean(axis=(0, 1))
                check("oversize image retains full-resolution crop", np.max(np.abs(center - [220, 70, 40])) < 8,
                      center_rgb=center.tolist())

            pages = root / "transition-corpus"
            with Session(exe, data / "oversize-quadrants.png", root, "oversize-rotations", one_to_one=True) as s:
                resize(s.hwnd, 640, 480)
                if not title(s.hwnd).endswith("100%"):
                    key(s.hwnd, ord("5"))
                colors = np.array([[[255, 0, 0], [0, 255, 0]], [[0, 0, 255], [255, 255, 0]]])
                for rotation in range(4):
                    shot = s.shot(f"rotation-{rotation}")
                    samples = np.array([[shot[180, 260], shot[180, 380]],
                                        [shot[300, 260], shot[300, 380]]])
                    error = int(np.max(np.abs(samples.astype(int) - np.rot90(colors, -rotation))))
                    check(f"oversize crop rotation {rotation * 90} degrees", error <= 2, max_rgb_error=error)
                    key(s.hwnd, ord("E"))
                before_uploads = (s.directory / "JarkViewer.log").read_text(encoding="utf-8").count("GPU 画布：上传源图")
                key(s.hwnd, ord("D"))
                shot = s.shot("pan-inside-margin")
                after_uploads = (s.directory / "JarkViewer.log").read_text(encoding="utf-8").count("GPU 画布：上传源图")
                check("oversize small pan reuses texture", before_uploads == after_uploads,
                      uploads_before=before_uploads, uploads_after=after_uploads)
                check("oversize pan exposes original pixels", np.max(np.abs(shot[180, 260].astype(int) - [0, 255, 0])) <= 2)

            pages.mkdir()
            Image.new("RGB", (256, 192), (255, 0, 0)).save(pages / "a.png")
            Image.new("RGB", (256, 192), (0, 0, 255)).save(pages / "b.png")
            for mode in (1, 2):
                with Session(exe, pages / "a.png", root, f"transitions-{mode}", switch_animation=mode) as s:
                    resize(s.hwnd, 640, 480)
                    time.sleep(.4)  # let the second image finish background preloading
                    for direction, expected in ((0x27, [0, 0, 255]), (0x25, [255, 0, 0])):
                        user.PostMessageW(s.hwnd, 0x0100, direction, 0)
                        user.PostMessageW(s.hwnd, 0x0101, direction, 0)
                        means = []
                        for frame in range(6):
                            time.sleep(.02)
                            means.append(s.shot(f"slide-{direction}-{frame}").mean(axis=(0, 1)))
                        time.sleep(.2)
                        color = s.shot(f"landed-{direction}")[235:245, 315:325].mean(axis=(0, 1))
                        check(f"GPU slide mode={mode} direction={direction} shows both images",
                              any(rgb[0] > 10 and rgb[2] > 10 for rgb in means), frame_mean_rgb=[rgb.tolist() for rgb in means])
                        check(f"GPU slide mode={mode} direction={direction} lands correctly",
                              np.max(np.abs(color - expected)) < 3, center_rgb=color.tolist())
                    user.PostMessageW(s.hwnd, 0x0100, 0x27, 0)
                    user.PostMessageW(s.hwnd, 0x0101, 0x27, 0)
                    time.sleep(.04)
                    resize(s.hwnd, 800, 600)
                    color = s.shot("cancelled-by-resize")[295:305, 395:405].mean(axis=(0, 1))
                    check(f"GPU slide mode={mode} survives resize", np.max(np.abs(color - [0, 0, 255])) < 3,
                          center_rgb=color.tolist())
                    s.close()
                    log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
                    check(f"GPU slide mode={mode} exercises snapshot path", "GPU 切图动画" in log and "完成" in log)

        with Session(exe, data / "fine-checker.png", root, "idle-image", no_ui=False) as s:
            resize(s.hwnd, 1280, 720)
            report["benchmarks"]["idle_image"] = s.cpu(args.seconds)
        with Session(exe, data / "4k60.mp4", root, "video", no_ui=False) as s:
            resize(s.hwnd, 1280, 720)
            first = s.shot("playing-start")
            report["benchmarks"]["4k60_playing"] = s.cpu(args.seconds)
            last = s.shot("playing-end")
            check("video actually advances", float(np.abs(first.astype(float) - last).mean()) > 1,
                  pixel_change=float(np.abs(first.astype(float) - last).mean()))
            key(s.hwnd, 0x20)
            report["benchmarks"]["paused_video"] = s.cpu(args.seconds)
            resize(s.hwnd, 960, 540)
            shot = s.shot("paused-resize")
            check("paused resize still presents video", shot[150:390, 200:760].std() > 20,
                  std=float(shot[150:390, 200:760].std()))
            s.close()  # path totals are logged when the decoder releases its frame pool
            log = (s.directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
            report["video_log"] = log
            if not args.benchmark_only:
                check("hardware GPU presentation is exercised", "GPU direct d3d11va" in log)
                # Metadata-only and audio decoders also log zero totals.
                matches = list(re.finditer(r"gpu_frames=(\d+) cpu_frames=(\d+) hw_readbacks=(\d+)", log))
                totals = max(matches, key=lambda match: int(match[1]), default=None)
                check("normal hardware playback never reads frames back to CPU", totals is not None
                      and int(totals[1]) > 0 and int(totals[2]) == 0 and int(totals[3]) == 0,
                      path_totals=totals.group(0) if totals else None)
                presentation = re.search(r"video_frames=(\d+) playing_ms=(\d+) paused_ms=(\d+) pts_ms=(\d+)", log)
                fps = (1000 * int(presentation[1]) / int(presentation[2])) if presentation and int(presentation[2]) else 0
                check("4K60 presentation keeps pace", fps >= 54 and "Present 失败" not in log,
                      presented_fps=fps, presentation=presentation.group(0) if presentation else None)
        print(json.dumps(report["benchmarks"], indent=2), flush=True)
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if all(item["passed"] for item in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
