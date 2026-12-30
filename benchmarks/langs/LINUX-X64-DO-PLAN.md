# Plan: Cross-Language Benchmarks on DigitalOcean App Platform (`linux-x64`)

## 1. Goal & Scope

Run the full 5-language cross-language benchmark suite (`benchmarks/langs/`: 23 CPU benchmarks across 114 primary combinations + 2 Rust `FxHashMap` variants, and 3 HTTP/1.1 scenarios across 12 combinations per repeat) on **DigitalOcean App Platform (`linux/amd64`)**, capture the exact Linux host/runtime/toolchain profile in `docs/BENCHMARK-HOST.md`, and record `Linux x86_64 · DigitalOcean App Platform (gVisor)` results alongside Apple M5 in `docs/CROSS-LANG-BENCHMARKS.md`.

> **Important runtime note:** DigitalOcean App Platform runs containers under **gVisor**, which affects syscall latency, loopback networking, and `/proc` accounting (especially for HTTP benchmarks). Results will be explicitly labeled **`Linux x86_64 · DigitalOcean App Platform (gVisor)`** so architecture differences are never conflated with libc, allocators, compilers, or gVisor virtualization. (The same immutable container image can also run on a Dedicated CPU Droplet later as a bare-kernel Linux control.)

---

## 2. Portability & Runner Hardening (`benchmarks/langs/`)

1. **`benchmarks/langs/c/bench.c`**
   - Guard `_DARWIN_C_SOURCE` with `#if defined(__APPLE__)` and define `_GNU_SOURCE` on Linux (required for `memmem` and `clock_gettime`).
   - Link `-lyyjson -lcrypto -lcurl -lz -lm` using `pkg-config` / standard Linux paths on Linux (keeping `brew_prefix` on macOS). Prefer static `libyyjson.a` built from pinned tag `0.13.0` (or copy the SONAME `.so` into the runtime stage).
2. **`benchmarks/langs/runner.py`**
   - **Cargo `--locked`:** Add `--locked` to `cargo build --release` so `benchmarks/langs/rust/Cargo.lock` is enforced.
   - **Distinct Linux vs macOS memory metrics (never conflate `footprint_bytes` with `maxrss_bytes`):**
     - **CPU benchmarks:**
       - macOS: `/usr/bin/time -l` → `footprint_bytes` + `maxrss_bytes` (table labeled `Peak Footprint (MiB)`).
       - Linux: `LC_ALL=C /usr/bin/time -f '%M' -o <tmpfile>` → `maxrss_bytes = kib * 1024`, `footprint_bytes = None`, `memory_metric = "maxrss"` (table labeled `Peak MaxRSS (MiB)`).
     - **HTTP benchmarks:**
       - macOS: keep `http_load --stat-pid`.
       - Linux: read `/proc/<pid>/smaps_rollup` directly from Python (no 200 ms child-process spawning overhead), recording `rss_bytes`, `pss_bytes`, and `memory_source` (`"smaps_rollup"` / `"statm"` / `None` — never silently returning `0` on failure).
   - **ELF dependency inspection (`collect_binary_info`):**
     - macOS: `otool -L`.
     - Linux: `readelf -d` for direct `DT_NEEDED` entries (works cleanly on statically linked Zig binaries where `ldd` exits non-zero), plus `ldd` resolution check when dynamic.
   - **Correctness & work-equivalence gate:**
     - Verify `bench`, `iters`, `work_units`, `unit`, and `checksum` match across all participating languages.
     - Validate prebuilt fixture SHA-256 hashes against a frozen manifest (important since Python `gzip.compress` output can vary across zlib versions).
   - **Resilience & ergonomics:**
     - Add subprocess timeouts on `run_cpu_once` and `run_http_once` so a hung process cannot stall a billable container.
     - Checkpoint partial `results.json` after every round so a late failure doesn't lose earlier data.
     - Add `--out-dir <path>` (default `benchmarks/langs/`) so Linux runs write to a dedicated directory without clobbering macOS `RESULTS.md` / `results.json`.
     - Default `--http-repeats 5` on Linux (gives every language one turn in every ordering position and a true IQR rather than `max - min`).
   - **Deployed-environment preflight (`--preflight` / automatic before run):**
     - Record CPU model, flags (`avx2`, `avx512f`, `sha_ni`, `pclmulqdq`, `aes`, `sse4_2`), effective CPU affinity (`os.sched_getaffinity`), cgroup v2 CPU/memory limits, `ulimit -n`, `/proc/self/smaps_rollup` availability, and run a small memory calibration check (allocate + touch 16 MiB, confirm MaxRSS/RSS/PSS respond plausibly).
     - Verify all 11 executables exist and are executable.
     - Load build-time `build-info.json` (compiler versions, flags, source git SHA, binary SHA-256s, library versions) into `results.json`.

---

## 3. DigitalOcean App Platform Deployment Architecture

