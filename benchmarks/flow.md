# Flow benchmarks

The baseline is a local snapshot of the Flow compiler and library immediately before adding cross-module indexes, captured residual seeks and the tree optimizations. Both builds used the same example files. These numbers describe the combined changes on one arm64 Mac. They include data loading, maintenance, queries, printing, process startup and cleanup.

| Example | Median elapsed (ms) | Speedup | CPU (ms) | Peak RSS (MiB) | Heap allocations | Cumulative heap bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Order book](../examples/flow/order_book.tin) | 885.21 → 64.10 | 13.81× | 866.30 → 61.50 | 14.20 → 8.94 | 43 → 30 | 22,894,848 → 11,844,008 |
| [Reachability](../examples/flow/reachability.tin) | 672.83 → 541.62 | 1.24× | 621.14 → 463.06 | 3.00 → 2.70 | 61 → 76 | 1,901,760 → 1,563,688 |
| [Sales](../examples/flow/sales.tin) | 684.20 → 31.13 | 21.98× | 651.99 → 29.12 | 5.83 → 5.62 | 60 → 58 | 6,424,896 → 6,077,600 |

## What changed

- **Order book.** Each of 2,000 queries selects one instrument and a 20-tick price window from 20,000 asks. Both price bounds and the symbol come from the caller. The planner seeks both ends before evaluating the round-lot filter. The result was 6,459,000 shares.
- **Reachability.** The program toggles bridges between directed rings 300 times and counts 30,000 retractions. Tree lookups reuse the position found during descent, and writes update nodes in place. Smaller starting pools required more growth events here, while reducing total bytes and peak RSS. The updated CPU profile still shows substantial time in seeks and deletion.
- **Sales.** The program loads 10,000 receipts and reassigns 100 of 400 stores. Rank lookup and cursor creation together accounted for about 88% of baseline CPU samples. The compiler now indexes the imported Sale row by store. The aggregate checksum was 100,641,250 cents.
- **All examples.** When the committed primary is empty, the working tree supplies the entire delta. Publication copies reserved pools. A nonrecursive secondary index can serve both snapshots until the next effective edit. Bulk reservation avoids rounding large batches up to the next power of two.

## Reproduction

Run from the repository root after self-hosting. For a comparison, point the baseline argument at a compiler in a separate checkout with its corresponding library.

```sh
python3 benchmarks/flow.py --runs 7
python3 benchmarks/flow.py --baseline /path/to/old/build/release2/tinfold --runs 7
```

[The runner](flow.py) builds release binaries, checks each output, warms each executable once, then alternates run order. It reports medians over seven uninstrumented runs per variant. CPU time is user plus system time. Peak RSS is the operating system's high-water mark for each child. Separate runs with memory and CPU profiling record cumulative heap traffic and sampled functions in `build/benchmarks/flow/{baseline,current}/*.log`. All profiled heap allocations had matching frees. Short profiles have few samples, so use the timings for speed comparisons. System load varied during the session.

## Reachability follow-up

This comparison starts from the **updated** compiler and library in the earlier table. Both sides were rebuilt and measured together on the same arm64 Mac. The absolute baseline changed with system load. Compare the two columns within each row. All nine timed runs per build and workload passed their output checks.

| Workload | Elapsed ms, before → after | Speedup | CPU ms | Peak RSS MiB | Heap allocations | Cumulative heap bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Reachability](../examples/flow/reachability.tin) | 390.01 → 147.80 | 2.64× | 382.86 → 145.46 | 2.70 → 2.58 | 76 → 48 | 1,563,688 → 888,680 |
| [Adjacency probes](flow/probes.tin) | 364.39 → 255.15 | 1.43× | 356.58 → 248.37 | 2.73 → 2.59 | 53 → 42 | 1,277,520 → 912,016 |
| [Tree deletion](flow/deletion.tin) | 671.78 → 484.65 | 1.39× | 631.10 → 453.93 | 2.25 → 2.22 | 20 → 16 | 624,352 → 642,736 |

The graph lost exactly 30,000 reachable pairs over 300 bridge cycles. The probe workload changes 256 start vertices in each of 512 batches, with one hit per 64 keys. It includes staging and maintenance. The deletion workload copies a prebuilt 4,096-row tree 250 times and deletes every row in ascending, descending or permuted order.

