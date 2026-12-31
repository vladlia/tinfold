# Source libraries, `TINFOLD_HOME`, and testing

**Status:** proposed design (Stage 0 specification).

Tinfold distributes libraries as plain source code via GitHub — no central registry, no binary package format, and no version solver. A local directory copy works identically without ever touching GitHub. Everything lives under one `TINFOLD_HOME` root so the compiler, standard library, external libraries, and every tool (`tinfold-lsp`, `tincode`, `tinstudy`, `langref`, `memory-profiler`, `tinllm`, `zed`) resolve the same toolchain and library set.

All tooling is written in Tinfold. The C11 seed (`bootstrap/`) resolves only bare paths and `std:` imports ([Decisions](DECISIONS.md#1-seed-expressive-and-trusting-the-tinfold-compiler-complete-and-checking)).

## 1. Design goals and acceptance criteria

Every implementation phase must meet all [five goals](DECISIONS.md#13-what-every-solution-optimizes-for) and verify them with measurements before merging:

| Goal | Architectural commitment | Acceptance check |
| --- | --- | --- |
| **Speed** | Dependency resolution and compilation never touch the network. Manifests and `config.json` are parsed once at startup into a small library table; import lookup is one prefix match. Shared immutable snapshots avoid re-downloading the same repo commit. `@test` and `@test(comptime)` bodies are skipped in normal `build`/`run`, and `comptime meta.require` runs only on generic instantiation with zero runtime code. External libraries use on-demand lowering like `std/`. | Measure before/after: no-manifest compile startup delta, warm project build time, 50-dep manifest resolution time, and `tinfold test` throughput. |
| **Low memory use** | Manifest, lockfile, and config JSON parsing run in a short-lived driver arena (`std:json`) freed before compilation. Streaming HTTPS downloads and ZIP extraction write directly to disk under fixed buffer and resource limits. Each test runs in a fresh `with arena` reclaimed on exit. | Measure peak RSS during manifest load, large archive fetch/extract, and test suite execution. |
| **Compact source** | Reuses `std:json`, `std:sha256`, `std:http/client`, `std:tls`, `std:zip`, `std:worker`, and the compiler's `driver/paths.tin` / `driver/toolchain.tin` / `tables/target.tin` tables. No TOML parser, no SAT/PubGrub solver, no `git`/`curl`/`tar` subprocess glue, and no Rust. Network/archive fetching lives in a separate pure-Tinfold `tinfold-lib` binary so TLS/HTTP/ZIP never enter the compiler's bootstrap graph or bloat the compiler binary. | Measure compiler binary size delta (must stay near zero for fetch features) and lines added; compare any new `std/` library modules against established Rust counterparts per [DECISIONS.md §13](DECISIONS.md#13-what-every-solution-optimizes-for). |
| **Tinfold idioms** | Explicit `ModuleOrigin` (`Program`, `Standard`, `External`) and `DepSource` (`GitHub`, `Local`) enums, borrows, optionals, `match`, `std.Eq`-based assertions, `?` error propagation in `@test`, `std:worker` recovery, `comptime meta.require(...)`, and symmetric CLI / env / programmatic configuration in `tables/target.tin`. | Zero boolean privilege flags (`from_lib` overloaded as `is_std`), zero hard-coded name lists. |
| **Human readability** | Plain names (`TINFOLD_HOME`, `tinfold.json`, `tinfold.lock`, `tinfold lib`, `tinfold home`, `tinfold test`, `tinfold eval`, `libs/ml`, `libs/data`, `std:test`, `meta.require`). Every failure reports exact `file:line` (and column where applicable) plus the rule or assertion that failed. | Every new diagnostic has exact `diag_*` fixtures and passes `scripts/diagnostics-coverage.sh`. |

## 2. `TINFOLD_HOME` layout and discovery

One directory root holds an installed Tinfold toolchain and its cached libraries:

```text
$TINFOLD_HOME/
├── bin/
│   ├── tinfold
│   ├── tinfold-lib          # pure-Tinfold fetcher/archive helper invoked by `tinfold lib`
│   └── tinfold-lsp
├── std/                                 # includes drop.tin
├── runtime/                             # includes tinfold-rt.c
├── deps/
│   └── <owner>/<repo>/<40-char-sha>/
│       ├── .complete                    # written inside temp dir before atomic rename
│       ├── .skipped-symlinks            # relative paths of symlinks skipped during extraction
│       └── src/                         # immutable extracted repository snapshot
├── config.json                          # global library installs and local path links
└── config.lock                          # lockfile for global GitHub installs (same schema as tinfold.lock)
```

### Separation of discovery concerns

Toolchain discovery, project discovery, and source-root selection are independent and can each be passed explicitly by callers such as `tinfold-lsp` or embedded compiler APIs:

1. **Toolchain (`TINFOLD_HOME`)** — added as `ToolSetting.Home` (`--home=`, `TINFOLD_HOME`) in `compiler/src/tables/target.tin` and `ToolSettings` in `compiler/src/driver/toolchain.tin`:
   1. `--home=<dir>` CLI flag (or `ToolSettings.home`).
   2. `TINFOLD_HOME` environment variable.
   3. Walk up from the executable to find a toolchain, including a compiler under `build/stage2/` in a checkout. A linked installation's wrapper supplies its own home by default.
   4. Fall back to `~/.tinfold`.

   The selected home must contain both `std/drop.tin` and `runtime/tinfold-rt.c`. The compiler resolves each source directory independently, so they can link to different locations. The selected home still owns `bin/`, `deps/`, `config.json` and `config.lock`. An incomplete explicit home fails with `E0911`. An installation using the old single library directory needs a fresh install. Run `scripts/install-home.sh --home <dir>` from a built checkout.

2. **Project manifest (`tinfold.json`)**:
   - Unless `--no-manifest` is passed (used by isolated scripts and compiler evals), `tinfold` walks upward from the entry `<file.tin>` (or `--manifest=<file>`) stopping at the first `tinfold.json` (or filesystem root).
   - Passing `--source-root <dir>` overrides the program's source root without disabling manifest loading; `--no-manifest` disables upward manifest discovery.
3. **Source root**:
   - Explicit `--source-root <dir>` → `tinfold.json`'s `"source_root"` (resolved relative to the manifest directory, default `"."`) → entry file's parent directory.

### `tinfold home` and tooling standardization

- `tinfold home [--json]` prints the resolved `TINFOLD_HOME`, `tinfold`, `tinfold-lib`, `tinfold-lsp`, `std`, `runtime`, and active libraries.
- `tools/lsp`, `tools/tincode`, `tools/tinstudy`, `tools/langref`, `tools/memory-profiler`, `tools/tinllm`, and `tools/zed` all resolve the toolchain and libraries through `TINFOLD_HOME` instead of ad-hoc `TINFOLD` / `TINFOLD_COMPILER` / `build/stage2` lookups.
- `tinfold-lsp` shares the compiler's `SourceRoots` and manifest loader directly, so external libraries automatically get go-to-definition, hover, completion, and diagnostics.
- `scripts/install-home.sh [--home <dir>]` copies binaries, `std/` and `runtime/` into the home and registers local `ml` and `data` links. Add `--link` for development. This links the source trees and installs wrappers that run the checkout's binaries while keeping the installation's configuration and dependency cache.

## 3. Libraries, namespaces, and repository layout

### Explicit module origin (`ModuleOrigin`)

The compiler records the origin of each module when it resolves the import.

```tin
pub type ModuleOrigin enum[u8] {
    Program = 0;
    Standard = 1;
    External = 2;
}
```

Privileges and policies derive independently from `ModuleOrigin`:

| Origin | `@internal` / `asm` | On-demand lowering | Shadowable | Can import |
| --- | --- | --- | --- | --- |
| `Standard` (`std:`) | Allowed (`E0440`–`E0442` enforce `Standard` only) | Yes | Never | `Standard` only |
| `External` (registered lib `<name>:`) | Forbidden | Yes (`--check-library` checks all) | By higher override layer only | `Standard`, own modules, and `<name>`'s declared deps |
| `Program` | Forbidden | No (all functions checked) | — | `Program`, `--module`, `--import-root`, `Standard`, and project/global `External` libs |

An external library can **never** import program modules or undeclared external libraries.

### Canonical module identity and import resolution

In source, a colon separates a library namespace from the path under its source root. For example, the following imports can appear in the same program.

```tin
import "std:vec"
import local "image/png"
import codec "image:png"
```

- `std:vec` loads `$TINFOLD_HOME/std/vec.tin`. Named modules, program directories and external libraries cannot override this choice.
- `image/png` looks for a named module, then the file under the program's source root, then under each `--import-root`. No library is searched.
- `image:png` loads `png.tin` under the registered `image` library's `source_root` (defaulting to the library directory). No program directory is searched.

In a library, a bare import starts at the library's source root. Prefer `import "tensor"` inside `ml`, even from `tensor/delta.tin`. It refers to the same module as `import "ml:tensor"` and still works if a consumer renames an ordinary library. The compiler-generated imports for tensor and flow syntax require the registered names `ml` and `data`, respectively.

The compiler checks each external dependency against the importing library's declarations before consulting the resolution cache. A successful import from one library cannot authorize another. The [sandbox](SANDBOX.md#4-imports) checks the normalized source spelling, including the namespace, before lookup. Canonical paths must stay inside the selected root, including through symlinks.

Module identity combines origin and slash-separated logical path. In the example above, `local` and `codec` both have logical path `image/png.tin`. They define distinct types under `user.image.png` and `image.png` even if their physical files coincide. The debugger can show the same filename for both because DWARF retains the deterministic logical path. A program may have an `image/` directory but cannot declare `module image` when the `image` library is loaded. Merely registering a library does not reserve its namespace in code.

See [module paths and visibility](LANGUAGE.md#module-paths-and-visibility) for spelling, normalization and migration from `lib:`.

### First-party libraries in this repository

The root `tinfold.json` registers `ml`, `data`, `firebase`, `s3`, `image` and `apns` from `libs/`. All six have ordinary external-library privileges. The compiler itself depends only on the standard library and local compiler modules, so bootstrapping works offline.

## 4. Manifest, lockfile, and resolution rules

### `tinfold.json`

Parsed with `std:json` inside a temporary driver arena:

```json
{
  "name": "my-app",
  "source_root": ".",
  "deps": {
    "ml": {
      "github": "owner/tinfold",
      "ref": "v0.0.1",
      "subdir": "libs/ml"
    },
    "data": {
      "path": "../tinfold/libs/data"
    }
  }
}
```

- **`name`** (optional): logical library name (`[a-z][a-z0-9_-]*`, excluding `"std"` and `"lib"`). Required for a library that tests or evaluates itself via `tinfold test` / `tinfold eval` so its own files can import `"<name>:..."` under one canonical identity without self-dependencies or global links.
- **`source_root`** (optional, default `"."`): relative path (no `..` escape outside project root unless explicit) to program source files.
- **`deps`** (optional): map from logical library name (`[a-z][a-z0-9_-]*`, excluding `"std"` and `"lib"`) to `DepSource`:
  - `GitHub`: `{ "github": "<owner>/<repo>", "ref": "<tag|branch|sha>", "subdir": "<optional-subpath>" }`
  - `Local`: `{ "path": "<relative-or-absolute-dir>" }` (resolved relative to the directory containing that `tinfold.json`).
- Unknown fields, invalid identifiers (`owner`, `repo`, `ref`, `subdir` with `..` or leading `/`), or malformed entries fail at startup with `tinfold.json:<line>:<col>`.

### Dependency graph and `tinfold.lock`

A library directory (local or GitHub) may contain its own `tinfold.json` declaring dependencies on other libraries:

- **Deterministic flat resolution:** Walk dependencies in deterministic order starting from the root project. Every logical library name resolves to at most one entry in the build (no multi-version diamonds).
- **Root wins before traversal:** Root entries in `tinfold.json` (and per-invocation `--lib` / `TINFOLD_LIBS` overrides) replace any transitive request for the same library name *before* descending into that library's manifest.
- **Diamonds & cycles:** Two transitive requests for the same library name must have **identical normalized source specifications** (same `github`, `ref`, and `subdir`, or same canonical local path); otherwise resolution fails with a conflict diagnostic naming both requesters unless the root manifest explicitly pins the dependency. This guarantees offline lockfile verification never sees two incompatible requested `ref`s for one locked entry. Dependency manifest cycles fail with a cycle diagnostic listing the chain.
- **Remote manifest confinement & hash coverage:** A downloaded GitHub library's `tinfold.json` may only declare `GitHub` dependencies or relative `path` dependencies whose canonicalized target stays strictly inside the same extracted repository snapshot. Absolute paths or `..` escapes in remote manifests are rejected. Every permitted in-snapshot relative dependency is normalized as a GitHub-backed entry inheriting the enclosing repository's `(github, ref, rev)` with its own normalized `subdir` and its own `sha256` entry in `tinfold.lock`, so `tinfold lib verify` and `--verify-deps` cover sibling libraries too. Inherited entries always follow their enclosing snapshot atomically: `tinfold lib update <child>` refuses independent updates, and updating any member of a connected inheritance group (including when two siblings share a third in-snapshot library from the same `(github, ref)`) advances the entire connected group atomically to the same `rev` (covered by a selective-update fixture).
- **Lockfile (`tinfold.lock`):** Written atomically (write temp + rename) by `tinfold lib fetch` and `tinfold lib update` alongside `tinfold.json`. Omitted when no GitHub deps are reachable. Unreachable entries are pruned on `fetch`/`update`.

```json
{
  "version": 1,
  "deps": {
    "ml": {
      "github": "owner/tinfold",
      "ref": "v0.0.1",
      "subdir": "libs/ml",
      "rev": "c94acb57...",
      "sha256": "a3f1..."
    }
  }
}
```

- Recording the normalized requested `ref` alongside the resolved 40-char `rev` allows **offline stale-lock detection**: editing `"ref": "v0.0.1"` to `"v0.0.2"` in `tinfold.json` is immediately caught offline because the lock's `ref` no longer matches.
- `tinfold lib fetch` preserves existing locked `rev`s whenever `(github, ref, subdir)` still match; if a newly added library from the same `(github, ref)` joins an already-locked inheritance group at `rev` `X`, `fetch` reuses `X` for the new library (never silently upgrading locked entries) and fails directing an explicit `tinfold lib update` if the new library's `subdir` cannot be satisfied at `X`. `tinfold lib update [name]` re-resolves mutable refs from GitHub and updates `rev` and `sha256` atomically across any connected inheritance group.

### Content hash (`sha256`) and cache trust model

- **Deterministic tree hash (`tinfold-tree-v1`):** Computed with `std:sha256` over the library root (the `subdir` tree when `subdir` is set, otherwise the repo root):
  1. Collect all regular files under the library root (empty directories excluded), with paths normalized to UTF-8 relative paths using `/` separators.
  2. Sort entries lexicographically by raw UTF-8 path bytes.
  3. Feed `b"tinfold-tree-v1\n"`, then for each file feed `u32_le(path.len) || path_bytes || u64_le(file.len) || file_bytes`.
  - Cross-platform golden fixtures verify identical hashes on macOS and Linux.
- **Shared repo cache without collisions:** `$TINFOLD_HOME/deps/<owner>/<repo>/<rev>/` holds a single atomic publication unit with `src/` (the extracted repository snapshot), `.skipped-symlinks` (newline-separated relative paths of any symlinks skipped outside the initially requested `subdir`), and `.complete` (a sibling marker written inside the temporary directory *before* atomic rename, outside `src/` so neither metadata file participates in root-level hashing). Every requested `subdir` — on both fresh fetches and cache hits — is validated against `.skipped-symlinks` and rejected if any skipped symlink falls inside it. Each library's `sha256` in `tinfold.lock` hashes its own subtree under `src/` (`src/<subdir>` when `subdir` is set, otherwise `src/`).
- **Trust boundary:** Normal offline builds verify that `<rev>/.complete` and `<rev>/src/` exist (fast path). `tinfold lib verify` and `--verify-deps` (recommended in CI) recompute `sha256` for every locked library and fail on any mismatch.

### Override precedence (reproducible by default)

Four clean layers, from highest to lowest (`$TINFOLD_HOME/deps/` is storage, not an override layer):

1. **Per-invocation override (`override`):** `--lib <name>=<dir>` (repeatable) and symmetric `TINFOLD_LIBS` (comma-separated `<name>=<dir>` entries, split on first `=`, with `\,` escaping literal commas; programmatic `ImportOptions.libs`). CLI flags override `TINFOLD_LIBS`.
2. **Local dev overrides (`local-override`, outside committed project files):**
   - **Per-project (`tinfold.local.json`):** A gitignored file beside `tinfold.json` (like `.env.local`) with `{"deps": {"ml": {"path": "../tinfold/libs/ml"}}}`. Managed via `tinfold lib override <name> <dir>` and `tinfold lib unoverride <name>`.
   - **Machine-wide (`$TINFOLD_HOME/config.json` `"overrides"`):** Applies across all projects on the machine. Managed via `tinfold lib --global override <name> <dir>` and `tinfold lib --global unoverride <name>`.
   - Per-project `tinfold.local.json` takes precedence over machine-wide `"overrides"`. Both **only redirect dependencies already declared** by `tinfold.json` (or transitive manifests) — they never inject undeclared libraries into a project, so missing dependencies are still caught locally before pushing to GitHub.
   - Pass `--no-overrides` or set `TINFOLD_NO_OVERRIDES=1` to disable Layer 2 and verify exact CI/GitHub resolution locally.
3. **Project manifest (`manifest`, `tinfold.json` + `tinfold.lock`):** Committed to git with GitHub references (or in-repo relative paths). When cloned from GitHub, no local override file is present, so the committed GitHub references and lockfile are used directly.
4. **Global defaults (`global`, `$TINFOLD_HOME/config.json` `"deps"` + `$TINFOLD_HOME/config.lock`):** Local links (`tinfold lib link`) and global installs (`tinfold lib add --global`), used **only** for manifest-free single-file programs (or when `--no-manifest` is passed).

During builds, default mode is quiet on success; `--verbose` logs `TINFOLD_HOME`, `std`, and each resolved external library with its layer (`[override]`, `[local-override]`, `[manifest]`, `[global]`), path, and locked `rev`. `tinfold lib list` and `tinfold home --json` inspect the same resolution table on demand.

## 5. Offline resolution and native GitHub fetching

### Offline resolution guarantee

Dependency resolution and compilation (`build`, `run`, `check`, `lint`, `test`, `eval`) **never** initiate network access. (Executed user programs under `run`, `test`, or `eval` may still use networking unless restricted by `--sandbox`.) If a declared GitHub dep is uncached or `tinfold.lock` is missing/stale, compilation stops with a driver diagnostic pointing to `tinfold.json` and stating that `tinfold lib fetch` is required.

### Pure-Tinfold `tinfold-lib` transport

To keep TLS, HTTP client, and archive extraction out of the compiler's bootstrap graph and ordinary binary size, `tinfold lib` delegates network and archive operations to a separately built pure-Tinfold binary at `$TINFOLD_HOME/bin/tinfold-lib` (with symmetric programmatic APIs for credentials and options):

1. **Resolve ref → commit SHA:** HTTPS `GET https://api.github.com/repos/<owner>/<repo>/commits/<ref>` (`Accept: application/vnd.github.sha`, `User-Agent: tinfold`). Skipped when `ref` is already a 40-char lowercase hex SHA.
2. **Credentials:** Optional `GITHUB_TOKEN` env var (or programmatic `FetchOptions.token`) sends `Authorization: Bearer <token>` only to `api.github.com` / `github.com`. Per [HTTP client](HTTP-CLIENT.md#rules), `Authorization` is stripped automatically on cross-host redirects to `codeload.github.com`.
3. **Download ZIP archive:** HTTPS `GET https://api.github.com/repos/<owner>/<repo>/zipball/<rev>` (bounded redirect limit, streaming `stream = true` over `std:tls`). GitHub zipballs use ZIP + DEFLATE, so no separate gzip layer is required on this path.
4. **Safe, bounded extraction:** Stream-extract via `std:zip` into `$TINFOLD_HOME/deps/.tmp/<pid>-<rand>/` under explicit resource limits:
   - Max compressed download size (default 64 MiB), max extracted total size (default 256 MiB), max entry count (default 10,000), max single file size (default 16 MiB), max path length (default 512 bytes).
   - Reject `..`, absolute paths, hardlinks, FIFOs/devices, duplicate paths, and ASCII case-folding collisions (protecting case-insensitive filesystems such as macOS APFS). Symlinks are never materialized: every symlink entry's normalized relative path is recorded in `.skipped-symlinks` (outside `src/`), and any symlink falling inside a requested `subdir` fails extraction or cache validation; symlinks outside requested `subdir`s (such as unrelated test fixtures elsewhere in a monorepo, e.g. `evals/mainline/support/named_modules/alias.tin`) are safely skipped without creating files on disk.
   - Strip GitHub's single top-level `<repo>-<rev>/` directory prefix into `.tmp/<pid>-<rand>/src/`, write `.tmp/<pid>-<rand>/.skipped-symlinks`, validate requested `subdir`s against it, compute `sha256` for requested `subdir`s, write `.tmp/<pid>-<rand>/.complete`, and atomically rename the directory into `$TINFOLD_HOME/deps/<owner>/<repo>/<rev>/` (using a lockfile to serialize concurrent fetches of the same commit).

**Prerequisites in `std/` before Phase 3 enables token-bearing requests:**
- Completed [TLS 1.3](TLS.md) including full X.509 certificate chain and hostname validation (not only signature verification).
- Completed [HTTP client](HTTP-CLIENT.md) Phases 2–4 (DNS, `https`, bounded redirects, streaming, credential scoping) with private-repository integration tests.
- Pure-Tinfold `std:zip` (DEFLATE + ZIP reader).

### CLI subcommands

| Command | Behavior |
| --- | --- |
| `tinfold lib fetch [--global]` | Resolve `tinfold.json` (or `$TINFOLD_HOME/config.json` with `--global`) + transitive manifests, download missing GitHub snapshots into `$TINFOLD_HOME/deps/`, write or verify `tinfold.lock` (`config.lock`). |
| `tinfold lib update [name] [--global]` | Re-resolve mutable GitHub refs for `name` (or all deps, advancing any connected in-snapshot inheritance group atomically), fetch new snapshots, and update `tinfold.lock` (`config.lock`). |
| `tinfold lib verify [--global]` | Recompute `sha256` for every locked GitHub library in `$TINFOLD_HOME/deps/` and fail on any mismatch or missing file. |
| `tinfold lib add <name> <spec> [--global]` | Add a library to `tinfold.json` (or `$TINFOLD_HOME/config.json` with `--global`), fetching and updating the lockfile immediately for GitHub specs. `<spec>` is `owner/repo[@ref][//subdir]` or a local path. |
| `tinfold lib link <name> <dir>` | Register a local directory as a global default in `$TINFOLD_HOME/config.json`. |
| `tinfold lib unlink <name>` | Remove a local link from `$TINFOLD_HOME/config.json`. |
| `tinfold lib list` | Print each resolved library, its source layer, and its path or `rev`. |
| `tinfold home [--json]` | Print resolved `TINFOLD_HOME`, binaries, `std`, `runtime`, and active libraries. |

## 6. Testing, compile-time checks, and library evals

Testing has three layers, all in pure Tinfold, with exact `file:line` reporting on every failure.

### 6.1 Runtime unit tests (`@test` + `std:test`)

Mark a function in any `.tin` file with `@test`. Run the file with `tinfold test path/to/file.tin`. An `@test import` makes a module available only during testing. Normal builds parse tagged functions and discard them, so production code cannot call them.

```tin
@test import test "std:test"

@test
fun adds_numbers(t: &!test.T) {
    test.eq[usize](t, 5, 2 + 3);
}

@test
fun reads_header(t: &!test.T) {
    header := b"OK";
    if header.len < 2 {
        test.fail(t, "short header");
        return;
    }
    test.eq[u8](t, b'O', header[0]);
    test.eq[u8](t, b'K', header[1]);
}
```

Use a fail-fast assertion for a precondition such as the length check above. Once indexing is safe, the two independent checks can report both mismatches in one run.

#### Runtime signatures

| Signature | Behavior |
| --- | --- |
| `fun example()` | A normal return passes. |
| `fun example() -> void ! E` | Returning an error, including through `?`, fails the test. |
| `fun example(t: &!test.T)` | The runner supplies a fresh context. Any recorded failure fails the test. |
| `fun example(t: &!test.T) -> void ! E` | Either a recorded failure or a returned error fails the test. |

The parameter and import alias may have any valid names. The context must be a single mutable borrow. Pass it directly to helpers that take `&!test.T`. Parameterless tests create no context. There is no thread-local test state.

#### The `std:test` module

All assertions take the context first. Comparisons put the expected value before the actual value. A failed comparison logs a message, records the failure and continues.

| Assertion | Checks |
| --- | --- |
| `test.expect(t, cond, msg)` | Boolean condition with a `&str` message |
| `test.eq(t, want, got)` | Equal values using `Eq` |
| `test.ne(t, unwanted, got)` | Unequal values |
| `test.eq_str(t, want, got)` | Borrowed strings |
| `test.eq_slice(t, want, got)` | Borrowed slices of `Copy + Eq` elements |
| `test.approx_f64(t, want, got, eps)` | Absolute difference at most `eps` |

- `test.fail(t, msg)` stops the test unconditionally. `test.ok(t, res)` unwraps a success or stops on an error. `test.err(t, res)` records a failure on success and returns `void`.
- `test.failed(t)` reports whether a check has failed. `test.log(t, "message")` prints the test name and message without recording a failure.
- `test.temp_dir(t)` returns a fresh directory path as a byte buffer. `std:fs` removes the directory and its contents at process exit. Use `--isolate` for a separate process per runtime test.
- The generated runner uses `test.context`, `test.run`, and `test.run_result` to initialize state and invoke a typed callback. Test authors only need to declare the parameter.

Each runtime test runs in a fresh arena inside a `std:worker` recovery boundary. A caught panic fails the test and the runner continues with the next one. Process-global state survives recovery. Double panics and process exits can terminate the runner.

- **Discovery & library self-testing:** `tinfold test [path] [--filter=<substr>] [--interpret] [--isolate] [--verbose]` discovers `.tin` files under the current project/library root (or explicit `path`), automatically excluding `evals/`, `.git/`, `build/`, `deps/`, `.worktrees/`, and nested subdirectories containing their own `tinfold.json`. Transitive dependencies' tests do not run unless explicitly targeted. Any `main` function in a discovered module is excluded from the synthesized test runner entry point. When the target `tinfold.json` declares `"name": "<lib>"`, `tinfold test` (and `tinfold eval`) registers `<lib>` → the manifest's `source_root` and loads every discovered file under canonical identity `<lib>/<rel>.tin`, so internal imports (`import "tensor"` or `import "ml:tensor"`) and discovered test files refer to the exact same module once.

The runner stores generated source at `<cache-dir>/<target>/test-harnesses/<sha256>/runner.tin`. It compares the generated bytes before reuse. Read-only misses, disabled caching and unavailable cache directories use private temporary sources. Manifest discovery starts at the test target. A generated source never inherits the cache directory's project. Compiler errors and panic traces name the original source.

Native tests share [verified executables](COMPILER.md#kept-programs) between the default runner and `--isolate`. The runner prepares files concurrently within `--jobs`, then launches them in discovery order. The default uses one process per file and `--isolate` uses one per runtime test. Use `--verbose` to see executable cache hits. The interpreter bypasses executable reuse. With `--interpret --isolate`, each runtime test starts a separate interpreter process.

Runtime tests execute on every invocation. Each completed test appends `TF_TEST_V1 <index> PASS` or `TF_TEST_V1 <index> FAIL` and a newline to a private report file. Indices are zero-based discovery positions within the file, including compile-time tests in the numbering. The parent checks the sequence against the selected runtime tests. Even a successful process exit fails the run if a record is missing, repeated or unexpected. Output printed by a test cannot satisfy the check. Code running inside a test can read `TINFOLD_TEST_REPORT` and modify the report, so this protocol assumes trusted tests.

### 6.2 Compile-time unit tests (`@test(comptime)`)

A file containing only compile-time tests runs through `tinfold check`. A silent success can use the [check cache](COMPILER.md#successful-checks) across invocations. Use `tinfold test <path> --verbose` to see a hit or `--fresh` to force evaluation. Files containing both kinds of test still evaluate compile-time tests when compiling their runtime harness.

Functions marked `@test(comptime)` take no parameters and cannot request a runtime context. They are pure functions evaluated by the compiler's MIR `comptime` evaluator **only during `tinfold test`** — skipped in normal `build`/`run`, requiring no LLVM/clang link step, and respecting all budgets in [Comptime](COMPTIME.md#5-budgets-and-limits).

```tin
@test(comptime)
fun tensor_tile_invariants() {
    check_tile[f32, 16]();
    check_tile[f32, 32]();
}
```

- Any `meta.require`, `meta.error`, or `@panic` (`E0707`) failure inside `@test(comptime)` reports the failing `file:line` and comptime call trace.

### 6.3 Always-on compile-time checks (`std:meta`)

When an invariant must be checked during **every** real compilation (such as a generic type or const-generic contract), `std:meta` provides three self-documenting operations — all reporting `file:line:col` plus the comptime/instantiation trace:

| Function | Purpose | Implementation |
| --- | --- | --- |
| `meta.require(cond: bool, msg: &str)` | Compile-time precondition / generic instantiation invariant (`comptime meta.require(N > 0, "...")`; zero runtime code when true). | Ordinary `std:meta` wrapper (`if !cond { @meta_error(@str_as_bytes(msg)); }`) — no new intrinsic. Primary `E0724` span is the `comptime` invocation / generic instantiation site, with the `meta.require` call in the comptime trace. |
| `meta.error(msg: &str)` | Unconditional diverging compile-time rejection (e.g. unsupported reflected type in `comptime if`). | Existing `@meta_error` (`E0724`). |
| `meta.error_at(span: SourceSpan, msg: &str)` | Span-anchored diagnostic for `@[...]` lexeme DSLs and `@ast` rewrites. | Existing `@meta_error_at` (`E0724`, `E0725`). |

### 6.4 Per-library `evals/` directories (`tinfold eval`)

Run `tinfold eval [dir]` or `tinfold test --evals [dir]`. Both commands discover `.expect` files under the selected directory. With no argument they use `evals/` if present, otherwise the current directory. A helper `.tin` file can live alongside cases without its own expectation. The suite uses the nearest enclosing `tinfold.json` unless you pass `--no-manifest`. Relative fixture paths resolve from the suite directory.

The library commands and `tinfold-evals` share the [Tinfold runner](../tools/runner/suite.tin), including exact byte comparisons, diagnostic tests, per-case environment settings, platform requirements and `file=` overrides. Library output names the `.expect` files and ends with an eval count. The gate names the `.tin` cases and accepts `--reuse <dir>` for unchanged results.

- `--interpret` runs program cases in the interpreter. Compile-only checks keep their requested command. `--isolate` disables grouping and batch checks.
- `--jobs=N` sets the suite-wide worker limit. Child compilers each get one job. Compatible diagnostic cases share a batch worker. Small native suites that fit in the available jobs use individual executables. Larger suites can group compatible cases into one build and run each in a separate process.
- Library evals execute on each invocation. Use `--fresh` to bypass the compiler caches, or `--cache-mode=read-only` to consume existing artifacts without publishing changes. The library runner gives each case 90 seconds.

## 7. Diagnostics and exit codes

### Exit codes

Aligned with [Compiler](COMPILER.md#driver):

| Code | Meaning |
| --- | --- |
| `0` | Success (all tests/evals passed, or command succeeded) |
| `1` | Rejected source, compile-time test failure, or runtime test/eval failure |
| `2` | Driver, usage, CLI flag, manifest/lockfile I/O, or network fetch error |
| `3` | Uncaught runtime panic outside the test runner |

### Planned diagnostics

Individual messages will be registered in [Diagnostics](DIAGNOSTICS.md) alongside exact `diag_*` evals as each phase lands. Manifest and lockfile diagnostics carry `file:line:col` spans (extending the driver diagnostic contract in [Diagnostics §2](DIAGNOSTICS.md#2-diagnostic-model) to permit optional file spans on config/manifest errors, while CLI-flag `E09xx` errors remain spanless):

| Code / Range | Area | Examples |
| --- | --- | --- |
| `E0724` (existing) | `std:meta` | `meta.require` / `meta.error` / `meta.error_at` failure with `file:line:col` + comptime trace |
| `E0929`–`E0939` (reserved) | Libraries & `TINFOLD_HOME` | Invalid `tinfold.json` / `tinfold.lock` (with `file:line:col`), reserved `std` or `lib` library name, missing offline dependency (run `tinfold lib fetch`), stale `tinfold.lock`, transitive dependency conflict or cycle, remote manifest path escape, lockfile `sha256` mismatch, unsafe/oversized archive entry, invalid `--lib` / `TINFOLD_LIBS` value, missing `data`/`ml` library for `flow`/`tensor` syntax |

## 8. Phased delivery

| Phase | Scope | Usable by itself |
| --- | --- | --- |
| **1. `TINFOLD_HOME` + local libraries** | `ModuleOrigin` enum + canonical `<lib>/` module identity; `ToolSetting.Home` (`--home`/`TINFOLD_HOME`), `tinfold home`, `tinfold.json` (local `path`), `--lib`/`TINFOLD_LIBS`, `tinfold lib {link,unlink,list}`, register `libs/ml` and `libs/data`, update `DECISIONS.md §2` + `evals/suites.txt` + `scripts/selfhost.sh`, `scripts/install-home.sh --link`, standardize all `tools/` + `tinfold-lsp`. | Full local multi-library workflow and unified toolchain for all tools without touching GitHub. |
| **2. `meta.require` + `@test` + `std:test`** | `meta.require` in `std:meta`, `@caller_loc`, `@test` / `@test import` / `@test(comptime)`, `std:test` assertions over `std.Eq` and borrowed slices, `tinfold test` (native, `--interpret`, `--isolate`). | Every library and user project can write runtime and comptime tests in pure Tinfold. |
| **3. Native GitHub fetch + lockfile (`tinfold-lib`)** | Separate pure-Tinfold `tinfold-lib` binary over completed `std:tls` + `std:http/client` (Phases 2–4) + `std:zip`, `tinfold lib {fetch,update,verify,add}`, transitive resolution + confinement, `tinfold.lock` (`ref` + `rev` + `tinfold-tree-v1` `sha256`), shared `$TINFOLD_HOME/deps/` cache. | Full GitHub source distribution with zero external tools and zero compiler-binary bloat. |
| **4. Pure-Tinfold `tinfold eval`** | Implement `.expect` suite execution in `tinfold eval` / `tinfold test --evals` for per-library `evals/` directories. | Libraries run full diagnostic/integration eval suites with zero Rust dependency. |
