"""显式打开未知/缺失后缀的图片：实际画布像素与错误输入回归，所有副本留在 TEMP。"""
import argparse
import ctypes as C
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_gpu_rendering import Session, resize, title
import numpy as np
from PIL import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=Path('x64/Release/JarkViewer.exe'))
    parser.add_argument('--out', type=Path)
    parser.add_argument('--shell-only', action='store_true', help='只验证 Shell TIFF/NEFX 方向像素')
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix='jv-content-routing-'))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error('--out must be inside TEMP')
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print('Reports:', root, flush=True)
    original = root / 'image.png'
    color = np.array([226, 62, 104], dtype=np.int16)
    Image.new('RGB', (160, 96), tuple(map(int, color))).save(original)
    Image.new('RGB', (160, 96), tuple(map(int, color))).save(root / 'image.nefx', format='TIFF')
    Image.new('RGB', (160, 96), tuple(map(int, color))).save(root / 'rotated.nefx', format='TIFF', tiffinfo={274: 6})
    for name in ('image.data', 'extensionless'):
        (root / name).write_bytes(original.read_bytes())
    (root / 'invalid.data').write_bytes(b'not an image')
    inputs = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in root.iterdir() if path.is_file()}
    report = dict(exe_sha256=hashlib.sha256(args.exe.read_bytes()).hexdigest(), checks=[])

    def check(name, passed, **details):
        report['checks'].append(dict(name=name, passed=bool(passed), **details))
        print(('PASS ' if passed else 'FAIL ') + name, flush=True)
        if not passed:
            raise AssertionError(name)

    try:
        for driver in (() if args.shell_only else ('hardware', 'warp')):
            for name in ('image.png', 'image.data', 'extensionless', 'image.nefx', 'rotated.nefx', 'invalid.data', 'missing.data'):
                valid = name in ('image.png', 'image.data', 'extensionless', 'image.nefx', 'rotated.nefx')
                expected_size = '96x160' if name == 'rotated.nefx' else '160x96'
                case = driver + '-' + name
                with Session(args.exe.resolve(), root / name, root, case,
                             env_overrides={'JARKVIEWER_D3D_DRIVER': 'warp' if driver == 'warp' else ''}) as session:
                    resize(session.hwnd, 1000, 720)
                    deadline = time.monotonic() + 10
                    while valid and expected_size not in title(session.hwnd) and time.monotonic() < deadline:
                        session.require_foreground()
                        time.sleep(.05)
                    pixels = session.shot('canvas')
                    height, width = pixels.shape[:2]
                    middle = pixels[height//2-20:height//2+20, width//2-20:width//2+20].astype(np.int16)
                    if valid:
                        check(case + ': original dimensions and pixels', expected_size in title(session.hwnd)
                              and np.abs(middle-color).max() <= 1, title=title(session.hwnd))
                        if name.endswith('.nefx'):
                            check(case + ': NEFX participates in directory navigation', '/3]' in title(session.hwnd))
                    else:
                        check(case + ': displays an error page', np.abs(middle-color).mean() > 20)
                        path = session.directory / 'probe.txt'
                        result = subprocess.run([str(session.exe), '--probe', '--full', str(root/name), '--out', str(path)],
                                                cwd=session.directory, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                                creationflags=subprocess.CREATE_NO_WINDOW, timeout=30)
                        text = path.read_text(encoding='utf-8-sig')
                        expected = ('placeholder=unsupported', 'placeholder=decode-failed') if name == 'invalid.data' else ('placeholder=missing',)
                        check(case + ': rejects invalid or missing input', result.returncode == 1 and any(value in text for value in expected),
                              expected=expected)
                check(case + ': normal close', session.proc.returncode == 0)
        spec = importlib.util.spec_from_file_location('thumbnail_helpers', Path(__file__).with_name('test_psd_decode.py'))
        helpers = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helpers)
        C.OleDLL('ole32').CoInitialize(None)
        thumbnail = helpers.thumbnail_decoder(args.exe.resolve().parent / 'JarkThumbnailProvider.dll')
        pixels = (np.arange(7*11*3).reshape(7, 11, 3) % 256).astype(np.uint8)
        expected = [pixels, np.fliplr(pixels), np.rot90(pixels, 2), np.flipud(pixels),
                    pixels.transpose(1, 0, 2), np.rot90(pixels, -1),
                    np.flip(pixels.transpose(1, 0, 2), (0, 1)), np.rot90(pixels)]
        for orientation in range(1, 9):
            encoded = io.BytesIO()
            Image.fromarray(pixels).save(encoded, 'TIFF', tiffinfo={274: orientation})
            actual = thumbnail(encoded.getvalue(), edge=256)
            target = expected[orientation-1]
            check('Shell TIFF/NEFX orientation ' + str(orientation), actual is not None and
                  actual.shape[:2] == target.shape[:2] and np.array_equal(actual[:, :, :3], target),
                  actual_shape=list(actual.shape) if actual is not None else None)
        check('generated inputs remain unchanged', all(hashlib.sha256((root/name).read_bytes()).hexdigest()==value
                                                     for name,value in inputs.items()))
    finally:
        (root / 'report.json').write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf-8')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
