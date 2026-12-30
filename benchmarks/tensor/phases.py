"""Measure checked products and pointwise chains from compiled Tinfold."""
from pathlib import Path
import csv
import subprocess
import sys

compiler = sys.argv[1] if len(sys.argv) > 1 else "build/release2/tinfold"
exe = "build/phases"
subprocess.run([compiler, "build", "--release", "-o", exe,
                "benchmarks/tensor/phases.tin"], check=True)
writer = csv.writer(sys.stdout, lineterminator="\n")
writer.writerow(["trial", "shape", "operation", "batch_ms", "calls", "mean_us", "checksum"])
for trial in range(1, 8):
    result = subprocess.check_output([exe], text=True)
    for line in result.splitlines():
        if "," not in line:
            shape = line
            continue
        op, elapsed, count, checksum = line.split(",")
        if op in ("materialized", "fused"):
            shape = "1048576"
        writer.writerow([trial, shape, op, elapsed, count,
                         round(1000 * int(elapsed) / int(count), 5), checksum])
