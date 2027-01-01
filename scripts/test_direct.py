"""Offline contract tests. Build temporary Git trees without touching the checkout."""
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import struct
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from direct_collect import decode
from direct_inputs import Tree, fields, git, snapshot
from direct_jobs import account, feature_changes
from direct_plan import LINUX, MAC, TABLE, plan
import direct_jobs as jobs
import direct_verify as verify
import direct_index as index


@unittest.skipUnless(Path("build/release2/tinfold").is_file(), "requires freshly built compiler")
class CompilerReports(unittest.TestCase):
    def test_emit_ir_skips_native_tools(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder, "program")
            ir = Path(folder, "proof.ll")
            cmd = ["build/release2/tinfold", "build", "--cache-mode=off"]
            source = "evals/mainline/support/empty_program.tin"
            subprocess.run([*cmd, "--cc=/missing/clang", "--emit-ir", "-o", ir, source], check=True)
            self.assertEqual(list(Path(folder).iterdir()), [ir])
            self.assertTrue(ir.stat().st_size)
            subprocess.run([*cmd, "-o", out, source], check=True)
            self.assertEqual(ir.read_bytes(), out.with_suffix(".ll").read_bytes())

    def test_batch_reports_do_not_change_ordinary_checks(self):
        source = b"modules/comptime_import_folders.tin"
        missing = b"modules/diag_decl_discard_import.tin"
        prefix = b"\0deps\0"
        requests = [prefix + source, missing, prefix + missing, source]
        wire = b"".join(struct.pack("<I", len(item)) + item for item in requests)
        root = Path.cwd()
        output = subprocess.check_output(
            [root / "build/release2/tinfold", "batch-check", "--cache-mode=off", "--source-root", "."],
            input=wire, cwd=root / "evals/mainline", env=dict(os.environ, TINFOLD_HOME=str(root)))
        self.assertEqual(output[:2], b"OK")
        frames = []
        pos = 2
        for expected in (0, 1, 0, 0):
            status, size = struct.unpack_from("<BI", output, pos)
            self.assertEqual(status, expected)
            pos += 5
            frames.append(output[pos:pos+size])
            pos += size
        self.assertEqual(len(output), pos)
        bindings, features = decode(frames[0])
        self.assertTrue(features["threads"])
        self.assertFalse(features["no_such_feature"])
        self.assertEqual(set(bindings.values()), {
            "std/io.tin", "std/fmt.tin", "evals/mainline/support/main_folder/backend.tin",
            "evals/mainline/support/boot_folder/backend.tin"})
        self.assertIn(b"E0307", frames[1])
        self.assertEqual(decode(frames[2]), ({"std:bogus": ""}, {}))
        self.assertEqual(frames[3], b"")