- **Seeks.** Each rule probe descends once, reads adjacent leaf entries and stops at the first prefix mismatch. The original reachability CPU profile attributed 18.6% of self samples to seek and 14.2% to rank lookup. The new profile attributed 3.2% to seek and 2.7% to probe, with no separate rank lookup samples. Inlining changes attribution, so the table uses uninstrumented process timings.
- **Deletion.** On the ordinary path each ancestor loses one count and its separator changes only if the subtree minimum was deleted. Underflow still triggers repair. Dense commits copy the reserved tree pools instead of replaying edits. The erase function’s share of reachability CPU samples fell from 10.8% to 5.9%.
- **Allocation.** DRed reuses one queue across deletion and insertion and reserves known batches together. The [steady-state eval](../evals/extras/flow/flow_dred_steady.tin) checks that another 40 bridge cycles after ten warmup cycles make no heap allocations. First copies of multi-node pools reserve one extra slot per eight initialized nodes, rounded up. This costs about 2.9% more cumulative bytes in the deletion-only workload.

To repeat this comparison, point the baseline at the previous Flow build and its matching library.

```sh
python3 benchmarks/flow.py --baseline /path/to/previous/build/release2/tinfold \
    --runs 9 --case reachability --case probes --case deletion
```

## Dense graphs with mixed updates

The baseline is the local compiler and library after the reachability follow-up above. The same arm64 Mac ran five alternating release trials per workload and build after warmup. Every timed run includes initial loading, all updates, result verification and cleanup. The machine was under heavy, variable load, so **process CPU time** is the more useful comparison. Elapsed time includes scheduling delays.

| Workload | Median CPU ms | CPU speedup | Median elapsed ms | Peak RSS MiB | Heap allocations | Cumulative heap bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Cyclic clusters](flow/dense.tin) | 6,080.88 → 48.15 | 126.3× | 15,706.97 → 91.20 | 10.12 → 6.47 | 65 → 33 | 13,758,144 → 5,644,584 |
| [Layered DAG](flow/dag.tin) | 5,157.43 → 29.35 | 175.7× | 12,428.64 → 51.57 | 10.08 → 5.72 | 73 → 31 | 17,522,088 → 4,728,456 |
| [Sparse control](../examples/flow/reachability.tin) | 223.24 → 207.13 | 1.08× | 303.56 → 276.69 | 2.59 → 2.59 | 48 → 48 | 888,680 → 888,680 |

- **Cyclic clusters.** 512 vertices and 6,152 directed edges form 16 strongly connected clusters. Each of 16 mixed batches retracts and adds 24 edges, rotating eight bridges and changing 16 redundant edges. Each snapshot has 24,576 paths. Each batch adds 8,192 pairs and removes 8,192.
- **Layered DAG.** 256 vertices and 2,880 edges form 16 layers. Each of 15 batches moves 16 edges to new destinations. Snapshots have 23,040 paths. Beyond initial loading the run adds 1,920 pairs and removes 1,920 despite many alternative paths.
- **Sparse control.** At the time of this comparison the original 200-vertex bridge workload stayed on DRed. Its allocation count and bytes are identical. The small timing difference is within the variability expected under this load.

Both dense workloads check primary order, cardinality, membership, and every signed delta against independent formulas for their graph families. The [breadth-first search eval](../evals/extras/flow/flow_dense_mixed.tin) separately checks a graph with changing cycles and a downstream relation.

In the baseline profiles, membership checks, insertion and position lookup (`contains_by`, `insert_by`, `locate`) together accounted for 55.2% of CPU self samples on the cyclic workload and 44.1% on the DAG. Many witnesses reached the same pair. The [dense strategy](../docs/FLOW.md#dense-reachability) combines whole rows of reachability bits, builds the primary and reverse B+ trees in order, and merges old and new rows for exact deltas. Updated CPU profiles were short (38 and 19 CPU samples), so precise attribution among the remaining functions is uncertain.

This specialization **recomputes** the closure on eligible changed batches. Its cost depends on the vertex ID span even for small edits. The thresholds bound scratch space and exclude sparse IDs. These results measure the specific graph families above, with no claim of equivalent gains on arbitrary graphs, rule shapes or update distributions.

```sh
python3 benchmarks/flow.py --baseline /path/to/previous/build/release2/tinfold \
    --runs 5 --case dense --case dag --case reachability
```

## Sparse recursive reachability

These measurements compare the standard library at `f96bb145` with the sparse optimizations. Both release compilers were copies of the same binary, each using its own library. The two new workloads also ran against the baseline. The figures below are medians of 12 measured runs per build after warmup, rotating run order on an arm64 Mac. Each timed run includes loading, updates, verification and cleanup. Profiles were collected separately. CPU time is the better comparison under variable machine load.

| Workload | CPU ms | CPU speedup | Elapsed ms | Peak RSS MiB | Heap allocations | Cumulative heap bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Bridge toggles](../examples/flow/reachability.tin) | 149.66 → 56.96 | 2.63× | 151.46 → 58.55 | 2.58 → 2.66 | 48 → 34 | 888,680 → 838,512 |
| [Sparse mixed batches](flow/sparse.tin) | 615.79 → 31.27 | 19.69× | 680.92 → 33.11 | 9.00 → 5.83 | 72 → 31 | 14,723,656 → 4,817,336 |

