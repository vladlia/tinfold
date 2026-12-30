# Cross-Language Benchmark Results: Tinfold vs C, Rust, Zig, Odin

- **Host:** Apple M5 (arm64, 10 cores, 32 GiB RAM, macOS)
- **Execution:** Strictly sequential (1 process at a time), rotated language order per round
- **CPU Rounds:** 5 · **HTTP Repeats:** 3
- **Build Flags:** Tinfold `--release` (`-O2`, bounds+overflow checks on) · C `clang -O3 -DNDEBUG` · Rust `cargo --release` (`-O3`, bounds checks on) · Zig `-OReleaseFast` (checks off) · Odin `-o:speed` (bounds checks on)

## Binary Sizes & Dynamic Dependencies

| Suite | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| CPU suite (all 23 benches) | 634 KiB | 55 KiB (+2 dylib) | 1,148 KiB | 610 KiB | 818 KiB |
| HTTP/1.1 server | 352 KiB | 51 KiB | 1,317 KiB | 411 KiB | 279 KiB |

## Categories 1–3.1: CPU Benchmarks (Median ± IQR Wall Time, lower is faster)

Ratios in parentheses are `other / tinfold` (`>1.0×` means Tinfold is faster, `<1.0×` means the other language is faster).

| Benchmark | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| `json_dom` | **17.5 ms** (±0.3) | 9.8 ms (±0.2, 0.56×) | 41.6 ms (±1.1, 2.38×) | 38.8 ms (±0.5, 2.22×) | 48.9 ms (±0.8, 2.79×) |
| `json_typed` | **17.2 ms** (±0.2) | 17.7 ms (±0.3, 1.03×) | 29.0 ms (±0.7, 1.69×) | 42.1 ms (±1.4, 2.44×) | 130.1 ms (±0.9, 7.56×) |
| `json_floats` | **9.2 ms** (±0.9) | 6.4 ms (±1.4, 0.70×) | 17.4 ms (±0.2, 1.88×) | 29.6 ms (±1.7, 3.20×) | 72.9 ms (±4.6, 7.89×) |
| `json_strings` | **16.1 ms** (±0.6) | 13.4 ms (±0.5, 0.83×) | 24.0 ms (±0.6, 1.49×) | 25.9 ms (±0.8, 1.60×) | 35.2 ms (±0.3, 2.18×) |
| `sort_random` | **72.6 ms** (±2.8) | 857.2 ms (±8.1, 11.81×) | 117.8 ms (±1.2, 1.62×) | 281.9 ms (±2.8, 3.88×) | 134.3 ms (±1.9, 1.85×) |
| `sort_nearly` | **22.5 ms** (±1.9) | 215.2 ms (±6.3, 9.57×) | 123.3 ms (±1.6, 5.48×) | 83.2 ms (±0.8, 3.70×) | 60.7 ms (±2.6, 2.70×) |
| `sort_few` | **6.2 ms** (±1.1) | 128.1 ms (±6.7, 20.63×) | 22.4 ms (±0.5, 3.60×) | 26.0 ms (±0.3, 4.19×) | 9.4 ms (±0.4, 1.52×) |
| `map_u64` | **78.1 ms** (±6.6) | 129.5 ms (±21.3, 1.66×) | 230.2 ms (±23.0, 2.95×)<br>Fx: 59.5 ms (0.76×) | 111.7 ms (±2.7, 1.43×) | 180.0 ms (±11.6, 2.30×) |
| `map_str` | **25.8 ms** (±2.2) | 68.7 ms (±1.9, 2.66×) | 48.0 ms (±0.1, 1.86×)<br>Fx: 19.6 ms (0.76×) | 36.9 ms (±0.2, 1.43×) | 84.1 ms (±4.5, 3.25×) |
| `str_search` | **1.8 ms** (±0.1) | 67.1 ms (±2.1, 37.46×) | 4.0 ms (±0.3, 2.25×) | 29.2 ms (±1.3, 16.28×) | 150.4 ms (±0.6, 83.94×) |
| `utf8_validate` | **42.8 ms** (±0.2) | 374.5 ms (±1.8, 8.74×) | 51.1 ms (±3.1, 1.19×) | 65.1 ms (±1.9, 1.52×) | 72.8 ms (±4.2, 1.70×) |
| `float_parse` | **11.2 ms** (±0.2) | 20.0 ms (±0.8, 1.79×) | 15.7 ms (±0.2, 1.40×) | 15.0 ms (±1.1, 1.35×) | 12.5 ms (±0.3, 1.12×) |
| `fmt_ints` | **67.3 ms** (±6.5) | 104.3 ms (±1.7, 1.55×) | 86.0 ms (±6.2, 1.28×) | 79.4 ms (±1.0, 1.18×) | 88.7 ms (±0.3, 1.32×) |
| `arena_graph` | **3.4 ms** (±0.9) | 3.6 ms (±1.1, 1.05×) | 3.0 ms (±1.4, 0.88×) | 3.4 ms (±2.4, 1.01×) | 7.7 ms (±2.7, 2.27×) |
| `bitset_sieve` | **466.2 ms** (±3.4) | 447.0 ms (±24.5, 0.96×) | 501.2 ms (±14.8, 1.07×) | 453.7 ms (±27.9, 0.97×) | 1,515.0 ms (±28.3, 3.25×) |
| `gzip_decompress` | **3.2 ms** (±0.1) | 4.5 ms (±0.8, 1.40×) | 13.9 ms (±1.4, 4.27×) | 27.3 ms (±0.4, 8.41×) | 4.4 ms (±0.3, 1.37×) |
| `crc32_bulk` | **17.0 ms** (±1.2) | 25.5 ms (±1.5, 1.50×) | 15.3 ms (±2.2, 0.90×) | 1,910.9 ms (±9.9, 112.58×) | 30.3 ms (±0.8, 1.79×) |
| `sha256_bulk` | **103.5 ms** (±11.2) | 103.0 ms (±0.9, 1.00×) | 580.4 ms (±6.6, 5.61×) | 105.1 ms (±3.2, 1.02×) | 103.4 ms (±1.2, 1.00×) |
| `sha256_small` | **28.0 ms** (±0.3) | 75.5 ms (±1.6, 2.69×) | 136.8 ms (±1.4, 4.88×) | 26.6 ms (±0.3, 0.95×) | 30.7 ms (±0.2, 1.10×) |
| `sha512_bulk` | **181.8 ms** (±0.4) | 182.0 ms (±2.5, 1.00×) | 361.8 ms (±3.2, 1.99×) | 487.3 ms (±5.0, 2.68×) | 182.3 ms (±2.7, 1.00×) |
| `ecdsa_p256` | **23.3 ms** (±0.3) | 32.4 ms (±0.4, 1.39×) | 152.5 ms (±3.3, 6.55×) | 79.2 ms (±0.4, 3.40×) | 128.5 ms (±0.6, 5.52×) |
| `rsa2048` | **27.1 ms** (±0.3) | 18.5 ms (±0.2, 0.68×) | 179.1 ms (±2.0, 6.60×) | N/A | 161.1 ms (±5.4, 5.94×) |
| `url_parse` | **105.2 ms** (±0.5) | 1,070.1 ms (±15.9, 10.17×) | 494.0 ms (±9.0, 4.69×) | 152.7 ms (±0.6, 1.45×) | 167.9 ms (±2.1, 1.59×) |

