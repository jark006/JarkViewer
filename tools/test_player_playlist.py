"""Same-folder player navigation, playback modes, scrollbar, EOF and layout regression.

Run with python -I. All files, settings, executable copies and reports stay in TEMP.
GUI input is serialized and checked for foreground ownership before each action.
"""

import argparse
import ctypes as C
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np
from test_gpu_rendering import Session, key, resize, title, user
from test_music_player import click, message, move

user.ShowWindow.argtypes = [C.c_void_p, C.c_int]


def generate(root):
    folder = root / "media"
    folder.mkdir()
    for name, color, duration in (("video2.mp4", "red", 2), ("video10.mp4", "blue", 30),
                                  ("video20.mp4", "green", 2)):
        subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                        f"color=c={color}:s=640x360:r=30:d={duration}", "-c:v", "libx264",
                        "-pix_fmt", "yuv420p", str(folder / name)], check=True,
                       capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
    (folder / "video3.mp4").write_bytes(b"intentionally invalid media")
    (folder / "audio3.wav").write_bytes(b"invalid audio must not appear in video list")
    shutil.copy2(folder / "video2.mp4", folder / "video1.mp4")
    user_attributes = C.WinDLL("kernel32", use_last_error=True)
    user_attributes.SetFileAttributesW.argtypes = [C.c_wchar_p, C.c_uint32]
    if not user_attributes.SetFileAttributesW(str(folder / "video1.mp4"), 2):
        raise C.WinError(C.get_last_error())
    sub = folder / "subfolder"
    sub.mkdir()
    shutil.copy2(folder / "video2.mp4", sub / "video0.mp4")
    audio = root / "audio"
    audio.mkdir()
    for number in (2, 10):
        subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                        "sine=frequency=440:duration=3", str(audio / f"audio{number}.wav")],
                       check=True, capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
    shutil.copy2(folder / "video2.mp4", audio / "movie.mp4")
    large = root / "large-list"
    large.mkdir()
    for number in range(1, 61):
        shutil.copy2(folder / "video10.mp4", large / f"video{number}.mp4")
    portrait = root / "portrait"
    portrait.mkdir()
    subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                    "color=c=magenta:s=360x640:r=30:d=30", "-c:v", "libx264",
                    "-pix_fmt", "yuv420p", str(portrait / "tall.mp4")], check=True,
                   capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
    return folder, audio, large, portrait


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-playlist-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        raise RuntimeError("--out must be inside TEMP")
    root.mkdir(parents=True, exist_ok=True)
    folder, audio, large, portrait = generate(root)
    exe = args.exe.resolve()
    report = dict(executable=str(exe), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **values):
        report["checks"].append(dict(name=name, passed=bool(passed), **values))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {values}", flush=True)

    def wait_file(session, name, timeout=4):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and not title(session.hwnd).startswith(name + " -"):
            session.require_foreground()
            time.sleep(.05)
        return title(session.hwnd).startswith(name + " -")

    def double_click(session, x, y):
        move(session, x, y)
        for _ in range(2):
            message(session, 0x201, x, y, 1)
            time.sleep(.04)
            message(session, 0x202, x, y)
            time.sleep(.06)
        time.sleep(.25)

    def refresh(session, x):
        move(session, x, 15)
        message(session, 0x204, x, 15, 2)
        message(session, 0x205, x, 15)
        time.sleep(.15)
        # The ImGui popup is positioned at the right-click point; click its single refresh item.
        scale = user.GetDpiForWindow(session.hwnd) / 96
        click(session, x + round(14 * scale), 15 + round(20 * scale))
        time.sleep(.25)

    def ctrl_key(session, vk):
        session.require_foreground()
        user.keybd_event(0x11, 0, 0, 0)
        try:
            time.sleep(.08)
            key(session.hwnd, vk)
        finally:
            user.keybd_event(0x11, 0, 2, 0)
        time.sleep(.1)

    try:
        for device in ("hardware", "warp"):
            with Session(exe, folder / "video10.mp4", root, device, no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                resize(session.hwnd, 1000, 720)
                key(session.hwnd, 32)
                key(session.hwnd, ord("L"))
                user.ShowWindow(session.hwnd, 3)  # SW_MAXIMIZE
                time.sleep(.5)
                maximized = session.shot("maximized-mode-tooltip-base")
                max_height, max_width = maximized.shape[:2]
                scale = user.GetDpiForWindow(session.hwnd) / 96
                bar = round(50 * scale)
                mode_x = round(3.5 * bar)
                move(session, max_width//2, max_height//2)
                base = session.shot("maximized-mode-tooltip-hidden")
                move(session, mode_x, max_height-bar//2)
                tooltip = session.shot("maximized-mode-tooltip-visible")
                tooltip_region = np.s_[max(0, max_height-bar-round(80*scale)):max_height-bar-round(2*scale),
                                       max(0, mode_x-round(120*scale)):min(max_width, mode_x+round(120*scale))]
                check(f"{device}: mode tooltip renders above overlays when maximized",
                      np.abs(base[tooltip_region].astype(float)-tooltip[tooltip_region]).mean() > 1)
                user.ShowWindow(session.hwnd, 9)  # SW_RESTORE
                resize(session.hwnd, 1000, 720)
                move(session, 300, 70)
                paused = session.shot("playlist-paused")
                height, width = paused.shape[:2]
                scale = user.GetDpiForWindow(session.hwnd) / 96
                bar = round(50 * scale)
                sidebar = min(round(280 * scale), round(width * .4))
                row_x = width - sidebar // 2
                row_y = lambda index: round((40 + 32 * index + 16) * scale)
                icon = np.s_[height-bar+round(8*scale):height-round(8*scale),
                             bar+round(8*scale):2*bar-round(8*scale)]
                key(session.hwnd, 32)
                playing = session.shot("playing-template")
                key(session.hwnd, 32)

                def state(image):
                    a = np.abs(image[icon].astype(float) - playing[icon]).mean()
                    b = np.abs(image[icon].astype(float) - paused[icon]).mean()
                    return "playing" if a < b else "paused"

                def context_action_first_item(session, x, y):
                    move(session, x, y)
                    message(session, 0x204, x, y, 2)  # WM_RBUTTONDOWN
                    message(session, 0x205, x, y)      # WM_RBUTTONUP
                    time.sleep(.15)
                    click(session, x + round(14 * scale), y + round(20 * scale))

                context_action_first_item(session, 300, 70)  # Resume playback
                check(f"{device}: player context menu resumes playback",
                      state(session.shot("context-menu-resume")) == "playing")
                context_action_first_item(session, 300, 70)  # Pause playback
                check(f"{device}: player context menu pauses playback",
                      state(session.shot("context-menu-pause")) == "paused")

                def position(image):
                    line = image[height-3, 4*bar:width-bar].astype(float)
                    left = paused[height-3, 4*bar+2].astype(float)
                    right = paused[height-3, width-bar-3].astype(float)
                    return float((np.linalg.norm(line-left, axis=1) < np.linalg.norm(line-right, axis=1)).mean())

                click(session, round(4*bar+(width-5*bar)*.35), height-bar//2)
                double_click(session, row_x, row_y(2))
                before = session.shot("playing-at-35-percent")
                double_click(session, row_x, row_y(2))
                after = session.shot("playing-double-click-retains-position")
                check(f"{device}: current double click preserves progress", .33 < position(before) < .42 and
                      position(after) >= position(before) and position(after)-position(before) < .06)
                key(session.hwnd, 32)

                click(session, row_x, row_y(3))
                check(f"{device}: single click selects without switching or resuming",
                      wait_file(session, "video10.mp4") and state(session.shot("selected")) == "paused")
                double_click(session, row_x, row_y(2))
                check(f"{device}: double click current paused item resumes", state(session.shot("resumed")) == "playing")
                double_click(session, row_x, row_y(2))
                check(f"{device}: double click playing item is ignored", state(session.shot("ignored")) == "playing")
                key(session.hwnd, 32)

                # Separate focus and current item: Enter plays selected, arrows do not alter volume.
                click(session, row_x, row_y(2))
                key(session.hwnd, 0x26)
                key(session.hwnd, 0x0D)
                check(f"{device}: focused arrows and Enter select natural previous item", wait_file(session, "video3.mp4"))
                time.sleep(.4)
                check(f"{device}: manual failure remains on target", wait_file(session, "video3.mp4"))
                failed = session.shot("manual-failure")
                old_blue = (failed[:,:,2] > 180) & (failed[:,:,0] < 40) & (failed[:,:,1] < 40)
                check(f"{device}: failure clears old blue picture", old_blue[:height-bar, :width-sidebar].sum() == 0)

                # Deleted failed current file survives refresh temporarily, then disappears on departure.
                (folder / "video3.mp4").unlink()
                refresh(session, row_x)
                click(session, round(2.5 * bar), height - bar//2)
                check(f"{device}: refresh preserves missing current then next plays video10", wait_file(session, "video10.mp4"))
                click(session, bar//2, height - bar//2)
                check(f"{device}: temporary missing item removed on departure", wait_file(session, "video2.mp4"))
                key(session.hwnd, 32)
                click(session, bar//2, height - bar//2)
                check(f"{device}: first item previous disabled; hidden/audio/subfolder excluded", wait_file(session, "video2.mp4"))
                click(session, round(2.5 * bar), height - bar//2)
                check(f"{device}: next starts playing even from pause", wait_file(session, "video10.mp4") and
                      state(session.shot("next-playing")) == "playing")
                ctrl_key(session, 0x27)
                check(f"{device}: Ctrl+Right switches file", wait_file(session, "video20.mp4"))
                ctrl_key(session, 0x25)
                check(f"{device}: Ctrl+Left switches file", wait_file(session, "video10.mp4"))

                # Actual EOF of a short first item, followed by a corrupt file, reaches video10.
                (folder / "video3.mp4").write_bytes(b"intentionally invalid media")
                refresh(session, row_x)
                click(session, bar//2, height - bar//2)  # corrupt target, manual stop
                click(session, bar//2, height - bar//2)  # video2, natural EOF in 2 seconds
                move(session, 200, 60)
                check(f"{device}: natural EOF skips corrupt next and reaches video10", wait_file(session, "video10.mp4", 6))
                key(session.hwnd, 0x23)  # End: consume final frame and continue to video20.
                check(f"{device}: current file EOF advances", wait_file(session, "video20.mp4"))
                time.sleep(2.6)
                check(f"{device}: last file stops without wrap", wait_file(session, "video20.mp4") and
                      state(session.shot("last-stopped")) == "paused")
                click(session, round(2.5*bar), height-bar//2)
                check(f"{device}: last next disabled", wait_file(session, "video20.mp4"))
                double_click(session, row_x, row_y(3))
                check(f"{device}: double click finished item restarts", state(session.shot("last-restart")) == "playing")
                key(session.hwnd, 32)

                # Playback mode is ordered after the default sequential mode.
                mode_x = round(3.5 * bar)
                move(session, mode_x, height-bar//2)
                mode_image = session.shot("mode-icon-sequential")
                mode_bottom = np.s_[height-2:height, 3*bar:4*bar]

                def check_mode_icon(name):
                    nonlocal mode_image
                    current = session.shot(f"mode-icon-{name}")
                    check(f"{device}: {name} mode icon stays within its button",
                          np.count_nonzero(np.all(current[mode_bottom][:, :, :3] > 180, axis=2)) == 0)
                    mode_image = current

                click(session, mode_x, height-bar//2)  # reverse
                check_mode_icon("reverse")
                key(session.hwnd, 0x23)
                check(f"{device}: reverse mode advances toward the previous item", wait_file(session, "video10.mp4"))
                key(session.hwnd, 0x23)
                check(f"{device}: reverse mode skips a failed item in reverse order", wait_file(session, "video2.mp4"))
                key(session.hwnd, 0x23)
                time.sleep(2.3)
                check(f"{device}: reverse mode stops at the first item",
                      wait_file(session, "video2.mp4") and state(session.shot("reverse-first-stopped")) == "paused")

                click(session, mode_x, height-bar//2)  # loop
                check_mode_icon("loop")
                key(session.hwnd, 0x23)
                check(f"{device}: loop mode skips a failed item", wait_file(session, "video10.mp4"))
                key(session.hwnd, 0x23)
                check(f"{device}: loop mode reaches the last item", wait_file(session, "video20.mp4"))
                key(session.hwnd, 0x23)
                check(f"{device}: loop mode wraps from the last item to the first", wait_file(session, "video2.mp4"))

                # Random mode continues across EOFs and never immediately repeats an item.
                (folder / "video3.mp4").unlink()
                refresh(session, row_x)
                click(session, mode_x, height-bar//2)  # random
                check_mode_icon("random")
                current_name = "video2.mp4"
                for step in range(5):
                    key(session.hwnd, 0x23)
                    deadline = time.monotonic() + 5
                    next_name = current_name
                    while time.monotonic() < deadline:
                        session.require_foreground()
                        candidate = title(session.hwnd).split(" - ", 1)[0]
                        if candidate in {"video2.mp4", "video10.mp4", "video20.mp4"} and candidate != current_name:
                            next_name = candidate
                            break
                        time.sleep(.05)
                    check(f"{device}: random mode keeps playing after EOF {step + 1}",
                          next_name != current_name, current=current_name, next=next_name)
                    current_name = next_name

                # Random mode keeps Previous/Next working at list boundaries:
                # Previous returns to previously played media even on the first item,
                # and Next switches away even on the last item.
                if current_name == "video2.mp4":
                    double_click(session, row_x, row_y(1))
                    wait_file(session, "video10.mp4")
                elif current_name != "video10.mp4":
                    double_click(session, row_x, row_y(1))
                    wait_file(session, "video10.mp4")
                double_click(session, row_x, row_y(0))
                wait_file(session, "video2.mp4")
                click(session, bar // 2, height - bar // 2)
                check(f"{device}: random mode previous on first item returns to last played",
                      wait_file(session, "video10.mp4"), landed=title(session.hwnd).split(" - ", 1)[0])

                double_click(session, row_x, row_y(2))
                wait_file(session, "video20.mp4")
                click(session, round(2.5 * bar), height - bar // 2)
                deadline = time.monotonic() + 4
                next_at_last = "video20.mp4"
                while time.monotonic() < deadline:
                    session.require_foreground()
                    candidate = title(session.hwnd).split(" - ", 1)[0]
                    if candidate in {"video2.mp4", "video10.mp4"}:
                        next_at_last = candidate
                        break
                    time.sleep(.05)
                check(f"{device}: random mode next enabled on last item",
                      next_at_last in {"video2.mp4", "video10.mp4"}, landed=next_at_last)
                click(session, bar // 2, height - bar // 2)
                check(f"{device}: random mode previous returns to last item after random next",
                      wait_file(session, "video20.mp4"), landed=title(session.hwnd).split(" - ", 1)[0])

                (folder / "video3.mp4").write_bytes(b"intentionally invalid media")
                key(session.hwnd, 32)
                click(session, mode_x, height-bar//2)  # sequential
                check_mode_icon("sequential-again")

                # Choose the long blue item and measure picture fit, sidebar persistence and small layouts.
                double_click(session, row_x, row_y(1))
                key(session.hwnd, 32)
                move(session, 200, 70)
                picture = session.shot("fit-with-list")
                avail_w = math.floor(width - min(280.0 * scale, width * 0.4))
                avail_h = math.floor(height - 50.0 * scale)
                blue = (picture[:,:,2] > 180) & (picture[:,:,0] < 40) & (picture[:,:,1] < 40)
                ys, xs = np.where(blue[:avail_h, :avail_w])
                center_x = (xs.min() + xs.max()) / 2.0 if len(xs) else -1.0
                center_y = (ys.min() + ys.max()) / 2.0 if len(ys) else -1.0
                check(f"{device}: picture fits remaining viewport with original aspect", len(xs) > 0 and
                      xs.max() < avail_w and ys.max() < avail_h and
                      abs((xs.max()-xs.min()+1)/(ys.max()-ys.min()+1)-640/360) < .02 and
                      abs(center_x - (avail_w - 1) / 2.0) <= 2.5 and
                      abs(center_y - (avail_h - 1) / 2.0) <= 2.5,
                      bounds=(int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())) if len(xs) else None,
                      avail=(avail_w, avail_h))
                key(session.hwnd, ord("L"))
                hidden = session.shot("list-closed")
                check(f"{device}: closing list restores picture and auto-hidden controls",
                      np.abs(hidden[:height-bar, width-sidebar:].astype(float)-picture[:height-bar, width-sidebar:]).mean() > 5)
                key(session.hwnd, ord("L"))
                key(session.hwnd, ord("F"))
                full = session.shot("fullscreen-list")
                check(f"{device}: fullscreen keeps playlist", full.shape[1] > width)
                key(session.hwnd, 0x1B)
                resize(session.hwnd, 420, 280)
                small = session.shot("small-list")
                check(f"{device}: small window keeps list and controls", small.shape[0] >= 200 and small.shape[1] >= 400)

            with Session(exe, portrait / "tall.mp4", root, device+"-portrait", no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                resize(session.hwnd, 1000, 720)
                key(session.hwnd, 32)
                key(session.hwnd, ord("L"))
                move(session, 100, 70)
                with_list = session.shot("portrait-with-list")
                ph, pw = with_list.shape[:2]
                pscale = user.GetDpiForWindow(session.hwnd) / 96
                avail_w = math.floor(pw - min(280.0 * pscale, pw * 0.4))
                avail_h = math.floor(ph - 50.0 * pscale)
                magenta = (with_list[:,:,0] > 180) & (with_list[:,:,1] < 45) & (with_list[:,:,2] > 180)
                ys, xs = np.where(magenta)
                pic_w = int(xs.max() - xs.min() + 1) if len(xs) else 0
                pic_h = int(ys.max() - ys.min() + 1) if len(ys) else 0
                expected_w = round(avail_h * 360 / 640)
                center_x = (xs.min() + xs.max()) / 2.0 if len(xs) else -1.0
                center_y = (ys.min() + ys.max()) / 2.0 if len(ys) else -1.0
                check(f"{device}: height-limited video excludes playlist and bottom controls",
                      len(xs) > 0 and xs.min() >= 0 and xs.max() < avail_w and
                      ys.min() >= 0 and ys.max() < avail_h and
                      abs(pic_h - avail_h) <= 2 and abs(pic_w - expected_w) <= 3 and
                      abs(pic_w / max(1, pic_h) - 360 / 640) < .02 and
                      abs(center_x - (avail_w - 1) / 2.0) <= 2.5 and
                      abs(center_y - (avail_h - 1) / 2.0) <= 2.5,
                      bounds=(int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())) if len(xs) else None,
                      size=(pic_w, pic_h), expected_w=expected_w, avail=(avail_w, avail_h))
                key(session.hwnd, ord("L"))
                move(session, 100, 70)
                closed = session.shot("portrait-list-closed")
                closed_magenta = (closed[:,:,0] > 180) & (closed[:,:,1] < 45) & (closed[:,:,2] > 180)
                cys, cxs = np.where(closed_magenta)
                closed_w = int(cxs.max() - cxs.min() + 1) if len(cxs) else 0
                closed_h = int(cys.max() - cys.min() + 1) if len(cys) else 0
                check(f"{device}: closing list restores full-height video fit",
                      len(cxs) > 0 and abs(closed_h - ph) <= 3 and closed_h > pic_h + 20 and
                      abs(closed_w / max(1, closed_h) - 360 / 640) < .02,
                      closed_size=(closed_w, closed_h), with_list_height=pic_h, window=(pw, ph))

            with Session(exe, audio / "audio2.wav", root, device+"-audio", no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                check(f"{device}: audio EOF advances within audio group", wait_file(session, "audio10.wav", 5))
                time.sleep(3.3)
                check(f"{device}: audio list stops before video", wait_file(session, "audio10.wav"))

            with Session(exe, large / "video30.mp4", root, device+"-large", no_ui=False,
                         env_overrides={"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}) as session:
                resize(session.hwnd, 1000, 720)
                key(session.hwnd, 32)
                key(session.hwnd, ord("L"))
                move(session, 100, 70)
                before = session.shot("large-list-before-scroll")
                height, width = before.shape[:2]
                scale = user.GetDpiForWindow(session.hwnd) / 96
                sidebar = min(round(280*scale), round(width*.4))
                row = round(32*scale)
                list_top = round(40*scale)
                list_bottom = height - round(50*scale)
                viewport = list_bottom - list_top
                content_height = 60 * row
                maximum = content_height - viewport
                scroll = max(0, 30 * row - viewport)  # current item is video30, kept fully visible
                thumb_height = max(round(32*scale), viewport * viewport / content_height)
                thumb_y = list_top + (viewport - thumb_height) * scroll / maximum
                scrollbar_x = width - round(7*scale)
                move(session, scrollbar_x, round(thumb_y + thumb_height/2))
                message(session, 0x201, scrollbar_x, round(thumb_y + thumb_height/2), 1)
                try:
                    move(session, scrollbar_x, round(list_bottom - thumb_height/2), state=1)
                finally:
                    message(session, 0x202, scrollbar_x, round(list_bottom - thumb_height/2))
                dragged = session.shot("large-list-dragged-scrollbar")
                check(f"{device}: playlist scrollbar thumb drags to later rows",
                      np.abs(before[70:height-100,width-sidebar:].astype(float)-dragged[70:height-100,width-sidebar:]).mean() > 1 and
                      wait_file(session, "video30.mp4"))
                x, y = width-sidebar//2, round(100*scale)
                move(session, x, y)
                point = __import__("ctypes").wintypes.POINT(x, y)
                user.ClientToScreen(session.hwnd, C.byref(point))
                session.require_foreground()
                user.PostMessageW(session.hwnd, 0x20A, (120 << 16),
                                  ((point.y & 65535) << 16) | (point.x & 65535))
                time.sleep(.2)
                move(session, 100, 70)
                after = session.shot("large-list-scrolled")
                check(f"{device}: list wheel scrolls rows",
                      np.abs(dragged[70:height-100,width-sidebar:].astype(float)-after[70:height-100,width-sidebar:]).mean() > .1)
                check(f"{device}: list wheel does not change volume or playback",
                      np.array_equal(before[:height-100,:width-sidebar-10], after[:height-100,:width-sidebar-10]) and
                      wait_file(session, "video30.mp4"))

                # In random mode, Next picks randomly and Previous walks back through history.
                large_bar = round(50 * scale)
                large_bar_y = height - large_bar // 2
                large_mode_x = round(3.5 * large_bar)
                for _ in range(3):  # sequential -> reverse -> loop -> random
                    click(session, large_mode_x, large_bar_y)

                def random_step(button_x, current_idx):
                    click(session, button_x, large_bar_y)
                    deadline = time.monotonic() + 4
                    while time.monotonic() < deadline:
                        session.require_foreground()
                        candidate = title(session.hwnd).split(" - ", 1)[0]
                        if candidate.startswith("video") and candidate.endswith(".mp4"):
                            number = int(candidate[5:-4])
                            if number != current_idx:
                                return number
                        time.sleep(.05)
                    return current_idx

                click(session, large_bar // 2, large_bar_y)
                time.sleep(.3)
                check(f"{device}: random mode previous disabled without history",
                      wait_file(session, "video30.mp4"), landed=title(session.hwnd).split(" - ", 1)[0])

                cur_idx = 30
                history_trail = [cur_idx]
                next_seq = []
                for _ in range(4):
                    nxt = random_step(round(2.5 * large_bar), cur_idx)
                    next_seq.append((cur_idx, nxt))
                    history_trail.append(nxt)
                    cur_idx = nxt
                check(f"{device}: random mode next button switches randomly",
                      all(b != a for a, b in next_seq) and
                      any(b != (a % 60) + 1 for a, b in next_seq),
                      steps=next_seq)

                back_actual = []
                for _ in range(4):
                    prv = random_step(large_bar // 2, cur_idx)
                    back_actual.append(prv)
                    cur_idx = prv
                check(f"{device}: random mode previous button returns along playback history",
                      back_actual == list(reversed(history_trail[:-1])),
                      expected=list(reversed(history_trail[:-1])), actual=back_actual)

                click(session, large_bar // 2, large_bar_y)
                time.sleep(.3)
                check(f"{device}: random mode previous stops at start of history",
                      wait_file(session, "video30.mp4"), landed=title(session.hwnd).split(" - ", 1)[0])

                forward_actual = []
                for _ in range(4):
                    fwd = random_step(round(2.5 * large_bar), cur_idx)
                    forward_actual.append(fwd)
                    cur_idx = fwd
                check(f"{device}: random mode next replays forward history",
                      forward_actual == history_trail[1:],
                      expected=history_trail[1:], actual=forward_actual)

                extra_next = random_step(round(2.5 * large_bar), cur_idx)
                check(f"{device}: random mode next picks new file past end of history",
                      extra_next != cur_idx, previous=cur_idx, landed=extra_next)
                back_after_extra = random_step(large_bar // 2, extra_next)
                check(f"{device}: random mode previous returns after new random pick",
                      back_after_extra == cur_idx, expected=cur_idx, actual=back_after_extra)
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(root, flush=True)
    if not all(item["passed"] for item in report["checks"]):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
