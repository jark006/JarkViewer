"""开发验证入口：static / release / smoke；报告和运行副本始终放在 TEMP。"""

import argparse
import ast
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from urllib.parse import unquote, urlsplit

REPO = Path(__file__).resolve().parent.parent
SMOKE_FLAGS = ("cache", "spectrum", "sort", "resample", "packed-image", "compare", "navigation", "color")
PS_PARSE = r"""
$ErrorActionPreference = 'Stop'
[Console]::InputEncoding = [Text.UTF8Encoding]::new($false)
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$paths = [Console]::In.ReadToEnd() | ConvertFrom-Json
$failed = $false
foreach ($path in $paths) {
    $tokens = $null
    $errors = $null
    $null = [System.Management.Automation.Language.Parser]::ParseFile($path, [ref]$tokens, [ref]$errors)
    foreach ($parseError in $errors) {
        Write-Output "$($path):$($parseError.Extent.StartLineNumber): $($parseError.Message)"
        $failed = $true
    }
}
if ($failed) { exit 1 }
Write-Output "PowerShell syntax: $($paths.Count) files"
"""


def powershell_file(path):
    # PowerShell 的管道输出编码不应依赖调用者的本机控制台代码页。
    literal = str(path).replace("'", "''")
    return ["pwsh", "-NoProfile", "-NonInteractive", "-Command",
            "[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false); "
            f"& '{literal}'; exit $LASTEXITCODE"]


def markdown_text(text):
    """只检查正文链接；示例代码中的 Markdown 不参与链接检查。"""
    text = re.sub(r"(?ms)^\s*(`{3,}|~{3,})[^\n]*\n.*?^\s*\1\s*$", "", text)
    return re.sub(r"(`+).*?\1", "", text)


def heading_ids(text):
    counts = {}
    result = set()
    # 保留标题中代码的文字，符合 GitHub 的自动锚点规则。
    text = re.sub(r"(?ms)^\s*(`{3,}|~{3,})[^\n]*\n.*?^\s*\1\s*$", "", text)
    for match in re.finditer(r"(?m)^#{1,6}\s+(.+?)\s*#*\s*$", text):
        title = re.sub(r"<[^>]+>", "", match[1]).strip().lower()
        slug = re.sub(r"[^\w\- ]", "", title).replace(" ", "-")
        index = counts.get(slug, 0)
        counts[slug] = index + 1
        result.add(f"{slug}-{index}" if index else slug)
    return result


def check_repository(root):
    """不导入测试模块，不访问第三方源码，也不产生字节码缓存。"""
    errors = []
    scripts = sorted((root / "tools").rglob("*.py"))
    documents = sorted((root / "docs").rglob("*.md")) + sorted(root.glob("*.md"))
    documents += sorted((root / "tools").glob("*.md"))
    documents += sorted((root / ".github").glob("*.md"))
    for path in scripts:
        try:
            ast.parse(path.read_text(encoding="utf-8-sig"), filename=str(path))
        except (SyntaxError, UnicodeError) as error:
            errors.append(f"{path.relative_to(root)}: {error}")
    for path in sorted((root / "tools/dependencies").rglob("*.json")):
        try:
            json.loads(path.read_text(encoding="utf-8-sig"))
        except (ValueError, UnicodeError) as error:
            errors.append(f"{path.relative_to(root)}: {error}")
    anchors = {}
    for path in documents:
        text = markdown_text(path.read_text(encoding="utf-8-sig"))
        links = re.findall(r"\]\(\s*(?:<([^>]+)>|([^\s)]+))(?:\s+\"[^\"]*\")?\s*\)", text)
        links += re.findall(r"(?m)^\s*\[[^\]]+\]:\s*(?:<([^>]+)>|([^\s]+))", text)
        for bracketed, plain in links:
            link = bracketed or plain
            url = urlsplit(link)
            if url.scheme or url.netloc:
                continue
            target = (path.parent / unquote(url.path)).resolve() if url.path else path
            if not target.is_relative_to(root.resolve()) or not target.exists():
                errors.append(f"{path.relative_to(root)}: 链接目标不存在或越出仓库: {link}")
            elif url.fragment and target.suffix.lower() == ".md":
                if target not in anchors:
                    anchors[target] = heading_ids(target.read_text(encoding="utf-8-sig"))
                if unquote(url.fragment) not in anchors[target]:
                    errors.append(f"{path.relative_to(root)}: 标题锚点不存在: {link}")
    return errors, len(scripts), len(documents)


