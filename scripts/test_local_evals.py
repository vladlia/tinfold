"""Isolated selection and failure tests for the local development command."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
from types import SimpleNamespace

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
        self.assertEqual(self.selected(), ({}, []))
        self.module.write_text("// changed\n")
        git("add", str(self.module))
        tree = git("write-tree")
        self.case.with_name("new.tin").write_text("fun main() {}\n")
        self.case.with_name("new.expect").write_text("exit=0\n")
        self.assertEqual(self.selected(), ({"mainline": ["demo/new.tin", "demo/one.tin"]}, ["library", "sources"]))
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
        self.assertEqual(self.selected(), ({"mainline": ["demo/one.tin"]}, ["full"]))

    def test_build_failure_cleans_scratch(self):
        self.case.write_text("fun main() {}\n")
        script = Path("bootstrap/build.sh")
        script.parent.mkdir()
        script.write_text('#!/bin/sh\necho "$2" > scratch-path\nexit 1\n')
        script.chmod(0o700)
        with self.assertRaises(subprocess.CalledProcessError):
            local["local"](self.base, local["MAC"], SimpleNamespace(plan=False, jobs=2))
        self.assertFalse(Path(Path("scratch-path").read_text().strip()).parent.exists())


if __name__ == "__main__":
    unittest.main()
