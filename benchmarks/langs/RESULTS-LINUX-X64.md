# Cross-Language Benchmark Results: Tinfold vs C, Rust, Zig, Odin

- **Host:** Intel(R) Xeon(R) Platinum 8168 CPU @ 2.70GHz (x86_64, 8 vCPUs, 16 GiB RAM, Ubuntu 24.04.5 LTS)
- **Execution:** Strictly sequential (1 process at a time), rotated language order per round
- **CPU Rounds:** 5 · **HTTP Repeats:** 5
- **Build Flags:** Tinfold `--release` (`-O2`, bounds+overflow checks on) · C `clang -O3 -DNDEBUG` · Rust `cargo --release` (`-O3`, bounds checks on) · Zig `-OReleaseFast` (checks off) · Odin `-o:speed` (bounds checks on)

## Binary Sizes & Dynamic Dependencies

| Suite | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| CPU suite (all 23 benches) | 947 KiB | 311 KiB (+3 so) | 1,285 KiB | 5,451 KiB | 950 KiB |
| HTTP/1.1 server | 441 KiB | 22 KiB | 1,425 KiB | 4,069 KiB | 343 KiB |

## Categories 1–3.1: CPU Benchmarks (Median ± IQR Wall Time, lower is faster)

Ratios in parentheses are `other / tinfold` (`>1.0×` means Tinfold is faster, `<1.0×` means the other language is faster).

