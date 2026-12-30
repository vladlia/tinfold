"""Compare the two compiler checkouts using identical token IDs and warmed runs."""

import argparse
from collections import defaultdict
from pathlib import Path
from statistics import median
import subprocess


def compile_driver(compiler, work, variant):
    src = Path(__file__).with_name("kv_memory.tin")
    if variant == "q8":
        # The baseline library predates the Q8 enum variant.
        q8 = work / "q8.tin"
        q8.write_text(src.read_text().replace("ex.KvDtype.BF16", "ex.KvDtype.Q8"))
        src = q8
    binary = work / variant
    subprocess.run([compiler, "build", "--release", "-o", binary, src], check=True)
    return binary


def measure(binary, model, n, steps, repeats):
    result = subprocess.run(
        [binary, "run", model, str(n), str(steps), str(repeats)],
        check=True, text=True, stdout=subprocess.PIPE, timeout=300,
    )
    rows = [list(map(int, line.split())) for line in result.stdout.splitlines()]
    if len(rows) != repeats + 1 or any(row[:2] != [n, steps] for row in rows[1:]):
        raise ValueError(result.stdout)
    return rows[1:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("baseline", type=Path, help="parent checkout's tinfold compiler")
    parser.add_argument("--current", type=Path, default=Path("build/release2/tinfold"))
    parser.add_argument("--lengths", nargs="+", type=int, default=[512, 4096])
    parser.add_argument("--steps", type=int, default=64)
    parser.add_argument("--repeats", type=int, default=2, help="per process, two processes per build")
    parser.add_argument("--q8", action="store_true")
    args = parser.parse_args()
    work = Path("build/kv-comparison")
    work.mkdir(exist_ok=True, parents=True)
    variants = {"base": args.baseline, "paged": args.current}
    if args.q8:
        variants["q8"] = args.current
    binaries = {k: compile_driver(v, work, k) for k, v in variants.items()}
    print("tokens variant prefill_tok_s decode_tok_s save_ms restore_ms live_MiB checkpoint_MiB")
    for n in args.lengths:
        timings = defaultdict(list)
        for variant in [*variants, *reversed(variants)]:
            rows = measure(binaries[variant], args.model, n, args.steps, args.repeats)
            timings[variant].extend(rows)
        for variant, rows in timings.items():
            path = work / f"{n}-{variant}.txt"
            path.write_text("".join(" ".join(map(str, row)) + "\n" for row in rows))
            _, steps, _, pre, dec, save, restore, live, extra = map(median, zip(*rows))
            print(n, variant, f"{1e6*n/pre:.2f} {1e6*steps/dec:.2f} {save/1e3:.3f}",
                  f"{restore/1e3:.3f} {live/2**20:.2f} {extra/2**20:.2f}", flush=True)


if __name__ == "__main__":
    main()
