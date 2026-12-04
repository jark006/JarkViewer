"""ESC exits fullscreen before quitting; restore geometry and slideshow state.

Run with python -I. GUI input is foreground-checked and all fixtures/settings
stay in TEMP. Tests images, audio and video on hardware and WARP.
"""

import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, key, resize, title, user
from test_live_resize import generate, screen


def full_screen(session):
    return not (user.GetWindowLongW(session.hwnd, -16) & 0x00C00000)


def rectangle(session):
    rect = W.RECT()
    if not user.GetWindowRect(session.hwnd, C.byref(rect)):
        raise C.WinError(C.get_last_error())
    return (rect.left, rect.top, rect.right, rect.bottom)


def escape_down(session, repeat=False):
    session.require_foreground()
    user.PostMessageW(session.hwnd, 0x100, 27, 1 | ((1 << 30) if repeat else 0))
    time.sleep(.25)


def escape_up(session):
    session.require_foreground()
    user.PostMessageW(session.hwnd, 0x101, 27, (1 << 31) | (1 << 30) | 1)


def quit_with_escape(session):
    # A terminated Session cannot restore foreground before closing. Restore the
    # cursor only if Windows returned to its prior foreground and nobody moved it.
    session.require_foreground()
    cursor = W.POINT()
    user.GetCursorPos(C.byref(cursor))
    user.PostMessageW(session.hwnd, 0x100, 27, 1)
    user.PostMessageW(session.hwnd, 0x101, 27, (1 << 31) | (1 << 30) | 1)
    session.proc.wait(timeout=5)
    now = W.POINT()
    user.GetCursorPos(C.byref(now))
    if (not session.focus_lost and session.cursor_saved and
        user.GetForegroundWindow() == session.original_foreground and
        (cursor.x, cursor.y) == (now.x, now.y)):
        user.SetCursorPos(session.original_cursor.x, session.original_cursor.y)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--devices", nargs="+", choices=["hardware", "warp"], default=["hardware", "warp"])
    parser.add_argument("--kinds", nargs="+", choices=["image", "music", "video"], default=["image", "music", "video"])
    args = parser.parse_args()
    if (Path(os.environ["APPDATA"]) / "JarkViewer.db").exists():
        raise RuntimeError("legacy settings migration would touch user data")
    root = Path(tempfile.mkdtemp(prefix="jv-fullscreen-escape-"))
    media = generate(root)
    slides = root / "slides"
    slides.mkdir()
    for name in ("a", "b", "c"):
        shutil.copy2(media["image"], slides / f"{name}.png")
    results = []

    def check(name, passed, **details):
        results.append(dict(name=name, passed=bool(passed), **details))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {details}", flush=True)

    try:
        for device in args.devices:
            env = {"JARKVIEWER_D3D_DRIVER": "warp" if device == "warp" else ""}
            for kind in args.kinds:
                for maximized in (False, True):
                    case = f"{device}-{kind}-{'maximized' if maximized else 'normal'}"
                    with Session(args.exe.resolve(), media[kind], root, case, no_ui=False, env_overrides=env) as session:
                        resize(session.hwnd, 1000, 720)
                        if kind == "video":
                            key(session.hwnd, 32)
                        if maximized:
                            session.require_foreground()
                            user.ShowWindow(session.hwnd, 3)
                            time.sleep(.3)
                        before = rectangle(session)
                        key(session.hwnd, 122)  # F11
                        check(f"{case}: entered fullscreen", full_screen(session))
                        escape_down(session)
                        check(f"{case}: first ESC keeps app alive", session.proc.poll() is None)
                        if session.proc.poll() is not None:
                            raise RuntimeError("first ESC terminated fullscreen app")
                        check(f"{case}: first ESC exits fullscreen", not full_screen(session))
                        check(f"{case}: restores prior window geometry", rectangle(session) == before,
                              before=before, after=rectangle(session))
                        screen(session, "after-escape")
                        escape_down(session, repeat=True)
                        check(f"{case}: holding ESC does not quit after exiting fullscreen", session.proc.poll() is None)
                        escape_up(session)
                        quit_with_escape(session)
                        check(f"{case}: next ESC quits windowed app", session.proc.returncode == 0)

            if "image" in args.kinds:
                for was_fullscreen in (False, True):
                    case = f"{device}-slideshow-{'manual-fullscreen' if was_fullscreen else 'auto-fullscreen'}"
                    with Session(args.exe.resolve(), slides / "a.png", root, case, no_ui=False, env_overrides=env) as session:
                        resize(session.hwnd, 1000, 720)
                        if was_fullscreen:
                            key(session.hwnd, 122)
                        key(session.hwnd, ord("P"))
                        check(f"{case}: slideshow enters/stays fullscreen", full_screen(session))
                        escape_down(session)
                        escape_up(session)
                        check(f"{case}: ESC exits fullscreen without quitting", session.proc.poll() is None and not full_screen(session))
                        time.sleep(5.2)
                        check(f"{case}: slideshow stops advancing after ESC", "a.png" in title(session.hwnd))
                        quit_with_escape(session)
                        check(f"{case}: windowed ESC quits", session.proc.returncode == 0)
    finally:
        (root / "report.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if results and all(x["passed"] for x in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
