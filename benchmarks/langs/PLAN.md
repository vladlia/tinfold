# Cross-Language Performance Benchmark Plan (Tinfold vs C, Rust, Zig, Odin)

## 1. Purpose & Principles

Measure Tinfold's standard libraries across **Categories 1–3** (Core Data & Parsing, Cryptography & Hashing, Networking & HTTP) against idiomatic **C, Rust, Zig, and Odin** implementations.

Core rules:
1. **Same work, idiomatic code:** Every language solves the exact same problem on the exact same input bytes, using its own standard library (or de facto ecosystem library where the stdlib has no equivalent, e.g., C `yyjson`/OpenSSL, Rust `serde_json`/`sha2`/`hyper`).
2. **Strong correctness verification (not just lengths):** Every benchmark verifies structural invariants (sorted order + permutation checksum, map cardinality + value sum, float bit-pattern checksum, exact SHA-2 hex digests, multiple valid + invalid signatures, URL component FNV-1a hash) and asserts **exact equality** across all languages before accepting timing.
3. **Strictly sequential execution with rotated order:** One language, one benchmark, one OS process at a time. No parallel builds or concurrent benchmark processes. Across repetitions, rotate the language order (`[Tin, C, Rust, Zig, Odin]`, `[C, Rust, Zig, Odin, Tin]`, ...) to neutralize thermal drift and Apple Silicon P/E-core scheduling bias.
4. **Transparent trade-offs:** Explicitly record safety-check defaults, hashing guarantees, hardware acceleration (e.g., ARMv8 SHA-2 instructions vs pure scalar), and dynamic vs static linking. No single aggregate "language leaderboard".

## 2. Host, Toolchains & Build Flags

- **Machine:** Apple M5 (arm64, 10 cores, 32 GiB RAM), macOS
- **Target CPU policy:** Default target for all compilers (no `-march=native` / `-C target-cpu=native` unless applied uniformly). No fast-math; explicit wrapping arithmetic for generators and checksums.

| Language | Compiler | Primary Build Flags | Safety Defaults |
| --- | --- | --- | --- |
| **Tinfold** | `build/tinfold` | `--release` (LLVM IR → `clang -O2`) | Bounds + overflow checks on |
| **C** | Apple Clang 21.0.0 | `-O3 -DNDEBUG` | No bounds/overflow checks |
| **Rust** | `rustc` / `cargo` 1.99.0 | `cargo build --release` (`opt-level = 3`) | Bounds checks on; wrapping/unchecked overflow in release |
| **Zig** | `zig` 0.17.1 | `-OReleaseFast` | Bounds/overflow checks off in ReleaseFast |
| **Odin** | `odin` dev-2026-12 | `-o:speed` | Bounds checks on |

*(Secondary flag variants like Tinfold `--no-overflow-checks` or Zig `-OReleaseSafe` can be added later to explain specific gaps once the primary baseline is complete.)*

## 3. Benchmark Suite & Workload Contracts (Categories 1–3)

All shared input fixtures are generated deterministically by `runner.py` into `build/benchmarks/langs/fixtures/` with recorded SHA-256 hashes. File reading happens **outside** the timed region. Each CPU benchmark binary accepts `<benchmark_name> <fixtures_dir>` so each `(language, benchmark, rep)` runs in a **fresh OS process** for clean peak memory measurement.

### Category 1: Core Data & Parsing

#### 1.1 `json_dom` & `json_typed`
- **Fixtures:**
  - `api.json` (~250 KiB): nested API response (`id`, `name`, `active`, `score`, `tags`, `items`)
  - `floats.json` (~280 KiB): array of coordinate/metric objects with floating-point numbers
  - `strings.json` (~400 KiB): array of ASCII and escape-heavy UTF-8 strings
- **Contract:**
  - `json_dom`: Parse into generic DOM, walk and compute structural checksum (integer sums, `f64` bit-XOR, string byte FNV-1a), free DOM. Timed per iteration; calibrated to ~0.5–1.5s.
  - `json_typed`: Decode into typed structs, compute identical checksum, serialize back to JSON buffer, verify serialized byte count / structure.
- **Libraries:**
  - Tinfold: `std/json` (`json.parse`) & `std/json/codec` (`decode_into`, `to_json`)
  - C: `yyjson` (primary; `cJSON` fallback if unavailable)
  - Rust: `serde` + `serde_json`
  - Zig: `std.json` (`parseFromSlice` into `std.json.Value` and typed structs, `std.json.Stringify`)
  - Odin: `core:encoding/json` (`json.parse`, `json.unmarshal`, `json.marshal`)

#### 1.2 `sort` (4,000,000 `u64` elements, unstable sort)
- **Workloads (deterministic xorshift64):**
  - `sort_random`: uniform random `u64`
  - `sort_nearly_sorted`: ascending with 1% random swaps
  - `sort_few_unique`: values in `0..16`
