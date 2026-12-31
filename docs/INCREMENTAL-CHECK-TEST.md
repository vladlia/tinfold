# Incremental `tinfold check`, `tinfold test`, and Unified Eval/Test Runner

**Status:** proposed design (Stage 0 specification, grounded against `main` @ `e5daaf1`).

This specification makes Tinfold’s existing compiler pipeline incremental at its natural boundaries, without duplicating resolution or invalidation logic outside the compiler:

1. **Post-parse check caching (`tinfold check` / `tinfold batch-check`):** Lookup immediately after module loading and cycle checking (`compiler/src/driver/compile.tin:363`), hashing the already-resolved module graph, authorization decisions, and exact consumed source bytes into one key — targeting 67%–89% of check time with zero serialized dependency graphs or replay logic.
2. **Early executable reuse for `run` and `test`:** Extend the existing cached-executable path (`compiler/src/driver/native.tin:649`) with an early post-parse lookup for `run`, `test`, and `test --isolate`, while **always executing every runtime test live** and leaving general `build` on existing CGU/object caching initially.
3. **Shared pure-Tinfold runner (`tools/runner/`):** Independently unify `eval-runner/src/` and `tools/tinfold-lib/` (`tinfold eval` and `tinfold test --evals`) while keeping `eval-runner` free of TLS/HTTP/gzip/tar and preserving all gate contracts.

All new functionality lives in `compiler/src/driver/` and `tools/`. The C11 seed (`bootstrap/`) is untouched ([Decisions §1](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking)).

---

## 1. Baseline Measurements & Motivation

Measured median cumulative timings of the release compiler across five runs per target (before caching):

| Target | Parsed | Checked | Time after parsing |
| --- | ---: | ---: | ---: |
| Compiler (`compiler/src/main.tin`) | 59 ms | 542 ms | **89%** |
| Eval runner (`eval-runner/src/main.tin`) | 10 ms | 61 ms | **84%** |
| Hello world | 3 ms | 9 ms | **67%** |

Because parsing and module resolution are already fast (3–59 ms), **caching immediately after module loading and cycle checking** captures up to 89% of check time while completely avoiding pre-parse dependency-graph serialization, import-edge replay, and duplicate filesystem reads.

Meanwhile, `tools/tinfold-lib/test_cmd.tin` currently rewrites each `.tin` file into `/tmp/tinfold-test-<pid>-<clock_us>/runner.tin`, ignores `--cache-dir` and `--jobs`, invokes LLVM/clang even for `@test(comptime)`-only files, and does not verify that every discovered runtime test actually ran.

---

## 2. Symmetric Configuration, Cache Modes, and Lifecycle

### 2.1 `CacheMode` Enum & Symmetric Settings

Cache behavior is governed by one explicit enum, symmetric across CLI flags, environment variables, and programmatic `ToolSettings`:

```tin
pub type CacheMode enum[u8] {
    ReadWrite = 0; // Default: read hits and publish new entries.
    ReadOnly = 1;  // Read hits only; ZERO writes, markers, partials, mkdir, touch, or eviction.
    Refresh = 2;   // Skip reading cached entries; publish fresh entries on success.
    Off = 3;       // Neither read nor write (standalone `--fresh`).
}
```

| Setting | CLI Flag | Env Var | Programmatic (`ToolSetting`) | Default |
| --- | --- | --- | --- | --- |
| Cache directory | `--cache-dir=<dir>` | `TINFOLD_CACHE_DIR` | `ToolSetting.CacheDir` (existing) | `<parent(library)>/build/cache` |
| Cache mode | `--cache-mode=<read-write\|read-only\|refresh\|off>` (`--fresh` is shorthand for `--cache-mode=off`) | `TINFOLD_CACHE_MODE` | `ToolSetting.CacheMode` | `ReadWrite` |
| Cache size cap | `--cache-max-mb=<n>` | `TINFOLD_CACHE_MAX_MB` | `ToolSetting.CacheMaxMb` | `512` (MiB; `0` = no size eviction) |
| Concurrency budget | `--jobs=<n>` | `TINFOLD_JOBS` | `ToolSetting.Jobs` (existing) | host CPU count |

