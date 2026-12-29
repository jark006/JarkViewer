"""在 WSL 中以 TSan 编译真实缓存、频谱和语言源码，保留平台适配范围与竞态对照报告。

需要 WSL 发行版、支持 C++23 的 g++、libtsan 和 pkg-config opencv4。
所有副本、构建和报告位于 TEMP；不改发行版配置或工程编译选项。
"""
import argparse
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--distribution', default='Ubuntu')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix='jv-tsan-'))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error('--out must be inside TEMP')
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print('Reports:', root, flush=True)
    files = [REPO / 'JarkViewer/include/ImageAssetCache.h',
             REPO / 'JarkViewer/include/AudioSpectrumAnalyzer.h',
             REPO / 'JarkViewer/src/AudioSpectrumAnalyzer.cpp',
             REPO / 'JarkViewer/include/Localization.h',
             REPO / 'JarkViewer/src/Localization.cpp']
    hashes = {}
    for path in files:
        shutil.copy2(path, root / path.name)
        hashes[str(path.relative_to(REPO))] = hashlib.sha256(path.read_bytes()).hexdigest()
    for path in (REPO / 'tools/fixtures/thread_sanitizer').iterdir():
        shutil.copy2(path, root / path.name)
    wsl = ['wsl.exe', '-d', args.distribution, '--exec']
    linux_root = subprocess.check_output([*wsl, 'wslpath', '-a', root.as_posix()], text=True).strip()
    script = ('cd ' + shlex.quote(linux_root) + '\n'
              'set -e\n'
              'g++ --version\n'
              'pkg-config --modversion opencv4\n'
              'g++ -std=c++23 -g -O1 -fsanitize=thread -pthread negative.cpp -o negative\n'
              'g++ -std=c++23 -g -O1 -fsanitize=thread -pthread -I. '
              'stress.cpp AudioSpectrumAnalyzer.cpp Localization.cpp '
              '$(pkg-config --cflags --libs opencv4) -o stress\n')
    report = dict(distribution=args.distribution, source_sha256=hashes,
                  coverage=['ImageAssetCache', 'AudioSpectrumAnalyzer', 'Localization'],
                  limitations=['Win32/D3D11/FFmpeg and OpenCV library internals are not instrumented',
                               'ImageAsset/Win32 language API uses a platform adapter'], checks=[])
    try:
        with (root / 'build.log').open('wb') as log:
            result = subprocess.run([*wsl, 'bash', '-lc', script], stdout=log, stderr=subprocess.STDOUT, timeout=180)
        if result.returncode:
            raise RuntimeError('TSan compile failed; see build.log')
        for name in ('negative', 'stress'):
            with (root / (name + '.log')).open('wb') as log:
                result = subprocess.run([*wsl, 'env', 'TSAN_OPTIONS=halt_on_error=1:exitcode=66',
                                         linux_root + '/' + name], stdout=log, stderr=subprocess.STDOUT, timeout=180)
            text = (root / (name + '.log')).read_text(encoding='utf-8', errors='replace')
            if name == 'negative':
                passed = result.returncode == 66 and 'WARNING: ThreadSanitizer: data race' in text
            else:
                passed = result.returncode == 0 and 'ThreadSanitizer:' not in text and text.count('PASS ') == 3
            report['checks'].append(dict(name=name, passed=passed, exit=result.returncode))
            print(('PASS ' if passed else 'FAIL ') + name, flush=True)
        return 0 if all(item['passed'] for item in report['checks']) else 1
    finally:
        (root / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')


if __name__ == '__main__':
    raise SystemExit(main())
