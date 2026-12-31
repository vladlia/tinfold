# Tinfold Language Server and Editor Integration

This document specifies the design of `tinfold-lsp`, the foundational `lib/std/` additions it builds on, the compiler frontend adaptations that power it, and the Tree-sitter grammar and Zed extension. [Decisions](DECISIONS.md) · [Compiler](COMPILER.md) · [Diagnostics](DIAGNOSTICS.md)

## 1. Architecture and repository layout

`tinfold-lsp` is written in Tinfold and reuses the native compiler frontend in `compiler/src/` directly—lexer, parser, module loader, type and ownership checker, borrow checker, formatter, linter, diagnostics, and language tables—so IDE feedback matches `tinfold check`, `tinfold fmt`, and `tinfold lint` without maintaining a second frontend.

- **Self-hosting boundary stays untouched.** `bootstrap/` and `scripts/selfhost.sh` do not change. All compiler adaptations and new runtime intrinsics land in the native compiler (`compiler/src/`), `lib/std/`, and `lib/runtime/tinfold-rt.c` ([Decisions](DECISIONS.md) §1, §3).
- **Direct frontend reuse via `--import-root`.** The native compiler gains `--import-root <dir>`, allowing `tools/lsp/main.tin` to import `compiler/src/` modules directly and build into `build/lsp/tinfold-lsp` with the stage-2 native compiler (`tinfold build --release`).
- **Clear separation between library and tooling.** Reusable I/O, directory traversal, and JSON primitives live in `lib/std/` with `evals/mainline/` coverage. Editor-specific code lives under `tools/`.

```mermaid
flowchart LR
    Zed["Zed Editor"] -->|"syntax, brackets, outline"| TS["tools/tree-sitter-tinfold"]
    Zed -->|"WASM extension"| Ext["tools/zed"]
    Ext -->|"stdio JSON-RPC 2.0"| LSP["tools/lsp (tinfold-lsp)"]
    LSP --> Std["lib/std (stream, dir, json)"]
    LSP --> VFS["VFS Overlay + Module AST Cache"]
    VFS --> Front["compiler/src (--import-root)"]
    Front --> Index["IdeIndex (types, defs, refs, scopes)"]
```

| Path | Role |
| --- | --- |
| `lib/std/stream.tin` | Incremental `read(2)` (`stream.read_some`, `stream.read_stdin`), `stream.write` to an open descriptor, and `poll(2)` readiness (`stream.poll_read`, `stream.poll_stdin`) |
| `lib/std/dir.tin` | One-shot directory listing (`dir.read_dir`) and pure-Tinfold recursive directory walker (`dir.walk`, `dir.list_files_with_ext`) |
| `lib/std/json.tin` | Pure-Tinfold, arena-first JSON DOM (`JsonDoc`, `JsonVal`) and streaming `JsonWriter` |
| `tools/lsp/` | `tinfold-lsp` server, build script (`build/lsp/tinfold-lsp`), and automated stdio JSON-RPC protocol tests |
| `tools/tree-sitter-tinfold/` | Standalone Tree-sitter grammar (`grammar.js`), corpus tests, and queries (`highlights.scm`, `brackets.scm`, `indents.scm`, `outline.scm`) |
| `tools/zed/` | Zed WASM extension (`extension.toml`, `src/lib.rs`, `languages/tinfold/config.toml`) |

### Zed extension binary resolution

`tools/zed/` uses `zed_extension_api` to launch `tinfold-lsp` over stdio. It resolves the binary in order:

1. User-configured `lsp.tinfold.binary.path` in Zed settings (for example in `.zed/settings.json` for local repo dogfooding).
2. `tinfold-lsp` on `$PATH`.

TinCode also looks in `build/lsp/` of the root and in `~/.tinfold/bin/`, where `scripts/install-home.sh` puts the server.

## 2. Foundational `lib/std/` additions

