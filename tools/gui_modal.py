"""原生模态工具窗口的 GUI 回归辅助；导入本模块不会发送输入。"""

import ctypes as ct
from ctypes import wintypes as wt
import time


user = ct.windll.user32
for name, inputs, output in [
    ("GetWindow", [wt.HWND, wt.UINT], wt.HWND),
    ("GetClientRect", [wt.HWND, ct.POINTER(wt.RECT)], wt.BOOL),
    ("ClientToScreen", [wt.HWND, ct.POINTER(wt.POINT)], wt.BOOL),
    ("IsWindowVisible", [wt.HWND], wt.BOOL),
    ("IsWindowEnabled", [wt.HWND], wt.BOOL),
    ("GetWindowLongW", [wt.HWND, ct.c_int], wt.LONG),
    ("GetForegroundWindow", [], wt.HWND),
    ("GetWindowThreadProcessId", [wt.HWND, ct.POINTER(wt.DWORD)], wt.DWORD),
    ("PostMessageW", [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM], wt.BOOL),
    ("GetCursorPos", [ct.POINTER(wt.POINT)], wt.BOOL),
    ("SetCursorPos", [ct.c_int, ct.c_int], wt.BOOL),
]:
    function = getattr(user, name)
    function.argtypes, function.restype = inputs, output


def modal_windows(pid, owner):
    found = []
    callback_type = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    @callback_type
    def visit(hwnd, _):
        process = wt.DWORD()
        user.GetWindowThreadProcessId(hwnd, ct.byref(process))
        style = user.GetWindowLongW(hwnd, -16) & 0xffffffff
        if process.value == pid and user.IsWindowVisible(hwnd) and user.GetWindow(hwnd, 4) == owner \
                and style & 0x00c00000 == 0x00c00000:  # WS_CAPTION；排除下拉框/提示框。
            found.append(hwnd)
        return True

    user.EnumWindows(visit, 0)
    return found


def require_foreground(hwnd):
    if user.GetForegroundWindow() != hwnd:
        raise RuntimeError("test window lost foreground; stopping GUI input")


def wait_modal_window(pid, owner, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        found = modal_windows(pid, owner)
        if len(found) == 1 and not user.IsWindowEnabled(owner):
            require_foreground(found[0])
            return found[0]
        time.sleep(0.05)
    raise RuntimeError("independent native modal window did not become ready")


def close_modal_window(hwnd, owner, timeout=10):
    require_foreground(hwnd)
    user.PostMessageW(hwnd, 0x0010, 0, 0)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not user.IsWindowVisible(hwnd) and user.IsWindowEnabled(owner):
            require_foreground(owner)
            return
        time.sleep(0.05)
    raise RuntimeError("closing modal window did not restore its owner")


def select_settings_tab(hwnd, index):
    """按当前标签栏布局切页；非首个标签的坐标用于英文界面的隔离测试。"""
    require_foreground(hwnd)
    scale = user.GetDpiForWindow(hwnd) / 96
    point = wt.POINT(round((30, 110, 180, 240)[index] * scale), round(18 * scale))
    user.ClientToScreen(hwnd, ct.byref(point))
    user.SetCursorPos(point.x, point.y)
    time.sleep(0.15)
    require_foreground(hwnd)
    user.mouse_event(2, 0, 0, 0, 0)
    try:
        time.sleep(0.06)
    finally:
        user.mouse_event(4, 0, 0, 0, 0)
    time.sleep(0.25)


def capture_client(hwnd, path):
    # Win32 后端的独立交换链不响应 WM_PRINTCLIENT，PrintWindow 会读到黑图。
    # 只在确认前台后读取实际桌面的客户区，验证用户真正看到的内容。
    import numpy as np
    from PIL import ImageGrab

    require_foreground(hwnd)
    rect, point = wt.RECT(), wt.POINT()
    user.GetClientRect(hwnd, ct.byref(rect))
    user.ClientToScreen(hwnd, ct.byref(point))
    image = ImageGrab.grab((point.x, point.y, point.x + rect.right, point.y + rect.bottom), all_screens=True)
    require_foreground(hwnd)
    image.save(path)
    return np.asarray(image.convert("RGB"))


class InputState:
    def __init__(self):
        user.SetThreadDpiAwarenessContext.argtypes = [ct.c_void_p]
        user.SetThreadDpiAwarenessContext(ct.c_void_p(-4))
        self.foreground = user.GetForegroundWindow()
        self.cursor = wt.POINT()
        self.cursor_saved = bool(user.GetCursorPos(ct.byref(self.cursor)))
        self.processes = set()

    def track(self, pid):
        self.processes.add(pid)

    def restore(self):
        foreground = user.GetForegroundWindow()
        process = wt.DWORD()
        user.GetWindowThreadProcessId(foreground, ct.byref(process))
        if foreground != self.foreground and process.value not in self.processes:
            return  # 用户主动切走时不抢回前台，也不覆盖新鼠标位置。
        if foreground != self.foreground:
            from test_gpu_rendering import focus_window
            if not focus_window(self.foreground):
                return
        if self.cursor_saved:
            user.SetCursorPos(self.cursor.x, self.cursor.y)
