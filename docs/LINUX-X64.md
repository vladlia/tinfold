# Linux x86_64 target

**Status:** Stages 0–5 are implemented and pass in Docker on emulated x86-64. Native x86-64, AVX-512 and gVisor are still untested. See [Implementation status](#implementation-status). The sections after it are the design as agreed, so "today" there means the revision below.

**Checked against:** `main` at `58c43f53` (2026-12-22). Code references use function names because line numbers drift. Claims marked *measured* come from compiling that revision's own LLVM IR for `x86_64-unknown-linux-gnu` with Apple Clang 21. They cover code generation only.

This document specifies first-class support for the **Linux x86_64 (`linux-x64`)** target alongside **macOS arm64 (`macos-arm64`)**, using Tinfold's existing LLVM IR + Clang native pipeline, and defines the Docker and native Linux verification gates.

## Implementation status

Run the whole gate with `scripts/docker-linux-x64.sh`. It self-hosts with every library's evals, then checks the object caches, builds and tests the language server, inspects ELF files, and repeats the linker-dependent evals with LLD.

**Not tested yet:**

- **Native x86-64.** Every run so far was in Docker on Apple Silicon. §7.1 requires a native run before a release, for signals, guard pages, unwinding, the profiler and concurrency. There is no CI job for it.
- **AVX-512.** The kernels compile, but no available machine or emulator could run them. The AVX2 kernels ran under QEMU 10 only, because Rosetta has no AVX2.
- **gVisor** (§7.4) needs a native x86-64 host.

**Where the implementation differs from the design:**

- `E0917` reports an invalid `--jobs` or `TINFOLD_JOBS`.
- `scripts/object-cache.py` replaces `scripts/tensor-cache.sh`. It checks every cache on both hosts.
- The packed FP16, FP8 and FP4 conversions, `tile` and `tile_packed` in the standard library stay at the 128-bit baseline. Only `dot4`, `axpy`, `relu` and the tensor runtime use wider tiers.
- `F32x8` and `F32x16` also compile to baseline instructions. Emitting AVX for them would make the IR depend on the target.
- The driver does not choose a linker. The system default is GNU `ld` on Ubuntu, and the gate tests LLD too.
- The call graph counts frame bytes as well as calls (§3.2). A chain above 128 KiB keeps its callers' cleanup, because it can reach the guard without recursion.
- A stack fault sent by another process stays fatal. The handler unblocks the signal before raising it again: raising it while blocked lost the signal under Rosetta.

**Resource use**, measured on Linux in Docker with 10 processors. Memory is the sum over all processes, so pages they share count more than once.

| Work | Peak memory | Processes | Temporary files | Time |
| --- | --- | --- | --- | --- |
| One-module program, debug | 223 MiB | 3 | 0.4 MiB | 1.1 s |
| One-module program, `--release` | 307 MiB | 3 | 0.4 MiB | 2.5 s |
| The compiler (several modules), debug | 1.6 GiB | 11 | 30 MiB | 4.1 s |
| The compiler, `--release` | 2.0 GiB | 11 | 31 MiB | 11.2 s |
| The compiler, `--release --jobs=2` | 660 MiB | 3 | 31 MiB | 19.8 s |
| `tinfold-lsp` with the compiler's sources open | 238 MiB | 1 | – | – |
| A program with 15 running threads | 4.8 MiB | 1 | – | – |

A sandbox with little memory should set `TINFOLD_JOBS`.

## 1. Goals, target baseline, and non-goals

### Target baseline (v1)

- **Architecture & ABI:** Little-endian LP64 **x86-64** — portable binaries use an SSE2 baseline (no `-march=native` for ordinary code) combined with runtime CPU/OS feature detection that dispatches SIMD and CPU tensor kernels to the **widest available ISA** (AVX-512 512-bit → AVX2+FMA+F16C 256-bit → SSE2 128-bit).
- **OS & libc:** Linux GNU/**glibc** (`x86_64-unknown-linux-gnu`), dynamically linked PIE executables (`-fPIE` / `-pie`), POSIX threads (`-pthread`).
- **Reference toolchain:** Clang 18 (`clang-18`, exposed as unversioned `clang` in the reference Docker image) with **LLD 18** (`-fuse-ld=lld`) as the initial reference linker and GNU `ld` as the secondary compatibility target.

### Goals

1. **Native Linux x86_64 compilation and execution:** `tinfold build` and `tinfold run` produce and run standalone 64-bit ELF executables on `linux-x64` with full parity for language semantics, ownership, concurrency, panic/unwind, catchable stack overflow (`E0607`), DWARF 4 symbolized stack traces, `--mem-hooks`, `--mem-profile`, `--cpu-profile`, and `--debugger`.
2. **Self-hosting fixed point on Linux x86_64:** `scripts/selfhost.sh --stage3` passes on `linux-x64` (C11 seed → stage1 → stage2 → stage3 debug fixed point, release2 → release3 release fixed point, `evals/bootstrap` and `evals/mainline`, `--release-small` regression coverage, formatter, lint, and diagnostics coverage).
3. **Cross-platform LLVM IR determinism:** Given identical source contents, logical source paths, compiler configuration, optimization mode, instrumentation settings, and compiler version, the compiler emits **byte-identical LLVM IR** on `macos-arm64` and `linux-x64` (no hardcoded `target triple` or `target datalayout`). Native target selection affects toolchain invocation and runtime compilation only.
4. **Symmetric target and toolchain configuration:** Target and compiler selection work consistently via CLI flags (`--target`, `--cc`), environment variables (`TINFOLD_TARGET`, `TINFOLD_CC`), and programmatic driver configuration, with isolated target/toolchain object caches.
5. **Dynamic widest-ISA SIMD & portable CPU tensor surface:** Runtime CPU/OS feature detection selects the widest supported SIMD instruction set (up to AVX-512 on x86-64 and NEON/SME2 on arm64) while keeping binaries portable down to baseline SSE2; all portable tensor configuration, storage budgeting, environment lookup, checked tensor comprehensions, and CPU execution work on `linux-x64`; explicitly requested unavailable GPU/Metal operations return `TensorErr.BackendUnavailable`.

### Non-goals (v1)

- **No C codegen backend:** Tinfold continues lowering MIR to LLVM IR and invoking Clang.
- **No 32-bit x86 (`i386`), x32, musl, Android, or static linking.**
- **No Linux GPU tensor backend (CUDA/Vulkan/ROCm):** Native Metal shaders (`lib/runtime/tensor.mm`, `*.metal`) remain macOS-only.
- **No supported macOS → Linux cross-linking or `--sysroot` in v1:** `--sysroot` is deferred. Experimental cross-compilation via a user-supplied cross-capable `--cc` wrapper is permitted, while unconfigured cross-builds are rejected with `E0915` (§2.4).

---

## 2. Target model, CLI, and configuration symmetry

### 2.1 Supported targets (data-table driven)

Target descriptors live in `compiler/src/tables/` (no hard-coded string checks):

| Target name | LLVM triple | Object format | Default compiler | Debug info |
| --- | --- | --- | --- | --- |
| `macos-arm64` | `arm64-apple-darwin` | Mach-O 64 | `cc` (Clang) | `dsymutil` → `<bin>.dSYM` (`build`), `N_OSO` (`run`) |
| `linux-x64` | `x86_64-unknown-linux-gnu` | ELF 64 (PIE) | `clang` | Embedded DWARF 4 `.debug_*` sections (no `dsymutil`) |

### 2.2 Host target detection and general environment access

To keep compiler LLVM IR byte-identical across platforms, host detection happens at runtime via intrinsics (disallowed in `comptime` evaluation):

1. **`@sys_host_target` (`tf_host_target(void)` in `lib/runtime/tinfold-rt.c`, plus seed support in `bootstrap/src/`):**
   - Returns an explicit host-target tag (`1` = `macos-arm64`, `2` = `linux-x64`, `0` = unknown host).
   - Never silently falls back to `macos-arm64` on an unknown host; an unknown host fails with `E0916` (§2.4).
   - Reports the executing binary's platform (never implicitly reads `TINFOLD_TARGET`).
2. **`@sys_env_get` and `std/env.get` (prerequisite for `TINFOLD_TARGET` / `TINFOLD_CC`):**
   - Current `lib/std/env.tin` only exposes `arg_count`, `arg`, and `exit`.
   - Add a table-driven `@sys_env_get` intrinsic, runtime adapter (`tf_env_get`), C11 seed implementation, and:
     ```tin
     @internal
     pub fun get(name: &Slice[u8]) -> ?VecBuffer[u8] ! AllocErr
     ```
   - **Exact semantics** (shared identically by seed and native runtime, operating on raw bytes including non-UTF-8 Unix environment values):
     - Variable absent → `none`.
     - Variable present with empty value → `Some(empty VecBuffer[u8])` (preserving absent vs. empty; the toolchain resolver deliberately treats empty values as unset).
     - Variable present with nonempty value → owned copy.
     - Invalid name containing NUL or `=` (or empty name) → `none` (never reads past NUL or treats `=` as a key).
     - Allocation failure → `AllocErr.OutOfMemory`.
   - Disallowed in `comptime`; requires positive bootstrap evals and mainline evals.
   - Also provides a portable path to move `TINLLM_*` environment lookups out of Metal-only runtime code. There are three today: `storage_env` (op `379`: `TINLLM_PLACE`, `TINLLM_MEMORY_BUDGET_MB`, `TINLLM_KV_HEADROOM_MB`), `quant_cache_environment` (op `372`: `TINLLM_KV_DTYPE`, `TINLLM_PREFIX_CACHE_MB`, `TINLLM_PREFIX_CACHE_TTL_S`), and `quant_progress_enabled` (`TINLLM_PROGRESS`).

### 2.3 CLI flags, environment variables, and precedence

All target/toolchain configuration flows through a single `ResolvedToolchain` resolver shared by CLI parsing and programmatic invocation:

- **CLI flags:**
  - `--target=<name>` (e.g., `--target=linux-x64`, `--target=macos-arm64`)
  - `--cc=<executable>` (e.g., `--cc=clang-18`, `--cc=/opt/llvm/bin/clang`; identifies one executable passed via NUL-separated `argv`, never a shell command string)
- **Environment variables:**
  - `TINFOLD_TARGET`
  - `TINFOLD_CC`
- **Precedence (for both target and compiler):**
  1. Explicit invocation setting (CLI flag or programmatic struct field)
  2. Environment variable (empty string treated as unset)
  3. Target-specific default (host target from `@sys_host_target`; default compiler `cc` on `macos-arm64`, `clang` on `linux-x64`)

**Edge-case rules:**

| Setting | Result |
| --- | --- |
| `TINFOLD_TARGET=""` | Host default |
| `TINFOLD_CC=""` | Target-specific default |
| `--target=` | `E0913` |
| `--cc=` | `E0901` |
| `TINFOLD_TARGET=invalid` | `E0913` |
| Invalid env var + valid explicit CLI/programmatic setting | Explicit setting wins |
| Invalid explicit setting + valid env var | Diagnostic (`E0913` / `E0901`) |
| Duplicate `--target` or `--cc` flags | `E0901` |
| Unknown host | `E0916` |

`tinfold fmt` (`parse_fmt_args` in `compiler/src/driver/args.tin`) also parses and validates `--target` so all subcommands stay consistent.

### 2.4 Cross-target policy and diagnostics

Add diagnostics to `compiler/src/diagnostics/codes.tin`, `compiler/src/diagnostics/messages.tin`, `docs/DIAGNOSTICS.md`, and `evals/mainline/tooling/` (with exact `diag_*.tin` / `.expect` fixtures and `scripts/diagnostics-coverage.sh` passing in the same commit as each diagnostic):

| Code | Condition | Exit | Message |
| --- | --- | --- | --- |
| `E0913` | Unknown target in `--target` or nonempty `TINFOLD_TARGET`, or an explicitly empty `--target=` | 2 | ``unsupported target `{t}` (expected `macos-arm64` or `linux-x64`)`` |
| `E0914` | `tinfold run` with target ≠ host target | 2 | ``cannot run target `{t}` on this host`` |
| `E0915` | `tinfold build` with target ≠ host target when no explicit `--cc` / `TINFOLD_CC` cross-toolchain is configured | 2 | ``cannot cross-build target `{t}` without `--cc` or `TINFOLD_CC` `` |
| `E0916` | Host platform is not a supported Tinfold target | 2 | `unsupported host platform` |

Also update `E0904` (currently ``could not compile and link `{t}` with `cc` ``) to be tool-independent or include the resolved compiler name, updating `evals/mainline/tooling/diag_driver_link_failed.expect` in the same change. The new flags also change the `E0901` usage text (`build_usage` in `messages.tin`), which is repeated in `docs/DIAGNOSTICS.md` and in exact fixtures under three themes: `tooling/`, `debugger/`, and `modules/import_root_missing_value.expect`.

---

## 3. LLVM IR and ABI portability (`compiler/src/llvm/`)

### 3.1 Function alignment for tagged callable headers

Callable object headers carry tags in the low 2 bits of a function pointer (`closure_sized_tag` and `closure_static_tag` in `compiler/src/mir.tin`). `closure_code` in `compiler/src/check/closure.tin` clears them with `closure_code_mask` before a call, so the mask is ordinary MIR and needs no change. arm64 code is always 4-byte aligned. x86-64 instructions can start at any byte, so the alignment has to be requested.

- **Contract:** Every function whose address can appear in a tagged callable header has a guaranteed minimum alignment of **4 bytes** (`align 4` in LLVM IR). [DECISIONS.md](DECISIONS.md) and [COMPILER.md](COMPILER.md) currently justify the tags by arm64 code alignment, so update both.
- **Implementation:** Emit `align 4` on every emitted function definition: `put_signature` in `llvm/emit.tin` (which also covers cross-CGU `available_externally` copies), `emit_one_trampoline` in `llvm/threads.tin`, `emit_main` in `llvm/entry.tin`, and any runtime callback that takes part in the tagged-pointer format.
- **Why it is still needed (measured):** Today all functions come out 16-byte aligned at `-O0`, `-O2` and `-Os`. Tinfold's IR has no `optsize` attribute, and passing `-Os` for an `.ll` input does not add one, so LLVM keeps its preferred alignment. That is a default, not a guarantee. With `optsize` added, 182 of the 246 functions in one compiler CGU are not 4-byte aligned.
- **Cost (measured):** `align 4` leaves `.text` the same size today, because the stronger default wins. It does not make `--release-small` more compact. Adding `optsize` shrinks `.text` in that CGU by about 9%, and `align 4` gives back only 0.2% of it. Adding `optsize` is a separate change that would also affect arm64, and it is safe on x86-64 only once `align 4` is in place.
- **Outlined code:** LLVM's `.cold.<n>` fragments do not inherit the alignment. They never appear in a callable header, so they are exempt from the contract and from the alignment gate (§7.3).

### 3.2 Frame pointers, stack probing, and unwind tables

`compiler/src/llvm/data.tin` (`put_common_attrs`) currently emits:
```llvm
uwtable "frame-pointer"="non-leaf" "probe-stack"="inline-asm" "stack-probe-size"="16384"
```

- **Frame pointers:** Prefer `"frame-pointer"="all"` across generated IR (preserving byte-identical IR on both targets; it adds under 0.1% to x86-64 `.text` in one compiler CGU, *measured*, and Stage 0 benchmarks its speed) so x86-64 leaf functions cannot repurpose `%rbp` as a general-purpose register while `--cpu-profile` or a stack fault inspects it.
- **Stack probing:** Keep `"probe-stack"="inline-asm" "stack-probe-size"="16384"` in IR, paired with a **32 KiB** hardware guard region on Linux (`guard_size >= 16384`, stored in `TfRtPrivate.guard_size`, §5.5).
- **Depth-bounded large-frame audit:** Audit the interaction between `callgraph.analyze`, `cannot_panic`, `needs_stack_guard` (`compiler/src/llvm/emit.tin`), `call` vs. `invoke`, and cleanup elision so a depth-bounded function with large local frames cannot hit the hardware guard after its caller's cleanup landing pad was elided.

### 3.3 Itanium EH unwinding & C ABI audit

- In `lib/runtime/tinfold-rt.c` (`tf_personality`): use `__builtin_eh_return_data_regno(0)` and `__builtin_eh_return_data_regno(1)` (resolving to `x0`/`x1` on arm64 and `rax`/`rdx` on x86-64).
- Audit `eh_read_enc` in `tf_personality` against Linux Clang-generated `.gcc_except_table` encodings (`readelf -wf`, `objdump -sj .gcc_except_table`) so unsupported DWARF pointer encodings cannot silently return `0`. Clang 21 emits an omitted LPStart, an omitted TType and ULEB128 call sites (*measured*), all of which the reader handles. Confirm the same for Clang 18.
- Extend compile-time `_Static_assert` checks in `tinfold-rt.c` for all ABI-sensitive structs/offsets (`TfTls`, `TfArena`, `TfLock`, `TfMutexHdr`) and verify narrow `i8`/`i16` returns, `_Bool` vs. `i1`, aggregate returns, callback signatures, and vector stack alignment against Clang-emitted x86-64 IR.

### 3.4 Dynamic SIMD feature detection and widest-ISA dispatch

Ordinary generated code targets baseline x86-64 (SSE2) so every compiled binary remains portable across x86-64 machines. For SIMD and CPU tensor workloads, the runtime detects the host CPU and OS capabilities once and dispatches to the **widest available instruction set**:

| Architecture | Tier hierarchy (widest → baseline) | Vector width | Key instructions |
| --- | --- | --- | --- |
| `linux-x64` | `avx512` (`AVX-512F+BW+DQ+VL`) → `avx2` (`AVX2+FMA3+F16C`) → `sse2` | 512-bit (16×`f32`) → 256-bit (8×`f32`) → 128-bit (4×`f32`) | ZMM/YMM/XMM, hardware FMA3, hardware F16C, masked tails |
| `macos-arm64` | `sme2` (optional) → `neon` | SME2 streaming tiles → 128-bit (4×`f32`) | NEON, hardware FMA, FP16 |

#### 1. Runtime CPU & OS feature detection (`@sys_cpu_features`)

- Add `u64 tf_cpu_features(void)` in `lib/runtime/tinfold-rt.c` (cached once per process) and expose it via `@sys_cpu_features` (runtime-only, disallowed in `comptime`, with seed support returning baseline features).
- **On Linux x86-64:** Query `cpuid` (`__cpuid_count`) **and** verify OS XSAVE state via `xgetbv(0)` before enabling vector tiers—preventing `SIGILL` when a hypervisor or kernel disables extended register saving:
  - `avx2`: requires `OSXSAVE` + `XCR0[2:1] == 0b11` (XMM+YMM) + CPUID `AVX`, `AVX2`, `FMA`, `F16C`.
  - `avx512`: requires `avx2` + `XCR0[7:5] == 0b111` (opmask+ZMM) + CPUID `AVX512F`, `AVX512BW`, `AVX512DQ`, `AVX512VL`.
- **On macOS arm64:** Always sets `neon` (`FMA` + `FP16`); optionally probes `SME2` via `sysctlbyname`.

#### 2. Symmetric SIMD tier configuration

Following project configuration-symmetry rules, the active SIMD tier can be inspected and capped (for testing, benchmarking, or debugging) via both environment variable and programmatic API with identical validation and precedence:

- **Programmatic API (`lib/std/simd.tin`):** `simd.active_tier()`, `simd.max_lanes()` (returns `4`, `8`, or `16`), `simd.set_tier(tier)` (cap-down only; requesting a tier unsupported by the host hardware returns a typed error and never enables unsupported instructions, making `SIGILL` impossible).
- **Environment variable:** `TINFOLD_SIMD=<auto|sse2|avx2|avx512|neon|sme2>` (read when no explicit programmatic override is active; `auto` or empty selects the widest hardware-supported tier).

**Composition with the tensor backend policy.** `std/tensor/config.configure` already selects a tensor backend per thread (`Backend.Scalar`, `Vector`, `Sme2`, `Gpu`), and `TINFOLD_TEST_TENSOR_ALLOW`, `_DENY` and `_FORCE` do so in `--tensor-test` builds. Keep that policy. The SIMD tier only decides which kernel `Backend.Vector` runs. On `linux-x64`, detection reports `Scalar | Vector`, so forcing `Sme2` or `Gpu` returns `TensorErr.BackendUnavailable` through the existing `configure` path.

#### 3. Widest-ISA codegen while preserving byte-identical IR

- **Portable C/C++ CPU tensor & vector kernels (`lib/runtime/`):** Compile specialized per-tier kernel variants inside the target's native runtime using Clang function-level target attributes (`__attribute__((target("avx2,fma,f16c")))` and `__attribute__((target("avx512f,avx512bw,avx512dq,avx512vl")))` on `__x86_64__`; NEON/SME2 on `__aarch64__`) and dispatch through a table initialized from `tf_cpu_features()`. Because these live in the native runtime rather than `.ll`, Tinfold's emitted LLVM IR remains **byte-identical** across macOS arm64 and Linux x86-64.
- **Tinfold `std/simd` & `std/tensor` wider vectors:** Extend `std/simd` and `compiler/src/llvm/simd.tin` with 256-bit (`F32x8` → `<8 x float>`, `Mask8`) and 512-bit (`F32x16` → `<16 x float>`, `Mask16`) alongside `F32x4` (`<4 x float>`), and dispatch high-level slice/tensor kernels (`dot`, `axpy`, `relu`, packed FP16/FP8/FP4 conversions) to the widest active tier (falling back cleanly to 128-bit SSE2 + `-lm` `fmaf` / `libgcc` `__extendhfsf2` when running on baseline x86-64). The imports are confirmed (*measured*): `fmaf`, `__extendhfsf2`, and at `-O0` also `__truncsfhf2`.
- **Numerical contract:** All tiers preserve NaN, infinity, signed zero, subnormal, tie-breaking, and single-rounding fused FMA semantics; pairwise/multi-accumulator reductions keep deterministic per-tier behavior verified by cross-tier parity evals.

---

## 4. Native driver, linking, and caching (`compiler/src/driver/`)

Resolve all platform/toolchain settings once into an immutable `ResolvedToolchain` struct and thread it through **every** compilation and link path: single-CGU IR (`driver/kernels.tin`), parallel CGU (`driver/cgu.tin`), CGU cache keys (`driver/cgu_cache.tin`), cached runtime (`driver/native.tin`), uncached runtime fallback in `link_native`, `--debugger` (`debugger.c`), tensor backend (`compile_runtime` and `compile_shader` in `driver/kernels.tin`, cached by `driver/tensor_cache.tin`), native link, and `dsymutil`. The names to replace are `cc`, `arch_flag`, `arch`, `strip_local`, `dead_strip` and `dsymutil` in `compiler/src/tables/wellknown.tin`, and the Metal, Objective-C and `-lc++` spellings in `compiler/src/tables/tensor.tin`.

### 4.1 Linux x64 Clang invocations

- **IR → `.o`:**
  ```sh
  <cc> --target=x86_64-unknown-linux-gnu <opt> -g -gdwarf-4 -fPIE -Wno-override-module -c -o <obj> <ir>
  ```
- **Runtime `tinfold-rt.c` → `.o`** (and `link_native` fallback):
  ```sh
  <cc> --target=x86_64-unknown-linux-gnu <opt> -fPIE -pthread \
    -fno-omit-frame-pointer -fasynchronous-unwind-tables -fstack-clash-protection \
    -DTF_MEM_HOOKS=... -DTF_MEM_PROFILE=... -DTF_CPU_PROFILE=... \
    -c -o <rt.o> tinfold-rt.c
  ```
  *(Omit `-g` on normal runtime C compilation—matching macOS—so C runtime functions do not enter the ELF DWARF index and alter user-visible Tinfold panic traces or `@stack_capture` counts. If debug info is ever emitted for a C TU such as `debugger.c`, enforce `-gdwarf-4`.)*
- **Link executable:**
  ```sh
  <cc> --target=x86_64-unknown-linux-gnu <opt> -pie -pthread -o <bin> <objs...> <rt.o> -ldl -lm
  ```
  - Skip `dsymutil` on `linux-x64` (DWARF 4 is embedded directly in the ELF executable for both `build` and `run`).
  - Release links on macOS already pass `-Wl,-x` and `-Wl,-dead_strip`. `-dead_strip` is a Mach-O linker flag, so it must not reach the Linux link.
  - Defer `-Wl,-x` and `-ffunction-sections -fdata-sections -Wl,--gc-sections` until Stage 2/5 verifies ELF DWARF `.debug_ranges` tombstone handling under release builds.

### 4.2 Target-isolated, atomic object caching

The driver keeps three kinds of cached object in `build/cache/`, or in `/tmp` when that directory is unavailable:

| Object | Key today | Published today |
| --- | --- | --- |
| CGU (`cgu-*`, `cgu_cache_path`) | XOR of hashes of the IR, optimization flag, `-arch` value and `-g` | Compiled in `/tmp`, then moved |
| Runtime (`rt-*`, `runtime_cache_path`) | XOR of hashes of the runtime sources and flags | Compiled in `/tmp`, then moved |
| Tensor runtime and shaders (`tensor-*`, `driver/tensor_cache.tin`) | Hash of the command and of the preprocessed source with its macros | Compiled beside the entry, then renamed |

The tensor cache already has the properties this port needs. Its key covers every included file, the SDK, the target and the tool version, and its rename stays within one filesystem. Bring the other two up to the same standard:

- Organize cache directories by target: `build/cache/<target>/`. `ensure_cache_dir` in `driver/cgu_cache.tin` serves all three, so it is the one place to change. The `/tmp` prefixes in `tables/cache.tin` and `tables/wellknown.tin` need the target too.
- Use ordered, length-delimited hash inputs (replacing XOR-combining of independent hashes) with **separate** CGU and runtime cache keys so runtime-only edits do not invalidate every compiled CGU:
  - **CGU key:** cache schema version + resolved target + compiler fingerprint + effective IR compile options + complete CGU LLVM IR bytes. IR is not preprocessed, so the fingerprint of the resolved C compiler must be explicit.
  - **Runtime key:** reuse `tensorcache.compile`, which keys and compiles the same preprocessed text. That covers `tinfold-rt.c`, `tinfold-dwarf.c`, `tinfold-dwarf.h` and any new header without a hand-kept list. On Linux the preprocessed input is C (`-x cpp-output`).
- **Atomic publication across filesystems (Docker fix):** Write temporary CGU and runtime `.o` files inside the **destination cache directory** with collision-resistant names (not `/tmp/tinfold-<pid>.o`), then rename within the same filesystem so concurrent `selfhost.sh` / Docker builds never observe partial objects. `store` in `driver/tensor_cache.tin` already does this. PIDs repeat across containers, so its `.<pid>` suffix is not enough when containers share a cache volume.
- **Read-only installs:** A build must work when the compiler, `lib/` and the cache are read-only and only a temporary directory is writable. A hit reads the cache and writes nothing to it. On a miss, if the cache cannot take the new object, compile to a private temporary file, link it and remove it. Never look up reusable objects in a shared `/tmp`, where another user could plant one. Tested on macOS at `58c43f53` with a read-only `build/cache/`:

  | Case | Result today |
  | --- | --- |
  | Runtime hit, including `--debugger` | Works |
  | Runtime miss | Works. The runtime is compiled again on every build |
  | CGU miss in a program with several CGUs (8,000 or more live MIR instructions) | **Fails** with `E0904`, because `wait_all_cgus` treats a failed move into the cache as a failed compile |

- **Cache and temporary locations:** Add `--cache-dir=<dir>` / `TINFOLD_CACHE_DIR` and `--temp-dir=<dir>` / `TINFOLD_TEMP_DIR`, plus matching programmatic settings, with the precedence of §2.3. The defaults stay `build/cache/` beside the library and `/tmp`. Neither location can be changed today.
- **Parallel compiles:** A program with several CGUs starts all 8 or 10 Clang processes at once, whatever the core count. Limit how many run together to the available processors, with `--jobs=<n>` / `TINFOLD_JOBS` and a programmatic setting. Never change the number of CGUs, because it is part of the emitted IR.
- `scripts/object-cache.py` checks the tensor, CGU and runtime caches on both hosts.

### 4.3 Portable tensor runtime (`lib/runtime/` & `driver/kernels.tin`)

`tf_tensor_product` is a multiplexed interface whose operations include portable environment/configuration lookup (e.g., op `379` `storage_env` used by `evals/mainline/llm/storage_policy.tin`), budgeting, quantized matrix lifecycle (`create`, `write_weights`, scales/biases, `project_cpu`, drop), and CPU execution—not just Metal GPU kernels. Blanket weak stubs returning a constant would silently corrupt handles, sizes, and env lookups.

- **Contract on `linux-x64`:**
  - Separate portable tensor policy, configuration, `storage_env`, budgeting, CPU data ownership (`QuantMatrix` lifecycle), and CPU kernels out of `lib/runtime/tensor.mm` into a portable runtime unit linked only when tensor intrinsics are used.
  - The CPU code is not in separable files today. `tensor.mm` includes about 60 headers, and many mix CPU kernels with Metal objects. The split must also replace these macOS-only dependencies in CPU paths:
    - `tensor-kernels.h` includes `<arm_neon.h>` and `<arm_sme.h>` unconditionally.
    - CPU parallelism uses libdispatch (`dispatch_apply_f` in `tensor-panels.h`, `tensor-projection.h` and `tensor-attention.h`, and `dispatch_apply` with an Objective-C block in `tensor-q4.h`). Linux needs a small pthread-based `parallel_for` that honors `projection_workers`.
    - `open_shard` in `tensor-quant.h` fails unless `fcntl(fd, F_RDAHEAD, 0)` succeeds. Linux has no `F_RDAHEAD`; use `posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM)` as a hint.
    - `detect` in `tensor.mm` uses `sysctlbyname` and always reports a GPU.
  - Keep the `TF_NO_PANELS`, `TF_NO_CHAIN` and `TF_NO_RESIDENT` specialization from `driver/kernels.tin` for the portable unit.
  - Leave Metal shader compilation (`xcrun metal`), `tensor.mm`, and `-framework Metal -framework Foundation` strictly gated to `macos-arm64`.
  - **Two link contracts** (preserving [DECISIONS.md §5](DECISIONS.md#5-self-hosting-and-native-execution)):
    - *Ordinary Tinfold program:* links only `glibc` / `libpthread` / `libdl` / `libm` / `libgcc_s` (no tensor runtime, no C++ standard library).
    - *Program using native portable tensor runtime:* prefers portable C where practical; may additionally link the C++ runtime (`libstdc++` / `libc++`) if required by shared tensor implementation code.
  - Automatic device dispatch selects CPU on Linux; device enumeration reports zero Metal devices; explicitly requested Metal/GPU execution or Metal-resident buffers return **`TensorErr.BackendUnavailable`** (already defined in `lib/std/tensor.tin`), never misclassifying backend unavailability as `OutOfMemory`.
  - Keep existing weak fallbacks (`tf_tensor_pages_alloc`, `tf_tensor_pages_release`, `tf_tensor_batching`) where their semantics are already well-defined.

---

## 5. C runtime port (`lib/runtime/tinfold-rt.c`, `debugger.c`)

Keep `tinfold-rt.c` single-TU with clean `#if defined(__APPLE__)` / `#elif defined(__linux__)` helpers (ordinary programs depend only on glibc/libpthread/libdl/libm/libgcc_s).

### 5.1 Feature macros, headers, clocks, and executable path

- Define `#define _GNU_SOURCE` before any `#include` on `__linux__`.
- Guard Darwin headers (`<mach-o/dyld.h>`, `<mach-o/getsect.h>`, `<os/lock.h>` in `tinfold-rt.c`; `<mach-o/dyld.h>`, `<mach-o/loader.h>`, `<mach-o/nlist.h>`, `<mach-o/stab.h>` in `tinfold-dwarf.c`) under `#if defined(__APPLE__)`; include `<elf.h>`, `<link.h>`, `<dlfcn.h>`, `<sys/syscall.h>`, `<linux/futex.h>` under `#elif defined(__linux__)`.
- **Clocks:** Replace `clock_gettime_nsec_np` with a portable `tf_clock_ns(clockid_t)` using POSIX `clock_gettime(CLOCK_MONOTONIC / CLOCK_PROCESS_CPUTIME_ID, &ts)` on both macOS and Linux.
- **Executable path (`tf_canonical_path`):** Replace Darwin `_NSGetExecutablePath` with `readlink("/proc/self/exe", ...)` on Linux with explicit truncation and error handling (required for compiler library discovery and self-hosting).

### 5.2 4-byte zero-initialized Linux futex lock (`TfLock`)

Preserve the 8-byte zero-initialized `TfMutexHdr` ABI (`4B lock + 4B poisoned`, no init/destroy):

- macOS: `os_unfair_lock` (`OS_UNFAIR_LOCK_INIT`).
- Linux: `_Atomic uint32_t` 3-state futex lock (`0` unlocked, `1` locked uncontended, `2` locked contended) using `syscall(SYS_futex, ..., FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE, ...)`:
  - Acquire/release memory ordering, `EINTR`/`EAGAIN` and spurious-wakeup retry loops, wake-one on contended release, poison visibility under the lock.
  - Static assertions: `sizeof(TfLock) == 4`, `_Alignof(TfLock) == 4`, `sizeof(TfMutexHdr) == 8`, `offsetof(TfMutexHdr, poisoned) == 4`, and `ATOMIC_INT_LOCK_FREE == 2`.
  - Used uniformly for `TfMutexHdr`, `arena_profile_lock`, and `tf_sigint_lock`.

### 5.3 Async-signal-safe TLS stack bounds

- On Linux, `pthread_getattr_np` allocates and parses `/proc/self/maps`, so it is **not** async-signal-safe and must never be called inside `SIGALRM`/`SIGPROF` (`cpu_sample`).
- Compute `stack_low`, `stack_high`, and `guard_addr`/`guard_size` once per thread during initialization (`tf_stack_guard_install` / `tf_thread_start`) and store them in TLS (`TfRtPrivate`). Today `pthread_get_stackaddr_np` and `pthread_get_stacksize_np` are called in three places: `tf_stack_guard_install`, `tf_dwarf_walk_frames` and `tf_dwarf_capture_raw_pcs`. The last one runs inside the profiler's signal handler.
- Declare a small internal accessor before `#include "tinfold-dwarf.c"` (or pass bounds explicitly) so `tinfold-dwarf.c` reads the cached TLS bounds without lazy initialization. If a profiler signal fires before bounds are published, record the interrupted PC and stop. Exclude protected guard pages from walkable stack bounds so a bad `%rbp` cannot trigger a nested fault in the sampler.

### 5.4 Socket-specific `SIGPIPE` suppression

Do **not** globally set `SIG_IGN` for `SIGPIPE` (preserving standard `tinfold-app | head -n 1` pipe semantics and child-process signal dispositions).

- macOS sets `SO_NOSIGPIPE` on each socket in `tf_sock_nosigpipe`. Linux has no such option, so that function compiles to nothing there and the write itself must carry the flag.
- In `tinfold-rt.c` (`tf_write_all`): on Linux, attempt `send(fd, p, n, MSG_NOSIGNAL)` and fall back to `write(fd, p, n)` when `errno == ENOTSOCK`, keeping the existing `EINTR` and partial-write loops and the SIGINT-aware poll for descriptors above 2. (If the extra syscall on file/stdout writes becomes measurable, split socket writes into a dedicated primitive.)
- In `lib/runtime/debugger.c` (`send_record`): use `send(0, ..., MSG_NOSIGNAL)` on Linux so a disconnected debugger socket triggers the intended `_exit(125)` path instead of `SIGPIPE`.

### 5.5 Hardware guard-page stack overflow (`E0607`) on Linux x86-64

**Contract:** Linux provides the same catchable stack overflow semantics as macOS—including cleanup (`defer`/`Drop`), worker/thread recovery, repeated recovery after rearm, double-panic (`E0610`) protection, and symbolized stack traces—for every thread including `main`. Silently disabling recovery on guard-setup failure is forbidden. Only faults attributable to exhaustion of the current thread's installed stack guard enter Tinfold stack-overflow recovery; unrelated segmentation faults retain native fatal-signal behavior.

1. **Guard geometry & explicit state machine (`TfRtPrivate`):**
   - Separate `guard_size` from `page_size` in `TfRtPrivate` and use `guard_size` everywhere (fault classification, initial `mprotect`, temporary unprotect, recovery rearm in `tf_panic_caught`, and teardown). Check every `mprotect` return value—never mark the guard armed if `mprotect` fails.
   - Explicit guard states: `Uninitialized → Installing → Armed ⇄ Recovering → Teardown`.
   - Size parameters on Linux x86-64: OS page size `4 KiB`, compiler probe stride `16 KiB`, hardware guard `32 KiB`, recovery reserve `64 KiB`, alternate signal stack `>= 64 KiB` (checked against `MINSIGSTKSZ` / extended register state).
2. **Main-thread stack materialization (primary design, verified in Stage 0):**
   - Linux grows the main stack lazily, so `mprotect` on unmapped pages fails with `ENOMEM`, and touching pages during materialization can itself fault.
   - Initialization sequence:
     1. Determine usable stack bounds (targeting 8 MiB, bounded by finite `RLIMIT_STACK` and existing `argv`/`env` consumption; require a documented minimum, e.g., `>= 256 KiB`).
     2. Allocate and install the alternate signal stack (`sigaltstack`).
     3. Install the fault handler (`SIGSEGV`/`SIGBUS` with `SA_ONSTACK`).
     4. Transition guard state to `Installing`.
     5. Materialize the initial stack down to the recovery reserve using a controlled architecture-specific page-by-page helper (without `MAP_FIXED`). Any fault during `Installing` takes the initialization-failure path (stderr diagnostic + non-zero exit), never entering Tinfold panic unwinding.
     6. Restore the original `%rsp`.
     7. `mprotect(guard, guard_size, PROT_NONE)` and verify success.
     8. Publish valid bounds and transition state to `Armed`.
     9. Enable profiling signals (`SIGALRM`/`SIGPROF` with `SA_ONSTACK`).
   - Stage 0 measures startup latency and RSS impact of main-stack materialization on small CLI programs.
   - *(Fallback contingency: if Stage 0's Linux kernel/container experiment finds an unresolvable obstacle to main-stack materialization, fall back to launching Tinfold's `main` on a runtime-managed `pthread` with an explicitly sized, pre-mapped stack.)*
3. **x86-64 fault trampoline & unwind contract (verified in Stage 0):**
   - Use a small architecture-specific trampoline (assembly shim with explicit `.cfi_*` directives) rather than raw `%rsp` clobbering, guaranteeing:
     - Preservation of interrupted callee-saved registers and control state needed by `_Unwind_RaiseException`.
     - Respect for the 128-byte SysV x86-64 red zone and 16-byte stack alignment (`%rsp % 16 == 8` on entry).
     - Valid CFA reconstruction across prologue faults (`call`, `push %rbp`, stack-probe loop) and body faults, staying strictly inside the unprotected recovery reserve.
     - A return address that names the faulting instruction. On arm64 the handler puts `pc + 4` in `lr`. On x86-64 the shim pushes a return address instead, and `tf_personality` subtracts 1 from it before the call-site lookup, so push `pc + 1`.
     - Zero heap allocation, DWARF init, or mutex acquisition inside the signal handler (document Linux `mprotect`-in-signal-handler dependency and verify it intentionally; preserve `errno` where applicable).
   - **Replace the arm64 prologue check.** `tf_pc_has_own_fp` scans backward from the faulting PC in 4-byte steps for arm64 encodings of `mov x29, sp`, `ret` and `b`. `collect_fault_frames` uses the answer, plus the saved `lr`, to find a caller whose frame record does not exist yet. Neither works on x86-64: instructions vary in length, so backward scanning is unsound, and there is no link register. Matching the start of the function is unsound too: with `"frame-pointer"="all"`, 9 of the 246 functions in one compiler CGU run other instructions before `push %rbp` at `-O2` and `-Os` (*measured*), because LLVM moves the prologue past an early exit. Take the first caller from the unwind tables instead. Generated functions carry `uwtable`, so `.eh_frame` gives the CFA at every instruction. After leaving the handler, `collect_fault_frames` can step once through the shim with `_Unwind_Backtrace`, then continue with the frame-pointer walk. Stage 0 confirms this for faults on `call`, on `push %rbp`, in the stack-probe loop, and in code before a delayed prologue.
   - Mask profiling signals (`SIGALRM`/`SIGPROF`) in `tf_sigsegv_handler`'s `sa_mask`.
   - CET hardware shadow-stack compatibility is documented as an explicit check before claiming CET-enforced environments.

### 5.6 CPU profiler (`cpu_sample`)

Add the Linux x86-64 `ucontext_t` branch reading `uc->uc_mcontext.gregs[REG_RIP]` and `uc->uc_mcontext.gregs[REG_RBP]`.

---

## 6. In-process ELF64 + DWARF 4 symbolizer (`lib/runtime/tinfold-dwarf.c`)

Keep the DWARF 4 parser (`.debug_abbrev`, `.debug_info`, `.debug_ranges`, `.debug_line`, `.debug_str`, `DW_TAG_inlined_subroutine`) 100% shared.

### 6.1 Generalized image index & ELF64 loader

Generalize `has_dsym` and `dsym_index` to `has_image_index` and `image_index` for directly indexed linked images, covering **macOS `.dSYM`** and **Linux ELF**. Preserve the existing **macOS `N_OSO`** function-map and per-object index path unchanged.

In `dwarf_init_locked` on `__linux__`:
0. Move the Mach-O-only code (`macho_parse_dwarf_sections`, `try_load_dsym`, `try_load_oso_stabs`) under `__APPLE__`.
1. Use `dl_iterate_phdr` (shared with `tf_init_text_bounds`) to record the main executable's PIE load bias `dlpi_addr` and all executable `PT_LOAD` (`PF_X`) segments (`[dlpi_addr + p_vaddr, dlpi_addr + p_vaddr + p_memsz)`). Lookup converts runtime PCs via `linked_pc = runtime_pc - dlpi_addr`.
2. Open `/proc/self/exe` and `mmap` read-only via `mmap_file_ro` (outside Tinfold's tracked heap).
3. Strictly validate `Elf64_Ehdr` (`EI_MAG`, `ELFCLASS64`, `ELFDATA2LSB`, `EM_X86_64`, `ET_EXEC`/`ET_DYN`, `e_shentsize`, overflow-checked section table & `.shstrtab` bounds, NUL-terminated section names, extended section numbering / compressed debug fallback).
4. Locate `.debug_abbrev`, `.debug_info`, `.debug_ranges` (optional), `.debug_line`, `.debug_str` and index them with the shared DWARF 4 decoder. Gracefully fall back to `dladdr` / `<unknown>` if debug sections are absent or unsupported.

### 6.2 x86-64 frame-pointer walker

- Frame record layout matches arm64: `next_fp = *(const uintptr_t *)fp`, `ret_addr = *(const uintptr_t *)(fp + 8)` with existing bounds, alignment, and monotonicity checks.
- Centralize return-address normalization across `collect_fault_frames`, `tf_dwarf_walk_frames`, and `tf_dwarf_capture_raw_pcs`:
  - `#if defined(__x86_64__)`: `ret_addr - 1` (never applied to the interrupted PC itself)
  - `#else`: `ret_addr - 4`
- `tinfold-dwarf.h` documents `lr - 4` and `x29` as the calling contract. Update those comments with the helper.

---

## 7. Docker verification, eval runner, and qualification

### 7.1 Docker environment (`docker/linux-x64.Dockerfile` & `scripts/docker-linux-x64.sh`)

- Base image: pinned `ubuntu:24.04` digest (`--platform=linux/amd64`), running as a **mandatory non-root user** (required by `evals/mainline/tooling/diag_fmt_write.expect` `scratch=readonly`).
- Pinned toolchain: `clang-18` (`clang` and `cc` run the native build of it, below), `lld-18`, `llvm-18`, `binutils`, `build-essential`, `libc6-dev`, `python3`, `git`, `ca-certificates`, `curl`. The qualification script prints exact `clang`, `cc`, `lld`, and `glibc` versions.
- **Native clang:** the image also holds the build machine's own `clang-18`, and `clang` runs that one with `--target=x86_64-pc-linux-gnu`. On Apple Silicon it runs without emulation, because the kernel is an ARM one, and takes about 20 times less time for a small file. Its object files are byte-identical to those of the emulated `/usr/bin/clang-18`. The image build fails if the two versions differ. The Tinfold compiler, the linker and the tested programs stay x86-64.
- **Build isolation:** Isolate `build/` in container-local volumes (or a clean Linux filesystem checkout for release verification so macOS bind mounts do not mask case-sensitivity or filesystem semantics).
- **Library evals:** `scripts/selfhost.sh` skips the `http`, `json`, `tensor` and `llm` themes unless the change touches them ([libraries.txt](../evals/mainline/libraries.txt)). Qualification must set `TINFOLD_EVAL_LIBRARIES=all`, or a Linux run can pass without testing sockets or tensors.
- Expose `TINFOLD_EVAL_TIMEOUT_MS` in `scripts/selfhost.sh` (passed on as the runner's existing `--timeout-ms`) so emulated `linux/amd64` runs on Apple Silicon can raise the 30s default without weakening native CI timeouts.
- **Two-tier verification:**
  - *Docker `linux/amd64` on Apple Silicon (emulated):* development, portability, fixed point, routine evals.
  - *Docker on native Linux x86-64:* mandatory release qualification for signals, guard pages, unwinding, profiler, and concurrency.

### 7.2 Eval organization: common vs. platform-specific evals

Evals are split cleanly into **common** evals (must pass on every supported target) and **platform-specific** evals (run only where the host target and hardware capabilities match):

```text
evals/
├── bootstrap/<theme>/                  # Common: C11 seed + all native targets
└── mainline/
    ├── <theme>/                        # Common: must pass on all supported targets
    │   ├── ast/, borrows/, closures/, ...
    │   ├── simd/                       # Portable SIMD semantics (F32x4/8/16, FP16/8/4, bounds)
    │   ├── tensor/                     # Portable CPU tensor & comprehension semantics
    │   └── tooling/                    # Cross-host CLI/driver evals (using ${HOST_TARGET})
    └── platform/                       # Platform- and hardware-specific evals
        ├── macos-arm64/                # Mach-O, .dSYM bundles, N_OSO run symbolization
        ├── metal/                      # Apple Metal GPU shaders, GPU resident buffers, Metal parity
        ├── arm64-simd/                 # arm64 NEON, SME, SME2 (e.g. M4+ / ARMv9) evals
        ├── linux-x64/                  # ELF64 PIE/ASLR DWARF, futex Mutex, main-stack E0607, MSG_NOSIGNAL
        └── x64-simd/                   # x64 SIMD detection, SSE2/AVX2/AVX-512 widest-ISA dispatch & parity
```

- **Directory-inherited `requires=` filtering:** Any `.expect` file under `evals/mainline/platform/<token>/` automatically inherits `requires=<token>`, and individual `.expect` files may specify one or more explicit `requires=<token>` lines. Capabilities are probed dynamically by hardware feature—never hard-coded to vendor or chip marketing names (so e.g. `arm64-sme2` runs on Apple M4+ or ARMv9 hosts and is skipped on M1–M3 automatically):
  - **OS+arch targets:** `macos-arm64`, `linux-x64`
  - **CPU ISA capabilities:** `x64-avx2`, `x64-avx512` (verified via `cpuid` + `xgetbv` XSAVE), `arm64-neon`, `arm64-sme`, `arm64-sme2` (verified via OS CPU-feature probes such as `hw.optional.arm.FEAT_SME*`)
  - **Apple GPU capabilities:** `metal`, `metal3` (verified against available Apple Metal GPU device feature sets)
- **Run only supported evals:** On any host, `eval-runner` runs only cases whose `requires=` tokens are satisfied, skips unsupported platform/capability cases automatically, reports `passed / skipped / failed` counts in the summary, and exits `0` when all supported evals pass. Platform-specific evals are never required on unsupported platforms. Unknown `requires=` tokens are rejected immediately.
- **Library selection:** Moving Metal cases out of `tensor/` and `llm/` also moves them out of the selection in `libraries.txt`, so they would run on every change. Add a `platform/metal` row, and rows for the other tensor suites, with the same patterns as `tensor` and `llm`. `select-libraries.py` and the runner's `--skip` both accept nested theme paths. The gate reads this file, so make the move and the new rows one commit. Skipped platform cases keep their fixtures, so `scripts/diagnostics-coverage.sh` still finds every `diag_*` case on either host.
- **Cross-host substitutions & env isolation:** Support `${HOST_TARGET}` and `${OTHER_TARGET}` in command arguments and expected diagnostic text for common `tooling/` evals (`E0913`–`E0915`, `--target`, `TINFOLD_TARGET`, `--cc`, `TINFOLD_CC`). Target-resolution fixtures clear inherited `TINFOLD_TARGET` / `TINFOLD_CC` before applying their explicit fixture environment so a host `export TINFOLD_CC=clang-18` never breaks `E0915` fixtures.

#### Platform eval suites

- **`evals/mainline/platform/linux-x64/`** (`requires=linux-x64`):
  - ELF64 PIE/ASLR DWARF 4 stack traces (`build`, `run`, `--release`, moved binary, missing debug info, no C runtime frame leakage).
  - Main-thread stack materialization & catchable `E0607` recovery (uncaught `main` → exit 3; worker catch → rearm → second catch; cleanup panic → `E0610`; reserve exhaustion → `E0610`; overflow during `--cpu-profile`; unrelated `SIGSEGV` stays fatal).
  - High-contention 4-byte futex `Mutex[T]` + poisoning + panic recovery.
  - Socket-specific `MSG_NOSIGNAL` (closed TCP socket, disconnected `--debugger` socket → exit 125, closed stdout pipe preserves `SIGPIPE`).
  - Linux `QuantMatrix` CPU lifecycle + `project_metal` returning `TensorErr.BackendUnavailable`.
- **`evals/ml/platform/x64-simd/`** (`requires=linux-x64`, plus per-case `requires=x64-avx2` / `requires=x64-avx512`):
  - Feature detection & widest-tier selection (`std/simd.active_tier()`, `max_lanes()` matches host hardware).
  - Symmetric tier capping via `TINFOLD_SIMD` and `std/simd.set_tier(...)` (downward capping succeeds; requesting an unsupported or invalid tier returns a typed error and never causes `SIGILL`).
  - Cross-tier numerical parity: runs `dot`, `axpy`, `relu`, `tile`, `tile_packed` (`f32`/`f16`/`f8`/`f4`), `fma`, and NaN/Inf/subnormal/signed-zero cases across `sse2`, `avx2` (when `requires=x64-avx2`), and `avx512` (when `requires=x64-avx512`), asserting parity across all supported tiers.
  - Unaligned offsets and tail lengths (`0, 1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33`) across 4-, 8-, and 16-lane kernels.
- **`evals/mainline/platform/macos-arm64/`** (`requires=macos-arm64`): Mach-O `.dSYM` generation, `N_OSO` `run` symbolization, and macOS-specific driver checks.
- **`evals/ml/platform/arm64-simd/`** (`requires=arm64-neon`, with per-case `requires=arm64-sme` / `requires=arm64-sme2`): arm64 NEON, SME, and SME2 detection and tier-dispatch evals.
- **`evals/mainline/platform/metal/`** (`requires=metal`, with per-case `requires=metal3`): Apple Metal GPU shader compilation, GPU resident buffers, and CPU/Metal parity (migrated from `evals/mainline/tensor/` and `evals/mainline/llm/`).

### 7.3 Qualification matrix

Must pass on Linux x86-64 (Docker + native x86-64 CI) and macOS arm64 (regression):

- **Fixed points & suites:** `scripts/bootstrap-evals.sh`, `scripts/selfhost.sh` (debug stage2/3 + release2/3 identical `.ll`, all supported `evals/bootstrap` and `evals/mainline` cases with unsupported platform-specific evals such as `requires=metal` skipped, `fmt-evals.py`, `diagnostics-coverage.sh`, `lint-sources.py`), plus `--release-small` callable-alignment regression tests.
- **Cross-host IR determinism:** `cmp` of `build/stage2/tinfold.ll` and `build/release2/tinfold.ll` generated on macOS arm64 vs. Linux x86-64 (byte-identical). Two properties this depends on hold today: `choose_count` picks the number of CGUs from program size, not host cores, and debug paths are logical (`directory: "."`). The `.ll` that `build` keeps is all CGU modules concatenated, so split it before feeding it to `clang` or `llvm-as`.
- **Binary inspection gate:**
  - `readelf -h` (ELF64 x86-64, PIE `ET_DYN`), `readelf -d` (expected dynamic deps, no Metal linkage).
  - `llvm-dwarfdump` (DWARF version 4) and `llvm-dwarfdump --verify`.
  - `readelf -wf` (valid `.eh_frame` unwind info).
  - Symbol-address alignment check on unstripped objects (`addr % 4 == 0` for all functions except `.cold.<n>` fragments) and representative disassembly check (baseline x86-64 ISA in ordinary code, plus YMM/ZMM instructions inside AVX2/AVX-512 dispatched kernel symbols).
- **Targeted Linux ABI, SIMD & runtime coverage:**
  - Callable tagging under `-O0`, `-O2`, `-Os` (direct, closures, cold, cross-CGU).
  - Stack overflow recovery (`platform/linux-x64/`): uncaught `main` `E0607`, catch → rearm → second catch, cleanup panic `E0610`, reserve exhaustion `E0610`, overflow during `--cpu-profile`, unrelated `SIGSEGV` stays fatal.
  - ELF DWARF 4 symbolization under PIE/ASLR (`build`, `run`, `--release`, moved binary, missing debug info, no C runtime frame leakage).
  - Dynamic SIMD detection & widest-ISA dispatch (`platform/x64-simd/`): `cpuid` + `xgetbv`, `TINFOLD_SIMD` + `std/simd.set_tier`, cross-tier parity across SSE2 / AVX2+FMA+F16C / AVX-512, and 4/8/16-lane tails.
  - High-contention futex `Mutex[T]` + poisoning, `SIGPIPE` on closed TCP/debugger sockets vs. closed stdout pipe, cache atomicity/isolation, and full `QuantMatrix` CPU lifecycle (`create` → `write_weights` → `project_cpu` / `project` → `project_metal` returning `TensorErr.BackendUnavailable` → drop) + `storage_policy.tin`.

### 7.4 Language server and sandboxed hosts

The planned TinStudy server runs the compiler, `tinfold-lsp` and learner programs in a sandbox with no network, an unprivileged user, a read-only toolchain and a small temporary directory. It needs Stages 0–3 only. The compiler and `tinfold-lsp` do not link the tensor runtime, and neither do programs that use no tensor intrinsics.

- **Language server gate:** `scripts/selfhost.sh` does not build `tinfold-lsp`. The Linux qualification script must run `tools/lsp/build.sh` and `tools/lsp/test_lsp.py` from Stage 2 on. The runtime calls it uses (`poll`, `readdir`, `fstatat`) are POSIX, and `tf_read_dir` already handles `DT_UNKNOWN`.
- **Debugger contract:** The `; tf.function`, `; tf.slot` and `; tf.site` comments and `@tf_debug_source` are part of the byte-identical IR, and the program still talks over a stream socket on descriptor 0. `evals/mainline/debugger/` is a common theme and must pass on Linux from Stage 3 on.
- **Read-only gate:** From Stage 2 on, build a one-CGU program, a multi-CGU program and a `--debugger` program with a filled and an empty read-only cache (§4.2).
- **gVisor experiment (Stage 0):** Run the Stage 0 stack, signal and unwinding experiments under `runsc` as well as `runc`, on a native x86-64 host. Record the `runsc` version and platform. Emulation on Apple Silicon does not answer this question. The result decides between gVisor and a microVM for the server, and does not block the Linux target. Expected order of risk, untested:
  1. Editing the saved registers in the `SIGSEGV` handler and resuming in the recovery shim on the interrupted stack.
  2. Alternate-stack state across repeated recovery. gVisor has had a bug where the handler context [wrongly reports `SS_ONSTACK`](https://github.com/gvisor/gvisor/issues/18398).
  3. Main-stack materialization, which depends on how the sandbox grows the main stack.
  4. `mprotect` from the handler.
  5. Private futexes, `/proc/self/exe` and `dl_iterate_phdr`, which are widely used by ordinary programs.
- **Resource measurements (Stage 3):** Record peak memory, process count and temporary disk use for a one-CGU build, a multi-CGU build, `tinfold-lsp` and a threaded program inside the sandbox.

---

## 8. Staged implementation plan

Each stage lands as its own focused commit (with diagnostic catalog updates in the same commit as any new diagnostic):

- **Stage 0 — Docker environment & x86-64 ABI experiments:** Add `docker/linux-x64.Dockerfile` + `scripts/docker-linux-x64.sh` and verify Clang 18 on representative Tinfold IR, function alignment, `"frame-pointer"="all"` impact, inline stack probes, FP16/FMA linkage, `.gcc_except_table` LSDA encodings, main-thread stack materialization (including startup latency/RSS), `SA_ONSTACK` delivery, the first-caller lookup from unwind tables (§5.5), and an end-to-end `.cfi_*` trampoline proof (faulting function → caller `defer` → caller owned `Drop` → worker catch → second invocation in `-O0`, `-O2`, `-Os`).
  Also run the stack, signal and unwinding experiments under gVisor (§7.4).
- **Stage 1 — Portable runtime foundations (`lib/runtime/tinfold-rt.c`, `debugger.c`, `std/env`):** Platform headers, POSIX `clock_gettime`, `/proc/self/exe` in `tf_canonical_path`, 4-byte Linux futex `TfLock`, `MSG_NOSIGNAL` socket writes (including `debugger.c`), TLS-cached stack bounds, portable EH regnos, `@sys_host_target`, `@sys_cpu_features` (`cpuid` + `xgetbv` on x86-64, NEON/sysctl on arm64), and `@sys_env_get` / `std/env.get` (seed + compiler + bootstrap/mainline evals).
- **Stage 2 — Native driver, target model, runner substitutions & ELF DWARF (`compiler/src/`, `eval-runner/`, `lib/runtime/tinfold-dwarf.c`):** Target tables, `ResolvedToolchain`, `--target`/`--cc` & `TINFOLD_TARGET`/`TINFOLD_CC` with `E0913`–`E0916` and updated `E0904` (+ `docs/DIAGNOSTICS.md`), `${HOST_TARGET}`/`${OTHER_TARGET}` + env isolation in `eval-runner`, `align 4` on functions, Linux Clang/linker pipeline, target-separated atomic caches with separate CGU/runtime keys, read-only cache support and cache, temporary-directory and job settings (§4.2), the `tinfold-lsp` build and protocol tests (§7.4), ELF64 DWARF 4 loader + `rbp` frame walker, and basic native Linux execution.
- **Stage 3 — Stack-overflow recovery & instrumentation:** Main-thread stack materialization with explicit `Uninitialized → Installing → Armed ⇄ Recovering → Teardown` guard state machine, 32 KiB `guard_size` lifecycle, `.cfi_*` x86-64 trampoline, `needs_stack_guard` large-frame audit, Linux `ucontext_t` CPU profiler (`SA_ONSTACK`), `--debugger` with `evals/mainline/debugger/`, sandbox resource measurements (§7.4), and `evals/mainline/platform/linux-x64/` recovery evals.
- **Stage 4 — Dynamic widest-ISA SIMD, portable tensor runtime & platform eval layout:** Implement `F32x8`/`F32x16`, `std/simd` tier API (`active_tier`, `max_lanes`, `set_tier`, `TINFOLD_SIMD`), per-tier AVX-512 / AVX2+FMA+F16C / SSE2 dispatched CPU tensor kernels (split out of `tensor.mm` and its headers, with a pthread replacement for libdispatch), `TensorErr.BackendUnavailable` for explicit Metal requests, `evals/mainline/platform/<target|capability>/` directory-inherited `requires=` filtering in `eval-runner`, matching `libraries.txt` rows, and the `platform/x64-simd/`, `platform/arm64-simd/`, `platform/metal/`, and `platform/macos-arm64/` eval suites.
- **Stage 5 — Full qualification & documentation:** Full `TINFOLD_EVAL_LIBRARIES=all scripts/selfhost.sh` green in Linux x86-64 Docker, native Linux x86-64 CI, and macOS arm64; binary inspection gate, `--release-small`, and cross-host IR determinism checks; update `AGENTS.md` (eval organization), `docs/DECISIONS.md` §2 (platform suites and library selection), §5 (native targets) and the callable-header alignment note, `docs/COMPILER.md`, `docs/RUNTIME.md` (its reporter reserve, thread entry and stack sections still describe the old `stack_limit` check, which the runtime now sets to 0), `docs/DIAGNOSTICS.md`, `docs/SIMD.md`, `docs/TENSOR-EXECUTION.md`, and `docs/README.md`.
