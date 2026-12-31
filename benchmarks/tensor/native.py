"""A/B release builds from separate compiler/library roots. Run from repository root."""
import argparse
import csv
import os
from pathlib import Path
import shutil
import subprocess
import sys

from run import POLICIES, PREFIX

CASES = ("small", "square", "large", "row", "fusion", "epilogue", "pair")


def build(root, label):
    base = Path("build") / ("timed-" + label)
    base.mkdir(parents=True, exist_ok=True)
    for tree in ("std", "runtime"):
        shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
    compiler = root / ("tinfold" if label == "before" else "build/release2/tinfold")
    shutil.copy2(compiler, base / "tinfold")
    # Only these private copies read nanoseconds through the usual clock entry.
    rt = base / "runtime/tinfold-rt.c"
    source = rt.read_text()
    clock = "clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000"
    assert source.count(clock) == 1
    rt.write_text(source.replace(clock, "clock_gettime_nsec_np(CLOCK_MONOTONIC)"))
    source = Path("benchmarks/tensor/native.tin").read_text()
    flags = ["--tensor-test"]
    if label == "runtime":
        flags = []
        source = 'import cfg "ml:tensor/config"\n' + source
        helper = Path("benchmarks/tensor/native_policy.tin.inc").read_text()
        source = source.replace("fun main() {", helper + """
fun main() {
    policy := env.arg(1)!;
    start := proc.clock_ms();
    set_policy(&policy);
    elapsed := proc.clock_ms() - start;
    line := strbuf.new();
    strbuf.push_dec[usize](&!line, elapsed);
    io.println(strbuf.as_slice(&line))!;
""")
    if label == "before":
        pair = "r.matmul_pair(&a, &b, &b, &!tmp, &!out)!;"
        assert source.count(pair) == 1
        source = source.replace(pair, "r.matmul(&a, &b, &!tmp)!; r.matmul(&tmp, &b, &!out)!;")
    (base / "bench.tin").write_text(source)
    exe = base / "bench"
    subprocess.run([base / "tinfold", "build", "--release", *flags,
                    "-o", exe, base / "bench.tin"], check=True)
    return exe


def measure(exe, case, policy):
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    args = [exe, case]
    runtime = exe.parent.name == "timed-runtime"
    if runtime:
        args.append(policy)
    else:
        env[PREFIX + key] = value
    result = subprocess.run(args, capture_output=True, text=True, env=env)
    assert result.returncode == 0, result
    times = [int(t) / 1e6 for t in result.stdout.split()]
    configure = times.pop(0) if runtime else ""
    assert len(times) == 17, result
    paths = [line.split("=", 1)[1] for line in result.stderr.splitlines()
             if line.startswith("tensor completed=")]
    if not paths:
        assert "timed-before" in str(exe) and case != "pair", result
        paths = ["portable"] * 16
    if len(paths) == 32 and case == "pair":
        assert paths[::2] == paths[1::2], result
        paths = paths[::2]
    assert len(paths) == 16, result
    if key == "FORCE" and paths[0] != "portable":
        assert set(paths) == {value}, result
    warm = "/".join(dict.fromkeys(paths[-5:]))
    return [paths[0], warm, times[0], times[1], sorted(times[-5:])[2],
            "|".join(paths), "|".join(map(str, times[1:])), configure]


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--before", type=Path)
    parser.add_argument("--runtime", action="store_true")
    parser.add_argument("--after", action="store_true")
    parser.add_argument("--trials", type=int, default=3)
    args = parser.parse_args()
    exes = {}
    if args.before:
        exes["before"] = build(args.before, "before")
    if args.after:
        exes["after"] = build(Path("."), "after")
    if args.runtime:
        exes["runtime"] = build(Path("."), "runtime")
    if not exes or args.trials < 1:
        parser.error("select at least one build and a positive trial count")
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["trial", "case", "policy", "version", "first_backend", "warm_backend",
                  "init_ms", "first_ms", "warm_ms", "backends", "calls_ms", "configure_ms"])
    for trial in range(args.trials):
        for case in CASES:
            for policy in POLICIES:
                for name, exe in exes.items():
                    out.writerow([trial, case, policy, name, *measure(exe, case, policy)])
                    sys.stdout.flush()
        exes = dict(reversed(list(exes.items())))
