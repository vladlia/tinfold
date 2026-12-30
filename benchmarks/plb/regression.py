"""Compare only the requested workloads, including binary size once per program."""
from dataclasses import dataclass
import math

from builds import PROGRAM

# Minimum changes in the native units of the report.
FLOORS = {"median_ms": 1.0, "peak_bytes": 256 * 1024, "binary_bytes": 4096}


@dataclass(frozen=True)
class Thresholds:
    time_pct: float = 10
    memory_pct: float = 5
    binary_pct: float = 2

    def __post_init__(self):
        for name, value in vars(self).items():
            if not math.isfinite(value) or value < 0:
                raise ValueError(f"{name} must be finite and nonnegative")

    def limits(self):
        return {"median_ms": self.time_pct, "peak_bytes": self.memory_pct,
                "binary_bytes": self.binary_pct}


def snapshot(report, workloads, langs):
    """Validate and extract selected measurements from a run.py report."""
    rows = {}
    values = {}
    try:
        for row in report["results"]:
            key = row["case"], row["size"], row["language"]
            if key in rows:
                raise ValueError(f"duplicate result {key}")
            rows[key] = row
        for case, size, answer in workloads:
            group = PROGRAM[case]
            for lang in langs:
                key = case, size, lang
                if key not in rows:
                    raise ValueError(f"missing result {key}")
                row = rows[key]
                if row["answer"] != answer:
                    raise ValueError(f"answer differs for {key}")
                for metric in ("median_ms", "peak_bytes"):
                    values[(*key, metric)] = row[metric]
                program = report["builds"][lang]["programs"][group]
                values[group, None, lang, "binary_bytes"] = program["binary_bytes"]
    except (KeyError, TypeError) as exc:
        raise ValueError(f"malformed benchmark report ({exc})") from exc
    rss = report.get("memory_metric", "maxrss") == "maxrss"
    for key, value in values.items():
        missing = value is None or (type(value) is int and value == 0)
        if rss and key[-1] == "peak_bytes" and missing:
            values[key] = None  # Linux may not account short-lived processes.
            continue
        if type(value) not in (int, float) or not math.isfinite(value) or value <= 0:
            raise ValueError(f"invalid measurement {key}: {value!r}")
    return values


def exceeds(value, limit):
    # Subtracting fractional milliseconds can put equality a few ulps above a limit.
    return value > limit and not math.isclose(value, limit, rel_tol=1e-12, abs_tol=1e-12)


def compare_snapshots(before, after, thresholds=Thresholds()):
    if before.keys() != after.keys():
        raise ValueError("selected measurements differ")
    limits = thresholds.limits()
    changes = []
    for key, old in before.items():
        name, size, lang, metric = key
        new = after[key]
        if old is None or new is None:
            changes.append(dict(name=name, size=size, language=lang, metric=metric,
                                before=old, after=new, change_pct=None, regression=False))
            continue
        delta = new - old
        pct = delta * 100 / old
        changes.append(dict(name=name, size=size, language=lang, metric=metric,
                            before=old, after=new, change_pct=pct,
                            regression=exceeds(delta, FLOORS[metric]) and exceeds(pct, limits[metric])))
    return dict(thresholds=limits, floors=FLOORS, changes=changes,
                unavailable=sum(c["change_pct"] is None for c in changes),
                regressions=sum(c["regression"] for c in changes))


def print_comparison(result):
    print(f"Baseline {result['baseline']}  {result['regressions']} regressions "
          f"across {len(result['changes']) - result['unavailable']} measurements")
    if result["unavailable"]:
        print(f'  {result["unavailable"]} memory comparisons unavailable')
    for row in result["changes"]:
        if row["regression"]:
            label = row["name"] if row["size"] is None else f"{row['name']} {row['size']}"
            scale, unit = (1, "ms") if row["metric"] == "median_ms" else (1024, "KiB")
            print(f"  {row['language']} {label} {row['metric']}  "
                  f"{row['before']/scale:.2f} -> {row['after']/scale:.2f} {unit} "
                  f"({row['change_pct']:+.1f}%)")
