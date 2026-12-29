"""验证优化审计的标注历史、缓存/频谱自检及 Shell 缩放像素；产物均在 TEMP。"""
import argparse
import ctypes as ct
import hashlib
import importlib.util
import io
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image

REPO = Path(__file__).resolve().parents[1]


def main():
    sys.dont_write_bytecode = True
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=REPO / 'x64/Release/JarkViewer.exe')
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix='jv-optimization-tests-'))
    print(root, flush=True)
    exe = root / 'JarkViewer.exe'
    shutil.copy2(args.exe, exe)
    dll = root / 'JarkThumbnailProvider.dll'
    shutil.copy2(args.exe.parent / dll.name, dll)
    spec = importlib.util.spec_from_file_location('psd_helpers', REPO / 'tools/test_psd_decode.py')
    helpers = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helpers)
    ct.OleDLL('ole32').CoInitialize(None)
    thumbnail = helpers.thumbnail_decoder(dll)
    checks = []

    def check(name, passed):
        checks.append(dict(name=name, passed=bool(passed)))
        print(('PASS ' if passed else 'FAIL ') + name, flush=True)

    for flag in ('annotate', 'cache-test', 'spectrum-test', 'packed-image-test',
                 'sort-test', 'thumbnail-test', 'print-test', 'svg-test', 'color-test', 'resample-test'):
        report = root / (flag + '.txt')
        result = subprocess.run([str(exe), '--probe', '--' + flag, '--out', str(report)], cwd=root,
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=180,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        text = report.read_text(encoding='utf-8-sig') if report.exists() else ''
        check(flag, result.returncode == 0 and bool(text) and '[FAIL]' not in text)

    checker = np.zeros((32, 32, 4), np.uint8)
    checker[..., :3] = ((np.indices((32, 32)).sum(axis=0) & 1) * 255)[..., None]
    checker[..., 3] = 255
    encoded = io.BytesIO()
    Image.fromarray(checker).save(encoded, 'PNG')
    actual = thumbnail(encoded.getvalue(), edge=1)
    check('Shell AREA checkerboard average', actual is not None and actual.shape == (1, 1, 4)
          and np.max(np.abs(actual[0, 0, :3].astype(int) - 128)) <= 1 and actual[0, 0, 3] == 255)

    alpha = np.array([[[255, 0, 0, 0], [0, 0, 255, 255]]], np.uint8)
    encoded = io.BytesIO()
    Image.fromarray(alpha).save(encoded, 'PNG')
    actual = thumbnail(encoded.getvalue(), edge=1)
    check('Shell filters premultiplied alpha', actual is not None
          and np.max(np.abs(actual[0, 0].astype(int) - [0, 0, 128, 128])) <= 1)

    (root / 'report.json').write_text(json.dumps(dict(
        executable_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=checks), indent=2), encoding='utf-8')
    return 0 if all(item['passed'] for item in checks) else 1


if __name__ == '__main__':
    raise SystemExit(main())
