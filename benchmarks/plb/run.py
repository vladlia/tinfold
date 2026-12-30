#!/usr/bin/env python3
"""Local, sequential Programming Language Benchmarks comparisons."""
import argparse
import json
import math
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import time

from builds import LANGS, OUT, PROGRAM, binary, build
from cases import CASES, inputs
from fixtures import arguments, digest
from regression import Thresholds, compare_snapshots, print_comparison, snapshot


DEFAULT_MEMORY = "footprint" if sys.platform == "darwin" else "maxrss"


def verify(output, lang, case, params, expected, status):
    output.seek(0)
    if expected.startswith("sha256:"):
        actual = "sha256:" + digest(output)
    else:
        expected += "\n"
        actual = output.read(4096).decode(errors="replace")
    if status or actual != expected:
        raise SystemExit(f"{lang} {case} {params}: exit {os.waitstatus_to_exitcode(status)}, "
                         f"expected {expected!r}, got {actual!r}")


def footprint(lang, case, params, expected):
    # Profile the checked warmup so /usr/bin/time never enters timed samples.
    args = ["/usr/bin/time", "-l", binary(PROGRAM[case], lang), case, *params]
    with tempfile.TemporaryFile() as output:
        result = subprocess.run(args, stdout=output, stderr=subprocess.PIPE,
                                env=dict(os.environ, LC_ALL="C"), check=True)
        verify(output, lang, case, params, expected, 0)
    match = re.search(rb"^\s*(\d+)\s+peak memory footprint\s*$", result.stderr, re.M)
    if not match or int(match[1]) == 0:
        raise SystemExit(f"Missing macOS footprint for {lang} {case}: {result.stderr!r}")
    return int(match[1])


def sample(lang, case, params, expected):
    exe = str(binary(PROGRAM[case], lang))
    args = [exe, case, *params]
    # A temporary file keeps wait4 independent of pipe capacity and Python buffering.
    with tempfile.TemporaryFile() as output:
        actions = [(os.POSIX_SPAWN_DUP2, output.fileno(), 1)]
        start = time.perf_counter_ns()
        pid = os.posix_spawn(exe, args, os.environ, file_actions=actions)
        _, status, usage = os.wait4(pid, 0)
        elapsed = time.perf_counter_ns() - start
        verify(output, lang, case, params, expected, status)
    return dict(wall_ms=elapsed / 1e6, user_ms=usage.ru_utime * 1000,
                sys_ms=usage.ru_stime * 1000,
                rss_bytes=usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024))


def validate_sampling(runs, max_runs, target_cv_pct):
    if runs < 1 or (max_runs is not None and max_runs < runs):
        raise ValueError("require 1 <= --runs <= --max-runs")
    if not math.isfinite(target_cv_pct) or target_cv_pct <= 0:
        raise ValueError("--target-cv-pct must be positive and finite")


def variation(values):
    wall = [v["wall_ms"] for v in values]
    return 100 * statistics.pstdev(wall) / statistics.mean(wall)


def selected_languages(langs):
    selected = list(dict.fromkeys(langs))
    if not selected:
        raise ValueError("select at least one language")
    return selected


def compare(case, size, expected, langs, runs, max_runs=None, target_cv_pct=5, memory=DEFAULT_MEMORY):
    validate_sampling(runs, max_runs, target_cv_pct)
    if memory not in ("maxrss", DEFAULT_MEMORY):
        raise ValueError(f"unsupported memory metric on {sys.platform}: {memory}")
    langs = selected_languages(langs)
    params = arguments(case, size, langs[0])
    samples = {lang: [] for lang in langs}
    # One checked warmup per binary, then rotate who goes first each round.
    peaks = {}
    for lang in langs:
        if memory == "footprint":
            peaks[lang] = footprint(lang, case, params, expected)
        else:
            sample(lang, case, params, expected)
    for i in range(max_runs or runs):
        offset = i % len(langs)
        for lang in langs[offset:] + langs[:offset]:
            samples[lang].append(sample(lang, case, params, expected))
        # Keep every language on the same number of measured launches.
        if max_runs and i + 1 >= max(runs, 2):
            if all(variation(v) <= target_cv_pct for v in samples.values()):
                break

    rows = []
    for lang, values in samples.items():
        wall = [v["wall_ms"] for v in values]
        peak = peaks[lang] if lang in peaks else max(v["rss_bytes"] for v in values)
        rows.append(dict(case=case, size=size, language=lang, answer=expected, samples=values,
                         cv_pct=variation(values),
                         median_ms=statistics.median(wall), stdev_ms=statistics.pstdev(wall),
                         peak_bytes=peak or None))
    fastest = min(row["median_ms"] for row in rows)
    for row in rows:
        row["relative"] = row["median_ms"] / fastest
        peak = f"{row['peak_bytes']/2**20:.2f}" if row["peak_bytes"] else "n/a"
        print(f"{case:<16} {size:>14} {row['language']:<8} {row['median_ms']:9.3f} "
              f"{row['stdev_ms']:8.3f} {peak:>9} "
              f"{row['relative']:6.2f}x {len(row['samples']):5}", flush=True)
    return rows