- **Contract:** Unsorted input is generated/restored **outside** timing. Only the sort call is timed. After timing, verify non-decreasing order and compute rotate-left-1 XOR checksum.
- **Libraries:**
  - Tinfold: `std/sort.sort[u64]` (introsort, unstable)
  - C: `qsort` (libc baseline; note indirect comparator overhead)
  - Rust: `slice::sort_unstable`
  - Zig: `std.mem.sortUnstable(u64, ..., std.sort.asc(u64))`
  - Odin: `core:slice.sort`

#### 1.3 `hashmap` (Integer & String Hash Maps)
- **Workloads:**
  - `map_u64`: 2,000,000 inserts/updates over 524,288-key space (`u64 -> u64`), then 2,000,000 lookups (fresh map, no pre-reservation). Verify final cardinality + lookup sum.
  - `map_str`: 200,000 inserts of unique 16–32 byte strings (`string -> u64`), then 200,000 lookups. Verify cardinality + lookup sum.
- **Libraries:**
  - Tinfold: `std/map.Map` (`std/hash`)
  - C: Open-addressing hash table (`khash`-style linear/quadratic probing with splitmix64 / FNV-1a)
  - Rust: `std::collections::HashMap` (SipHash, default) **and** `rustc_hash::FxHashMap` (fast non-crypto hash, labeled separately)
  - Zig: `std.AutoHashMap(u64, u64)` & `std.StringHashMap(u64)`
  - Odin: built-in `map[u64]u64` & `map[string]u64`

#### 1.4 `str_utf8_fmt` (Strings, UTF-8, Float Parse, Int Format)
- **Workloads:**
  - `str_search`: Non-overlapping search for all occurrences of a 12-byte needle in a 4 MiB text buffer (30 iterations). Checksum: sum of match byte offsets + count.
  - `utf8_validate`: Validate a 4 MiB mixed ASCII + multibyte UTF-8 buffer (50 iterations; perturb/accumulate observable result per iteration to prevent hoisting).
  - `float_parse`: Parse 200,000 decimal float strings to nearest `f64` (exact IEEE-754 bit-pattern XOR checksum).
  - `fmt_ints`: Format 500,000 `u64` integers into a reusable buffer (total formatted bytes + FNV-1a checksum).
- **Libraries:**
  - Tinfold: `std/str` (`search`, `float`), `std/utf8`, `std/vec`, `std/fmt`
  - C: `memmem`, Björn Höhrmann UTF-8 DFA validator, `strtod`, `snprintf`
  - Rust: `str::find` (stdlib), `std::str::from_utf8`, `str::parse::<f64>`, `std::fmt::Write`
  - Zig: `std.mem.indexOfPos`, `std.unicode.utf8ValidateSlice`, `std.fmt.parseFloat`, `std.fmt.bufPrint`
  - Odin: `core:strings.index`, `core:unicode/utf8.valid_string`, `core:strconv.parse_f64`, `core:strconv.write_int`

#### 1.5 `alloc_containers` (Arena & Packed Bitset)
- **Workloads:**
  - `arena_graph`: Allocate 200,000 identical 32-byte nodes (`val: u64, left: i32, right: i32, pad: [u64; 2]`) in an arena, traverse and sum, reset arena (15 iterations).
  - `bitset_sieve`: Sieve of Eratosthenes up to 50,000,000 using a **packed bitset** (1 bit per integer, ~6 MiB) in all 5 languages. Checksum: exact prime count (`3,001,134`).
- **Libraries:**
  - Tinfold: `with arena`, `std/bitset`
  - C: bump arena over `malloc` + packed `uint64_t` bitset
  - Rust: `bumpalo::Bump` + packed `Vec<u64>` bitset
  - Zig: `std.heap.ArenaAllocator` + `std.DynamicBitSet`
  - Odin: `core:mem.Arena` + `core:container/bit_array`

---

### Category 2: Cryptography & Hashing

#### 2.1 `sha2` (SHA-256 & SHA-512)
- **Workloads:**
  - `sha256_bulk`: Hash a 64 MiB deterministic buffer (5 iterations; feed previous digest byte into buffer offset or chain to prevent hoisting; report MB/s).
  - `sha256_small`: Hash 200,000 × 64-byte messages (chaining previous digest into next message; report ops/s).
  - `sha512_bulk`: Hash a 64 MiB deterministic buffer (5 iterations; report MB/s).
- **Libraries & Hardware Attribution:**
  - Tinfold: `std/sha256`, `std/sha512` (pure scalar Tinfold)
  - C: OpenSSL 3 (`EVP_Digest`, ARMv8 SHA-2 hardware-accelerated, dynamically linked)
  - Rust: `sha2` crate (record exact version & whether ARMv8 SHA-2 backend is active)
  - Zig: `std.crypto.hash.sha2.Sha256` / `Sha512` (note ARMv8 SHA-2 instructions when enabled)
  - Odin: `core:crypto/sha2`
- **Checksum:** Exact hex digest.