## Categories 1–3.1: Peak Memory Footprint (Median `/usr/bin/time -l`, MiB)

| Benchmark | Tinfold | C | Rust | Zig | Odin |
| --- | ---: | ---: | ---: | ---: | ---: |
| `json_dom` | 1.95 MiB | 2.34 MiB | 3.28 MiB | 3.75 MiB | 4.31 MiB |
| `json_typed` | 1.91 MiB | 4.50 MiB | 1.92 MiB | 2.39 MiB | 2.48 MiB |
| `json_floats` | 1.97 MiB | 2.81 MiB | 1.77 MiB | 1.73 MiB | 2.03 MiB |
| `json_strings` | 1.83 MiB | 2.28 MiB | 2.14 MiB | 2.08 MiB | 2.28 MiB |
| `sort_random` | 62.23 MiB | 62.70 MiB | 62.25 MiB | 62.27 MiB | 62.70 MiB |
| `sort_nearly` | 62.27 MiB | 62.70 MiB | 62.25 MiB | 62.27 MiB | 62.70 MiB |
| `sort_few` | 62.22 MiB | 62.70 MiB | 62.25 MiB | 62.27 MiB | 62.70 MiB |
| `map_u64` | 19.41 MiB | 49.75 MiB | 35.45 MiB | 35.45 MiB | 49.91 MiB |
| `map_str` | 12.52 MiB | 46.34 MiB | 18.47 MiB | 18.47 MiB | 38.52 MiB |
| `str_search` | 5.13 MiB | 5.61 MiB | 5.14 MiB | 5.16 MiB | 5.67 MiB |
| `utf8_validate` | 5.13 MiB | 5.61 MiB | 5.14 MiB | 5.16 MiB | 5.67 MiB |
| `float_parse` | 4.69 MiB | 5.17 MiB | 8.33 MiB | 7.78 MiB | 9.84 MiB |
| `fmt_ints` | 10.86 MiB | 11.33 MiB | 10.88 MiB | 10.89 MiB | 11.33 MiB |
| `arena_graph` | 7.23 MiB | 7.70 MiB | 7.25 MiB | 7.27 MiB | 7.66 MiB |
| `bitset_sieve` | 7.09 MiB | 7.59 MiB | 7.14 MiB | 7.16 MiB | 7.59 MiB |
| `gzip_decompress` | 5.30 MiB | 5.64 MiB | 5.39 MiB | 5.19 MiB | 5.70 MiB |
| `crc32_bulk` | 65.16 MiB | 65.63 MiB | 65.17 MiB | 65.19 MiB | 65.64 MiB |
| `sha256_bulk` | 65.16 MiB | 65.94 MiB | 65.17 MiB | 65.19 MiB | 65.64 MiB |
| `sha256_small` | 1.13 MiB | 1.88 MiB | 1.14 MiB | 1.14 MiB | 1.58 MiB |
| `sha512_bulk` | 65.16 MiB | 65.94 MiB | 65.17 MiB | 65.19 MiB | 65.64 MiB |
| `ecdsa_p256` | 1.14 MiB | 2.17 MiB | 1.14 MiB | 1.16 MiB | 1.64 MiB |
| `rsa2048` | 1.14 MiB | 2.14 MiB | 1.36 MiB | N/A | 1.64 MiB |
| `url_parse` | 29.72 MiB | 30.42 MiB | 35.80 MiB | 35.09 MiB | 41.84 MiB |

