"""LIVP 静态图按内容解码、方向及原视频导出回归；所有产物写入 TEMP。

python -I tools/test_livp_decode.py --real-file D:/Downloads/test/IMG_20261005_121056.livp
依赖 Pillow；真实文件只读，测试前后核对 SHA-256 与修改时间。
"""

import argparse
import hashlib
from io import BytesIO
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

from PIL import Image, ImageChops, ImageCms, ImageOps


REPO = Path(__file__).resolve().parents[1]


def snapshot(path):
    return hashlib.sha256(path.read_bytes()).hexdigest(), path.stat().st_mtime_ns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=REPO / "x64/Release/JarkViewer.exe")
    parser.add_argument("--real-file", type=Path)
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="JarkViewer-livp-decode-"))
    exe = root / "JarkViewer.exe"
    shutil.copy2(args.exe.resolve(), exe)
    print(f"Artifacts: {root}", flush=True)

    def run(name, arguments):
        report = root / f"{name}.txt"
        result = subprocess.run([str(exe), "--probe", *map(str, arguments), "--out", str(report)],
                                cwd=root, capture_output=True, timeout=180,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        text = report.read_text("utf-8-sig") if report.exists() else ""
        assert result.returncode == 0 and "FAILED" not in text, (name, result.returncode, text)
        return text

    def package(path, still, member, compression, video=None):
        with zipfile.ZipFile(path, "w", compression=compression) as archive:
            archive.writestr(member, still)
            if video:
                archive.writestr(video[0], video[1])
        return path

    def export_png(path):
        output = root / (path.stem + "-png")
        run(path.stem + "-batch", ["--batch", path, "--to", "png", "--out-dir", output])
        with Image.open(output / (path.stem + ".png")) as image:
            return image.convert("RGB")

    # 非对称像素与 EXIF 6 检查错名 JPEG 仍只旋转一次；同时覆盖无视频的静态 LIVP。
    image = Image.new("RGB", (48, 32))
    image.putdata([(x * 5, y * 7, (x * 3 + y * 2) % 256) for y in range(32) for x in range(48)])
    exif = Image.Exif()
    exif[274] = 6
    stream = BytesIO()
    image.save(stream, "JPEG", quality=95, subsampling=0, exif=exif,
               icc_profile=ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes())
    jpeg = stream.getvalue()
    with Image.open(BytesIO(jpeg)) as source:
        expected = ImageOps.exif_transpose(source).convert("RGB")
    generated = []
    for compression in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
        for extension in ("jpg", "JPEG", "heic", "HEIF"):
            path = package(root / f"jpeg-{compression}-{extension}.livp", jpeg,
                           f"photo.{extension}", compression)
            run(path.stem, [path, "--full"])
            actual = export_png(path)
            assert actual.size == expected.size, (path.name, actual.size, expected.size)
            assert max(high for low, high in ImageChops.difference(actual, expected).getextrema()) <= 2, path
            generated.append(path.name)

    real_result = None
    if args.real_file:
        original = args.real_file.resolve()
        before = snapshot(original)
        try:
            with zipfile.ZipFile(original) as archive:
                still_names = [n for n in archive.namelist() if Path(n).suffix.lower() in
                               {".jpg", ".jpeg", ".heic", ".heif"}]
                video_names = [n for n in archive.namelist() if Path(n).suffix.lower() in {".mov", ".mp4"}]
                still = archive.read(still_names[-1])
                video = (video_names[-1], archive.read(video_names[-1])) if video_names else None
            text = run("real", [original, "--full"])
            size = re.search(r"(\d+)x(\d+) frames=1", text)
            assert size, text
            # 独立 HEIF 路径作为像素参考，检查 LIVP 没有重复应用 HEIF 的旋转/镜像。
            reference = root / "reference.heic"
            reference.write_bytes(still)
            expected = export_png(reference)
            actual = export_png(original)
            assert actual.size == expected.size and ImageChops.difference(actual, expected).getbbox() is None
            for index, (member, compression, include_video) in enumerate((
                    ("photo.jpg", zipfile.ZIP_STORED, True),
                    ("photo.JPEG", zipfile.ZIP_DEFLATED, True),
                    ("photo.HEIC", zipfile.ZIP_DEFLATED, False))):
                path = package(root / f"heif-{index}.livp", still, member, compression,
                               video if include_video else None)
                run(path.stem, [path, "--full"])
                actual = export_png(path)
                assert actual.size == expected.size and ImageChops.difference(actual, expected).getbbox() is None
            if video:
                output = root / "video"
                run("real-video", ["--batch", original, "--export-video", "--out-dir", output])
                exported = output / (original.stem + Path(video[0]).suffix.lower())
                assert exported.read_bytes() == video[1], "LIVP 原视频字节必须保持一致"
            real_result = dict(path=str(original), size=list(expected.size), video=bool(video))
        finally:
            assert snapshot(original) == before, "真实语料发生变化"
    (root / "report.json").write_text(json.dumps(dict(generated=generated, real=real_result, passed=True),
                                                 ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"PASS: {len(generated)} generated LIVPs; real file: {bool(real_result)}")


if __name__ == "__main__":
    main()
