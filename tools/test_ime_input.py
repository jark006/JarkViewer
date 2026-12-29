"""真实 Windows 中文 IME：SendInput 组字、候选窗、上屏及编辑预览回归。

需要已安装并可用的中文输入法。使用 TEMP 独立 exe/设置，保存实际窗口像素；
不通过 WM_CHAR 注入中文，不读写用户剪贴板，结束时恢复测试线程的键盘布局。
"""
import argparse
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, resize, user
from test_music_player import click
from test_live_resize import screen
import numpy as np
from PIL import Image, ImageGrab

user.GetKeyboardLayout.argtypes = [W.DWORD]
user.GetKeyboardLayout.restype = W.HANDLE
user.SendMessageW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
user.SendMessageW.restype = W.LPARAM


class Keyboard(C.Structure):
    _fields_ = [('vk', W.WORD), ('scan', W.WORD), ('flags', W.DWORD), ('time', W.DWORD), ('extra', C.c_size_t)]


class Mouse(C.Structure):
    _fields_ = [('x', W.LONG), ('y', W.LONG), ('data', W.DWORD), ('flags', W.DWORD), ('time', W.DWORD), ('extra', C.c_size_t)]


class Event(C.Union):
    _fields_ = [('keyboard', Keyboard), ('mouse', Mouse)]


class Input(C.Structure):
    _fields_ = [('kind', W.DWORD), ('event', Event)]


user.SendInput.argtypes = [W.UINT, C.POINTER(Input), C.c_int]
user.MapVirtualKeyW.argtypes = [W.UINT, W.UINT]


def key(session, vk, control=False):
    session.require_foreground()
    events = []
    if control:
        events.append(Input(kind=1, event=Event(keyboard=Keyboard(scan=user.MapVirtualKeyW(17, 0), flags=8))))
    scan = user.MapVirtualKeyW(vk, 0)
    events.extend([Input(kind=1, event=Event(keyboard=Keyboard(scan=scan, flags=8))),
                   Input(kind=1, event=Event(keyboard=Keyboard(scan=scan, flags=10)))])
    if control:
        events.append(Input(kind=1, event=Event(keyboard=Keyboard(scan=user.MapVirtualKeyW(17, 0), flags=10))))
    array = (Input * len(events))(*events)
    if user.SendInput(len(events), array, C.sizeof(Input)) != len(events):
        raise C.WinError(C.get_last_error())
    time.sleep(.15)


def candidate_windows():
    found = []
    callback_type = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)

    @callback_type
    def visit(hwnd, _):
        if user.IsWindowVisible(hwnd):
            name = C.create_unicode_buffer(256)
            user.GetClassNameW(hwnd, name, len(name))
            if re.search(r'IME|Cand|CoreWindow|TextInput', name.value, re.I):
                rect = W.RECT()
                user.GetWindowRect(hwnd, C.byref(rect))
                if 0 < rect.right - rect.left <= 1000 and 0 < rect.bottom - rect.top <= 800:
                    found.append(dict(hwnd=int(hwnd), class_name=name.value,
                                      rect=[rect.left, rect.top, rect.right, rect.bottom]))
        return True

    user.EnumWindows(visit, 0)
    return found


