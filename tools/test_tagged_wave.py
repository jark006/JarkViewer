"""ID3-prefixed WAVE compatibility, bounds, seeking and read-only real input.

Run with python -I; generated media, executable copies and reports stay in TEMP.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def tag(version=3, footer=False, payload=b"\0" * 41):
    size = len(payload)
    header = b"ID3" + bytes((version, 0, 0x10 if footer else 0)) + bytes(
        (size >> shift) & 127 for shift in (21, 14, 7, 0))
    return header + payload + (b"3DI" + header[3:] if footer else b"")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"))
    parser.add_argument("--real-file", type=Path)
    args = parser.parse_args()
    root = Path(tempfile.mkdtemp(prefix="jv-tagged-wave-"))
    exe = root / "JarkViewer.exe"
    shutil.copy2(args.exe, exe)
    report = dict(sha256=hashlib.sha256(exe.read_bytes()).hexdigest(), checks=[])
    real_hash = hashlib.sha256(args.real_file.read_bytes()).hexdigest() if args.real_file else None

    def run(command, timeout=180):
        return subprocess.run(list(map(str, command)), cwd=root, capture_output=True,
                              timeout=timeout, creationflags=subprocess.CREATE_NO_WINDOW)

    def check(name, passed, **details):
        report["checks"].append(dict(name=name, passed=bool(passed), **details))
        print(f"{'PASS' if passed else 'FAIL'} {name}: {details}", flush=True)

    def decoded_audio(result, text):
        # The generic probe also checks the image loader, which intentionally
        # rejects standalone audio. Exit 1 is expected there; validate its full
        # media section and reject crashes or empty audio output.
        samples = re.search(r"\), (\d+) audio samples in", text)
        return result.returncode in (0, 1) and "audio=true" in text and samples and int(samples[1]) > 0

    try:
        for codec, encoding in (("pcm", "pcm_s16le"), ("mp3", "libmp3lame")):
            plain = root / f"plain-{codec}.wav"
            generated = run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i",
                             "sine=frequency=660:sample_rate=48000:duration=12", "-ac", "2",
                             "-c:a", encoding, plain])
            if generated.returncode:
                raise RuntimeError(generated.stderr.decode(errors="replace"))
            wave = plain.read_bytes()
            cases = {f"plain-{codec}": wave}
            for version in (2, 3, 4):
                cases[f"id3v2{version}-{codec}"] = tag(version) + wave
            cases[f"footer-{codec}"] = tag(4, True) + wave
            cases[f"chained-{codec}"] = tag(3) + tag(4, True) + wave
            for name, data in cases.items():
                file = root / f"{name}.mp3"  # codec/container must come from content
                file.write_bytes(data)
                out = root / f"{name}.txt"
                result = run([exe, "--probe", file, "--full", "--out", out])
                text = out.read_text(encoding="utf-8")
                check(f"{name}: decode", decoded_audio(result, text))

        bad_cases = {"truncated-header": b"ID3\3\0\0",
                     "oversized-tag": b"ID3\3\0\0\x7f\x7f\x7f\x7fRIFF\0\0\0\0WAVE",
                     "bad-synchsafe": b"ID3\3\0\0\x80\0\0\0RIFF\0\0\0\0WAVE"}
        for name, data in bad_cases.items():
            file = root / f"{name}.mp3"
            file.write_bytes(data)
            result = run([exe, "--probe", file, "--out", root / f"{name}.txt"])
            check(f"{name}: rejects without crash", result.returncode == 1)

        state_inputs = [root / "id3v23-pcm.mp3", root / "id3v23-mp3.mp3", root / "footer-mp3.mp3"]
        if args.real_file:
            out = root / "real-decode.txt"
            result = run([exe, "--probe", args.real_file.resolve(), "--full", "--out", out])
            check("real file: decode", decoded_audio(result, out.read_text(encoding="utf-8")))
            state_inputs.append(args.real_file.resolve())
        out = root / "state.txt"
        result = run([exe, "--probe", "--video-test", *state_inputs, "--out", out])
        text = out.read_text(encoding="utf-8")
        check("pause/seek/scrub/EOF state machine", result.returncode == 0 and
              "0 failed, 0 skipped" in text, summary=text.strip().splitlines()[-1])
    finally:
        if args.real_file:
            check("real input unchanged", hashlib.sha256(args.real_file.read_bytes()).hexdigest() == real_hash,
                  sha256=real_hash)
        (root / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Report: {root / 'report.json'}", flush=True)
    return 0 if report["checks"] and all(x["passed"] for x in report["checks"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
