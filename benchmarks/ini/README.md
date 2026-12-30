# Nested dynamic maps, INI and formatting

Run `benchmarks/ini/run.sh build/release2/tinfold` from the repository root
with a compiler built from this worktree. The script builds release binaries,
creates deterministic inputs under `build/ini-bench`, checks answers and
runs one warm-up and ten measured processes per language per task in
shuffled order (seed 21). To repeat just the maps after building, run
`(cd build/ini-bench && python3 ../../benchmarks/ini/measure.py)`.

[Full macOS arm64 run](results-macos-arm64.txt) with Tinfold based on
5db29a21 plus this worktree, Rust 1.99.0, Odin dev-2026-12:709b1cf51 and
Zig 0.17.1. Each row gives the command, checksum, CPU ms, peak resident
MiB, then wall µs for the timed loop (build and lookup separately for maps).
Each measurement is the median followed by [min,max]. CPU is user plus
system from wait4 and includes startup, I/O and destruction. RSS includes
the allocator, code and runtime. Timings varied substantially on this host.

## Map of maps of borrowed dynamic values

| Language | CPU ms | Peak MiB | Build ms | Lookup ms | Stripped bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Zig | 26.93 | 12.45 | 0.81 | 24.78 | 353488 |
| Tinfold heap | 29.44 | 12.77 | 1.21 | 26.84 | 153192 |
| Tinfold arena | 30.52 | 9.98 | 1.06 | 27.88 | 153216 |
| Rust | 86.44 | 12.49 | 1.28 | 83.75 | 360080 |
| Odin | 90.68 | 14.70 | 2.38 | 87.07 | 249680 |

The [separate before/after run](maps-before-after.txt) interleaved the
saved original heap binary with both optimized builds and all peers.
Compare medians within each run because host load varied. CPU dropped
from 65.63 ms to 45.39 ms on heap and 43.82 ms in an arena. Both runs
put the arena about 14% behind Zig on CPU and 20% below it on peak RSS.
The ordering of the two Tinfold variants varied. Their main difference
was resident memory. The benchmark uses a 1 MiB initial arena for all
tables and frees them together. The script also builds the same source
with only that allocation scope changed to heap.

All four reserve 1,024 outer entries and 128 entries per inner map.
They slice the same eight-byte keys from one buffer and share three
payloads (17, true and "abc"). Tinfold and Odin use any, Rust uses
&dyn Any and Zig uses an erased pointer plus a unique address per type.
Each makes 4,194,304 nested queries with outer hits and about 1/129
inner misses, then downcasts hits and sums them. All returned 29,138,038.
These results include each standard map's default hashing and allocation
strategy. They do not isolate the cost of type erasure or measure owning
a distinct object per entry. Jai was unavailable.

## Stage comparisons

| Work | Tinfold CPU ms | Rust CPU ms | Tinfold MiB | Rust MiB |
| --- | ---: | ---: | ---: | ---: |
| 500k pairs of f32 and f64 vs ryu | 30.97 | 32.82 | 1.56 | 1.73 |
| 500k records vs derived Debug | 42.63 | 52.77 | 1.56 | 1.73 |
| 50k typed decodes vs rust-ini plus conversion | 12.07 | 72.43 | 1.58 | 1.92 |
| 50k typed decodes vs Serde with basic-toml | 11.95 | 95.38 | 1.58 | 1.93 |
| 5k file loads vs rust-ini | 50.17 | 65.81 | 1.59 | 1.94 |
| 10 indexes of 100k keys vs borrowed HashMap | 43.86 | 64.43 | 11.73 | 13.88 |

The Rust index is a matching scanner for these valid inputs. It grows maps
on demand. Tinfold estimates capacity from section lines. The typed Rust
readers own strings and support broader syntax. The Serde example uses
the TOML-compatible subset only. Debug checks normalized lengths, and
the float timing loop counts signs. Separately, verify.py compares decimal
values and signs for 100,000 xorshift inputs (seed 0x9e3779b97f4a7c15)
and 7,634 edge inputs at each width. This is sampled coverage.
Stripped combined binaries were 219568 bytes for Tinfold and 599440 for Rust.

## Profiling

Build either Tinfold driver with `--release --mem-profile=summary --cpu-profile=summary`
and run from the generated input directory. For 25 indexes of 100k keys
the initial profile attributed 95 of 140 CPU samples to grow_entries.
Reserving section capacity cut cumulative heap calls from 22,579 to
5,104 and requested heap bytes from 452,943,920 to 217,526,320.
The original peak RSS was 22.97 MiB. One million in-memory typed decodes
used three heap allocations total including setup. The original nested
map run allocated and freed 2,054 heap blocks totaling 8,857,656 bytes.
The arena version allocated and freed 13 heap blocks totaling 9,445,432
bytes, serving 2,051 arena requests. Reserved capacity can exceed RSS.

Inspection of the arm64 lookup loop showed eight individual byte tests
for equal eight-byte keys. String Eq now uses byte-slice equality, which
compares whole words beginning at eight bytes. The short hash path loads
the first word directly on arm64 after slicing to eight bytes. Borrowed
and copying lookups share the same group probe and return the matching
entry's value directly, avoiding a second index check on a borrowed hit.

These counters are cumulative. Peak live allocator bytes across languages
and a runtime reflection comparison remain unmeasured.

### Review follow-up on macOS arm64

After excluding blank lines and comments from section capacity, ten paired
runs of the 100,000-key index workload (10 iterations) had median CPU time
of 56.86 ms for Tinfold and 75.79 ms for Rust. Median peak RSS was 11.73
and 23.46 MiB respectively. The bounded typed file workload (5,000 reads)
took 40.49 and 51.44 ms with 1.59 and 1.94 MiB peak RSS. Checksums matched.

A single independent `/usr/bin/time -l` run per nested-map binary reported
peak physical footprint in bytes of 10,043,752 (Tinfold arena), 12,927,312
(Tinfold heap), 12,550,480 (Rust), 14,893,416 (Odin) and 12,550,480 (Zig).
These measurements include the process and allocator. Linux x86-64 timings
and cross-language allocation counts remain unmeasured.

After separating bounded byte errors from text errors, the same 5,000-file
arm64 workload gave checksum 40,465,000 for both implementations. Median CPU
was 40.70 ms for Tinfold and 51.15 ms for Rust, with peak RSS of 1.58 and
1.94 MiB. One physical footprint check gave 1,163,600 and 1,294,672 bytes.
Stripped binaries were 219,584 and 599,440 bytes respectively.
