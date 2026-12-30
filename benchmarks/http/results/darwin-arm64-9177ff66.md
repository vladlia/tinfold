# HTTP benchmark results (darwin-arm64-9177ff66)

- **Machine:** Apple M5 (4 fast and 6 slow cores), Darwin 27.3.0 (arm64)
- **Commit:** `9177ff66`
- **Mode:** full (warmup 300 ms, 3 × 700 ms per row, 64 clients)
- **Memory metric:** `phys_footprint` (with RSS in parentheses)

## New connections (reset close)

| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Errors | Best / Worst client | Server CPU (main) | CPU/conn | Peak mem (RSS) | Reference |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 38,023/s | 37,153–41,159 | 1.52 ms | 1.98 ms | 56.78 ms | 0 | 417 / 415 | 0.52 (0.19) cores | 13.6 µs | 1.25 MiB (1.61 MiB) | 35,933/s, 9.7 µs |
| 2 | 31,966/s | 24,956–33,604 | 1.90 ms | 4.14 ms | 67.66 ms | 0 | 354 / 341 | 0.60 (0.17) cores | 22.3 µs | 1.31 MiB (1.67 MiB) | 34,537/s, 10.5 µs |
| 4 | 35,409/s | 35,209–38,029 | 1.65 ms | 2.20 ms | 7.06 ms | 0 | 388 / 386 | 1.13 (0.29) cores | 31.1 µs | 1.44 MiB (1.80 MiB) | 32,859/s, 14.0 µs |
| 8 | 35,339/s | 34,353–39,759 | 1.60 ms | 2.06 ms | 5.66 ms | 0 | 387 / 385 | 1.11 (0.29) cores | 31.3 µs | 1.72 MiB (2.06 MiB) | 36,297/s, 16.2 µs |

## Idle memory (after warm-up)

| Threads | Tinfold `phys_footprint` | Tinfold RSS | Reference `phys_footprint` | Reference RSS |
| --- | --- | --- | --- | --- |
| 1 | 1.25 MiB | 1.61 MiB | 2.09 MiB | 2.41 MiB |
| 2 | 1.31 MiB | 1.67 MiB | 2.16 MiB | 2.47 MiB |
| 4 | 1.44 MiB | 1.80 MiB | 2.20 MiB | 2.52 MiB |
| 8 | 1.72 MiB | 2.06 MiB | 2.30 MiB | 2.61 MiB |

Estimated Tinfold cost per thread (1 → 8): **68.6 KiB/thread**.

## Kept connections (64 clients)

| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Errors | Best / Worst (0-ans) | Server CPU (main) | CPU/req | Reference |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 52,944/s | 50,811–56,216 | 17 µs | 34 µs | 77 µs | 0 | 37061 / 0 (63) | 0.36 (0.00) cores | 6.7 µs | 62,616/s, 63 zero |
| 2 | 90,777/s | 90,127–92,051 | 21 µs | 45 µs | 78 µs | 0 | 31779 / 0 (62) | 0.74 (0.00) cores | 8.1 µs | 100,379/s, 62 zero |
| 4 | 102,400/s | 71,150–114,104 | 31 µs | 96 µs | 515 µs | 0 | 18609 / 0 (60) | 1.34 (0.00) cores | 13.5 µs | 95,481/s, 60 zero |
| 8 | 100,957/s | 100,709–101,254 | 77 µs | 147 µs | 203 µs | 0 | 8852 / 0 (56) | 2.63 (0.00) cores | 26.0 µs | 117,476/s, 56 zero |

## Load tool scaling (4 threads, new connections)

- **1 load tool (64 clients):** 33,723/s (spread 32,896–34,447)
- **2 overlapping load tools (2 × 32 clients):** 33,081/s (spread 28,761–36,123)
- Two overlapping tools did not exceed one tool (both share this machine).

## Normal vs reset closing (4 threads, 5,120 connections)

| Server | Closing | Connections/s | p50 | p99 | Errors | CPU/conn |
| --- | --- | --- | --- | --- | --- | --- |
| Tinfold | normal | 33,127/s | 1.90 ms | 2.18 ms | 0 | 33.7 µs |
| Tinfold | reset | 35,352/s | 1.74 ms | 2.20 ms | 0 | 33.7 µs |
| Reference | normal | 24,719/s | 1.92 ms | 53.41 ms | 0 | 17.3 µs |
| Reference | reset | 36,089/s | 1.75 ms | 2.21 ms | 5 | 15.3 µs |

## Idle clients (4 threads, 64 fast + 1,000 idle)

- **Baseline (64 fast alone):** 31,704/s, p50 1.85 ms, errors 0
- **Idle accepted initially:** 4 / 1000; **answered at end without reconnecting:** 4 / 1000
- **Fast clients alongside idle:** 0/s, answers 0, errors 0, unfinished 64, zero-answer clients 64
- **Memory delta with idle:** 1.44 MiB → 1.44 MiB (0 B per accepted idle conn)
- **Pass:** FAIL (expected for thread-per-connection std/http)

## Slow readers (4 threads, 64 fast + 100 slow reading `/big`)

- **Baseline (64 fast alone):** 32,181/s, p50 1.94 ms, errors 3
- **Slow readers connected:** 100 / 100; **buffered data:** 4; **confirmed unsent bytes at end:** 4
- **Fast clients alongside slow readers:** 0/s, answers 0, errors 0, unfinished 64, zero-answer clients 64
- **Pass:** FAIL (expected for thread-per-connection std/http)

## Memory and leaks (Tinfold, 4 threads)

- **Start (after warm-up):** `phys_footprint` 1.44 MiB, RSS 1.80 MiB, threads 5, sockets 1

| Round | Mixed conns | Good answers | `phys_footprint` | RSS | Threads | Sockets |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 200,000 | 170,003 | 1.44 MiB | 1.80 MiB | 5 | 1 |
| 2 | 200,000 | 170,003 | 1.44 MiB | 1.80 MiB | 5 | 1 |
| 3 | 200,000 | 170,003 | 1.44 MiB | 1.80 MiB | 5 | 1 |
| 4 | 200,000 | 170,003 | 1.44 MiB | 1.80 MiB | 5 | 1 |
| 5 | 200,000 | 170,003 | 1.44 MiB | 1.80 MiB | 5 | 1 |

- **Growth (round 2 → 5):** +0.0 KiB (PASS)
- **Threads and sockets returned to start:** PASS
- **Allocations (`--mem-hooks`, steady state):** heap=0, arena=0 (PASS)
- **Shutdown balance (`--mem-profile=summary`):** heap alloc/free 31/31 (87566/87566 B), arena create/destroy 361/361 (PASS)
- **System `leaks`:** 0 leaks for 0 total leaked bytes (PASS)
