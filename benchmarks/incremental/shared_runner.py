"""Exercise both library entry points against the shared gate engine."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import measure
from cache_modes import snapshot
from measure import CC, EVAL, LIB, ROOT, environment


class RunnerFixture(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.suite = self.root / "evals"
        self.suite.mkdir()
        self.env = environment(self.root / "cache", 2)

    def case(self, name, source, expected="exit=0\n"):
        stem = self.suite / name
        stem.parent.mkdir(exist_ok=True, parents=True)
        stem.with_suffix(".expect").write_text(expected)
        if source:
            stem.with_suffix(".tin").write_text(source)

    def invoke(self, *command, status=0):
        p = subprocess.run(command, cwd=self.root, env=self.env, capture_output=True, timeout=60)
        self.assertEqual(p.returncode, status, p)
        return p.stdout, p.stderr

    def compare(self, *args, status=0):
        reference = self.invoke(CC, "eval", "--fresh", *args, status=status)
        for cmd in (("eval",), ("test", "--evals")):
            self.assertEqual(self.invoke(CC, *cmd, *args, status=status), reference)
        return reference


class RunnerChecks(RunnerFixture):
    def test_group_arguments(self):
        source = 'import env "std:env"\nfun main() {\n    if env.arg_count() != 0 { env.exit(3); }\n}\n'
        for name in ("first", "second"):
            self.case(name, source)
        direct = self.invoke(CC, "eval", "--jobs=2")
        self.assertEqual(self.invoke(CC, "eval", "--jobs=1"), direct)
        gate, _ = self.invoke(EVAL, "--compiler", CC, "--suite", self.suite, "--jobs", "1")
        self.assertIn(b"2/2 passed", gate)

    def test_group_memory_hooks(self):
        # Both entries must start with the same allocation IDs as a solo run.
        suite = ROOT / "evals/mainline"
        stem = suite / "ownership/vector_drop_join"
        for name in ("first", "second"):
            self.case(name, stem.with_suffix(".tin").read_text(), stem.with_suffix(".expect").read_text())
        (self.suite / "support").mkdir()
        log = "support/memlog.tin"
        (self.suite / log).write_bytes((suite / log).read_bytes())
        gate, _ = self.invoke(EVAL, "--compiler", CC, "--suite", self.suite, "--jobs", "1")
        self.assertIn(b"2/2 passed", gate)

    def test_parser_and_gate(self):
        self.case("support/src", 'import io "std:io"\nfun main() { io.write_stdout(b"ok")!; }\n')
        (self.suite / "support/src.expect").unlink()
        self.case("theme/first", None, "file=support/src.tin\nstdout_hex=6f 6b\nexit=0\n")
        self.case("theme/lint", "fun main() {}\n", "command=check\nargs=--warn-copy=0\nexit=0\n")
        library, _ = self.compare("evals")
        gate, _ = self.invoke(EVAL, "--compiler", CC, "--suite", self.suite)
        self.assertEqual(library.replace(b".expect", b".tin").replace(b" evals passed", b" passed"), gate)
        self.case("theme/bad", "fun main() {}\n", "exit=0\nunknown=yes\n")
        self.assertIn(b"unknown", self.compare(status=2)[1])

    def test_group_compiler_jobs(self):
        log = self.root / "calls"
        wrapper = self.root / "compiler"
        wrapper.write_text(f'#!/bin/sh\necho "$1 $TINFOLD_JOBS" >> "{log}"\nexec "{CC}" "$@"\n')
        wrapper.chmod(0o755)
        for name in ("one", "two"):
            self.case(name, "fun main() {\n}\n", "args=--import-root support\nexit=0\n")
        (self.suite / "support").mkdir()
        self.case("other", "fun main() {}\n", "isolate=true\nexit=0\n")
        for jobs, expected in ((1, 1), (3, 2), (6, 5)):
            log.write_text("")
            out, _ = self.invoke(EVAL, "--compiler", wrapper, "--suite", self.suite, "--jobs", str(jobs))
            self.assertIn(b"3/3 passed", out)
            self.assertCountEqual(log.read_text().splitlines(), [f"build {expected}", "run 1"])

    def test_solo_compiler_jobs(self):
        self.case("theme/solo", "fun main() {}\n")
        log = self.root / "calls"
        wrapper = self.root / "compiler"
        wrapper.write_text(f'#!/bin/sh\necho "$TINFOLD_JOBS $*" >> "{log}"\nexec "{CC}" "$@"\n')
        wrapper.chmod(0o755)
        args = [EVAL, "--compiler", wrapper, "--suite", self.suite, "--jobs", "4"]
        self.invoke(*args)
        self.assertIn("1 run --jobs=4 ", log.read_text())
        log.write_text("")
        self.invoke(*args, "--isolate")
        self.assertNotIn("--jobs=4", log.read_text())
        log.write_text("")
        self.case("theme/solo", "fun main() {}\n", "args=--jobs=2\nexit=0\n")
        self.invoke(*args)
        self.assertIn("--jobs=2", log.read_text())
        self.assertNotIn("--jobs=4", log.read_text())
        log.write_text("")
        self.case("theme/another", "fun main() {}\n")
        self.invoke(*args, "--isolate")
        self.assertNotIn("--jobs=4", log.read_text())


class SharedRunner(RunnerFixture):
    def test_library(self):
        (self.root / "tinfold.json").write_text('{"deps":{"dep":{"path":"dep"}}}')
        (self.root / "dep").mkdir()
        (self.root / "dep/api.tin").write_text('pub fun number() -> usize { return 9; }\n')
        src = 'import a "dep:api"\nfun main() {\n    if a.number() != 9 { @panic("wrong"); }\n}\n'
        self.case("a", src)
        self.case("b", src)
        (self.suite / "helper.tin").write_text("pub fun helper() {}\n")
        for flags in ((), ("--jobs=1",), ("--isolate",), ("--interpret",)):
            self.assertEqual(self.compare(*flags), (b"PASS a.expect\nPASS b.expect\n2/2 evals passed\n", b""))
        self.assertIn(b"FAIL", self.compare("--no-manifest", "--isolate", status=1)[0])

    def test_batch_and_fallback(self):
        home = self.root / "home"
        (home / "bin").mkdir(parents=True)
        for name in ("std", "runtime"):
            (home / name).symlink_to(ROOT / name)
        (home / "bin/tinfold-lib").symlink_to(LIB)
        log = self.root / "calls"
        wrapper = home / "bin/tinfold"
        wrapper.write_text(f'#!/bin/sh\necho "$1 $TINFOLD_JOBS" >> "{log}"\nexec "{CC}" "$@"\n')
        wrapper.chmod(0o755)
        self.env["TINFOLD_HOME"] = str(home)
        for i in range(3):
            self.case(f"theme/diag_{i}", "fun main() { missing(); }\n",
                      "command=check\nexit=1\nstderr_contains=missing\n")
        self.case("theme/diag_alone", "fun main() { missing(); }\n",
                  "command=check\nargs=--warn-copy=0\nexit=1\nstderr_contains=missing\n")
        self.case("theme/diag_exit", 'import env "std:env"\nfun main() { env.exit(1); }\n', "exit=1\n")
        for name in ("first", "second"):
            self.case(f"theme/{name}", "fun main() {\n}\n")
        out, _ = self.invoke(CC, "eval", "--jobs=1")
        self.assertIn(b"7/7 evals passed", out)
        calls = log.read_text().splitlines()
        self.assertEqual(calls.count("build 1"), 1, calls)
        self.assertEqual(calls.count("check 1"), 1, calls)
        self.assertEqual(calls.count("run 1"), 1, calls)
        self.assertIn("batch-check 1", calls)
        self.assertLessEqual(calls.count("batch-check 1"), 2)

    def test_gate_diagnostics(self):
        work = self.root / "sample"
        work.mkdir()
        name, command, source = next(t for t in measure.workloads(work, 4) if t[0] == "eval")
        cache = work / "cache"
        cache.mkdir()
        with patch.object(measure, "BUILD", self.root):
            for state in ("cold", "warm"):
                measure.measure(name, command, cache, 4, state)
            original = source.read_bytes()
            source.write_bytes(original.replace(b"pub fun main() {", b"pub fun main() { invalid_symbol();"))
            with self.assertRaisesRegex(RuntimeError, "40/41 passed, 40 of them unchanged"):
                measure.measure(name, command, cache, 4, "edit")
            dest, = self.root.glob("gate-failure-*")
            self.assertEqual(json.loads((dest / "command.json").read_text())["returncode"], 1)
            self.assertIn(b"FAIL adler32/adler32_basic.tin", (dest / "stdout").read_bytes())
            self.assertIn(b"invalid_symbol", (dest / "child-0.stderr").read_bytes())
            self.assertEqual((dest / source.relative_to(work)).read_bytes(), source.read_bytes())
            source.write_bytes(original + b"\n// one edit\n")
            measure.measure(name, command, cache, 4, "edit")

    def test_one_changed_gate_case(self):
        for name in ("a", "b", "c"):
            self.case(f"theme/{name}", "fun main() {}\n")
        reuse = self.root / "reuse"
        gate = [EVAL, "--compiler", CC, "--suite", self.suite, "--reuse", reuse]
        self.invoke(*gate, "--jobs", "1")
        before = snapshot(reuse / "programs")
        warm, _ = self.invoke(*gate, "--jobs", "4")
        self.assertIn(b"3 of them unchanged", warm)
        self.case("theme/b", 'import env "std:env"\nimport io "std:io"\n'
                  'fun main() { io.write_stdout(b"ok")!; io.write_stderr(b"bad")!; env.exit(7); }\n')
        failed, _ = self.invoke(*gate, "--jobs", "4", status=1)
        self.assertIn(b"FAIL theme/b.tin", failed)
        self.assertIn(b"stdout_hex=6f6b", failed.lower())
        self.assertIn(b"stderr_hex=626164", failed.lower())
        self.case("theme/b", "fun main() { }\n")
        edited, _ = self.invoke(*gate, "--jobs", "4")
        self.assertIn(b"2 of them unchanged", edited)
        self.assertEqual(before, snapshot(reuse / "programs"))

    def test_lazy_capabilities(self):
        for token in ("metal", "metal3", "arm64-sme", "arm64-sme2"):
            for i in range(2):
                self.case(f"theme/{token}_{i}", "fun main() {}\n", f"requires={token}\nexit=0\n")
        out, _ = self.invoke(EVAL, "--compiler", CC, "--suite", self.suite)
        for token in ("metal", "metal3", "arm64-sme", "arm64-sme2"):
            outcomes = [line.split()[0] for line in out.splitlines() if f"theme/{token}_".encode() in line]
            self.assertIn(outcomes, ([b"SKIP"] * 2, [b"PASS"] * 2))

    def test_relative_cache(self):
        self.case("a", "fun main() {}\n", "command=check\nexit=0\n")
        self.invoke(CC, "eval", "--cache-dir=local")
        cache = self.root / "local"
        self.assertTrue(list(cache.glob("*/check/ok-*")))
        before = snapshot(cache)
        self.invoke(CC, "test", "--evals", "--cache-dir=local", "--cache-mode=read-only")
        self.assertEqual(before, snapshot(cache))
        self.assertFalse((self.suite / "local").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
