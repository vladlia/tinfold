# Tinfold compiler design

The Tinfold compiler (`compiler/src`) is self-hosting: it builds itself into a standalone binary for arm64 macOS or x86-64 Linux through LLVM IR and Clang, and so does its own output. [Decisions](DECISIONS.md) · [Self-hosting](COMPILER.md#self-hosting-fixed-point) · [Native backend](COMPILER.md#driver) · [LLVM backend](COMPILER.md#llvm-lowering)

## Driver

```sh
tinfold <run|check|build|lint> [--source-root <dir>] [--color=always|never] [--release|--release-small|--debugger] [--interpret] [--sandbox] [--allow=<name>,<name>] [--max-steps=<n>] [--max-memory=<bytes>] [--max-output=<bytes>] [--record=<module>] [--from=<n>] [--count=<n>] [--until=<line>,<line>] [--expect=<state>] [--inspect=<variable>] [--no-overflow-checks] [--prove-checks=off|remove|audit] [--verbose] [--warn-copy=<bytes>] [--check-library] [--mem-hooks] [--mem-profile=summary|verbose|arena-chunks|copies|trace] [--cpu-profile=summary|folded] [-o <out>] <file.tin> [-- args]
```

- **`check`:** parses, checks and lowers to MIR, then stops. A valid program produces no output.
- **`lint`:** checks source style and complexity. [Lint options and diagnostics](DIAGNOSTICS.md#87-lint-e08xx-tinfold-lint)
- **`build`:** emits `<out>.ll`, compiles it with `-g` to an object file, and links it with the C runtime. On macOS it then runs `dsymutil <out> -o <out>.dSYM`. A Linux executable carries its own DWARF.
- **`run`:** compiles `.ll` → `.o` → `program-bin` in the [build's own temporary directory](#temporary-files), then execs it, so the program's output and exit status reach the caller unchanged. On macOS it skips `dsymutil`: the runtime follows the executable's Mach-O `N_OSO` debug map to the `.o`.
- **`build --debugger`** links the [live debugging runtime](DEBUGGER-PROTOCOL.md). It requires unoptimized execution. Combining it with either release flag gives E0901.
- **`--release`:** builds with `-O2`, leaves out the checks that [`--prove-checks`](PROOFS.md) proves, and omits embedded panic source snippets. [Release traces](RUNTIME.md#6-report-format)
- **`--release-small`:** as `--release`, but with `-Os` (~20% smaller `__text` than `-O2`).
- **`--interpret`:** with `run`, runs the program in the [interpreter](INTERPRETER.md) instead of building it. It is a prototype: a program that needs an operation it doesn't have yet stops with exit status 3. It can't be combined with `--release`, `--release-small`, `--debugger`, `--no-overflow-checks`, `--prove-checks=remove`, `--prove-checks=audit`, `--mem-hooks` or a profiler (`E0901`).
- **`--no-overflow-checks`:** opt-in flag (off by default in both debug and release) that lowers integer `+`, `-`, and `*` as wrapping arithmetic without `E0604` overflow traps. `std.num.checked_*`, division/modulo by zero (`E0605`), bounds checks (`E0601`), and stack-depth checks (`E0607`) remain intact.
- **`--prove-checks`:** looks for a proof that an index, range, `usize` arithmetic or cast check can't fail. `mir/prove.tin` runs after the other check elision and reads one function at a time. The search (`mir/prove/search.tin`) writes down each proof (`mir/prove/proof.tin`), and a check is dropped only if a separate checker accepts it (`mir/prove/check.tin`). The checker doesn't search. It has its own rules for what each instruction does (`mir/prove/meaning.tin`) and first compares the tables that both use with the program (`mir/prove/audit_tables.tin`), so a mistake in the search costs speed and not a check. `--verbose` reports refused proofs as `rejected`, which means that one of the two has a bug. [Rules of a proof](PROOFS.md)
  - **`off`:** looks for no proofs and keeps these checks. This is the default of a debug build.
  - **`remove`:** leaves the proved checks out. This is the default with `--release` and `--release-small`.
  - **`audit`:** keeps them. If one fails, the program reports it, prints `compiler bug: this check was proved unnecessary, and it failed` and aborts, so no worker can recover from it. `scripts/compiler-evals.sh --audit-proofs` runs a suite this way.
- **`--verbose`:** logs each phase with milliseconds since start. [Self-hosting](COMPILER.md#self-hosting-fixed-point)
- **`--warn-copy=<bytes>`:** sets the most bytes that a copy may have without a [warning](DIAGNOSTICS.md#89-warnings). The default is 256, and 0 turns the warning off.
- **`--check-library`:** also checks the library functions that the program doesn't use. Without it, a mistake in one of them shows up only in a program that uses it. `scripts/check-library.sh` checks the whole library this way, and the gate runs it.
- **`--mem-hooks`:** enables `std.mem.set_hook` / `clear_hook` at runtime; without it, hook calls are compiled out with zero overhead. [Memory hooks](RUNTIME.md#allocation-hooks-and-profiling)
- **`--mem-profile[=summary|verbose|arena-chunks|copies|trace]`:** instruments the generated program. `summary` prints memory event totals and execution time, `verbose` also logs each event, and `arena-chunks` prints the distribution of peak backing chunks by arena declaration. `copies` ranks source locations by the bytes they copy. `trace` writes an address-bearing binary trace to the file named by `TINFOLD_MEM_TRACE`. A bare `--mem-profile` selects `summary`. [Memory profiling](RUNTIME.md#profilers)
- **`--cpu-profile[=summary|folded]`:** samples native stacks (`SA_SIGINFO` `ucontext_t` `__pc` + `__fp`) at 1000 Hz using both wall-clock (`ITIMER_REAL`) and CPU (`ITIMER_PROF`) timers, symbolizes recorded PCs at exit via the in-process DWARF 4 reader, and prints an aligned summary table or FlameGraph folded stacks to `stderr`. [Profiling](RUNTIME.md#profilers)
- **Exit codes:** 0 for success, 1 for rejected source, 2 for a driver or tool failure, and 3 for a panic no worker caught.

## Source formatting

`tinfold fmt [--check] [--color=always|never] [--] <file>...`
formats each named source independently. By default it replaces only files whose
bytes change. `--check` reports each file that needs formatting and leaves its
bytes intact. Exit status 1 covers formatting drift in check mode and invalid
syntax. Exit status 2 covers usage, I/O and internal errors. A batch returns the
highest status. In-place formatting follows symbolic links to their targets and
keeps the target file’s permission bits.

The formatter uses four spaces per indentation level and LF line endings
outside literals and comments. Nonempty output ends in one newline.
Nonempty blocks and declaration bodies put each statement or member on its own
line. Empty braces stay compact and `else` shares the closing brace's line.
Consecutive imports form a group. Top-level declarations are separated by a
blank line and function attributes each take a line.

Struct and enum variant literals put each field on its own line, including in
nested literals. The formatter adds a trailing comma after the last field.
Lists of arguments, parameters, generic items and array elements
stay inline when they fit the 120-column target. Longer lists break after the
opening delimiter and at each item, with the closing delimiter aligned to the
group's indentation. Existing trailing commas stay in place. Operators and
delimiters follow their syntactic roles. Formatting preserves token spelling,
comment text, declaration order and legacy syntax. Repeated formatting produces
identical bytes.

## Source layout

| Module | Role |
| --- | --- |
| `main.tin`, `driver/args.tin`, `driver/compile.tin`, `driver/checks.tin`, `driver/engine.tin`, `driver/finish.tin`, `driver/modules.tin`, `driver/native.tin` | CLI, compile pipeline, module resolution, and native linking and execution |
| `arena_sizes.tin` | Compiler-only chunk sizing for phase arenas |
| `tables.tin`, `tables/rows.tin`, `tables/capabilities.tin`, `tables/wellknown.tin`, `tables/protocols.tin` | Every name and limit: keywords, builtins and intrinsics, primitives, error types, panic codes, commands, flags, search paths, tool names and capacities |
| `syntax/lexer.tin`, `syntax/token.tin` | Tokens; the keyword table drives it |
| `syntax/parser.tin`, `syntax/body.tin`, `syntax/types.tin`, `syntax/declarations.tin` | Top-level declarations and the recursive grammar for types, statements, and expressions |
| `syntax/quoted.tin` | String, byte, byte string and character literals, their escapes, and telling a character from a loop label |
| `syntax/grammar.tin`, `syntax/arguments.tin`, `syntax/literal_expr.tin`, `syntax/branches.tin` | Recursive parser entry points, call arguments, literals, patterns and branches |
| `syntax/flow_parse.tin`, `syntax/flow_atoms.tin`, `syntax/flow_check*.tin` | Flow declarations, rule binding, purity and Tarjan stratification |
| `driver/flows.tin`, `driver/flow_sites.tin`, `syntax/flow_expand.tin`, `syntax/flow_rule*.tin`, `syntax/flow_text.tin` | Flow expansion in the defining module, join planning and original source locations |
| `syntax/flow_dred.tin`, `syntax/flow_aggregate.tin`, `syntax/flow_indexes.tin`, `syntax/flow_index_requests.tin` | Recursive retractions, group updates and index selection |
| `syntax/flow_transitive.tin` | Structural recognition of binary transitive closure and runtime selection of dense graph evaluation |
| `mir/flow_purity.tin`, `mir/flow_mode.tin` | Resolved rule and query call graphs, append-only specialization |
| `libs/data/flow.tin`, `libs/data/flow/` (repository root) | B+ tree storage, secondary indexes, signed deltas, aggregate journals and step publication |
| `check/flow.tin`, `check/flow_query.tin`, `check/struct_layout.tin` | Inline row resolution, row layout, key validation and Flow API checks |
| `driver/fmt.tin`, `format/` | Standalone source validation and formatting |
| `syntax/ast.tin`, `syntax/astdecl.tin`, `syntax/asttype.tin` | Syntax tree nodes and type references |
| `check/lower.tin`, `check/lowering.tin`, `check/used.tin` | Name and type checking, ownership and moves, match coverage, type layouts, and lowering to MIR |
| `check/registration.tin`, `check/typeargs.tin`, `check/instances.tin` | Nominal declarations, type arguments and generic instantiations |
| `check/coerce.tin`, `check/callvalues.tin`, `check/operators.tin`, `check/conditions.tin` | Conversions, callable values, operators and conditional bindings |
| `check/fields.tin`, `check/addresses.tin`, `check/indexing.tin`, `check/arrays.tin` | Field access, borrows, indexing, slicing and array literals |
| `check/defaults.tin` | Validate and initialize live buffer elements, including inline mutex payloads |
| `check/system.tin`, `check/buffers.tin`, `check/atomics.tin`, `check/syncops.tin` | System, memory and concurrency intrinsics |
| `check/functions.tin`, `check/emit.tin`, `check/publish.tin`, `check/slots.tin`, `check/lookup.tin`, `check/intern.tin` | The start and end of a function body, MIR emission, the copy of finished code to the program, frame slots, name lookup, and type interning |
| `borrow/` | Borrow facts, call summaries, CFG liveness, reaching origins, writes under live text (`borrow/text.tin`, `borrow/pointers.tin`) and diagnostics |
| `mir.tin`, `mir/cells.tin`, `mir/ops.tin`, `ops.tin`, `mir/panics.tin`, `mir/reachable.tin` | MIR instructions and their packed cells, operators, panic behavior, and removal of unreachable instructions |
| `llvm/emit.tin`, `llvm/initialization.tin` | LLVM IR instructions, slot initialization, and function emission: a block per MIR instruction, functions with one alloca per slot, `@main` |
| `llvm/builder.tin`, `llvm/memory.tin` | IR builder state, SSA values, labels and blocks; slot addresses, loads, stores, integer and overflow primitives |
| `llvm/dwarf.tin` | DWARF 4 debug metadata (`!DICompileUnit`, `!DIFile`, `!DISubprogram`, deduplicated `!DILocation`) for native stack symbolization |
| `llvm/values.tin`, `llvm/heap.tin`, `llvm/allocation.tin`, `llvm/closures.tin`, `llvm/calls.tin`, `llvm/sys.tin`, `llvm/panic.tin` | Value, slice and heap, allocation, closure object, call and intrinsic, and panic and trap instructions |
| `llvm/simd.tin`, `llvm/packed.tin` | SIMD arithmetic, mask selection, lane broadcasts and packed float expansion |
| `llvm/data.tin`, `llvm/intrinsics.tin`, `llvm/text.tin` | Module-level IR (runtime declarations, rodata, trap templates, function and name tables) and IR text primitives |
| `diagnostics/sites.tin` | Packed source locations for traps and instrumented memory-observation sites |
| `diagnostics/codes.tin`, `diagnostics/diagnostic.tin`, `diagnostics/messages.tin`, `diagnostics/flow_messages.tin`, `diagnostics/meta_messages.tin`, `diagnostics/text_messages.tin`, `diagnostics/template.tin`, `diagnostics/format.tin`, `diagnostics/render.tin` | Diagnostic codes, message text and rendering, with source excerpts and color |
| `runtime/tinfold-rt.c` and the files it includes: `tinfold-os.h`, `tinfold-stack.h`, `tinfold-simd.h`, `tinfold-dwarf.c`, `tinfold-dwarf.h` | C runtime (system C library only): heap with headers, memory hooks, the trap (report, frame-pointer walk, Mach-O or ELF DWARF 4 trace, reporter), stack guard, SIMD tiers, file and argument access, spawn and exec |

### Eval runner source layout

[tools/runner](../tools/runner/) contains the shared expectation parser, discovery, diagnostic batching, native group builds, interpreter support, debugger transport, scheduling and reuse. The gate starts at [eval-runner/src/main.tin](../eval-runner/src/main.tin). [tinfold-lib](../tools/tinfold-lib/main.tin) handles library commands and the [library eval interface](LIBRARIES.md#64-per-library-evals-directories-tinfold-eval). Both builds use the `tools` and `compiler/src` import roots. Keep remote fetching and archive handling in `tinfold-lib` so the bootstrap gate stays independent.

The gate uses the same target-specific compiler cache as its eval workers. A trusted persistent runner can set `TINFOLD_SHARED_CACHE` to reuse the `objects` subdirectory. An explicit `TINFOLD_CACHE_DIR` takes precedence. Give untrusted jobs a read-only mount of trusted artifacts and set `TINFOLD_CACHE_MODE=read-only`. The mode alone does not restrict code executed by a fixture.

## Language support and checks

The [language reference](LANGUAGE.md) describes the accepted syntax and semantics. The compiler checks moves and cleanup obligations, derives function summaries for borrow invalidation and escapes, checks match coverage and type layouts, and lowers valid programs to MIR. [Ownership](MEMORY.md#ownership-and-drop) · [Borrow checking](MEMORY.md#borrow-checking) · [Diagnostics](DIAGNOSTICS.md)

**Library functions are checked on demand.** The checker lowers every function of the program itself. A standard or external library function without type parameters is lowered only when a call or a function address in lowered code leads to it (`check/used.tin`), as generic functions and methods are. The signatures, types, constants and implementations of each loaded module are always checked.

The parser and checker use static trait dispatch to keep recursive calls across files free of import cycles. The body parser implements `BodyGrammar` for expressions and blocks. The checker implements `Lowering` for expressions, value types and constants.

Conditional lowering shares the move snapshots and fallthrough join between `if` and `if let`. The optional binding is scoped to the true arm and has its own cleanup. Intrinsic lowering shares fixed arity and operand checks within each operation family. Generic functions and trait methods share instance reservation while retaining their own cache keys and signature checks.

Each nested function instance owns one set of lowering scratch buffers. Generic functions and trait methods use the same cleanup path and register a signature before lowering its body so recursive calls can find the instance.

While normal defers run for a return, a pending owned result has an unwind-only cleanup. Normal execution keeps the result for the caller and never enters a normal-return cleanup rung for it.

After ownership checks and drop-flag specialization, the MIR pipeline removes instructions unreachable from a function's entry. The walk follows ordinary and panic-unwind edges. It prunes a function only when a surviving instruction requires a stack-overflow guard in every instrumentation mode. Surviving instructions keep their source spans and receive remapped branch targets before IR emission.

Call lowering reserves its argument range in the shared MIR buffer before lowering operands. Nested calls append their own ranges, and the enclosing call fills its reserved entries by index.

Passes use an empty slice for absent reachability masks and line indexes. The move-state join for a conditional or match takes its first snapshot from the first arm that falls through.

Block lowering runs cleanup only when the block registered a defer. Destructor resolution checks a struct's implementation once and uses the same element-coverage rules for both lookup and cleanup eligibility.

## Known limits

- **Two targets:** `macos-arm64` and `linux-x64`. A build targets its host unless `--target` or `TINFOLD_TARGET` names the other one, which needs a C compiler that can cross-compile (`--cc`, `TINFOLD_CC`). [tables/target.tin](../compiler/src/tables/target.tin) holds everything that differs: flags, libraries, debug bundles and the tensor runtime. The emitted IR depends on the source and `--target`, never on the host. Only an [`asm` block](ASSEMBLY.md) in `std/` differs between targets, so the compiler's own IR is byte-identical on both hosts. Other code for one instruction set belongs in `runtime`. [Linux target](LINUX-X64.md)
- **Build settings:** `--cache-dir`, `--temp-dir` and `--jobs` choose the object cache, the directory for temporary files and how many Clang processes run at once. Each has an environment variable (`TINFOLD_CACHE_DIR`, `TINFOLD_TEMP_DIR`, `TINFOLD_JOBS`) that the flag overrides.
- **Code quality:** there is no register allocation. Every MIR operation loads its operands from the frame and stores its result back.
- **Policy and runtime limits:** compiler AST, type, MIR, source, site, and IR buffers grow dynamically via `std:vec`; only diagnostic rendering, subprocess argv, and runtime stack-trace caps remain fixed in `tables.tin`.
- **Cost of unwinding:** a three-instruction check follows every call and panicking instruction, and each `defer` adds a cleanup block. The compiler binary grew about 30% from it. A deferred call may only name what is declared before the `defer`.

## Cache controls

Set these flags before the source path. Explicit settings override nonempty environment variables. Programs use `toolchain.set`, then `toolchain.add_environment` and `toolchain.resolve` with the same values. Invalid modes, duplicate flags and invalid sizes are usage errors.

| Flag | Environment | ToolSetting | Default |
| --- | --- | --- | --- |
| `--cache-mode=` | `TINFOLD_CACHE_MODE` | `CacheMode` | `read-write` |
| `--cache-max-mb=` | `TINFOLD_CACHE_MAX_MB` | `CacheMaxMb` | 512 MiB per target |
| `--cache-dir=` | `TINFOLD_CACHE_DIR` | `CacheDir` | `build/cache` under the toolchain home |
| `--jobs=` | `TINFOLD_JOBS` | `Jobs` | CPU count |

- `read-write` uses hits and publishes completed artifacts.
- `read-only` uses hits without touching the cache. Misses build privately.
- `refresh` rebuilds and publishes without reusing prior results.
- `off` or `--fresh` bypasses cache reads and writes. The separate shell gate's `--fresh` uses a new private cache for that run.

These controls cover successful checks, runtime and tensor objects, compiled modules, seen markers and linked programs. The test and eval tools forward them. The eval runner also applies the mode to its optional `--reuse` results and group programs. Parallel eval workers limit each compiler to one job. Under read-only or off, a fixture overriding the cache mode receives a private cache.

Compiled objects and linked programs have a 32-byte SHA-256 sidecar. Missing or mismatched digests force a miss. For size eviction, the first sweep removes the object digest and renews the object timestamp. This gives a linker that already selected the object time to finish before a later sweep deletes the file.

After publication, a timestamp in `.last-prune` limits maintenance to about once per ten minutes. A new target directory starts the timer without a scan. A sweep removes up to 256 recognized files. Programs expire after one day, unfinished files after one hour, and check markers and test harness sources after seven days. A read-write program or check hit renews its timestamp. The soft size limit evicts older files first and spares files younger than one minute. Zero disables size eviction. The eval runner's separate reuse directory keeps its own retention policy.

## Successful checks

For ordinary projects, `check` and `batch-check` load the manifest, authorize imports, parse every source and check cycles on each request. A matching 16-byte marker in `<cache-dir>/<target>/check/ok-<sha256>` lets the driver skip type checking, borrow checking and MIR work. Use `--verbose` to see `check cache hit`. The worker reports time from the start of each request.

The key includes the compiler executable digest, target, check settings, import rules, logical and physical module paths, privileges, resolved import edges and digests of the source bytes consumed by the parser. A worker hashes the executable once at startup. Any source change, including a comment, requires a full check. Only silent successes publish markers. Dependency verification, overlays and hidden programs bypass the cache. The seed-built compiler runs full checks because the seed lacks the types used by SHA-256.

For compiler sources with direct imports under fixed roots, the driver also saves a sealed dependency list. If the entry, settings, canonical dependency paths and source digests still match a successful check, it can skip parsing too. Aliases, extra roots and named packages disable this shortcut.

Use a trusted cache directory. The marker validates the format and version. A writer with access to the directory could forge a success.

### Generated test entries

`--test-entry <original>` registers a generated entry with the original file's module identity in a named package. `--display-path=<original>` independently sets its diagnostic and panic path. Both work with `run`, `build`, `check` and `batch-check`. Programs can set `ImportOptions.test_entry` and `ImportOptions.entry_name` directly.

The batch worker sends `OK` when ready. Each request begins with the little-endian 32-bit byte length of its body. The body is either a single path or three fields separated by two NUL bytes, in order of source path, test entry and display path. Empty optional fields inherit worker defaults. Overrides last for one request. Responses remain a one-byte status, little-endian 32-bit diagnostic length and the diagnostic bytes.

## Kept programs

After resolving and parsing a native `run`, the driver extends the [check key](#successful-checks) with the display path, native options, target libraries, C driver and linker identity, SDK or dynamic loader, and preprocessed C runtime. The preprocessor runs alongside toolchain discovery when the job budget allows. A miss can use that same preprocessed text for compilation. An unknown toolchain, debugger, interpreter, dependency verification, overlay or hidden program bypasses early reuse. General `build` still generates its normal outputs.

Only a silent successful compilation with persistent program objects can publish a binary. The driver publishes `run-<sha256>` first and its 32-byte `.sha256` sidecar last, using temporary names and atomic renames. A hit requires execute permission and a matching digest. It skips checking, MIR, LLVM generation and linking. `run` executes with the current guest arguments. Digests detect damage. Anyone able to replace both a binary and its digest controls code execution, so use a trusted cache.

Two optional files improve reuse on specific paths.

- A one-byte `.mask` hint records the tensor families selected by MIR. The driver expands the corresponding host and Metal sources again and incorporates their digests and options before looking up the program.
- A `.link` index maps a link command over cached objects to a program key. A source edit that leaves the objects identical still goes through checking and lowering. The driver verifies the index checksum and the selected executable before reusing it. A missing or damaged index falls back to linking.

## Temporary files

Each ordinary `build` and `run` creates `<temp-dir>/tinfold-<pid>-<time>/`, readable only by the user, and writes its temporary files there. Nothing may stay behind:

- `std.fs.temp_dir` creates the directory and starts a detached process that waits for the owner to end, by any cause, and then removes the directory. `run` replaces the compiler with the program under the same process number, so the directory lasts as long as the program.
- A directory that can't be created gives E0903.
- `scripts/selfhost.sh` gives its builds and evals an empty temporary directory and fails if anything is left in it.

The test runner uses internal `run --prepare-test <path>` with a private output path. Its sibling `<path>.work` retains debug-map objects until the parent finishes executing tests. The parent owns both paths and removes them with its temporary directory. A cache hit pins the binary with a hard link or copies it across filesystems and in read-only mode.

A program's directory of its own also keeps `run` fast: macOS scans a new executable for longer when its directory holds many entries.

## C11 seed

The seed supports the language constructs used by `compiler/src`. It trusts its input. Source loading, parsing, and lowering can report errors they encounter, while the Tinfold compiler owns language correctness checks such as ownership, borrow validity, and stable source diagnostics. [Project decisions](DECISIONS.md)

The seed parses an imported module without its function bodies, and lowers a function only when lowered code refers to it. It leaves out a declaration whose types it doesn't have, such as one that takes an `i64` or `f64`. That lets the compiler import a module such as `std:str` for the part it uses.

**The seed leaves out the interpreter.** `driver/engine.tin` calls it only `if @has_feature("floats")`, which the seed doesn't have. So stage 0 rejects `--interpret`, and `interp/` can use features beyond the seed's. Stage 0 has every feature, so stage 1 has the interpreter.

`where` clauses and `<s>` storage names are parsed and ignored. A tuple is a struct with fields `0`, `1` and so on, and `char` is a `u32`, which `std:fmt` therefore prints as a number.

The seed interprets typed MIR, preserves target byte order and alignment, and models borrows with evaluator storage identities and offsets. Its accepting paths include consuming struct patterns. The seed schedules automatic destruction alongside explicit defers, in reverse registration order. Frame flags skip cleanup after a move. Explicit and automatic drops share per-type MIR functions for handwritten destructors, aggregates, buffers and heap closures. The seed uses interpreter storage for buffers regardless of allocation scope. Only the native compiler checks ownership and implements panic unwinding. [Ownership](MEMORY.md#ownership-and-drop)

The seed's closures keep the language's accepting paths but use the seed's own layout. A `&fun` or `fun<heap>` is a seed pointer (a storage identity and an offset) to a callable object: a function index, a size word, then the captured copies. A body loads its captures from its object on entry. A closure captures only from the function that contains the literal, not from one further out. `CallObject` passes the object first when the callee is a closure body, `ClosureHeap` copies an object into a heap block, and `Drop.drop` of a `fun<heap>`, or of a struct holding one, frees the block. [Closures](LANGUAGE.md#closures)

| Path | Responsibility |
| --- | --- |
| `bootstrap/build.sh` | Standalone POSIX C11 builder producing `build/seed/tinfold` |
| `bootstrap/src/main.c`, `seed.h`, `arena.c`, `intern.c`, `os.c` | CLI, three-tier bump arenas, string interning, OS wrappers |
| `bootstrap/src/syntax/` | Lexer, parser, tokens, AST, and source spans |
| `bootstrap/src/check/` | Module loading, name and type resolution, comptime, traits, and MIR lowering |
| `bootstrap/src/layout.h`, `layout.c`, `mir.h` | Target layout and MIR representation |
| `bootstrap/src/eval/` | Hosted MIR evaluation, memory, and runtime adapters |
| `bootstrap/src/native/` | C emitter, runtime prelude, and parallel `cc` build driver |
| `bootstrap/src/tables.h`, `tables.c` | Language and toolchain tables shared by the seed frontend |

## Self-hosting fixed point

`tinfold build --emit-ir -o program.ll main.tin` writes only the IR that a normal build saves beside its executable. It skips native compilation and linking. For large programs this is a deterministic concatenation of LLVM modules for comparison. It cannot be used with `--debugger`.

Small direct verification plans on hosts with at least ten logical CPUs build a fresh release stage 1 and compare its IR with a second emission by that compiler. Stage 1 drives all selected modes, including debug and interpretation. Stage 0 builds the debug runner tools. Both targets can run concurrently in disposable checkouts. This applies to at most 18 mainline case/mode pairs and only source, runner, library, planner and diagnostic coverage jobs. Explicit job budgets, full index refreshes, feature checks, LLD and compiler, runtime or bootstrap changes keep the standard schedule.

The seed compiles the compiler source through C (`bootstrap/src/native/`) to the stage 0 executable, which has the interpreter's semantics: `scripts/bootstrap-evals.sh` runs the bootstrap suite both ways. Stage 0 builds stage 1 in release mode, and stage 1 builds stage 2 and release 2. Stage 1 and release 2 must have byte-identical LLVM IR: the compiler that the seed built and the one that it built itself are then the same program. `scripts/selfhost.sh --stage3` also builds the source with stage 2 and with release 2 and requires the same IR once more, which shows that the debug build of the compiler compiles itself correctly. The Linux qualification always does this. Clang and the linker are outside that fixed point. The native stages run independently of the seed.

## LLVM lowering

### 1. Pipeline

`tinfold build <file.tin> -o <out>`:

1. Parse, check, and lower to MIR.
2. Emit one whole-program `.ll` (`llvm/emit.tin` dispatching to the other modules in `llvm/`): every function with DWARF 4 metadata (`llvm/dwarf.tin`), rodata, trap templates, static callable objects, and trap/memory-observation site tables.
3. Compile `<out>.ll` → `.o` with `clang -c -g -O0 -Wno-override-module` and the target's flags (`-O2` with `--release`, `-Os` with `--release-small`), then link `.o` + `<runtime.o>` → `<out>` through `@sys_spawn`. When live MIR requires the [native tensor backend](TENSOR-EXECUTION.md#operation-specific-binaries), the driver also compiles the tensor runtime. On macOS that is `runtime/tensor.mm`, linked with Metal, Foundation and libc++ and with the selected offline shaders embedded. On Linux it is `runtime/tensor-cpu.cpp`, linked with libstdc++. It [reuses both compiled files](TENSOR-EXECUTION.md#operation-specific-binaries) across builds. The runtime (`runtime/tinfold-rt.c` and `runtime/tinfold-dwarf.c`, located under the toolchain home) is compiled into a cached temporary object keyed by the runtime source, optimization level, and instrumentation flags via atomic rename (falling back to compiling directly if caching fails).
4. Remove the temporary `.o`. On macOS, `build` first runs `dsymutil <out> -o <out>.dSYM`, and `run` keeps the `.o` that the executable's `N_OSO` references name. The in-process DWARF reader opens it directly.

`build` keeps the IR beside the output as `<out>.ll` and its debug bundle as `<out>.dSYM`. `run` keeps both in its [temporary directory](#temporary-files), then replaces the compiler process with the binary. Every tool failure is a host failure (exit 2).

- **Parallel compilation.** For large programs the driver partitions live MIR into LLVM modules and keeps their combined IR in `<out>.ll`. [The queue](../compiler/src/driver/cgu_queue.tin) refills a slot when any watched Clang child exits. It opens one watcher on demand and registers each running child once while the watcher remains healthy. Cache hits occupy no slots. The seed-built compiler and systems without exit watching wait for the oldest running child. After submitting the last module the driver uses the next available slot for the C runtime. All jobs share the `--jobs` limit. The linker always gets objects in module order.
- **clang as a subprocess.** There is no FFI to libLLVM. The build needs Clang as its C compiler anyway: `cc` from the Xcode command line tools on macOS, and `clang` on Linux, tested with Clang 18.
- **No triple or datalayout in the IR.** clang supplies both for the `-arch` it is given, so the IR doesn't pin an OS version.
- **LLVM IR.** The backend uses opaque pointers and explicit arithmetic and memory operations. LLVM 15 introduced opaque pointers by default.
- **One module.** One whole-program LLVM module gives Clang access to every function for inlining.

### 2. Optimization levels

| Mode | clang flags | Used by |
| --- | --- | --- |
| debug (default) | `-g -O0 -fno-unwind-tables -fno-asynchronous-unwind-tables` | `run`, the debug gate chain, the eval suites |
| `--release` | `-g -O2 -fno-unwind-tables -fno-asynchronous-unwind-tables -Wl,-x -Wl,-dead_strip` | the release gate chain, `--release` evals |
| `--release-small` | `-g -Os -fno-unwind-tables -fno-asynchronous-unwind-tables -Wl,-x -Wl,-dead_strip` | size-optimized builds |

The gate and `scripts/compiler-evals.sh` build the debug compiler itself through `scripts/clang-debug-compiler.sh`, which passes `-O1` instead of `-O0`. The LLVM IR, with every debug check, is the same, and that compiler runs about four times faster. The programs that it builds still use `-O0`.

No `-O3`, `-march=native` or LTO, so binaries stay portable and builds deterministic. Generated functions keep frame pointers for traces and unwind tables for panics. Debug info (`-g`, DWARF 4) is emitted in both debug and release builds. In `--release` and `--release-small`, macOS builds strip local symbols and dead runtime code (`-Wl,-x -Wl,-dead_strip`), and embedded panic source-line snippets (`@tf_line_text`/`@tf_lines`) are omitted while keeping full panic messages, `file:line:col`, and DWARF-symbolized stack traces ([Panic report format](RUNTIME.md#6-report-format)).

### 3. MIR locals

The checker already gives every value its own frame slot and never reuses one inside a function. Each slot becomes one LLVM local:

- **The slot table.** `alloc_slot` records each slot (`MirSlot { offset, width, align }`) in a per-function table. `MirFun` records `slots_start`, `slots_len` and `ret_width`. The lists store slots and instructions packed, with 32-bit offsets, and a function that needs more is rejected ([E0595](DIAGNOSTICS.md)). Places keep their byte offsets. The backend maps an offset to the slot that contains it, and the slot table is sorted because offsets only grow.
- **One `alloca` per slot,** `alloca [W x i8], align A`, zeroed in the entry block (for zero-initialized frame storage). A place inside a slot is `getelementptr i8, ptr %sK, i64 <rel>`. With opaque pointers an `alloca` needs only its size and alignment: SROA and `mem2reg` split and promote slots from the types of their loads and stores. So a slot whose address never escapes becomes SSA registers, even an aggregate.
- **Typed access.** Scalars of width 1, 2, 4 and 8 are loaded and stored as `i8`, `i16`, `i32` and `i64`. Fields known to hold an address are loaded and stored as `ptr`: a slice's element address, a buffer's block, `&T` values and the operands of `LoadPtr`/`StorePtr`. Copies of other widths use `llvm.memcpy`.

#### Optional layout

The checker reserves a cache entry when it interns `?T` and computes the layout on first use by value. This lets a reference mention `?T` before the compiler resolves the fields of `T`. [Layout selection](../compiler/src/check/layout.tin) takes the first value in the largest known unused range. A struct propagates one field’s range, breaking ties in declaration order. A nonempty array uses its first element. Without an available range the compiler adds an aligned leading tag and makes tag values 2 through 255 available to enclosing optionals.

- References, callable pointers and non-null runtime handles use zero for absence. An optional reference travels as an `i64`. A zero-sized element borrow still produces a non-null address.
- `?bool` uses byte 2 and `??bool` uses byte 3 for outer absence. Enums use gaps in their discriminants. Declared errors use unused 16-bit codes and results use spare tag bytes.
- Slices are 16 bytes `(addr, len)`. Every valid slice producer yields `addr == 0` (empty) or `addr >= 4096` (including native, interpreter, and comptime producers, even for zero-sized elements), so `1..=4095` at offset `0` is available as an optional niche (no claim of 4,095 nested optionals as a language guarantee). A buffer uses all ones in the allocator word at offset 24, outside the native set of null or aligned arena pointers and the VM’s arena indices.
- Runtime panic boundary structs shrink accordingly (`Frame`: 48 B, `PanicSite`: 32 B, `PanicReport`: 72 B). The C11 seed keeps its own internal 24 B slice layout.

Optional MIR operations carry a one-based `MirOptLayout` index in `args_len`. Zero on `StoreNone` means a raw aggregate clear. A zero payload offset means the payload already represents presence. The LLVM backend and comptime evaluator test the same offset, width and sentinel. Initialized buffers with nonzero optional defaults use the same fill loop as repeated array literals.

[Custom nullable wrappers](../compiler/src/check/nullable.tin) keep their declared layout. The checker resolves the protocol argument to the core trait’s associated type before checking implementations. It emits ordinary trait calls for construction and conversion, then applies built-in optional operations to the result. Compile-time bindings perform the conversion in the evaluated function before reading the optional from constant storage.

A present `?bool` has a payload of 0 or 1. LLVM lowering masks the low bit on unwrap so a loop counting true values can combine the presence and truth tests. The layout table records the boolean payload explicitly because enums can share its sentinel while using other payload bytes.

### 4. Calls and functions

- **Signatures follow from widths and pointer-ness.** Reference values (`&T`, `&!T`, and hidden allocation-scope pointers) are passed and returned as `ptr` (preserving pointer provenance for LLVM alias analysis). Other scalars of width 1, 2, 4 or 8 travel as `iN` (`error` types are 2-byte `u16` codes, `0..65535`). Any other value is passed as a `ptr` to the caller's slot, and the callee copies it into its own slot on entry. A result of any other width is written through a trailing `ptr` to the caller's result slot. Width 0 is `void`, or no parameter. Every Tinfold call passes its allocation-scope pointer after the source arguments and before the optional result pointer. A null scope selects the heap. Function values of one Tinfold type have one signature layout, so direct calls, indirect calls and the runtime agree on the signature.
- **Direct tagged results.** Release builds return eligible direct calls as an LLVM struct when a small tagged optional has equally sized tag and payload halves in a 2, 4 or 8 byte result (for example, `?u32` as `{ i32, i32 }`), or when a 24-byte tagged optional or `Result` has a 1-byte tag at offset 0 and payload at offset 8 (`{ i8, i64, i64 }`). This lets LLVM eliminate unused payload stores without result-pointer aliasing blocking SROA. Eligible 16-byte tagged values keep the trailing result pointer so splitting does not inhibit call merging in numeric parsing. Storage layout stays the same. Address-taken functions, closures, debug return epilogues and copy-profiling builds keep the plain ABI. Run `python3 benchmarks/optional/run.py [baseline-compiler]` on macOS to verify both scan optimizations.
- **Functions** are `define internal` and named `@f<index>`. `@main(i32, ptr)` saves `argc`/`argv`, calls the entry function, closes the main thread’s arena, and returns 3 if a panic is still pending, else 0.
- **Function values are code pointers.** MIR `FunAddr` stores `@f<index>` (plus header tags) in a slot, so only functions used as values have their address taken, and LLVM can still dead-strip inlined helpers and optimize internal calling conventions. A `CallIndirect` through a slot that one `FunAddr` wrote becomes a direct `Call`. The runtime receives the same code pointers for memory hooks (`fun(MemEvent)`), panic reporters (`fun(PanicReport)`) and thread work. Both events are passed as `ptr`. Native entry, thread trampolines, and runtime callbacks pass the executing thread’s default arena.
- **Closures.** [Closures](LANGUAGE.md#closures) · [Decision](DECISIONS.md#10-closures)
  - **Hidden environment parameter.** Every function whose address is taken as a value takes `ptr %env` as its first source parameter. A closure body that captures has it as MIR parameter 0 (`MirFun.has_env`) and loads its captures from it in a prologue. Other functions get an ignored, hidden `%env` in LLVM, and direct calls pass `null`. Direct calls to functions that are never used as values don't change. Every `CallIndirect` carries env as its first argument: the object for a closure, and the plain value itself for a plain `fun`, since plain functions ignore it.
  - **Callable objects.** A callable object starts with a header word: the function's code pointer, with tags in its two low bits. Every generated function has `align 4`, because x86-64 code has no alignment of its own.
    - Bit 0 set: a size word follows, giving the object's total size in bytes. Closure objects set it, plain functions don't.
    - Bit 1 set: the object is static and is never freed.
    - The captured copies follow the size word, in declaration order, each at its natural alignment. A captured `&!` or `&` is stored as the pointer itself.
    - (Planned.) The IR emitter writes a `; tinfold closure <module>.<fn>#<n> size=<bytes> captures=<name>:<offset>,...` comment before each literal's code, so evals can check layouts.
  - **The three types.**
    - A plain `fun` slot holds only the header, an untagged code pointer, so it is itself a callable object.
    - A `&fun` is an 8-byte pointer to a callable object.
    - A `fun<heap>` is an 8-byte owning pointer to one. For a named function it points at a static object `@f<index>.obj` whose header has bit 1 set, emitted for each address-taken function without an environment.
  - **Calls and drops.** A call through any of them loads the header, masks it with `and i64 %h, -4`, and calls the result with the object's address as `%env`. There's no branch, no table load and no adapter. Dropping a `fun<heap>` frees the object unless bit 1 is set. A `?fun<heap>` uses the ordinary optional layout.
  - **Literals and copies.** A literal's object lives in one frame slot. `closure.heap` copies an object into a heap block of the same layout, reading the size from the size word (8 bytes when bit 0 is clear), and clears bit 1 in the copy.
  - **Runtime.** The runtime stores code pointers for memory hooks, panic reporters and thread work. Memory hooks, panic reporters and thread work stay plain functions, and the runtime and thread trampolines call them with a null `%env`. `@panic_catch` passes its plain work value as `%env`. (Planned with closure parameters for `thread.spawn`: the trampoline passes the work object as `%env`, a spawned thread's record owns its `fun<heap>` copy and frees it after the thread returns or panics, and on spawn failure `thread.spawn` frees it itself.)
  - **Inlining (planned).** After borrow checking, a MIR inliner inlines closure literals passed to `@inline` callees, together with the callee. It clones each function the callee forwards the same closure parameter to unchanged, once per literal, including recursive ones such as `introsort`. Each clone is named after its source function and the call site in an IR comment. Inlined frames carry DWARF 4 `DW_TAG_inlined_subroutine` metadata, so panic traces preserve them. Specialization costs one copy of the forwarded chain per literal and per type instance.
- **Stack-overflow guard (`E0607`).** Functions take no hidden `%depth` parameter and check nothing in their prologue. The runtime protects a guard region in each thread's stack, and `"probe-stack"="inline-asm"` makes a large frame touch every 16 KiB, so it can't step over the guard. A fault in the guard raises the panic from the faulting function and unwinds. LLVM must know which functions can do that: `mir/callgraph.tin` finds the ones it can't prove bounded, by a cycle, an indirect call, more than 200 nested calls, or more than 128 KiB of frames on one call chain. Each gets an empty inline `unwind` statement, so its callers keep their cleanup. Defer-free tail calls (across zero-emission metadata ops such as `BorrowReturn`) elide the redundant post-call `UnwindCheck`, and wide defer-free tail calls (`> 8 B`) forward `%ret` directly into the callee without a local temporary copy. The analysis also omits `UnwindCheck` at calls to `cannot_panic` callees; this elision stays active under `--cpu-profile` because profiling samples the native stack asynchronously rather than instrumenting calls. [Stack guard](RUNTIME.md#stacks)

### 5. Undefined behavior

The IR has no undefined behavior and produces no poison, so a panic is exactly where the language puts it.

- No `nuw`, `nsw`, `exact`, `inbounds`, or `noalias` flags. Tinfold allows `&` and `&!` borrows to alias on one thread ([Borrow checking](MEMORY.md#borrow-checking) §1), so emitting `noalias` on `&!` parameters would be unsound. Adding flags proven by an earlier check is a later optimization, with its own evals.
- `+ - *` use `llvm.u{add,sub,mul}.with.overflow.iN` at the operand width and branch to the trap block on overflow. Checked builtins use the same intrinsics and produce `none` instead.
- `/ %` compare the divisor with zero before `udiv`/`urem`.
- **Shifts** keep the semantics they have today: the operands are widened to `i64`, the amount is masked to its low 6 bits, the value is shifted and truncated to the operand width. A shift amount of 64 or more never reaches `shl`/`lshr`.
- Narrowing casts compare against the target maximum, and index, slice, push, grow and empty-buffer checks are explicit compare-and-branch, as in MIR.
- `@wrapping_add`, `@wrapping_sub`, and `@wrapping_mul` lower to plain `add`, `sub`, and `mul`; `@mul_high`, the upper half of an unsigned product, multiplies at twice the width; `@ctz` and `@clz` lower to `llvm.cttz.i64(x, i1 false)` and `llvm.ctlz.i64(x, i1 false)` (returning 64 for 0, no poison).
- `@f32_sqrt` and `@f64_sqrt` use the fixed-signature `Sys` instruction. Native builds call `llvm.sqrt.f32` and `llvm.sqrt.f64`. The interpreter takes the square root at the same width. Both operations are available in the sandbox.
- `@f32_bits`, `@f32_from_bits`, `@f64_bits` and `@f64_from_bits` copy the value's bytes. They need no operation of their own in MIR.

### 6. Panics and unwinding

The compiler implements the [runtime unwind contract](RUNTIME.md#2-the-trap-sequence) with explicit MIR edges:

- **Blocks:** every MIR instruction starts a block `b<pc>`. The block `b<len>` returns: the result is 0 when the function has a value, and nothing otherwise.
- **The unwind check** is a load of `@tf_panic_state` (the `panicking` word), a compare, and `br` to the cleanup block's `b<pc>` or to `b<len>`. The branch carries `!prof` weights that mark it unlikely.
- **Trap blocks:** an instruction that can panic branches to its trap block `t<pc>`, marked unlikely. The block reloads the message values, passes its exact trap `site_idx` to `@tf_panic_packed*` (declared `cold`), then branches to `b<pc+1>`, the unwind check after the instruction.
- LLVM exception handling (`invoke`, `landingpad`, personality routines) isn't used. With weights and a `cold` trap, LLVM moves trap blocks out of the hot path.
- `UnwindEnter` and `UnwindLeave` call shared cold runtime functions to update the per-thread panic flags. Generated code runs the frame-specific cleanup. In debug, void, wide, and multi-return scalar/pointer returns share the unwind epilogue after writing any successful result.

### 7. Stack traces: native stack and DWARF 4

Stack traces come from walking the native frame-pointer chain (`x29` on arm64, `rbp` on x86-64) and symbolizing return addresses in-process with DWARF 4 debug info, with zero per-call shadow-stack overhead:

- **DWARF 4 metadata (`llvm/dwarf.tin`):** the IR emitter writes `!llvm.dbg.cu`, `!llvm.module.flags` (`Dwarf Version = 4`, `Debug Info Version = 3`), a `!DICompileUnit` (using deterministic relative paths so debug and release self-host IR fixed points stay byte-identical), one `!DIFile` per source file, one `!DISubprogram` per `MirFun` carrying its real Tinfold function name (attached to `define internal ... !dbg !<sp_id>`), and deduplicated `!DILocation(line:, column:, scope:)` nodes attached via `!dbg` to calls, indirect calls, runtime calls, `@stack_capture`, and traps.
- **Compact `@tf_tls`:** the per-thread `thread_local` struct holds `boundary_fp`, `panicking`, and panic state (~96 bytes, with no shadow-stack `sites[]` array or depth counter). Release builds resolve `@tf_tls` once per non-leaf function via `@llvm.threadlocal.address.p0` and derive field addresses by byte offset; debug builds use direct constant GEPs. The struct layout is shared with C (`TfTls`).
- **Frame-pointer walk (`runtime/tinfold-dwarf.c`):** walks the frame pointers within the stack bounds that the runtime recorded when the thread started, stopping at `tf_tls.boundary_fp` (set by `@panic_enter` via `@llvm.frameaddress.p0(i32 0)`, `tf_thread_start`, and `report()`), and skips non-Tinfold/C runtime frames.
- **In-process Mach-O + DWARF 4 symbolizer (`runtime/tinfold-dwarf.c`):** `libSystem`-only with no external libraries. It locates `<exe>.dSYM/Contents/Resources/DWARF/<basename>` (verifying `LC_UUID`) for `tinfold build` outputs, or falls back to `LC_SYMTAB` `N_OSO` / `N_FUN` STABS debug maps to `mmap` the `.o` file(s) directly for `tinfold run`. Debug data and index buffers are `mmap`'d outside Tinfold's tracked heap so memory hooks never observe them. The parser decodes `.debug_abbrev`, `.debug_info`, `.debug_ranges`, `.debug_line`, and `.debug_str` to recover `file:line:column` and `DW_TAG_inlined_subroutine` chains in both debug and `--release`.
- **Frame 0 and fallbacks:** on a panic, frame 0 remains exact from the trap's `site_idx` (`@tf_site_table`, which stores only trap sites and instrumented memory-observation sites); frames `1..N` (and all frames of `@stack_capture`) come from the `x29` + DWARF walker. If `.dSYM`/`.o` debug info is absent at runtime, the walker falls back to `dladdr` function names (or `<unknown>`) with `0:0`. Sibling tail calls or `-O2`-merged line-0 sites may omit or collapse a caller frame.

### 8. Runtime

`runtime/tinfold-rt.c` and `runtime/tinfold-dwarf.c` are plain C11 over `libSystem`, compiled by the same clang invocation. Their interface with generated IR is:

- **Heap:** a `calloc` block with a 16-byte header (allocation ID, `bytes | live bit`), one global ID counter, and E0608 on a free that isn't live. On a heap grow the runtime allocates new backing before freeing the old block. A failed allocation leaves the original buffer intact. The runtime rejects a request of 2^62 bytes or more with an allocation error.
- **Memory hooks:** the static hook slot, with re-entrancy suppression. When memory observation is enabled (`--mem-hooks` or `--mem-profile`), instrumented allocator entry points receive `site_idx` explicitly.
- **Trap:** the template render with holes 1–4, native `x29` + DWARF 4 trace capture and rendering (head 16, tail 4, from the limits table), the default stderr reporter, the custom reporter, and double panics (E0610, exit 3). Generated calls to `tf_panic_packed0` through `tf_panic_packed3` pass a source site and a descriptor with the template index in its low byte and the runtime panic value in its upper bits, followed by any template operands. The runtime also exports the older unpacked entry points.
- **The reporter** runs on the panicking thread's stack. The runtime sets `tf_tls.boundary_fp` to the reporter's own frame pointer and restores it afterwards. After an `E0607` stack overflow it runs in the opened guard and the reserve below it.
- **Intrinsics.** Table-driven platform operations lower to runtime adapters or system calls. Process spawn takes a NUL-separated argument list with the program first and waits for termination. Exec replaces the current process.

Generated IR defines what depends on the program: the name tables, the trace limits, the frame buffer and the E0610 text. The runtime declares them `extern`.

### 10. SIMD

Clang can auto-vectorize loops over slices at `-O2` after promoting frame slots. For explicit control, [std:simd and ml:tensor](SIMD.md) use typed `@simd_*` intrinsics registered in the builtin table. They share the fixed-signature MIR call representation with system operations. The backend emits vector IR directly, without a runtime call.

Four FP32 lanes use `<4 x float>`. Comparisons sign-extend vector predicates into full mask words. Selection truncates them back to predicates. The public broadcast wrapper validates its lane at compile time. Lowering masks the internal index before extraction to keep LLVM indices defined. Explicit FMA maps to `llvm.fma`. The compiler emits no reassociation or contraction flags for ordinary arithmetic.

Packed FP4 and FP8 loads require only byte alignment. The backend constructs four scaled binary16 bit patterns, widens them with `fpext`, then library code applies a power-of-two multiplier. The [benchmark](../benchmarks/simd/README.md) checks the final linked loops after inlining and promotion. The normal wide-value ABI still applies at uninlined function boundaries.