**Critical implementation invariants:**
- **`ToolSetting` enum ordering (`compiler/src/driver/toolchain.tin:71`):** `toolchain.set` classifies interpreter-only limits via `at >= @cast(usize, ToolSetting.MaxSteps)`. `ToolSetting.CacheMode` and `ToolSetting.CacheMaxMb` **must** be placed *before* `ToolSetting.MaxSteps` (immediately after `ToolSetting.Home`) and `ToolSettings.values` capacity updated accordingly, so cache flags never mark invocations as interpreter-limited.
- **Precedence & validation:** CLI flag > environment variable > programmatic default. Invalid `--cache-mode`, `TINFOLD_CACHE_MODE`, or `--cache-max-mb` values fail with exit code `2`.
- **`--fresh` contract (standalone vs. gate):**
  - Standalone `tinfold` (`check`, `run`, `build`, `test`, `eval`): `--fresh` maps to `CacheMode.Off` (zero reads, zero writes).
  - Self-hosting gate (`scripts/selfhost.sh:296-304`): `--fresh` preserves its existing contract — creates a private temporary cache directory that permits within-run reuse while never reading from or publishing to persistent/shared caches.
- **Single concurrency budget:** A standalone `tinfold` invocation receives the full `--jobs` budget `J`. A runner (`tinfold test` / `tinfold eval` / `eval-runner`) spawns at most `J` concurrent compiler processes and passes `--jobs=1` to every parallel child compiler so active compilation jobs never multiply to `N²`.

### 2.2 Uniform `CacheMode` Matrix Across All Cache Layers

Every cache layer under `<cache_dir>/<target>/` obeys `CacheMode` consistently:

| Layer (`<cache_dir>/<target>/...`) | `ReadWrite` | `ReadOnly` | `Refresh` | `Off` |
| --- | --- | --- | --- | --- |
| `rt-*` (runtime object) | read + write | read only | skip read, write | bypass (temp) |
| `tensor-*` (tensor runtime) | read + write | read only | skip read, write | bypass (temp) |
| `cgu-*` (LLVM CGU objects) | read + write | read only | skip read, write | bypass (temp) |
| `seen-*` (compiled-module markers) | read + write | **no writes** | write | **no writes** |
| `run-*` (cached executables for `run`/`test`) | read + write + touch | read (`test -x`, **no `touch -c`**) | skip read, write | bypass (temp) |
| `check/ok-<key>` (post-parse check markers) | read + write | read only | skip read, write | bypass |
| `test-harnesses/<hash>/runner.tin` | reuse / write | reuse if verified, else `temp_dir` | rewrite | `temp_dir` |
| `eval-runner --reuse <dir>` | read + write | read only | skip read, write | bypass |

In `CacheMode.ReadOnly` (even when `<cache_dir>` is writable), no process may call `mkdir -p`, write partial files, write `seen-*`, run `touch -c`, or run eviction.

### 2.3 Cache Lifecycle (Size Limits, Expiration, Orphan Collection)

Because standalone `tinfold check` and `tinfold run` users may never invoke `tinfold test`, cache hygiene cannot rely solely on test-runner exit:

- **Expiration thresholds:**
  - `run-*` cached executables: 24 hours since last use (matching existing `tables/cache.tin:37-42`).
  - `check/ok-*` markers and `test-harnesses/*`: 7 days since last use.
  - Orphan partials (`*.<pid>-<clock_us>`): removed if older than 1 hour.
- **Size cap:** Soft cap of `512 MiB` per `<cache_dir>/<target>/` (configurable via `--cache-max-mb` / `TINFOLD_CACHE_MAX_MB`), pruning oldest entries first when exceeded.
- **Trigger (off the hit path):** Eviction never runs on a cache hit and never runs in `ReadOnly` or `Off` mode. On a `ReadWrite` / `Refresh` **miss**, check a tiny `<cache_dir>/<target>/.last-prune` timestamp; run bounded pruning only if more than 10 minutes have elapsed since the last prune.

