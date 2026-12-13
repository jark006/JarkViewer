#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""检查字幕解析器最终会显示的文字，并标记疑似字段泄漏和文件名未配对。"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def parse_dump(text: str) -> list[dict]:
    results: list[dict] = []
    current: dict | None = None
    current_track: dict | None = None
    for line in text.splitlines():
        fields = line.split("\t")
        if fields[0] == "FILE" and len(fields) >= 2:
            current = {"path": fields[1], "tracks": [], "error": None}
            results.append(current)
            current_track = None
        elif fields[0] == "TRACK" and len(fields) == 5 and current is not None:
            current_track = {"index": int(fields[1]), "selected": fields[2] == "1",
                             "name": fields[3], "declared_count": int(fields[4]), "cues": []}
            current["tracks"].append(current_track)
        elif fields[0] == "ERROR" and current is not None:
            current["error"] = "\t".join(fields[1:])
        elif fields[0] == "CUE" and len(fields) == 4 and current is not None and current_track is not None:
            try:
                start, end = int(fields[1]), int(fields[2])
            except ValueError:
                current["error"] = f"损坏的时间字段: {line}"
                continue
            current_track["cues"].append((start, end, fields[3].replace("\\n", "\n")))
        elif fields[0] == "CUE" and len(fields) == 5 and current is not None:
            track_index = int(fields[1])
            current_track = next((t for t in current["tracks"] if t["index"] == track_index), None)
            if current_track is None:
                current["error"] = f"字幕轨不存在: {line}"
                continue
            try:
                start, end = int(fields[2]), int(fields[3])
            except ValueError:
                current["error"] = f"损坏的时间字段: {line}"
                continue
            current_track["cues"].append((start, end, fields[4].replace("\\n", "\n")))
    return results


