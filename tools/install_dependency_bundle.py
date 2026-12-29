"""暂存完整依赖集后接入工程；旧库和 OpenCV 头文件备份到独立 TEMP。"""
import argparse
import hashlib
import json
import shutil
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('prefix', 'opencv', 'ffmpeg', 'webp2', 'psd', 'lepton'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    prefix = args.prefix.resolve()
    opencv = args.opencv.resolve()
    libraries = list((prefix / 'lib').glob('*.lib'))
    world = list(opencv.rglob('opencv_world*.lib'))
    headers = opencv / 'include' / 'opencv2'
    ffmpeg_headers = args.ffmpeg.resolve().parent / 'install/include'
    if not libraries or len(world) != 1 or not (headers / 'opencv.hpp').is_file():
        raise RuntimeError('Dependency bundle or OpenCV install is incomplete.')
    if not (ffmpeg_headers / 'libavutil/ffversion.h').is_file():
        raise RuntimeError('FFmpeg public headers were not installed with the libraries.')
    named = {p.name: p for p in libraries}
    named[world[0].name] = world[0]
    named.update({'webp2.lib': args.webp2, 'Psd_MT.lib': args.psd, 'liblepton.lib': args.lepton})
    for name in ('avcodec', 'avformat', 'avutil', 'swresample', 'swscale'):
        named[name + '.lib'] = args.ffmpeg / ('lib' + name) / (name + '.lib')
    for name, path in named.items():
        if not path.is_file() or path.stat().st_size < 8:
            raise RuntimeError('Missing library: ' + str(path))
    backup = Path(tempfile.mkdtemp(prefix='jv-dependency-backup-')).resolve()
    staged = backup / 'new-lib'
    staged.mkdir()
    for name, path in named.items():
        shutil.copy2(path, staged / name)
    # 库目录整体替换时保留仓库的产物忽略规则。
    ignore = REPO / 'JarkViewer/lib/.gitignore'
    if ignore.is_file():
        shutil.copy2(ignore, staged / '.gitignore')
    else:
        (staged / '.gitignore').write_bytes(b'*.lib\n*.pdb')
    staged_cv = backup / 'new-opencv2'
    staged_ff = backup / 'new-ffmpeg'
    shutil.copytree(headers, staged_cv)
    shutil.copytree(ffmpeg_headers, staged_ff)
    target_lib = (REPO / 'JarkViewer/lib').resolve()
    target_headers = (REPO / 'JarkViewer/include/opencv2').resolve()
    # Windows 下递归移动前同时核对源与目标，防止路径误算影响用户其它目录。
    assert target_lib.is_relative_to(REPO.resolve()) and target_headers.is_relative_to(REPO.resolve())
    assert backup.is_relative_to(Path(tempfile.gettempdir()).resolve())
    def replace_directory(target, source, previous):
        assert target.resolve().is_relative_to(REPO.resolve())
        assert previous.resolve().is_relative_to(backup)
        had_previous = target.exists()
        if had_previous:
            shutil.move(target, previous)
        try:
            shutil.copytree(source, target)
        except Exception:
            if target.exists():
                assert target.resolve().is_relative_to(REPO.resolve())
                shutil.rmtree(target)
            if had_previous:
                shutil.move(previous, target)
            raise

    replace_directory(target_lib, staged, backup / 'previous-lib')
    replace_directory(target_headers, staged_cv, backup / 'previous-opencv2')
    replace_directory((REPO / 'JarkViewer/include/ffmpeg').resolve(), staged_ff, backup / 'previous-ffmpeg')
    for source in (prefix / 'include').rglob('*'):
        if not source.is_file():
            continue
        relative = source.relative_to(prefix / 'include')
        if relative.parts[0] == 'opencv2':
            continue
        target = REPO / 'JarkViewer/include' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    namespace = 'http://schemas.microsoft.com/developer/msbuild/2003'
    ET.register_namespace('', namespace)
    project = ET.Element('{' + namespace + '}Project')
    group = ET.SubElement(project, 'ItemDefinitionGroup')
    link = ET.SubElement(group, 'Link')
    deps = ET.SubElement(link, 'AdditionalDependencies')
    deps.text = ';'.join(sorted(named, key=str.casefold)) + ';%(AdditionalDependencies)'
    ET.indent(project, space='  ')
    (REPO / 'JarkViewer/dependencies.props').write_text(
        '<?xml version="1.0" encoding="utf-8"?>\n' + ET.tostring(project, encoding='unicode') + '\n', encoding='utf-8')
    records = []
    for name in sorted(named):
        data = (target_lib / name).read_bytes()
        records.append(dict(name=name, bytes=len(data), sha256=hashlib.sha256(data).hexdigest()))
    (REPO / 'tools/dependencies/binaries.json').write_text(json.dumps(records, indent=2) + '\n', encoding='utf-8')
    print('Installed', len(records), 'libraries; backup:', backup)


if __name__ == '__main__':
    main()
