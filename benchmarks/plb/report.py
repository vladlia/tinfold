"""Render a three-language run as Markdown, slowest relative to Rust first."""
import argparse
import json
from pathlib import Path


def render(report):
    changes = report.get("comparison", {}).get("changes", [])
    prior = {(c["name"], c["size"], c["metric"]): c for c in changes
             if c["language"] == "tinfold"}
    rows = {}
    for r in report["results"]:
        rows.setdefault((r["case"], r["size"]), {})[r["language"]] = r

    def factor(key):
        group = rows[key]
        return group["tinfold"]["median_ms"] / group["rust"]["median_ms"]

    def cell(r):
        peak = f'{r["peak_bytes"]/2**20:.2f}' if r["peak_bytes"] else "n/a"
        return f'{r["median_ms"]:.3f} / {peak}'

    metric = "footprint" if report.get("memory_metric") == "footprint" else "RSS"
    lines = ["# Tinfold, Rust and Zig", "",
             f'{report["host"]}. Cells show median milliseconds / peak {metric} MiB. '
             "A factor above 1 means Tinfold took longer than Rust.", ""]
    header = ["Case", "Input", "Tinfold", "Rust", "Zig", "Tinfold / Rust"]
    if prior:
        header += ["Previous Tinfold", "Time Δ", f"{metric} Δ"]
    lines += ["| " + " | ".join(header) + " |", "| --- |" + " ---: |" * (len(header) - 1)]
    for key in sorted(rows, key=factor, reverse=True):
        group = rows[key]
        fields = [key[0], str(key[1]), *(cell(group[l]) for l in ("tinfold", "rust", "zig")),
                  f"{factor(key):.2f}×"]
        if prior:
            time, rss = (prior[(*key, metric)] for metric in ("median_ms", "peak_bytes"))
            fields.append(cell(dict(median_ms=time["before"], peak_bytes=rss["before"])))
            fields.extend(f'{c["change_pct"]:+.1f}%' if c["change_pct"] is not None else "n/a" for c in (time, rss))
        lines.append("| " + " | ".join(fields) + " |")
    if changes:
        available = len(changes) - report["comparison"].get("unavailable", 0)
        lines += ["", "## Regression flags", "",
                  f'{report["comparison"]["regressions"]} of {available} measurements '
                  "exceeded both thresholds.", ""]
        if report["comparison"].get("unavailable"):
            lines += [f'{report["comparison"]["unavailable"]} memory comparisons unavailable.', ""]
        for c in changes:
            if c["regression"]:
                size = "" if c["size"] is None else f' {c["size"]}'
                lines.append(f'- {c["language"]} {c["name"]}{size} '
                             f'{c["metric"]} {c["change_pct"]:+.1f}%')
    return "\n".join(lines)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    try:
        print(render(json.loads(args.report.read_text())))
    except (OSError, KeyError, ValueError, ZeroDivisionError) as exc:
        parser.error(f"expected a complete three-language report ({exc})")