def format_time(ms: int) -> str:
    hours, remainder = divmod(ms, 3_600_000)
    minutes, remainder = divmod(remainder, 60_000)
    seconds, millis = divmod(remainder, 1000)
    return f"{hours:02}:{minutes:02}:{seconds:02}.{millis:03}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=Path("x64/Release/JarkViewer.exe"),
                        help="构建好的播放器 exe")
    parser.add_argument("--folder", type=Path, required=True, help="包含视频与字幕的目录")
    parser.add_argument("--out", type=Path, help="检查报告路径，默认写入 TEMP")
    args = parser.parse_args()

    exe = args.exe.resolve()
    folder = args.folder.resolve()
    if not exe.is_file():
        parser.error(f"播放器 exe 不存在: {exe}")
    if not folder.is_dir():
        parser.error(f"目录不存在: {folder}")

    subtitle_exts = {".srt", ".ass", ".ssa"}
    video_exts = {".mp4", ".mkv", ".mov", ".avi", ".webm", ".m4v", ".ts", ".mpeg", ".mpg"}
    files = sorted((p for p in folder.iterdir() if p.is_file() and p.suffix.lower() in subtitle_exts),
                   key=lambda p: p.name.casefold())
    videos = sorted((p for p in folder.iterdir() if p.is_file() and p.suffix.lower() in video_exts),
                    key=lambda p: p.name.casefold())
    if not files:
        parser.error(f"目录中没有 SRT / ASS / SSA 字幕: {folder}")

    report_path = args.out.resolve() if args.out else Path(tempfile.gettempdir()) / "JarkViewer-subtitle-review.txt"
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path = report_path.with_suffix(report_path.suffix or ".txt")
    with tempfile.NamedTemporaryFile(prefix="jark-subtitle-dump-", suffix=".txt", delete=False) as raw:
        raw_path = Path(raw.name)
    try:
        command = [str(exe), "--probe", "--subtitle-dump", *(str(path) for path in files)]
        if videos:
            command += ["--subtitle-dump-media", *(str(path) for path in videos)]
        command += ["--out", str(raw_path)]
        completed = subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=False)
        if not raw_path.exists() or raw_path.stat().st_size == 0:
            diagnostic = completed.stderr.decode("utf-8", errors="replace")
            print(f"字幕解析器没有生成报告，退出码 {completed.returncode}\n{diagnostic}", file=sys.stderr)
            return completed.returncode or 1
        dump = raw_path.read_text(encoding="utf-8", errors="replace")
    finally:
        raw_path.unlink(missing_ok=True)

    results = parse_dump(dump)
    by_stem = {video.stem.casefold(): video for video in videos}
    embedded_by_stem = {
        Path(result["path"]).stem.casefold(): result["tracks"]
        for result in results if Path(result["path"]).suffix.lower() in video_exts
    }
    paired: set[str] = set()
    warnings: list[str] = []
    if completed.returncode != 0:
        warnings.append(f"播放器解析器返回退出码 {completed.returncode}，请检查报告中的逐文件错误")
    suspect_prefix = re.compile(r"^\s*\d+\s*,\s*\d+\s*,\s*[^,]+\s*,\s*\d+\s*,\s*\d+\s*,\s*\d+\s*,")
    suspect_drawing = re.compile(r"^\s*(?:m|n|l|b|s|p|c)\s+-?\d+(?:\s+-?\d+){1,}", re.IGNORECASE)
    displayed = 0
    track_count = 0
    lines = [f"字幕解析检查报告", f"目录: {folder}", f"字幕文件: {len(files)}，视频文件: {len(videos)}", ""]

    for result in results:
        path = Path(result["path"])
        is_video = path.suffix.lower() in video_exts
        video = None if is_video else by_stem.get(path.stem.casefold())
        extra_dot_match = False
        if video is None and path.stem.endswith("."):
            video = by_stem.get(path.stem[:-1].casefold())
            extra_dot_match = video is not None
        if video:
            paired.add(video.stem.casefold())
        lines.append(f"## {path.name}")
        if is_video:
            lines.append("来源: 媒体容器内嵌字幕（与播放器同一套解码器）")
        elif video:
            if extra_dot_match:
                lines.append(f"对应视频: {video.name}（字幕文件名多一个句点，播放器使用兼容回退匹配）")
                warnings.append(f"字幕名多一个句点，已由播放器兼容加载: {path.name}")
            else:
                lines.append(f"对应视频: {video.name}")
            if embedded_by_stem.get(video.stem.casefold()):
                lines.append("自动选择: 此视频有内嵌字幕，播放器按优先级使用内嵌轨，不会加载该外置文件")
            else:
                lines.append("自动选择: 未发现内嵌轨时，播放器会加载此同名外置字幕")
        else:
            if videos:
                lines.append("对应视频: 未找到严格同主文件名的视频，播放器不会自动选中此字幕")
                warnings.append(f"字幕文件未按同名规则配对: {path.name}")
            else:
                lines.append("对应视频: 此目录未包含视频文件")
        if result["error"]:
            lines.append(f"解析失败: {result['error']}")
            warnings.append(f"字幕无法解析: {path.name}")
            lines.append("")
            continue
        if not result["tracks"]:
            lines.append("解析失败: 未返回字幕轨")
            warnings.append(f"字幕没有解析出轨道: {path.name}")
        for track in result["tracks"]:
            track_count += 1
            cues = track["cues"]
            displayed += len(cues)
            selected_label = "，播放器默认选择" if is_video and track["selected"] else "（外置文本解析）" if not is_video else ""
            lines.append(f"字幕轨 {track['index'] + 1}: {track['name']}，{len(cues)} 条{selected_label}")
            if len(cues) != track["declared_count"]:
                warnings.append(f"报告条数不一致: {path.name} / {track['name']}")
            previous_start = -1
            for index, (start, end, cue_text) in enumerate(cues, 1):
                lines.append(f"{index:04} [{format_time(start)} --> {format_time(end)}] {cue_text}")
                if not cue_text.strip():
                    warnings.append(f"空字幕: {path.name} / {track['name']} 第 {index} 条")
                if end <= start or start < 0:
                    warnings.append(f"时间范围异常: {path.name} / {track['name']} 第 {index} 条 ({start}..{end})")
                if start < previous_start:
                    warnings.append(f"时间顺序回退: {path.name} / {track['name']} 第 {index} 条")
                previous_start = start
                if suspect_prefix.search(cue_text):
                    warnings.append(f"疑似 ASS 元数据泄漏: {path.name} / {track['name']} 第 {index} 条: {cue_text[:100]}")
                if suspect_drawing.search(cue_text) or "{\\p" in cue_text:
                    warnings.append(f"疑似 ASS 绘图指令泄漏: {path.name} / {track['name']} 第 {index} 条: {cue_text[:100]}")
                if cue_text.startswith(","):
                    warnings.append(f"疑似 ASS 空字段分隔符泄漏: {path.name} / {track['name']} 第 {index} 条: {cue_text[:100]}")
        lines.append("")

    for video in videos:
        if video.stem.casefold() not in paired:
            expected = next((video.with_suffix(ext) for ext in (".srt", ".ass", ".ssa")
                             if video.with_suffix(ext).is_file()), None)
            if expected is None:
                weird = [p.name for p in files if p.stem.rstrip(".").casefold() == video.stem.casefold()]
                if weird:
                    warnings.append(f"视频 {video.name} 有疑似多一个句点的字幕名: {', '.join(weird)}")

    lines += ["## 检查摘要", f"解析字幕轨数: {track_count}", f"实际解析字幕数: {displayed}"]
    if warnings:
        lines.append(f"发现 {len(warnings)} 项需关注:")
        lines.extend(f"- {warning}" for warning in warnings)
    else:
        lines.append("未发现空字幕、异常时间戳、字段泄漏或未配对字幕。")
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"已检查 {len(videos)} 个视频和 {len(files)} 个字幕文件，共解析 {track_count} 条字幕轨、{displayed} 条字幕。")
    print(f"报告: {report_path}")
    if warnings:
        print(f"需关注: {len(warnings)} 项")
        for warning in warnings:
            print(f"- {warning}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
