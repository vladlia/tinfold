#!/usr/bin/env python3
"""Compare packed matrix microkernels on arm64 macOS, including linked assembly."""
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
import os
import re
import resource
import statistics
import subprocess

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "build/simd"
TIN = OUT / "bench"
C = OUT / "neon"
RUNS = int(os.environ.get("RUNS", 7))
DEPTH = 256


@dataclass(frozen=True)
class Case:
    rows: int
    cols: int
    reps: int
    bits: int = 32

    @property
    def label(self):
        return f"{self.rows}x{self.cols}-f{self.bits}"

    @property
    def mflop(self):
        return 2 * self.rows * self.cols * DEPTH * self.reps / 1e6

    def checksum(self):
        # Sum all outer products over one eight-step input period.
        modulus = 11 if self.bits == 32 else 4
        total = 0
        for n in range(8):
            for p in range(DEPTH):
                a = sum(n if p == i == 0 else (p + i) % 7 for i in range(self.rows))
                b = sum((3*p + 1 + j) % modulus for j in range(self.cols))
                total += a * b
        return total * (self.reps // 8)


CASES = [
    Case(4, 4, 1000000), Case(4, 8, 500000),
    Case(8, 8, 250000), Case(8, 12, 200000),
    *(Case(8, 8, 250000, bits) for bits in (16, 8, 4)),
]


def output(*args):
    return subprocess.check_output(args, text=True, cwd=ROOT)


def build():
    OUT.mkdir(exist_ok=True, parents=True)
    compiler = os.environ.get("TINFOLD", ROOT / "build/release2/tinfold")
    output(compiler, "build", "--release", "-o", TIN, "benchmarks/simd/bench.tin")
    output("clang", "-O2", "benchmarks/simd/neon.c", "-o", C)
    print(output("sysctl", "-n", "machdep.cpu.brand_string").strip())
    print(output("clang", "--version").splitlines()[0])


def classify(body):
    counts = Counter(op for op, _ in body)
    if counts["cmeq.4h"]:
        return "8x8-f8"
    if counts["ushl.4h"]:
        return "8x8-f4"
    if counts["fcvtl"]:
        return "8x8-f16"
    return {case.rows * case.cols // 4: case.label
            for case in CASES if case.bits == 32}[counts["fmla.4s"]]


def loops(binary):
    asm = output("otool", "-tvV", binary)
    binary.with_suffix(".asm").write_text(asm)
    insns = {}
    result = {}
    for address, op, args in re.findall(r"^([0-9a-f]{16})[ \t]+(\S+)[ \t]+(.*)$", asm, re.M):
        pc = int(address, 16)
        insns[pc] = (op, args)
        if op != "b.ne" or not args.startswith("0x"):
            continue
        start = int(args.split()[0], 16)
        if not 0 < pc - start < 256:
            continue
        body = [insns.get(i, ("?", "")) for i in range(start, pc + 4, 4)]
        if any(op == "b.ne" for op, _ in body[:-1]) or not any(op == "fmla.4s" for op, _ in body):
            continue
        shape = classify(body)
        if shape in result:
            raise RuntimeError(f"Duplicate {shape} in {binary}")
        result[shape] = body
    return result


def validate_loop(case, body):
    fmas = [arg for op, arg in body if op == "fmla.4s"]
    expected = case.rows * case.cols // 16
    if Counter(arg[-3:] for arg in fmas) != Counter({f"[{j}]": expected for j in range(4)}):
        raise RuntimeError(f"Unexpected lane FMAs in {case.label}: {fmas}")
    registers = [re.findall(r"v\d+", arg) for arg in fmas]
    destinations = {regs[0] for regs in registers}
    sources = {reg for regs in registers for reg in regs[1:]}
    if len(destinations) != len(fmas) or destinations & sources:
        raise RuntimeError(f"Dependent accumulators in {case.label}")
    for op, arg in body[:-1]:
        if op.startswith(("st", "bl", "cb", "tb", "b.")) or op in ("b", "br", "?") or "sp" in arg:
            raise RuntimeError(f"Unexpected instruction in {case.label}: {op} {arg}")
    counts = Counter(op for op, _ in body)
    if case.bits >= 16:
        if set(counts) - {"ldr", "ldp", "add", "cmp", "b.ne", "fmla.4s", "fcvtl"}:
            raise RuntimeError(f"Inspect {case.label}: {body}")
        loads = Counter()
        for op, arg in body:
            if op in ("ldr", "ldp"):
                loads[arg[0]] += 2 if op == "ldp" else 1
        wanted = Counter(q=case.rows // 4)
        wanted["q" if case.bits == 32 else "d"] += case.cols // 4
        if loads != wanted:
            raise RuntimeError(f"Unexpected loads in {case.label}: {loads}")
    return counts


def verify():
    tin, neon = loops(TIN), loops(C)
    if set(tin) != {c.label for c in CASES} or set(tin) != set(neon):
        raise RuntimeError("Inspect the .asm files for a changed loop structure")
    for case in CASES:
        a, b = tin[case.label], neon[case.label]
        ops = validate_loop(case, a)
        baseline = validate_loop(case, b)
        if case.bits >= 16 and ops != baseline:
            raise RuntimeError(f"Inspect {case.label} loops: {a} vs {b}")
        print(case.label, "instructions Tin/C", len(a), len(b), "delta", ops - baseline, baseline - ops)


def cpu_ms():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return 1000 * (usage.ru_utime + usage.ru_stime)


def measure(binary, i, expected):
    # Both programs select shape by the number of extra command-line arguments.
    before = cpu_ms()
    ms, checksum = output(binary, *(["wide"] * i)).split()
    elapsed = cpu_ms() - before
    if int(checksum) != expected:
        raise RuntimeError((binary, checksum, expected))
    return float(ms), elapsed


def report(case, records):
    for column, metric in enumerate(("wall", "process CPU")):
        medians = []
        for binary in (TIN, C):
            samples = [row[column] for row in records[binary]]
            ms = statistics.median(samples)
            medians.append(ms)
            print(f"{case.label} {binary.name} {metric} {ms:.2f} ms "
                  f"[{min(samples):.2f}, {max(samples):.2f}] {case.mflop/ms:.2f} GFLOP/s")
        print(f"Tinfold/C {metric} time ratio {medians[0]/medians[1]:.3f}")


def main():
    build()
    verify()
    for i, case in enumerate(CASES):
        expected = case.checksum()
        records = {TIN: [], C: []}
        for trial in range(RUNS + 1):
            for binary in ([TIN, C] if trial % 2 == 0 else [C, TIN]):
                sample = measure(binary, i, expected)
                if trial:
                    records[binary].append(sample)
                    print(trial, case.label, binary.name, *(round(t, 3) for t in sample), flush=True)
        report(case, records)


if __name__ == "__main__":
    main()