def read_ime_state(directory):
    return dict(line.split('=', 1) for line in (directory / 'editor-ime.txt').read_text(encoding='utf-8').splitlines())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=Path('x64/Release/JarkViewer.exe'))
    parser.add_argument('--out', type=Path)
    parser.add_argument('--devices', nargs='+', choices=['hardware', 'warp'], default=['hardware', 'warp'])
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix='jv-ime-'))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error('--out must be inside TEMP')
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print('Reports:', root, flush=True)
    image = root / 'source.png'
    Image.new('RGB', (1600, 1000), 'white').save(image)
    report = dict(exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **details):
        report['checks'].append(dict(name=name, passed=bool(passed), **details))
        print(('PASS ' if passed else 'FAIL ') + name + ': ' + json.dumps(details, ensure_ascii=True), flush=True)
        if not passed:
            raise AssertionError(name)

    try:
        for device in args.devices:
            directory = root / device
            env = {'JARKVIEWER_D3D_DRIVER': 'warp' if device == 'warp' else '',
                   'JARKVIEWER_UPDATE_TEST_DIR': str(directory),
                   'TEMP': tempfile.gettempdir(), 'TMP': tempfile.gettempdir()}
            with Session(args.exe.resolve(), image, root, device, no_ui=False, env_overrides=env) as session:
                owner = session.hwnd
                resize(owner, 1900, 1250)
                key(session, ord('E'), control=True)
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    editor = user.GetForegroundWindow()
                    if editor != owner and user.GetWindow(editor, 4) == owner:
                        break
                    time.sleep(.05)
                check(device + ': modal editor is foreground', editor != owner and user.GetWindow(editor, 4) == owner)
                session.hwnd = editor
                thread = user.GetWindowThreadProcessId(editor, None)
                saved_layout = user.GetKeyboardLayout(thread)
                saved_caps = None
                try:
                    scale = user.GetDpiForWindow(editor) / 96
                    click(session, round(816 * scale), round(27 * scale))
                    click(session, round(250 * scale), round(272 * scale))
                    values = (directory / 'editor-text-rect.txt').read_text(encoding='utf-8').split()
                    left, top, right, bottom = map(float, values[:4])
                    point = W.POINT(round((left + right) / 2), round((top + bottom) / 2))
                    user.ScreenToClient.argtypes = [W.HWND, C.POINTER(W.POINT)]
                    user.ScreenToClient(editor, C.byref(point))
                    click(session, point.x, point.y)
                    check(device + ': text input is active', (directory / 'editor-text-rect.txt').read_text().split()[-1] == '1')
                    saved_caps = read_ime_state(directory)['caps']
                    if saved_caps == '1':
                        key(session, 20)
                    user.SendMessageW(editor, 0x50, 0, 0x08040804)  # 请求已安装的中文键盘布局。
                    time.sleep(.5)
                    before = screen(session, 'before-composition')
                    for letter in 'ceshi':
                        key(session, ord(letter.upper()))
                    time.sleep(.5)
                    state = read_ime_state(directory)
                    windows = candidate_windows()
                    composing = screen(session, 'composing')
                    (directory / 'composition.json').write_text(json.dumps(dict(state=state, windows=windows), ensure_ascii=False, indent=2), encoding='utf-8')
                    check(device + ': real IME is composing', bool(state.get('composition')), state=state)
                    origin = W.POINT()
                    user.ClientToScreen(editor, C.byref(origin))
                    candidate_x, candidate_y = map(int, state['candidate-position'].split())
                    check(device + ': candidate anchor follows the text caret',
                          state['candidate-style'] == '64' and left <= origin.x + candidate_x <= right and
                          top <= origin.y + candidate_y <= bottom)
                    # 跳过组字首行，检查下面真正的中文候选条；只看到 MSCTFIME Composition 不算通过。
                    row = np.s_[candidate_y+round(16*scale):candidate_y+round(50*scale),
                                candidate_x:min(composing.shape[1], candidate_x+round(400*scale))]
                    candidate_difference = np.abs(composing[row].astype(np.int16)-before[row].astype(np.int16))
                    changed = int((candidate_difference.max(axis=2) > 20).sum())
                    check(device + ': real candidate bar renders below composition',
                          changed > 1000, changed_pixels=changed, windows=windows)
                    bbox = (origin.x+candidate_x, origin.y+candidate_y+round(16*scale),
                            min(user.GetSystemMetrics(0), origin.x+candidate_x+round(500*scale)),
                            origin.y+candidate_y+round(70*scale))
                    ImageGrab.grab(bbox=bbox, all_screens=True).save(directory / 'candidate-window.png')
                    key(session, 32)
                    time.sleep(.5)
                    text = (directory / 'editor-text.txt').read_text(encoding='utf-8')
                    after = screen(session, 'committed')
                    check(device + ': composition commits exactly once', text == '测试', text=text)
                    check(device + ': composition ends', not read_ime_state(directory).get('composition'))
                    # 只检查侧栏左边的画布，避免把输入框文字当成预览通过。
                    region = np.s_[:, :round(left - origin.x - 16 * scale)]
                    delta = np.abs(after[region].astype(np.int16) - before[region].astype(np.int16)).sum(axis=2)
                    red = ((after[region][:, :, 0] > 180) & (after[region][:, :, 1] < 130) & (after[region][:, :, 2] < 130) & (delta > 60)).sum()
                    check(device + ': committed text reaches canvas preview', red > 100, red_pixels=int(red))
                finally:
                    if user.GetForegroundWindow() == editor:
                        if saved_caps is not None and read_ime_state(directory)['caps'] != saved_caps:
                            key(session, 20)
                        user.SendMessageW(editor, 0x50, 0, int(saved_layout))
                    user.PostMessageW(editor, 0x10, 0, 0)
                    time.sleep(.3)
                    session.hwnd = owner
    finally:
        (root / 'report.json').write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