---

## 3. Phase 2 — Post-Parse Successful-Check Caching

### 3.1 Lookup Point & Eligibility

Lookup runs immediately after `moduleload.load_imports_with_overlay` and `moduleload.check_cycles` (`compiler/src/driver/compile.tin:363`), right before type/borrow checking and MIR lowering.

At this exact point, the compiler already holds:
- The complete resolved `ModuleGraph` (`loaded`, `module_paths`, `mod_is_std`, `mod_internals`), after manifest resolution, `libcmd.check_clashes`, `.complete`, `.skipped-symlinks`, symlink canonicalization, `TINFOLD_NO_OVERRIDES`, `is_compiler` classification, and import authorization (`paths.tin:464-478, 529-549`).
- Every loaded module’s exact consumed source bytes in `all_sources` (`files[0..n]`).

**Eligible invocations:**
- `Command.Check` and `Command.BatchCheck`.
- `CacheMode` is `ReadWrite`, `ReadOnly`, or `Refresh` (skipping read on `Refresh`).
- Exit status `0` with **zero warnings and zero diagnostics** (silent pass).
- Bypassed for `--verify-deps` (`driver/compile.tin:171-174` verifies entire locked trees including unimported files), `ImportOptions.overlay`, and `hides_program`.
- Rejected checks (`status == 1`) are **not** cached (until transient I/O errors in `driver/modules.tin:490-493` are separated from deterministic rejections).

### 3.2 Single-Key Hashing & Marker Storage

Compute one 256-bit `check_key` (`std/sha256`) over:
1. `schema_version` (`u32`) and domain tag (`b"tinfold-check-v1"`).
2. `compiler_digest`: SHA-256 of the running compiler binary (`fs.canonical_path(b"", ...)`), computed once per process/worker lifetime.
3. All check-affecting flags and settings: `target`, `check_library`, `warn_copy`, `no_overflow_checks`, `prove_checks`, `sandbox`, `test_entry` logical identity (if any), and `--imports` whitelist rules.
4. Every loaded module `i` in deterministic order (`0..loaded.len`):
   - `loaded[i].origin`, logical path (`module_paths`), canonical path, `is_compiler`, `mod_is_std[i]`, `mod_internals[i]`, and `sha256(source_bytes_of(files[i]))` (hashed directly from `all_sources` — zero second filesystem read, zero TOCTOU race!).
5. The resolved import-edge table (`buf.imports`: `(importer_mod, target_mod, added)`).

**Hit:** If `<cache_dir>/<target>/check/ok-<check_key>` exists (regular file with valid 16-byte magic + schema header), log `tinfold: <ms> ms check cache hit` when `--verbose` and return `0` immediately!
**Miss:** Run normal type/borrow/MIR checking. On silent `exit 0` in `ReadWrite` / `Refresh`, write the 16-byte marker to a temp partial and atomically publish via `cgu_cache.move_file` (writes occur only on misses after full checking, keeping the C11 seed untouched).

---

## 4. Phase 3 — Stable Test Harnesses, Comptime-Only Checking, and Completion Verification

### 4.1 `--test-entry`, Display Path, and `batch-check` Protocol

To support named-package comptime tests and clean diagnostics without leaking cache/temp paths:

1. **Allow `--test-entry` on `check` and `batch-check`:** Update `is_complete` in `compiler/src/driver/args.tin:404` from `!(inv.cmd is Run | Build)` to `!(inv.cmd is Run | Build | Check | BatchCheck)`.
2. **Original display path (`--display-path=<path>`):** Supply the user’s original source path independently of `--test-entry` / package identity (feeding `driver/named_modules.tin:235-237` and `driver/compile.tin:220-221`). Both cached harnesses and `--fresh` temporary harnesses report the exact original file path in diagnostics and panic traces, even for unnamed projects.
3. **Extend `batch-check` frame protocol (`compiler/src/driver/batch_check.tin`):** Add an optional structured request frame carrying `(path, optional test_entry, optional display_path)` (preserving backward compatibility with existing single-path frames for `eval-runner`).
4. **Harness hashing without `runner_exe_digest`:** Do **not** include `tinfold-lib`’s executable hash in harness identity (rebuilding `tinfold-lib` for HTTP/tar changes must not invalidate test caches). The synthesized harness bytes already encode the generated test code, and the completion protocol carries an explicit `PROTOCOL_VERSION` constant.
5. **Harness placement & `--no-manifest` forwarding:**
   - Hash the synthesized harness bytes (`harness_sha256`).
   - In `ReadWrite` / `Refresh`: write to `<cache_dir>/<target>/test-harnesses/<harness_sha256>/runner.tin` (skipping rewrite if present with identical bytes).
   - In `ReadOnly`: reuse `<cache_dir>/<target>/test-harnesses/<harness_sha256>/runner.tin` if present with matching bytes; otherwise write to a private `fs.temp_dir`.
   - In `Off` (or unwritable cache): write to a private `fs.temp_dir`.
   - Always forward `--no-manifest` when `--no-manifest` was passed *or* initial discovery found no project `tinfold.json`, preventing harnesses under `<repo>/build/cache/...` from accidentally walking upward into `<repo>/tinfold.json`.
   - Route `@test(comptime)`-only files through `tinfold check` (or `batch-check`), hitting Phase 2’s post-parse check cache with zero LLVM/clang work.

### 4.2 Per-Test Completion Protocol (No Pipe Deadlocks, Works in `--interpret`)

`std/process.tin:39` (`process.Command`) exposes only `stdin`, `stdout`, and `stderr` — not arbitrary extra file descriptors. To verify every discovered runtime test actually completed without risking pipe deadlocks or stdout spoofing:

- Before executing a runtime test binary (or `--interpret` invocation), `tinfold test` creates a private report file `<run_tmp>/report.log` inside a process-private `fs.temp_dir` and passes its path to the harness via `TINFOLD_TEST_REPORT=<path>` (read by the harness only, never by user test code).
- After each test `i` finishes inside its `std/worker` recovery boundary, the harness appends one framed line `TF_TEST_V1 <i:dec> <PASS|FAIL>\n` directly to `TINFOLD_TEST_REPORT` and flushes/closes the handle.
- Because the report is a regular file (not a pipe), user code printing arbitrary volumes to stdout/stderr can never deadlock the channel and can never spoof completion records via stdout/stderr. It works identically under native execution, `--isolate`, and `--interpret`.
- **Trust boundary:** Because tests run in-process (or in a normal child process), adversarial test code could still inspect `TINFOLD_TEST_REPORT` via `std:env` and write to that path directly. This protocol protects against *accidental* stdout collisions and silent early exits (`env.exit(0)`), not hostile code (which belongs under `--interpret --sandbox`).
- After the process exits, `tinfold test` parses `<run_tmp>/report.log` and asserts that **every** expected test index appeared **exactly once** (failing on missing, duplicate, or unexpected indices — catching early `env.exit(0)` immediately).

---

## 5. Phase 4 — Early Executable Reuse for `run` and `test`

### 5.1 Extending `native.tin` Instead of Caching General `build`

General `tinfold build` caching requires restoring `<out>`, `<out>.ll`, and macOS `<out>.dSYM` (whose internal metadata embeds the executable basename, `-o foo` vs. `-o bar`) and risks interfering with `scripts/selfhost.sh`’s fixed-point verification.

Instead, Phase 4 extends the existing `program_cache.tin` / `native.tin:649` cached-executable path with an **early post-parse lookup** (at `compile.tin:363`) for:
- `tinfold run`
- `tinfold test` (default and `--isolate` — using a compiler mode/flag such as `run --prepare-only` or internal cached-executable resolution that prints the immutable cached binary path without copying `.ll` or `.dSYM`)

General `tinfold build` retains existing CGU/object caching (`cgu_cache.tin`) and never skips compilation for self-hosting fixed-point verification.

