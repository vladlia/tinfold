"""Release A/B of identical ordinary tensor programs. See EXPRESSIONS.md."""
import argparse
import csv
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

from run import POLICIES, PREFIX

HERE = Path(__file__).parent
CASES = ("arithmetic", "scale", "matrix", "product")
VECTOR = """
    n: usize = 1048576;
    data := vec.alloc[f32](n)!;
    offsets := vec.alloc[f32](n)!;
    buf := vec.alloc[f32](n)!;
    for i in 0..n {
        data[i] = @cast(f32, i % 4);
        offsets[i] = -1.0;
    }
    x: &Slice[f32] = &data;
    bias: &Slice[f32] = &offsets;
    y: &!Slice[f32] = &!buf;
    scale: f32 = 2.0;
"""
MATRIX = """
    n: usize = 512;
    data := vec.alloc[f32](n*n)!;
    offsets := vec.alloc[f32](n)!;
    buf := vec.alloc[f32](n*n)!;
    for i in 0..n*n {
        data[i] = @cast(f32, i % 4);
    }
    for i in 0..n { offsets[i] = -1.0; }
    bias: &Slice[f32] = &offsets;
    a := t.row_major[f32](&data,n,n)!;
    y := t.row_major_mut[f32](&!buf,n,n)!;
"""
BODY = {
    "scale": """
        tensor y[i] { x[i] * scale }!;
        tensor y[i] { y[i] + bias[i] }!;
        tensor y[i] { max(0.0, y[i]) }!;
""",
    "arithmetic": """
        tensor y[i] { x[i] * scale }!;
        tensor y[i] { y[i] + bias[i] }!;
        tensor y[i] { y[i] * y[i] }!;
        tensor y[i] { min(10.0, y[i] + 1.0) }!;
""",
    "matrix": """
        tensor y[i,j] { a[i,j] + bias[j] }!;
        tensor y[i,j] { y[i,j] * y[i,j] }!;
        tensor y[i,j] { y[i,j] + 2.0 }!;
""",
    "product": """
        tensor y[i,j] { dot(k) { a[i,k], a[k,j] } }!;
        tensor y[i,j] { bias[j] + y[i,j] }!;
        tensor y[i,j] { max(0.0, y[i,j]) }!;
""",
}
EXPECTED = {"arithmetic": "2.0,2.0,10.0,10.0", "scale": "0.0,1.0,3.0,5.0",
            "matrix": "3.0,2.0,3.0,6.0", "product": "0.0,767.0,1535.0,2303.0"}


def program(case):
    source = (HERE / "native.tin").read_text()
    header = source[:source.index("fun product(")]
    matrix = case in ("matrix", "product")
    for alias in ("r", "p", "env", "bytes", *([] if matrix else ["t"])):
        header = re.sub(r"^import "+alias+r" .*\n", "", header, flags=re.M)
    return header + """
fun workload() {
    times: [usize;17] = [0;17];
    begin := proc.clock_ms();
""" + (MATRIX if matrix else VECTOR) + """
    times[0] = proc.clock_ms() - begin;
    for rep in 1..17 {
        start := proc.clock_ms();
""" + BODY[case] + """
        times[rep] = proc.clock_ms() - start;
    }
    want: [f32;4] = [""" + EXPECTED[case] + """];
    for i in 0..buf.len {
        if buf[i] != want[i%4] { @panic("wrong expression result"); }
    }
    report(times);
}

fun main() {
    workload();
    _retained := proc.clock_ms();
}
"""


def instrument(rt):
    # Read RSS even when the compiler omits the native tensor library.
    probe = (HERE / "memory_probe.mm.inc").read_text().split("  size_t cache")[0]
    probe = probe.replace('extern "C"', 'static').replace(' && tick != 36', '')
    probe += r'''  fprintf(stderr, "sample %llu %ld\n", (unsigned long long)info.resident_size, r.ru_maxrss);
}
'''
    src = rt.read_text()
    clock = "clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000"
    assert src.count(clock) == 1
    rt.write_text(src.replace("u64 tf_clock_ms(void) {", probe+"u64 tf_clock_ms(void) {")
                  .replace(clock, "clock_gettime_nsec_np(CLOCK_MONOTONIC); measure_pools()"))


def directory(label, probe):
    return Path("build") / ("expressions-"+label+("-probe" if probe else "-release"))


def build(label, compiler):
    root = Path("build/expr-before") if label == "before" else Path(".")
    for probe in (False, True):
        base = directory(label, probe)
        base.mkdir(exist_ok=True)
        for tree in ("std", "runtime"):
            shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
        shutil.copy2(root / "tinfold" if label == "before" else compiler, base / "tinfold")
        if probe:
            instrument(base / "runtime/tinfold-rt.c")
        for case in CASES:
            src = base / (case+".tin")
            src.write_text(program(case))
            flags = ["--tensor-test"] if probe else []
            subprocess.run([base/"tinfold", "build", "--release", *flags, "-o", base/case, src], check=True)


def measure(label, case, policy):
    exe = directory(label, True)/case
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX + key] = value
    res = subprocess.run([exe], capture_output=True, text=True, env=env)
    assert not res.returncode, res
    paths = re.findall(r"tensor completed=(\w+)", res.stderr)
    native = case == "product"
    assert len(paths) == (16 if native else 0), res
    if key == "FORCE" and native:
        assert set(paths) == {value}, res
    samples = re.findall(r"sample (\d+) (\d+)", res.stderr)
    times = [int(x)/1e6 for x in res.stdout.split()]
    assert len(samples) == 4 and len(times) == 17, res
    return [paths[0] if native else "loop", paths[-1] if native else "loop",
            times[0], times[1], statistics.median(times[-5:]), *(x for pair in samples for x in pair)]


def benchmark(trials):
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["trial", "case", "policy", "version", "binary_bytes", "first_backend", "last_backend",
                  "init_ms", "first_ms", "repeat_ms",
                  *(p+"_"+f for p in ("init","first","repeat","retained") for f in ("rss","peak"))])
    order = ["before", "after"]
    for trial in range(trials):
        for case in CASES:
            for policy in POLICIES:
                for label in order:
                    size = (directory(label, False)/case).stat().st_size
                    out.writerow([trial, case, policy, label, size, *measure(label, case, policy)])
                    sys.stdout.flush()
        order.reverse()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", choices=["before","after"])
    parser.add_argument("--compiler", type=Path, default=Path("build/release2/tinfold"))
    parser.add_argument("--trials", type=int, default=7)
    args = parser.parse_args()
    if args.build:
        build(args.build, args.compiler)
    else:
        benchmark(args.trials)
