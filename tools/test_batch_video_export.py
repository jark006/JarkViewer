"""批量实况视频导出回归：原容器字节、音轨、混合输入、冲突及 GUI。

python -I tools/test_batch_video_export.py --exe x64/Release/JarkViewer.exe --gui
依赖 ffmpeg/ffprobe、Pillow；GUI 另需 numpy。全部生成文件、exe、设置和输出在 TEMP。
可加 --real-corpus D:/Downloads/test/livp，只读验证其中实况照片，并核对哈希和修改时间。
"""

import argparse
import ctypes as ct
from ctypes import wintypes as wt
import hashlib
from io import BytesIO
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import zipfile

from PIL import Image

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from settings_fixture import SETTINGS_NAME, write_settings


def snapshot(paths):
    return {str(p): dict(sha256=hashlib.sha256(p.read_bytes()).hexdigest(),
                         mtime_ns=p.stat().st_mtime_ns) for p in paths}


def motion_photo(jpeg, video, trailer=b"", fallback=False):
    attributes = 'GCamera:MotionPhoto="1"' if fallback else (
        f'GCamera:MicroVideo="1" GCamera:MicroVideoVersion="1" GCamera:MicroVideoOffset="{len(video)}"')
    xmp = ('<x:xmpmeta xmlns:x="adobe:ns:meta/"><rdf:RDF '
           'xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#"><rdf:Description rdf:about="" '
           f'xmlns:GCamera="http://ns.google.com/photos/1.0/camera/" {attributes}/></rdf:RDF></x:xmpmeta>')
    payload = b"http://ns.adobe.com/xap/1.0/\0" + xmp.encode()
    return jpeg[:2] + b"\xff\xe1" + struct.pack(">H", len(payload) + 2) + payload + jpeg[2:] + video + trailer


def fixtures(root):
    root.mkdir()
    video_dir = root / "media"
    video_dir.mkdir()
    videos = {}
    for extension in ("mp4", "mov"):
        path = video_dir / f"original.{extension}"
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                        "testsrc2=size=320x240:rate=24:duration=1.5", "-f", "lavfi", "-i",
                        "sine=frequency=440:sample_rate=48000:duration=1.5", "-c:v", "libx264",
                        "-preset", "ultrafast", "-crf", "18", "-pix_fmt", "yuv420p", "-c:a", "aac",
                        "-shortest", str(path)], check=True, timeout=60)
        videos[extension] = path.read_bytes()
        if len(videos[extension]) < 65536:
            raise RuntimeError("generated video is below the MotionPhoto minimum size")
    image = Image.new("RGB", (96, 64), (30, 90, 170))
    buffer = BytesIO()
    image.save(buffer, format="JPEG")
    jpeg = buffer.getvalue()
    expected = {}

    def photo(name, data, video):
        path = root / name
        path.write_bytes(data)
        expected[path] = video
        return path

    photo("安卓实况.jpg", motion_photo(jpeg, videos["mp4"]), ("mp4", videos["mp4"]))
    photo("厂商尾块.jpg", motion_photo(jpeg, videos["mp4"], b"vendor trailer"), ("mp4", videos["mp4"]))
    trailer = b"MotionPhoto_Data"
    photo("Samsung无长度.jpg", motion_photo(jpeg, videos["mp4"], trailer, fallback=True),
          ("mp4", videos["mp4"] + trailer))
    for name, extension in (("苹果实况.livp", "mov"), ("安卓实况.livp", "mp4")):
        path = root / name
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("image.jpg", jpeg)
            archive.writestr(f"video.{extension.upper()}", videos[extension])
        expected[path] = (extension, videos[extension])
    for extension in ("mp4", "mov"):
        name = f"侧车-{extension}"
        photo(f"{name}.jpg", jpeg, (extension, videos[extension]))
        (root / f"{name}.{extension}").write_bytes(videos[extension])
    still = root / "普通.png"
    image.save(still)
    expected[still] = None
    broken = root / "损坏.jpg"
    broken.write_bytes(b"broken photo")
    return expected, broken, videos


