"""Offline contract tests. Build temporary Git trees without touching the checkout."""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from direct_inputs import fields, git
from direct_jobs import account
from direct_plan import LINUX, MAC, TABLE, plan
import direct_verify as verify


class Trees(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(temp.name)
        git("init", "-q")
        self.write("evals/suites.txt", "")
        self.write("std/c.tin", "pub fun c() {}")
        self.write("std/b.tin", 'import c "std:c"')
        self.write("std/a.tin", 'import b "std:b"')
        self.case("chain", 'import a "std:a"')
        self.case("consumer", 'import _ "std:c"')
        self.case("own", "fun main() {}")
        self.case("watched", "", "watch=std/c.tin\n")
        self.write(TABLE, "std/c.tin\towner\tevals/mainline/demo/own.expect\n")
        self.start = self.tree()

    def write(self, path, text):
        p = Path(path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def case(self, name, code, meta=""):
        self.write("evals/mainline/demo/" + name + ".tin", code)
        self.write("evals/mainline/demo/" + name + ".expect", "exit=0\n" + meta)

    def tree(self):
        git("add", "-A")
        return git("write-tree").decode().strip()

    def select(self, base=None):
        return plan(base or self.start, self.tree(), [MAC, LINUX])

    def test_direct_only(self):
        self.write("std/c.tin", "pub fun c() { return; }")
        mac, linux = self.select()
        self.assertEqual(mac["cases"], linux["cases"])
        self.assertEqual(mac["cases"]["mainline/debug"],
                         ["demo/consumer.tin", "demo/own.tin", "demo/watched.tin"])
        self.assertEqual(mac["jobs"], ["library", "sources"])
        self.assertNotIn("demo/chain.tin", str(mac))

    def test_unchanged_revert_prose(self):
        self.write("docs/notes.md", "edited")
        for item in self.select() + plan(self.start, self.start, [MAC]):
            self.assertFalse(item["jobs"] or item["cases"])

    def test_new_case_and_removed_owner(self):
        self.case("new", "fun main() {}")
        self.assertEqual(self.select()[0]["cases"]["mainline/debug"], ["demo/new.tin"])
        self.write(TABLE, "")
        with self.assertRaisesRegex(ValueError, "missing owner"):
            self.select()

    def test_new_unowned(self):
        self.write("std/new.tin", "")
        with self.assertRaisesRegex(ValueError, "std/new.tin"):
            self.select()

    def test_invalid_watch(self):
        for value in ("../x", "/x", "bad", "std/../x"):
            self.case("bad", "", f"watch={value}\n")
            with self.assertRaises(ValueError):
                self.select()

    def test_blocks(self):
        meta = fields(b"stdout <<STOP\r\nwatch=not-real\r\nSTOP\r\nwatch=std/b.tin\nwatch=std/c.tin")
        self.assertEqual(meta["watch"], ["std/b.tin", "std/c.tin"])

    def test_peer_and_shared_source(self):
        self.case("pair", "", "same_as=demo/own.tin\n")
        self.case("alias", "", "file=demo/own.tin\n")
        base = self.tree()
        self.write("evals/mainline/demo/own.tin", "// edit")
        self.assertEqual(self.select(base)[0]["cases"]["mainline/debug"],
                         ["demo/alias.tin", "demo/own.tin", "demo/pair.tin"])

    def test_missing_shadow_and_delete(self):
        self.case("shadow", 'import a "foo"', "args=--import-root support/other\n")
        self.write("evals/mainline/support/other/foo.tin", "")
        base = self.tree()
        path = Path("evals/mainline/foo.tin")
        self.write(path, "new")
        self.assertEqual(self.select(base)[0]["cases"]["mainline/debug"], ["demo/shadow.tin"])
        base = self.tree()
        path.unlink()
        self.assertEqual(self.select(base)[0]["cases"]["mainline/debug"], ["demo/shadow.tin"])

    def test_platform_modes(self):
        self.write("evals/mainline/platform/linux-x64/p.tin", "")
        self.write("evals/mainline/platform/linux-x64/p.expect", "exit=0\nargs=--mem-hooks\n")
        mac, linux = self.select()
        self.assertEqual(mac["cases"], {})
        self.assertEqual(set(linux["cases"]), {"mainline/" + m for m in
                                              ("debug", "release", "lld-debug", "lld-release")})

    def test_unknown_never_empty(self):
        self.write("other/input", "x")
        self.assertEqual(self.select()[0]["jobs"], ["full"])

    def test_deleted_input(self):
        self.write("evals/mainline/demo/watched.expect", "exit=0\n")
        self.write(TABLE, "")
        Path("std/c.tin").unlink()
        self.assertEqual(self.select()[0]["cases"]["mainline/debug"],
                         ["demo/consumer.tin", "demo/own.tin", "demo/watched.tin"])

    def test_manifest_rebinding(self):
        self.case("lib", 'import p "pkg:mod"')
        self.write("tinfold.json", '{"deps":{"pkg":{"path":"first"}}}')
        base = self.tree()
        self.write("tinfold.json", '{"deps":{"pkg":{"path":"second"}}}')
        self.assertEqual(self.select(base)[0]["cases"]["mainline/debug"], ["demo/lib.tin"])

    def test_targets(self):
        for target in [MAC, LINUX]:
            result = verify.prepare(self.start, [target], {}, base=self.start)[0][0]
            self.assertEqual(result["target"], target)
            self.assertFalse(result["jobs"])

    def test_result_accounting(self):
        results = Path("observations")
        row = json.dumps(dict(case="gap.tin", outcome="fail")) + "\n"
        results.write_text(row)
        account(results, ["gap.tin"])
        with self.assertRaises(ValueError):
            account(results, ["gap.tin", "other.tin"])
        results.write_text(row * 2)
        with self.assertRaises(ValueError):
            account(results, ["gap.tin"])

    def test_sweep_only_own_scratch(self):
        root = Path("state")
        for path in ("work-unrelated", "work-orphan"):
            (root / path).mkdir(parents=True)
        (root / "work-orphan/.direct-scratch").touch()
        with verify.exclusive(root):
            self.assertTrue((root / "work-unrelated").exists())
            self.assertFalse((root / "work-orphan").exists())

    def test_full_checks_ownership(self):
        with self.assertRaisesRegex(ValueError, "missing owners"):
            verify.validate_full(self.start)

    def test_publish_only_after_all_targets(self):
        root = Path("state")
        with patch.object(verify, "identity", return_value=("digest", None)), \
                patch.object(verify, "validate_full"), \
                patch.object(verify, "revision", return_value=self.start), \
                patch.object(verify, "tree_of", return_value=self.start), \
                patch.object(verify, "execute", side_effect=[{}, KeyboardInterrupt()]):
            with self.assertRaises(KeyboardInterrupt):
                verify.verify([MAC, LINUX], root=root, ref="HEAD")
        self.assertFalse(verify.read_state(root))

    def test_corrupt_and_environment(self):
        root = Path("state")
        root.mkdir()
        verify.publish(root, {MAC: dict(env="old", policy=verify.SCHEMA, tree=self.start)})
        data = verify.read_state(root)
        self.assertEqual(verify.prior(data[MAC], "old"), self.start)
        self.assertIsNone(verify.prior(data[MAC], "new"))
        self.assertLess((root / "verified.json").stat().st_size, 4096)
        (root / "verified.json").write_text("{}")
        self.assertFalse(verify.read_state(root))

    def test_scratch_deleted_after_failure(self):
        root = Path("state").resolve()
        root.mkdir()
        with patch.object(verify, "invoke", side_effect=KeyboardInterrupt()):
            with self.assertRaises(KeyboardInterrupt):
                verify.execute(dict(tree=self.start, jobs=["full"], cases={}, target=MAC), None, 1, root)
        self.assertFalse(list(root.iterdir()))


if __name__ == "__main__":
    unittest.main()