#### 2.2 `crypto_verify` (ECDSA P-256 & RSA-2048 Signature Verification)
- **Workloads:**
  - `ecdsa_p256_verify`: Pinned public-only fixture (`benchmarks/langs/data/crypto_vectors.bin`) with 8 distinct valid (message, DER signature) pairs + 1 tampered pair; loop 1,000 verifications cycling through valid pairs (timing includes DER decode + SHA-256 message hash + signature verify; public key parsed once outside loop where API supports it).
  - `rsa2048_verify`: Pre-generated fixture with 8 distinct valid RSA-2048 SHA-256 PKCS#1 v1.5 (message, signature) pairs + 1 tampered pair; loop 2,000 verifications.
- **Libraries:**
  - Tinfold: `std/crypto/ecdsa.verify`, `std/crypto/rsa.verify_pkcs1`
  - C: OpenSSL 3 (`EVP_DigestVerify`)
  - Rust: `p256` + `rsa` (pure-Rust RustCrypto)
  - Zig: `std.crypto.sign.ecdsa.EcdsaP256Sha256` (RSA: N/A in Zig stdlib)
  - Odin: `core:crypto/ecdsa` + `core:crypto/rsa` (verify exact API availability; N/A if unsupported)

---

### Category 3: Networking & HTTP

#### 3.1 `url_parse`
- **Workload:** Parse 500,000 realistic HTTP/HTTPS URLs from fixture (varying schemes, hosts, explicit/default ports, paths, query strings, fragments).
- **Checksum:** FNV-1a hash over normalized `(scheme_id, port, host, path_or_target)` components so every language must extract equivalent components. Note allocation differences (e.g., Odin `split_url` allocates a query map unless cleared/arena-backed).
- **Libraries:**
  - Tinfold: `std/url.parse`
  - C: `libcurl` (`curl_url`)
  - Rust: `url` crate
  - Zig: `std.Uri.parse`
  - Odin: `core:net.split_url`

#### 3.2 `http_server` (HTTP/1.1 Server)
- **Load Generator:** Existing [`benchmarks/http/load.c`](../http/load.c) compiled once and used identically against every server.
- **Endpoint:** `GET /healthz` → `200 OK`, `Content-Type: text/plain`, body `"ok"`. (Defer `/big` for now since `load.c` validates `"ok"`.)
- **Scenarios (4 worker threads, 1s warmup + 4s measured, 3 repeats per scenario, strictly sequential):**
  1. `http_ka_c4` (**Matched concurrency**): 4 keep-alive clients, 4 workers — fair for both multiplexed and blocking thread-pool servers. Require `errors == 0` and `zero_clients == 0`.
  2. `http_newconn_c32` (**Connection churn**): 32 new-connection clients, 4 workers (`--close reset`).
  3. `http_ka_c32` (**Multiplexed scalability**): 32 keep-alive clients, 4 workers — multiplexed servers only (Tinfold `std/http`, Rust `hyper+tokio`); blocking 4-worker pools (C, Zig `Io.Threaded`, Odin) are marked as architectural N/A.
- **Metrics:** req/s, p50/p99 latency (µs), `errors`, `zero_clients`, `server_cpu_ns`, `tool_cpu_ns`, and **sampled peak footprint/RSS** (polling `load --stat-pid` every 200 ms during measurement).
- **Servers:**
  - Tinfold: [`benchmarks/http/health.tin`](../http/health.tin) (`std/http`, event-loop multiplexed)
  - C: [`benchmarks/http/reference.c`](../http/reference.c) (POSIX blocking thread pool)
  - Rust: `hyper` + `tokio` (4-thread runtime, HTTP/1.1 multiplexed)
  - Zig: `std.http.Server` over `std.Io.net.Server` (4-thread pool)
  - Odin: `core:net` + `core:thread` (4-thread pool HTTP/1.1)

## 4. Execution & Measurement Protocol

1. **Smoke-test & build sequentially:** Compile all 5 languages' binaries; record executable size (`stat -f%z`) and linked shared libraries (`otool -L`).
2. **Correctness gate:** Run every `(language, benchmark)` once; assert exact checksum/invariant parity across all languages.
3. **Sequential measurement:**
   - **CPU benchmarks:** 7 rounds; in each round, iterate over benchmarks and languages in rotated order, spawning a fresh OS process per `(language, benchmark, round)` via `/usr/bin/time -l`. Each process performs internal warmup + timed loop (~0.5–1.5s). Record internal wall-clock ms, throughput, and whole-process peak memory footprint. Report **median** and **IQR** (plus ratio vs Tinfold).
   - **HTTP server benchmarks:** 3 rounds per scenario in rotated language order. Start 1 server → wait for `READY <port>` → 1s warmup → 5s measured load with 200ms memory polling → clean shutdown → wait until port closes + 2s cooldown.
4. **Artifacts:** Save raw samples to `benchmarks/langs/results.json` and formatted report to `benchmarks/langs/RESULTS.md`.
