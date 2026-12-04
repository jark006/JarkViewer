"""Read-only music corpus audit: complete decode, reference counts and player state.

python -I tools/test_music_corpus.py D:/CloudMusic
Independent full decodes use two workers; actual audio/seek checks run serially
and muted. All executable copies, logs and reports stay in TEMP.
"""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
import hashlib
import html
import json
from pathlib import Path
import re
import random
import secrets
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.stdout.reconfigure(encoding="utf-8")
REPO = Path(__file__).resolve().parent.parent
FLAGS = subprocess.CREATE_NO_WINDOW


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("corpus", type=Path)
    parser.add_argument("--exe", type=Path, default=REPO / "x64/Release/JarkViewer.exe")
    parser.add_argument("--workers", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--sample", type=int, help="randomly choose this many audio files")
    parser.add_argument("--seed", type=int, help="reproduce a recorded random sample")
    args = parser.parse_args()
    corpus = args.corpus.resolve(strict=True)
    root = Path(tempfile.mkdtemp(prefix="jv-music-corpus-"))
    (root / "app").mkdir()
    (root / "cases").mkdir()
    exe = root / "app/JarkViewer.exe"
    shutil.copy2(args.exe, exe)
    print(f"Reports: {root}", flush=True)
    listing = subprocess.run(["rg", "--files", "--hidden", "--no-ignore", str(corpus)],
                             capture_output=True, check=True, creationflags=FLAGS)
    paths = sorted(Path(line) for line in listing.stdout.decode("utf-8").splitlines())
    available_files = len(paths)
    seed = None
    if args.sample is not None:
        audio_extensions = {".aac", ".ac3", ".aif", ".aiff", ".amr", ".ape", ".au", ".caf", ".dsf",
                            ".dts", ".flac", ".m4a", ".m4b", ".mka", ".mp2", ".mp3", ".mpc", ".oga",
                            ".ogg", ".opus", ".tak", ".tta", ".w64", ".wav", ".wma", ".wv"}
        paths = [path for path in paths if path.suffix.lower() in audio_extensions]
        if args.sample <= 0 or args.sample > len(paths):
            parser.error(f"--sample must be between 1 and {len(paths)} eligible audio files")
        eligible_files = len(paths)
        seed = args.seed if args.seed is not None else secrets.randbits(64)
        paths = sorted(random.Random(seed).sample(paths, args.sample))
        print(f"Random sample: {len(paths)}/{eligible_files} audio files, seed={seed}", flush=True)
    else:
        eligible_files = len(paths)
    rows = []
    for index, path in enumerate(paths):
        stat = path.stat()
        rows.append(dict(index=index, path=str(path), relative=str(path.relative_to(corpus)),
                         bytes=stat.st_size, mtime_ns=stat.st_mtime_ns, sha256_before=digest(path)))
    write_json(root / "inventory.json", rows)
    write_json(root / "metadata.json", dict(source=str(corpus), executable=str(args.exe.resolve()),
               executable_sha256=digest(exe), files=len(rows), bytes=sum(x["bytes"] for x in rows),
               decode_workers=args.workers, timeout_seconds=args.timeout, audio_checks="serial, muted",
               available_files=available_files, eligible_audio_files=eligible_files, sample=args.sample, seed=seed,
               gui="not exercised; no foreground or mouse manipulation"))
    print(f"Inventory: {len(rows)} files, {sum(x['bytes'] for x in rows)} bytes", flush=True)

    def probe(row, mode):
        directory = root / "cases" / f"{row['index']:03}"
        directory.mkdir(exist_ok=True)
        report = directory / f"{mode}.txt"
        command = [str(exe), "--probe"]
        command += ["--full"] if mode == "decode" else [f"--{mode}-test"]
        command += [row["path"], "--out", str(report)]
        started = time.monotonic()
        result = dict(report=str(report.relative_to(root)))
        with (directory / f"{mode}.log").open("wb") as log:
            try:
                process = subprocess.run(command, cwd=root, stdout=log, stderr=subprocess.STDOUT,
                                         timeout=args.timeout, creationflags=FLAGS)
                text = report.read_text(encoding="utf-8-sig") if report.exists() else ""
                result.update(exit=process.returncode, seconds=round(time.monotonic()-started, 3))
                if mode == "decode":
                    # Generic probe also checks the image loader, which rejects audio.
                    # Validate the complete media output and reject abnormal exits.
                    match = re.search(r"\), (\d+) audio samples in (\d+) chunks \(last (\d+)ms", text)
                    result["ok"] = process.returncode in (0, 1) and "audio=true" in text and bool(match) and int(match[1]) > 0
                    if match:
                        result.update(samples=int(match[1]), chunks=int(match[2]), last_pts_ms=int(match[3]))
                    duration = re.search(r"dur=(\d+)ms", text)
                    if duration:
                        result["duration_ms"] = int(duration[1])
                else:
                    result["ok"] = process.returncode == 0 and "[FAIL]" not in text and "[ok]" in text
                    if mode == "video":
                        result["ok"] = result["ok"] and "0 failed, 0 skipped" in text
                    result.update(assertions=text.count("[ok]"), failures=[line for line in text.splitlines() if "FAIL" in line])
                    result["summary"] = next((line for line in reversed(text.splitlines()) if line.startswith("----")), "")
            except subprocess.TimeoutExpired:
                result.update(ok=False, error="timeout", exit=None)
            except OSError as error:
                result.update(ok=False, error=str(error), exit=None)
        return result

    def decode(row):
        row = dict(row)
        directory = root / "cases" / f"{row['index']:03}"
        directory.mkdir(exist_ok=True)
        metadata = subprocess.run(["ffprobe", "-v", "error", "-show_entries",
            "format=format_name,duration:stream=index,codec_type,codec_name,sample_rate,channels:stream_disposition=attached_pic",
            "-of", "json", row["path"]], capture_output=True, timeout=args.timeout, creationflags=FLAGS)
        if metadata.returncode:
            row.update(reference_ok=False, reference_error=metadata.stderr.decode("utf-8", errors="replace"))
        else:
            info = json.loads(metadata.stdout)
            row["reference"] = info
            write_json(directory / "reference.json", info)
            samples = 0
            timer = None
            with (directory / "reference-decode.log").open("wb") as log:
                process = subprocess.Popen(["ffmpeg", "-v", "error", "-i", row["path"], "-map", "0:a:0",
                    "-ar", "48000", "-ac", "2", "-f", "s16le", "-"], stdout=subprocess.PIPE,
                    stderr=log, creationflags=FLAGS)
                timer = threading.Timer(args.timeout, process.kill)
                timer.start()
                try:
                    while chunk := process.stdout.read(262144):
                        samples += len(chunk)
                    process.wait()
                finally:
                    timer.cancel()
                    process.stdout.close()
                    if process.poll() is None:
                        process.kill()
                        process.wait()
                row.update(reference_ok=process.returncode == 0 and samples > 0,
                           reference_samples=samples // 4, reference_exit=process.returncode)
        row["decode"] = probe(row, "decode")
        # One MP3 frame/resampling tail can differ between FFmpeg versions; a
        # 100ms absolute tolerance still catches truncated or incomplete decoding.
        if row.get("reference_samples") and row["decode"].get("samples"):
            delta = abs(row["reference_samples"] - row["decode"]["samples"])
            row.update(sample_delta=delta, complete_decode=delta <= 4800)
        else:
            row["complete_decode"] = False
        row["decode_ok"] = bool(row.get("reference_ok") and row["decode"]["ok"] and row["complete_decode"])
        return row

    results = []
    with ThreadPoolExecutor(max_workers=args.workers) as pool:
        futures = {pool.submit(decode, row): row for row in rows}
        for future in as_completed(futures):
            try:
                row = future.result()
            except Exception as error:
                row = dict(futures[future], decode_ok=False, error=str(error))
                out = root / "cases" / f"{row['index']:03}" / "decode-error.txt"
                out.parent.mkdir(exist_ok=True)
                out.write_text(str(error), encoding="utf-8")
                row["decode"] = dict(ok=False, exit=None, error=str(error), report=str(out.relative_to(root)))
            results.append(row)
            results.sort(key=lambda x: x["index"])
            write_json(root / "results.json", results)
            print(f"Decode {len(results)}/{len(rows)} {'PASS' if row['decode_ok'] else 'FAIL'} {row['relative']}", flush=True)

    for index, row in enumerate(results):
        # Exercise every original input, including any file whose full decode failed.
        row["audio"] = probe(row, "audio")
        row["state"] = probe(row, "video")
        row["ok"] = row["decode_ok"] and row["audio"]["ok"] and row["state"]["ok"]
        write_json(root / "results.json", results)
        print(f"Player {index+1}/{len(rows)} {'PASS' if row['ok'] else 'FAIL'} {row['relative']}", flush=True)

    changed = []
    for row in results:
        path = Path(row["path"])
        try:
            row["sha256_after"] = digest(path)
            row["source_unchanged"] = row["sha256_after"] == row["sha256_before"] and path.stat().st_mtime_ns == row["mtime_ns"]
        except OSError as error:
            row.update(sha256_after=None, source_unchanged=False, source_error=str(error))
        if not row["source_unchanged"]:
            changed.append(row["relative"])
    summary = dict(files=len(rows), passed=sum(x["ok"] for x in results),
                   full_decode_passed=sum(x["decode_ok"] for x in results),
                   audio_passed=sum(x["audio"]["ok"] for x in results),
                   state_passed=sum(x["state"]["ok"] for x in results),
                   state_assertions=sum(x["state"].get("assertions", 0) for x in results),
                   actual_formats=dict(Counter(x.get("reference", {}).get("format", {}).get("format_name", "unknown") for x in results)),
                   failed=[x["relative"] for x in results if not x["ok"]], changed_sources=changed,
                   gui_exercised=False)
    write_json(root / "results.json", results)
    write_json(root / "summary.json", summary)
    body = []
    for row in results:
        def cell(name):
            item = row[name]
            return f'<a href="{item["report"].replace(chr(92), "/")}">{"通过" if item["ok"] else "失败"}</a>'
        body.append(f'<tr><td>{row["index"]+1}</td><td>{html.escape(row["relative"])}</td>'
                    f'<td>{html.escape(row.get("reference",{}).get("format",{}).get("format_name","unknown"))}</td>'
                    f'<td>{"通过" if row["decode_ok"] else "失败"} · {cell("decode")}</td>'
                    f'<td>{cell("audio")}</td><td>{cell("state")}</td>'
                    f'<td>{"未变化" if row["source_unchanged"] else "变化"}</td></tr>')
    (root / "report.html").write_text('<!doctype html><meta charset="utf-8"><title>JarkViewer 音乐语料报告</title>'
        '<style>body{font:15px system-ui;margin:24px}td,th{padding:8px;text-align:left}table{border-collapse:collapse}tr{border-bottom:1px solid #ddd}</style>'
        f'<h1>音乐语料测试：{summary["passed"]}/{summary["files"]} 通过</h1>'
        '<p>所有文件完整解码，与 FFmpeg 48kHz 双声道样本数对照（容许 100ms 尾部差异）；音频输出和状态机串行静音测试。'
        '界面视觉与鼠标交互未覆盖。</p><p><a href="summary.json">汇总</a> · <a href="metadata.json">程序及配置</a> · <a href="results.json">逐文件结果和哈希</a></p>'
        '<table><tr><th>#</th><th>文件</th><th>实际容器</th><th>完整解码</th><th>音频输出</th><th>播放状态</th><th>原文件</th></tr>'
        + ''.join(body) + '</table>', encoding="utf-8")
    print(json.dumps(summary, ensure_ascii=False), flush=True)
    print(f"Report: {root / 'report.html'}", flush=True)
    return int(not rows or bool(changed) or summary["passed"] != len(rows))


if __name__ == "__main__":
    raise SystemExit(main())