class SelectedVerification(unittest.TestCase):
    def test_eligibility(self):
        request = dict(jobs=["runner", "planner", "sources"], cases={"mainline/debug": ["one.tin"]})
        self.assertTrue(verify.small_selection(request))
        self.assertTrue(verify.small_selection(dict(request, jobs=["library"])))
        for job in ("full", "fixed_point", "seed", "lsp", "unknown"):
            self.assertFalse(verify.small_selection(dict(request, jobs=[job])))
        script = dict(request, reasons={"job:runner": ["eval-runner/build.sh"]})
        self.assertFalse(verify.small_selection(script))
        for updates in [dict(refresh="all"), dict(feature_checks={"x": {}}),
                        dict(cases={"mainline/lld-debug": ["one.tin"]}),
                        dict(cases={"mainline/debug": list(range(19))}), dict(jobs=["planner"], cases={})]:
            self.assertFalse(verify.small_selection(dict(request, **updates)))

    def test_ir_mismatch_fails(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(jobs, "run"):
            driver = Path(folder, "tinfold")
            driver.with_suffix(".ll").write_bytes(b"abc")
            driver.with_name("proof.ll").write_bytes(b"abd")
            with self.assertRaisesRegex(ValueError, "IR differ"):
                jobs.compare_ir(driver)

    def test_later_target_failure_cancels_earlier_target(self):
        def execute(plan, image, budget, root, cancel):
            if plan["target"] == LINUX:
                raise ValueError("linux failed")
            if not cancel.wait(3):
                raise AssertionError("Mac was not cancelled")

        plans = [dict(tree="HEAD", target=t, jobs=["runner"], cases={}) for t in (MAC, LINUX)]
        identities = {t: ("env", None) for t in (MAC, LINUX)}
        with patch.object(os, "cpu_count", return_value=10), patch.object(verify, "execute", execute):
            with self.assertRaisesRegex(ValueError, "linux failed"):
                verify.run_targets(plans, identities, None, None, False)

    def test_target_failure_and_manual_budget(self):
        plans = [dict(tree="HEAD", target=t, jobs=["runner"], cases={}) for t in (MAC, LINUX)]
        identities = {t: ("env", None) for t in (MAC, LINUX)}
        with patch.object(os, "cpu_count", return_value=10), patch.object(verify, "execute") as execute:
            verify.run_targets(plans, identities, 1, None, False)
            self.assertEqual([call.args[2] for call in execute.call_args_list], [1, 1])
            self.assertTrue(all("stage1" not in call.args[0] for call in execute.call_args_list))
            execute.reset_mock()
            execute.side_effect = [None, ValueError("failed target")]
            with self.assertRaisesRegex(ValueError, "failed target"):
                verify.run_targets(plans, identities, None, None, False)
            self.assertTrue(all(call.args[0]["stage1"] for call in execute.call_args_list))


class GitFixture(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(temp.name)
        git("init", "-q")

    def write(self, path, text):
        p = Path(path)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)

    def tree(self):
        git("add", "-A")
        return git("write-tree").decode().strip()


class Trees(GitFixture):
    def setUp(self):
        super().setUp()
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

    def case(self, name, code, meta=""):
        self.write("evals/mainline/demo/" + name + ".tin", code)
        self.write("evals/mainline/demo/" + name + ".expect", "exit=0\n" + meta)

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
        self.assertIn("demo/consumer.tin", mac["cases"]["mainline/interpret"])
        tree = Tree(snapshot(self.tree()), {})
        key = "evals/mainline/demo/consumer.expect"
        self.assertTrue(dict(tree.cases({key: ({"std:c": "std/c.tin"}, {})}))[key].interpret)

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

    def test_toolchain_overlay_precedes_std(self):
        key = "evals/mainline/demo/patched.expect"
        path = "evals/mainline/support/overlay/std/c.tin"
        self.case("patched", 'import _ "std:c"', "toolchain=support/overlay\n")
        self.write(path, "patched")
        tree = Tree(snapshot(self.tree()), {})
        for reports in (None, {key: ({"std:c": "std/c.tin"}, {})}):
            inputs = dict(tree.cases(reports))[key].inputs
            self.assertIn(path, inputs)
            self.assertNotIn("std/c.tin", inputs)

    def test_feature_table_replay(self):
        self.case("feature", 'comptime if @has_feature("future") {}')
        self.write(index.FEATURES, "before")
        self.write(TABLE, Path(TABLE).read_text() + index.FEATURES + "\towner\tjob:fixed_point\n")
        base = self.tree()
        self.write(index.FEATURES, "after")
        for result in self.select(base):
            self.assertEqual(result["cases"]["mainline/debug"], ["demo/feature.tin"])

    def test_zero_job_deletion_reconciles(self):
        root = Path(".git/state")
        root.mkdir()
        token = index.save(root, self.indexed())
        prior = dict(tree=self.start, env="stable", policy=verify.SCHEMA, index=token)
        verify.publish(root, {MAC: prior})
        for path in Path("evals/mainline/demo").glob("consumer.*"):
            path.unlink()
        tree = self.tree()
        with patch.object(verify, "identity", return_value=("stable", None)), \
                patch.object(verify, "revision", return_value=tree), \
                patch.object(verify, "tree_of", return_value=tree):
            result = verify.verify([MAC], root=root, ref="HEAD")[0]
        self.assertFalse(result["cases"] or result["jobs"])
        state = verify.read_state(root)[MAC]
        self.assertEqual(state["tree"], tree)
        updated = index.load(root, state["index"])
        self.assertNotIn("evals/mainline/demo/consumer.expect", updated["names"])
        self.assertEqual(index.lookup(updated, tree, MAC, {"std/c.tin"})["cases"]["mainline/debug"],
                         ["demo/own.tin", "demo/watched.tin"])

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

    def test_script_jobs_match_index_and_replay(self):
        idx = self.indexed()
        for script, jobs in (("local-evals.py", ["planner"]), ("test_direct.py", ["planner"]),
                             ("direct_jobs.py", ["planner", "runner"]), ("direct_index.py", ["full"])):
            path = "scripts/" + script
            base = self.tree()
            self.write(path, "# changed")
            tree = self.tree()
            for expected in self.select(base):
                self.assertEqual(expected["jobs"], jobs)
                self.assertEqual(index.lookup(idx, tree, expected["target"], {path}), expected)

    def test_script_edits_preserve_selected_cases(self):
        for name in ("local-evals.py", "test_local_evals.py", "direct_jobs.py"):
            self.write("scripts/" + name, "# edit")
        self.case("consumer", "fun main() {}")
        for result in self.select():
            self.assertEqual(result["jobs"], ["planner", "runner"])
            self.assertEqual(result["cases"]["mainline/debug"], ["demo/consumer.tin"])

    def test_planner_only_needs_no_build(self):
        self.write("scripts/local-evals.py", "")
        self.write("scripts/test_direct.py", "")
        root = Path(".git/state")
        root.mkdir()
        token = index.save(root, self.indexed())
        prior = dict(tree=self.start, env="stable", policy=verify.SCHEMA, index=token)
        with patch.object(verify, "identity", return_value=("stable", None)):
            requests, _ = verify.prepare(self.tree(), [MAC], {MAC: prior}, root=root)
        self.assertEqual(requests[0]["jobs"], ["planner"])
        self.assertNotIn("refresh", requests[0])
        target = Path("plan.json")
        target.write_text(json.dumps(requests[0]))
        with patch.object(jobs.platform, "system", return_value="Darwin"), \
                patch.object(jobs.platform, "machine", return_value="arm64"), patch.object(jobs, "run") as run:
            jobs.execute(target, "4")
            run.assert_called_once()
            self.assertIn("unittest", run.call_args.args)
            Path("scripts/test_direct.py").unlink()
            with self.assertRaisesRegex(ValueError, "missing planner tests"):
                jobs.execute(target, "4")

    def test_new_unowned_script(self):
        self.write("scripts/direct_extra.py", "")
        with self.assertRaisesRegex(ValueError, "register a check.*direct_extra.py"):
            self.select()
        with self.assertRaisesRegex(ValueError, "missing owners.*direct_extra.py"):
            verify.validate_full(self.tree())
        self.write(TABLE, Path(TABLE).read_text() + "scripts/direct_extra.py\tinput\tjob:runner\n")
        self.assertEqual(self.select()[0]["jobs"], ["runner"])
        self.write(TABLE, Path(TABLE).read_text().replace("job:runner", "job:full"))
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

    def indexed(self):
        entries = Tree(snapshot(self.start), {})
        rows = {k: [sorted(v.inputs - {k}), v.peer, v.interpret, list(v.requires), False, {}, False]
                for k, v in entries.cases()}
        return index.build(rows)

    def test_warm_plan_no_scans(self):
        idx = self.indexed()
        self.assertEqual(index.build(index.unpack(idx)), idx)
        root = Path(".git/state")
        root.mkdir()
        token = index.save(root, idx)
        prior = dict(tree=self.start, env="same", policy=verify.SCHEMA, index=token)
        self.write("std/c.tin", "pub fun c() { return; }")
        tree = self.tree()
        self.assertEqual(index.modified(self.start, tree), {"std/c.tin"})
        expected = self.select()
        with patch.object(verify, "identity", return_value=("same", None)), \
                patch.object(Tree, "cases", side_effect=AssertionError("unexpected scan")):
            plans, _ = verify.prepare(tree, [MAC, LINUX], {MAC: prior, LINUX: prior}, root=root)
            self.assertEqual(plans, expected)
            (root / ("index-" + token)).write_bytes(b"bad")
            self.assertEqual(verify.prepare(tree, [MAC], {MAC: prior}, root=root)[0][0]["jobs"], ["full"])

    def test_indexed_planner_edit_with_filtered_case(self):
        key = "evals/mainline/demo/consumer.expect"
        self.write(key, "exit=0\nrequires=linux-x64\n")
        self.write("scripts/local-evals.py", "# edit")
        tree = self.tree()
        idx = self.indexed()
        delta = {key, "scripts/local-evals.py"}
        mac = index.lookup(idx, tree, MAC, delta)
        self.assertEqual(mac["jobs"], ["planner"])
        self.assertFalse(mac["cases"])
        self.assertNotIn("refresh", mac)
        self.assertTrue(mac["reconcile"])
        linux = index.lookup(idx, tree, LINUX, delta)
        self.assertEqual(linux["refresh"], [key])
        self.assertEqual(linux["cases"]["mainline/debug"], ["demo/consumer.tin"])

    def test_refresh_changed_entry(self):
        idx = self.indexed()
        path = "evals/mainline/demo/consumer"
        self.write(path + ".tin", 'import _ "std:a"')
        result = index.lookup(idx, self.tree(), MAC, {path + ".tin"})
        self.assertEqual(result["refresh"], [path + ".expect"])
        self.write(path + ".expect", "exit=0\ncommand=check\n")
        result = index.lookup(idx, self.tree(), MAC, {path + ".expect"})
        self.assertNotIn("mainline/interpret", result["cases"])
        self.assertEqual(result["refresh"], [path + ".expect"])

    def test_inactive_import_and_feature_queries(self):
        key = "evals/mainline/demo/consumer.expect"
        tree = Tree(snapshot(self.start), {})
        report = ({"std:c": "std/c.tin"}, {"available": True, "future": False})
        cases = dict(tree.cases({key: report}))
        rows = {key: [sorted(cases[key].inputs - {key}), "", True, [], False, report[1], False]}
        idx = index.build(rows)
        inactive = "evals/mainline/support/inactive.tin"
        self.assertFalse(index.lookup(idx, self.start, MAC, {inactive})["cases"])
        result = index.lookup(idx, self.start, MAC, {index.FEATURES}, {index.FEATURES: {"job:fixed_point"}})
        self.assertEqual(result["feature_checks"], {key: report[1]})
        self.assertEqual(result["refresh"], [key])

    def test_feature_answer_changes_only(self):
        key = "evals/mainline/demo/consumer.expect"
        other = "evals/mainline/demo/own.expect"
        proposal = dict(target=MAC, tree=self.start, cases={},
                        feature_checks={key: {"future": False}, other: {"known": True}})
        rows = {k: [[], "", True, [], False, f, False] for k, f in proposal["feature_checks"].items()}
        feature_changes(proposal, rows)
        self.assertEqual(proposal["cases"], {})
        rows[key][5] = {"future": True}
        feature_changes(proposal, rows)
        for mode in ("debug", "release", "interpret"):
            self.assertEqual(proposal["cases"]["mainline/" + mode], ["demo/consumer.tin"])

    def test_publish_and_reuse_index(self):
        root = Path(".git/state")
        rows = index.unpack(self.indexed())
        with patch.object(verify, "identity", return_value=("same", None)), \
                patch.object(verify, "validate_full"), patch.object(verify, "revision", return_value=self.start), \
                patch.object(verify, "tree_of", return_value=self.start), \
                patch.object(verify, "execute", return_value=rows):
            verify.verify([MAC, LINUX], root=root, ref="HEAD")
            prior = verify.read_state(root)
            self.assertEqual(prior[MAC]["index"], prior[LINUX]["index"])
            self.assertEqual(len(list(root.glob("index-*"))), 1)
            requests = verify.prepare(self.start, [MAC, LINUX], prior, root=root)[0]
            self.assertTrue(all(not r["jobs"] and not r["cases"] for r in requests))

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
        with patch.dict(os.environ, CC="custom", CFLAGS="-O3"), \
                patch.object(verify, "invoke", side_effect=KeyboardInterrupt()) as child:
            with self.assertRaises(KeyboardInterrupt):
                verify.execute(dict(tree=self.start, jobs=["full"], cases={}, target=MAC), None, 1, root)
        self.assertNotIn("CC", child.call_args.kwargs["env"])
        self.assertNotIn("CFLAGS", child.call_args.kwargs["env"])
        self.assertFalse(list(root.iterdir()))


local = runpy.run_path(str(Path(__file__).with_name("local-evals.py")))


class LocalEvals(GitFixture):
    def setUp(self):
        super().setUp()
        self.case = Path("evals/mainline/demo/one.tin")
        self.module = Path("std/point.tin")
        self.write(self.case, 'import p "std:point"\n')
        self.write(self.case.with_suffix(".expect"), "exit=0\n")
        self.write(self.module, "// original\n")
        self.write(TABLE, "std/point.tin\towner\tevals/mainline/demo/one.expect\n")
        self.base = self.tree()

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
