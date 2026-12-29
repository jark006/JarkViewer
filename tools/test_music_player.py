"""Music covers, spectrum, persistent controls and seek gesture regression.

Run with python -I. Generated media, isolated executables/settings and screenshots
stay in TEMP; foreground is verified before every mouse or keyboard interaction.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, key, resize, user
from test_live_resize import screen
import numpy as np
from PIL import Image, ImageDraw

user.ClientToScreen.argtypes = [W.HWND, C.POINTER(W.POINT)]
user.GetDpiForWindow.argtypes = [W.HWND]


class CURSORINFO(C.Structure):
    _fields_ = [("cbSize", W.DWORD), ("flags", W.DWORD), ("hCursor", W.HANDLE), ("ptScreenPos", W.POINT)]


user.GetCursorInfo.argtypes = [C.POINTER(CURSORINFO)]
user.GetCursorInfo.restype = W.BOOL


def cursor_visible():
    info = CURSORINFO()
    info.cbSize = C.sizeof(info)
    if not user.GetCursorInfo(C.byref(info)):
        raise C.WinError(C.get_last_error())
    return bool(info.flags & 1)  # CURSOR_SHOWING


def message(session, code, x, y, state=0):
    session.require_foreground()
    user.PostMessageW(session.hwnd, code, state, ((y & 65535) << 16) | (x & 65535))


def move(session, x, y, state=0):
    session.require_foreground()
    point = W.POINT(x, y)
    user.ClientToScreen(session.hwnd, C.byref(point))
    user.SetCursorPos(point.x, point.y)
    message(session, 0x200, x, y, state)
    time.sleep(.08)


def click(session, x, y, up=None):
    move(session, x, y)
    message(session, 0x201, x, y, 1)
    time.sleep(.08)
    # Deliberately no intervening mousemove: release must commit its own position.
    message(session, 0x202, *(up or (x, y)))
    time.sleep(.3)


def generate(root):
    cover = Image.new("RGB", (720, 480), (245, 10, 190))
    draw = ImageDraw.Draw(cover)
    draw.rectangle((120, 0, 599, 479), fill=(35, 105, 200))
    draw.rectangle((360, 0, 599, 239), fill=(225, 170, 35))
    draw.rectangle((120, 240, 359, 479), fill=(25, 190, 100))
    draw.ellipse((290, 160, 430, 300), fill=(210, 55, 45))
    cover.save(root / "cover.jpg", quality=98)
    cover.save(root / "cover.png")

    def run(*args):
        subprocess.run(["ffmpeg", "-y", "-v", "error", *map(str, args)], check=True,
                       capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)

    run("-f", "lavfi", "-i", "aevalsrc=0.16*(0.6+0.4*sin(2*PI*t))*sin(2*PI*(220+660*floor(mod(t\\,4)/2))*t):s=48000:d=30",
        root / "plain.wav")
    for extension, image, codec in (("mp3", "cover.jpg", "mjpeg"),
                                    ("flac", "cover.png", "png"), ("m4a", "cover.jpg", "mjpeg")):
        run("-i", root / "plain.wav", "-i", root / image, "-map", "0:a", "-map", "1:v",
            "-c:v", codec, "-disposition:v", "attached_pic", root / f"cover.{extension}")
    run("-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=30", "-i", root / "plain.wav",
        "-i", root / "cover.jpg", "-map", "0:v", "-map", "1:a", "-map", "2:v",
        "-c:v:0", "libx264", "-preset", "ultrafast", "-c:v:1", "mjpeg", "-c:a", "aac",
        "-disposition:v:1", "attached_pic", root / "movie.mp4")
    # Keep single-media regressions independent of same-folder automatic playback.
    media = []
    for name in ("cover.mp3", "cover.flac", "cover.m4a", "plain.wav", "movie.mp4"):
        folder = root / ("single-" + name.replace(".", "-"))
        folder.mkdir()
        destination = folder / name
        shutil.copy2(root / name, destination)
        media.append(destination)
    return media


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"], default=["hardware", "warp"])
    parser.add_argument("--formats", nargs="+", default=["mp3", "flac", "m4a", "wav", "mp4"])
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-music-player-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    media = generate(root)
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    try:
        for device in args.devices:
            for path in media:
                if path.suffix[1:] not in args.formats:
                    continue
                case = f"{device}-{path.suffix[1:]}"
                with Session(exe, path, root, case, no_ui=False,
                             env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                    resize(session.hwnd, 1000, 720)
                    move(session, 500, 90)
                    if path.suffix == ".mp4":
                        check(f"{case}: cursor is visible after moving",
                              cursor_visible())
                        session.require_foreground()
                        time.sleep(3.15)
                        session.require_foreground()
                        check(f"{case}: cursor hides after three idle seconds",
                              not cursor_visible())
                        move(session, 504, 90)
                        check(f"{case}: cursor reappears after moving",
                              cursor_visible())
                    playing = session.shot("playing")
                    if path.suffix == ".mp3":
                        before_context = session.shot("before-music-context-menu")
                        message(session, 0x204, 500, 170, 2)  # WM_RBUTTONDOWN on the record cover
                        message(session, 0x205, 500, 170)      # WM_RBUTTONUP
                        time.sleep(.2)
                        context_menu = session.shot("music-context-menu-over-cover")
                        menu_region = np.s_[150:520, 440:860]
                        check(f"{case}: context menu renders above the record cover",
                              np.abs(before_context[menu_region].astype(float) -
                                     context_menu[menu_region].astype(float)).mean() > 5)
                        key(session.hwnd, 0x1B)
                        time.sleep(.15)
                        key(session.hwnd, ord("W"))
                        volume_osd = session.shot("volume-osd-speaker")
                        osd_height, osd_width = volume_osd.shape[:2]
                        scale = user.GetDpiForWindow(session.hwnd) / 96
                        osd_left = round((osd_width - 132 * scale) / 2 + 15 * scale)
                        speaker_region = np.s_[round(osd_height * .10 + 22 * scale - 13 * scale):
                                               round(osd_height * .10 + 22 * scale + 13 * scale),
                                               osd_left:round(osd_left + 40 * scale)]
                        bright_speaker_pixels = np.all(volume_osd[speaker_region][:, :, :3] > 180, axis=2).sum()
                        check(f"{case}: volume OSD draws a distinct speaker silhouette",
                              bright_speaker_pixels > 100, bright_pixels=int(bright_speaker_pixels))
                    key(session.hwnd, 32)
                    paused = session.shot("paused")
                    height, width = paused.shape[:2]
                    scale = user.GetDpiForWindow(session.hwnd) / 96
                    bar = round(50 * scale)
                    icon = np.s_[height - bar + round(8 * scale):height - round(8 * scale),
                                 bar + round(8 * scale):2 * bar - round(8 * scale)]

                    def state(image):
                        a = np.abs(image[icon].astype(float) - playing[icon]).mean()
                        b = np.abs(image[icon].astype(float) - paused[icon]).mean()
                        return "playing" if a < b else "paused"

                    # Sample below the time label so progress can be measured independently.
                    left = paused[height - 3, 4 * bar + 2].astype(float)
                    right = paused[height - 3, width - bar - 3].astype(float)

                    def position(image):
                        row = image[height - 3, 4 * bar:width - bar].astype(float)
                        filled = np.linalg.norm(row - left, axis=1) < np.linalg.norm(row - right, axis=1)
                        return float(filled.mean())

                    is_music = path.suffix != ".mp4"
                    if is_music:
                        key(session.hwnd, 0x09)  # Show media information.
                        panel_open = session.shot("media-information-open")
                        panel_width = round((width - 24 * scale) / 4)
                        close_size = 18 * scale
                        close_x = round(12 * scale + panel_width - close_size - 4 * scale + close_size / 2)
                        close_y = round(12 * scale + 4 * scale + close_size / 2)
                        move(session, close_x, close_y)
                        close_hover = session.shot("media-information-close-hover")
                        close_rect = np.s_[round(16 * scale):round(16 * scale + close_size),
                                           round(close_x-close_size/2):round(close_x+close_size/2)]
                        red_close_pixels = ((close_hover[close_rect][:, :, 0] > 150) &
                                            (close_hover[close_rect][:, :, 1] < 100) &
                                            (close_hover[close_rect][:, :, 2] < 100)).sum()
                        check(f"{case}: media information close button highlights on hover",
                              red_close_pixels > 10, red_pixels=int(red_close_pixels))
                        click(session, close_x, close_y)
                        panel_closed = session.shot("media-information-closed")
                        panel_region = np.s_[:height-bar, :max(1, panel_width)]
                        panel_change = np.abs(panel_open[panel_region].astype(float)-panel_closed[panel_region].astype(float))
                        closed_difference = np.abs(paused[panel_region].astype(float)-panel_closed[panel_region].astype(float)).mean()
                        icon_difference = np.abs(paused[icon].astype(float)-panel_closed[icon].astype(float)).mean()
                        changed_pixels = int((panel_change.max(axis=2) > 20).sum())
                        # The closed panel must restore the paused canvas. Averaging its
                        # sparse text over the entire panel depends on metadata length.
                        check(f"{case}: media information close button closes panel without toggling playback",
                              changed_pixels > 100 * scale * scale and closed_difference < 1 and icon_difference < 5,
                              changed_pixels=changed_pixels, closed_difference=float(closed_difference),
                              icon_difference=float(icon_difference), scale=float(scale))
                        first_line = panel_change[round(20*scale):round(34*scale)]
                        columns = np.flatnonzero((first_line.max(axis=2) > 40).any(axis=0))
                        text_span = int(columns[-1]-columns[0]) if columns.size else 0
                        check(f"{case}: information text wraps across the available width",
                              text_span > 32 * scale, first_line_span=text_span)
                        check(f"{case}: progress remains visible away from controls",
                              np.linalg.norm(left - right) > 12)
                    else:
                        move(session, width // 2, height - bar // 2)
                        visible = session.shot("video-controls-shown")
                        move(session, width // 2, 90)
                        hidden = session.shot("video-controls-hidden")
                        check(f"{case}: video controls still auto-hide",
                              np.abs(visible[height-bar:].astype(float) - hidden[height-bar:]).mean() > 5)
                        # Keep controls visible to build comparable button templates.
                        move(session, width // 2, height - bar // 2)
                        paused = session.shot("video-paused-template")
                        key(session.hwnd, 32)
                        playing = session.shot("video-playing-template")
                        key(session.hwnd, 32)
                        left = paused[height - 3, 4 * bar + 2].astype(float)
                        right = paused[height - 3, width - bar - 3].astype(float)

                    # Observe the track and time while the gesture is still held;
                    # a click-and-release test cannot detect missing drag repaints.
                    time_region = np.s_[height-bar+15:height-15,
                                        (3*bar+width)//2-100:(3*bar+width)//2+100]
                    for prior_state in ("paused", "playing"):
                        if prior_state == "playing":
                            key(session.hwnd, 32)
                        x = round(4 * bar + (width - 5 * bar) * .1)
                        y = height - bar//2
                        move(session, x, y)
                        message(session, 0x201, x, y, 1)
                        try:
                            time.sleep(.15)
                            previous = screen(session, f"{prior_state}-drag-start")
                            for fraction in (.4, .8, .15):
                                x = round(4 * bar + (width - 5 * bar) * fraction)
                                move(session, x, y, 1)
                                time.sleep(.15)
                                held = screen(session, f"{prior_state}-drag-held-{fraction}")
                                check(f"{case}: {prior_state} drag updates progress before release {fraction}",
                                      abs(position(held)-fraction) < .025, fraction=position(held))
                                # Compare only bright glyphs, not the track fill under the label.
                                a = np.all(previous[time_region] > 220, axis=2)
                                b = np.all(held[time_region] > 220, axis=2)
                                check(f"{case}: {prior_state} drag updates time before release {fraction}",
                                      np.count_nonzero(a != b) > 5)
                                previous = held
                        finally:
                            message(session, 0x202, x, y)
                        time.sleep(.35)
                        released = screen(session, f"{prior_state}-drag-released")
                        check(f"{case}: held drag preserves original state on release {prior_state}",
                              state(released) == prior_state)
                        if prior_state == "playing":
                            key(session.hwnd, 32)

                    for fraction in (.25, .6, .1):
                        x = round(4 * bar + (width - 5 * bar) * fraction)
                        click(session, x, height - bar // 2)
                        # Remove button hover only; video track hover remains visible.
                        shot = session.shot(f"paused-seek-{fraction}")
                        check(f"{case}: paused seek {fraction} preserves pause", state(shot) == "paused")
                        check(f"{case}: paused seek {fraction} lands at target",
                              abs(position(shot) - fraction) < .04, fraction=position(shot))

                    key(session.hwnd, 32)
                    click(session, round(4 * bar + (width - 5 * bar) * .35), height - bar // 2,
                          up=(round(4 * bar + (width - 5 * bar) * .7), 90))
                    if not is_music:
                        move(session, width // 2, height - bar // 2)
                    shot = session.shot("playing-seek-release-position")
                    check(f"{case}: playing seek resumes promptly", state(shot) == "playing")
                    check(f"{case}: seek uses release position", abs(position(shot) - .7) < .06,
                          fraction=position(shot))

                    # Cancellation must disarm the button and never leak a later toggle.
                    message(session, 0x201, 3 * bar // 2, height - bar // 2, 1)
                    session.require_foreground()
                    user.PostMessageW(session.hwnd, 0x1f, 0, 0)  # WM_CANCELMODE
                    message(session, 0x202, 3 * bar // 2, height - bar // 2)
                    move(session, width // 2, height - bar // 2 if not is_music else 90)
                    shot = session.shot("cancelled-play-button")
                    check(f"{case}: cancelled play press does not toggle", state(shot) == "playing")

                    if is_music:
                        move(session, width // 2, 90)
                        first = session.shot("animation-a")
                        time.sleep(.8)
                        second = session.shot("animation-b")
                        region = np.s_[100:430, width//2-190:width//2+190]
                        def spectrum_pixels(image):
                            colored = (image[:, :, 0] < 15) & (image[:, :, 1] > 70) & (image[:, :, 2] > 120)
                            colored[image.shape[0]-bar:] = False
                            # The wide baseline distinguishes the equalizer from the
                            # same-color label on the fallback record above it.
                            rows = np.flatnonzero(colored.sum(axis=1) > image.shape[1] * .25)
                            if not len(rows):
                                return np.zeros_like(colored)
                            colored[:max(0, int(rows[-1])-round(40*scale))] = False
                            return colored
                        spectrum = spectrum_pixels(first) | spectrum_pixels(second)
                        spectrum[height-bar:] = False
                        check(f"{case}: spectrum animation is visible",
                              spectrum.sum() > 100 and
                              np.abs(first.astype(float) - second)[spectrum].mean() > .2)
                        record_region = np.s_[16:round(195*scale), width//2-round(150*scale):width//2+round(150*scale)]
                        check(f"{case}: record rotates while playing",
                              np.abs(first[record_region].astype(float) - second[record_region]).mean() > .015)
                        if path.suffix != ".wav":
                            blue = (first[:, :, 2] > 150) & (first[:, :, 0] > 15) & (first[:, :, 0] < 90) & (first[:, :, 1] < 140)
                            ys, xs = np.where(blue[:height-bar])
                            check(f"{case}: cover is a centered disc at a suitable size",
                                  len(xs) > 300 and abs(float(xs.mean()) - width/2) < 120 and
                                  xs.max() - xs.min() < 310 * scale and ys.max() - ys.min() < 310 * scale,
                                  blue_pixels=len(xs))
                            magenta = (first[:, :, 0] > 180) & (first[:, :, 1] < 60) & (first[:, :, 2] > 140)
                            check(f"{case}: non-square cover uses a center crop", magenta[:height-bar].sum() < 50)
                        key(session.hwnd, 32)
                        time.sleep(.25)
                        still = session.shot("paused-animation-a")
                        time.sleep(.55)
                        again = session.shot("paused-animation-b")
                        check(f"{case}: pause freezes spectrum and record",
                              np.abs(still[region].astype(float) - again[region]).mean() < .05)

                        for small_width, small_height in ((640, 480), (600, 420)):
                            resize(session.hwnd, small_width, small_height)
                            small = session.shot(f"small-{small_width}-{small_height}")
                            sh, sw = small.shape[:2]
                            colors = spectrum_pixels(small)
                            colors[sh-bar:] = False
                            sy, sx = np.where(colors)
                            check(f"{case}: small window {small_width}x{small_height} retains spectrum",
                                  len(sx) > 20 and sx.min() >= 0 and sx.max() < sw and sy.max() < sh-bar)
                            record = small[:max(16, int(sy.min())-5), sw//2-60:sw//2+60]
                            saturated = record.max(axis=2).astype(float) - record.min(axis=2)
                            check(f"{case}: small window retains record above spectrum",
                                  record.size > 0 and (saturated > 60).sum() > 20)

                    check(f"{case}: process stays alive", session.proc.poll() is None)
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if report["checks"] and all(x["passed"] for x in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
