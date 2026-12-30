"""Harness tests with synthetic measurements and temporary report files."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import builds
import run
from report import render
from cases import inputs
from regression import Thresholds, compare_snapshots, snapshot

WORK = [("nsieve", size, answer) for size, answer in inputs("nsieve", "full")]


def report():
    rows = [dict(case=c, size=n, answer=a, language="tinfold", median_ms=100, peak_bytes=2**23)
            for c, n, a in WORK]
    return dict(results=rows, host=run.platform.platform(),
                builds={"tinfold": {"programs": {"bench": {"binary_bytes": 200000}}}})


class RegressionTest(unittest.TestCase):
    def test_external_compiler_uses_this_checkout(self):
        cmd = builds.command("jsonbench", "tinfold", "/other/build/tinfold")
        self.assertIn(f"--home={builds.ROOT}", cmd)

    def test_zero_rss_still_allows_time_comparison(self):
        data = report()
        data["results"][0]["peak_bytes"] = 0
        before = snapshot(data, WORK, ["tinfold"])
        data["results"][0].update(peak_bytes=1024, median_ms=125)
        after = snapshot(data, WORK, ["tinfold"])
        for old, new in [(before, after), (after, before)]:
            self.assertEqual(compare_snapshots(old, new)["unavailable"], 1)
        self.assertEqual(compare_snapshots(before, after)["regressions"], 1)

    def test_memory_default_matches_cli(self):
        with patch.object(run, "footprint", return_value=1000), patch.object(
                run, "sample", return_value=dict(wall_ms=1, rss_bytes=2000)), redirect_stdout(StringIO()):
            rows = run.compare(*WORK[0], ["tinfold"], 1)
            expected = 1000 if run.sys.platform == "darwin" else 2000
            self.assertEqual(rows[0]["peak_bytes"], expected)

    def test_reject_missing_footprint(self):
        data = report()
        data["memory_metric"] = "footprint"
        for value in (0, None):
            data["results"][0]["peak_bytes"] = value
            with self.assertRaisesRegex(ValueError, "invalid measurement"):
                snapshot(data, WORK, ["tinfold"])

    @patch.object(run, "DEFAULT_MEMORY", "footprint")
    def test_footprint_uses_warmup_and_rejects_mixed_metrics(self):
        with patch.object(run, "footprint", return_value=1000), patch.object(
                run, "sample", return_value=dict(wall_ms=1, rss_bytes=2000)), redirect_stdout(StringIO()):
            rows = run.compare(*WORK[0], ["tinfold"], 1, memory="footprint")
            self.assertEqual(rows[0]["peak_bytes"], 1000)
        with TemporaryDirectory() as tmp:
            base = Path(tmp) / "old.json"
            base.write_text(json.dumps(report()))
            with self.assertRaisesRegex(ValueError, "memory metric"):
                run.load_baseline(base, Path(tmp) / "out.json", WORK, ["tinfold"], "footprint")

    def test_subset_and_program_deduplication(self):
        old = snapshot(report(), WORK, ["tinfold"])
        self.assertEqual(len(old), 5)
        subset = snapshot(report(), WORK[:1], ["tinfold"])
        self.assertEqual(len(subset), 3)
        with self.assertRaises(ValueError):
            compare_snapshots(old, subset)

    def test_reject_missing_duplicate_mismatched_and_invalid(self):
        for field, value in [("answer", "wrong"), ("size", 999), ("median_ms", float("nan")),
                             ("peak_bytes", -1), ("language", "zig")]:
            data = report()
            data["results"][0][field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                snapshot(data, WORK, ["tinfold"])
        data = report()
        data["results"].append(data["results"][0])
        with self.assertRaisesRegex(ValueError, "duplicate"):
            snapshot(data, WORK, ["tinfold"])
        with self.assertRaisesRegex(ValueError, "malformed"):
            snapshot({"results": report()["results"]}, WORK, ["tinfold"])

    def test_relative_and_absolute_limits(self):
        before = snapshot(report(), WORK[:1], ["tinfold"])
        after = {k: v + {"median_ms": 10, "peak_bytes": 524288, "binary_bytes": 4096}[k[-1]]
                 for k, v in before.items()}
        result = compare_snapshots(before, after)
        self.assertEqual([c["metric"] for c in result["changes"] if c["regression"]], ["peak_bytes"])
        custom = Thresholds(time_pct=9, memory_pct=7, binary_pct=0)
        result = compare_snapshots(before, after, custom)
        self.assertEqual([c["metric"] for c in result["changes"] if c["regression"]], ["median_ms"])
        self.assertEqual(compare_snapshots(after, before)["regressions"], 0)
        for value in [-1, float("inf"), float("nan")]:
            with self.assertRaises(ValueError):
                Thresholds(time_pct=value)

    def test_fractional_time_boundaries(self):
        key = ("nsieve", 10, "tinfold", "median_ms")
        for old, boundary in [(10.2, 11.22), (1.2, 2.2)]:
            for delta in (-0.000001, 0, 0.000001):
                with self.subTest(old=old, delta=delta):
                    result = compare_snapshots({key: old}, {key: boundary + delta})
                    self.assertEqual(result["regressions"], int(delta > 0))

    def test_duplicate_languages_and_adaptive_runs_stay_paired(self):
        with patch.object(run, "sample") as sample, redirect_stdout(StringIO()):
            for cap, noisy, count in [(None, True, 3), (7, False, 3), (7, True, 7)]:
                # Only Rust varies. Both languages must get the same number of runs.
                times = iter([1, 2] * 4)
                def measure(lang, *_):
                    wall = next(times) if noisy and lang == "rust" else 1
                    return dict(wall_ms=wall, rss_bytes=1024)
                sample.side_effect = measure
                rows = run.compare(*WORK[0], ["rust", "rust", "tinfold"], 3, cap, memory="maxrss")
                self.assertEqual([len(row["samples"]) for row in rows], [count, count])

    def test_report_orders_by_rust_factor_and_includes_baseline(self):
        data = report()
        old = snapshot(data, WORK, ["tinfold"])
        data["results"][1]["median_ms"] = 150
        data["comparison"] = compare_snapshots(old, snapshot(data, WORK, ["tinfold"]))
        for row in list(data["results"]):
            for lang in ("rust", "zig"):
                data["results"].append(dict(row, language=lang, median_ms=50))
        text = render(data)
        rows = [line for line in text.splitlines() if line.startswith("| nsieve")]
        self.assertIn("3.00×", rows[0])
        self.assertIn("+50.0%", rows[0])
        self.assertIn("2.00×", rows[1])
        self.assertIn("1 of 5 measurements", text)

    def test_cli_saves_report_before_failing(self):
        with TemporaryDirectory() as tmp, patch.object(run, "OUT", Path(tmp)), \
                patch.object(run, "build", return_value=report()["builds"]["tinfold"]), \
                patch.object(run, "sample", return_value=dict(wall_ms=108, rss_bytes=2**23)), \
                redirect_stdout(StringIO()), redirect_stderr(StringIO()):
            base = Path(tmp) / "base.json"
            base.write_text(json.dumps(report()))
            args = ["--maxrss", "--case", "nsieve", "--langs", "tinfold", "tinfold", "--baseline", str(base),
                    "--time-pct", "5", "--max-runs", "7"]
            run.main(args)
            with self.assertRaises(SystemExit) as failure:
                run.main(args + ["--fail-on-regression"])
            self.assertEqual(failure.exception.code, 1)
            result = json.loads((Path(tmp) / "results.json").read_text())
            self.assertEqual(len(result["results"][0]["samples"]), 3)
            self.assertEqual(result["comparison"]["regressions"], 1)
            self.assertEqual(result["comparison"]["thresholds"]["median_ms"], 5)
            for flags in [["--json", str(base)], ["--memory-pct", "nan"], ["--max-runs", "1"]]:
                with self.assertRaises(SystemExit) as invalid:
                    run.main(args + flags)
                self.assertEqual(invalid.exception.code, 2)
            self.assertEqual(json.loads(base.read_text()), report())


if __name__ == "__main__":
    unittest.main()
