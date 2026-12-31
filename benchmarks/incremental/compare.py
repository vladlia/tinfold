"""Alternate two built checkouts, reversing the order each round."""
import argparse
import csv
from contextlib import ExitStack
import importlib.util
from pathlib import Path
from statistics import median
import tempfile

import batch
import measure


def checkout(root):
    spec = importlib.util.spec_from_file_location("measure", measure.__file__)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    for key in ("CC", "LIB", "EVAL", "BUILD", "MAIN"):
        setattr(module, key, root / getattr(module, key).relative_to(module.ROOT))
    module.ROOT = root
    return module


def validate(name, state, row, version):
    phase = int(version != 0)
    if ((version >= 2 and "check-" in name)
            or (version >= 3 and name.startswith("comptime-"))):
        expected = phase == 1 and state == "warm"
        if ("check_cache_hit_ms" in row) != expected:
            raise RuntimeError((name, phase, state, row))
    if version >= 6 and name.endswith("check-compiler"):
        if row["preparse"] != (phase == 1 and state == "warm"):
            raise RuntimeError((name, phase, state, row))
    if version >= 4 and "executable_hits" in row:
        count = 1 if name.startswith("run-") else 2
        expected = 0 if state == "cold" else count - int(state != "warm")
        if row["executable_hits"] != phase * expected:
            raise RuntimeError((name, phase, state, row))
    if name == "eval" and (row["passed"], row["reused"]) != (41, {"cold": 0, "warm": 41, "edit": 40}[state]):
        raise RuntimeError((name, phase, state, row))


def compare(tools, writer, opts):
    metrics = ("wall_ms", "rss_bytes", "footprint_bytes", "parsed_ms", "checked_ms",
               "check_cache_hit_ms", "startup_ms", "reused", "executable_hits", "executable_cache_hit_ms")
    writer.writerow(["round", "workload", "state", "phase", *metrics])
    for pair in zip(*(m.workloads(work, opts.jobs) for m, work in tools), strict=True):
        name = pair[0][0]
        if opts.only and name != opts.only:
            continue
        if opts.batch:
            if not name.startswith("check-"):
                continue
            name = "batch-" + name
        timings = {}
        for i in range(opts.rounds):
            for phase in ((0, 1) if i % 2 == 0 else (1, 0)):
                module, work = tools[phase]
                args = (work, *pair[phase], opts)
                samples = batch.samples(module, *args) if opts.batch else module.samples(*args)
                for state, row in samples:
                    validate(name, state, row, phase * opts.phase)
                    timings.setdefault((state, phase), []).append(row["wall_ms"])
                    writer.writerow([i + 1, name, state, phase * opts.phase, *(row.get(k, "") for k in metrics)])
        for state in ("cold", "warm", "edit"):
            old, new = (median(timings[state, phase]) for phase in range(2))
            print(f"{name:16} {state:4} {old:8.2f} {new:8.2f} ms {(new / old - 1):+6.1%}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("--batch", action="store_true")
    parser.add_argument("--phase", type=int, default=6)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--rounds", type=int, default=6)
    parser.add_argument("--only", choices=("test", "test-isolate", "comptime-named", "comptime-unnamed",
                                            "eval", "library-eval", "check-compiler", "check-runner",
                                            "check-hello", "build-hello", "run-hello", "run-scale"))
    parser.add_argument("--output", type=Path, default=measure.BUILD / "paired.csv")
    opts = parser.parse_args()
    if min(opts.jobs, opts.rounds) < 1:
        parser.error("rounds and jobs must be positive")
    if opts.batch and opts.only and not opts.only.startswith("check-"):
        parser.error("--batch requires a check workload")
    opts.runs = 1
    with ExitStack() as stack, opts.output.open("w", newline="") as out:
        tools = []
        for module in (checkout(opts.baseline.resolve()), measure):
            work = stack.enter_context(tempfile.TemporaryDirectory(dir=module.BUILD))
            tools.append((module, Path(work)))
        compare(tools, csv.writer(out, lineterminator="\n"), opts)


if __name__ == "__main__":
    main()
