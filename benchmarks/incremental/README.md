# Incremental check and test benchmarks

See the [review after merging main](main-review.md) for the latest comparison with Phase 0 and the review fixes.

See the [40/41 investigation](gate-failure.md) for failure capture and repeat measurements. See the [gate edit profile](gate-edit.md) for timings of one changed case and the runner optimizations. See the [cold and edit investigation](cold.md) for the idle-host comparison and profiling results. See the [Phase 6 comparison](phase6.md) for compiler pre-parse checks, native tool discovery and timing variability. See the [Phase 5 comparison](phase5.md) for shared runner and library eval measurements. See the [Phase 4 comparison](phase4.md) for native executable reuse and the [Phase 3 comparison](phase3.md) for generated test harnesses and completion reporting. See the [Phase 2 comparison](phase2.md) for standalone and batch checks and the [Phase 1 comparison](phase1.md) for cache modes and lifecycle measurements.

Phase 0 measures the existing compiler and runners. Run these commands from the checkout with a release compiler at `build/release2/tinfold`, Python 3.10+ and BSD or GNU `/usr/bin/time`.

```sh
export TINFOLD_HOME="$PWD" TINFOLD="$PWD/build/release2/tinfold"
bash tools/tinfold-lib/build.sh
sh eval-runner/build.sh
python3 benchmarks/incremental/measure.py --jobs 4 --runs 5
python3 benchmarks/incremental/differential.py
```

The benchmark writes raw samples to `build/incremental.json`. Use `--output PATH` to keep multiple runs. Each repetition starts with an empty private Tinfold cache, repeats the same command and then appends a comment to one source file. The OS file cache stays warm. Only scratch copies change. The compiler copy keeps the sibling runtime layout required for compiler-source classification.

## Results at e5daaf1

Apple M5, macOS 27.3 arm64, release tools, four jobs. Each cell is the median of five samples. Wall time includes the timing wrapper and process startup. Internal times are cumulative milliseconds from the compiler's own verbose output. Compare like columns across revisions.

| Workload | Cold ms | Warm ms | Edit ms | Warm parsed ms | Warm checked ms | Warm peak RSS MiB | Warm footprint MiB |
|---|---:|---:|---:|---:|---:|---:|---:|
| Check compiler | 577.90 | 640.39 | 545.55 | 58 | 630 | 146.17 | 143.67 |
| Check eval runner | 67.87 | 64.79 | 64.88 | 9 | 59 | 27.92 | 25.25 |
| Check hello | 13.08 | 12.64 | 12.63 | 3 | 8 | 9.94 | 7.27 |
| Build hello | 171.85 | 81.59 | 84.26 | 4 | 9 | 39.50 | 9.58 |
| Test two files | 454.53 | 109.45 | 237.75 | — | — | 1.95 | 1.11 |
| Eval 41 cases | 424.63 | 83.86 | 135.61 | — | — | 17.19 | 7.17 |

See [all 90 samples](baseline.csv). The compiler self-check took 524–695 ms warm. It has no check cache at this revision. The variation exceeds the proposed 5% regression threshold, so confirm small changes with interleaved repeated runs on an idle machine. Warm hello builds reached generated IR at 11 ms and linked at 67 ms.

The test package combines the existing mixed test fixture with one extra runtime test, for five runtime tests and one comptime test. The eval workload uses mainline adler32 and bits. All five repetitions reused 0, 41 and 40 cases respectively. These are focused workloads. The full verification gate was not run.

The two runners do not expose child compiler phase times. Memory comes from the OS time report for each command and does not measure simultaneous process-tree memory. In particular the test launcher figure cannot establish the full suite's memory ceiling. macOS also reports peak physical footprint. Linux reports MaxRSS in KiB, converted to bytes in JSON.

| Executable | Bytes |
|---|---:|
| tinfold | 4,750,136 |
| tinfold-lib | 1,065,512 |
| tinfold-evals | 703,792 |
| hello | 192,888 |

## Differential checks

Each pair uses the same source paths and compares status, stdout, stderr and test-written execution traces. A new private cache for each reference prevents reuse from previous invocations but allows writes. Use `--fresh` with a Phase 1 compiler to disable caching for the reference invocation. Only the eval runner's specific reuse count is removed before comparing output.

Eight scenarios passed. They cover equal-size edits with preserved mtime and recovery, import symlink retargeting, warnings, build IR and executable behavior, eval reuse, changed native output, named and unnamed comptime tests, and live fixture reads under default, isolated and interpreted execution. The fixture records test order and emits a mock completion line on stdout.

The ninth scenario reproduced a silent success after `env.exit(0)` skipped the following test. The harness reports this precise result as a known skip in baseline mode. Strict mode already requires the runner to report failure. Phase 3 now detects that early exit in both modes.
