"""Summarize the expression A/B matrix. Run from the worktree root."""
import csv
from collections import defaultdict
from statistics import median
from expressions import CASES, HERE, POLICIES

groups = defaultdict(list)
with (HERE / "results/expressions.csv").open() as f:
    for row in csv.DictReader(f):
        groups[row["case"], row["policy"], row["version"]].append(row)

names = {"arithmetic": "Four vector expressions", "scale": "Scale, bias and ReLU",
         "matrix": "Three matrix expressions", "product": "Matrix product, bias and ReLU"}


def pair(case, policy, key):
    for label in ("before", "after"):
        rows = groups[case, policy, label]
        assert len(rows) == 7 and len({r["trial"] for r in rows}) == 7
        yield median(float(r[key]) for r in rows)


def path(case, policy, label):
    return ", ".join(sorted({r["last_backend"] for r in groups[case, policy, label]}))


print("## Production executables\n")
print("| Program | Before bytes | After bytes | Change |")
print("|---|---:|---:|---:|")
for case in CASES:
    a, b = pair(case, "auto", "binary_bytes")
    print(f"| {names[case]} | {a:,.0f} | {b:,.0f} | {b-a:+,.0f} ({100*(b/a-1):+.2f}%) |")
for case in CASES:
    print("\n##", names[case]+ "\n")
    print("| Policy | Path | Init ms | First ms | Repeat ms | Repeat speedup | Peak MiB | Retained MiB |")
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for policy in POLICIES:
        columns = [policy, " → ".join(path(case, policy, v) for v in ("before", "after"))]
        for key in ("init_ms", "first_ms", "repeat_ms"):
            a, b = pair(case, policy, key)
            columns.append(f"{a:.3f} → {b:.3f}")
        columns.append(f"{a/b:.2f}×")
        for key in ("retained_peak", "retained_rss"):
            a, b = pair(case, policy, key)
            columns.append(f"{a/2**20:.2f} → {b/2**20:.2f}")
        print("| "+" | ".join(columns)+" |")
    print("\n| Policy | After init MiB | After first MiB | After repeat MiB |")
    print("|---|---:|---:|---:|")
    for policy in POLICIES:
        columns = [policy]
        for key in ("init_rss", "first_rss", "repeat_rss"):
            a, b = pair(case, policy, key)
            columns.append(f"{a/2**20:.2f} → {b/2**20:.2f}")
        print("| "+" | ".join(columns)+" |")
