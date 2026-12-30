"""Summarize the five-trial specialization comparison in Markdown."""
import csv
from collections import defaultdict
from statistics import median
from specialize import HERE, FAMILIES, POLICIES

groups = defaultdict(list)
for row in csv.DictReader((HERE/"results/specialize.csv").open()):
    groups[row["case"],row["policy"],row["version"]].append(row)

names = {"small":"64³ FP8", "square":"256³ FP8", "large":"512³ FP8",
         "row":"1 × 1024 × 1024 FP8", "chain":"Pointwise", "product":"Packed FP8",
         "fusion":"Scale, bias and ReLU", "epilogue":"Fused FP32 matrix product",
         "pair":"Resident pair", "pair512":"Two 512³ products"}

def values(case, policy, key):
    for label in ("before","after"):
        samples = groups[case,policy,label]
        assert len(samples) == 5
        yield median(float(row[key]) for row in samples)

print("## Release binary sizes\n")
print("| Program | Executable bytes | Reduction | Metal bytes | Reduction |")
print("|---|---:|---:|---:|---:|")
for family,cases in FAMILIES.items():
    columns=[names[family]]
    for key in ("binary_bytes","metal_bytes"):
        a,b=values(cases[0],"auto",key)
        columns.extend([f"{a:,.0f} → {b:,.0f}",f"{100*(1-b/a):.2f}%"])
    print("| "+" | ".join(columns)+" |")
print()
for cases in FAMILIES.values():
    for case in cases:
        title = "Two 256³ products" if case=="pair" else names[case]
        print("##",title,"\n")
        print("| Policy | Last path after | Init ms | First ms | Repeat ms | Speedup | Peak MiB | Retained MiB |")
        print("|---|---|---:|---:|---:|---:|---:|---:|")
        for policy in POLICIES:
            paths = sorted({x["kernel"] for x in groups[case,policy,"after"]})
            cols=[policy,", ".join(paths)]
            for key in ("init_ms","first_ms","repeat_ms"):
                a,b=values(case,policy,key)
                cols.append(f"{a:.3f} → {b:.3f}")
            cols.append(f"{a/b:.2f}×")
            for key in ("retained_peak","retained_rss"):
                a,b=values(case,policy,key)
                cols.append(f"{a/2**20:.2f} → {b/2**20:.2f}")
            print("| "+" | ".join(cols)+" |")
        print()
