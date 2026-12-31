"""验证流程的失败传播、报告判定和文档检查；只使用标准库和 TEMP。"""

import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location("validate", Path(__file__).with_name("validate.py"))
validate = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(validate)


class WorkflowTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="jv-workflow-test-")
        self.root = Path(self.temporary.name)
        (self.root / "tools/dependencies").mkdir(parents=True)
        (self.root / "docs").mkdir()

    def tearDown(self):
        self.temporary.cleanup()

    def test_repository_detects_bad_syntax_json_path_and_anchor(self):
        (self.root / "tools/bad.py").write_text("def broken(\n", encoding="utf-8")
        (self.root / "tools/dependencies/bad.json").write_text("{", encoding="utf-8")
        (self.root / "docs/a.md").write_text(
            "# 标题\n[bad](missing.md)\n[anchor](#不存在)\n", encoding="utf-8")
        errors, _, _ = validate.check_repository(self.root)
        self.assertEqual(len(errors), 4, errors)

    def test_repository_handles_unicode_spaces_duplicates_and_examples(self):
        (self.root / "docs/中文 文件.md").write_text("# 重复\n# 重复\n", encoding="utf-8")
        (self.root / "docs/a.md").write_text(
            '[good](<中文 文件.md#重复-1>)\n[ref][r]\n[r]: 中文%20文件.md#重复\n'
            '[web](https://example.com/path)\n`[example](missing.md)`\n'
            '```markdown\n[example](missing.md)\n```\n', encoding="utf-8")
        errors, _, _ = validate.check_repository(self.root)
        self.assertEqual(errors, [])

    def test_powershell_parser_rejects_invalid_script(self):
        script = self.root / "bad.ps1"
        script.write_text("if ( {\n", encoding="utf-8-sig")
        run = subprocess.run(["pwsh", "-NoProfile", "-NonInteractive", "-Command", validate.PS_PARSE],
                             input=json.dumps([str(script)]), text=True, encoding="utf-8",
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        self.assertNotEqual(run.returncode, 0, run.stdout)
        self.assertIn("bad.ps1", run.stdout)

    def test_nonzero_exit_is_not_success(self):
        runner = validate.Validation(self.root, self.root, "static")
        self.assertFalse(runner.run("failure", [sys.executable, "-I", "-c", "raise SystemExit(7)"]))
        row = json.loads((self.root / "report.json").read_text(encoding="utf-8"))["steps"][0]
        self.assertEqual(row["exit_code"], 7)
        self.assertFalse(row["passed"])

    def test_powershell_exit_and_unicode_quoted_path(self):
        path = self.root / "退出 ' 文件.ps1"
        path.write_text("exit 9\n", encoding="utf-8-sig")
        runner = validate.Validation(self.root, self.root, "static")
        self.assertFalse(runner.run("powershell-exit", validate.powershell_file(path)))
        self.assertEqual(runner.report["steps"][0]["exit_code"], 9)

    def test_timeout_and_missing_program_are_reported(self):
        runner = validate.Validation(self.root, self.root, "static")
        self.assertFalse(runner.run("timeout", [sys.executable, "-I", "-c", "import time; time.sleep(5)"], timeout=0.1))
        self.assertFalse(runner.run("missing", [self.root / "missing.exe"]))
        self.assertTrue(all(row.get("error") for row in runner.report["steps"]))

    @unittest.skipUnless(sys.platform == "win32", "Windows process tree cleanup")
    def test_timeout_stops_owned_child_process(self):
        pid_file = self.root / "child-pid.txt"
        program = (
            "import pathlib, subprocess, sys, time\n"
            "child = subprocess.Popen([sys.executable, '-I', '-c', 'import time; time.sleep(60)'])\n"
            "pathlib.Path(sys.argv[1]).write_text(str(child.pid))\n"
            "time.sleep(60)\n"
        )
        runner = validate.Validation(self.root, self.root, "static")
        self.assertFalse(runner.run("child-timeout", [sys.executable, "-I", "-c", program, pid_file], timeout=2))
        self.assertTrue(pid_file.exists(), "父进程应在超时前启动子进程")
        pid = pid_file.read_text()
        tasks = subprocess.check_output(["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"],
                                        text=True, encoding="utf-8", errors="replace", timeout=30)
        self.assertNotIn(f'"{pid}"', tasks)

    def test_output_refuses_reuse_and_repository_paths(self):
        sentinel = self.root / "sentinel.txt"
        sentinel.write_text("preserve", encoding="utf-8")
        for path in (self.root, validate.REPO / "validation-must-not-create"):
            with self.subTest(path=path), mock.patch.object(sys, "stderr", io.StringIO()):
                with self.assertRaises(SystemExit) as raised:
                    validate.main(["--out", str(path)])
                self.assertEqual(raised.exception.code, 2)
        self.assertEqual(sentinel.read_text(encoding="utf-8"), "preserve")

    def test_probe_checks_missing_empty_failure_and_skips(self):
        report = self.root / "probe.txt"
        self.assertIsNotNone(validate.probe_problem(report))
        for text in ("", " \n", "[FAIL] error", "[  FAILED] error", "跳过：缺少设备", "SKIPPED: no device",
                     "[ok] one\n1 失败", "usage: invalid option"):
            report.write_text(text, encoding="utf-8-sig")
            self.assertIsNotNone(validate.probe_problem(report), text)
        report.write_text("0 失败\n[ok] 超过一半：跳过预取\n[ok] skip fallback\n", encoding="utf-8-sig")
        self.assertIsNone(validate.probe_problem(report))
        runner = validate.Validation(self.root, self.root, "smoke")
        report.unlink()
        self.assertFalse(runner.run("no-report", [sys.executable, "-I", "-c", "pass"], probe_report=report))

    def refactor_run(self, cases, extra=()):
        audit_spec = importlib.util.spec_from_file_location(
            "refactor_audit", Path(__file__).with_name("test_refactor_audit.py"))
        audit = importlib.util.module_from_spec(audit_spec)
        audit_spec.loader.exec_module(audit)
        output = self.root / f"audit-{len(list(self.root.glob('audit-*')))}"
        output.mkdir()
        source = self.root / "source.exe"
        source.write_bytes(b"test executable")
        calls = []

        def command(argv, **kwargs):
            argv = list(map(str, argv))
            calls.append(argv)
            if any(arg.endswith("gen_testdata.py") for arg in argv):
                corpus = Path(argv[-1])
                corpus.mkdir()
                for name in ("sound.mp4", "icon.ico", "still.png", "still.jpg", "vector.svg",
                             "still.qoi", "still.pcx", "still.tga", "float.pfm", "anim.gif"):
                    (corpus / name).write_bytes(b"fixture")
            elif argv[0] == "ffmpeg":
                Path(argv[-1]).write_bytes(b"fixture")
            elif "--out" in argv:
                Path(argv[argv.index("--out") + 1]).write_text("[ok] fixture\n", encoding="utf-8")
            return subprocess.CompletedProcess(argv, 0)

        argv = ["test_refactor_audit.py", "--exe", str(source), "--cases", cases, "--stress-rounds", "0", *extra]
        with mock.patch.object(sys, "argv", argv), \
                mock.patch.object(audit.tempfile, "mkdtemp", return_value=str(output)), \
                mock.patch.object(audit.subprocess, "run", side_effect=command), \
                mock.patch.object(audit.subprocess, "check_output", return_value="head\n"), \
                mock.patch.object(sys, "stdout", io.StringIO()):
            code = audit.main()
        return code, calls, json.loads((output / "results.json").read_text(encoding="utf-8"))

    def test_refactor_reverse_verification_requires_explicit_option(self):
        cases = "sort,check_source_invariants,verify_source_invariant_checks"
        for enabled in (False, True):
            with self.subTest(enabled=enabled):
                code, calls, _ = self.refactor_run(cases, ("--verify-invariants",) if enabled else ())
                self.assertEqual(code, 0)
                invoked = any(any(arg.endswith("verify_source_invariant_checks.ps1") for arg in argv) for argv in calls)
                self.assertEqual(invoked, enabled)

    def test_refactor_empty_selection_fails_after_successful_generation(self):
        code, _, rows = self.refactor_run("no-such-case")
        self.assertEqual(code, 1)
        self.assertFalse(rows[-1]["ok"])
        self.assertEqual(rows[-1]["name"], "case-selection")


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    unittest.main()
