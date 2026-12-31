"""Windows 原生生命周期检测：Application Verifier + cdb，隔离配置与可重跑压力。

python -I tools/test_native_verifier.py --rounds 4 --gui --out <TEMP新目录>
检查真实 Release 及其静态库执行路径的堆/句柄/锁/线程池，不是数据竞态检测器。
"""
import argparse
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import winreg
import ctypes as ct

REPO = Path(__file__).resolve().parents[1]
NO_WINDOW = subprocess.CREATE_NO_WINDOW
IFEO = r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options"
CHECKS = ["Heaps", "Handles", "Locks", "Threadpool"]


def default_cdb():
    package = subprocess.check_output(["pwsh.exe", "-NoProfile", "-Command",
        "(Get-AppxPackage Microsoft.WinDbg | Sort-Object Version -Descending | Select-Object -First 1).InstallLocation"],
        text=True, creationflags=NO_WINDOW).strip()
    modern = Path(package) / "amd64/cdb.exe"
    if package and modern.is_file():
        return modern
    return Path(shutil.which("cdb.exe") or Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10/Debuggers/x64/cdb.exe")


def file_version(path):
    version = ct.windll.version
    version.GetFileVersionInfoSizeW.argtypes = [ct.c_wchar_p, ct.c_void_p]
    size = version.GetFileVersionInfoSizeW(str(path), None)
    if not size:
        raise OSError("missing file version: " + str(path))
    data = ct.create_string_buffer(size)
    version.GetFileVersionInfoW.argtypes = [ct.c_wchar_p, ct.c_uint32, ct.c_uint32, ct.c_void_p]
    version.VerQueryValueW.argtypes = [ct.c_void_p, ct.c_wchar_p, ct.POINTER(ct.c_void_p), ct.POINTER(ct.c_uint32)]
    pointer, length = ct.c_void_p(), ct.c_uint32()
    if not version.GetFileVersionInfoW(str(path), 0, size, data) or not version.VerQueryValueW(data, "\\", ct.byref(pointer), ct.byref(length)):
        raise OSError("cannot read file version: " + str(path))
    values = ct.cast(pointer, ct.POINTER(ct.c_uint32))
    return (values[2] >> 16, values[2] & 65535, values[3] >> 16, values[3] & 65535)


def compiler_environment():
    vswhere = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    install = subprocess.check_output([vswhere, "-latest", "-products", "*", "-requires",
                                      "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                      "-property", "installationPath"], text=True).strip()
    vcvars = Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    if not vcvars.is_file():
        raise RuntimeError("MSVC x64 toolchain missing")
    # cmd /s requires one outer pair of quotes; list2cmdline would escape the inner pair.
    output = subprocess.check_output(f'cmd.exe /d /s /c ""{vcvars}" >nul && set"', text=True)
    return dict(line.split("=", 1) for line in output.splitlines() if "=" in line and not line.startswith("="))


class Runner:
    def __init__(self, root, verifier, cdb, cases):
        self.root, self.verifier, self.cdb = root, verifier, cdb
        self.cases = cases.split(",")
        self.rows = []
        self.names = []

    def verifier_command(self, name, disable=False):
        return subprocess.run(["pwsh.exe", "-NoProfile", "-File",
                               REPO / "tools/fixtures/native_verifier/configure.ps1",
                               "-Verifier", self.verifier, "-Image", name, *(["-Disable"] if disable else [])],
                              creationflags=NO_WINDOW, timeout=30)

    def record(self, row):
        self.rows.append(row)
        (self.root / "results.json").write_text(json.dumps(self.rows, ensure_ascii=False, indent=2), encoding="utf-8")
        print(("PASS " if row["ok"] else "FAIL ") + row["name"], flush=True)
        return row

    def configure(self, exe):
        # Verifier uses basename-wide IFEO settings. Never touch JarkViewer.exe or an existing key.
        name = exe.name
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, IFEO + "\\" + name):
                raise RuntimeError("refusing existing IFEO key: " + name)
        except FileNotFoundError:
            pass
        self.names.append(name)  # cleanup also covers partial enable failures
        result = self.verifier_command(name)
        if result.returncode:
            raise RuntimeError(f"Application Verifier enable failed: {result.returncode}")
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, IFEO + "\\" + name) as key:
            flags = {field: winreg.QueryValueEx(key, field)[0]
                     for field in ("VerifierDlls", "GlobalFlag", "VerifierFlags")}
        (exe.parent / "verifier-settings.json").write_text(json.dumps(flags, indent=2), encoding="utf-8")
        if "vfbasics.dll" not in flags["VerifierDlls"].lower():
            raise RuntimeError("Verifier settings missing vfbasics.dll")

    def cleanup(self):
        errors = []
        for name in self.names:
            try:
                result = self.verifier_command(name, disable=True)
                if result.returncode:
                    errors.append(f"disable {name}: {result.returncode}")
            except (OSError, subprocess.SubprocessError) as error:
                errors.append(str(error))
            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, IFEO + "\\" + name) as key:
                    if winreg.QueryInfoKey(key)[1]:
                        errors.append("active IFEO values remain: " + name)
            except FileNotFoundError:
                pass
        self.record(dict(name="IFEO cleanup", ok=not errors, errors=errors, basenames=self.names))

    def run(self, name, exe, argv, negative=False, timeout=240, gui=None, overrides=None, debugger=True):
        if not negative and name != "crt-zero" and not any(fnmatch.fnmatchcase(name, pattern) for pattern in self.cases):
            return None
        directory = self.root / name
        directory.mkdir()
        report = directory / "probe.txt"
        argv = [str(arg).replace("@REPORT@", str(report)).replace("@WORK@", str(directory)) for arg in argv]
        dump = directory / "fault.dmp"
        commands = directory / "debugger.txt"
        # Stop at the first verifier break/AV; persist all thread stacks and a full dump.
        fault = '.echo JV_NATIVE_FAULT; .exr -1; r; !avrf; ~*kb; .dump /ma fault.dmp; q'
        commands.write_text(f'sxe -c "{fault.replace(chr(34), chr(92) + chr(34))}" bpe\n'
                            f'sxe -c "{fault.replace(chr(34), chr(92) + chr(34))}" av\n'
                            f'sxe -c "{fault.replace(chr(34), chr(92) + chr(34))}" 0xc0000008\n'
                            'sxe -c ".echo JV_NATIVE_EXIT; .lastevent; q" epr\n'
                            '.echo JV_NATIVE_READY\nlm m vfbasics\ng\n', encoding="ascii")
        log = directory / "cdb.log"
        env = dict(os.environ, TEMP=str(directory), TMP=str(directory), USERPROFILE=str(directory), JARKVIEWER_LOG="1")
        env.update(overrides or {})
        started = time.monotonic()
        error = None
        with (directory / "console.log").open("wb") as console:
            command = [self.cdb, "-G", "-y", exe.parent, "-logo", log, "-cf", commands, exe, *argv] if debugger else [exe, *argv]
            process = subprocess.Popen(command,
                                       cwd=directory, env=env, stdout=console, stderr=subprocess.STDOUT,
                                       creationflags=NO_WINDOW)
            try:
                if gui:
                    gui(exe, process, directory)
                process.wait(timeout=timeout)
            except Exception as caught:
                error = str(caught)
            finally:
                if process.poll() is None:
                    subprocess.run(["taskkill.exe", "/PID", str(process.pid), "/T", "/F"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=NO_WINDOW)
                    process.wait(timeout=15)
        text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
        body = report.read_text(encoding="utf-8-sig", errors="replace") if report.exists() else ""
        loaded = bool(re.search(r"ModLoad:.*vfbasics\.dll", text, re.I))
        faulted = "JV_NATIVE_FAULT\n" in text.replace("\r\n", "\n")
        stops = re.findall(r"VERIFIER STOP[^\r\n]*", text)
        exited = bool(re.search(r"(?:exited with code 0 \(0x0\)|Exit process .* code 0(?:\s|$))", text, re.I))
        if not debugger:
            loaded = any((directory / "AppVerifierLogs").glob(exe.name + "*.dat"))
            exited = process.returncode == 0
        ok = loaded and not error and (faulted and (bool(stops) or "Access violation" in text or "Invalid handle" in text)
                                       if negative else exited and not faulted and not stops)
        if "--probe" in argv:
            ok = ok and bool(body) and "FAIL" not in body and not re.search(r"[1-9]\d* skipped", body)
        return self.record(dict(name=name, ok=ok, seconds=round(time.monotonic() - started, 2),
                                verifier_loaded=loaded, debugger=debugger, process_exit=process.returncode, fault=faulted,
                                stops=stops, error=error, assertions=body.count("[ok]") + body.count("PASS "),
                                failures=[line for line in body.splitlines() if "FAIL" in line],
                                command=list(map(str, [exe, *argv])), log=str(log), dump=str(dump) if dump.exists() else None))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=REPO / "x64/Release/JarkViewer.exe")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--rounds", type=int, default=4)
    parser.add_argument("--plain-rounds", type=int, default=2, help="另在 Verifier 下脱离调试器运行媒体压力")
    parser.add_argument("--gui", action="store_true")
    parser.add_argument("--cases", default="*", help="逗号分隔用例通配符；对照与清理始终执行")
    parser.add_argument("--cdb", type=Path)
    parser.add_argument("--verifier", type=Path, default=Path(os.environ["WINDIR"]) / "System32/appverif.exe")
    args = parser.parse_args()
    if args.rounds < 1 or args.plain_rounds < 0:
        parser.error("--rounds must be positive and --plain-rounds nonnegative")
    args.cdb = args.cdb or default_cdb()
    cdb_version = file_version(args.cdb)
    os_build = sys.getwindowsversion().build
    if os_build >= 26100 and cdb_version[2] < 26100:
        parser.error("Windows 11 24H2+ requires a current WinDbg cdb; old SDK cdb corrupted concurrent library state in the tool control")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-native-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print("Reports:", root, flush=True)
    runner = Runner(root, args.verifier, args.cdb, args.cases)
    token = uuid.uuid4().hex
    app = root / "app"
    app.mkdir()
    exe = app / f"jv-native-{token}.exe"
    shutil.copy2(args.exe.resolve(), exe)
    pdb = args.exe.with_suffix(".pdb")
    if pdb.exists():
        shutil.copy2(pdb, app / pdb.name)
    metadata = dict(head=subprocess.check_output(["git", "-C", REPO, "rev-parse", "HEAD"], text=True).strip(),
                    executable=str(args.exe.resolve()), sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                    tools=dict(cdb=str(args.cdb), cdb_version=cdb_version, verifier=str(args.verifier),
                               verifier_version=file_version(args.verifier)), os_build=os_build, checks=CHECKS,
                    rounds=args.rounds, plain_rounds=args.plain_rounds,
                    limitations=["No data-race instrumentation; debugger changes scheduling",
                                 "Only executed library paths; no GPU shader/driver internals",
                                 "No streaming or regional decode"], gui_requested=args.gui)
    source_files = [REPO / "JarkViewer/src" / (name + ".cpp") for name in
                    ("MediaDecoder", "MediaPlayer", "VideoPlayback", "AudioOutput", "D3D11App", "BackgroundService")]
    source_files += [REPO / "tools/fixtures/native_verifier" / name for name in ("negative.cpp", "libraries.cpp", "configure.ps1")]
    metadata["source_sha256"] = {str(path.relative_to(REPO)): hashlib.sha256(path.read_bytes()).hexdigest() for path in source_files}
    metadata["library_sha256"] = {name: hashlib.sha256((REPO / "JarkViewer/lib" / name).read_bytes()).hexdigest()
                                   for name in ("avcodec.lib", "avutil.lib", "opencv_world510.lib")}
    (root / "metadata.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    try:
        env = compiler_environment()
        compiler = shutil.which("cl.exe", path=next(value for key, value in env.items() if key.lower() == "path"))
        if not compiler:
            raise RuntimeError("MSVC compiler missing from vcvars environment")
        negative = app / f"jv-negative-{token}.exe"
        with (root / "negative-build.log").open("wb") as log:
            result = subprocess.run([compiler, "/nologo", "/std:c++latest", "/utf-8", "/MT", "/Od", "/Zi", "/EHsc",
                                     REPO / "tools/fixtures/native_verifier/negative.cpp", f"/Fe{negative}",
                                     "/link", "/debug"], cwd=app, env=env, stdout=log, stderr=subprocess.STDOUT,
                                    creationflags=NO_WINDOW, timeout=60)
        if result.returncode:
            raise RuntimeError("negative fixture build failed")
        runner.configure(negative)
        for check in ("handles", "locks", "heaps"):
            if not runner.run("negative-" + check, negative, [check], negative=True, timeout=30)["ok"]:
                raise RuntimeError("negative control failed; refusing to claim detector coverage")
        zero = runner.run("crt-zero", negative, ["zero"], timeout=60)
        if zero and not zero["ok"]:
            raise RuntimeError("CRT zero/thread-event control failed; use current WinDbg cdb before testing the application")
        # Use the application's exact static library set. No library is rebuilt or swapped.
        import xml.etree.ElementTree as ET
        dependencies = ET.parse(REPO / "JarkViewer/dependencies.props")
        linked = dependencies.find(".//{*}AdditionalDependencies").text.split(";")[:-1]
        libraries = app / f"jv-native-{uuid.uuid4().hex}.exe"
        with (root / "libraries-build.log").open("wb") as log:
            result = subprocess.run([compiler, "/nologo", "/std:c++latest", "/utf-8", "/MT", "/O2", "/Zi", "/EHsc",
                                     f'/I{REPO / "JarkViewer/include"}', f'/I{REPO / "JarkViewer/include/ffmpeg"}',
                                     REPO / "tools/fixtures/native_verifier/libraries.cpp",
                                     f"/Fe{libraries}", "/link", "/debug", f'/LIBPATH:{REPO / "JarkViewer/lib"}',
                                     *linked, "user32.lib", "gdi32.lib", "ole32.lib", "advapi32.lib", "shell32.lib",
                                     "comdlg32.lib", "shlwapi.lib", "oleaut32.lib", "ws2_32.lib", "bcrypt.lib", "cfgmgr32.lib"],
                                    cwd=app, env=env, stdout=log, stderr=subprocess.STDOUT, creationflags=NO_WINDOW, timeout=120)
        if result.returncode:
            raise RuntimeError("library fixture build failed; see libraries-build.log")
        metadata["library_fixture"] = str(libraries)
        metadata["library_fixture_sha256"] = hashlib.sha256(libraries.read_bytes()).hexdigest()
        (root / "metadata.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
        runner.configure(libraries)
        runner.run("libraries-memory", libraries, ["memory"], timeout=180)
        runner.run("libraries-opencv", libraries, ["opencv"], timeout=180)
        runner.run("libraries", libraries, [], timeout=180)
        runner.configure(exe)
        corpus = root / "corpus"
        with (root / "generate.log").open("wb") as log:
            result = subprocess.run([sys.executable, "-I", REPO / "tools/gen_testdata.py", corpus],
                                    stdout=log, stderr=subprocess.STDOUT, creationflags=NO_WINDOW, timeout=120)
        if result.returncode or not (corpus / "sound.mp4").exists():
            raise RuntimeError("corpus generation failed")
        for index in range(args.rounds):
            runner.run(f"media-{index}", exe, ["--probe", "--video-test", corpus / "clip.mp4",
                       corpus / "sound.mp4", "--out", "@REPORT@"])
        for index in range(args.plain_rounds):
            runner.run(f"media-plain-{index}", exe, ["--probe", "--video-test", corpus / "clip.mp4",
                       corpus / "sound.mp4", "--out", "@REPORT@"], debugger=False)
        for case in ("cache", "thumbnail", "batch", "resample", "background"):
            flags = ["--probe", f"--{case}-test", "--out", "@REPORT@"]
            if case in ("thumbnail", "background"):
                flags += ["--out-dir", "@WORK@/outputs"]
            runner.run(case, exe, flags)
        runner.run("decode-opencv", exe, ["--probe", "--full", *[corpus / name for name in
                   ("still.png", "still.jpg", "still.bmp", "still.tif", "anim.gif")], "--out", "@REPORT@"])
        if args.gui:
            run_gui(runner, exe, corpus, args.rounds)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        runner.record(dict(name="setup/execution", ok=False, error=str(error)))
    finally:
        runner.cleanup()
    return 0 if runner.rows and all(row["ok"] for row in runner.rows) else 1


def run_gui(runner, exe, corpus, rounds):
    import ctypes as ct
    from ctypes import wintypes as wt
    import struct
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(REPO / "tools"))
    from test_gpu_rendering import user, kernel, title, focus_window, capture
    from settings_fixture import write_settings

    user.SetThreadDpiAwarenessContext.argtypes = [ct.c_void_p]
    user.SetThreadDpiAwarenessContext(ct.c_void_p(-4))
    kernel.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
    kernel.OpenProcess.restype = wt.HANDLE
    kernel.QueryFullProcessImageNameW.argtypes = [wt.HANDLE, wt.DWORD, wt.LPWSTR, ct.POINTER(wt.DWORD)]
    kernel.CloseHandle.argtypes = [wt.HANDLE]
    kernel.GlobalAlloc.argtypes = [wt.UINT, ct.c_size_t]
    kernel.GlobalAlloc.restype = wt.HGLOBAL
    kernel.GlobalLock.argtypes = [wt.HGLOBAL]
    kernel.GlobalLock.restype = ct.c_void_p
    kernel.GlobalUnlock.argtypes = [wt.HGLOBAL]
    kernel.GlobalFree.argtypes = [wt.HGLOBAL]
    user.PostMessageW.argtypes = [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]
    callback = ct.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

    def find_window():
        windows = []

        @callback
        def visit(hwnd, _):
            name = ct.create_unicode_buffer(128)
            user.GetClassNameW(hwnd, name, len(name))
            if name.value != "D3D11WndClass" or not user.IsWindowVisible(hwnd):
                return True
            owner = wt.DWORD()
            user.GetWindowThreadProcessId(hwnd, ct.byref(owner))
            handle = kernel.OpenProcess(0x1000, False, owner.value)
            if handle:
                try:
                    path = ct.create_unicode_buffer(32768)
                    size = wt.DWORD(len(path))
                    if kernel.QueryFullProcessImageNameW(handle, 0, path, ct.byref(size)) and Path(path.value) == exe:
                        windows.append((hwnd, owner.value))
                finally:
                    kernel.CloseHandle(handle)
            return True

        user.EnumWindows(visit, 0)
        return windows[0] if windows else None

    def drop(hwnd, path):
        if user.GetForegroundWindow() != hwnd:
            raise RuntimeError("test window lost foreground")
        payload = struct.pack("<IiiII", 20, 0, 0, 0, 1) + (str(path) + "\0\0").encode("utf-16-le")
        handle = kernel.GlobalAlloc(0x42, len(payload))
        address = kernel.GlobalLock(handle) if handle else None
        if not address:
            if handle:
                kernel.GlobalFree(handle)
            raise RuntimeError("DROPFILES allocation failed")
        ct.memmove(address, payload, len(payload))
        kernel.GlobalUnlock(handle)
        # The successful post transfers HDROP ownership; receiver calls DragFinish.
        if not user.PostMessageW(hwnd, 0x0233, handle, 0):
            kernel.GlobalFree(handle)
            raise RuntimeError("WM_DROPFILES failed")

    def drive(executable, debugger, directory):
        original = user.GetForegroundWindow()
        current = None
        owned_pid = None
        lost_focus = False
        history = []

        def wait_path(path, image=False):
            nonlocal current, owned_pid
            deadline = time.monotonic() + 25
            while time.monotonic() < deadline:
                found = find_window()
                if found and path.name in title(found[0]) and (not image or "64x48" in title(found[0])):
                    if owned_pid is not None and owned_pid != found[1]:
                        raise RuntimeError("handoff unexpectedly changed process")
                    current, owned_pid = found
                    if not focus_window(current):
                        raise RuntimeError("cannot focus isolated test window")
                    history.append(dict(hwnd=current, pid=owned_pid, title=title(current)))
                    return
                if debugger.poll() is not None:
                    raise RuntimeError("debuggee exited during handoff; see cdb.log")
                time.sleep(0.03)
            raise RuntimeError("handoff/readiness timeout: " + path.name)

        def require_focus():
            nonlocal lost_focus
            if user.GetForegroundWindow() != current:
                lost_focus = True
                raise RuntimeError("test window lost foreground; stopping input")

        try:
            wait_path(corpus / "still.png", image=True)
            for index in range(rounds):
                require_focus()
                drop(current, corpus / "clip.mp4")
                wait_path(corpus / "clip.mp4")
                time.sleep(0.25)
                require_focus()
                # Drive the real owner thread: pause, bidirectional seek, resize, then handoff while work is pending.
                for code in (0x20, 0x27, 0x25, 0x20, 0x27):
                    require_focus()
                    user.PostMessageW(current, 0x0100, code, 0)
                    user.PostMessageW(current, 0x0101, code, 0)
                    time.sleep(0.015)
                user.PostMessageW(current, 0x0231, 0, 0)  # enter native size/move frame pump
                time.sleep(0.03)
                require_focus()
                user.SetWindowPos(current, None, 40, 40, 640 + index % 2 * 120, 480, 0x0044)
                user.PostMessageW(current, 0x0232, 0, 0)
                capture(current, directory / f"video-{index}.png")
                require_focus()
                drop(current, corpus / "still.png")
                wait_path(corpus / "still.png", image=True)
                capture(current, directory / f"image-{index}.png")
            require_focus()
            user.PostMessageW(current, 0x0231, 0, 0)
            time.sleep(0.02)
            user.PostMessageW(current, 0x0010, 0, 0)  # close while modal frame wait may be active
            debugger.wait(timeout=30)
            logs = (directory / "JarkViewer.log").read_text(encoding="utf-8", errors="replace")
            if "D3D11 debug layer enabled" not in logs:
                raise RuntimeError("D3D11 debug layer not verified")
            if "Present 失败" in logs or "ResizeBuffers 失败" in logs:
                raise RuntimeError("GPU presentation/resize failed")
        finally:
            (directory / "handoffs.json").write_text(json.dumps(history, ensure_ascii=False, indent=2), encoding="utf-8")
            if not lost_focus and original and user.IsWindow(original):
                focus_window(original)

    for driver in ("hardware", "warp"):
        write_settings(exe.parent / "JarkViewer.db", UI_LANG=2, showNavigator=False,
                       enableColorManagement=False, isAllowZoomAnimation=False,
                       allowVideoHardwareDecode=True, rect=(40, 40, 800, 600))
        runner.run("gui-handoff-" + driver, exe, [corpus / "still.png"], gui=drive,
                   overrides=dict(JARKVIEWER_D3D_DRIVER=driver, JARKVIEWER_D3D_DEBUG="1"), timeout=120)


if __name__ == "__main__":
    sys.exit(main())
