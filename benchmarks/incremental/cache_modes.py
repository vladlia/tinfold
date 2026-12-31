"""Phase 1 cache behavior on writable, isolated directories."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest

from measure import CC, EVAL, MAIN, environment


def snapshot(root):
    # Directory mtimes also detect a partial file created and removed on a miss.
    return {p.relative_to(root): (s.st_ino, s.st_mtime_ns, s.st_size)
            for p in [root, *root.rglob("*")] for s in [p.stat()]}


class CacheModes(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.cache = self.root / "cache with spaces"
        self.env = environment(self.cache, 2)
        self.source = self.root / "main.tin"
        self.source.write_text('import io "std:io"\nfun main() { io.println("ok")!; }\n')

    def invoke(self, *args, code=0):
        result = subprocess.run(args, env=self.env, cwd=self.root, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, code, result)
        return result.stdout

    def native(self, *flags):
        self.assertEqual(self.invoke(CC, "run", *flags, self.source), b"ok\n")

    def test_modes(self):
        self.native("--cache-mode=read-only")
        self.native("--fresh")
        self.assertFalse(self.cache.exists())
        self.native()
        target, = self.cache.iterdir()
        program, = (p for p in target.glob("run-*") if not p.suffix)
        self.assertEqual(program.with_suffix(".sha256").stat().st_size, 32)
        # A substituted executable must miss even in read-only mode.
        program.unlink()
        program.write_text("#!/bin/sh\necho cached\n")
        program.chmod(0o755)
        before = snapshot(self.cache)
        self.assertEqual(self.invoke(CC, "run", "--cache-mode=read-only", self.source), b"ok\n")
        self.native("--cache-mode=off")
        self.native("--cache-mode=read-only", "--release")
        self.assertEqual(snapshot(self.cache), before)
        self.native("--cache-mode=refresh")
        self.assertFalse(program.read_bytes().startswith(b"#!"))
        for path, meta in before.items():
            if path.name.startswith(("cgu-", "rt-", "seen-", "run-")):
                self.assertNotEqual(snapshot(self.cache)[path], meta)

    def test_object_damage(self):
        output = self.root / "built"
        build = (CC, "build", "-o", output, self.source)
        self.invoke(*build)
        for kind in ("rt", "cgu"):
            obj, = self.cache.glob(f"*/{kind}-*.o")
            original = obj.read_bytes()
            for broken in (original[:20], bytes(len(original))):
                obj.write_bytes(broken)
                before = snapshot(self.cache)
                self.invoke(CC, "build", "--cache-mode=read-only", *build[2:])
                self.assertEqual(snapshot(self.cache), before)
                self.invoke(*build)
                self.assertEqual(self.invoke(output), b"ok\n")
                self.assertNotEqual(obj.read_bytes(), broken)

    def test_precedence(self):
        self.env.update(TINFOLD_CACHE_MODE="bad", TINFOLD_CACHE_MAX_MB="-1", TINFOLD_JOBS="0")
        alternate = self.root / "chosen"
        self.native("--cache-mode=read-write", "--cache-max-mb=0", "--jobs=1", f"--cache-dir={alternate}")
        self.assertTrue(alternate.is_dir())
        self.assertFalse(self.cache.exists())
        for key in ("TINFOLD_JOBS", "TINFOLD_CACHE_MAX_MB", "TINFOLD_CACHE_MODE"):
            self.invoke(CC, "check", self.source, code=2)
            del self.env[key]
        for bad in ("--cache-mode=bad", "--cache-max-mb=-1", "--cache-max-mb=17592186044416"):
            self.invoke(CC, "check", bad, self.source, code=2)
        self.invoke(CC, "check", "--fresh", "--cache-mode=off", self.source, code=2)

    def test_lifecycle(self):
        self.native()
        target, = self.cache.iterdir()
        stamp = target / ".last-prune"

        def seed(name, age, size=0):
            path = target / name
            path.parent.mkdir(exist_ok=True, parents=True)
            with path.open("wb") as f:
                f.truncate(size)
            when = time.time() - age
            os.utime(path, (when, when))
            return path

        expired = [seed("run-1-2", 87000), seed("cgu-1-2.o.42-123", 3700),
                   seed("check/ok-abcd", 610000), seed("test-harnesses/ab12/runner.tin", 610000)]
        keep = [seed("run-1-3.42-123", 90), seed("unrelated", 900000), seed("check/ok-123", 1000)]
        oldest = seed("cgu-1-2.o", 7200, 2**20)
        newest = seed("cgu-1-3.o", 600, 1024)
        in_use = seed("rt-1-4.o", 10800, 1024)
        checksum = seed("rt-1-4.o.sha256", 10800, 32)
        self.native("--cache-mode=refresh")
        self.assertTrue(all(p.exists() for p in expired))
        stamp.write_text("1")
        self.native()  # A hit must not prune even when the timer is due.
        self.assertEqual(stamp.read_text(), "1")
        self.native("--cache-mode=refresh", "--cache-max-mb=0")
        self.assertFalse(any(p.exists() for p in expired))
        self.assertTrue(oldest.exists())
        stamp.write_text("1")
        self.env["TINFOLD_CACHE_MAX_MB"] = "1"
        self.native("--cache-mode=refresh")
        self.assertTrue(newest.exists())
        self.assertFalse(oldest.exists())
        self.assertFalse(checksum.exists())
        self.assertTrue(in_use.exists())
        os.utime(in_use, (time.time() - 10800,) * 2)
        seed("rt-3-4.o", 5000, 2**20)
        stamp.write_text("1")
        self.native("--cache-mode=refresh")
        self.assertFalse(in_use.exists())
        self.assertTrue(all(p.exists() for p in keep))

    def test_delegation(self):
        self.source.write_text("@test\nfun example() {}\n")
        suite = self.root / "suite"
        suite.mkdir()
        (suite / "empty.tin").write_text("fun main() {}\n")
        (suite / "empty.expect").write_text("exit=0\n")
        for command, path in (("test", self.source), ("eval", suite)):
            with self.subTest(command=command):
                chosen = self.root / command
                self.invoke(CC, command, "--cache-mode=wrong", path, code=2)
                self.env["TINFOLD_CACHE_MODE"] = "off"
                self.invoke(CC, command, "--cache-mode=refresh", f"--cache-dir={chosen}", path)
                self.assertTrue(list(chosen.glob("*/rt-*")))
                before = snapshot(chosen)
                self.env["TINFOLD_CACHE_MODE"] = "refresh"
                self.invoke(CC, command, "--fresh", f"--cache-dir={chosen}", path)
                self.assertEqual(snapshot(chosen), before)
                self.assertFalse(self.cache.exists())

    def test_group_program(self):
        suite = self.root / "suite"
        theme = suite / "example"
        theme.mkdir(parents=True)
        for name in ("first", "second"):
            (theme / f"{name}.tin").write_text("fun main() {\n}\n")
            (theme / f"{name}.expect").write_text("exit=0\n")
        reuse = self.root / "reuse"
        args = [EVAL, "--compiler", CC, "--suite", suite, "--reuse", reuse]
        self.invoke(*args)
        program, = (reuse / "programs").glob("*/*/evals")
        # Force the grouped path instead of taking the per-case result hit.
        (reuse / "passed").unlink()
        before = snapshot(reuse)
        self.invoke(*args, "--cache-mode=read-only")
        self.assertEqual(snapshot(reuse), before)
        self.invoke(*args, "--cache-mode=refresh")
        self.assertNotEqual(program.stat().st_ino, before[program.relative_to(reuse)][0])

    def test_case_overrides(self):
        suite = self.root / "suite"
        suite.mkdir()
        for i, setting in enumerate(("args=--cache-mode=refresh", "env=TINFOLD_CACHE_MODE=read-write",
                                     "env=TINFOLD_CACHE_MODE=")):
            (suite / f"case{i}.tin").write_text("fun main() {}\n")
            (suite / f"case{i}.expect").write_text(f"exit=0\ncommand=check\n{setting}\n")
        for mode in ("--fresh", "--cache-mode=read-only"):
            self.invoke(EVAL, "--compiler", CC, "--suite", suite, mode)
            self.assertFalse(self.cache.exists())

    def test_runner(self):
        suite = self.root / "suite"
        shutil.copytree(MAIN / "adler32", suite / "adler32")
        reuse = self.root / "reuse"
        args = [EVAL, "--compiler", CC, "--suite", suite, "--reuse", reuse]
        self.invoke(*args, "--cache-mode=read-only")
        self.assertFalse(reuse.exists())
        self.assertFalse(self.cache.exists())
        self.invoke(*args, "--jobs=1")
        self.env["TINFOLD_CACHE_MODE"] = "read-only"
        before = snapshot(reuse), snapshot(self.cache)
        self.assertIn(b"unchanged", self.invoke(*args))
        self.assertNotIn(b"unchanged", self.invoke(*args, "--fresh"))
        self.assertEqual((snapshot(reuse), snapshot(self.cache)), before)
        self.assertNotIn(b"unchanged", self.invoke(*args, "--cache-mode=refresh"))
        self.assertNotEqual((reuse / "passed").stat().st_ino, before[0][Path("passed")][0])


if __name__ == "__main__":
    unittest.main(verbosity=2)