| Benchmark | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| `json_dom` | **49.8 ms** (±1.4) | 19.6 ms (±0.4, 0.39×) | 178.3 ms (±9.7, 3.58×) | 194.5 ms (±2.5, 3.91×) | 199.9 ms (±3.9, 4.02×) |
| `json_typed` | **48.0 ms** (±1.5) | 89.0 ms (±1.6, 1.85×) | 69.5 ms (±16.2, 1.45×) | 132.7 ms (±3.7, 2.76×) | 415.7 ms (±7.4, 8.65×) |
| `json_floats` | **26.4 ms** (±0.6) | 22.1 ms (±0.5, 0.84×) | 41.8 ms (±0.9, 1.58×) | 84.9 ms (±6.2, 3.21×) | 198.1 ms (±7.2, 7.50×) |
| `json_strings` | **31.1 ms** (±0.2) | 23.7 ms (±0.4, 0.76×) | 45.3 ms (±1.1, 1.46×) | 65.5 ms (±2.4, 2.11×) | 88.0 ms (±1.0, 2.83×) |
| `sort_random` | **256.4 ms** (±39.8) | 1,647.0 ms (±29.2, 6.42×) | 256.7 ms (±8.6, 1.00×) | 756.6 ms (±13.2, 2.95×) | 374.1 ms (±66.1, 1.46×) |
| `sort_nearly` | **73.6 ms** (±0.8) | 608.1 ms (±9.2, 8.26×) | 245.3 ms (±8.3, 3.33×) | 164.1 ms (±2.5, 2.23×) | 142.1 ms (±2.3, 1.93×) |
| `sort_few` | **19.9 ms** (±0.7) | 916.9 ms (±11.1, 46.16×) | 53.5 ms (±0.6, 2.70×) | 63.0 ms (±2.8, 3.17×) | 32.8 ms (±0.3, 1.65×) |
| `map_u64` | **393.8 ms** (±89.9) | 530.3 ms (±54.3, 1.35×) | 860.2 ms (±236.4, 2.18×)<br>Fx: 339.9 ms (0.86×) | 441.9 ms (±78.8, 1.12×) | 709.5 ms (±101.3, 1.80×) |
| `map_str` | **141.7 ms** (±3.2) | 401.1 ms (±5.0, 2.83×) | 181.8 ms (±1.8, 1.28×)<br>Fx: 94.9 ms (0.67×) | 125.1 ms (±22.7, 0.88×) | 344.4 ms (±36.9, 2.43×) |
| `str_search` | **6.0 ms** (±0.1) | 10.9 ms (±0.1, 1.80×) | 11.6 ms (±0.2, 1.93×) | 43.3 ms (±0.3, 7.18×) | 188.2 ms (±2.7, 31.19×) |
| `utf8_validate` | **138.9 ms** (±0.8) | 374.7 ms (±5.0, 2.70×) | 141.6 ms (±2.8, 1.02×) | 164.9 ms (±2.4, 1.19×) | 150.8 ms (±2.3, 1.09×) |
| `float_parse` | **27.1 ms** (±0.2) | 121.2 ms (±1.6, 4.46×) | 38.7 ms (±0.7, 1.42×) | 36.5 ms (±0.4, 1.35×) | 33.3 ms (±0.5, 1.23×) |
| `fmt_ints` | **100.6 ms** (±2.6) | 214.1 ms (±1.6, 2.13×) | 162.4 ms (±1.8, 1.61×) | 126.3 ms (±2.8, 1.26×) | 151.2 ms (±2.3, 1.50×) |
| `arena_graph` | **12.6 ms** (±0.2) | 12.8 ms (±0.4, 1.02×) | 12.7 ms (±0.2, 1.01×) | 13.0 ms (±0.2, 1.03×) | 64.1 ms (±3.6, 5.10×) |
| `bitset_sieve` | **525.0 ms** (±21.9) | 570.1 ms (±19.7, 1.09×) | 610.9 ms (±16.6, 1.16×) | 556.7 ms (±41.4, 1.06×) | 2,602.1 ms (±91.1, 4.96×) |
| `gzip_decompress` | **8.6 ms** (±0.2) | 31.4 ms (±1.1, 3.65×) | 40.1 ms (±1.5, 4.66×) | 35.2 ms (±6.0, 4.09×) | 9.0 ms (±0.1, 1.04×) |
| `crc32_bulk` | **93.4 ms** (±4.7) | 300.9 ms (±3.9, 3.22×) | 97.7 ms (±7.4, 1.05×) | 2,440.4 ms (±26.1, 26.14×) | 103.3 ms (±5.9, 1.11×) |
| `sha256_bulk` | **816.1 ms** (±4.6) | 767.1 ms (±6.0, 0.94×) | 1,596.7 ms (±8.4, 1.96×) | 1,346.3 ms (±6.4, 1.65×) | 1,593.6 ms (±10.9, 1.95×) |
| `sha256_small` | **231.0 ms** (±4.9) | 467.2 ms (±16.0, 2.02×) | 377.1 ms (±2.3, 1.63×) | 312.9 ms (±2.9, 1.35×) | 395.7 ms (±3.1, 1.71×) |
| `sha512_bulk` | **532.0 ms** (±1.5) | 518.2 ms (±4.3, 0.97×) | 829.1 ms (±5.1, 1.56×) | 867.6 ms (±6.0, 1.63×) | 1,026.0 ms (±6.4, 1.93×) |
| `ecdsa_p256` | **80.2 ms** (±0.4) | 71.2 ms (±0.6, 0.89×) | 318.7 ms (±1.7, 3.97×) | 199.2 ms (±1.0, 2.48×) | 333.7 ms (±2.5, 4.16×) |
| `rsa2048` | **38.7 ms** (±0.7) | 39.6 ms (±0.9, 1.02×) | 396.2 ms (±8.2, 10.25×) | N/A | 466.9 ms (±10.7, 12.08×) |
| `url_parse` | **288.2 ms** (±0.8) | 1,754.1 ms (±18.5, 6.09×) | 1,339.1 ms (±6.4, 4.65×) | 372.6 ms (±2.0, 1.29×) | 441.1 ms (±3.9, 1.53×) |

## Categories 1–3.1: Peak MaxRSS (Median `/usr/bin/time -f '%M'`, MiB)