def probe_problem(report):
    if not report.is_file():
        return "未生成探针报告"
    text = report.read_text(encoding="utf-8-sig")
    if not text.strip():
        return "探针报告为空"
    # “跳过预取”等成功断言描述不代表用例被跳过，只识别状态行和失败汇总。
    status = r"(?mi)^\s*(?:\[\s*(?:FAIL(?:ED)?|SKIP(?:PED)?|跳过)\s*\]|FAIL(?:ED)?\b|SKIP(?:PED)?\b|跳过)"
    summary = r"(?i)\b[1-9]\d*\s+failed\b|[1-9]\d*\s*失败"
    if re.search(status, text) or re.search(summary, text):
        return "探针报告包含失败或跳过项，请检查原始报告"
    if not re.search(r"(?mi)^\s*(?:\[ok\]|PASS\b)", text):
        return "探针报告没有成功断言"
    return None


class Validation:
    def __init__(self, root, output, profile):
        self.root = root
        self.output = output
        self.report = {"schema_version": 1, "profile": profile,
                       "started": datetime.now(timezone.utc).isoformat(),
                       "python": sys.version, "steps": [], "passed": False}

    def save(self):
        (self.output / "report.json").write_text(
            json.dumps(self.report, ensure_ascii=False, indent=2), encoding="utf-8")

    def run(self, name, argv, timeout=180, input_text=None, probe_report=None, cwd=None):
        argv = list(map(str, argv))
        log = self.output / f"{name}.log"
        row = {"name": name, "command": argv, "log": str(log), "passed": False}
        started = time.monotonic()
        print(f"RUN {name}", flush=True)
        try:
            with log.open("wb") as stream:
                with subprocess.Popen(argv, cwd=cwd or self.root,
                                      stdin=subprocess.PIPE if input_text is not None else None,
                                      encoding="utf-8" if input_text is not None else None,
                                      stdout=stream, stderr=subprocess.STDOUT,
                                      creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
                    row["pid"] = process.pid
                    try:
                        process.communicate(input=input_text, timeout=timeout)
                    except subprocess.TimeoutExpired:
                        # 只终止本阶段拥有的进程树，避免 pwsh 超时后 MSBuild 继续运行。
                        if sys.platform == "win32":
                            try:
                                subprocess.run(["taskkill", "/PID", str(process.pid), "/T", "/F"],
                                               stdout=stream, stderr=subprocess.STDOUT, timeout=30)
                            except (OSError, subprocess.TimeoutExpired):
                                pass
                        process.kill()
                        process.communicate(timeout=30)
                        raise
            row["exit_code"] = process.returncode
            if probe_report:
                row["probe_report"] = str(probe_report)
                row["error"] = probe_problem(probe_report)
            row["passed"] = process.returncode == 0 and not row.get("error")
        except (OSError, subprocess.TimeoutExpired, UnicodeError) as error:
            row["error"] = str(error)
        row["seconds"] = round(time.monotonic() - started, 2)
        self.report["steps"].append(row)
        self.save()
        print(f"{'PASS' if row['passed'] else 'FAIL'} {name} ({row['seconds']}s)", flush=True)
        if not row["passed"]:
            print(row.get("error") or f"退出码: {row.get('exit_code')}", flush=True)
            print(log.read_text(encoding="utf-8", errors="replace")[-6000:], flush=True)
        return row["passed"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", choices=("static", "release", "smoke"), default="static")
    parser.add_argument("--out", type=Path, help="TEMP 下尚不存在的报告目录，默认自动创建")
    args = parser.parse_args(argv)
    temp = Path(tempfile.gettempdir()).resolve()
    if args.out:
        output = args.out.resolve()
        if not output.is_relative_to(temp) or output.is_relative_to(REPO):
            parser.error("--out 必须是系统 TEMP 下的独立目录")
        try:
            output.mkdir(parents=True, exist_ok=False)
        except OSError as error:
            parser.error(f"无法创建新的报告目录: {error}")
    else:
        output = Path(tempfile.mkdtemp(prefix="jv-validate-"))
    print(f"Reports: {output}", flush=True)
    validation = Validation(REPO, output, args.profile)
    validation.save()
    try:
        for field, command in (("git_head", ["git", "rev-parse", "HEAD"]),
                               ("git_status", ["git", "status", "--short"]),
                               ("pwsh", ["pwsh", "-NoProfile", "-Command", "$PSVersionTable.PSVersion.ToString()"])):
            validation.report[field] = subprocess.check_output(
                command, cwd=REPO, text=True, encoding="utf-8", timeout=30).strip()
        errors, scripts, documents = check_repository(REPO)
        (output / "repository.log").write_text("\n".join(errors) or
            f"Python syntax: {scripts} files; Markdown links: {documents} files", encoding="utf-8")
        validation.report["steps"].append({"name": "repository", "passed": not errors,
                                            "log": str(output / "repository.log")})
        validation.save()
        if errors:
            print("\n".join(errors), flush=True)
            return 1
        ps_scripts = sorted(REPO.glob("*.ps1")) + sorted((REPO / "tools").rglob("*.ps1"))
        commands = [
            ("powershell-syntax", ["pwsh", "-NoProfile", "-NonInteractive", "-Command", PS_PARSE],
             json.dumps(list(map(str, ps_scripts)))),
            ("project-files", [sys.executable, "-I", "-X", "utf8", REPO / "tools/gen_vs_project_files.py", "--check"], None),
            ("source-invariants", powershell_file(REPO / "tools/check_source_invariants.ps1"), None),
            ("workflow-tests", [sys.executable, "-I", "-X", "utf8", REPO / "tools/test_dev_workflow.py"], None),
        ]
        for name, command, input_text in commands:
            if not validation.run(name, command, input_text=input_text):
                return 1
        if args.profile != "static":
            libraries = json.loads((REPO / "tools/dependencies/binaries.json").read_text(encoding="utf-8"))
            missing = [item["name"] for item in libraries if not (REPO / "JarkViewer/lib" / item["name"]).is_file()]
            if missing:
                raise RuntimeError("缺少静态库，请按 docs/build.md 恢复匹配依赖: " + ", ".join(missing))
            if not validation.run("release-build", powershell_file(REPO / "buildRelease.ps1"), timeout=1800):
                return 1
            exe = REPO / "x64/Release/JarkViewer.exe"
            with exe.open("rb") as stream:
                validation.report["executable_sha256"] = hashlib.file_digest(stream, "sha256").hexdigest()
        if args.profile == "smoke":
            app = output / "app"
            app.mkdir()
            isolated = app / "JarkViewer.exe"
            shutil.copy2(exe, isolated)
            for name in SMOKE_FLAGS:
                report = output / f"probe-{name}.txt"
                if not validation.run(f"probe-{name}", [isolated, "--probe", f"--{name}-test", "--out", report],
                                      probe_report=report, cwd=app):
                    return 1
        validation.report["passed"] = True
        return 0
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        validation.report["error"] = str(error)
        print(f"FAIL {error}", flush=True)
        return 1
    finally:
        validation.save()
        print(f"{'PASS' if validation.report['passed'] else 'FAIL'} {args.profile}; report: {output / 'report.json'}", flush=True)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    raise SystemExit(main())
