"""Compare release builds on macOS after sampling idle CPU before each workload."""
import argparse
from contextlib import ExitStack
import csv
from itertools import permutations
from pathlib import Path
import resource
from statistics import median
import subprocess
import tempfile

import compare
import measure


def wait_idle():
    for _ in range(240):
        report = subprocess.check_output(["iostat", "-c", "2", "-w", "1"], text=True)
        idle = int(report.splitlines()[-1].split()[-4])
        if idle >= 80:
            return idle
    raise RuntimeError("less than 80% CPU idle for four minutes")


def cpu_ms():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return (usage.ru_utime + usage.ru_stime) * 1000


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("saved", type=Path, help="directory with phase6 and tinfold-evals binaries")
    parser.add_argument("output", type=Path)
    parser.add_argument("--only", help="repeat one workload")
    opts = parser.parse_args()
    opts.jobs, opts.runs = 4, 1
    prior = compare.checkout(measure.ROOT)
    prior.CC = opts.saved.resolve() / "phase6"
    prior.EVAL = opts.saved.resolve() / "tinfold-evals"
    builds = {"base": compare.checkout(opts.baseline.resolve()), "prior": prior, "current": measure}
    metrics = ["wall_ms", "rss_bytes", "parsed_ms", "checked_ms", "check_cache_hit_ms",
               "executable_cache_hit_ms", "executable_hits", "reused"]
    with ExitStack() as stack, opts.output.open("w", newline="") as out:
        writer = csv.writer(out, lineterminator="\n")
        writer.writerow(["round", "workload", "state", "build", "idle_before_pct", "cpu_ms", *metrics])
        dirs = {k: Path(stack.enter_context(tempfile.TemporaryDirectory(dir=m.BUILD))) for k, m in builds.items()}
        workloads = [m.workloads(dirs[k], opts.jobs) for k, m in builds.items()]
        for group in zip(*workloads, strict=True):
            tasks = dict(zip(builds, group))
            name = group[0][0]
            if opts.only and name != opts.only:
                continue
            # The saved driver uses today's library tool. Only compare it on direct invocations.
            direct = name.startswith(("check-", "run-")) or name == "eval"
            orders = permutations(builds) if direct else [("base", "current"), ("current", "base")] * 3
            idle = wait_idle()
            print(name, idle, "% idle", flush=True)
            timings = {}
            for i, order in enumerate(orders, 1):
                for key in order:
                    start = cpu_ms()
                    for state, row in builds[key].samples(dirs[key], *tasks[key], opts):
                        used = cpu_ms() - start
                        compare.validate(name, state, row, 0 if key == "base" else 6)
                        timings.setdefault((key, state), []).append(row["wall_ms"])
                        writer.writerow([i, name, state, key, idle, round(used, 3), *(row.get(m, "") for m in metrics)])
                        start = cpu_ms()
                out.flush()
            for state in ("cold", "warm", "edit"):
                print(state, *(f"{k} {median(timings[k, state]):.2f}" for k in builds if (k, state) in timings),
                      flush=True)
            if opts.only:
                return
        if opts.only:
            parser.error(f"unknown workload {opts.only}")


if __name__ == "__main__":
    main()
