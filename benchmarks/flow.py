"""Build and measure the Flow examples. Each compiler must have its own std/ and runtime/."""
import argparse
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build/benchmarks/flow"
EXPECTED = {
    "order_book": "round-lot shares=6459000",
    "reachability": "lost pairs=30000",
    "sales": "region zero updated balances (cents)=100641250",
}
FOCUSED = {"dag", "deletion", "dense", "isolated", "probes", "sparse"}


def build(compiler, name, label):
    path = OUT / label / name
    path.parent.mkdir(parents=True, exist_ok=True)
    folder = "benchmarks/flow" if name in FOCUSED else "examples/flow"
    source = ROOT / folder / (name + ".tin")
    command = [compiler.resolve(), "build", "--release", "-o"]
    subprocess.run([*command, path, source], check=True)
    profile = path.with_suffix(".profile")
    subprocess.run([*command, profile, "--mem-profile=summary", "--cpu-profile=summary", source], check=True)
    return path


def check(name, stdout):
    if stdout.decode().strip() != ("ok" if name in FOCUSED else EXPECTED[name]):
        raise RuntimeError(f"{name}: unexpected output {stdout!r}")


def profile(path):
    result = subprocess.run([path.with_suffix(".profile")], capture_output=True, check=True)
    check(path.name, result.stdout)
    path.with_suffix(".log").write_bytes(result.stderr)
    heap = re.search(rb"^heap alloc\s+(\d+)\s+(\d+)", result.stderr, re.M)
    freed = re.search(rb"^heap free\s+(\d+)\s+(\d+)", result.stderr, re.M)
    if not heap or not freed or heap.groups() != freed.groups():
        raise RuntimeError(f"{path}: missing or unbalanced heap profile")
    return int(heap[1]), int(heap[2])


def sample(path):
    # Tiny fixed stdout. wait4 gives this process's RSS, independent of the compiler.
    start = time.perf_counter_ns()
    with subprocess.Popen([path], stdout=subprocess.PIPE) as proc:
        output = proc.stdout.read()
        _, status, usage = os.wait4(proc.pid, 0)
        elapsed = time.perf_counter_ns() - start
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode, path)
    check(path.name, output)
    rss = usage.ru_maxrss if sys.platform == "darwin" else usage.ru_maxrss * 1024
    return elapsed / 1e6, 1000 * (usage.ru_utime + usage.ru_stime), rss / 2**20


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=ROOT / "build/release2/tinfold")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--case", action="append", choices=sorted(set(EXPECTED) | FOCUSED),
                        help="select a workload, repeat to combine (default: all three examples)")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    compilers = {"current": args.compiler}
    if args.baseline:
        compilers = {"baseline": args.baseline, **compilers}
    print("example version wall_ms cpu_ms peak_RSS_MiB heap_allocs cumulative_heap_bytes")
    for name in args.case or EXPECTED:
        paths = [build(c, name, label) for label, c in compilers.items()]
        heap = {p: profile(p) for p in paths}
        samples = {p: [] for p in paths}
        for path in paths:
            sample(path)
        for i in range(args.runs):
            for path in paths[::(-1 if i % 2 else 1)]:
                samples[path].append(sample(path))
        for path in paths:
            medians = [f"{median(col):.2f}" for col in zip(*samples[path])]
            print(name, path.parent.name, *medians, *heap[path], flush=True)


if __name__ == "__main__":
    main()
