"""Phase 4 linked-program integrity, key coverage and preparation budget."""
import hashlib
import os
import plistlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from cache_modes import snapshot
from measure import CC, LIB, MAIN, ROOT, environment

HIT = b" ms executable cache hit"


class Programs(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.cache = self.root / "cache"
        self.env = environment(self.cache, 4)
        self.source = self.root / "main.tin"
        self.source.write_text('import io "std:io"\nfun main() { io.write_stdout(b"ok")!; }\n')

    def invoke(self, *args):
        result = subprocess.run([CC, *args], env=self.env, cwd=self.root, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result)
        return result

    def native(self, *args, hit=False, source="main.tin"):
        p = self.invoke("run", "--verbose", *args, source)
        self.assertEqual(p.stdout, b"ok")
        self.assertEqual(HIT in p.stderr, hit, p.stderr)
        for phase in (b" ms checked", b" ms generated LLVM IR", b" ms linked"):
            self.assertEqual(phase in p.stderr, not hit, p.stderr)

    def test_integrity(self):
        self.native()
        digest, = self.cache.glob("*/run-*.sha256")
        program = digest.with_suffix("")
        for damage in (digest.unlink, lambda: digest.write_bytes(b"x"),
                       lambda: digest.write_bytes(bytes(32)), lambda: program.chmod(0o600),
                       program.unlink, lambda: program.write_bytes(b"#!/bin/sh\necho wrong\n")):
            self.assertEqual(hashlib.sha256(program.read_bytes()).digest(), digest.read_bytes())
            self.native(hit=True)
            damage()
            self.native()
        self.native(hit=True)

    def test_key(self):
        self.native()
        self.native("--jobs=1", hit=True)
        self.native(source="./main.tin")
        self.native(source="./main.tin", hit=True)
        for flag in ("--no-overflow-checks", "--prove-checks=audit", "--mem-hooks",
                     "--tensor-test", "--release", "--release-small"):
            self.native(flag)
            self.native(flag, hit=True)
        self.native(hit=True)
        wrapper = self.root / "custom-cc"
        wrapper.write_text('#!/bin/sh\nexec clang "$@"\n')
        wrapper.chmod(0o755)
        self.env["TINFOLD_CC"] = str(wrapper)
        self.native()
        self.native()

    @unittest.skipUnless(sys.platform == "darwin", "macOS SDK identity")
    def test_sdk(self):
        sdk = Path(subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip())
        mirror = self.root / sdk.name
        mirror.mkdir()
        for child in sdk.iterdir():
            if child.name == "SDKSettings.plist":
                shutil.copyfile(child, mirror / child.name)
            else:
                (mirror / child.name).symlink_to(child)
        self.env["SDKROOT"] = str(mirror)
        self.native()
        self.native(hit=True)
        settings = mirror / "SDKSettings.plist"
        config = plistlib.loads(settings.read_bytes())
        config["TinfoldTest"] = True
        settings.write_bytes(plistlib.dumps(config))
        self.native()
        self.native(hit=True)

    @unittest.skipUnless(sys.platform == "darwin", "eval runner Clang symlink")
    def test_direct_cc(self):
        clang = subprocess.check_output(["xcrun", "-f", "clang"], text=True).strip()
        self.env["SDKROOT"] = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
        path = self.env["PATH"]
        for n in range(2):
            folder = self.root / str(n) / "direct-cc"
            folder.mkdir(parents=True)
            (folder / "cc").symlink_to(clang)
            self.env["PATH"] = str(folder) + os.pathsep + path
            self.native(hit=bool(n))
        wrapper = self.root / "unknown"
        wrapper.write_text('#!/bin/sh\nexec clang "$@"\n')
        wrapper.chmod(0o755)
        (folder / "cc").unlink()
        (folder / "cc").symlink_to(wrapper)
        self.native()

    def test_link_index(self):
        self.native()
        index, = self.cache.glob("*/run-*.link")
        self.source.write_text(self.source.read_text() + "// comment\n")
        self.native()
        binaries = [p for p in self.cache.glob("*/run-*") if not p.suffix]
        self.assertEqual(len(binaries), 2)
        if self.cache.stat().st_dev == Path("/tmp").stat().st_dev:
            self.assertTrue(binaries[0].samefile(binaries[1]))
        self.native(hit=True)
        index.write_bytes(b"0" * 96)
        self.source.write_text(self.source.read_text() + "// second\n")
        self.native()
        self.native(hit=True)

    def test_panic_color(self):
        self.source.write_text('fun main() { @panic("oops"); }\n')
        for color in ("never", "always", "always", "never"):
            p = subprocess.run([CC, "run", f"--color={color}", self.source], cwd=self.root,
                               env=self.env, capture_output=True, timeout=30)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(b"oops", p.stderr)
            self.assertEqual(b"\x1b[" in p.stderr, color == "always", p.stderr)

    def test_live_args(self):
        self.source.write_text('import io "std:io"\nimport env "std:env"\n'
                               'fun main() { arg := env.arg(0)!; io.write_stdout(&arg)!; }\n')
        for arg in ("one", "two"):
            p = self.invoke("run", "--verbose", "main.tin", "--", arg)
            self.assertEqual(p.stdout, arg.encode())
            self.assertEqual(HIT in p.stderr, arg == "two")

    def test_path_wrapper(self):
        wrapper = self.root / "cc"
        wrapper.write_text('#!/bin/sh\necho "$@" >> "$LOG"\nexec clang "$@"\n')
        wrapper.chmod(0o755)
        log = self.root / "calls"
        self.env.update(LOG=str(log), PATH=f"{self.root}:{self.env['PATH']}", TINFOLD_CC="cc")
        self.native()
        calls = log.read_text().splitlines()
        self.assertEqual(sum(" -E " in f" {line} " for line in calls), 1, calls)

    def test_warning(self):
        shutil.copyfile(MAIN / "support/large_copies.tin", self.source)
        for _ in range(2):
            self.assertIn(b"warning", self.invoke("run", "--warn-copy=1", "main.tin").stderr)
        self.assertFalse(list(self.cache.glob("*/run-*")))

    def test_shared_harness(self):
        self.source.write_text("@test\nfun first() {}\n@test\nfun second() {}\n")
        args = ("test", "main.tin", "--verbose")
        cold = self.invoke(*args)
        self.assertNotIn(HIT, cold.stderr)
        before = snapshot(self.cache)
        for flags in ((), ("--isolate",)):
            warm = self.invoke(*args, "--cache-mode=read-only", *flags)
            self.assertIn(HIT, warm.stderr)
            self.assertEqual(warm.stdout, cold.stdout)
            self.assertEqual(snapshot(self.cache), before)
        self.assertNotIn(HIT, self.invoke(*args, "--interpret").stderr)

    def test_jobs(self):
        home = self.root / "home"
        (home / "bin").mkdir(parents=True)
        for name in ("std", "runtime", "libs"):
            (home / name).symlink_to(ROOT / name)
        (home / "bin/tinfold-lib").symlink_to(LIB)
        self.env["TINFOLD_HOME"] = str(home)
        log = self.root / "log"
        driver = home / "bin/tinfold"
        driver.write_text(f"""#!{sys.executable}
import os, subprocess, sys
def record(sign):
    with open({str(log)!r}, "a") as out:
        print(sign, file=out)
assert "--jobs=1" in sys.argv
record(1)
status = subprocess.call([{str(CC)!r}, *sys.argv[1:]])
record(-1)
sys.exit(status)
""")
        driver.chmod(0o755)
        suite = self.root / "suite"
        suite.mkdir()
        for n in range(16):
            (suite / f"case{n:02}.tin").write_text(f"@test\nfun test{n}() {{}}\n")
        args = ("test", "suite", "--jobs=4", "--verbose")
        cold = self.invoke(*args)
        warm = self.invoke(*args)
        self.assertEqual(warm.stderr.count(HIT), 16)
        self.assertEqual(cold.stdout.count(b"PASS "), 16)
        self.assertEqual(cold.stdout, warm.stdout)
        events = list(map(int, log.read_text().splitlines()))
        self.assertEqual(events.count(1), 32)
        self.assertEqual(sum(events), 0)
        peak = max(sum(events[:i]) for i in range(len(events)))
        self.assertTrue(1 < peak <= 4, peak)
        for source in sorted(suite.glob("*.tin"))[2:]:
            source.unlink()
        self.assertEqual(self.invoke(*args).stdout.count(b"PASS "), 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