def load_baseline(path, output, workloads, langs, memory):
    if path.resolve() == output.resolve() or (output.exists() and path.samefile(output)):
        raise ValueError("choose a --json path different from --baseline")
    data = json.loads(path.read_text())
    if not isinstance(data, dict):
        raise ValueError("expected a benchmark report object")
    if data.get("memory_metric", "maxrss") != memory:
        raise ValueError("baseline memory metric differs, use a matching baseline or --maxrss")
    before = snapshot(data, workloads, langs)
    if data.get("host") != platform.platform():
        print("Warning: baseline host platform differs or is unknown", file=sys.stderr)
    return before


def make_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preset", choices=["smoke", "quick", "full"], default="quick")
    parser.add_argument("--case", choices=CASES, nargs="+", default=list(CASES))
    parser.add_argument("--langs", choices=LANGS, nargs="+", default=list(LANGS))
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--json", type=Path, default=OUT / "results.json")
    parser.add_argument("--reuse-build", action="store_true",
                        help="use existing binaries without rebuilding or checking freshness")
    parser.add_argument("--max-runs", type=int, help="extend noisy inputs up to this many runs")
    parser.add_argument("--target-cv-pct", type=float, default=5,
                        help="target wall time coefficient of variation in percent (default 5)")
    parser.add_argument("--maxrss", action="store_true", help="use peak RSS for legacy macOS baselines")
    parser.add_argument("--baseline", type=Path, help="compare selected rows to an earlier JSON run")
    for metric in ("time", "memory", "binary"):
        default = getattr(Thresholds, metric + "_pct")
        parser.add_argument(f"--{metric}-pct", type=float, default=default,
                            help=f"allowed {metric} increase in percent (default {default})")
    parser.add_argument("--fail-on-regression", action="store_true",
                        help="exit 1 after saving results if any regression was detected")
    return parser


def prepare_builds(cases, langs, reuse):
    OUT.mkdir(parents=True, exist_ok=True)
    groups = list(dict.fromkeys(PROGRAM[case] for case in cases))
    builds = {}
    for lang in langs:
        needed = groups.copy()
        if lang == langs[0] and "regex-redux" in cases and "dna" not in groups:
            needed.append("dna")
        if reuse:
            for group in needed:
                if not binary(group, lang).is_file():
                    raise SystemExit(f"missing {binary(group, lang)}, omit --reuse-build")
            builds[lang] = dict(reused=True, programs={
                g: dict(binary_bytes=binary(g, lang).stat().st_size) for g in needed
            })
        else:
            builds[lang] = build(lang, needed)
    return builds


def main(argv=None):
    parser = make_parser()
    args = parser.parse_args(argv)
    if args.fail_on_regression and not args.baseline:
        parser.error("--fail-on-regression requires --baseline")
    if sys.platform not in ("darwin", "linux"):
        parser.error("requires macOS or Linux for peak RSS")
    memory = "maxrss" if args.maxrss else DEFAULT_MEMORY
    langs = selected_languages(args.langs)
    cases = list(dict.fromkeys(args.case))
    workloads = [(case, size, answer) for case in cases
                 for size, answer in inputs(case, args.preset)]
    try:
        validate_sampling(args.runs, args.max_runs, args.target_cv_pct)
        thresholds = Thresholds(args.time_pct, args.memory_pct, args.binary_pct)
        if args.baseline:
            before = load_baseline(args.baseline, args.json, workloads, langs, memory)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    builds = prepare_builds(cases, langs, args.reuse_build)
    report = dict(host=platform.platform(), preset=args.preset, runs=args.runs,
                  builds=builds, memory_metric=memory, results=[])
    if args.max_runs:
        report.update(max_runs=args.max_runs, target_cv_pct=args.target_cv_pct)
    print(f"Peak memory metric: {memory}")
    print("case                       input language median_ms    sd_ms  peak_MiB   ratio  runs")
    for case, size, answer in workloads:
        report["results"].extend(compare(case, size, answer, langs, args.runs,
                                         args.max_runs, args.target_cv_pct, memory))
    if args.baseline:
        after = snapshot(report, workloads, langs)
        result = compare_snapshots(before, after, thresholds)
        result["baseline"] = str(args.baseline)
        report["comparison"] = result
        print_comparison(result)
    args.json.write_text(json.dumps(report, indent=2) + "\n")
    print(f"Saved {args.json}")
    if args.fail_on_regression and report["comparison"]["regressions"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
