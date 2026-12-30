"""Run from the repo root on macOS. Optionally pass a baseline compiler."""
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
OUT = HERE.parents[1] / "build" / "optional"
RUNS = int(os.environ.get("RUNS", "7"))


def build(compiler, version, case):
    binary = OUT / f"{case}-{version}"
    subprocess.run([compiler, "build", "--release", "-o", binary, HERE / f"{case}.tin"], check=True)
    ir = binary.with_suffix(".opt.ll")
    subprocess.run(["clang", "-O2", "-S", "-emit-llvm", "-Wno-override-module",
                    binary.with_suffix(".ll"), "-o", ir], check=True)
    if version == "new" and not optimized_scan(case, ir.read_text()):
        raise SystemExit(f"Expected optimized {case} scan missing. Inspect {ir}")
    return binary


def vector_count(block):
    # Follow each load into the low-bit mask, widening and vector sum.
    for value, lanes in re.findall(r"(%[\w.]+) = load <(\d+) x i8>", block):
        if int(lanes) < 2:
            continue
        byte_vec = f"<{lanes} x i8>"
        sums = f"<{lanes} x i64>"
        bit = re.search(rf"(%[\w.]+) = and {byte_vec} {re.escape(value)}, splat \(i8 1\)", block)
        if not bit:
            continue
        widened = re.search(rf"(%[\w.]+) = zext (?:nneg )?{byte_vec} {re.escape(bit[1])} to {sums}", block)
        if widened and re.search(rf"add {sums} .*{re.escape(widened[1])}(?![\w.])", block):
            return True
    return False


def optimized_scan(case, ir):
    if case == "flags":
        return any(vector_count(block) for block in ir.split("\n\n"))
    # Packing a tag after the comparison interrupts this direct branch.
    pattern = (r"(%[\w.]+) = load i32,.*\n\s*(%[\w.]+) = icmp (?:eq|ne) i32 \1, 0"
               r".*\n\s*br i1 \2,")
    return re.search(pattern, ir) is not None


def measure(binary):
    start = time.perf_counter()
    with subprocess.Popen([binary]) as proc:
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            raise subprocess.CalledProcessError(proc.returncode, binary)
    return ((time.perf_counter() - start) * 1000,
            (usage.ru_utime + usage.ru_stime) * 1000, usage.ru_maxrss / 2**20)


def main():
    compilers = {"new": os.environ.get("TINFOLD", "build/release2/tinfold")}
    if len(sys.argv) == 2:
        compilers["base"] = sys.argv[1]
    if len(sys.argv) > 2 or RUNS < 1 or sys.platform != "darwin":
        raise SystemExit("Usage on macOS: RUNS=7 python3 benchmarks/optional/run.py [baseline]")
    OUT.mkdir(parents=True, exist_ok=True)
    print("case   version   wall ms    CPU ms    RSS MiB")
    for case in ("flags", "custom"):
        binaries = [build(c, v, case) for v, c in compilers.items()]
        samples = {b: [] for b in binaries}
        for b in binaries:
            measure(b)
        for i in range(RUNS):
            for b in (binaries if i % 2 == 0 else reversed(binaries)):
                samples[b].append(measure(b))
        for b, trials in samples.items():
            print(f"{b.name:<15}", *(f"{median(col):9.2f}" for col in zip(*trials)))


if __name__ == "__main__":
    main()
