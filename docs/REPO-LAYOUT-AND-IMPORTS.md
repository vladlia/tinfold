# Repository Layout and Namespace-Prefixed Imports

**Status:** agreed design (ready for implementation on `spec/repo-layout-imports`).

This specification covers two related cleanups:

1. **Namespace-prefixed imports:** replace the overloaded `lib:` prefix and flat `<name>/...` library imports with explicit `<namespace>:<path>` library imports (`"std:fs"`, `"ml:llm"`, `"data:flow"`) and strictly unit-local bare paths (`"driver/paths"`), while keeping the compiler's internal slash-separated module identities untouched.
2. **Repository and `TINFOLD_HOME` layout:** eliminate the confusing `lib/` vs `libs/` pair by promoting `lib/std/` → `std/` and `lib/runtime/` → `runtime/`, leaving `libs/` as the sole directory for first-party external libraries.

---

## 1. Motivation and problems solved

### 1.1 `lib/` vs `libs/`
Today the repository has both `lib/` and `libs/` at the root:
- `lib/std/` — privileged standard library (`@internal`, `asm`, non-shadowable).
- `lib/runtime/` — C and Metal runtime sources (not a Tinfold library at all).
- `libs/{ml,data,firebase,s3,image,apns}/` — ordinary, unprivileged first-party external source libraries resolved via `tinfold.json`.

Having singular `lib/` and plural `libs/` side by side forces readers to memorize an arbitrary distinction, and `lib/runtime/` is misfiled under `lib/`.

### 1.2 Overloaded `lib:` prefix and root-name collisions
Today (`docs/LANGUAGE.md`, `docs/LIBRARIES.md`, `compiler/src/driver/paths.tin`):
- `import "std/vec"` and `import "ml/llm"` share the same `/` syntax as program imports like `import "driver/paths"`.
- `lib:` means "either `std` or an external library" (`lib:std/stream`, `lib:pkg/greet`). Once `std/` and `libs/` are separate, `lib:` has two meanings.
- Because libraries and program directories share flat slash syntax, a program cannot have a top-level directory with the same name as a registered dependency (e.g., a local `image/` directory collides with the `image` library via `libcmd.check_clashes` and `ide/project.tin`).
- `paths.tin:552` (`resolve_with_scratch` step 4) falls back to probing `roots.library` for arbitrary relative paths; removing `lib/` without removing that catch-all first would either expose unrelated repo directories or break existing fixtures.

---

## 2. Design goals (`DECISIONS.md §13`)

| Goal | Commitment |
| --- | --- |
| **Speed** | Eliminates cross-tier fallback probes during import resolution. Import classification is a single scan for `:`; registered-library, dependency, and extra-root lookups retain their existing bounded linear scans. Measure any allocation delta before merging. |
| **Low memory use** | Replaces `SourceRoots.library` with explicit `home`, `std_root`, and `runtime_root` slices in the existing path buffer. Keeps internal slash-separated logical paths so no duplicate path tables are added to the checker. |
| **Compact source** | Converts `<namespace>:<path>` ↔ internal `(ModuleOrigin, slash_path)` at the resolver boundary only, leaving the checker, namespace hierarchy, nominal identity, DWARF emitter, and semantic tables unchanged. Deletes the `lib:` prefix and `roots.library` catch-all. |
| **Tinfold idioms** | Explicit `ModuleOrigin` (`Program`, `Standard`, `External`) and parsed `ImportSpec` structs, data-table driven (`compiler/src/tables/`, `bootstrap/src/tables.h`), and symmetric CLI/env/programmatic `TINFOLD_HOME` discovery. |
| **Human readability** | Top-level `std/`, `runtime/`, `libs/` sit cleanly beside `bootstrap/` and `compiler/`. Every import line is self-documenting: `"std:fs"`, `"ml:llm"`, `"driver/paths"`. |

---

## 3. Clean separation: spelling vs identity vs physical path

A core architectural invariant of this design is keeping four concerns strictly separate:

