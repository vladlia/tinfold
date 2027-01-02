# Project decisions

These are the standing decisions for the Tinfold toolchain. Follow them in every change. If a change needs to break one, update this file first and get agreement.

## 1. Seed: expressive and trusting; the Tinfold compiler: complete and checking

- **Purpose of the seed:** The C11 seed in `bootstrap/` exists to compile and run the Tinfold compiler in `compiler/`. It supports the language features that let `compiler/src` be beautiful, elegant, idiomatic Tinfold, so the compiler isn't written in a cramped subset just because the seed is small.
- **The seed trusts its input.** It only has to compile **correct** programs correctly. It reports only the errors it hits while resolving and lowering: parse errors, unknown names, unknown modules and import cycles, type mismatches it can't lower, and arity. It doesn't reject programs it could otherwise lower, so it has no ownership or use-after-move tracking and no duplicate, missing-return, missing-field, `main`-signature or match-coverage checks. Memory instrumentation isn't its job either.
- **Correctness lives in the Tinfold compiler.** The full-featured compiler implements every check. When it compiles itself, those checks run over its own source, so the compiler's correctness is verified by the compiler, not by the seed.
- **Adding a feature to the seed:** Add a language feature to the seed when it makes the compiler source cleaner, such as `break`/`continue`. Implement only its accepting path, add a positive bootstrap eval, and implement the feature, including its checks, in the Tinfold compiler too.
- **The interpreter is the exception.** The seed compiles the parts of `compiler/src` that build a compiler, and [leaves out `interp/`](COMPILER.md#c11-seed). Code there can use all of Tinfold.
- **Features that don't help the compiler source** (for example `std:mem` hooks) land in the Tinfold compiler only.

## 2. Library namespaces and eval suites

Use `namespace:path` for a library import and a bare path for a file within the current program or library. The seed only needs bare paths and `std:`. The self-hosted compiler resolves external namespaces through the [library registry](LIBRARIES.md#canonical-module-identity-and-import-resolution).

The repository and installed toolchain keep the standard library in `std/` and C/Metal sources in `runtime/`. First-party external libraries live in `libs/`. The following suites exercise each part of the toolchain.

| Library | Eval suite | Contract |
| --- | --- | --- |
| — | `evals/bootstrap/` | The seed's contract: positive cases for every feature the seed supports, which is the language `compiler/src` is written in. No rejection or instrumentation cases. |
| `std/` | `evals/mainline/` | Core language, compiler, runtime, and general-purpose standard library (collections, OS/IO, concurrency, `simd`, `tensor_rt`, `http`, `json`, `test`). Always runs on every gate. |
| `libs/ml/` | `evals/ml/` | External ML and LLM inference library (`ml:tensor`, `ml:llm`, `ml:gguf`, `ml:bpe`, `ml:safetensors`). Runs automatically when ML, tensor, SIMD, or native runtime files change. |
| `libs/data/` | `evals/data/` | External relational dataflow library (`data:flow`). Runs automatically when `libs/data/` or its compiler hooks change. |
| `libs/firebase/` | `evals/firebase/` | External Firebase Authentication library (`firebase:auth`). Runs automatically when `libs/firebase/`, or the `std` crypto, base64 or JSON code under it, change. |

- The Tinfold compiler must pass `evals/bootstrap/` and `evals/mainline/` on every gate, and any optional suite selected for the change. `compiler-evals.sh` runs `bootstrap` and `mainline` by default; `--suite <name>` picks one (including `ml` or `data`).
- **Full verification.** Standalone `scripts/selfhost.sh` runs `bootstrap` and `mainline` (all language themes, `std/`, and `diag_*` cases in `mainline`), plus `scripts/diagnostics-coverage.sh`, `lint`, and `fmt` across all libraries (`std` and every library under `libs/`) and suites. Optional suites listed in [suites.txt](../evals/suites.txt) (`ml`, `data`, `firebase`) run only when the change since `origin/main` touches the suite or one of its trigger patterns. `TINFOLD_EVAL_SUITES=all` runs every suite, and `=none` skips optional ones.
- **Lightweight merge gate.** [Check the committed change](FAST-GATE.md#merge-gate-and-main-verification) with inexpensive syntax checks and only added or edited eval cases on this host. Changing shared code or infrastructure cannot escalate to full verification before merge.
- **The gate does not wait for the seed, but still needs it.** The last gate's compiler builds stage2 and release2, and the evals start on them at once. Meanwhile the seed builds stage1. The gate passes only if release2 has the LLVM IR of stage1, which makes them the same program, and stage2 has the IR that release2 emits. If they differ, everything starts again from the seed. `scripts/selfhost.sh --serial` always waits for the seed.
- **The gate reuses only what a change can't affect.** A passed eval case (debug, release, or interpret) is not run again while the compiler, runtime/toolchain (or `interpreter-gaps.txt` for interpret), runner, isolation mode, expectation, and every transitive dependency it reaches stay the same (cases using `same_as`, `toolchain=`, `scratch=`, `source_root=entry`, `env=`, toolchain selection flags, `--import-root`, `--manifest`, `--lib`, `--home`, debugger commands, or listed in `interpreter-gaps.txt` always execute live). Shared group binaries are kept under the same rule. The seed chain is skipped while its sources and results are unchanged. The runner's summary counts the reused results. `--fresh` reuses nothing, and `tinfold-evals` reuses nothing without `--reuse <directory>`.
- The seed must pass `evals/bootstrap/` only, both interpreted and compiled through C.
- **Cases share programs.** The runner builds up to 32 sources with equal arguments into one program, with a module for each source, and runs each case by selecting its `main`. A case that expects exact stderr, which can hold a whole stack trace, always has its own program. Any other case that needs one sets `isolate=true`. A group that does not build is a failure. `tinfold-evals --isolate` builds every case separately.
- **No temporary file outlives its process.** Builds write only to [their own directory](COMPILER.md#temporary-files). An eval that writes files creates a directory with `std.fs.temp_dir`, or uses `scratch=`. The gate fails when a file is left.
- **Platform cases live in `evals/mainline/platform/<token>/`** and run only where the host has the platform or capability the directory names: `macos-arm64`, `linux-x64`, `metal`, `arm64-simd` or `x64-simd`. A `requires=<token>` line in an expectation adds one more. The runner counts the skipped cases, and an unknown token is an error. Put a case there only when its behavior exists on one platform.
- `scripts/docker-linux-x64.sh` runs the Linux gate in a container: self-hosting with the selected suites (`evals/suites.txt`, or all with `--all-suites` / `TINFOLD_EVAL_SUITES=all`) and `--stage3` when compiler/runtime/seed/compiler-imported stdlib inputs changed (or `--stage3` is passed), the object caches, the language server, checks of the ELF files, and the themes that depend on the linker again with LLD, sharing immutable verified Linux artifacts and step/eval reuse caches across volumes via `/shared-cache` (bypassed with `--fresh`).
- **Verify main asynchronously.** A single runner shared by worktrees on this Mac checks the newest main commit on both platforms. A newer commit supersedes the previous run. Verification reports failures separately and never holds the merge lock.
- Add a new case to `evals/mainline/`, unless it is the positive case for a feature newly added to the seed.
- **Compiler functionality requires positive, negative, and error-message evals.** Every compiler feature or check added to `compiler/src` must introduce all three in `evals/mainline/`:
  1. **Positive evals** exercising the valid paths (including runtime behavior or traces where observable).
  2. **Negative evals** rejecting invalid uses, boundary cases, and contract violations.
  3. **Error-message evals** (`diag_*.tin` / `.expect`, blessed per [Diagnostics](DIAGNOSTICS.md) §9) locking in the exact diagnostic code, span, source excerpt, and message text for every error condition the feature introduces or routes through, with `scripts/diagnostics-coverage.sh` passing.
- **Contract gaps: eval first, then fix.** A program the Tinfold compiler accepts but that breaks a language contract is a bug. Examples: it double-frees, leaks or uses a moved value at runtime, or it reaches a diagnostic documented as unreachable. The contracts are the rules in [Ownership and Drop](MEMORY.md#ownership-and-drop), [Diagnostics](DIAGNOSTICS.md), and the other language references in `docs/`. When you find one:
  1. Add an `evals/mainline/` case that reproduces it: a negative case with the diagnostic the compiler should give (blessed per [Diagnostics](DIAGNOSTICS.md) §9), plus a positive case for the nearest valid program the fix must still accept.
  2. Fix the Tinfold compiler so the case passes, in the same change.
  3. If a gap can't be fixed in that change, record it where the contract is documented (for example the E0608 row), so no doc claims a guarantee the compiler doesn't keep. Its failing case waits in `evals/contract-gaps/`, a suite with the mainline layout that the gate does not run. Move the case into `evals/mainline/` in the change that fixes the compiler, and re-bless its expected diagnostic there. Run the pending cases with `--suite evals/contract-gaps`.

## 3. No host functions: intrinsics or library code

- The Tinfold compiler has to be able to produce standalone executables, so nothing the language or `std` exposes may rely on an interpreter-only host function.
- Platform and runtime operations are compiler intrinsics written `@name(...)` (like `@cast`, `@import`, `@mem_set_hook`), each with a defined native lowering. Everything else is ordinary library code in `std`.
- Without language globals, intrinsic state (such as the memory hook slot) lives in a static slot the compiler owns, or, once threads land, in the per-thread context (§9). Interpreters keep the same state in their evaluator.
- The legacy `host_*` builtins are gone. `std:io`, `std:fs`, `std:env` and `std:process` are library code over the `@sys_*` intrinsics. Don't add `host_*` builtins.

## 4. Language and library contracts

- **The reference decides, and the compiler follows it.** When the compiler refuses or changes a program that [the language reference](LANGUAGE.md) allows, fix the compiler, with a mainline eval first. Don't write the program or the library around it. If the reference is silent, it is a new feature: ask before adding it. If the reference is wrong, change it first, with agreement.
The [language reference](LANGUAGE.md) defines syntax and semantics. The [memory design](MEMORY.md) defines allocation scopes, ownership, storage identities, and borrow checking. The [runtime design](RUNTIME.md) defines recovery, concurrency, and instrumentation.

The compiler accepts function values, closures (§10), and static trait dispatch. The standard maps and sets use unordered flat SwissTable storage with 8-way SWAR control-byte probing for performance. [Hash maps](LANGUAGE.md#hash-maps)

## 5. Self-hosting and native execution

Full verification requires the [debug and release LLVM IR fixed points](COMPILER.md#self-hosting-fixed-point), both eval suites on the native compiler (with the libraries [selected by the change](#2-eval-suites)), and diagnostic coverage.

The native compiler emits LLVM IR with DWARF 4 debug metadata and invokes Clang as a subprocess. Its targets are `macos-arm64` and `linux-x64` ([Linux target](LINUX-X64.md)). The IR depends on the source and `--target`, never on the host. Only [`asm` blocks](ASSEMBLY.md) in `std/` differ between targets, so the compiler's own IR is byte-identical on both hosts. Other per-target code lives in the C runtime and the driver's target table. Generated programs link against the system C library only (`libSystem`, or glibc with `libm`, `libdl` and `libgcc_s`) unless they use the optional [native tensor backend](TENSOR-EXECUTION.md#current-implementation). On macOS this backend also links the system Metal and Foundation frameworks and libc++, and shader compilation happens at build time. On Linux it links libstdc++ and has no GPU. Checked tensor loops alone keep the ordinary link contract. Single-file debug info is relaxed on macOS: `tinfold build` produces `<bin>` and `<bin>.dSYM` (via `dsymutil`), while `tinfold run` reads Mach-O `N_OSO` `.o` files directly without invoking `dsymutil`. Emit no LLVM flags that assume facts the compiler has not proved. Checks and native stack traces (a frame-pointer walk plus an in-process Mach-O and ELF DWARF 4 reader) remain part of the debug and release contracts (integer overflow checks can only be disabled explicitly via `--no-overflow-checks`). [LLVM lowering](COMPILER.md#llvm-lowering)

Both compilers use the command name `tinfold`. The seed hosts the compiler, and native `run` builds and execs the program. Use the [diagnostic catalog](DIAGNOSTICS.md) for exit codes and rendering requirements.

## 6. Names live in data tables

- Don't spell out the names the compiler knows across the code. That covers keywords and directives, built-in functions, intrinsics and their signatures, primitive and built-in error types, driver flags, the module search path, and well-known library names (`main`, `std:io`, `print_bytes`, `len`, `MemEvent` and its fields, `Slice`, `VecBuffer`, `0x`).
- Each list is a table of rows holding the key data: a name plus its token kind, operation, signature shapes, type kind or variant. Code looks a name up and dispatches on the resulting enum.
- MIR refers to a built-in by its row index. The VM and the native backend map it back through the same table.
- Where each compiler keeps them:
  - **Tinfold compiler:** `compiler/src/tables.tin`, as row-filling functions plus a `Names` row, passed around as one `Tables` value.
  - **Seed:** `bootstrap/src/tables.c` (`const` tables), and the keyword table in `bootstrap/src/syntax/lexer.c`.
- Adding a built-in or intrinsic means adding a row, then handling its enum variant wherever it's lowered.

## 7. Smaller conventions

- Type declarations have a module identity. Use `pub type` and an import for qualified access to another file’s declaration. Legacy unqualified type lookup remains during the source migration. [Module namespaces](LANGUAGE.md#module-paths-and-visibility)
- Eval loggers avoid allocating, so the expected allocation IDs stay sequential. Re-entrancy suppression is tested explicitly in its own case.
- Write `compiler/src` idiomatically, using the seed's features. Refactoring older verbose code toward that style is welcome, as separate commits.
- Document a design in `docs/` before implementing it, and commit each step as its own commit.
- **Function-valued parameters go last:** data first, then options, then the function, for example `worker.run(arg, site, work)`. Calls then read naturally, and a trailing closure (§10) attaches to the last parameter.

## 8. Panics and recovery

Expected failures such as out of memory and I/O errors travel on the error channel `T ! E`, where `E` must be an `error` type (E0538). Flat `error` declarations remain 2-byte `u16` codes (`0..65535`); payload `error` declarations may carry borrow-free (except `<static>`), `<heap>`-or-value, acyclic, `DropSafe` variant data ([Payload error types](ERROR-PAYLOADS.md)). Explicit output slots (`&!Pending`, `libs/web`'s `ErrorMeta`) and caller-owned `*_pending` optionals remain supported idioms for zero-allocation edges and oversized single-boundary diagnostics. A panic traps, reports, and unwinds to a worker or thread entry boundary. Cleanup runs in reverse registration order. A double panic ends the process. [Runtime design](RUNTIME.md#panics-and-recovery)

## 9. Memory and threads

Keep allocation authority, storage identity, ownership, and borrow validity distinct. Calls select or inherit an allocation scope. A view follows the owner or arena it depends on, and arena stores require outliving borrows.

Within one thread, shared and mutable access may alias subject to invalidation checks. Text is stricter: a live `&str` rejects every write to its bytes. Cross-thread transfer requires a sendable owner or a checked scoped loan. Shared mutation uses channels, mutexes, or sequentially consistent atomics. [Memory and ownership](MEMORY.md) · [Threads and synchronization](RUNTIME.md#threads-and-synchronization)

## 10. Closures

**Status:** partly implemented (see [Language](LANGUAGE.md#closures)). [Language](LANGUAGE.md#closures) · [Memory](MEMORY.md#closure-captures) · [Lowering](COMPILER.md#4-calls-and-functions) · [Diagnostics](DIAGNOSTICS.md#841-closures) · [Eval plan](analysis/CLOSURE-EVALS.md) · [Completion plan](analysis/CLOSURE-PLAN.md)

Tinfold has closures that take parameters and capture their environment. A **non-escaping closure** (`&fun(T) -> R`) is valid only while the frame that created it is live. An **escaping closure** (`fun<heap>(T) -> R`) owns its environment on the heap and lives as long as its holder keeps it, bounded only by the borrows it captured. [Glossary](../GLOSSARY.md#functions)

- **Three function types; the parameter type decides what a function accepts.**
  - `fun(T) -> R` holds a plain function and is copyable.
  - `&fun(T) -> R` is an ordinary `&T`: a pointer to a callable object. It's copyable and can't outlive its region.
  - `fun<heap>(T) -> R` is a heap owner: move-only, and dropping it frees its environment. Like any heap owner it may hold borrows, and the existing holder rules keep it from outliving them, being returned past them, or reaching another thread with them. Without borrowed captures it can live until the program ends and move between threads.

  A literal's kind comes from the expected type. Functions are declared the same way whatever they accept.
- **Creating a closure never allocates.** A literal builds its callable object in a frame slot.
  - **Copy when storing.** Code that needs to keep a closure copies it with `closure.heap(f)`, an intrinsic-backed function that returns `fun<heap>(T) -> R ! AllocErr` and keeps the regions of `f`'s captures (not of `f`'s frame slot). Functions that store closures take `&fun` and copy inside, reporting failure through their own error type, the way `slice.from` copies into an arena.
  - **Building one yourself.** A literal written where a `fun<heap>` is expected is the same copy. It always has type `fun<heap>(T) -> R ! AllocErr`, even when it captures nothing and so can't fail, so adding or removing a capture never changes whether code compiles: `w: fun<heap>() = (|| { ... })?;`.
- **Closures kept past their iteration are `fun<heap>`.** Each evaluation of a literal reuses its frame slot, so a `&fun` kept past its loop iteration is an error (E0474) whose note points to `fun<heap>`. A `&fun` has two roots: its object slot and its capture set. Slot reuse is checked on the first, everything else on the second.
- **Captures are by value and read-only.**
  - Both kinds copy what they capture when created, never when called, and the body can't write to the copies.
  - A captured `&!` is stored as the pointer itself, never as a pointer to the local holding it. The outer borrow stays usable, and any real conflict surfaces through the closure's effects.
  - A closure never captures a move-only value. A non-escaping closure can capture an explicit borrow (`b := &buf;`) instead, the way a loop body uses an outer owner (E0412).
- **Effect summaries, not reservations.** A closure value carries its body's effect summary: which captured regions it reads, writes and invalidates, and which of its arguments it stores into captured memory.
  - **Calls:** a call through the closure applies those effects, the way a call to a named function applies its summary.
  - **Holders:** a holder carries the union of the summaries of closures it may contain.
  - **Callees:** functions record "calls parameter `p` (in the inherited scope) while holding X, passing it a borrow of Y", "calls closures reachable from parameter `p`", and "sends `p`'s captures to another thread". Callers check those facts against the closure they pass. Summaries close over closures captured by closures, by iterating to a fixed point.
  - **Scoped threads:** a closure is lent exclusively when its effects include writes, and shared otherwise.

  Closures are re-entrant: nothing limits how often or how deeply they're called.
- **Results name their storage.** Any closure result that can carry a borrow, whether a bare borrow, a struct, an optional, `any` or a closure, may borrow only storage tagged `<out>`, `<static>` or a named tag on one of the closure's own parameters, never captured memory (E0478). Closures can't return `&!T`. Results never depend on captures, so a later call can't invalidate an earlier result. Function types may carry result tags. E0427 still rejects functions whose bodies use `proven`, whose signatures have `where` clauses, or whose parameters have static-element tags, because an indirect call can't check those contracts. A call that would place an `<out>` borrow on the heap is E0438 at the caller that selected the heap, found through the callee summaries.
- **Persistent any is explicit.** Use the checked arena store and ordinary allocation error path. Implicit conversions and map insertion never promote a frame copy. See [arena snapshots](analysis/SCOPED-ANY.md).
- **Representation.**
  - Every function whose address is taken receives a hidden `ptr %env` parameter, and plain functions ignore it.
  - A callable object starts with a direct code pointer, not a table index. Code is 4-byte aligned, so the pointer's low two bits are free for tags: bit 0 says a size word follows (closure objects), and bit 1 marks a static object that is never freed. A closure object is the tagged pointer, the size word, then the captured copies.
  - A plain `fun` slot is itself a callable object. A `&fun` points at one. A `fun<heap>` owns one on the heap.
  - A call loads the header, clears the two tag bits and calls the result, passing the object's address as `%env`, with no branch and no adapters. The runtime stores code pointers too, not function indices, and passes `null` as `%env` to its plain hooks and reporter.
- **Trailing closures are syntax.** `)` followed by `|params|` and `{` starts a trailing closure in any position. `f(args) |x| { ... }` means exactly `f(args, |x| { ... })`, and a `?` or `or` after it applies to the call. In `f(x) | y` and `f() || g()`, no `{` follows the parameters, so those keep their current meaning. Evals check both forms give the same compile results.
- **Control flow stays inside.** `return` and `?` leave the closure, and `break` and `continue` can't reach a loop outside it.
- **Inlining and specialization.** A closure literal passed to a closure parameter of an `@inline` function is inlined in MIR. The functions it is forwarded to unchanged, as `sort` forwards to `introsort` and `heapsort`, are specialized once per literal. The borrow check runs before inlining, so `@inline` never changes whether a program compiles. Panic traces preserve inlined frames via DWARF 4 `DW_TAG_inlined_subroutine` metadata.
- **Inspection.** `std:inspect` reports sizes, raw bytes and where a value or its target lives (frame, static data, heap, local arena or thread arena), so evals check closure layouts and placement directly. [Inspecting values](LANGUAGE.md#inspecting-values-stdinspect)
- **Both compilers.** The seed implements the accepting path because `std` and the compiler will use closures. Every check lives in the Tinfold compiler, with positive, negative, exact-message and allocation evals.

**Why this shape?**
- **Effect summaries** reuse how the borrow checker already treats named functions. Reserving captures would reject code that the equivalent `for` loop accepts.
- **Explicit result tags** make re-entrancy free.
- **Copying when storing** keeps literals infallible. The code that decides where a closure lives does the allocation and handles its failure, as `<out>` and `slice.from` do.
- **Direct code pointers** save the table load on every indirect call and let the runtime hold callbacks without knowing the program's function table. The size word lets `closure.heap` copy through a `&fun` whose captures it can't see.
- **Not reference-counted:** reference counting and shared environments don't exist in Tinfold.

## 11. Comptime, const generics, and reflection

**Status:** designed (Stage 0 specification in [Comptime](COMPTIME.md); staged across 1A–3B). [Comptime](COMPTIME.md) · [Diagnostics](DIAGNOSTICS.md#851-comptime-const-generics-and-reflection-e07xx)

- **One keyword (`comptime`), no `const fn` color, no `#` sigils.** Ordinary functions run at compile time over checked, pre-optimization MIR when every executed operation (including `Drop.drop` and `defer`) is in the comptime allowlist, bounded by deterministic instruction, depth, scratch-memory, and expansion budgets.
- **Explicit static publication.** Static data is published explicitly via `std:meta` (`publish_slice`, `publish_value`) rather than blanket `<out>` → `<static>` retagging, rejecting `&!`, non-static borrows, linear/`Drop` owners, and callables.
- **Public `std:meta` wrappers, respecting `E0442`.** Value queries live in `std:meta` over `@meta_*` intrinsics; structural forms (`comptime if`, `comptime for`, `@fields`, `@variants`, `@field`, `@field_mut`, `@variant`) are language forms.
- **Nominal, `priv`-safe reflection.** Field/variant descriptors are opaque compiler-known bindings that never escape `comptime for`; `@field` / `@field_mut` / struct-literal `comptime for` enforce `E0469` at the lexical expansion site; `FieldInfo` always exposes `is_priv`.
- **Seed policy (§1).** The C11 seed adds only the accepting-path on-demand evaluation and static-data support needed by `compiler/src` and `std`; all rejection checks, budgets, and diagnostics (`E0701`–`E0722`) live in the Tinfold compiler.
- **Tooling ships with syntax.** Every stage that adds syntax updates `compiler/src/format/`, `compiler/src/lint/`, `compiler/src/ide/`, `tools/tree-sitter-tinfold/`, and `tools/zed/` in the same stage.

## 12. Lexeme literals (`@[...]`)

**Status:** implemented. See [Lexeme literals](LEXEME-LITERALS.md).

- **Syntax as immutable data.** `@[...]` is a primary expression producing `&<static>Slice[meta.Lexeme]` at both comptime and runtime, scanned as one opaque outer token (`TokenKind.LexemeLiteral`) with balanced `()`, `[]`, `{}` delimiters.
- **Trailing argument.** `f @[body]` and `f(x) @[body]` are ordinary calls with the literal as the final positional argument. Postfix operators apply to the call result.
- **DSL-neutral public vocabulary.** `std.meta.LexemeKind` exposes seven categories (`Word`, `Integer`, `Float`, `String`, `Punct`, `Open`, `Close`), exact undecoded source `text`, an opaque `SourceSpan`, and `joint: bool` adjacency. Single-char `Punct` + `joint` and keyword-free `Word` ensure Tinfold grammar growth never breaks embedded DSLs.
- **Span-accurate comptime diagnostics.** `meta.error_at(span, msg)` and `meta.error(msg)` are comptime-only diverging calls (`E0724`, `E0725`, `E0710` if runtime-reachable).
- **Formatting, binary size, and seed.** `tinfold fmt` preserves `@[...]` interiors verbatim; `llvm/data.tin` must not emit comptime-only lexeme blobs into runtime binaries; the C11 seed accepts the shared `std:meta` declarations and leaves literal scanning and diagnostics to the Tinfold compiler.

## 13. What every solution optimizes for

A change is ready to merge only if it meets all five goals. Correctness and the contracts above come first.

| Goal | Check |
| --- | --- |
| **Speed** | Measure a hot path before and after. No needless copies, system calls or repeated scans |
| **Low memory use** | Fixed limits, arenas and memory that is used again. No allocation per request or item where the size is known. Large buffers go back to the system |
| **Compact source** | The shortest version that is still clear. Use what `std/` has before writing a helper, and one function in place of two that nearly match. No options or layers without a user. The program stays small too |
| **Tinfold idioms** | Linear types, borrows, optionals and `match` make mistakes impossible, instead of flags, comments and checks at run time |
| **Human readability** | Plain names, short functions and comments that say why. Never shorten code by making it cryptic |

- **When two goals conflict,** measure. Prefer readable and compact code unless the measured gain in speed or memory matters to a user, and write the reason next to the code.
- **Pull requests** that add or change a hot path or a module in `std/` or `libs/` state the measured time, memory and program size, and the lines added.
- **Every library is measured against Rust.** Compare a module in `std/` or `libs/` with the established Rust library for the same job: the same answers on the same inputs, then time and memory in release builds. Next, run the profiler (`--cpu-profile`, `--mem-profile`) and optimize until the module matches the Rust library, still within the five goals. State both sets of numbers in the module's document and the pull request. If a gap stays, say how large it is and what would close it.
- **Reviews enforce this.** A violation is a finding like a bug: fix it before merging, or say in the pull request why it stays.