The bridge benchmark toggles 300 single edges between ten-node rings. Each edit changes 100 reachable pairs. The runtime uses the reverse index to find predecessors and checks the outgoing edges to prove that no other route crosses the cut. It can then emit a sorted product without overdeleting or rederiving paths. The [steady-state test](../evals/extras/flow/flow_dred_steady.tin) checks for zero further heap allocations after warmup. Total heap traffic fell 5.6%, while peak RSS increased by about 80 KiB.

The mixed workload has 1,024 vertices with widely spaced IDs, 1,120 edges and 24,576 paths. Each of 16 batches redirects eight bridges and replaces eight redundant chords. Each batch adds 2,048 paths and retracts 2,048. The benchmark verifies all signed deltas and the initial and final snapshots. Six B+ tree operations (`locate`, `put`, `insert_by`, `contains_by`, `erase`, `remove_by`) accounted for 58% of baseline self CPU samples. [Coordinate compression](../lib/extras/flow/closure_sparse.tin) lets this graph use word-packed closure and sorted bulk loading. Skipping empty 64 × 64 blocks when building the reverse index reduced median CPU from 41.83 ms for compression alone to 31.27 ms with the same 5.83 MiB RSS. The optimized CPU profile was only 20 samples long, so per-function percentages are imprecise.

### Controls and limits

The [selection rules](../docs/FLOW.md#sparse-reachability) bound scratch space and retain DRed when a cut cannot be proved or a batch is unsuitable for recomputation. The [isolated-edge control](flow/isolated.tin) redirects 12 of 750 independent edges in each of 40 batches. The graph has no indirect paths. An early version recomputed the whole matrix on each batch. The final version keeps those updates incremental, with one extra 16 KiB allocation for the initial endpoint check.

| Control | 12-run CPU ms | 30-run follow-up CPU ms | Follow-up peak RSS MiB | Heap allocations |
| --- | ---: | ---: | ---: | ---: |
| Isolated edges | 5.87 → 6.03 | 5.63 → 5.93 | 2.31 → 2.36 | 39 → 40 |
| Dense clusters | 31.70 → 31.09 | 29.93 → 28.63 | 6.44 → 6.45 | 33 → 33 |
| Layered DAG | 18.45 → 21.18 | 17.49 → 18.31 | 5.73 → 5.73 | 31 → 31 |

The follow-up alternated the two builds for 30 trials per control. The DAG and isolated cases were slightly slower in both comparisons. The sparse speedups depend on graph structure and batch size. Every profiled run had balanced heap allocation and free counts and bytes.

To rerun with a baseline compiler built in a checkout at `f96bb145` and a current compiler in this checkout, use

```sh
python3 benchmarks/flow.py --baseline /path/to/baseline/build/release2/tinfold \
    --runs 12 --case reachability --case sparse --case isolated --case dense --case dag
```

## Forward DAG and isolated-edge follow-up

The earlier isolated-edge allocation and DAG slowdown motivated two changes. The [forward traversal](../lib/extras/flow/closure_bits.tin) visits a row after its successors whenever all edges point to higher IDs. In the layered DAG it unions 2,880 direct successor rows per batch. Ascending Warshall previously triggered 23,040 unions as it discovered longer paths. Self-loops and backward edges still use Warshall.

For isolated edges, [checking the source index](../lib/extras/flow/closure_sparse.tin) before sorting endpoints saved one 16 KiB allocation. With no possible two-edge paths and an empty prior closure, the sorted edges are the entire initial result. Loading them directly also avoids building the recursive frontier and inserting individual paths. Cumulative heap traffic fell from 521,584 to 412,784 bytes across the benchmark, including subsequent updates.

For a focused check, 60 trials rotated the release builds on the same arm64 Mac. All used the compiler from `bc55e80a`. The DAG comparison also used the Flow library from `f96bb145` to check whether the earlier regression was recovered.

| Workload | Median CPU before → after (ms) | Faster trials | Heap allocations |
| --- | ---: | ---: | ---: |
| Layered DAG | 16.81 → 15.47 | 59/60 | 31 → 31 |
| Isolated edges | 5.62 → 4.35 | 59/60 | 40 → 34 |

The earlier Flow library took 16.44 ms on the DAG. The new version was faster in 53 of the 60 comparisons against that version.
