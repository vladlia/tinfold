"""Isolated selection and failure tests for the local development command."""
import io
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

local = runpy.run_path(str(Path(__file__).with_name("local-evals.py")))
git = local["git"]


class LocalEvals(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(temp.name)
        git("init", "-q")
        self.case = Path("evals/mainline/demo/one.tin")
        self.case.parent.mkdir(parents=True)
        self.case.write_text('import p "std:point"\n')
        self.case.with_suffix(".expect").write_text("exit=0\n")
        Path("std").mkdir()
        self.module = Path("std/point.tin")
        self.module.write_text("// original\n")
        Path("evals/owners.tsv").write_text("std/point.tin\towner\tevals/mainline/demo/one.expect\n")
        git("add", ".")
        self.base = git("write-tree").decode().strip()

    def selected(self):
        return local["selection"](self.base, local["MAC"], local["changes"](self.base))

    def test_staged_and_untracked_keep_index(self):
        self.assertEqual(self.selected(), ({}, [], set()))
        self.module.write_text("// changed\n")
        git("add", str(self.module))
        tree = git("write-tree")
        self.case.with_name("new.tin").write_text("fun main() {}\n")
        self.case.with_name("new.expect").write_text("exit=0\n")
        self.assertEqual(self.selected(), ({"mainline": ["demo/new.tin", "demo/one.tin"]}, ["library", "sources"], set()))
        self.assertEqual(git("write-tree"), tree)

    def test_expectation_rebind_and_delete(self):
        expect = self.case.with_suffix(".expect")
        expect.write_text("exit=0\nfile=demo/other.tin\n")
        self.assertEqual(self.selected()[0], {"mainline": ["demo/one.tin"]})
        expect.unlink()
        with self.assertRaisesRegex(ValueError, "unknown check"):
            self.selected()

    def test_full_job_cannot_mask_case(self):
        self.case.write_text("fun main() {}\n")
        Path("unknown").touch()
        self.assertEqual(self.selected(), ({"mainline": ["demo/one.tin"]}, ["full"], set()))

    def test_optimize_for_compiler_import(self):
        Path("compiler/src").mkdir(parents=True)
        Path("compiler/src/helper.tin").touch()
        Path("evals/owners.tsv").write_text(Path("evals/owners.tsv").read_text() +
                                           "compiler/src/helper.tin\towner\tevals/mainline/demo/one.expect\n")
        self.case.write_text('import helper "helper"\n')
        self.case.with_suffix(".expect").write_text("exit=0\nargs=--import-root ../../compiler/src\n")
        self.assertEqual(self.selected()[2], {("mainline", "demo/one.tin")})

    def test_schedule_covers_each_case_and_mode_once(self):
        cases = {"mainline": ["a", "b", "c"], "bootstrap": ["a"]}
        expected = [(suite, name, mode) for suite, names in cases.items()
                    for name in names for mode in ("debug", "release")]
        for jobs in (1, 3, 4, 8):
            for heavy in (set(), {("mainline", "a"), ("mainline", "c")}, {(s, n) for s, n, _ in expected}):
                tasks = local["schedule"](cases, jobs, heavy)
                self.assertEqual(sum(b for _, b, _, _ in tasks), jobs)
                self.assertTrue(all(b > 0 for _, b, _, _ in tasks))
                actual = [(suite, name, mode) for part, _, modes, _ in tasks
                          for suite, names in part.items() for name in names for mode in modes]
                self.assertCountEqual(actual, expected)
        tasks = local["schedule"](cases, 8, {("mainline", "a"), ("mainline", "c")})
        self.assertEqual([b for _, b, _, _ in tasks], [5, 2, 1])

    def test_concurrent_failures_identify_both_modes(self):
        runner = Path.cwd() / "runner"
        runner.write_text('#!/bin/sh\necho "case failed" >&2\nexit 3\n')
        runner.chmod(0o700)
        evaluate = local["evaluate"]
        out = io.StringIO()
        with patch.dict(evaluate.__globals__, build=lambda *_: ("cc", runner)), patch("sys.stdout", out):
            with self.assertRaises(ValueError) as error:
                evaluate({"mainline": ["one.tin", "two.tin"]}, 6, Path.cwd(), os.environ, {("mainline", "one.tin")})
        for batch in ("compiler", "ordinary"):
            for mode in ("debug", "release"):
                label = f"mainline/{mode}/{batch}"
                self.assertIn(f"[{label}] case failed", out.getvalue())
                self.assertIn(f"{label} exited with 3", str(error.exception))

    def test_plan_needs_no_scratch(self):
        self.case.write_text("fun main() {}\n")
        with patch("tempfile.TemporaryDirectory", side_effect=AssertionError):
            local["local"](self.base, local["MAC"], SimpleNamespace(plan=True, jobs=2))

    def test_fast_build_respects_cc(self):
        work = Path.cwd()
        cc = work / "custom cc"
        cc.write_text('#!/bin/sh\nprintf "%s " "$@" > flags\n')
        cc.chmod(0o700)
        work = work / "scratch"
        work.mkdir()
        (work / "seed").write_text('#!/bin/sh\nexec "${CC}" -O1\n')
        (work / "seed").chmod(0o700)
        (work / "tinfold").write_text('#!/bin/sh\nexit 0\n')
        (work / "tinfold").chmod(0o700)
        local["build"](work, dict(os.environ, CC=str(cc)), False)
        self.assertEqual(Path("flags").read_text().strip(), "-O1 -O0")

    def test_case_only_rename(self):
        for path in (self.case, self.case.with_suffix(".expect")):
            git("mv", "-f", str(path), str(path.with_name("One" + path.suffix)))
        owners = Path("evals/owners.tsv")
        owners.write_text(owners.read_text().replace("one.expect", "One.expect"))
        self.assertEqual(self.selected()[0], {"mainline": ["demo/One.tin"]})

    def test_unused_seed_failure(self):
        self.case.with_name("unused.tin").touch()
        local["local"](self.base, local["MAC"], SimpleNamespace(plan=False, jobs=2))

    @patch.dict(os.environ, {"TINFOLD_TARGET": "foreign"})
    def test_build_failure_cleans_scratch(self):
        self.case.write_text("fun main() {}\n")
        script = Path("bootstrap/build.sh")
        script.parent.mkdir()
        script.write_text('#!/bin/sh\ntest -z "$TINFOLD_TARGET" || exit 2\necho "$2" > scratch-path\nexit 1\n')
        script.chmod(0o700)
        with self.assertRaises(subprocess.CalledProcessError):
            local["local"](self.base, local["MAC"], SimpleNamespace(plan=False, jobs=2))
        self.assertFalse(Path(Path("scratch-path").read_text().strip()).parent.exists())


if __name__ == "__main__":
    unittest.main()
