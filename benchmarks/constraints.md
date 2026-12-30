# Pair constraints in the self-hosted compiler

The first [pair constraint](../docs/LANGUAGE.md#pair-constraints) experiment removed one bounds comparison from the compiler's source-site loop. It did **not** make the compiler faster overall.

## Measurements

Local macOS arm64 run against commit `81bad2f0`. Each row compares medians. Alternate which binary goes first on each pair of runs. Use release compilers, `--verbose`, four Clang jobs for builds and identical libraries. Timings include process startup.

| Workload | Pairs | Before | After | Wall change | Peak RSS before → after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Release build of each compiler's own source, empty object cache | 4 | 7,733 ms | 7,764 ms | +0.4% | 226.18 → 225.25 MiB |
| Check the unchanged compiler source | 10 | 741.5 ms | 746.8 ms | +0.7% | 177.66 → 177.73 MiB |
| Release build of the unchanged compiler source, warm object cache | 6 | 1,242.8 ms | 1,256.7 ms | +1.1% | 217.02 → 217.11 MiB |

The first row includes compiling the implementation itself. The baseline took 7.66–7.80 s and the candidate took 7.75–7.80 s. The intervals overlap. The other rows measure the compiler as an executable doing identical work. Both versions emitted byte-identical LLVM IR on the unchanged source. These small differences on one host do not establish a general regression or gain.

The release binaries from the clean builds grew from 4,148,008 to 4,165,064 bytes. The compiler and seed grew by 457 net source lines. Checking their own sources produced 392,076 and 393,435 MIR instructions respectively.

## Where the checks went

* [Diagnostic rendering](../compiler/src/diagnostics/render.tin) clamps a raw end to the visible start and returns an [ordered span](../compiler/src/span.tin). The relation holds by construction. Both versions of `marker_row` retain two packed panic calls. Ordering alone cannot prove that the text contains the span.
* [Publication](../compiler/src/check/publish.tin) takes the same prefix of each scratch buffer. This proves equal lengths without another comparison or traversal. Each prefix must still fit its own storage.
* [Source-site generation](../compiler/src/driver/native.tin) checks equal lengths once before entering `build_sites`. Indexing the instruction precedes the profiling shortcut so it runs on every path that reads a span. In that function the emitted LLVM IR has six unsigned bounds comparisons (`icmp uge i64`) instead of seven, and eight packed panic calls instead of nine. This trades one repeated check for one outside the loop. It also reads the instruction descriptor in profiling mode.
* In the isolated [paired read](../evals/mainline/constraints/paired.tin), compare `both` with an otherwise identical version without the clause and its proof query. The emitted function has one bounds comparison instead of two. [Replacing the pair](../evals/mainline/constraints/replaced.tin) between reads must retain the failing check.

## Repeat

Use a separate checkout per version with its own release compiler and `lib/`. For the first row, run in each checkout. For both execution rows run both binaries from the baseline checkout with `TINFOLD_HOME` set to that checkout. Warm each once before measuring the execution rows.

```sh
"$compiler" check --verbose compiler/src/main.tin
"$compiler" build --verbose --release --jobs=4 --cache-dir="$cache" -o "$out" compiler/src/main.tin
```

Give every clean build a fresh cache directory. Reuse one cache for the warm builds. Use distinct output paths and compare the two warm `.ll` files with `cmp`. Measure elapsed time with a monotonic clock and peak resident bytes of the compiler process with macOS `wait4`. This is a fresh object cache, not a cold filesystem.

## Quantified slice constraints

This second experiment uses the pair-only compiler from the first
experiment as its baseline. Both builds ran locally on macOS arm64 in the
same session using the procedure above. The candidate adds both
[`where for` forms](../docs/LANGUAGE.md#quantified-slice-constraints)
and uses one explicit validation loop in
[`checked_messages`](../compiler/src/driver/native.tin).

| Workload | Pairs | Pair only | Quantified | Wall change | Median peak RSS before → after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Own release build, empty object cache | 4 | 7,833.6 ms | 7,890.6 ms | +0.7% | 224.57 → 225.09 MiB |
| Check pair-only source | 10 | 753.2 ms | 757.9 ms | +0.6% | 178.33 → 178.38 MiB |
| Release build of pair-only source, warm cache | 6 | 1,271.1 ms | 1,266.8 ms | −0.3% | 218.11 → 218.16 MiB |

Clean builds ranged from 7.78 to 7.88 s before and 7.87 to 8.13 s after.
An earlier run before relocating the shared syntax type measured −0.3% for clean builds and −0.6% for checks. The small differences changed direction, so these runs show no consistent speedup. The two warm
builds produced byte-identical LLVM IR on the same source. The clean
release executable grew by 18,800 bytes (4,164,888 to 4,183,688).
Checking the compiler's own source grew from 393,435 to 394,917 MIR
instructions.

The added pass checks each panic message's end against the buffer length
and each preceding end against the next start. It runs once per native
build before forming the message slices. There is no extra scan at
construction or on read. The checker rejects incomplete traversals and
stale evidence. It does not yet use these facts to remove slice checks.
These measurements do not cover mutable restoration blocks.

## Reusing constraints in the compiler

This follow-up compares the quantified implementation above with the
version that carries constraints across more views and function results.
Count comparisons in each release LLVM function before Clang optimization.

| Function | Comparison | Earlier | With constraints |
| --- | --- | ---: | ---: |
| `build_sites` | `icmp uge i64` | 6 | 4 |
| `build_program` | `icmp ugt i64` | 5 | 3 |
| `compiler_identity` | `icmp ugt i64` | 2 | 0 |
| `checked_messages` | `icmp ugt i64` | 3 | 4 |

The added comparison in the validator establishes endpoint order. A
reader can use that fact together with containment to skip both checks
on the message slice. The runtime marker search returns a boundary no
larger than its argument's length, sufficient for the prefix in
`compiler_identity`. These counts describe individual functions. They
do not measure how frequently a check executes.

For [the operation fixture](../evals/mainline/constraints/uses.tin),
comparing `--prove-checks=off` with `--prove-checks=remove` shows one
index comparison removed in `read`, two range comparisons removed in
`prefix` and one checked subtraction replaced by subtraction in `width`.
Compiling [sorted](../evals/mainline/constraints/sorted.tin) and
[its expansion](../evals/mainline/constraints/sorted_explicit.tin)
from the same path with release proof removal produced byte-identical
LLVM IR.

On the same earlier compiler source, alternate the order of two release
compilers for six measured pairs after one warm-up pair, with four jobs
for release builds. The rebuilt baseline matched the saved LLVM IR.

| Workload | Earlier median (range) | Updated median (range) |
| --- | ---: | ---: |
| Check | 792.7 ms (770–841) | 775.9 ms (768–809) |
| Warm release build | 1,301.9 ms (1,277–1,342) | 1,298.3 ms (1,282–1,373) |

The ranges overlap. This run does not establish an overall speedup.

## Argument, nested field and mutation bounds

This comparison starts with the preceding compiler snapshot (nine result
bounds). It includes all 17 additional searches, a shared metadata lookup
and five entry bounds. Both release compilers used four Clang jobs on
macOS arm64. Alternate the first compiler each pair. For check and warm
builds, use the unchanged earlier compiler source and discard the first
pair. For cold builds, each compiler builds its own source with a new
empty cache. The cold builds reproduced the respective saved release IR.

| Workload | Pairs | Before median (range), ms | After median (range), ms | Change | Median peak RSS, MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Check | 8 | 853.4 (846–864) | 855.9 (840–981) | +0.3% | 179.89 → 180.95 |
| Warm release build | 6 | 1,511.2 (1,469–1,553) | 1,560.8 (1,500–1,641) | +3.3% | 220.67 → 221.74 |
| Clean release self-build | 4 | 12,903.6 (10,364–16,448) | 14,233.5 (10,547–18,289) | +10.3% | 224.09 → 222.88 |

The release executable grew from 4,185,416 to 4,205,240 bytes. The
measurements show no end-to-end speedup. Clean timings varied widely,
including a pair where the updated build was over five seconds faster.
The cold workload also includes compiling the new checker itself.

| Compiler function | Earlier `icmp uge i64` | Updated |
| --- | ---: | ---: |
| `resolve_external` | 1 | 0 |
| `imported_child` | 1 | 0 |
| `module_at` | 1 | 0 |
| `find_declaration` | 1 | 0 |
| `standard_print` | 1 | 0 |
| `primitive` | 2 | 1 |

The first two functions consume entry bounds. The other four consume
the index from `alias_at` on the matching alias table. These are six
static comparisons removed in selected functions. Validation also adds
work. For example, `direct_module` checks the imported parent before
returning it or passing it to the child lookup, and `function_of` checks
the fallback entry. Neither check follows from the loop's range.

In the [mutation fixture](../evals/mainline/constraints/field_mutation.tin),
`take` increments a counter before indexing a nested slice. The release
IR contains no unsigned bounds comparison there. In the
[replacement case](../evals/mainline/constraints/field_replaced.tin),
overwriting the slice's parent retains the trap.

## Profiling the argument-bound compiler

The baseline here is the **after** column of the preceding experiment.
I saved its source, release binary and IR before editing. A folded CPU
profile of a warm release self-build put 647 of 1,649 samples in
`check_mir`, including 406 in `propagate_delta` and 195 in
`check_invalidations`. The bound helpers were too small to explain the
earlier clean-build timing difference from this profile alone.

* [Borrow candidates](../compiler/src/borrow/candidates.tin) use one
  scratch word per frame slot. Each local or parameter origin marks the
  bit for every slot borrowing it, modulo 64. Before walking the region
  list, intersect this mask with the live candidate word. Origins sharing
  a bucket and slots sharing a bit can only add candidates. The existing
  exact check still decides in the same order.
* [Function declarations](../compiler/src/syntax/astdecl.tin) keep two
  expression IDs. Only functions with a bound allocate the comparison in
  the parser's existing expression pool. The checker decodes it on demand.

On the same saved compiler input, the copy profiler recorded 18,498,796
entries to `check_live_slot` before and 5,861,048 after (68% fewer).
`intersects` fell from 27,181,862 to 18,676,004 calls. The declaration
copy in `check_module_names` stayed at 3,147,324 copies but shrank from
416 to 336 bytes each. These are instrumented source-level counts.
LLVM can eliminate copies in a release binary.

The table uses the preceding protocol on macOS arm64. The paired column
is the median of each pair's percentage change. The two time columns
are independent medians with ranges. I added 12 warm pairs after the
first eight varied widely and included all 20.

| Workload | Pairs | Before, ms | After, ms | Paired | Median peak RSS, MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Check | 10 | 996.3 (874–1,200) | 934.5 (866–1,142) | −6.7% | 181.63 → 180.78 |
| Warm release build | 20 | 1,629.8 (1,453–2,732) | 1,506.6 (1,437–3,968) | −1.2% | 222.41 → 221.62 |
| Clean release self-build | 4 | 10,440 (10,105–11,141) | 10,500 (10,116–11,388) | +1.1% | 222.32 → 222.62 |

Three separate repetitions with macOS `/usr/bin/time -l` gave the
following median retired instruction counts in billions.

| Workload | Before | Borrow filter alone | Both edits |
| --- | ---: | ---: | ---: |
| Check | 11.916 | 11.481 | 11.469 |
| Warm release build | 18.127 | 17.752 | 17.750 |

The filter accounts for nearly all the instruction savings. Checking
was faster in 8 of 10 pairs, warm builds in 12 of 20. The first eight
warm pairs had a 2.9% higher independent median and the next 12 a 0.2%
higher one. Pooling shifts the median substantially, so use the paired
column and treat the warm wall-time effect as small and uncertain.
The earlier 10.3% difference involved different source snapshots.
These measurements cannot attribute it to bound handling or establish
a clean-build speedup. All warm builds emitted the saved IR byte for
byte, and each clean build reproduced its own compiler's IR.

## Clean release phases against the pre-constraints compiler

The baseline is `81bad2f0`, before any constraint edits in this worktree.
The current version includes the borrow filter and compact bounds above.
The earlier 10.3% measurement compared two intermediate versions.

* **A** builds the original compiler with itself.
* **B** builds the original source with the current compiler.
* **C** builds the current compiler with itself.

I ran six rounds in orders ABC, CBA, BCA, ACB, CAB and BAC. Each build
used `build --release --jobs=4 --verbose`, a fresh object cache, identical
libraries and Apple Clang 21.0.0 on macOS arm64. Clean means an empty
Tinfold object cache. The OS file cache was left alone.

Temporary release compilers logged phase boundaries and counted time
inside [the queue's wait call](../compiler/src/driver/cgu_queue.tin).
The inputs contained no timing probes. Each build reproduced the LLVM
IR from its corresponding uninstrumented compiler and source combination.
A native wrapper measured elapsed time and child user plus system CPU
time with a monotonic clock and `wait4` around Clang and `dsymutil`.

All times are milliseconds. A, B and C are medians. The last column is
the median of the six within-round differences. Medians need not add up.
[Per-run data](constraints-phases.csv) includes the ten individual LLVM
modules, numbered in launch order.

| Wall time by phase | A | B | C | Paired C − A |
| --- | ---: | ---: | ---: | ---: |
| Startup, loading and parsing | 95.5 | 97.0 | 101.0 | +2.5 |
| Type checking and MIR lowering | 178.0 | 185.5 | 204.0 | +15.0 |
| Call resolution, drop flags and names | 20.0 | 19.0 | 19.0 | -1.0 |
| MIR, scope and borrow checking | 584.5 | 559.0 | 569.0 | -13.5 |
| Specialization | 1.0 | 1.0 | 1.0 | +0.0 |
| Check elimination and buffer simplification | 111.5 | 112.0 | 113.5 | +2.0 |
| Unreachable MIR removal | 6.0 | 5.0 | 5.0 | -1.0 |
| Reachability and proof setup | 2.0 | 2.0 | 2.0 | +0.0 |
| Proof search | 166.5 | 168.5 | 173.5 | +5.0 |
| Proof removal and pruning | 6.0 | 6.0 | 6.0 | +0.0 |
| Native setup and source sites | 13.0 | 12.5 | 14.0 | +0.5 |
| IR generation and job setup excluding queue waits | 238.0 | 243.0 | 246.5 | +4.5 |
| Combined IR write | 15.5 | 23.0 | 20.0 | +1.5 |
| Queue cleanup excluding waits | 11.0 | 11.5 | 10.0 | -1.5 |
| Waiting for Clang during emission | 6,825.0 | 6,906.5 | 6,978.5 | -172.0 |
| Waiting for outstanding Clang jobs | 1,991.0 | 1,968.5 | 2,015.0 | -42.0 |
| Clang runtime compilation | 637.1 | 756.8 | 618.0 | -9.0 |
| Clang link invocation | 46.3 | 48.8 | 46.8 | +0.3 |
| Debug symbols | 62.1 | 63.4 | 60.6 | -2.0 |
| Remaining startup, dispatch and exit | 20.5 | 23.4 | 21.1 | +0.7 |
| **Total** | 11,074.5 | 11,277.0 | 11,263.4 | -304.6 |

The following measurements overlap the phases above. The Clang span
starts at the first IR compile and ends when the last one finishes. CPU
time sums all ten jobs. Runtime preprocessing overlaps compiler work.

| Diagnostic measurement | A | B | C | Paired C − A |
| --- | ---: | ---: | ---: | ---: |
| Through queue completion excluding waits | 1,454.5 | 1,454.5 | 1,525.0 | +25.5 |
| All waits for Clang IR jobs | 8,866.5 | 8,858.0 | 8,993.5 | -298.0 |
| Clang IR span | 9,069.5 | 9,070.0 | 9,235.1 | -284.9 |
| Clang IR CPU | 29,707.7 | 29,717.4 | 30,155.8 | -135.0 |
| Runtime preprocessing | 42.0 | 41.0 | 45.3 | +1.9 |
| Runtime compilation CPU | 621.9 | 690.7 | 606.9 | -5.6 |
| Link CPU | 86.6 | 88.5 | 86.7 | +0.2 |

On the same original input A and B both lowered 392,076 MIR instructions
and proved 2,122 checks. B emitted 26,072 fewer bytes of IR. C read 493
files instead of 479, lowered 399,047 instructions and proved 2,164
checks. Its 45,281,804 bytes of IR are 1.82% more than A's 44,473,596.

In the CSV, columns through `total` are the phases above in order.
`preIR` ends at the source-site table. The other timing columns are in
milliseconds. Module start and end times are relative to process launch.
`bytes` measures LLVM text, and `proofs` counts successful proofs.

### Work independent of wall time

Retired instructions in billions from macOS `/usr/bin/time -l`.
I measured the Tinfold process in two additional clean rounds (ABC and
CBA). Its counters exclude spawned tools. For Clang, the driver counts
missed the backend, so I split each saved IR file at the recorded module
boundaries and replayed each module once with the `-cc1` command from
`clang -###`. The sum excludes the runtime, linker and driver. Module
boundaries move as functions change, so compare totals across builds.

| Process | A | B | C | B vs A | C vs A |
| --- | ---: | ---: | ---: | ---: | ---: |
| Tinfold, mean | 18.178 | 17.557 | 17.757 | -3.42% | -2.32% |
| Clang IR, sum | 210.192 | 209.792 | 212.720 | -0.19% | +1.20% |
| Clang module 0 | 24.426 | 24.424 | 24.965 | -0.01% | +2.20% |
| Clang module 1 | 21.566 | 21.498 | 21.611 | -0.32% | +0.20% |
| Clang module 2 | 22.767 | 22.720 | 22.730 | -0.21% | -0.17% |
| Clang module 3 | 20.921 | 20.888 | 21.548 | -0.16% | +3.00% |
| Clang module 4 | 16.251 | 16.202 | 16.391 | -0.30% | +0.86% |
| Clang module 5 | 20.389 | 20.307 | 20.685 | -0.40% | +1.45% |
| Clang module 6 | 22.041 | 22.003 | 22.263 | -0.17% | +1.01% |
| Clang module 7 | 26.816 | 26.767 | 25.885 | -0.18% | -3.47% |
| Clang module 8 | 18.679 | 18.663 | 20.045 | -0.09% | +7.31% |
| Clang module 9 | 16.334 | 16.321 | 16.599 | -0.08% | +1.62% |

### Interpretation

The independent self-build medians rose 1.7%, yet C finished faster
than A in five of six rounds. The median paired percentage change was
−2.65%, with individual pairs from −14.4% to +14.9%. The data do not
establish a repeatable clean-build slowdown or speedup. The current
compiler spent a median 79.7% of wall time waiting for IR compilation.
Even with identical C inputs, those waits ranged from 8.29 to 9.99 s.
The ordinary verbose emission timing includes waiting for queue space.

On unchanged input, the current Tinfold process retired 3.42% fewer
instructions and Clang's backend retired 0.19% fewer. Moving from B to
C added 1.14% to Tinfold's instruction count and 1.40% to Clang's.
This isolates a modest cost of compiling the larger source. It cannot
explain the earlier 10.3% wall-time difference by itself. The largest
individual backend increase was in module 8, one of the final two jobs.

## Overlapping runtime compilation and refilling Clang slots

All variants built the same saved pre-scheduling compiler source on
macOS arm64 with Apple Clang 21, `--release --jobs=4 --verbose` and a
fresh object cache for every build. The same release compiler built
the variants. A timed wrapper around Clang recorded start, end and CPU
time. Every build launched ten IR compiles, preprocessed and compiled
the runtime, linked after all objects finished, used at most four Clang
processes and reproduced the same 45,281,804 bytes of LLVM IR.

The [queue](../compiler/src/driver/cgu_queue.tin) can wait for any running
module to exit when it needs space. The [driver](../compiler/src/driver/native.tin)
can reserve a free slot for the runtime after submitting the last module,
before draining the queue. The variants isolated these edits in separate
source copies. No settings were added.

### Four-way comparison

Eight rounds, with each variant first, second, third and fourth twice.
The first four rounds varied widely, so I added four more and retained
every run. Labels A through D follow table order. The orders were ABDC,
BCAD, CDBA, DACB, ADBC, DCAB, CBDA and BACD. Values are medians in ms.
Change compares independent total-time medians against A. The refill
delay runs from the first of the four initial jobs exiting to the fifth
starting. Overlap is the runtime compile interval that fell within the
IR job span.

| Variant | Total | Change | IR job span | First refill delay | Runtime overlap | IR CPU sum |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A. Previous driver | 10,166 | — | 7,963 | 284 | 0 | 25,424 |
| B. Runtime overlap | 9,516 | −6.4% | 8,004 | 338 | 792 | 26,343 |
| C. Completion order | 10,006 | −1.6% | 7,783 | 6 | 0 | 26,214 |
| D. Both | 10,509 | +3.4% | 8,821 | 7 | 961 | 27,703 |

B and C each beat A in six rounds. D beat A in three. Even A alone
ranged from 7.93 to 26.47 seconds. D's IR jobs used 9% more aggregate
CPU time than A's at the median, despite identical inputs. This run
does not establish an end-to-end gain for D. All 16 builds with runtime
overlap hid the entire runtime compile within the LLVM job span.

### Scheduling estimates

For each of the 32 sets of measured job durations, I simulated all four
policies with four slots. The model starts four jobs at time zero and
launches each subsequent job as soon as the policy allows. It holds
each duration fixed, ignoring emission, launch costs and changes in CPU
contention. Median estimated savings over FIFO were 769 ms for runtime
overlap, 325 ms for completion order and 1,086 ms for both. These are
estimates of scheduling potential. The table above contains actual times.

[Per-build measurements and estimates](constraints-scheduling.csv) use
milliseconds. `before_ir_ms` ends at the source-site table, `native_ms`
is the remaining elapsed time and `clang_cpu_ms` sums user and system
time for the ten LLVM jobs. The numbered IR columns give each job's
elapsed time. The last three columns are simulated savings.

### Combined follow-up

I ran eight more pairs in orders AD, DA, DA, AD, DA, AD, AD and DA.
The independent medians were 9,350 ms for A and 9,790 ms for D
(+4.7%). The median within-pair percentage change was +2.5%. D won
three of eight pairs. Its first refill delay fell from 271 to 6 ms,
and all eight runtime compiles overlapped completely. Its median IR
span increased from 7,486 to 8,164 ms. There was no repeatable overall
speedup from combining the changes. Contention and variation in host
load remain possible explanations. The measurements do not distinguish
them. Rounds 9–16 in the CSV are this follow-up and omit the simulation.

## CPU contention during clean builds

The earlier scheduling comparison did not hold host load constant.
In its [48 traces](constraints-scheduling.csv), the median of each build's
mean duration for the **first four** LLVM jobs was 2.49 s with the original
driver and 3.05 s with both changes. Those jobs start before runtime compilation. The earlier
logs contain durations only, so they cannot identify which other work
was running. They do show that comparing total times alone can conflate
runtime overlap with variation earlier in the build.

### Method

Use the saved combined driver and its unchanged compiler source, Apple
M5 (10 cores), Apple Clang 21, release mode, four jobs and an empty
Tinfold cache for each build. A temporary Clang wrapper recorded elapsed
time, child user and system time, context switches and peak resident
memory with a monotonic clock and `wait4`. A sampler read per-core busy
and idle ticks about every 100 ms using `host_processor_info`. Other
busy cores is an estimate, computed by subtracting measured Clang CPU
seconds per second from system-wide busy cores during the object phase.
It includes Tinfold and other processes. It does not identify a process,
clock speed, or which cores ran particular jobs.

The object phase spans the first LLVM launch through the last LLVM
or runtime object completion. IR CPU share divides summed LLVM CPU
time by summed LLVM elapsed time. A low share indicates time off CPU,
which can include both scheduling and I/O waits. All values in the
tables are medians. Times are milliseconds.

### Isolating runtime overlap

Six rounds used all permutations of A, B and F with completion-based
refill throughout. For A the wrapper held the runtime until all ten
LLVM jobs exited, checking completion markers at 1 ms intervals.
B used the existing combined scheduler. F reserved one extra slot
before starting the runtime. All three emitted byte-identical IR.

| Start runtime | Clean build | Object phase | LLVM CPU share | Other busy cores | Runtime overlap |
| --- | ---: | ---: | ---: | ---: | ---: |
| A. After LLVM | 8,931 | 7,373 | 94.0% | 5.99 | 0 |
| B. Three LLVM jobs left | 7,367 | 6,239 | 97.2% | 4.59 | 590 |
| F. Two LLVM jobs left | 8,012 | 6,795 | 94.8% | 5.67 | 633 |

All six B runs finished the runtime before module 9, the last object
on the path to linking. On the two rounds with the lightest background
load for both A and B, the object phase fell from 6.12 and 6.13 s to
5.49 and 5.47 s. The runtime overlapped completely in both cases.
The previously reported slowdown was not reproducible as a consistent
cost of running the runtime alongside three jobs. Host load varied
substantially even across adjacent runs.

### Other layouts tested

I left the partitioner unchanged. In six further rounds, tapering the
module sizes or shrinking just the final two reduced the median interval
from module 9 launch to the last object from 1,669 ms to 1,188 or
1,261 ms. Both moved work earlier. Each lost four of six paired
end-to-end comparisons, and the resulting compilers were 30,000 and
14,320 bytes larger. In a separate six-pair trial, eleven modules
increased median LLVM CPU time from 19.99 to 21.77 seconds.

### Reusing the exit watcher

The queue used to create a watcher every time it needed space, then
register all live children again. It now opens one on demand and
registers only new entries. Cache hits require no registrations.
After a failure the queue falls back to the first running child, closes
the failed watcher and can start fresh on the next wait.

In separate instrumented clean builds of ten modules with four jobs,
I counted calls to the runtime's watch functions. Opens and closes
each fell from seven to one. Registrations fell from 28 to 10.
The driver still requests seven completions and reaps every child.
An already exited child can be reported immediately during registration.

In six sequential pairs, the original combined scheduler took 9.74 s
at the median and watcher reuse took 15.31 s. LLVM CPU share was
94.2% versus 64.9%, and estimated other activity was 5.77 versus
7.54 busy cores. During the slowest revised run, the host averaged
9.94 busy cores. The Clang jobs together received only 1.45 cores.
The runtime finished 5.53 s before the last LLVM job. All runs
emitted byte-identical IR.

A follow-up launched both drivers side by side with separate empty
caches, alternating the launch order across four pairs. This deliberately
introduced contention while exposing both builds to the same periods of
host load. Median LLVM CPU shares were 64.8% and 64.2%. The original
took 14.82 s and watcher reuse took 14.91 s. The revised driver was
0.2–1.4% slower in all four pairs. The demonstrated saving is in
watcher operations. There is no measured wall-time speedup.

### Data

[Raw measurements](constraints-contention.csv) include the exploratory
module-count pilot, the overlap control (`compare`), the two partition
experiments (`balance`), the eleven-module follow-up (`confirm`), and
the watcher trials (`final` and `parallel`). Pilot runs were exploratory
only. A separate compiler build began near the end of the pilot.
`combined` is the scheduler before watcher reuse throughout.

Time columns use ms. `pre` ends at the source-site table. `backend`
is the object phase defined above. `first4` spans the launch of the
first module through the last completion of the initial four.
`active` counts average simultaneous Clang jobs, `cpu_cores` measures
their CPU use in cores, and `system_busy` includes all processes.
`other` is omitted for concurrent runs. `ivcsw` sums involuntary
context switches for LLVM jobs. `peak_mib` is the largest individual
LLVM job's peak RSS. `critical` identifies the last object by zero-based
module number, with −2 for the runtime. `sha` is the SHA-256 of the IR.

## Clang profile and pointer arguments

Apple Clang 21.0.0 on macOS arm64 compiled the same compiler snapshot
with the previous and revised emitters. The release build used four
jobs and ten LLVM modules. I split the retained IR at each module's
`@tf_argc` declaration and profiled each module separately with
`clang -arch arm64 -O2 -g -Wno-override-module -ftime-report -ftime-trace -ftime-trace-granularity=100 -c`.

The original serial trace spent 20.4 s generating machine code and
15.2 s optimizing IR. AArch64 instruction selection and InstCombine
were the largest individual passes in those phases. Two instances of
`compile_with_traits` each contained 947 allocas and 592 pointer
reloads from slots. Both appeared among the five most expensive
functions in code generation. Their bodies differ. Across the compiler,
even dropping debug locations left only 0.15 MB of duplicate function
bodies outside imported inline definitions.

The emitter now uses incoming pointer arguments directly for compatible
reads, including passing the pointer on to another function. A write
through the pointer preserves that value. Reassigning the argument or
using its storage keeps the frame slot. The existing scalar scan makes
this decision. Entry-file debugger probes keep their slots.

| Frozen compiler source | Previous | Revised |
| --- | ---: | ---: |
| IR bytes | 45,335,286 | 43,655,967 |
| Allocas | 147,261 | 138,116 |
| Stores | 146,343 | 137,198 |
| Pointer loads from frame slots | 103,372 | 61,626 |
| Pointer loads from slots in `resolve_locked_github` | 156 | 33 |
| Pointer loads from slots in `fast` | 356 | 142 |

### Uninstrumented Clang and end-to-end timings

[Raw measurements](constraints-emitter.csv) alternate order within
pairs. Pair zero primed separate object caches and is excluded from
medians. Clean builds used a fresh cache per invocation. Every build
reproduced its emitter's reference IR. For execution I ran the two
resulting binaries on `check compiler/src/main.tin` in the same snapshot.

| Median | Pairs | Previous | Revised | Revised faster in |
| --- | ---: | ---: | ---: | ---: |
| Clean release build | 4 | 8,393 ms | 7,922 ms | 2/4 |
| Cached release build | 6 | 1,310 ms | 1,284 ms | 5/6 |
| Clang objects alone | 3 | 6,662 ms | 6,403 ms | 2/3 |
| Resulting compiler check | 10 | 753 ms | 764 ms | 4/10 |

The Clang-only run replayed the driver's `-cc1` commands with four
workers. The CSV sums retired instructions across the ten processes
and takes the largest worker RSS. Other rows report the Tinfold
process's own counters. Times include process startup. Clang retired
212.30 → 211.35 billion instructions (−0.45%). The measured wall-time
differences are noisy. The resulting executables have byte-identical
2,722,460-byte Mach-O `__text` sections. There is no evidence of a
runtime change.

### Where Clang saved work

The instrumented runs below include tracing overhead, so compare
within each row. Counts are billions of retired instructions summed
over all ten modules. Pass counts are subsets of their phases.

| Phase or pass | Previous | Revised |
| --- | ---: | ---: |
| IR front end | 9.400 | 9.107 |
| Optimizer | 138.895 | 138.570 |
| ↳ SROA (scalar replacement of aggregates) | 8.351 | 7.993 |
| ↳ InstCombine | 26.916 | 26.907 |
| Machine code generation | 208.287 | 208.906 |
| ↳ AArch64 instruction selection | 52.925 | 53.003 |

Direct pointer arguments cut IR parsing work by 3.1% and SROA work
by 4.3%. LLVM already promoted those slots before the expensive
instruction-selection phase. Reducing the number of stack operations
in the input therefore has limited leverage on total compile time.

## Specialization and interpreter inlining

Two changes to compiler source, both measured on top of pointer
argument forwarding. Neither changes the language's specialization
rules or the meaning of `@inline`.

* **Specialization (s).** The batch worker passed its arena-backed
  diagnostics buffer directly to an optional mutable reference parameter.
  Tracing `check/unify.refine` showed that the concrete backing of
  argument 9 (zero-based) created a second `compile_for` and
  `compile_with_traits`. Four import helpers were duplicated as well.
  A batch request always has a buffer, so `check_request` accepts a
  required reference and passes it to the common compiler entry point.
  The worker still owns the per-request arena.
* **Inlining (i).** Clang's original `-O2 -Rpass=inline` remarks showed
  192 expansions of the interpreter load and 127 of the store. Nested
  single-word operations expanded 963 times across the ten modules.
  Keep both entry points and the crossing path inline. Decode the
  buffer and word index once, then use shifts and a single width mask
  to combine or split the bytes. The aligned eight-byte case goes
  straight to the selected word.

I discarded an earlier experiment that erased backing information
from optional and struct arguments in the checker. A nested generic
can observe it through `meta.type_info[T]().has_drop`. The
[regression case](../evals/mainline/storage/borrowed_backing_arguments.tin)
covers both heap and arena storage. All results below use the
unchanged checker.

| Variant | Named bodies¹ | IR bytes | Mach-O code bytes |
| --- | ---: | ---: | ---: |
| Baseline (b) | 6,942 | 43,676,955 | 2,720,080 |
| Specialization (s) | 6,937 | 43,487,954 | 2,698,388 |
| Inlining (i) | 6,940 | 43,679,218 | 2,679,396 |
| Both (si) | 6,935 | 43,494,109 | 2,658,276 |

¹ Tinfold function definitions with debug subprograms, excluding
`available_externally` copies. Specialization removed six bodies and
added one helper. The inline rewrite removed two helpers. Code bytes measure the
`__TEXT,__text` section.

### Is inlining needed for cross-word access?

Yes. A trial moving the cross-word operations to shared functions
cut code size but slowed the case that actually used them. This
test calls the interpreter's memory operations from a release binary
with multiple sites so Clang cannot inline the shared functions
back into their sole caller. Each trial stores and loads ten million
eight-byte values in a 16-word ring, reading seven positions ahead.
Offsets 1 and 7 put every access across a word boundary. All runs
returned 4,999,995,000,017.

| Byte offset | Original | Shared fallback (discarded) | Original rerun | Fully inline rewrite |
| --- | ---: | ---: | ---: | ---: |
| 0 | 14.16 ms | 15.81 ms | 15.01 ms | 14.73 ms |
| 1 | 31.68 ms | 41.45 ms | 32.08 ms | 22.14 ms |
| 7 | 32.38 ms | 42.00 ms | 31.63 ms | 21.85 ms |

Medians of 12 alternating pairs per offset in each experiment.
[Raw access measurements](constraints-access.csv) use b for the
original and i for the candidate in each trial. At offset 1 the
fully inline version retired 743 million instructions versus 1,074
million originally. These are direct access costs. Whole-program
execution also includes the interpreter loop and compilation.

### Four-way self-build and execution comparison

[Raw measurements](constraints-specialization.csv) use a balanced
rotation of b/s/si/i, s/i/b/si, i/si/s/b, si/b/i/s. Each release
compiler built its own matching source with four jobs on macOS arm64.
Clean runs used a fresh object cache. Warm runs reused each variant's
own cache. Each compiler also checked the same unchanged baseline
source and ran the same interpreted program. The latter adds the loop
index to one of eight array elements for three million iterations and
prints element 3 (562499625004). The Clang replay uses ten modules,
four workers and the same `-cc1` method as the pointer experiment.

| Median | Runs each | Baseline | Specialization | Inline rewrite | Both |
| --- | ---: | ---: | ---: | ---: | ---: |
| Clean build | 4 | 8,301.35 ms | 8,114.96 ms | 8,445.38 ms | 8,611.89 ms |
| Cached build | 4 | 1,329.89 ms | 1,300.49 ms | 1,367.61 ms | 1,312.35 ms |
| Check compiler | 8 | 749.97 ms | 745.49 ms | 741.52 ms | 750.10 ms |
| Interpreter | 12 | 63.58 ms | 61.67 ms | 62.78 ms | 62.51 ms |
| Clang objects | 2 | 6,089.98 ms | 5,444.94 ms | 5,422.19 ms | 5,540.06 ms |

| Retired instructions (billions) | Baseline | Specialization | Inline rewrite | Both |
| --- | ---: | ---: | ---: | ---: |
| Clean build, Tinfold only | 17.859 | 17.273 | 17.872 | 17.256 |
| Cached build, Tinfold only | 17.747 | 17.136 | 17.741 | 17.139 |
| Check compiler | 11.496 | 11.574 | 11.494 | 11.578 |
| Interpreter | 1.467 | 1.469 | 1.468 | 1.469 |
| Clang objects, all workers | 211.706 | 209.911 | 207.288 | 205.885 |

Together the changes reduced Clang's retired instructions by 2.75%
and its largest worker's median peak RSS from 223.8 to 194.5 MiB.
The two Clang runs per variant are a small sample. The observed 9.0%
wall-time reduction for object compilation is less reliable than the
instruction counts. The Tinfold process itself retired 3.38% fewer
instructions on a clean build. These deltas do not add because the
phases have different costs and degrees of parallelism.

The combined clean build won only one round of four. Its median was
3.74% slower, with individual clean builds across the experiment
ranging from 6.69 to 10.79 seconds. There is no demonstrated clean
build speedup. Compiler check time was essentially unchanged.
The fully inline version saves 61,804 bytes of native code in
combination with specialization, a 2.27% reduction.

Every clean and cached build reproduced the reference IR for its
variant. Replaying twelve batch requests through each of the baseline
and combined compilers gave identical status and diagnostic bytes.
The byte-access test compared loads with bytewise reconstruction for
widths 1 through 8 at each offset, and checked that stores preserved
neighboring bytes in debug and release builds.
