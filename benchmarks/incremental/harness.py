"""Cross-process checks for stable test sources and live completion records."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from batch import worker
from cache_modes import snapshot
from measure import CC, environment


class Harness(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.src = self.root / "case.tin"
        self.cache = self.root / "other project/cache"
        self.cache.parent.mkdir()
        (self.cache.parent / "tinfold.json").write_text("invalid")
        self.env = environment(self.cache, 2)
        self.manifest = self.root / "tinfold.json"
        self.src.write_text("@test(comptime)\nfun constant() {}\n")

    def invoke(self, *flags, status=0):
        p = subprocess.run([CC, "test", self.src, *flags], cwd=self.root, env=self.env,
                           capture_output=True, timeout=30)
        self.assertEqual(p.returncode, status, (p.stdout, p.stderr))
        return p.stdout, p.stderr

    def runner(self):
        path, = self.cache.glob("*/test-harnesses/*/runner.tin")
        return path

    def test_comptime(self):
        self.env["TINFOLD_CC"] = "/nonexistent/compiler"
        for named in (False, True):
            if named:
                self.manifest.write_text('{"name":"sample"}')
            _, cold = self.invoke("--verbose")
            self.assertIn(b" ms checked", cold)
            self.assertNotIn(b"check cache hit", cold)
            runner = self.runner()
            inode = runner.stat().st_ino
            self.assertEqual(hashlib.sha256(runner.read_bytes()).hexdigest(), runner.parent.name)
            self.assertNotIn(b"__tf_worker", runner.read_bytes())
            for flags in ((), ("--interpret",), ("--isolate",)):
                _, log = self.invoke("--verbose", *flags)
                self.assertIn(b"check cache hit", log)
                self.assertEqual(runner.stat().st_ino, inode)
            self.assertNotIn(b"check cache hit", self.invoke("--verbose", "--cache-mode=refresh")[1])
            self.assertNotEqual(runner.stat().st_ino, inode)
        self.assertEqual(len(list(self.cache.glob("*/check/ok-*"))), 2)
        self.assertFalse(list(self.cache.rglob("*.o")))

    def test_comptime_dependency_edit(self):
        dep = self.root / "helper.tin"
        dep.write_text("pub fun value() -> usize { return 1; }\n")
        self.src.write_text('import helper "helper"\n@test(comptime)\nfun invariant() {\n'
                            '    if helper.value() != 1 { @panic("bad value"); }\n}\n')
        self.invoke()
        self.assertIn(b"check cache hit", self.invoke("--verbose")[1])
        stamp = dep.stat()
        dep.write_text("pub fun value() -> usize { return 2; }\n")
        os.utime(dep, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        fresh = self.invoke("--fresh", status=1)
        self.assertIn(b"bad value", fresh[1])
        self.assertEqual(self.invoke(status=1), fresh)

    def test_worker_recovers_and_continues(self):
        self.src.write_text('@test\nfun broken() { @panic("expected"); }\n@test\nfun later() {}\n')
        for flags in ((), ("--interpret",)):
            out, err = self.invoke(*flags, status=1)
            self.assertIn(b"later", out)
            self.assertIn(b"broken", err)
            self.assertNotIn(b"completion report", err)

    def test_modes(self):
        self.invoke("--cache-mode=read-only")
        self.invoke("--fresh")
        self.assertFalse(self.cache.exists())
        self.invoke()
        runner = self.runner()
        good = runner.read_bytes()
        before = snapshot(self.cache)
        self.assertIn(b"check cache hit", self.invoke("--verbose", "--cache-mode=read-only")[1])
        self.invoke("--fresh")
        self.assertEqual(before, snapshot(self.cache))
        runner.write_bytes(b"!" * len(good))
        before = snapshot(self.cache)
        self.assertNotIn(b"check cache hit", self.invoke("--verbose", "--cache-mode=read-only")[1])
        self.assertEqual(before, snapshot(self.cache))
        self.invoke()
        self.assertEqual(runner.read_bytes(), good)
        blocked = self.root / "blocked"
        blocked.write_text("file")
        self.invoke(f"--cache-dir={blocked}")

    def test_display_paths(self):
        self.src = self.src.rename(self.root / 'quoted "case".tin')
        for named in (False, True):
            if named:
                self.manifest.write_text('{"name":"sample"}')
            for body in ('@test(comptime)\nfun broken() { missing(); }\n',
                         '@test\nfun broken() { @panic("failed"); }\n'):
                self.src.write_text(body)
                fresh = self.invoke("--fresh", status=1)
                self.assertIn(os.fsencode(self.src) + b":2:", fresh[1])
                self.assertNotIn(b"runner.tin", fresh[1])
                self.assertEqual(self.invoke(status=1), fresh)

    def test_no_manifest(self):
        self.manifest.write_text("invalid")
        self.invoke("--no-manifest")
        self.assertIn(b"check cache hit", self.invoke("--no-manifest", "--verbose")[1])

    def test_live_completion(self):
        self.src.write_text('import env "std:env"\nimport io "std:io"\n'
                            '@test\nfun early() { io.write_stdout(b"TF_TEST_V1 0 PASS\\n")!; env.exit(0); }\n'
                            '@test\nfun later() {}\n')
        for flags in ((), ("--isolate",), ("--interpret",), ("--interpret", "--isolate")):
            out, err = self.invoke(*flags, status=1)
            self.assertIn(b"TF_TEST_V1 0 PASS", out)
            self.assertIn(b"completion report", err)
            self.assertEqual(b"later" in out, "--isolate" in flags)

    def test_invalid_frames(self):
        for record in ("TF_TEST_V1 0 PASS", "TF_TEST_V1 99 PASS", "TF_TEST_V2 0 PASS"):
            self.src.write_text('import env "std:env"\nimport fs "std:fs"\n@test\nfun corrupt() {\n'
                                '    path := env.get(b"TINFOLD_TEST_REPORT")! or { return; };\n'
                                '    fs.write_file(&path, b"' + record + '\\n")!;\n}\n')
            _, err = self.invoke("--interpret", status=1)
            self.assertIn(b"completion report", err)

    def test_batch_identity(self):
        self.manifest.write_text('{"name":"sample"}')
        runner = self.root / "generated.tin"
        runner.write_text("fun main() {}\n")
        flags = ["--manifest", self.manifest, "--lib", f"sample={self.root}"]
        frame = b"\0".join(map(os.fsencode, (runner, self.src, self.src)))
        with worker(CC, flags, self.env, self.root) as request:
            self.assertEqual(request(frame)[:2], (0, b""))
            self.assertIn(b"check cache hit", request(frame)[3])
            self.assertNotIn(b"check cache hit", request(runner)[3])
            self.assertEqual(request(frame + b"\0extra")[0], 2)
            runner.write_text("fun main() { missing(); }\n")
            code, diag, _, _ = request(frame)
            self.assertEqual(code, 1)
            self.assertIn(os.fsencode(self.src), diag)
            self.assertIn(os.fsencode(runner), request(runner)[1])
            cli = subprocess.run([CC, "check", *flags, "--test-entry", self.src,
                                  f"--display-path={self.src}", runner], cwd=self.root,
                                 env=self.env, capture_output=True, timeout=10)
            self.assertEqual((cli.returncode, cli.stderr), (code, diag))


if __name__ == "__main__":
    unittest.main(verbosity=2)