Following [Decisions](DECISIONS.md) §1, §3, and §6, platform operations enter as thin `@sys_*` intrinsics declared in `compiler/src/tables.tin` and lowered to `lib/runtime/tinfold-rt.c` (`libSystem`-only). Because `compiler/src/` imports `std:io`, `std:file`, and `std:fs` during `scripts/selfhost.sh` stage 1 (interpreted by the Rust seed), the new native-only wrappers live in standalone modules—`lib/std/stream.tin` and `lib/std/dir.tin`, matching `lib/std/net.tin`—leaving `lib/std/{io,file,fs}.tin` and `bootstrap/` untouched. Higher-level APIs and data structures are pure Tinfold in `lib/std/`, using `with arena` and `<out>` allocation scopes where appropriate, and each addition ships with positive, negative, and error-message evals in `evals/mainline/`.

### 2.1 Incremental read and readiness polling (`std:stream`)

LSP framing (`Content-Length: N\r\n\r\n<body>`) reads from a pipe that never hits EOF until shutdown, and debounced checking needs to sleep without spinning while remaining immediately interruptible by incoming keystrokes.

| Intrinsic | Runtime adapter | Standard library surface (`lib/std/stream.tin`) | Semantics |
| --- | --- | --- | --- |
| `@sys_read_some(fd, dst)` | `tf_sys_read_some` (single `read(2)` into `dst`, retrying `EINTR`, mirroring `tf_tcp_read`) | `stream.read_some(fd: usize, dst: &!VecBuffer[u8]) -> usize ! IoErr`, `stream.read_stdin(dst: &!VecBuffer[u8]) -> usize ! IoErr` | Appends up to available capacity in one syscall; returns `0` on EOF. |
| `@sys_poll_read(fd, timeout_ms)` | `tf_sys_poll_read` (POSIX `poll(2)` with `POLLIN`, retrying `EINTR`) | `stream.poll_read(fd: usize, timeout_ms: i64) -> bool ! IoErr`, `stream.poll_stdin(timeout_ms: i64) -> bool ! IoErr` | Returns `true` if readable or hangup/EOF before `timeout_ms` elapses; `false` on timeout. |

### 2.2 Directory listing and recursive walk (`std:dir`)

Import path completion (`import alias "|"`) and workspace discovery need directory enumeration without risking leaked OS directory handles.

- **Directory handles** — `dir.read_dir` opens a directory with `@sys_open_dir` and defers `@sys_close_dir` so errors and panic unwinding also close the handle. Each `@sys_read_dir(handle, dst)` writes a kind byte and filename into a mutable byte slice. It returns the byte count, zero at EOF, or a negative value on failure. Tinfold skips `.` and `..`, grows the result vectors, and records offsets and lengths as it reads.
- **Entry kinds and types:** `DirEntryKind enum[u8] { Other = 0; File = 1; Dir = 2; Symlink = 3; }` (mapped from `d_type`, falling back to `fstatat` with `AT_SYMLINK_NOFOLLOW` when `DT_UNKNOWN`), `DirEntry`, and owning `DirEntries`.
- **Pure-Tinfold wrappers in `lib/std/dir.tin`:**
  - `dir.read_dir(path)` returns a flat `DirEntries` list allocated into the caller's scope (`<out>`).
  - Pure-Tinfold recursive directory walker (`dir.walk`) and extension-filtered file collector (`dir.list_files_with_ext`) built on `dir.read_dir`, using `with arena` for temporary path joins and skipping symlinks to avoid cycles.

### 2.3 Pure-Tinfold JSON codec (`std:json`)

`std:json` requires zero intrinsics and is designed for Tinfold's ownership and arena model:

- **Error codes:** `JsonErr` error type (`UnexpectedEof`, `InvalidToken`, `InvalidEscape`, `InvalidNumber`, `NestingTooDeep`, `LimitExceeded`, `MissingField`, `AllocFailed`)—plain `u16` error codes per [Decisions](DECISIONS.md) §8. See [JSON, constant-time bytes, and SHA-256](JSON.md) for the zero-DOM streaming reader and reflection codec.
- **Pool-backed DOM (`JsonDoc` + `JsonVal`):**
  - `JsonDoc` owns flat `VecBuffer` pools for values, array elements, object `(key, val)` pairs, and unescaped string bytes. One `Drop.drop(doc)` frees the entire document without per-node heap allocations.
  - Parsing accepts an `<out>` allocation scope (or runs inside a per-request `with arena`) and uses an internal scratch arena for transient parser state.
  - Accessors on `&JsonDoc` / `JsonVal`: `root`, `get`, `as_str`, `as_i64`, `as_f64`, `as_bool`, `as_array`, `as_object`, `is_null`.
- **Streaming `JsonWriter`:**
  - Wraps `&!VecBuffer[u8]` with zero intermediate DOM allocation: `begin_obj`, `end_obj`, `begin_array`, `end_array`, `field_str`, `field_i64`, `field_bool`, `field_null`, `field_obj`, `field_array`, and `elem_*` helpers.
  - Handles JSON string escaping (`"`, `\`, control bytes `< 0x20`) while preserving valid UTF-8 bytes directly.

## 3. Compiler frontend adaptations

All adaptations preserve existing CLI behavior, exit codes, diagnostic wording, and debug/release self-hosting IR fixed points.

### 3.1 Multi-root imports (`--import-root <dir>`)

- Extend `driver/args.tin` (and `tables.tin`) to accept one or more `--import-root <dir>` flags on `run`, `check`, `build`, and `lint`.
- Extend `driver/paths.tin` module resolution order:
  1. `std:*` resolves against `lib/std/` and `<name>:<path>` resolves in the registered library.
  2. Bare imports in a program resolve first against the active source root, then against each `--import-root` directory in flag order.
- This lets `tools/lsp/main.tin` import `compiler/src/` modules directly (for example `tinfold build --release --import-root compiler/src tools/lsp/main.tin -o build/lsp/tinfold-lsp`) without duplicating compiler source or modifying `bootstrap/`.

### 3.2 In-memory VFS overlay

- Introduce `SourceOverlay` mapping canonical file paths to in-memory byte slices (`canonical_path -> &Slice[u8]`) owned by the LSP server for all open documents (`didOpen` / `didChange`).
- Pass an optional overlay (`overlay: ?&SourceOverlay`) into `driver/modules.tin`. When loading a module, the loader checks the overlay before reading from disk, so unsaved edits in any open file—including imported sibling modules or edited `lib/std/*` files—take immediate effect.
- Normal CLI invocations pass `none`, keeping the existing disk-read path unchanged.

### 3.3 Source-root discovery and standalone module checking

- **Source-root resolution** for an open document:
  1. If `initializationOptions.sourceRoot` is configured, use it (resolved relative to the workspace root if not absolute).
  2. If `initializationOptions.imports` is configured, use the workspace root, or the file's parent directory for a file outside it. The root names the module that a list is about, so the file's own imports can't choose it.
  3. Otherwise, use the `source_root` of the nearest `tinfold.json` above the file, if it names one that holds the file.
  4. Otherwise, scan the open file's `import` paths and walk upward from the file's parent directory to the nearest ancestor where the bare imports resolve (checking both the VFS overlay and disk).
  5. Fall back to the file's parent directory.
- **Libraries** come from the same `tinfold.json`, `tinfold.local.json`, `tinfold.lock` and `TINFOLD_HOME` as in the compiler ([Libraries](LIBRARIES.md)), through `ide/project.tin`. Definition, hover, completion and diagnostics therefore reach into libraries.
  - An error in a manifest is a diagnostic of the open file. The check goes on without the libraries.
  - The files of a library can import each other under the library's own `name`, as they do in `tinfold test`. A local `image/png` and an external `image:png` can coexist. Navigation uses the module ID and its resolved physical path.
- **Standalone module checking (`allow_missing_main`):**
  - Add `allow_missing_main: bool` (default `false`) to `Checker` in `check/state.tin`.
  - When `true`, `check` skips `E0301` (`missing entry function 'main'`) and checks every top-level function, method, and `impl` in the target module directly.
  - Uninstantiated generic functions, structs, and traits are still indexed from the AST (names, type parameters, parameter/field signatures, and doc comments) so completion, hover, and go-to-definition work inside library files such as `compiler/src/syntax/parser.tin` or `lib/std/map.tin`.

### 3.4 Delimiter-aware parser recovery (`syntax/parser.tin`)

Normal CLI compilation remains fail-fast on the first syntax error ([Diagnostics](DIAGNOSTICS.md) §6), preserving every existing `diag_*` eval byte-for-byte. Recovery is gated by a `recover: bool` flag on the parser (default `false`; enabled by `tinfold-lsp`):

- **Error AST nodes and poison type:**
  - Add `Expr.Error` and `Stmt.Error` to `syntax/ast.tin`.
  - Add `TypeKind.Poison` to the type table as a poison type that unifies with any expected type without emitting cascading `E0501`–`E0505` type errors.
- **Delimiter-depth synchronization:**
  - When a parse error occurs in recovery mode, record the diagnostic, emit `Expr.Error` or `Stmt.Error`, and advance while tracking `( )`, `[ ]`, and `{ }` nesting depth:
    - In statement context: stop at `;` (consume) or `}` (leave for the enclosing block) at depth `0`.
    - In list/argument/field context: stop at `,`, `)`, `]`, or `}` at depth `0`.
- **Unclosed `(` / `[` guard:**
  - Treat an unclosed `(` or `[` as implicitly closed before `;`, `{`, or statement/declaration starter keywords (`let`, `return`, `if`, `for`, `match`, `defer`, `fun`, `pub`, `type`, `trait`, `impl`, `import`, `const`), preventing a single missing `)` while typing from swallowing the rest of the function or file. A list element can start with `if` or `match`, so these two close no list.
- **Cascade suppression:**
  - Suppress additional syntax diagnostics until at least one valid token is consumed after synchronization, keeping live squiggles focused on the real break point.

### 3.5 Opt-in `IdeIndex` (`ide: ?&!IdeIndex`)

Add an opt-in `ide: ?&!IdeIndex` field to `Checker` (`check/state.tin`):

- **Zero CLI overhead:** Normal CLI compilation passes `none`. No index structures are allocated or populated, and debug/release self-hosting LLVM IR remains byte-identical.
- **Indexed facts** (populated during type checking and declaration resolution):
  - **Expression types:** `Span -> TypeId` for expressions, patterns, and bindings.
  - **Resolved references:** `use_span -> DefTarget` covering locals, parameters, functions, types, struct fields, enum/error variants, trait methods, module aliases, and `import` path strings.
  - **Definitions:** `DefId -> DefInfo` storing kind, name, defining `FileId` + name span, full declaration span, formatted signature, ownership traits (`Copy` / `move-only` / `linear` / `Drop`), and leading `//` doc-comment span.
  - **Scope snapshots:** lexical local/parameter bindings and their active byte ranges per function body, used by completion at any cursor offset.

## 4. Event loop, memory model, and performance

### 4.1 Arena-per-iteration memory model

`tinfold-lsp` separates long-lived workspace state from per-message scratch memory:

- **Heap-owned long-lived state:** Open VFS document buffers (`canonical_path -> VecBuffer[u8]`), cached parsed ASTs for unchanged modules, the latest `IdeIndex` and published diagnostics per active document, and workspace configuration.
- **Per-iteration `with arena`:** Every event-loop iteration runs inside `with arena req_arena(...)`. Incoming JSON-RPC `JsonDoc` trees, response `JsonWriter` buffers, Tier-1 parse scratch, and transient path/URI conversions allocate from `req_arena` and are reclaimed in O(1) at the end of the iteration with zero heap fragmentation.

### 4.2 Two-tier realtime diagnostics

```mermaid
flowchart TD
    Msg["didOpen / didChange"] --> T1["Tier 1: Lex + Parse (recovery mode)"]
    T1 -->|"< 5 ms"| Pub1["Publish syntax diagnostics"]
    Pub1 --> Dirty["Mark document dirty + reset 100 ms deadline"]
    Dirty --> Poll["stream.poll_stdin(remaining_ms)"]
    Poll -->|"input ready"| Msg
    Poll -->|"timeout elapsed (or didSave)"| T2["Tier 2: Module load (cached ASTs) + Check + Borrow + Lint"]
    T2 --> Pub2["Publish full diagnostics + update IdeIndex"]
```

- **Tier 1 (instant, `< 5 ms` on every `didChange`):** Lexes and parses only the active buffer in recovery mode and publishes syntax diagnostics immediately so syntax feedback never lags typing.
- **Tier 2 (debounced ~100 ms via `stream.poll_stdin`, or immediate on `didSave`):**
  - Runs module resolution (reusing cached ASTs for unchanged `lib/std/*` and local imports), type + ownership + borrow checking (with `allow_missing_main = true` and `IdeIndex` enabled), and `tinfold lint` checks.
  - Secondary diagnostic labels map to LSP `DiagnosticRelatedInformation`.
  - Unused import and unused local lint diagnostics carry `DiagnosticTag.Unnecessary` (fade-out in editors) and are toggleable via `initializationOptions.lint` (default `true`).
- **Position encoding:** LSP defaults to 0-based UTF-16 code units (`line`, `character`), whereas compiler spans are byte offsets into the shared source buffer ([Diagnostics](DIAGNOSTICS.md) §2–§3). `tools/lsp/` converts between byte offsets and LSP `(line, utf16_col)` using each file's `line_starts` table; URI conversion normalizes `file://` percent-encoding to canonical filesystem paths.

### 4.3 Unchanged-module AST caching

- Keyed by `(canonical_path, content_hash)` (or VFS document version for open files).
- On Tier-2 checks, `driver/modules.tin` reuses parsed ASTs for unchanged `lib/std/*` and local imports rather than re-lexing and re-parsing the standard library on every edit.
- Invalidated automatically when a file changes in the VFS overlay or its on-disk content changes on `didSave` / watched-file notification.

### 4.4 Profiling, latency targets, and async escalation

| Operation | Target latency | Verification |
| --- | --- | --- |
| Tier-1 syntax diagnostics (single file, ~1k LOC) | `< 5 ms` | Protocol benchmark on `compiler/src/syntax/parser.tin` |
| Tier-2 full check + `IdeIndex` (warm AST cache) | `< 50 ms` typical, `< 150 ms` p95 | `--cpu-profile=summary` / `--mem-profile=summary` on `compiler/src/` |
| Completion / Hover / Go-to-definition (cached `IdeIndex`) | `< 10 ms` | Stdio JSON-RPC latency harness |
| Steady-state heap growth over 1,000 `didChange` iterations | `0` net leak | `--mem-profile=summary` leak check |

- **Built-in profiling:** Because `tinfold-lsp` is a native Tinfold binary, it directly supports `--cpu-profile=summary|folded` and `--mem-profile=summary|arena-chunks|trace` ([Compiler](COMPILER.md#driver)) for diagnosing hotspots and arena sizing.
- **Async escalation path:** The single-threaded `poll(2)` loop plus AST caching keeps the architecture simple and deterministic. If Tier-2 latency ever bottlenecks large workspaces, Tier-2 checking can be offloaded to a background `std:thread` worker communicating over `std:chan` with generation-counter cancellation—without changing the frontend or `IdeIndex` interfaces.

## 5. Configuration and protocol surface

### `initializationOptions`

```json
{
  "sourceRoot": "compiler/src",
  "home": "/path/to/.tinfold",
  "libraryRoot": "/path/to/tinfold/lib",
  "lint": true,
  "imports": { "solution": ["std:vec", "std:num"] }
}
```

- `sourceRoot` (optional string): Explicit source root for module resolution; overrides upward import-resolving discovery.
- `home` (optional string): The toolchain's directory, which holds `lib/` and the libraries of every project. The command line has `--home=<path>` and the environment `TINFOLD_HOME`. The option wins over the command line, which wins over the environment. Without any of them, the server searches as [the compiler does](LIBRARIES.md#separation-of-discovery-concerns).
- `libraryRoot` (optional string): Explicit standard library root (`lib/`) for `std/` imports when `tinfold-lsp` is installed outside the toolchain tree (can also be passed on the command line via `--lib <path>` or `--library-root <path>`). If neither executable-relative discovery nor `<workspace>/lib` finds `lib/`, the server emits a `window/logMessage` warning.
- `lint` (optional boolean, default `true`): Enables `tinfold lint` warnings and `DiagnosticTag.Unnecessary` hints during Tier-2 checks.

- `imports` (optional object): What each module can import, as [import lists](SANDBOX.md#4-imports) by module path from the source root. Modules without a list have no limit. The server can't tell whether a module will exist, so it doesn't report a list for an unknown one.

### Capabilities by delivery slice

#### Slice 1 — Design doc, Zed syntax support, and foundational `std/`

- This design document (`docs/LSP.md`) and `docs/README.md` link.
- `tools/tree-sitter-tinfold/`: full Tinfold grammar (`grammar.js`), corpus tests, and Zed queries (`highlights.scm`, `brackets.scm`, `indents.scm`, `outline.scm`).
- `tools/zed/`: Zed WASM extension registering the Tinfold language, Tree-sitter grammar, and `tinfold-lsp` binary resolution.
- Native compiler `--import-root <dir>` support (`compiler/src/` only).
- Foundational `lib/std/` additions: `std:stream` incremental read & `poll`, `std:dir` `read_dir` & recursive walker (`walk`, `list_files_with_ext`), and pure-Tinfold arena-first `std:json`, with `evals/mainline/` coverage and `scripts/selfhost.sh` passing.

#### Slice 2 — `tinfold-lsp` core, realtime diagnostics, and formatting

- JSON-RPC 2.0 stdio transport (`initialize`, `initialized`, `shutdown`, `exit`, `textDocument/didOpen`, `didChange`, `didSave`, `didClose`).
- Arena-per-iteration event loop, VFS overlay, and upward source-root discovery.
- Delimiter-aware parser recovery (`Expr.Error`, `Stmt.Error`, `TypeKind.Poison`, unclosed `(` / `[` guard) and `allow_missing_main`.
- Tier-1 instant syntax diagnostics and Tier-2 debounced type, ownership, borrow, and `tinfold lint` diagnostics (`textDocument/publishDiagnostics`, `DiagnosticRelatedInformation`, `DiagnosticTag.Unnecessary`).
- `textDocument/formatting` backed by `compiler/src/format/` (matching `tinfold fmt` byte-for-byte).
- Automated stdio JSON-RPC protocol test suite in `tools/lsp/` and live verification in Zed.

#### Slice 3 — `IdeIndex`, autocompletion, hover, and go-to-definition

- Opt-in `IdeIndex` in `check/` plus completion-site patching (handling trailing `.` or partial identifiers before re-parsing/checking).
- `textDocument/completion` (trigger characters `.`, `@`, `"`, `/`):
  - **Import path completion (`import alias "|"`):** lists `std:*` modules from `lib/std/`, registered libraries such as `ml:tensor` and local `.tin` files / subdirectories from the resolved source root (via `dir.read_dir` / `dir.list_files_with_ext`).
  - **Test completion.** Inside a runtime [`@test`](LIBRARIES.md) body, statements start with `test.eq`, `test.expect` and the other assertions. Type `eq` or `test.` to narrow the list. Snippet clients insert `test.eq(t, expected, actual)` with the actual context name and import alias. Selecting an assertion after `t.` rewrites the receiver to the module alias. The context fields remain available.
  - **Test setup.** Selecting an assertion in a parameterless test adds `t: &!test.T` and, when needed, `@test import test "std:test"`. A name conflict or incompatible parameter suppresses automatic setup. Value positions offer helpers that return values. The first argument of an assertion suggests the context. Compile-time tests receive no runtime assertion shortcuts.
  - **Dot completion:** public exports of imported `std:*` and local modules (`vec.`, `parser.`), struct fields (filtering `priv` fields outside their defining module), enum/error variants (`Type.Variant`), `.len` on slices/buffers/arrays, and tuple indices.
  - **Lexical and syntactic completion:** in-scope locals and parameters, top-level declarations and types, language keywords (driven from `tables.tin`), `@` intrinsics and attributes (respecting `enable @internals`), and missing struct literal fields.
- The server indexes tagged functions and imports in a separate document view. It blanks the tags in a temporary copy to preserve byte offsets for hover, signature help, definition, diagnostics, symbols and semantic tokens. Production completions use the ordinary index. Editing a test does not run it.
- `textDocument/hover`: inferred/declared types, function/method signatures, ownership properties (`Copy`, `move-only`, `linear`, `Drop`), and leading `//` doc comments. The LSP reads comments above declaration tags (preferred) or between the tags and the declaration. A blank line breaks the association. Built-in types, aliases, and types in a file that does not parse also have hovers.
- Hovers and `tinfold/source` first resolve the name under the cursor: the recorded reference, then a local, a declaration of the file or a `module.name` found in the text. The call around the cursor comes last. A local shows as `name: type = initial value`.
- `tinfold/source` (own extension, same parameters as hover): the whole function or type used at a position, or the whole module for an import, as `{name, path, line, character, cursorLine, cursorCharacter, code, inSameFile}` or `null`. `inSameFile` says whether the declaration is in the file that was asked about. `line` and `character` are the zero-based start of `code` in its file, and the cursor fields are the position of the name. `code` includes the comments directly above the declaration. With `"definition": true` it also finds locals, parameters and fields, and returns the declaration around them.
- `textDocument/definition`: jumps to locals, parameters, functions, types, fields, variants, trait methods, and `import "..."` target files (including `lib/std/*.tin`).

- The server negotiates snippet support and chooses enum constructors, `match` arms, or `is` patterns according to the cursor position. Inline variant fields appear below their variant in `textDocument/documentSymbol`.
- `textDocument/signatureHelp` includes single-payload constructors and `@enum_tag`.
#### Slice 4 — The whole root

References, rename, workspace symbols, quick fixes and semantic tokens cover every file of the root, open or not. The root is the workspace folder, or the source root of the first document if the client names no folder.

- **Root index** (`tools/lsp/root_index.tin`): the imports and the declared names of each file. The server reads it in steps of 4 ms, once the editor has been quiet for 20 ms or a question needs it. It keeps no full `IdeIndex` for a file that isn't open.
- **Changed files:** the server asks the client to watch `*.tin`, `tinfold*.json` and `tinfold.lock`. `workspace/didChangeWatchedFiles` updates open-document diagnostics and records changed paths for the next search. Unsaved text wins over the file on disk.
- `textDocument/references` checks each file that can import the declaration and has its name as a word, and takes the uses from that file's `IdeIndex`. The word only rules files out. Fields and members in a generic function that nothing uses are found if a declared type leads to them.
- `textDocument/rename` edits the declaration and every use. A trait's function is renamed with its implementations. For a shorthand field such as `{ x }`, renaming either the field or the local expands the shorthand, so the other name stays unchanged.
- **A rename is complete or refused.** Otherwise the answer is `RequestFailed` (-32803) with the reason, and nothing changes:
  - a file that may use the name has an error, or a place in it that the check doesn't cover, such as the other branch of a `comptime if`
  - the new name isn't a valid name, or clashes with another one
  - the declaration is in the standard library, or other files can use it and it is outside the root
- **Searches give way.** References, rename and workspace symbols run in steps between messages, so edits and completions are answered meanwhile. The check of one file isn't interrupted. An edit starts the search again. `$/cancelRequest` ends it with `RequestCancelled` (-32800), and `workDoneToken` gets `$/progress`.
- `workspace/symbol` finds functions, types, constants and methods whose name has the letters of the query in order. The best matches come first.
- `textDocument/codeAction` offers quick fixes: remove an unused import, put `_` before the name of an unused local, and import the module that an unknown name before a `.` stands for. A module can be in the standard library, in a library of the project or in the root, and an [import list](SANDBOX.md#4-imports) that forbids it hides it.
- `textDocument/semanticTokens/full` gives the names of a document from the index. Keywords, literals and comments have no token, because the editor's grammar knows them.
- [Functions for Expression](EXPRESSION-FUNCTIONS.md) uses `experimental.expressionFunctionsRequest` and `experimental.resolveSourceRequest`. In TinCode and TinStudy, press **⌃⌘I** or Vim **gh** over an expression. Filter by typing, use **Return** to wrap the expression, then **Tab** and **Shift-Tab** to move between arguments. **⌥Return** opens the declaration. Read-only views only open declarations.
- `tinfold/expressionFunctions` accepts a document and position, an optional selection range, a filter (`query`) and a result `limit` (default 200). While the response says `indexing`, repeat the request for newly available matches. Before editing, refresh the selected candidate and check the document version, expression range and call plan.
- `tinfold/resolveSource` accepts the original `textDocument`, the locator's `path` and its line and character as `position`. It returns the same excerpt format as `tinfold/source`.
- `experimental.sourceRequest` in the capabilities says that the server answers `tinfold/source`.

The LSP builds its initial search index in cooperative slices. After that the search index stays idle. Typing sets a dirty flag on the open document. The server keeps one pending entry per changed disk path. The next search reads the latest contents and skips intermediate versions. A search can return partial results while dependencies refresh. Diagnostics still run independently.

After building the LSP, run `python3 tools/lsp/test_functions.py` for compiler comparisons, import handling and index invalidation. Run `python3 tools/lsp/bench_lsp.py --functions --req-iters 100` to compare limited and exhaustive results for a `usize` query. The benchmark uses `profile` to measure matching and JSON encoding separately at microsecond resolution. It measures repeated requests, changes to the filter, new targets, and searches immediately after a body edit separately. The client also measures the entire request. The `exhaustive` option bypasses the Bloom filter.

`tools/lsp/bench_lsp.py` on `compiler/src` (Apple silicon, processor time):

| Request | Time |
| --- | --- |
| First `workspace/symbol`, which also reads the root | 0.2 s |
| Later `workspace/symbol` | under 1 ms |
| References of `find_nominal` (19 uses) | 0.3 s |
| References of `Checker` (1,427 uses in 107 files) | 4.4 s |

`tools/lsp/test_lsp_memory.py` finds no leaks. Its peak footprint was 162 MB before this slice and is 161 MB with it.

#### Phase 5 — Extended IDE features

- Auto-import completions (`additionalTextEdits` inserting `import` declarations).
- `textDocument/inlayHint` (inferred local types and implicit allocation scopes).
- Background Tier-2 worker thread (`std:thread` + `std:chan`) if needed for large workspaces.
