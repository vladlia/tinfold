"""Render the before/after table from memory.py samples."""
from collections import defaultdict
import csv
from pathlib import Path
from statistics import median
from memory import CASES, POLICIES, PROFILES, HERE

groups = defaultdict(list)
with (HERE / "results/memory.csv").open() as src:
    for row in csv.DictReader(src):
        groups[row["case"], row["policy"], row["profile"]].append(row)

labels = ["64³ FP8", "256³ FP8", "512³ FP8", "1 × 1024 × 1024 FP8",
          "Scale, bias and ReLU", "128³ fused FP32 product", "Two resident 256³ products"]
for case, title in zip(CASES, labels):
    print("##", title+ "\n")
    print("| Policy | Budget | Final kernel | Init ms | First ms | Repeat ms | Peak MiB | Retained MiB | Trimmed MiB | Pool KiB |")
    print("|---|---|---|---:|---:|---:|---:|---:|---:|---:|")
    for policy in POLICIES:
        for profile in PROFILES:
            rows = groups[case, policy, profile]
            assert len(rows) == 3
            def mid(field):
                return median(float(row[field]) for row in rows)
            paths = ", ".join(sorted({row["kernel"] for row in rows}))
            times = [f"{mid(k+'_ms'):.3f}" for k in ("init", "first", "repeat")]
            rss = [f"{mid(k)/2**20:.2f}" for k in ("retained_peak", "retained_rss", "trim_rss")]
            if profile == "before":
                rss[-1] = "—"
            payload = median(sum(int(row["retained_"+k]) for k in ("decoded","staging","resident"))
                             for row in rows)
            print("| "+" | ".join([policy, profile, paths, *times, *rss, f"{payload/1024:.2f}"])+" |")
    print()
