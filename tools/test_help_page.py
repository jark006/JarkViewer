"""帮助页回归：十一种语言的条目结构、分类切换、固定导航、纵向滚动和窄窗口截图。

python -I tools/test_help_page.py --exe x64/Release/JarkViewer.exe
依赖 Pillow/numpy，会操作鼠标键盘；程序、设置和输出均在独立 TEMP 目录。
控件坐标按当前帮助页布局和 DPI 换算，布局变化时须同步。--languages 0,2,5 可定向检查。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

import numpy as np
from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from gui_modal import InputState, capture_client, close_modal_window, require_foreground, wait_modal_window
from settings_fixture import SETTINGS_NAME, write_settings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--languages", default="0,1,2,3,4,5,6,7,8,9,10")
    args = parser.parse_args()
    input_state = InputState()
    root = Path(tempfile.mkdtemp(prefix="JarkViewer-help-page-"))
    exe = root / "JarkViewer.exe"
    shutil.copy2(args.exe.resolve(), exe)
    print(f"Artifacts: {root}", flush=True)
    results = []

    def check(ok, name, **details):
        results.append({"name": name, "ok": bool(ok), **details})
        (root / "results.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
        if not ok:
            raise RuntimeError(f"{name}: {details}")

    report = root / "languages.txt"
    process = subprocess.run([exe, "--probe", "--lang-test", "--out", report], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, timeout=20)
    check(process.returncode == 0, "语言自检正常结束")
    blocks = re.findall(r"\[help:(\d+)\]\n(.*?)\n\[/help\]", report.read_text(encoding="utf-8"), re.S)
    language_count = 11
    check(len(blocks) == language_count * 5, "十一种语言均包含五组操作", groups=len(blocks))
    # 包含看图的幻灯片快捷键，以及播放器独立的 Ctrl+W 退出条目。
    counts = {205: 8, 206: 10, 207: 11, 208: 4, 209: 11}
    catalogs = []
    for language in range(language_count):
        catalog = {}
        for index, (id_text, body) in enumerate(blocks[language * 5:language * 5 + 5]):
            id_number = int(id_text)
            rows = body.splitlines()
            check(id_number == 205 + index and len(rows) == counts[id_number],
                  f"语言 {language} 分组 {id_number} 条目完整", rows=len(rows))
            for row in rows:
                parts = row.split("\t")
                check(len(parts) == 2 and all(part.strip() for part in parts) and
                      all(key.strip() for key in parts[-1].split("|")),
                      f"语言 {language} 条目结构有效", row=row)
            catalog[id_number] = rows
        catalogs.append(catalog)
    check(all([row.split("\t")[1] for row in catalog[206]] ==
              [row.split("\t")[1] for row in catalogs[0][206]] for catalog in catalogs),
          "十一种语言的看图快捷键一致")
    for language, catalog in enumerate(catalogs):
        check(catalog[206][0].split("\t")[1] == "← / →|PgUp / PgDn|[ / ]" and
              catalog[206][2].split("\t")[1] == "↑ / ↓|+ / -" and
              catalog[207][3].split("\t")[1] == "F2|Ctrl+R" and
              catalog[207][9].split("\t")[1] == "F1",
              f"语言 {language} 新旧快捷键与功能键映射正确")
    print(f"PASS language catalogs: {language_count} x {sum(counts.values())} actions", flush=True)

    user, gdi, kernel = ct.windll.user32, ct.windll.gdi32, ct.windll.kernel32
    user.SetProcessDpiAwarenessContext.argtypes = [ct.c_void_p]
    user.SetProcessDpiAwarenessContext(ct.c_void_p(-4))
    for name, inputs, output in [
        ("GetForegroundWindow", [], wt.HWND),
        ("GetWindowThreadProcessId", [wt.HWND, ct.POINTER(wt.DWORD)], wt.DWORD),
        ("GetClientRect", [wt.HWND, ct.POINTER(wt.RECT)], wt.BOOL),
        ("GetWindowRect", [wt.HWND, ct.POINTER(wt.RECT)], wt.BOOL),
        ("MoveWindow", [wt.HWND, ct.c_int, ct.c_int, ct.c_int, ct.c_int, wt.BOOL], wt.BOOL),
        ("GetClassNameW", [wt.HWND, wt.LPWSTR, ct.c_int], ct.c_int),
        ("GetDpiForWindow", [wt.HWND], wt.UINT),
        ("ClientToScreen", [wt.HWND, ct.POINTER(wt.POINT)], wt.BOOL),
        ("PostMessageW", [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM], wt.BOOL),
        ("GetDC", [wt.HWND], wt.HDC),
        ("ReleaseDC", [wt.HWND, wt.HDC], ct.c_int),
        ("PrintWindow", [wt.HWND, wt.HDC, wt.UINT], wt.BOOL),
    ]:
        function = getattr(user, name)
        function.argtypes, function.restype = inputs, output
    for name, inputs, output in [
        ("CreateCompatibleDC", [wt.HDC], wt.HDC),
        ("CreateCompatibleBitmap", [wt.HDC, ct.c_int, ct.c_int], wt.HBITMAP),
        ("SelectObject", [wt.HDC, wt.HGDIOBJ], wt.HGDIOBJ),
        ("GetDIBits", [wt.HDC, wt.HBITMAP, wt.UINT, wt.UINT, ct.c_void_p, ct.c_void_p, wt.UINT], ct.c_int),
        ("DeleteObject", [wt.HGDIOBJ], wt.BOOL),
        ("DeleteDC", [wt.HDC], wt.BOOL),
    ]:
        function = getattr(gdi, name)
        function.argtypes, function.restype = inputs, output
    callback_type = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def find_window(pid):
        found = []

        @callback_type
        def visit(hwnd, _):
            owner = wt.DWORD()
            name = ct.create_unicode_buffer(128)
            user.GetWindowThreadProcessId(hwnd, ct.byref(owner))
            user.GetClassNameW(hwnd, name, len(name))
            if owner.value == pid and user.IsWindowVisible(hwnd) and name.value == "D3D11WndClass":
                found.append(hwnd)
            return True

        user.EnumWindows(visit, 0)
        return found[0] if found else None

    def move(hwnd, x, y):
        require_foreground(hwnd)
        point = wt.POINT(round(x), round(y))
        user.ClientToScreen(hwnd, ct.byref(point))
        user.SetCursorPos(point.x, point.y)
        time.sleep(0.08)
        return point

    def click(hwnd, x, y):
        move(hwnd, x, y)
        user.mouse_event(2, 0, 0, 0, 0)
        time.sleep(0.06)
        user.mouse_event(4, 0, 0, 0, 0)
        time.sleep(0.22)
        move(hwnd, *idle_pointer)

    def capture(hwnd, name):
        return capture_client(hwnd, root / f"{name}.png")

    def category_geometry(image, left, top, width, scale):
        # 首个分类默认选中；比较按钮左侧的填充色，定位完整按钮行，避开文字和翻译折行。
        first = round(left + 14 * scale + 4)
        second = round(first + (width - 28 * scale) / 3)
        start, end = round(top + 120 * scale), min(image.shape[0], round(top + 245 * scale))
        different = np.flatnonzero(np.any(image[start:end, first] != image[start:end, second], axis=1))
        runs = np.split(different, np.flatnonzero(np.diff(different) > 1) + 1)
        row = max(runs, key=len)
        check(len(row) >= 24 * scale, "定位帮助分类按钮行")
        button_top, button_bottom = start + row[0], start + row[-1] + 1
        centers = [left + (width - 28 * scale) * (index + 0.5) / 3 + 14 * scale for index in range(3)]
        return centers, (button_top + button_bottom) / 2, button_top + 4 * scale, button_bottom

    for language in map(int, args.languages.split(",")):
        for mode in (1, 2):
            write_settings(root / SETTINGS_NAME, rect=(0, 0, 1100, 850), UI_Mode=mode)
            process = subprocess.Popen([exe, "--lang", str(language)], cwd=root,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            input_state.track(process.pid)
            try:
                hwnd, deadline = None, time.monotonic() + 10
                while not hwnd and time.monotonic() < deadline:
                    hwnd = find_window(process.pid)
                    time.sleep(0.1)
                check(bool(hwnd), "测试窗口就绪")
                other = user.GetWindowThreadProcessId(user.GetForegroundWindow(), None)
                current = kernel.GetCurrentThreadId()
                attached = user.AttachThreadInput(current, other, True)
                user.BringWindowToTop(hwnd)
                user.SetForegroundWindow(hwnd)
                if attached:
                    user.AttachThreadInput(current, other, False)
                check(user.GetForegroundWindow() == hwnd, "测试窗口已聚焦")
                user.keybd_event(0x70, 0, 0, 0)  # F1 直接打开帮助
                time.sleep(0.08)
                user.keybd_event(0x70, 0, 2, 0)
                time.sleep(0.4)
                owner = hwnd
                hwnd = wait_modal_window(process.pid, owner)
                rect = wt.RECT()
                user.GetClientRect(hwnd, ct.byref(rect))
                scale = user.GetDpiForWindow(hwnd) / 96
                width, height = rect.right, rect.bottom
                left, top = 0, -28 * scale
                idle_pointer = (width / 2, -16 * scale)  # 原生标题栏，避开客户区控件。
                move(hwnd, *idle_pointer)
                prefix = f"lang-{language}-theme-{mode}"
                initial = capture(hwnd, f"{prefix}-category-0")
                centers, button_y, probe_y, button_bottom = category_geometry(initial, left, top, width, scale)
                selected_fill = initial[round(probe_y), round(centers[0])]
                content = np.s_[round(button_bottom + 12 * scale):round(top + height - 14 * scale),
                                round(left + 14 * scale):round(left + width - 30 * scale)]
                navigation = np.s_[round(top + 72 * scale):round(button_bottom + 8 * scale),
                                   round(left + 14 * scale):round(left + width - 14 * scale)]
                last = None
                for category in range(3):
                    if category:
                        click(hwnd, centers[category], button_y)
                    image = capture(hwnd, f"{prefix}-category-{category}") if category else initial
                    selected = [np.array_equal(image[round(probe_y), round(center)], selected_fill) for center in centers]
                    check(selected == [index == category for index in range(3)], "只有当前分类按钮选中",
                          language=language, theme=mode, category=category)
                    if last is not None:
                        diff = np.mean(np.any(image[content] != last[content], axis=2))
                        # 按钮状态与正文同时验证；稀疏文本的不同内容不要求占满正文面积的 5%。
                        check(diff > 0.01, "分类切换显示不同正文", language=language, theme=mode, category=category)
                    point = move(hwnd, left + width / 2, top + height / 2)
                    user.PostMessageW(hwnd, 0x020A, ((-120 * 50) & 0xFFFF) << 16,
                                      (point.x & 0xFFFF) | ((point.y & 0xFFFF) << 16))
                    time.sleep(0.25)
                    move(hwnd, *idle_pointer)
                    bottom = capture(hwnd, f"{prefix}-category-{category}-bottom")
                    check(np.mean(np.any(bottom[content] != image[content], axis=2)) > 0.05,
                          "帮助正文可以滚动至后续内容", language=language, category=category)
                    check(np.array_equal(bottom[navigation], image[navigation]), "滚动不移动标题和分类导航")
                    last = image
                click(hwnd, centers[0], button_y)
                returned = capture(hwnd, f"{prefix}-returned")
                check(np.array_equal(returned[content], initial[content]), "切回分类恢复页首内容")
                require_foreground(hwnd)
                outer = wt.RECT()
                user.GetWindowRect(hwnd, ct.byref(outer))
                user.MoveWindow(hwnd, outer.left, outer.top, outer.right - outer.left - round(40 * scale),
                                outer.bottom - outer.top - round(60 * scale), True)
                time.sleep(0.2)
                move(hwnd, *idle_pointer)
                narrow = capture(hwnd, f"{prefix}-narrow")
                common = np.s_[:min(narrow.shape[0], returned.shape[0]), :min(narrow.shape[1], returned.shape[1])]
                check(narrow.shape != returned.shape and
                      np.mean(np.any(narrow[common][content] != returned[common][content], axis=2)) > 0.05,
                      "窄窗口重新排版", language=language, theme=mode)
                close_modal_window(hwnd, owner)
                user.PostMessageW(owner, 0x10, 0, 0)
                check(process.wait(timeout=15) == 0, "帮助页正常退出")
                print(f"PASS language={language}, theme={mode}: categories / scroll / narrow", flush=True)
            finally:
                user.mouse_event(4, 0, 0, 0, 0)
                if process.poll() is None:
                    process.kill()
                    process.wait()
                input_state.restore()
    print(f"PASS {len(results)} checks; screenshots: {root}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