### 5.2 Exact Native Executable Key & Integrity

At `compile.tin:363`, compute `exec_key` (`std/sha256`) from:
1. Everything in `check_key` (§3.2), PLUS `shown` display path (`--display-path` / `named_modules.tin:235-237`, since DWARF and runtime panic tables embed it).
2. Complete native build identity:
   - Target, `--release`, `--release-small`, `--no-overflow-checks`, `--prove-checks`, `--mem-hooks`, `--mem-profile`, `--cpu-profile`, `--tensor-test` (`driver/link.tin:132-137`, `driver/kernels.tin:123-126`).
   - `TINFOLD_CC` / `--cc` binary identity, `cgu_queue.tin:52-58` IR options, `runtime_object.tin:119-126` compiler identity + preprocessed runtime digest, `link.tin:27-65, 86-96, 123-172` link flags/libraries, and `tensor_cache.tin:52-61, 124-127` Metal/tensor identity.
   - **SDK & linker identity:** include `cc --version`, resolved linker version, and platform SDK identity (macOS SDK path + `SDKSettings.plist` digest; Linux dynamic linker / sysroot identity). If any external linker/SDK identity cannot be established (e.g., custom wrapper scripts with opaque behavior), conservatively bypass early executable reuse and fall through to normal compilation.
3. **Eligibility:** Silent successful builds only (`status == 0`, zero warnings, no `--verify-deps`, no overlays, no `hides_program`, no `--debugger`, no `--interpret`).
4. **Immutable content-addressed storage & integrity:**
   - Store the compiled executable at `<cache_dir>/<target>/run-<exec_key>` alongside a tiny 32-byte digest sidecar `run-<exec_key>.sha256` (published executable-first, sidecar-last, never mutated in place).
   - On a hit: verify `test -x` (without `touch -c` in `ReadOnly`) **and** verify `sha256(run-<exec_key>)` matches `run-<exec_key>.sha256` before executing `<cache_dir>/<target>/run-<exec_key>` directly (for `run`, or via `tinfold test` / `tinfold test --isolate`), skipping type/borrow checking, MIR, LLVM IR, Clang codegen, and linking. Any missing sidecar, digest mismatch, or concurrent eviction degrades cleanly to a normal compile.
   - **Runtime tests always execute live** (sequentially by default; compilation is parallelized across files under the `--jobs` budget).
5. **Amortizing compiler processes (measurement-gated):** After measuring standalone startup + hashing cost across multi-file test suites, optionally extend `batch_check.tin` into a persistent `batch-prepare` worker so compiler startup, `compiler_digest`, and toolchain/SDK discovery run once per `tinfold test` invocation.

---

## 6. Phase 5 — Independent Runner Unification (`tools/runner/`) & Fast CI

Runner extraction is decoupled from Phases 1–4 so it never blocks incremental `check`/`test`:

1. **Extract `tools/runner/`** from `eval-runner/src/` (`expect.tin`, `file_cache.tin`, `reuse.tin`, `batch.tin`, `group.tin`, `platform.tin`, `proc.tin`, `runner.tin`, `types.tin`, `engine.tin`, `debugger.tin`).
2. **Keep two thin entrypoints:** `eval-runner/src/main.tin` (bootstrap gate, zero TLS/HTTP/gzip/tar) and `tools/tinfold-lib/main.tin` (`tinfold eval`, `tinfold test`, `tinfold test --evals`, plus `remote.tin`).
3. **Delete duplicated `tools/tinfold-lib/eval_cmd.tin`**, preserving both `tinfold eval` and `tinfold test --evals` entrypoints, library discovery, `--interpret` behavior, and existing `batch.tin:51` eligibility rules (with standalone fallback for non-batchable `diag_*` evals).
4. **Update all three build/packaging scripts:**
   - `eval-runner/build.sh` (`module-deps.py`, `input-key.py`, `shared-cache.py`, `--import-root "$repo/tools"`).
   - `tools/tinfold-lib/build.sh` (`--import-root "$REPO_ROOT/tools"`).
   - `scripts/release-tarball.sh:37` (add `--import-root tools` when building `tinfold-lib-release`).
