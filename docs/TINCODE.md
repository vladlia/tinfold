# TinCode

**TinCode** is a lightweight native macOS code editor for Tinfold projects, powered by [`tinfold-lsp`](LSP.md) and backed by the reusable `TinCodeKit` editor package (`tools/tincode/kit/`).

## Features

- **Multi-root workspaces & fast search**: open one or more folders or files from the command line, with preview tabs and workspace search.
- **First-class Tinfold language support**: live diagnostics, completion, hover documentation, signature help, go-to-definition, and inline definition peek powered by `tinfold-lsp`.
- **Discoverable shortcuts**: menus and actions show their keyboard shortcuts alongside each command.
- **Offline editor bundle**: CodeMirror 6 runtime (`tools/tincode/kit/web/`) bundled locally with zero network access and syntax highlighting generated from the compiler's own tables.

## Prerequisites

- **macOS 15+** with Swift 6 (`swift build`).
- **Tinfold compiler & LSP**: build `tinfold` and `tinfold-lsp` (or install into `~/.tinfold` via `scripts/install-home.sh --link`).
- **Node.js** *(optional)*: only needed when rebuilding the web editor bundle with `--web`.

## Building and Running

Build the compiler and language server if you haven't already:

```bash
bootstrap/build.sh -o build/tinfold-seed
build/tinfold-seed build -o build/tinfold compiler/src/main.tin
tools/lsp/build.sh
```

Launch TinCode on the repository or on the `examples/` directory:

```bash
# Open the examples folder
tools/tincode/run.sh examples/

# Open a specific example file
tools/tincode/run.sh examples/http/http_server.tin

# Rebuild the CodeMirror web bundle before launching (requires Node)
tools/tincode/run.sh --web examples/
```

Without path arguments, `tools/tincode/run.sh` reopens your previous windows.

## Repository Layout

| Path | Contents |
| --- | --- |
| `tools/tincode/run.sh` | Builds and launches the macOS app |
| `tools/tincode/src/macos/` | macOS app (`TinCodeApp`, `TinCodeCore`) |
| `tools/tincode/kit/swift/` | `TinCodeKit` and `EditorModels` SwiftPM package |
| `tools/tincode/kit/web/` | CodeMirror 6 editor bundle and styles |
| `tools/tincode/docs/` | Detailed design and navigation specifications |
