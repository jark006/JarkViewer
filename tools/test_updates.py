"""检查更新专项：真实 WinHTTP 的回退/错误/超时/大小限制，以及隔离副本的关于页交互。

python -I tools/test_updates.py --exe x64/Release/JarkViewer.exe --gui --out <TEMP新目录>
本地 HTTP 服务只监听 127.0.0.1；不打开浏览器、不下载或替换程序。GUI 串行执行。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))


def release(version="v9.9.0"):
    return json.dumps(dict(draft=False, prerelease=False, tag_name=version,
                           published_at="2026-12-09T12:00:00Z",
                           html_url=f"https://github.com/jark006/JarkViewer/releases/tag/{version}"))


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.requests = []
        self.lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        with self.server.lock:
            self.server.requests.append(self.path)
        kind = self.path.rsplit("/", 1)[-1]
        if kind in ("slow", "timeout"):
            # Keep the in-progress UI state visible long enough for CI and slower
            # hardware/WARP runs to capture it before checking duplicate clicks.
            time.sleep(4 if kind == "slow" else 12)
        status, body = 200, release().encode()
        if kind == "invalid":
            body = b"<html>proxy error</html>"
        elif kind == "oversize":
            body = b" " * (1024 * 1024 + 1)
        elif kind == "redirect":
            status = 302
        elif kind.isdigit():
            status = int(kind)
        elif kind in ("current", "ahead"):
            body = release("v2.1.0" if kind == "current" else "v2.0").encode()
        elif kind == "reset":
            self.connection.close()
            return
        try:
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            if kind == "redirect":
                self.send_header("Location", "https://example.com/unexpected")
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass  # 测试取消或上限拒绝后客户端会关闭连接。


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--gui", action="store_true")
    args = parser.parse_args()
    root = args.out.resolve()
    root.relative_to(Path(tempfile.gettempdir()).resolve())
    root.mkdir(parents=True, exist_ok=False)
    exe = root / "JarkViewer.exe"
    shutil.copy2(args.exe.resolve(), exe)
    server = Server()
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    results = []

    def check(ok, name, **details):
        results.append(dict(ok=bool(ok), name=name, **details))
        (root / "report.json").write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"{'PASS' if ok else 'FAIL'} {name}: {details}", flush=True)
        if not ok:
            raise RuntimeError(name)

    def configure(directory, name, kinds):
        urls = [f"http://127.0.0.1:{server.server_port}/{name}/{index}/{kind}" for index, kind in enumerate(kinds)]
        (directory / "update-endpoints.txt").write_text("\n".join(urls), encoding="ascii")
        env = dict(os.environ, JARKVIEWER_UPDATE_TEST_DIR=str(directory))
        return env, [f"/{name}/{index}/{kind}" for index, kind in enumerate(kinds)]

    def calls(name):
        with server.lock:
            return [path for path in server.requests if path.startswith(f"/{name}/")]

    def probe(name, kinds, expected, source, error=0):
        env, paths = configure(root, name, kinds)
        report = root / f"{name}.txt"
        begin = time.monotonic()
        process = subprocess.run([exe, "--probe", "--update-check", "--out", report], env=env,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=40)
        text = report.read_text(encoding="utf-8")
        ok = expected in (2, 3, 4)
        check(process.returncode == (0 if ok else 1) and f"state={expected} " in text and
              f"error={error} " in text and f"source={source}" in text,
              f"HTTP {name}: 结果正确", report=text.strip(), seconds=round(time.monotonic() - begin, 3))
        count = ("GitHub", "gh-proxy.com", "gh-proxy.org").index(source) + 1
        check(calls(name) == paths[:count], f"HTTP {name}: 来源次序且成功后停止", requests=calls(name))

    try:
        report = root / "self-test.txt"
        process = subprocess.run([exe, "--probe", "--update-test", "--out", report],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=20)
        text = report.read_text(encoding="utf-8")
        check(process.returncode == 0 and "0 failed" in text and "FAIL" not in text, "内置更新自检", summary=text.strip().splitlines()[-1])
        probe("direct", ["ok", "500", "500"], 2, "GitHub")
        probe("first-proxy", ["503", "ok", "500"], 2, "gh-proxy.com")
        probe("second-proxy", ["reset", "502", "ok"], 2, "gh-proxy.org")
        probe("invalid", ["invalid", "oversize", "ok"], 2, "gh-proxy.org")
        probe("redirect", ["redirect", "ok", "500"], 2, "gh-proxy.com")
        probe("current", ["current", "500", "500"], 3, "GitHub")
        probe("ahead", ["ahead", "500", "500"], 4, "GitHub")
        probe("all-http", ["500", "500", "500"], 5, "gh-proxy.org", 4)
        probe("all-limit", ["403", "429", "403"], 5, "gh-proxy.org", 3)
        probe("all-invalid", ["invalid", "invalid", "invalid"], 5, "gh-proxy.org", 5)
        probe("timeout", ["timeout", "ok", "500"], 2, "gh-proxy.com")

        if args.gui:
            from PIL import Image
            import numpy as np
            from gui_modal import capture_client, close_modal_window, require_foreground, wait_modal_window
            from test_gpu_rendering import Session, key, user

            media = root / "image.png"
            Image.new("RGB", (600, 400), "#416580").save(media)

            def read_ui(directory, state=None, timeout=10):
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    path = directory / "update-ui.txt"
                    if path.exists():
                        try:
                            data = dict(line.split("=", 1) for line in path.read_text(encoding="utf-8").splitlines())
                        except (PermissionError, FileNotFoundError):
                            time.sleep(0.03)
                            continue
                        if state is None or int(data["state"]) == state:
                            return data
                    time.sleep(0.03)
                raise RuntimeError(f"UI state {state} not ready")

            def click(hwnd, box):
                require_foreground(hwnd)
                left, top, right, bottom = map(float, box.split())
                point = wt.POINT(round((left + right) / 2), round((top + bottom) / 2))
                origin, rect = wt.POINT(), wt.RECT()
                user.ClientToScreen(hwnd, ct.byref(origin))
                user.GetClientRect(hwnd, ct.byref(rect))
                check(origin.x <= left < right <= origin.x + rect.right and origin.y <= top < bottom <= origin.y + rect.bottom,
                      "按钮完整位于实际客户区")
                user.SetCursorPos(point.x, point.y)
                time.sleep(0.07)
                require_foreground(hwnd)
                user.mouse_event(2, 0, 0, 0, 0)
                try:
                    time.sleep(0.06)
                finally:
                    user.mouse_event(4, 0, 0, 0, 0)

            for language in range(11):
                name = f"gui-{language}"
                directory = root / name
                # Session 创建目录后才可写 endpoint 文件；环境先给定路径。
                env = dict(JARKVIEWER_UPDATE_TEST_DIR=str(directory), TEMP=str(root), TMP=str(root))
                if language >= 3:
                    env["JARKVIEWER_D3D_DRIVER"] = "warp"
                log = root / "JarkViewer.log"
                log_offset = log.stat().st_size if log.exists() else 0
                with Session(exe, media, root, name, no_ui=False, ui_mode=1 if language % 2 else 2,
                             hardware=language < 3, env_overrides=env, language=language) as session:
                    # Session 正常启动后写入端点；尚未点击时不得发请求。
                    configure(directory, name, ["slow", "ok", "500"])
                    key(session.hwnd, 0x70)
                    hwnd = wait_modal_window(session.proc.pid, session.hwnd)
                    deadline = time.monotonic() + 3
                    while not (directory / "settings-tabs.txt").exists() and time.monotonic() < deadline:
                        time.sleep(0.03)
                    tabs = dict(line.split("=", 1) for line in (directory / "settings-tabs.txt").read_text().splitlines())
                    click(hwnd, tabs["3"])
                    data = read_ui(directory, 0)
                    check(not calls(name), f"{name}: 打开关于页不联网")
                    scale = user.GetDpiForWindow(hwnd) / 96
                    outer, client = wt.RECT(), wt.RECT()
                    user.GetWindowRect(hwnd, ct.byref(outer))
                    user.GetClientRect(hwnd, ct.byref(client))
                    user.MoveWindow(hwnd, outer.left, outer.top,
                                    round(640 * scale) + outer.right - outer.left - client.right,
                                    round(580 * scale) + outer.bottom - outer.top - client.bottom, True)
                    time.sleep(0.3)
                    data = read_ui(directory, 0)
                    click(hwnd, data["check"])
                    data = read_ui(directory, 1)
                    check(len(calls(name)) <= 1, f"{name}: 请求在后台运行")
                    click(hwnd, data["check"])
                    data = read_ui(directory, 2)
                    check(calls(name) == [f"/{name}/0/slow"] and data["version"] == "v9.9.0", f"{name}: 重复点击未重复请求")
                    close_modal_window(hwnd, session.hwnd)
                    key(session.hwnd, 0x70)
                    hwnd = wait_modal_window(session.proc.pid, session.hwnd)
                    tabs = dict(line.split("=", 1) for line in (directory / "settings-tabs.txt").read_text().splitlines())
                    click(hwnd, tabs["3"])
                    data = read_ui(directory, 2)
                    check(calls(name) == [f"/{name}/0/slow"], f"{name}: 关闭重开保留检查结果")
                    screenshot = capture_client(hwnd, directory / "available.png")
                    check(np.std(screenshot) > 10, f"{name}: 关于页实际绘制")
                    click(hwnd, data["action"])
                    deadline = time.monotonic() + 3
                    while not (directory / "update-open-url.txt").exists() and time.monotonic() < deadline:
                        time.sleep(0.03)
                    check((directory / "update-open-url.txt").read_text(encoding="utf-8") ==
                          "https://github.com/jark006/JarkViewer/releases/tag/v9.9.0", f"{name}: 下载按钮打开具体官方发布页")
                    configure(directory, name + "-cancel", ["timeout", "ok", "ok"])
                    click(hwnd, data["check"])
                    data = read_ui(directory, 1)
                    begin = time.monotonic()
                    click(hwnd, data["action"])
                    read_ui(directory, 6)
                    check(time.monotonic() - begin < 2 and not any("/1/" in p for p in calls(name + "-cancel")),
                          f"{name}: 取消实际网络请求且停止回退")
                    configure(directory, name + "-fail", ["500", "403", "invalid"])
                    data = read_ui(directory, 6)
                    click(hwnd, data["check"])
                    data = read_ui(directory, 5)
                    check(data["error"] == "5" and data["source"] == "gh-proxy.org",
                          f"{name}: 三路失败显示错误和来源")
                    capture_client(hwnd, directory / "failed.png")
                    configure(directory, name + "-close", ["timeout", "ok", "ok"])
                    click(hwnd, data["check"])
                    read_ui(directory, 1)
                    close_modal_window(hwnd, session.hwnd)
                    begin = time.monotonic()
                    user.PostMessageW(session.hwnd, 0x10, 0, 0)
                    check(session.proc.wait(timeout=3) == 0 and time.monotonic() - begin < 2,
                          f"{name}: 检查中关闭设置并退出及时回收")
                    if language >= 3:
                        check("WARP software" in log.read_bytes()[log_offset:].decode("utf-8", errors="replace"),
                              f"{name}: 实际使用 WARP 软件渲染")
        print(f"PASS {len(results)} checks: {root}", flush=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=2)


if __name__ == "__main__":
    main()
