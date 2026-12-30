# HTTP benchmark results (darwin-arm64, event loop)

- **Machine:** Apple M5 (4 fast and 6 slow cores), Darwin 27.3.0 (arm64)
- **Commit:** `2f25bb12` with the change that moves `std/http` onto the event loop
- **Mode:** full (warmup 300 ms, 3 × 700 ms per row, 64 clients)
- **Memory metric:** `phys_footprint` (with RSS in parentheses)

## New connections (reset close)

| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Err / Unfin | Best / Worst | Server CPU (main) | Tool CPU | CPU/conn | Peak mem (RSS) | Reference |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 26,166/s | 24,807–30,066 | 2.12 ms | 3.62 ms | 74.57 ms | 0 / 63 | 288 / 284 | 0.63 (0.22) | 1.55 | 24.6 µs | 1.70 MiB (2.16 MiB) | 26,113/s, 15.2 µs |
| 2 | 25,983/s | 23,666–28,354 | 2.21 ms | 3.10 ms | 15.68 ms | 0 / 64 | 286 / 282 | 0.78 (0.25) | 1.68 | 29.8 µs | 2.16 MiB (2.61 MiB) | 26,024/s, 17.2 µs |
| 4 | 26,771/s | 26,014–29,176 | 2.15 ms | 4.34 ms | 72.26 ms | 2 / 64 | 296 / 290 | 0.91 (0.26) | 1.55 | 34.1 µs | 3.16 MiB (3.56 MiB) | 26,341/s, 19.8 µs |
| 8 | 26,363/s | 26,224–28,741 | 2.15 ms | 3.57 ms | 72.20 ms | 0 / 63 | 291 / 286 | 0.98 (0.27) | 1.56 | 36.7 µs | 5.05 MiB (5.36 MiB) | 25,917/s, 21.2 µs |

## Idle memory (after warm-up)

| Threads | Tinfold `phys_footprint` | Tinfold RSS | Reference `phys_footprint` | Reference RSS |
| --- | --- | --- | --- | --- |
| 1 | 1.70 MiB | 2.16 MiB | 2.09 MiB | 2.41 MiB |
| 2 | 2.16 MiB | 2.61 MiB | 2.14 MiB | 2.47 MiB |
| 4 | 3.16 MiB | 3.56 MiB | 2.19 MiB | 2.50 MiB |
| 8 | 5.05 MiB | 5.36 MiB | 2.28 MiB | 2.59 MiB |

Estimated Tinfold cost per thread (1 → 8): **489.2 KiB/thread**.

## Kept connections (64 clients)

| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Err / Unfin | Best / Worst (0-ans) | Server CPU (main) | Tool CPU | CPU/req | Peak mem (RSS) | Reference |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 96,347/s | 77,331–98,600 | 593 µs | 1.34 ms | 2.54 ms | 0 / 64 | 1059 / 1050 (0) | 0.88 (0.00) | 2.05 | 9.0 µs | 1.69 MiB (2.16 MiB) | 30,689/s, 63 zero |
| 2 | 78,249/s | 75,651–82,597 | 642 µs | 3.58 ms | 9.68 ms | 0 / 64 | 869 / 836 (0) | 0.72 (0.00) | 1.03 | 9.2 µs | 2.17 MiB (2.61 MiB) | 39,611/s, 62 zero |
| 4 | 104,140/s | 103,034–106,476 | 577 µs | 1.33 ms | 2.76 ms | 0 / 64 | 1153 / 1127 (0) | 1.53 (0.00) | 2.15 | 14.7 µs | 3.14 MiB (3.55 MiB) | 72,073/s, 60 zero |
| 8 | 100,927/s | 92,853–101,284 | 594 µs | 1.64 ms | 8.37 ms | 0 / 64 | 1134 / 1026 (0) | 1.53 (0.00) | 2.07 | 15.3 µs | 5.08 MiB (5.41 MiB) | 83,254/s, 56 zero |

## Load tool scaling (4 threads, new connections)