def gui_cases(exe, root, expected, check):
    import numpy as np
    from gui_modal import capture_client, close_modal_window, wait_modal_window
    from test_gpu_rendering import Session, resize, user
    from test_jpeg_quality import click, press, wait_for

    def start_button(hwnd, directory, name):
        pixels = capture_client(hwnd, directory / f"{name}.png")
        scale = user.GetDpiForWindow(hwnd) / 96
        # 按钮左侧内部无文字；其顶部和中部均为同一填充色，背景则不同。
        # 开始/关闭按钮颜色相同；中间的取消按钮在空闲时禁用，不能拿它作颜色基准。
        x = round(20 * scale)
        rows = []
        for y in range(round(350 * scale), pixels.shape[0] - round(35 * scale)):
            color = pixels[y, x]
            if np.max(np.abs(color.astype(int) - pixels[y, round(340 * scale)].astype(int))) < 4 and \
                    np.max(np.abs(color.astype(int) - pixels[y, round(500 * scale)].astype(int))) > 8:
                rows.append(y)
        groups = np.split(rows, np.flatnonzero(np.diff(rows) > 1) + 1)
        groups = [g for g in groups if 12 * scale <= len(g) <= 32 * scale]
        if not groups:
            raise RuntimeError("start buttons not visible in batch export panel")
        return 80 * scale, float(np.mean(groups[-1]))

    for driver in ("hardware", "warp"):
        inputs = root / f"gui-inputs-{driver}"
        inputs.mkdir()
        still = inputs / "00-still.png"
        Image.new("RGB", (96, 64), (30, 90, 170)).save(still)
        # Session 的格式过滤只放行 PNG；故意错扩展名，额外核对实际按内容提取。
        outputs = {}
        for index, (source, video) in enumerate((p, v) for p, v in expected.items() if v):
            name = f"{index + 1:02}-photo"
            shutil.copy2(source, inputs / f"{name}.png")
            # 侧车样本复制同名视频，全部仍处于生成语料目录。
            original_sidecar = source.with_suffix("." + video[0])
            if original_sidecar.exists():
                shutil.copy2(original_sidecar, inputs / f"{name}.{video[0]}")
            outputs[inputs / f"{name}.{video[0]}"] = video[1]
        before = snapshot(list(inputs.iterdir()))
        env = {"JARKVIEWER_D3D_DRIVER": "warp"} if driver == "warp" else {}
        with Session(exe, still, root, f"gui-{driver}", no_ui=False, env_overrides=env) as session:
            owner = session.hwnd
            press(owner, ord("B"), ctrl=True)
            batch = wait_modal_window(session.proc.pid, owner)
            session.hwnd = batch
            scale = user.GetDpiForWindow(batch) / 96
            click(batch, 100 * scale, 327 * scale)
            press(batch, 0x23)  # End：选择最后一项「实况原视频」。
            press(batch, 0x0d)
            time.sleep(0.3)
            capture_client(batch, session.directory / "video-panel.png")
            # 切换缩放再切回转换，确认不会沿用上一个任务或显示图像质量控件。
            click(batch, 150 * scale, 283 * scale)
            click(batch, 65 * scale, 283 * scale)
            resize(batch, round(640 * scale), round(460 * scale))
            time.sleep(0.3)
            # 最小窗口滚动到底，确认输出与执行按钮仍可达。
            rect = wt.RECT()
            user.GetClientRect(batch, ct.byref(rect))
            point = wt.POINT(round(500 * scale), rect.bottom - round(40 * scale))
            user.ClientToScreen(batch, ct.byref(point))
            from gui_modal import require_foreground
            require_foreground(batch)
            user.SetCursorPos(point.x, point.y)
            user.mouse_event(0x0800, 0, 0, ct.c_uint32(-1200).value, 0)
            time.sleep(0.3)
            x, y = start_button(batch, session.directory, "minimum-panel")
            click(batch, x, y)
            # 已有侧车被保护并追加序号，导出不会改写任何输入。
            for path, data in outputs.items():
                actual = path.with_stem(path.stem + "_1") if str(path) in before else path
                wait_for(actual.exists, f"GUI export missing: {actual}")
                check(actual.read_bytes() == data, f"{driver}: GUI 原视频字节与格式 {actual.name}")
            time.sleep(0.4)
            capture_client(batch, session.directory / "finished.png")
            check(snapshot([Path(p) for p in before]) == before, f"{driver}: GUI 输入及侧车未改变")
            check(not list(inputs.glob("*photo.jpg")), f"{driver}: 切换任务后没有执行图像转换")
            close_modal_window(batch, owner)
            session.hwnd = owner
        check(session.proc.returncode == 0, f"{driver}: GUI 正常退出")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--gui", action="store_true")
    parser.add_argument("--gui-only", action="store_true", help="只运行硬件/WARP GUI 回归")
    parser.add_argument("--real-corpus", type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="JarkViewer-batch-video-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print(f"Artifacts: {root}", flush=True)
    binary = root / "cli" / "JarkViewer.exe"
    binary.parent.mkdir()
    shutil.copy2(args.exe.resolve(), binary)
    write_settings(binary.parent / SETTINGS_NAME, enableColorManagement=False, UI_LANG=0)
    env = dict(os.environ, TEMP=str(root), TMP=str(root))
    checks, commands = [], []

    def check(ok, name, **detail):
        checks.append(dict(ok=bool(ok), name=name, **detail))
        print(f"{'PASS' if ok else 'FAIL'} {name}", flush=True)
        if not ok:
            raise AssertionError(name)

    def batch(name, files, counts, output=None, extra=()):
        output = output or root / name
        report = root / f"{name}.txt"
        command = [str(binary), "--probe", "--batch", *(str(p) for p in files), "--export-video",
                   "--out-dir", str(output), *extra, "--out", str(report)]
        result = subprocess.run(command, cwd=binary.parent, env=env, capture_output=True, timeout=120)
        commands.append(dict(command=command, returncode=result.returncode))
        text = report.read_text(encoding="utf-8-sig") if report.exists() else ""
        found = re.search(r"成功 (\d+) / 跳过 (\d+) / 失败 (\d+)", text)
        check(result.returncode == (1 if counts[2] else 0) and found is not None and
              tuple(map(int, found.groups())) == counts, name, report=str(report))
        return output

    error = None
    try:
        expected, broken, videos = fixtures(root / "inputs")
        if args.gui_only:
            gui_cases(args.exe.resolve(), root, expected, check)
            return 0
        originals = snapshot([p for p in (root / "inputs").rglob("*") if p.is_file()])
        files = list(expected)
        output = batch("mixed", [*files, broken], (7, 1, 1))
        for source, video in expected.items():
            if not video:
                continue
            extension, data = video
            target = output / f"{source.stem}.{extension}"
            if source.suffix == ".livp" and extension == "mp4":
                target = target.with_stem(target.stem + "_1")
            check(target.read_bytes() == data, f"原容器逐字节保持 {source.name}")
            probe = subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", str(target)],
                                   capture_output=True, text=True, check=True, timeout=15)
            streams = json.loads(probe.stdout)["streams"]
            check({s["codec_type"] for s in streams} >= {"video", "audio"}, f"视频与声音均保留 {source.name}")
        check(len(list(output.iterdir())) == 7, "普通图片及损坏输入不生成伪视频")
        source = next(iter(expected))
        conflict = root / "conflict"
        conflict.mkdir()
        target = conflict / f"{source.stem}.mp4"
        sentinel = b"keep original target"
        target.write_bytes(sentinel)
        batch("no-overwrite", [source], (0, 1, 0), conflict)
        check(target.read_bytes() == sentinel, "不覆盖时保留现有目标")
        batch("overwrite", [source], (1, 0, 0), conflict, ("--overwrite", "--gray", "--invert", "--quality", "1"))
        check(target.read_bytes() == videos["mp4"], "覆盖按原视频写入且忽略图像调整参数")
        target.write_bytes(sentinel)
        target.chmod(0o444)
        try:
            batch("readonly", [source], (0, 0, 1), conflict, ("--overwrite",))
            check(target.read_bytes() == sentinel, "覆盖失败保留原目标")
        finally:
            target.chmod(0o666)
        not_dir = root / "not-a-directory"
        not_dir.write_bytes(sentinel)
        batch("invalid-output-directory", [source], (0, 0, 1), not_dir / "sub", ("--overwrite",))
        check(not_dir.read_bytes() == sentinel, "输出目录失败不改变既有文件")
        sidecar_photo = next(p for p in expected if p.stem == "侧车-mp4")
        sidecar = sidecar_photo.with_suffix(".mp4")
        before_sidecar = snapshot([sidecar_photo, sidecar])
        batch("protect-batch-input", [sidecar_photo, sidecar], (2, 0, 0), sidecar.parent, ("--overwrite",))
        check(snapshot([sidecar_photo, sidecar]) == before_sidecar and
              (sidecar.parent / f"{sidecar.stem}_1.mp4").read_bytes() == videos["mp4"] and
              (sidecar.parent / f"{sidecar.stem}_2.mp4").read_bytes() == videos["mp4"],
              "允许覆盖仍保护同批输入和侧车，重名结果追加序号")
        check(snapshot([Path(p) for p in originals]) == originals, "全部合成输入哈希与修改时间保持不变")
        if args.real_corpus:
            real = sorted(p for p in args.real_corpus.resolve().rglob("*") if p.is_file() and
                          p.suffix.lower() in {".jpg", ".jpeg", ".heic", ".heif", ".livp", ".mov", ".mp4"})
            before_real = snapshot(real)
            photos = [p for p in real if p.suffix.lower() not in {".mov", ".mp4"}]
            report = root / "real.txt"
            real_output = root / "real-output"
            command = [str(binary), "--probe", "--batch", *(str(p) for p in photos), "--export-video",
                       "--out-dir", str(real_output), "--out", str(report)]
            result = subprocess.run(command, cwd=binary.parent, env=env, capture_output=True, timeout=240)
            commands.append(dict(command=command, returncode=result.returncode))
            text = report.read_text(encoding="utf-8-sig") if report.exists() else ""
            check(bool(photos) and result.returncode == 0 and "失败 0" in text, "真实实况语料全部处理无失败", report=str(report))
            check(snapshot(real) == before_real, "真实照片与侧车哈希和修改时间保持不变")
            # LIVP 的压缩条目独立解包，核对 HEIC/JPEG 两类照片导出的原 MOV/MP4。
            for photo in photos:
                if photo.suffix.lower() == ".livp":
                    with zipfile.ZipFile(photo) as archive:
                        names = [n for n in archive.namelist() if n.lower().endswith((".mp4", ".mov"))]
                        if names:
                            target = real_output / (photo.stem + Path(names[-1]).suffix.lower())
                            check(target.read_bytes() == archive.read(names[-1]), f"真实 LIVP 原视频字节 {photo.name}")
        if args.gui:
            gui_cases(args.exe.resolve(), root, expected, check)
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"
        print(error, flush=True)
        traceback.print_exc()
    finally:
        report = dict(checks=checks, error=error, commands=commands,
                      exe_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    return 1 if error or any(not c["ok"] for c in checks) else 0


if __name__ == "__main__":
    raise SystemExit(main())
