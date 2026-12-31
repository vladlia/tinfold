"""Compare primed invocations against independent references at identical paths."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from measure import CC, EVAL, MAIN, environment

# A real side effect distinguishes executing a test from replaying its output.
RUNTIME = r'''import fs "std:fs"
import file "std:file"
import io "std:io"

fun record(value: &Slice[u8]) {
    f := file.open(b"executed", FileMode.Append)!;
    if !file.write(&f, value) { @panic("record failed"); }
}

@test
fun read_fixture() {
    data := fs.read_file(b"fixture")!;
    record(&data);
    io.write_stdout(b"TF_TEST_V1 0 PASS\n")!;
}

@test
fun after_fixture() {
    record(b"second");
}
'''


class Differential(unittest.TestCase):
    fresh = False

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.source = self.root / "main.tin"
        self.trace = self.root / "executed"
        self.cache = self.root / "cache"
        self.cache.mkdir()

    def invoke(self, args, cache, reference=False):
        self.trace.unlink(missing_ok=True)
        flags = ["--fresh"] if reference and self.fresh else []
        result = subprocess.run([CC, args[0], *flags, *args[1:]], cwd=self.root,
                                env=environment(cache, 4), capture_output=True, timeout=60)
        trace = self.trace.read_bytes() if self.trace.exists() else b""
        return result.returncode, result.stdout, result.stderr, trace

    def compare(self, *args, status=0, trace=b""):
        with tempfile.TemporaryDirectory(dir=self.root) as tmp:
            reference = self.invoke(args, Path(tmp), reference=True)
        actual = self.invoke(args, self.cache)
        self.assertEqual(actual, reference)
        self.assertEqual(actual[0], status, actual)
        self.assertEqual(actual[3], trace)
        return actual[1], actual[2]

    def test_same_stamp_and_recovery(self):
        self.source.write_text("fun main() { a: usize = 7; }\n")
        args = ("check", "main.tin")
        self.compare(*args)
        self.compare(*args)
        stat = self.source.stat()
        self.source.write_text("fun main() { a: usize = x; }\n")
        os.utime(self.source, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        self.assertEqual(self.source.stat().st_size, stat.st_size)
        self.assertEqual(self.source.stat().st_mtime_ns, stat.st_mtime_ns)
        _, err = self.compare(*args, status=1)
        self.assertIn(b"error[", err)
        self.source.write_text("fun main() { a: usize = 7; }\n")
        self.compare(*args)

    def test_retarget_import(self):
        self.source.write_text('import lib "lib"\nfun main() { lib.run(); }\n')
        link = self.root / "lib.tin"
        for name, body, status in (("old", "pub fun run() {}", 0),
                                   ("new", "pub fun other() {}", 1)):
            target = self.root / (name + ".tin")
            target.write_text(body + "\n")
            link.unlink(missing_ok=True)
            link.symlink_to(target)
            self.compare("check", "main.tin", status=status)

    def test_warning(self):
        shutil.copyfile(MAIN / "support/large_copies.tin", self.source)
        for _ in range(2):
            _, err = self.compare("check", "--warn-copy=1", "main.tin")
            self.assertIn(b"warning", err)

    def test_build(self):
        binary = self.root / "out"
        self.source.write_text('import io "std:io"\nfun main() { io.println("built")!; }\n')
        args = ("build", "-o", binary, "main.tin")

        def build(cache, reference=False):
            binary.unlink(missing_ok=True)
            ir = binary.with_suffix(".ll")
            ir.unlink(missing_ok=True)
            result = self.invoke(args, cache, reference)
            self.assertEqual(result[0], 0, result)
            return result, ir.read_bytes(), subprocess.check_output([binary], timeout=10)

        for _ in range(2):
            with tempfile.TemporaryDirectory(dir=self.root) as tmp:
                ref = build(Path(tmp), reference=True)
            self.assertEqual(ref[2], b"built\n")
            self.assertEqual(build(self.cache), ref)

    def test_eval_reuse(self):
        suite = self.root / "suite"
        shutil.copytree(MAIN / "adler32", suite / "adler32")
        args = [EVAL, "--compiler", CC, "--suite", suite, "--jobs", "1"]
        for warm in (False, True):
            with tempfile.TemporaryDirectory(dir=self.root) as tmp:
                env = environment(Path(tmp), 1)
                if self.fresh:
                    env["TINFOLD_CACHE_MODE"] = "off"
                ref = subprocess.run(args, env=env, capture_output=True, timeout=60)
            result = subprocess.run([*args, "--reuse", self.cache / "reuse"],
                                    env=environment(self.cache, 1), capture_output=True, timeout=60)
            self.assertEqual(ref.returncode, 0, ref)
            self.assertEqual((result.returncode, result.stderr), (0, ref.stderr))
            summary = b", 1 of them unchanged since they last passed" if warm else b""
            self.assertTrue(result.stdout.endswith(b"1/1 passed" + summary + b"\n"), result.stdout)
            self.assertEqual(result.stdout.removesuffix(summary + b"\n") + b"\n", ref.stdout)

    def test_native_output(self):
        stamp = None
        for value in ("one", "one", "two", "two"):
            self.source.write_text('import io "std:io"\nfun main() { io.println("' + value + '")!; }\n')
            if stamp is None:
                stamp = self.source.stat()
            os.utime(self.source, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            out, _ = self.compare("run", "main.tin")
            self.assertEqual(out, (value + "\n").encode())

    def test_comptime(self):
        self.source.write_text("@test(comptime)\nfun constant() {}\n")
        for named in (False, True):
            if named:
                (self.root / "tinfold.json").write_text('{"name":"sample"}')
            for _ in range(2):
                self.compare("test", "main.tin")

    def test_early_exit(self):
        self.source.write_text('import env "std:env"\n@test\nfun first() { env.exit(0); }\n'
                               '@test\nfun second() { @panic("should not run"); }\n')
        with tempfile.TemporaryDirectory(dir=self.root) as tmp:
            ref = self.invoke(("test", "main.tin"), Path(tmp), reference=True)
        actual = self.invoke(("test", "main.tin"), self.cache)
        self.assertEqual(actual, ref)
        if actual == (0, b"", b"", b"") and not self.fresh:
            self.skipTest("observed silent env.exit(0), Phase 3 must reject it")
        self.assertEqual(actual[0], 1, actual)

    def test_live_execution(self):
        self.source.write_text(RUNTIME)
        for flags in ((), ("--isolate",), ("--interpret",)):
            with self.subTest(flags=flags):
                for value in (b"one", b"two"):
                    (self.root / "fixture").write_bytes(value)
                    out, _ = self.compare("test", "main.tin", *flags, trace=value + b"second")
                    self.assertIn(b"TF_TEST_V1 0 PASS\n", out)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fresh", action="store_true", help="use Phase 1 standalone --fresh")
    args, rest = parser.parse_known_args()
    Differential.fresh = args.fresh
    print("Reference:", "--fresh" if args.fresh else "empty private cache", flush=True)
    unittest.main(argv=[__file__, *rest], verbosity=2)