## Category 3.2: HTTP/1.1 Server (`GET /healthz`, 4 workers)

### `http_ka_c4`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak Footprint | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 96,620 | 1.00× | 38 | 81 | 1.70 MiB | 0 / 0 |
| **c** | 104,356 | 1.08× | 36 | 67 | 2.20 MiB | 0 / 0 |
| **rust** | 97,292 | 1.01× | 39 | 80 | 1.92 MiB | 0 / 0 |
| **zig** | 103,362 | 1.07× | 37 | 68 | 1.36 MiB | 0 / 0 |
| **odin** | 104,736 | 1.08× | 36 | 66 | 1.16 MiB | 0 / 0 |

### `http_newconn_c32`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak Footprint | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 32,546 | 1.00× | 899 | 1,244 | 1.75 MiB | 0 / 0 |
| **c** | 32,731 | 1.01× | 896 | 1,234 | 2.20 MiB | 0 / 0 |
| **rust** | 32,268 | 0.99× | 900 | 1,173 | 2.16 MiB | 0 / 0 |
| **zig** | 31,900 | 0.98× | 884 | 1,241 | 1.39 MiB | 0 / 0 |
| **odin** | 31,481 | 0.97× | 901 | 1,263 | 1.16 MiB | 0 / 0 |

### `http_ka_c32`

| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | Peak Footprint | Errors / Zero |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **tinfold** | 128,284 | 1.00× | 242 | 401 | 1.70 MiB | 0 / 0 |
| c | *(blocking 4w)* | — | — | — | — | — |
| **rust** | 126,510 | 0.99× | 247 | 408 | 2.67 MiB | 0 / 0 |
| zig | *(blocking 4w)* | — | — | — | — | — |
| odin | *(blocking 4w)* | — | — | — | — | — |