5. **Fast CI execution:**
   - Mount one persistent `TINFOLD_CACHE_DIR` per target on self-hosted macOS and Docker Linux runners (`tinfold-linux-x64-shared-cache:/shared-cache`), or `actions/cache` on ephemeral runners.
   - Tier 1 (zero link): `tinfold check` + `@test(comptime)` + eligible `diag_*` evals via `batch-check`.
   - Tier 2 (native): `tinfold test` (early executable reuse + live execution) + `eval-runner` (existing `reuse.tin` + 32-case group binaries).
   - Untrusted PR jobs run with `--cache-mode=read-only`; post-merge `main` writes back with `ReadWrite`.

---

## 7. Phase 6 — Optional Extensions (Strictly Measurement-Gated)

Only pursue if Phase 0–5 benchmarks show a concrete remaining bottleneck:
- **Pre-parse check receipts** (only if the remaining 11%–33% parse/load time dominates real workflows).
- **General `tinfold build` caching** (restoring `<out>`, `<out>.ll`, and basename-aware macOS `<out>.dSYM` via copy-only immutable artifacts; explicitly bypassed for self-hosting fixed-point builds).
- **Rejected-source (`status == 1`) & warning replay caching** (after separating I/O errors from deterministic source rejections in `driver/modules.tin`).
- **Opt-in parallel runtime test execution** (once a test-isolation contract is defined).

---

## 8. Acceptance Criteria, Performance Budgets, and Regression Matrix

### 8.1 Performance & Size Acceptance Criteria (Checked Every Phase)

| Metric | Acceptance Target |
| --- | --- |
| **Cold-run regression** (`check` / `build` / `test` on empty cache) | ≤ 5% wall-clock regression vs. Phase 0 baseline |
| **Warm `tinfold check`** (Compiler / Eval runner / Hello world) | ≥ 70% faster on Compiler (≤ 162.6 ms vs. 542 ms) and Eval runner (≤ 18.3 ms vs. 61 ms) |
| **Warm `tinfold test`** (unchanged multi-file library) | Skip typecheck/MIR/LLVM/link completely; compile time near-zero, dominated by live test execution |
| **Peak RSS** | ≤ 5% increase over Phase 0 baseline on compiler self-check and full test suite |
| **Compiler binary size** | ≤ 2% growth for Phases 1–4; zero TLS/HTTP/tar symbols in `tinfold` or `tinfold-evals` |
| **Source compactness** | Net negative or minimal LOC delta in Phase 5 after deleting `eval_cmd.tin` |

Phase 0 records both **external wall-clock time** (end-to-end process invocation) and **internal `--verbose` compiler phase timings** (since the 542 ms / 61 ms / 9 ms figures above are cumulative compiler timings).

### 8.2 Differential Regression Matrix

Compare every cached invocation against a `--fresh` (`CacheMode.Off`) invocation. Exit status, user stdout, user stderr, compiler diagnostics, and the exact set of executed runtime tests must match **byte-for-byte** (normalizing *only* runner-owned wall-clock timing and cache summary counts).