### 3.1 Instance Sizing
- Use **`apps-d-8vcpu-32gb`** (8 dedicated x86_64 vCPUs, 32 GiB RAM, `nyc` region — ~$0.55/hr, so a ~15-minute run costs **< \$0.15** before teardown).
  - Gives non-overlapping dedicated CPU headroom for 4 HTTP server workers + `load.c` client threads (and reports `server_cpu_ns`, `tool_cpu_ns`, and `wall_ns` to verify generator headroom).
  - Note: `apps-d-8vcpu-16gb` does not exist in DigitalOcean App Platform's catalog; `apps-d-4vcpu-8gb` is available for smoke tests or CPU-only runs.

### 3.2 Immutable Multi-Stage Docker Image (`benchmarks/langs/Dockerfile.linux-x64`)
Build locally (or in CI) with `--platform linux/amd64` and push an immutable digest to DigitalOcean Container Registry (DOCR) rather than compiling 5 toolchains inside DO's builder:
- Add `benchmarks/langs/Dockerfile.linux-x64.dockerignore` to keep build context lean.
- **Stage 1 (`seed`):** `rust:1.99-slim-bookworm@sha256:f2c004e3d2d8b547e8cf7ffbc29205385f4e71d23e53e4e383065db5e9f822cd` — builds `bootstrap/` seed (`--locked --release`) and `benchmarks/langs/rust` (`bench` + `http_srv`, `--locked --release`).
- **Stage 2 (`build`):** `ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09` — installs `clang-18`, `lld-18`, `llvm-18`, `build-essential`, `pkg-config`, `cmake`, `ca-certificates`, `curl`, `git`, `libssl-dev`, `libcurl4-openssl-dev`, `zlib1g-dev`, `python3`, `time`, `binutils`; builds pinned `yyjson 0.13.0` (static); installs pinned `zig 0.17.1` (explicit portable x86-64 baseline `-mcpu=x86_64_v2` or baseline `x86_64`, matching `clang`/`rustc` defaults) and `odin dev-2026-12` (pinned `709b1cf51` or official `dev-2026-12` linux-amd64 release); bootstraps `build/tinfold` (`stage0` → `stage1` → `--release`); pre-builds all 5 CPU + HTTP binaries + `http_load` + fixtures; writes `build-info.json`.
- **Stage 3 (`runtime`):** Minimal `ubuntu:24.04` (non-root user `65534:65534`), containing only runtime shared libs (`libssl3t64`, `libcurl4t64`, `zlib1g`), `python3`, `time`, `binutils` (`readelf`), the 11 pre-built binaries, frozen fixtures, `build-info.json`, `fixtures.py`, `runner.py`, and `do_entrypoint.py`.

### 3.3 Lifecycle, Safety & Artifact Retrieval
- Separate App Platform spec: `.do/bench-linux-x64.yaml` (leaves `.do/app.yaml` untouched; `deploy_on_push: false`, `instance_count: 1`, no autoscaling).
- `benchmarks/langs/do_entrypoint.py`:
  - Serves `GET /healthz` (`200 ok`) on port `8080` for App Platform readiness/liveness checks.
  - Serves `GET /status` (run ID, phase, elapsed time, current step), `GET /results.json`, `GET /RESULTS.md`, and `GET /preflight.json` gated by `Authorization: Bearer $BENCH_TOKEN` (fails closed if `BENCH_TOKEN` is unset).
  - Waits 10 s after startup for deployment readiness to settle, then runs `--no-build --rounds 5 --http-repeats 5 --out-dir /tmp/bench-out` **once, strictly sequentially** (polled externally every 30–60 s).
- Orchestration script (`benchmarks/langs/run-do.sh`) creates the temporary app, polls `/status` with an independent hard timeout (e.g., 45 min), downloads and validates `results.json` + `RESULTS.md`, and **unconditionally deletes the DO app in a `trap ... EXIT` handler** so no billable app is ever left behind.

---

## 4. Verification & Documentation

1. **Local `linux/amd64` Docker smoke test:** Build `Dockerfile.linux-x64` locally and run `--no-build --verify-only` + a short HTTP smoke test (`--http-repeats 1 --http-duration-ms 1000`) to confirm all 23 CPU benchmarks (114 + 2 combinations) and 3 HTTP scenarios pass before pushing to DOCR.
2. **DigitalOcean run:** Push immutable image to DOCR, deploy via `run-do.sh` on `apps-d-8vcpu-32gb`, retrieve `results-linux-x64.json` and `RESULTS-LINUX-X64.md`, and confirm app deletion.
3. **Docs update:**
   - Append the `do-linux-x64-gvisor` host section to `docs/BENCHMARK-HOST.md`.
   - Save raw Linux results at `benchmarks/langs/results-linux-x64.json` and `benchmarks/langs/RESULTS-LINUX-X64.md`.
   - Add the `Linux x86_64 · DigitalOcean App Platform (gVisor)` comparison tables to `docs/CROSS-LANG-BENCHMARKS.md`.
