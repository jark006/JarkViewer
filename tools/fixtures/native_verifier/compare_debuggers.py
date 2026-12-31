"""用同一个库压力二进制对照旧/新 cdb 和无调试器；不把旧工具异常算成库缺陷。

先运行 test_native_verifier.py，再传其 metadata.json 和待评估的旧 cdb。
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tempfile
import uuid

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from test_native_verifier import Runner, default_cdb, file_version


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metadata", type=Path, required=True)
    parser.add_argument("--old-cdb", type=Path, required=True)
    parser.add_argument("--current-cdb", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    metadata = json.loads(args.metadata.read_text(encoding="utf-8"))
    source = Path(metadata["library_fixture"])
    if hashlib.sha256(source.read_bytes()).hexdigest() != metadata["library_fixture_sha256"]:
        parser.error("library fixture differs from the recorded build")
    root = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="jv-native-tool-control-"))
    if not root.is_relative_to(Path(tempfile.gettempdir()).resolve()):
        parser.error("--out must be inside TEMP")
    if args.out:
        root.mkdir(parents=True, exist_ok=False)
    print("Reports:", root, flush=True)
    exe = root / ("jv-native-" + uuid.uuid4().hex + ".exe")
    shutil.copy2(source, exe)
    shutil.copy2(source.with_suffix(".pdb"), root / source.with_suffix(".pdb").name)
    current = args.current_cdb or default_cdb()
    runner = Runner(root, Path(metadata["tools"]["verifier"]), args.old_cdb, "*")
    control = dict(sha256=metadata["library_fixture_sha256"], old_cdb=str(args.old_cdb),
                   old_version=file_version(args.old_cdb), current_cdb=str(current), current_version=file_version(current))
    (root / "metadata.json").write_text(json.dumps(control, indent=2), encoding="utf-8")
    try:
        runner.configure(exe)
        for index in range(3):
            runner.run(f"old-{index}", exe, [])
        runner.cdb = current
        for index in range(4):
            runner.run(f"current-{index}", exe, [])
        for index in range(2):
            runner.run(f"plain-{index}", exe, [], debugger=False)
    finally:
        runner.cleanup()
    # The old tool is under evaluation. Preserve its failures; current/plain/cleanup must pass.
    return 0 if all(row["ok"] for row in runner.rows if not row["name"].startswith("old-")) else 1


if __name__ == "__main__":
    sys.exit(main())