| Regression Case | Required Result |
| --- | --- |
| Edit source preserving size and mtime | Cache miss |
| Retarget imported symlink while leaving old target intact | Resolves current target |
| Remove library B’s permission to import C while A still imports C | Fresh authorization rejection |
| Change `is_compiler` classification | Cache miss |
| Create empty directory colliding with a registered library | Fresh collision diagnostic |
| Remove `.complete` or add prohibited path to `.skipped-symlinks` | Fresh diagnostic |
| Modify unimported locked file under `--verify-deps` | Verification failure (`--verify-deps` bypasses cache) |
| Redirect dependency (`tinfold.local.json` / `TINFOLD_LIBS`) or toggle `TINFOLD_NO_OVERRIDES` | Rebuilds against new binding |
| Change CWD with identical relative `--lib` arguments | Resolves current canonical binding |
| Add transitive `tinfold.json` introducing conflict or cycle | Fresh conflict/cycle diagnostic |
| Make unreadable import readable again | No stale rejection (`status == 1` not cached) |
| Build/check warning-producing source twice | Identical warnings (not cached) |
| Repeat comptime-only test across PIDs (named & unnamed packages) | Phase 2 check-cache hit; original display path preserved |
| Place manifest-free harness under another project’s cache | No accidental manifest discovery (`--no-manifest` forwarded) |
| Change `TINFOLD_CC`, linker, SDK, or `--tensor-test` | Native executable invalidation |
| Run `src/main.tin` vs `./src/main.tin` | Distinct `shown` display path in panic traces |
| Rebuild `tinfold-lib` changing unrelated HTTP/tar code | Test executable cache still hits (no `runner_exe_digest`) |
| First runtime test calls `env.exit(0)` early | Missing test completions detected and reported as failure |
| User test prints `TF_TEST_V1 0 PASS` to stdout | Ignored; only private report file counts |
| Runtime test reads `std/file` fixture (edit fixture) or `std/random` | Always executes live; observes edited fixture |
| Run warm-cache test with `--interpret` | Interpreter executes and verifies completion report |
| `CacheMode.ReadOnly` on a **writable** cache directory | Identical result; zero writes, zero `seen-*`, zero `touch -c`, zero `mkdir`, zero eviction |
| CLI > env > default precedence for `--cache-mode`, `--cache-dir`, `--cache-max-mb`, `--jobs` | Matches symmetric contract; invalid values exit `2`; cache flags do not trigger interpreter `limited` flag |
| Standalone `--fresh` vs. gate `scripts/selfhost.sh --fresh` | Standalone: `CacheMode.Off`; gate: private temp cache with zero shared reuse |
| `--jobs=4` across 16 test files | Peak concurrent compiler jobs ≤ 4 |
| Truncated / corrupt marker or cache entry | Safely degrades to miss |

---

## 9. Phased Delivery Order

| Phase | Deliverable | Gate / Verification |
| --- | --- | --- |
| **0** | Baseline benchmarks (external wall-clock + `--verbose` phase timings + peak RSS + binary size for `check`, `build`, `test`, `eval-runner`) and differential test harness | Record Phase 0 numbers for wall time, phase time, RSS, binary size |
| **1** | `CacheMode` enum, symmetric CLI/env/programmatic config (`ToolSetting` ordering before `MaxSteps`), strict `ReadOnly` across all cache layers (`program_cache`, `cgu_cache`, `seen-*`), bounded eviction | Precedence + `ReadOnly`-on-writable-dir + lifecycle tests |
| **2** | Post-parse successful-check caching (`compile.tin:363` + `check/ok-<key>` marker + `batch-check`) | Phase 2 regression cases + warm `check` benchmark (≥ 70% speedup on compiler) |
| **3** | `--test-entry` for `check`/`batch-check`, `--display-path`, stable harnesses + `--no-manifest` forwarding, comptime-only checking, private-file per-test completion protocol | Comptime cache hits + display path + early `env.exit(0)` + `--interpret` tests |
| **4** | Early post-parse executable reuse for `run` and `test`/`test --isolate` (full native/SDK/linker identity, always live execution, parallel compile + sequential run; optional `batch-prepare` worker if measurements justify) | Full Phase 4 regression matrix + warm `test` benchmark |
| **5** | Independent extraction of `tools/runner/`, delete `eval_cmd.tin`, preserve `tinfold eval` & `tinfold test --evals` & `batch.tin:51` rules, update `eval-runner/build.sh`, `tools/tinfold-lib/build.sh`, and `scripts/release-tarball.sh`, shared `--jobs` budget | `scripts/selfhost.sh`, `evals/ml`, `evals/data`, release tarball build, binary size/RSS check |
| **6** | Pre-parse receipts and general `build` caching (`.ll` + basename-aware `.dSYM`, bypassed for self-hosting fixed-point), only if Phase 0–5 measurements justify them | Independent correctness proof + differential suite |