| Benchmark | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| `json_dom` | 3.35 MiB | 8.89 MiB | 4.47 MiB | 3.02 MiB | 5.20 MiB |
| `json_typed` | 3.38 MiB | 10.00 MiB | 3.00 MiB | 3.70 MiB | 3.25 MiB |
| `json_floats` | 3.38 MiB | 9.25 MiB | 3.00 MiB | 1.12 MiB | 2.75 MiB |
| `json_strings` | 3.25 MiB | 8.73 MiB | 3.12 MiB | 1.49 MiB | 3.00 MiB |
| `sort_random` | 63.50 MiB | 99.14 MiB | 63.38 MiB | 61.62 MiB | 63.38 MiB |
| `sort_nearly` | 63.50 MiB | 99.14 MiB | 63.38 MiB | 61.62 MiB | 63.38 MiB |
| `sort_few` | 63.50 MiB | 98.14 MiB | 63.50 MiB | 61.62 MiB | 63.38 MiB |
| `map_u64` | 20.52 MiB | 55.61 MiB | 36.26 MiB | 26.32 MiB | 50.29 MiB |
| `map_str` | 13.75 MiB | 52.18 MiB | 19.34 MiB | 14.86 MiB | 38.86 MiB |
| `str_search` | 6.62 MiB | 11.50 MiB | 6.38 MiB | 4.75 MiB | 6.38 MiB |
| `utf8_validate` | 6.62 MiB | 11.50 MiB | 6.38 MiB | 4.62 MiB | 6.38 MiB |
| `float_parse` | 6.00 MiB | 11.12 MiB | 7.50 MiB | 5.88 MiB | 10.50 MiB |
| `fmt_ints` | 12.12 MiB | 17.25 MiB | 12.00 MiB | 10.38 MiB | 12.12 MiB |
| `arena_graph` | 8.62 MiB | 13.62 MiB | 8.50 MiB | 6.75 MiB | 8.41 MiB |
| `bitset_sieve` | 8.50 MiB | 14.11 MiB | 8.26 MiB | 6.43 MiB | 8.41 MiB |
| `gzip_decompress` | 6.72 MiB | 11.62 MiB | 6.62 MiB | 4.62 MiB | 6.38 MiB |
| `crc32_bulk` | 66.62 MiB | 71.62 MiB | 66.50 MiB | 64.62 MiB | 66.38 MiB |
| `sha256_bulk` | 66.50 MiB | 73.62 MiB | 66.50 MiB | 64.62 MiB | 66.38 MiB |
| `sha256_small` | 2.62 MiB | 10.25 MiB | 2.50 MiB | 0.62 MiB | 2.50 MiB |
| `sha512_bulk` | 66.62 MiB | 73.62 MiB | 66.50 MiB | 64.62 MiB | 66.38 MiB |
| `ecdsa_p256` | 2.75 MiB | 10.75 MiB | 2.62 MiB | 0.75 MiB | 2.50 MiB |
| `rsa2048` | 2.62 MiB | 10.62 MiB | 2.62 MiB | N/A | 2.50 MiB |
| `url_parse` | 31.12 MiB | 36.62 MiB | 35.12 MiB | 33.12 MiB | 42.50 MiB |

## Category 3.2: HTTP/1.1 Server (`GET /healthz`, 4 workers)

### `http_ka_c4`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak RSS (PSS) | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 100,719 | 1.00× | 39 | 52 | 2.92 MiB (1.99) | 0 / 0 |
| **c** | 116,315 | 1.15× | 34 | 46 | 2.77 MiB (2.04) | 0 / 0 |
| **rust** | 89,256 | 0.89× | 42 | 74 | 3.63 MiB (2.57) | 0 / 0 |
| **zig** | 111,066 | 1.10× | 35 | 48 | 1.73 MiB (1.72) | 0 / 0 |
| **odin** | 116,968 | 1.16× | 34 | 46 | 2.20 MiB (1.44) | 0 / 0 |

### `http_newconn_c32`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak RSS (PSS) | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 61,234 | 1.00× | 482 | 1,058 | 2.90 MiB (1.97) | 0 / 0 |
| **c** | 68,835 | 1.12× | 437 | 1,065 | 2.78 MiB (2.06) | 0 / 0 |
| **rust** | 52,185 | 0.85× | 551 | 1,254 | 3.80 MiB (2.76) | 0 / 0 |
| **zig** | 61,728 | 1.01× | 489 | 766 | 4.36 MiB (4.35) | 0 / 0 |
| **odin** | 64,676 | 1.06× | 451 | 1,015 | 2.31 MiB (1.49) | 0 / 0 |

### `http_ka_c32`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak RSS (PSS) | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 194,959 | 1.00× | 148 | 370 | 2.90 MiB (1.99) | 0 / 0 |
| c | *(blocking 4w)* | — | — | — | — | — |
| **rust** | 163,722 | 0.84× | 192 | 349 | 4.14 MiB (2.90) | 0 / 0 |
| zig | *(blocking 4w)* | — | — | — | — | — |
| odin | *(blocking 4w)* | — | — | — | — | — |