- **1 tool(s) (1 × 64 clients):** 25,341/s (spread 24,641–25,843)
- **2 tool(s) (2 × 32 clients):** 25,581/s (spread 25,270–28,461)
- Two overlapping tools did not exceed one tool by more than 5% (both share this machine).

## Normal vs reset closing (4 threads, 5,120 connections)

| Server | Closing | Connections/s | p50 | p99 | p99.9 | Err / Unfin | Best / Worst | CPU/conn | Peak mem (RSS) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Tinfold | normal | 24,831/s | 2.49 ms | 5.43 ms | 5.51 ms | 0 / 0 | 80 / 80 | 34.6 µs | 3.13 MiB (3.53 MiB) |
| Tinfold | reset | 26,821/s | 2.23 ms | 6.48 ms | 6.58 ms | 0 / 0 | 80 / 80 | 33.3 µs | 3.16 MiB (3.56 MiB) |
| Reference | normal | 25,533/s | 2.47 ms | 3.25 ms | 3.62 ms | 0 / 0 | 80 / 80 | 21.2 µs | 2.19 MiB (2.50 MiB) |
| Reference | reset | 25,848/s | 2.38 ms | 3.24 ms | 3.52 ms | 0 / 0 | 80 / 80 | 20.0 µs | 2.19 MiB (2.50 MiB) |

## Idle clients (4 threads, 64 fast + 1,000 idle)

- **Baseline (64 fast alone):** 26,063/s, p50 2.27 ms, p99 5.51 ms, errors 0
- **Idle accepted initially:** 1000 / 1000; **answered at end without reconnecting:** 1000 / 1000
- **Fast clients alongside idle:** 21,026/s (spread 20,353–23,693), p50 2.75 ms, p99 4.46 ms, p99.9 8.99 ms, errors 0, unfinished 63, best/worst 233/227 (0 zero), CPU/ans 32.7 µs, peak mem 3.22 MiB (3.61 MiB)
- **Memory delta with idle:** 3.16 MiB → 3.22 MiB (66 B per accepted idle conn)
- **Pass:** FAIL

## Slow readers (4 threads, 64 fast + 100 slow reading `/big`)

- **Baseline (64 fast alone):** 25,679/s, p50 2.28 ms, p99 4.71 ms, errors 0
- **Slow readers connected / sent:** 100 / 100 (of 100); **buffered data:** 100; **confirmed unsent bytes at end:** 99
- **Fast clients alongside slow readers:** 23,193/s (spread 20,761–27,117), p50 2.28 ms, p99 4.23 ms, p99.9 88.66 ms, errors 2, unfinished 64, best/worst 256/252 (0 zero), CPU/ans 33.7 µs, peak mem 106.92 MiB (107.19 MiB)
- **Pass:** FAIL

## Memory and leaks (Tinfold, 4 threads)

- **Start (after warm-up):** `phys_footprint` 3.11 MiB, RSS 3.52 MiB, threads 5, sockets 1

| Round | Mixed conns | Good answers | Errors | `phys_footprint` | RSS | Threads | Sockets |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 200,000 | 170,003 | 0 | 3.17 MiB | 4.47 MiB | 5 | 1 |
| 2 | 200,000 | 170,003 | 0 | 3.17 MiB | 4.55 MiB | 5 | 1 |
| 3 | 200,000 | 170,003 | 0 | 3.17 MiB | 4.62 MiB | 5 | 1 |
| 4 | 200,000 | 170,003 | 0 | 3.17 MiB | 4.62 MiB | 5 | 1 |
| 5 | 200,000 | 170,003 | 0 | 3.17 MiB | 4.62 MiB | 5 | 1 |

- **Growth (round 2 → 5):** +0.0 KiB (PASS)
- **Threads and sockets returned to start:** PASS
- **Allocations (`--mem-hooks`, steady state):** armed=True, heap=0, arena=0 (PASS)
- **Shutdown balance (`--mem-profile=summary`):** heap alloc/free 101/101 (2266662414/2266662414 B), arena create/destroy 366/366 (PASS)
- **System `leaks`:** Process 40806: 0 leaks for 0 total leaked bytes. (PASS)
