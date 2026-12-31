"""Phase 2 receipts, including cross-command reuse in a live worker."""
import hashlib
import json
import os
import struct
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from batch import worker
from cache_modes import snapshot
from measure import CC, LIB, MAIN, ROOT, environment

HIT = b" ms check cache hit"


class CheckCache(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.cwd = self.root
        self.cache = self.root / "cache with spaces"
        self.env = environment(self.cache, 2)
        self.source = self.root / "main.tin"
        self.source.write_text("fun main() {}\n")

    def check(self, *flags, hit=False, status=0):
        def run(*args):
            return subprocess.run([CC, "check", *args, self.source], env=self.env,
                                  cwd=self.cwd, capture_output=True, timeout=10)

        actual = run("--verbose", *flags)
        self.assertEqual(actual.returncode, status, actual.stderr)
        self.assertEqual(HIT in actual.stderr, hit, actual.stderr)
        if hit:
            self.assertNotIn(b" ms checked", actual.stderr)
        ref = run("--fresh", *(f for f in flags if not f.startswith("--cache-mode=")))
        diagnostics = b"".join(line for line in actual.stderr.splitlines(True)
                               if not line.startswith(b"tinfold: "))
        self.assertEqual((status, actual.stdout, diagnostics), (ref.returncode, ref.stdout, ref.stderr))
        return diagnostics

    def marker(self):
        marker, = self.cache.glob("*/check/ok-*")
        self.assertRegex(marker.name, r"^ok-[a-f0-9]{64}$")
        return marker

    def test_modes_and_lifetime(self):
        self.check("--cache-mode=off")
        self.check("--cache-mode=read-only")
        self.assertFalse(self.cache.exists())
        self.check()
        marker = self.marker()
        self.assertEqual(marker.stat().st_size, 16)
        stamp = marker.parents[1] / ".last-prune"
        self.assertTrue(int(stamp.read_text()))
        os.utime(marker, (1, 1))
        before = snapshot(self.cache)
        self.check("--cache-mode=read-only", hit=True)
        self.check("--cache-mode=off")
        self.check("--cache-mode=read-only", "--check-library")
        self.assertEqual(before, snapshot(self.cache))
        self.check(hit=True)
        self.assertGreater(marker.stat().st_mtime, 1)
        old = marker.stat().st_ino
        self.check("--cache-mode=refresh")
        self.assertNotEqual(marker.stat().st_ino, old)
        stamp.write_text("1")
        os.utime(marker, (1, 1))
        self.source.write_text("fun main() { }\n")
        self.check()
        self.assertFalse(marker.exists())

    def test_corruption(self):
        self.check()
        marker = self.marker()
        header = marker.read_bytes()
        for bad in (b"", header[:-1], b"?" * 16, header + b"x"):
            marker.write_bytes(bad)
            self.check()
            self.assertEqual(marker.read_bytes(), header)
        marker.unlink()
        os.mkfifo(marker)
        self.check()
        self.check(hit=True)

    def test_bad_directory(self):
        self.cache.write_text("occupied")
        self.check()
        self.assertEqual(self.cache.read_text(), "occupied")

    def test_flags_and_authorization(self):
        self.source.write_text('import lib "lib"\nfun main() { lib.run(); }\n')
        (self.root / "lib.tin").write_text("pub fun run() {}\n")
        for flags in ((), ("--check-library",), ("--warn-copy=0",),
                      ("--no-overflow-checks",), ("--prove-checks=audit",),
                      ("--imports", "main=lib")):
            self.check(*flags)
            self.check(*flags, hit=True)
        self.check("--imports", "main=", status=1)
        self.check(hit=True)

    def test_canonical_path(self):
        self.source.write_text('import lib "lib"\nfun main() { lib.run(); }\n')
        link = self.root / "lib.tin"
        for name in ("a", "b"):
            target = self.root / (name + ".tin")
            target.write_text("pub fun run() {}\n")
            link.unlink(missing_ok=True)
            link.symlink_to(target)
            self.check()
            self.check(hit=True)

    def test_no_publication(self):
        self.check("--verify-deps")
        shutil.copyfile(MAIN / "support/large_copies.tin", self.source)
        for _ in range(2):
            self.assertIn(b"warning", self.check("--warn-copy=1"))
        self.source.write_text("fun main() { unknown(); }\n")
        for _ in range(2):
            self.check(status=1)
        self.assertFalse(self.cache.exists())

    def test_compiler_classification(self):
        folder = self.root / "compiler/src"
        folder.mkdir(parents=True)
        self.source = self.source.rename(folder / "main.tin")
        self.check()
        (self.root / "runtime").symlink_to(ROOT / "runtime")
        self.check()
        self.check(hit=True)

    def test_transitive_permission(self):
        self.source.write_text('import c "cee:api"\nimport b "bee:api"\nfun main() { c.run(); b.run(); }\n')
        for lib in ("bee", "cee"):
            (self.root / lib).mkdir()
        (self.root / "tinfold.json").write_text('{"deps":{"bee":{"path":"bee"},"cee":{"path":"cee"}}}')
        (self.root / "bee/api.tin").write_text('import c "cee:api"\npub fun run() { c.run(); }\n')
        (self.root / "cee/api.tin").write_text("pub fun run() {}\n")
        manifest = self.root / "bee/tinfold.json"
        manifest.write_text('{"deps":{"cee":{"path":"../cee"}}}')
        self.check()
        self.check(hit=True)
        manifest.write_text("{}")
        self.check(status=1)
        manifest.write_text('{"deps":{"cee":{"path":"../cee"}}}')
        (self.root / "cee/tinfold.json").write_text('{"deps":{"bee":{"path":"../bee"}}}')
        self.check(status=2)

    def test_rebinding(self):
        self.source.write_text('import c "cee:api"\nfun main() { c.run(); }\n')
        for lib in ("original", "local"):
            (self.root / lib).mkdir()
            (self.root / lib / "api.tin").write_text("pub fun run() {}\n")
        (self.root / "tinfold.json").write_text('{"deps":{"cee":{"path":"original"}}}')
        self.check()
        (self.root / "tinfold.local.json").write_text('{"deps":{"cee":{"path":"local"}}}')
        self.check()
        self.env["TINFOLD_NO_OVERRIDES"] = "1"
        self.check(hit=True)
        self.env["TINFOLD_LIBS"] = "cee=local"
        self.check(hit=True)
        (self.root / "local/api.tin").unlink()
        self.check(status=1)
        (self.root / "local/api.tin").write_text("pub fun run() {}\n")
        self.check(hit=True)

    def test_relative_library(self):
        self.source.write_text('import c "cee:api"\nfun main() { c.run(); }\n')
        for name in ("first", "second"):
            self.cwd = self.root / name
            library = self.cwd / "library"
            library.mkdir(parents=True)
            (library / "api.tin").write_text("pub fun run() {}\n")
            self.check("--lib", "cee=library")
            self.check("--lib", "cee=library", hit=True)
        # Bare program paths and namespaced imports are distinct in this tree.
        (self.root / "cee").mkdir()
        self.check("--lib", "cee=library", hit=True)

    def test_locked_snapshot(self):
        home = self.root / "home"
        rev = "a" * 40
        snapshot = home / "deps/owner/project" / rev
        src = snapshot / "src"
        src.mkdir(parents=True)
        for folder in ("std", "runtime"):
            (home / folder).symlink_to(ROOT / folder)
        (home / "bin").mkdir()
        (home / "bin/tinfold-lib").symlink_to(LIB)
        self.env["TINFOLD_HOME"] = str(home)
        self.source.write_text('import c "cee:api"\nfun main() { c.run(); }\n')
        tree = hashlib.sha256(b"tinfold-tree-v1\n")
        for name in ("api.tin", "unused.tin"):
            data = b"pub fun run() {}\n"
            (src / name).write_bytes(data)
            tree.update(struct.pack("<I", len(name)) + name.encode() + struct.pack("<Q", len(data)) + data)
        spec = dict(github="owner/project", ref="v1")
        (self.root / "tinfold.json").write_text(json.dumps(dict(deps=dict(cee=spec))))
        locked = dict(spec, rev=rev, sha256=tree.hexdigest())
        (self.root / "tinfold.lock").write_text(json.dumps(dict(version=1, deps=dict(cee=locked))))
        complete = snapshot / ".complete"
        complete.touch()
        self.check()
        self.check(hit=True)
        complete.unlink()
        self.check(status=2)
        complete.touch()
        skipped = snapshot / ".skipped-symlinks"
        skipped.write_text("danger\n")
        self.check(status=2)
        skipped.unlink()
        self.check("--verify-deps")
        (src / "unused.tin").write_text("// changed\n")
        self.check(hit=True)
        self.check("--verify-deps", status=2)

    def test_worker_warnings(self):
        shutil.copyfile(MAIN / "support/large_copies.tin", self.source)
        with worker(CC, ["--warn-copy=1"], self.env, self.root) as request:
            for _ in range(2):
                code, diagnostics, _, log = request(self.source)
                self.assertEqual(code, 0)
                self.assertIn(b"warning", diagnostics)
                self.assertNotIn(HIT, log)
        self.assertFalse(self.cache.exists())

    def compiler_tree(self):
        (self.root / "runtime").symlink_to(ROOT / "runtime")
        src = self.root / "compiler/src"
        src.mkdir(parents=True)
        self.source = src / "main.tin"
        self.source.write_text('import lib "lib"\nfun main() { lib.run(); }\n')
        dep = src / "lib.tin"
        dep.write_text("pub fun run() {}\n")
        return dep

    def test_preparse_worker(self):
        dep = self.compiler_tree()
        stamp = dep.stat()
        self.check()
        with worker(CC, [], self.env, self.root) as request, worker(
                CC, ["--fresh"], self.env, self.root) as reference:
            def compare(early):
                code, diagnostics, _, log = request(self.source)
                self.assertEqual((code, diagnostics), reference(self.source)[:2])
                self.assertEqual(b"check cache hit (pre-parse)" in log, early, log)

            compare(True)
            dep.write_text("pub fun bad() {}\n")
            os.utime(dep, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            compare(False)
            dep.write_text("pub fun run() {}\n")
            compare(True)
            target = dep.rename(dep.with_name("alias.tin"))
            dep.symlink_to(target)
            compare(False)
            compare(False)
            target.write_text("pub fun bad() {}\n")
            compare(False)
            dep.unlink()
            compare(False)

    def test_preparse_integrity_and_modes(self):
        self.compiler_tree()
        self.check()
        index, = self.cache.glob("*/check/deps-*")
        before = snapshot(self.cache)
        self.check("--cache-mode=read-only", hit=True)
        self.check("--cache-mode=off")
        self.assertEqual(before, snapshot(self.cache))
        with worker(CC, [], self.env, self.root) as request:
            good = index.read_bytes()
            for bad in (good[:-1], good + b"x", b"?" + good[1:], bytes(1048577)):
                index.write_bytes(bad)
                code, diag, _, log = request(self.source)
                self.assertEqual((code, diag), (0, b""))
                self.assertIn(HIT, log)
                self.assertNotIn(b"pre-parse", log)
            index.write_bytes(good)
            self.marker().unlink()
            self.assertNotIn(HIT, request(self.source)[3])
            self.assertIn(b"pre-parse", request(self.source)[3])
        self.check("--cache-mode=refresh")
        self.source.write_text("fun main() { bad(); }\n")
        self.check(status=1)

    def test_worker_reloads_dependencies(self):
        self.source.write_text('import lib "lib"\nfun main() { lib.run(); }\n')
        dep = self.root / "lib.tin"
        dep.write_text("pub fun run() {}\n")
        self.check()
        stamp = dep.stat()
        with worker(CC, [], self.env, self.root) as request, worker(
                CC, ["--fresh"], self.env, self.root) as reference:
            for name, status, hit in (("run", 0, True), ("bad", 1, False), ("bad", 1, False),
                                      ("run", 0, True), ("new", 0, False), ("new", 0, True)):
                if name == "new":
                    self.source.write_text('import lib "lib"\nfun main() { lib.new(); }\n')
                dep.write_text(f"pub fun {name}() {{}}\n")
                os.utime(dep, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                code, diagnostics, _, log = request(self.source)
                self.assertEqual((code, diagnostics), reference(self.source)[:2])
                self.assertEqual((code, HIT in log), (status, hit), log)
        self.check(hit=True)


if __name__ == "__main__":
    unittest.main(verbosity=2)
