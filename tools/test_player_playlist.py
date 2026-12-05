"""Same-folder player navigation, double-click, EOF, failure and layout regression.

Run with python -I. All files, settings, executable copies and reports stay in TEMP.
GUI input is serialized and checked for foreground ownership before each action.
"""

import argparse
import ctypes as C
import hashlib
import json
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
    return folder, audio, large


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
    folder, audio, large = generate(root)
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
        # Native TrackPopupMenu runs its own message loop; use real menu keystrokes.
        for vk in (0x28, 0x0D):
            session.require_foreground()
            user.keybd_event(vk, 0, 0, 0)
            user.keybd_event(vk, 0, 2, 0)
            time.sleep(.1)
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

                def position(image):
                    line = image[height-3, 3*bar:width-bar].astype(float)
                    left = paused[height-3, 3*bar+2].astype(float)
                    right = paused[height-3, width-bar-3].astype(float)
                    return float((np.linalg.norm(line-left, axis=1) < np.linalg.norm(line-right, axis=1)).mean())

                click(session, round(3*bar+(width-4*bar)*.35), height-bar//2)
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

                # Choose the long blue item and measure picture fit, sidebar persistence and small layouts.
                double_click(session, row_x, row_y(2))
                key(session.hwnd, 32)
                move(session, 200, 70)
                picture = session.shot("fit-with-list")
                blue = (picture[:,:,2] > 180) & (picture[:,:,0] < 40) & (picture[:,:,1] < 40)
                ys, xs = np.where(blue[:height-bar])
                check(f"{device}: picture fits remaining viewport with original aspect", len(xs) > 0 and
                      xs.max() < width-sidebar and abs((xs.max()-xs.min()+1)/(ys.max()-ys.min()+1)-640/360) < .02)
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
                      np.abs(before[70:height-100,width-sidebar:].astype(float)-after[70:height-100,width-sidebar:]).mean() > 1)
                check(f"{device}: list wheel does not change volume or playback",
                      np.array_equal(before[:height-100,:width-sidebar-10], after[:height-100,:width-sidebar-10]) and
                      wait_file(session, "video30.mp4"))
    finally:
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(root, flush=True)
    if not all(item["passed"] for item in report["checks"]):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
