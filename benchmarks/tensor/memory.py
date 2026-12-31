"""Compare a saved native runtime with the current runtime at three budgets."""
import argparse
import csv
import os
from pathlib import Path
import shutil
import subprocess
import sys
from native import CASES, POLICIES, PREFIX

HERE = Path(__file__).parent
PROFILES = ("before", "default", "medium", "tight")
PHASES = ("init", "first", "repeat", "retained", "trim")
FIELDS = ("rss", "peak", "decoded", "staging", "resident")


def build(root, before):
    base = Path("build") / ("memory-before" if before else "memory-after")
    base.mkdir(exist_ok=True)
    for tree in ("std", "runtime"):
        shutil.copytree(root / tree, base / tree, dirs_exist_ok=True)
    shutil.copy2(root / ("tinfold" if before else "build/release2/tinfold"), base / "tinfold")
    rt = base / "runtime/tinfold-rt.c"
    clock = "clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000"
    source = rt.read_text()
    assert source.count(clock) == 1
    rt.write_text(source.replace(clock, "clock_gettime_nsec_np(CLOCK_MONOTONIC);\n"
                                "    extern void measure_pools(void); measure_pools()"))
    with (base / "runtime/tensor.mm").open("a") as f:
        f.write("\n" + (HERE / "memory_probe.mm.inc").read_text())
    src = (HERE / "native.tin").read_text().rstrip()[:-1]
    if not before:
        src = 'import cfg "ml:tensor/config"\n' + src.replace("fun main() {", """fun main() {
    mode:=env.arg(1)!;
    if bytes.same[u8](&mode,"medium") {
        cfg.set_budget(cfg.Memory {decoded=393216,staging=4194304,resident=2097152})!;
    } else if bytes.same[u8](&mode,"tight") {
        cfg.set_budget(cfg.Memory {decoded=0,staging=2097152,resident=1048576})!;
    }""")
    src += "\n    _retained:=proc.clock_ms();\n"
    if not before:
        src += "    cfg.trim();\n"
    src += "    _trim:=proc.clock_ms();\n}\n"
    (base / "bench.tin").write_text(src)
    exe = base / "bench"
    subprocess.run([base / "tinfold", "build", "--release", "--tensor-test", "-o", exe,
                    base / "bench.tin"], check=True)
    return exe


def run(exe, case, policy, profile):
    key, value = POLICIES[policy]
    env = {k: v for k, v in os.environ.items() if not k.startswith(PREFIX)}
    env[PREFIX + key] = value
    env[PREFIX + "BINDINGS"] = "1"
    res = subprocess.run([exe, case, profile], capture_output=True, text=True, env=env)
    assert not res.returncode, res
    lines = res.stderr.splitlines()
    samples = [[int(v) for v in line.split()[1:]] for line in lines if line.startswith("sample ")]
    paths = [line.split("=")[1] for line in lines if line.startswith("tensor completed=")]
    kernels = [line.split("=")[1] for line in lines if line.startswith("tensor path=")]
    times = [int(x)/1e6 for x in res.stdout.split()]
    assert len(times) == 17 and len(samples) == 5 and len(paths) in (16, 32), res
    if key == "FORCE":
        assert set(paths) == {value}, res
    if profile != "before":
        assert samples[-1][2:] == [0, 0, 0], res
    if profile in ("medium", "tight"):
        limits = (393216,4194304,2097152) if profile == "medium" else (0,2097152,1048576)
        assert all(all(x <= y for x,y in zip(s[2:],limits)) for s in samples), res
    return [paths[0], paths[-1], kernels[-1] if kernels else paths[-1],
            times[0], times[1], sorted(times[-5:])[2], *sum(samples, [])]


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--before", type=Path, default=Path("build/budget-before"))
    parser.add_argument("--trials", type=int, default=3)
    args = parser.parse_args()
    old, new = build(args.before, True), build(Path("."), False)
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(["trial", "case", "policy", "profile", "first_backend", "last_backend",
                  "kernel", "init_ms", "first_ms", "repeat_ms",
                  *(p+"_"+f for p in PHASES for f in FIELDS)])
    for trial in range(args.trials):
        for case in CASES:
            for policy in POLICIES:
                for profile in PROFILES[trial%4:] + PROFILES[:trial%4]:
                    exe = old if profile == "before" else new
                    out.writerow([trial,case,policy,profile,*run(exe,case,policy,profile)])
                    sys.stdout.flush()
