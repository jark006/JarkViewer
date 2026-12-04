"""Verify GUI failure guards with mocked Win32/input; never move the real cursor."""

from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_gpu_rendering as gui


class ForegroundGuards(unittest.TestCase):
    def test_foreground_denied_never_moves_cursor(self):
        process = Mock(pid=123)
        process.poll.return_value = None
        with tempfile.TemporaryDirectory(prefix="jv-focus-guard-") as directory:
            with patch.object(gui.subprocess, "Popen", return_value=process), \
                    patch.object(gui.shutil, "copy2"), \
                    patch.object(gui, "window", return_value=42), \
                    patch.object(gui, "focus_window", return_value=False), \
                    patch.object(gui.user, "GetForegroundWindow", return_value=73), \
                    patch.object(gui.user, "PostMessageW") as post, \
                    patch.object(gui.user, "SetCursorPos") as cursor:
                with self.assertRaisesRegex(RuntimeError, "cannot focus"):
                    gui.Session(Path("fake.exe"), Path("fake.png"), Path(directory), "denied")
                cursor.assert_not_called()
                post.assert_called_once_with(42, 0x0010, 0, 0)  # only close our own test window
                process.wait.assert_called_once()

    def test_focus_lost_stops_keyboard_and_resize(self):
        with patch.object(gui.user, "GetForegroundWindow", return_value=73), \
                patch.object(gui.user, "PostMessageW") as post, \
                patch.object(gui.user, "ShowWindow") as show:
            with self.assertRaisesRegex(RuntimeError, "lost foreground"):
                gui.key(42, ord("A"))
            with self.assertRaisesRegex(RuntimeError, "lost foreground"):
                gui.resize(42, 640, 480)
            post.assert_not_called()
            show.assert_not_called()

    def test_user_focus_change_is_not_overridden_on_close(self):
        session = gui.Session.__new__(gui.Session)
        session.proc = Mock()
        session.proc.poll.return_value = None
        session.hwnd = 42
        session.focus_lost = False
        session.original_foreground = 12
        session.cursor_saved = True
        session.original_cursor = gui.W.POINT(100, 200)
        with patch.object(gui.user, "GetForegroundWindow", return_value=73), \
                patch.object(gui.user, "PostMessageW") as post, \
                patch.object(gui.user, "SetCursorPos") as cursor, \
                patch.object(gui, "focus_window") as focus:
            with self.assertRaisesRegex(RuntimeError, "lost foreground"):
                session.require_foreground()
            session.close()
            focus.assert_not_called()
            cursor.assert_not_called()
            post.assert_called_once_with(42, 0x0010, 0, 0)


if __name__ == "__main__":
    unittest.main()