| Layer | Standard (`std:vec`) | External (`image:png`) | Program (`image/png`) |
| --- | --- | --- | --- |
| **Source import spelling** | `"std:vec"` | `"image:png"` | `"image/png"` |
| **Authorization key** (whitelists) | `std:vec` | `image:png` | `image/png` |
| **Internal logical identity** | `(Standard, "std/vec.tin")` | `(External(lib_id), "image/png.tin")` | `(Program, "image/png.tin")` |
| **Qualified code name** | `std.vec` | `image.png` | `user.image.png` |
| **DWARF `!DIFile` path** | `std/vec.tin` (deterministic) | `image/png.tin` (deterministic) | `image/png.tin` (deterministic) |
| **Physical path** (IDE / I/O) | `<std_root>/vec.tin` | `<lib.source_root>/png.tin` | `<program_root>/image/png.tin` |

**Why internal logical paths stay slash-separated:**
- `check/namespaces.tin` (`path_part_end`, `module_tail`, `is_std_module`, `is_library_module`), `check/lookup.tin:174`, `check/flow.tin:68`, `mir/flow_mode.tin:51`, and `compiler/src/tables/{wellknown,protocols,tensor,flow_data,test_support}.tin` all operate on slash-separated paths.
- `driver/modules.tin:360` already keys loaded modules on `(ModuleOrigin, logical_path)`.
- `llvm/dwarf.tin:158` writes `SourceFile.path` into `!DIFile` with directory `"."`. Keeping deterministic slash paths preserves byte-identical LLVM IR across checkouts and self-host stages (no checkout-specific absolute paths in IR).
  - **Accepted tradeoff:** When local `image/png` (`Program`) and external `image:png` (`External`) coexist, both emit `!DIFile` `"image/png.tin"`, so debugger file/line disambiguation between the two remains limited until a separate DWARF source-remapping change is made.
- Only the resolver boundary, whitelist validation, and source-facing UI (LSP completions, migration diagnostics) handle `<namespace>:<path>`.

---

## 4. Import path syntax, parsing, and resolution

### 4.1 Grammar and normalization

Every import string literal (`import [alias] "<spec>"`, `@test import`, and legacy `@import("<spec>")`) is parsed into `ImportSpec { namespace: ?Slice[u8], rel: Slice[u8] }` **before** filesystem lookup:

1. **Split on `:` first:**
   - If the string contains more than one `:`, reject.
   - If it contains one `:`, the prefix before `:` is `<namespace>` and the suffix after `:` is `<raw_rel>`.
   - If it contains no `:`, `<namespace>` is `none` and the whole string is `<raw_rel>`.
2. **Validate `<namespace>` (when present):**
   - Must match `[a-z][a-z0-9_-]*` (a dedicated validator distinct from `manifest.is_valid_lib_name`, which rejects `std`).
   - Empty namespace (`":fs"`), uppercase (`"Std:fs"`), slashes (`"a/b:c"`), or dots (`"../std:fs"`) are rejected.
   - **`lib:` is reserved during migration:** `"lib:..."` produces a dedicated migration diagnostic rather than resolving to a dependency named `lib` (and `manifest.is_valid_lib_name` reserves `lib` during transition).
3. **Normalize `<raw_rel>`:**
   - Reject empty `<raw_rel>` (`"std:"`), leading `/` (`"std:/fs"`, `"/abs"`), backslashes `\` (`"std:foo\bar"` — explicitly added to `paths.normalize`), and `..` segments (`"std:../x"`).
   - Collapse repeated `/` and `.` segments (matching existing `paths.normalize` behavior).
   - Strip **at most one** trailing `.tin` suffix, then re-validate that the resulting stem is non-empty, does not end in `/` or `.tin` (rejecting `"std:.tin"`, `"std:foo/.tin"`, `"std:foo.tin.tin"`).

| Input | Result |
| --- | --- |
| `"std:fs"` | `(Some("std"), "fs")` |
| `"std:fs.tin"` | `(Some("std"), "fs")` |
| `"std:http/client"` | `(Some("std"), "http/client")` |
| `"ml:tensor/packed"` | `(Some("ml"), "tensor/packed")` |
| `"driver/paths"` | `(None, "driver/paths")` |
| `"std:"`, `":fs"`, `"a:b:c"` | Rejected |
| `"std:/fs"`, `"std:../x"`, `"std:foo\bar"` | Rejected |
| `"std:.tin"`, `"std:foo/.tin"`, `"std:foo.tin.tin"` | Rejected |
| `"lib:std/stream"` | Rejected (migration diagnostic) |

### 4.2 Resolution rules (strict, no cross-tier fallback)

Every import resolves in **exactly one** tier based on `ImportSpec.namespace` and the importing module's `(ModuleOrigin, lib_id)`:

| Import form | From `Standard` (`std`) | From `External` (lib `L`) | From `Program` |
| --- | --- | --- | --- |
| `"std:<rel>"` | `<std_root>/<rel>.tin` → `(Standard, "std/<rel>.tin")` | `<std_root>/<rel>.tin` → `(Standard, "std/<rel>.tin")` | `<std_root>/<rel>.tin` → `(Standard, "std/<rel>.tin")` |
| `"<dep>:<rel>"` (`dep != std`) | **Forbidden** (`std` imports `std` only) | Allowed iff `dep == L` or `dep` is in `L`'s declared `deps` | Allowed iff `dep` is a registered external lib |
| `"<rel>"` (bare, no `:`) | `<std_root>/<rel>.tin` → `(Standard, "std/<rel>.tin")` | `<L.source_root>/<rel>.tin` → `(External(L), "<L>/<rel>.tin")` | `--module` → program `source_root` → `--import-root` → `(Program, "<rel>.tin")` |

**One uniform rule for all units:** Bare `<rel>` always resolves inside the current unit (`std`, external library `L`, or the program). `<namespace>:<rel>` always resolves in the named library (`std`, self `L`, or a declared dependency). In style, bare sibling imports are preferred inside libraries so ordinary siblings stay rename-safe, while self-prefixed imports (`"std:vec"`, `"ml:tensor"`) remain valid everywhere.

**Invariants:**
- **No cross-tier fallback:** A bare import never falls back to `std` or external libraries. A namespaced import never falls back to program files or `--import-root`. Step 4 in `paths.tin:552` is deleted.
- **Origin is strictly tied to the tier:** A program may legally contain a local `std/vec.tin` (imported as `"std/vec"`), which has origin `Program` and **never** acquires `Standard` privileges (`@internal`, `asm`).
- **No directory-name collisions with external libs:** `libcmd.check_clashes` (`driver/lib_cmd.tin:313`) and `ide/project.tin:22` directory suppression are removed. A program can have a local `image/upload.tin` (`import "image/upload"`) while importing `"image:png"`.
- **Qualified root-name conflicts stay on loaded imports:** Keep existing diagnostics:
  - `E0313`: program declares `module std`.
  - `E0317`: program `module <name>` conflicts with an **actually imported** library namespace root (never triggered by unused global dependencies).
  - `E0319`: binding shadows a reserved root.
  - `E0321`: type declaration uses a reserved built-in name.
- **Resolution cache authorization (`driver/modules.tin:331`):** Run external dependency authorization **before** consulting the resolution cache so an authorized library A cannot populate the cache for an unauthorized library B. Because both bare and self-prefixed imports are uniformly allowed inside `L`, `external_allows` needs no `imp.added` special case.
- **Overlapping physical roots:** If a project mounts one of its own subdirectories as an external library, the same physical file can be loaded under both `Program` and `External`. Module loading keys on `(ModuleOrigin, logical_path)` — never deduplicating solely by physical path — so origin-dependent semantics cannot bleed across tiers. In the IDE (`compiler/src/ide/index.tin:466`), `find_file_by_path` returns the first match, so IDE lookup must also disambiguate by `(origin, logical_path)` (or module ID) rather than physical path alone.
- **Containment:** `paths.locate_with` continues to enforce canonical path containment under the selected root; overlay fallbacks must also verify parent symlink containment so symlinks cannot escape the root.

### 4.3 Shorthand import binding

`import_basename` (`compiler/src/syntax/declarations.tin:170` and `bootstrap/src/syntax/parser.c:814`) strips any `<namespace>:` prefix (everything through the first `:`) before taking the last non-`.` `/` segment and stripping `.tin`:
- `import "std:fs"` → `fs`
- `import "std:http/client"` → `client`
- `import "ml:llm"` → `llm`
- `import "driver/paths"` → `paths`

### 4.4 Sandbox whitelists (`--imports`) and `--module` validation

`import_rules.is_name` (`driver/import_rules.tin:18`) is currently shared with `--module` validation (`driver/named_modules.tin:193`), so widening it naively would allow namespaced `--module` names that the resolver can never select. Instead, define **three distinct validators**:

1. **Named module (`--module`) and whitelist target (`<target>=...`):** canonical bare program path only (no `:`, no `.tin`, no `,`/`=`).
2. **Whitelist member (`...=<allowed>`):** canonical bare program path OR `<namespace>:<normalized_rel>` (no `.tin`, no redundant slashes, no `..`, no `lib:`, no `,`/`=`).
3. **Source import authorization key:** every source import is parsed and normalized into its authorization key (`<rel>` for bare, `<namespace>:<rel>` for namespaced) and checked against the whitelist **before** filesystem probing or resolution-cache lookup (`driver/modules.tin:324`), preserving non-disclosure of nonexistent files.
   - Compiler-synthesized imports (`std:drop`, `data:flow`, etc.) remain exempt.
   - `ide/analyze.tin:138` compares whitelist entries against the module's authorization key (derived from `(origin, logical_path)`), keeping CLI, programmatic `ImportOptions.rules`, and LSP `initializationOptions.imports` in exact parity.
   - **Clean cutover (no `--imports-v2`):** Keep the existing `--imports`, `ImportOptions.rules`, and `initializationOptions.imports` interfaces with no legacy translation layer. Update all callers and evals in PR 1 to use `<namespace>:<rel>` for library modules (`std:vec`, `ml:tensor`) and bare `<rel>` for program modules.

---

## 5. Repository, `TINFOLD_HOME`, and runtime layout

### 5.1 Directory layout

**Repository root** (removing `lib/`):
```text
tinfold/
├── bootstrap/       # C11 seed compiler
├── compiler/        # Self-hosted Tinfold compiler
├── runtime/         # C & Metal runtime (moved from lib/runtime/)
├── std/             # Standard library (moved from lib/std/)
├── libs/            # First-party external libraries (ml, data, firebase, s3, image, apns)
├── eval-runner/
├── evals/
├── examples/
├── benchmarks/
├── tools/
├── scripts/
└── docs/
```

**`TINFOLD_HOME`** (1:1 mirror of repo):
```text
$TINFOLD_HOME/
├── bin/
│   ├── tinfold
│   ├── tinfold-lib
│   └── tinfold-lsp
├── std/             # symlinked or copied from repo/std
├── runtime/         # symlinked or copied from repo/runtime
├── deps/            # immutable fetched GitHub snapshots
├── config.json      # global library installs and local path links
└── config.lock
```

### 5.2 `TINFOLD_HOME` discovery contract

`rootpaths.find_home` (`driver/paths.tin:124`) resolves three distinct paths:
- **`home`**: owns `config.json`, `config.lock`, `deps/`, and `bin/`. Discovered via `--home` / `TINFOLD_HOME` → invocation-path walk-up → canonical executable walk-up → `~/.tinfold`. Note that `tf_canonical_path` (`runtime/tinfold-rt.c:3288`) calls `realpath` and Linux `tf_executable_path` (`runtime/tinfold-os.h:118`) reads `/proc/self/exe`, so neither preserves an invocation symlink; either resolve `argv[0]` (with `PATH` lookup when bare, without `realpath`) or have `scripts/install-home.sh` install a thin wrapper script passing `--home="$home_dir"`. Neither canonicalized `std_root` nor `runtime_root` determines `home`.
- **`std_root`**: independently canonicalized `<home>/std`, validated by checking a mandatory core module (`std/drop.tin`), not just directory existence.
- **`runtime_root`**: independently canonicalized `<home>/runtime`, validated by checking `runtime/tinfold-rt.c`.
- **No legacy `$TINFOLD_HOME/lib/` fallback:** Fail fast if `<home>/std/drop.tin` or `<home>/runtime/tinfold-rt.c` is missing, with a clear error telling the user to re-run `scripts/install-home.sh`. No mixed-layout or legacy-home fallback paths.
- **Compiler checkout recognition (`LANGUAGE.md:373`):** `compiler_sources()` (`driver/paths.tin:679`, used by `check/bare_names.tin:171` and `check/lookup.tin:229`) checks `<checkout>/runtime/tinfold-rt.c` (clean cutover alongside PR 2).

### 5.3 Runtime consumers and path constants

Several tables currently embed a `runtime/` prefix (e.g., `tables/wellknown.tin:304` `runtime/tinfold-rt.c`, `tables.tin:97` `runtime/debugger.c`, `tables/tensor.tin:143` `runtime/product.metal`, `tables/target.tin:149` `runtime/tensor.mm` and CPU backend sources). When passing `runtime_root` (`<home>/runtime`) instead of `library` (`<home>/lib`), strip the redundant `runtime/` prefix from those table entries (or join against `runtime_root` using relative filenames like `tinfold-rt.c`, `debugger.c`, `product.metal`, `tensor.mm`) and trace every consumer:
- `driver/compile.tin:727`, `driver/native.tin`, `driver/runtime_object.tin`, `driver/link.tin`, `driver/kernels.tin`, `driver/tensor_cache.tin`
- `interp/tensors.tin:89` (interpreter tensor runtime)
- `tools/memory-profiler/build.sh`

### 5.4 Bootstrap seed (`bootstrap/`)

Per `DECISIONS.md §1`, the C11 seed stays minimal — it only needs to compile `compiler/src/` and its `std` dependencies:
- Parse `<namespace>:<path>` in `bootstrap/src/syntax/parser.c` (`import_basename`) and `bootstrap/src/check/module.c` (`normalize_import`, `resolve_module_path`).
- Support `Program` (bare) and `Standard` (`std:<rel>`) imports only; reject other `<dep>:` namespaces explicitly in the seed rather than duplicating manifest dependency resolution.
- When `find_library_root` moves from `lib/` to `std/`, synthesize the extensionless `std/<rel>` internal logical path (`module.c:548` strips `.tin`, and `call.c:1272` compares against `NAME_IO_MODULE = "std/io"`) so `NAME_STD_ROOT` and `layout.c` recognition stay intact.

### 5.5 External-library nuances

- **Rename-safety scope:** Bare sibling imports (`import t "tensor"` inside `libs/ml/llm.tin`) allow ordinary intra-library imports to survive consumer alias renaming in `tinfold.json`. Language-integrated libraries (`ml` for `tensor`, `data` for `flow`) still require their designated registration names (`tables/tensor.tin`, `driver/flows.tin`, `check/flow.tin`); compiler-synthesized `ml:tensor` / `data:flow` imports inside those libraries remain permitted via `external_allows`.
- **Library self-testing (`tools/tinfold-lib/test_cmd.tin:404,497`):** Today `tinfold test` copies the tested file with an appended harness into `/tmp/tinfold-test-…/runner.tin` and compiles it as a `Program` entry (`compile.tin:348`). Under bare sibling imports, `import t "tensor"` inside `libs/ml/llm.tin` would search `/tmp/...` instead of `libs/ml/`. **Prerequisite before bare sibling imports:** update `test_cmd.tin` (and driver entry options if needed) so library test runs preserve the tested module's `External` origin and `lib_id` (rather than adding `--import-root`, which would create duplicate module identities).

### 5.6 LSP, IDE, eval runner, and packaging

- **IDE & LSP (`compiler/src/ide/`, `tools/lsp/`):**
  - `ide/analyze.tin:462`: compute `entry_is_std` via `rootpaths.under(opts.path, std_root)` (never repo root).
  - `ide/analyze.tin:73`: carry the resolved physical path directly in the IDE index instead of reconstructing it from a display/logical path (required when local `image/png` and external `image:png` coexist).
  - `ide/project.tin:113`: receive `home`, `std_root`, and `runtime_root` explicitly instead of deriving `home` from `parent(lib_root)`.
  - `tools/lsp/{imports.tin,root_index.tin,vfs.tin,main.tin}`: scan `std_root` directly, emit `<namespace>:<rel>` completion labels (`std:vec`, `ml:tensor`), and define explicit handling for documented `docs/LSP.md:201` options (`initializationOptions.libraryRoot`, `--library-root`, `--lib` — keep deprecated alias pointing to `std_root` or `home` with a warning, or update `docs/LSP.md` in lockstep).
- **Eval runner (`eval-runner/`):**
  - `proc.tin:261`: replace `find_lib_tree` with explicit `std_root` + `runtime_root` discovery.
  - `runner.tin:62`: copy only `std/` and `runtime/` into temporary `toolchain=` overlay directories (never the repo root; 92 mainline `.expect` files use `toolchain=support/toolchain`).
  - `reuse.tin:314`: derive repo root cleanly without assuming `parent(lib)`, hash `std/`, `runtime/`, and external transitive siblings, and bump the reuse format version (`reuse-v5` → `reuse-v6`) to invalidate stale caches.
  - `file_cache.tin:134` & `group.tin:107,393`: parse `<namespace>:<rel>` and unit-root-relative bare imports, update group classification and generated `import env "std:env"`.
- **Scripts & packaging:**
  - `scripts/install-home.sh`: symlink/copy `std/` and `runtime/` into `$TINFOLD_HOME/{std,runtime}`.
  - `scripts/release-tarball.sh:50`: package `std/` and `runtime/` instead of `lib/`.
  - `scripts/module-deps.py:119`: pass explicit `std_dir` + `libs_dir` + unit root (so `libs/ml/tensor/delta.tin` importing `"tensor"` resolves to `libs/ml/tensor.tin`, not `libs/ml/tensor/tensor.tin`).
  - `scripts/needs-stage3.py:12`, `scripts/selfhost.sh`, `scripts/check-library.sh`, `scripts/lint-sources.py`, `scripts/lint-limits.txt`, `scripts/fmt-evals.py`, `scripts/object-cache.py`, `scripts/qualify-linux-x64.sh`.
  - `tools/tincode/`, `tools/langref/src/verify.tin`, `tools/tree-sitter-tinfold/package.json`.

---

## 6. Shipping order and rollout hazards

### 6.1 Two-PR order (resolver + syntax → physical layout)

| PR | Scope | Invariant |
| --- | --- | --- |
| **PR 1 — Resolver & syntax migration (`<namespace>:<path>`)** | Add parsed `ImportSpec`, split `--module`/whitelist validators (clean cutover on `--imports`), enforce pre-cache external authorization, remove `roots.library` catch-all (`paths.tin:552`) and migrate its 3 eval fixtures (`namespace_installed.tin`, `namespace_library_fallback.tin`, `diag_decl_namespace_package.expect`), remove `libcmd.check_clashes` and `ide/project.tin` directory suppression (replacing `E0931` `diag_lib_dir_collision.expect` with a positive coexistence test), reserve `lib:` with a migration diagnostic, fix `tinfold-lib/test_cmd.tin` library test origin/identity, carry `(origin, logical_path)` + physical paths in `ide/analyze.tin`, update `bootstrap/`, `eval-runner/` (`reuse-v5` → `reuse-v6`), `tools/lsp/`, `scripts/module-deps.py`, and run token-aware codemod across `.tin` files, source generators, `@test import`, `@import`, `.expect` args/spans, and Python test fixtures. | Physical `lib/` layout, internal slash identities, and deterministic LLVM IR paths stay unchanged. |
| **PR 2 — Physical layout (`lib/` → `std/` + `runtime/`)** | Move `lib/std/` → `std/` and `lib/runtime/` → `runtime/`; split `SourceRoots` into `home`/`std_root`/`runtime_root` (fail-fast, no legacy `$TINFOLD_HOME/lib/` fallback); strip redundant `runtime/` prefixes in compiler tables and update all native/debugger/interpreter/tensor consumers; update `eval-runner/` (`proc.tin`, `runner.tin`, `reuse.tin`), `scripts/install-home.sh`, `scripts/release-tarball.sh`, `scripts/selfhost.sh`, `scripts/needs-stage3.py`, `evals/suites.txt`, `tools/`, and `docs/`. | Zero import-semantics changes. |

### 6.2 Rollout hazards to handle explicitly

- **`scripts/selfhost.sh` warm/fast modes (`selfhost.sh:545-575`):** Fast mode (`--fast`) invokes the previous `build/release2/tinfold` directly without a seed fallback. In PR 1 and PR 2, invalidate the warm compiler / provenance cache when crossing the syntax or layout boundary, and verify fresh, warm, and fast selfhost paths with a pre-migration compiler binary present.
- **Token-aware codemod (PR 1):** Do not use global regex replacement. The codemod must know each file's unit root and cover `import`, `@test import`, legacy `@import`, code generators (`eval-runner/src/group.tin`, `test_cmd.tin`), `.expect` files, and Python test harnesses.

---

## 7. Acceptance tests required before completion

1. **Coexisting local & external same-name paths:** Load local `image/png` (`Program`) and external `image:png` (`External`) simultaneously; verify distinct nominal types, qualified names (`user.image.png` vs `image.png`), diagnostics, and LSP go-to-definition.
2. **Non-privileged local `std/`:** Load local `std/vec` alongside `std:vec`; verify only `std:vec` has `Standard` privileges (`@internal`, `asm`).
3. **Uniform intra-unit imports:** Verify both bare (`"vec"`, `"tensor"`) and self-prefixed (`"std:vec"`, `"ml:tensor"`) imports work inside `std/` and `libs/ml/` and resolve to the same canonical module identity.
4. **Authorization cache isolation:** Authorized external lib A imports `dep:mod`, then unauthorized lib B attempts `dep:mod`; verify B is rejected.
5. **Whitelist parity:** Verify `--imports`, programmatic `ImportOptions.rules`, LSP completion/definition/references, and legacy `@import` enforce identical rules and reject unlisted imports before probing disk.
6. **Containment & edge cases:** Test `--module`, overlays, escaping symlinks, invalid spellings (`std:`, `:fs`, `a:b:c`, `std:foo\bar`, `std:.tin`, `std:foo.tin.tin`, `lib:std/io`), and two external libraries with identically named sibling modules.
7. **Library self-testing:** Run `tinfold test` on a nested file inside `libs/ml/` containing bare sibling imports.
8. **`TINFOLD_HOME` discovery matrix:** Test copied, symlinked/wrapped, explicit `--home`, invalid, incomplete, and missing-`std`/`runtime` homes (failing fast) with distinct `config.json`/`deps/` vs symlinked `std/`/`runtime/`.
9. **Release tarball:** Unpack a release tarball outside the checkout and build a native program.
10. **Selfhost & cache invalidation:** Run fresh, warm, and fast `scripts/selfhost.sh` with a pre-migration compiler present; modify a transitive external sibling and verify both compiler and eval reuse invalidate (`reuse-v5` → `reuse-v6`); compare generated LLVM IR byte-for-byte across two checkout locations.
11. **All runtime consumers:** Exercise `toolchain=` overlays, debugger builds, interpreter tensor execution, CPU tensor builds, and Metal tensor builds.

---

## 8. Finalized decisions

| Topic | Decision |
| --- | --- |
| Intra-`std` imports | Allow both bare (`"vec"`) and `"std:vec"` — one uniform rule across all units |
| Intra-external-library imports | Allow both bare (`"tensor"`) and self-prefixed (`"ml:tensor"`) — one uniform rule across all units |
| Legacy `$TINFOLD_HOME/lib/` | Disregard legacy; fail fast with reinstall instructions |
| Directory layout | Top-level `std/`, `runtime/`, `libs/` (drop `lib/`) |
| PR granularity | Two PRs: PR 1 (resolver + syntax) → PR 2 (physical layout) |
| Sandbox `--imports` | Disregard legacy; clean cutover on existing `--imports` flag |
