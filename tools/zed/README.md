# Tinfold for Zed

Zed editor extension providing Tree-sitter syntax highlighting, bracket matching, indentation, outline navigation, and `tinfold-lsp` integration for `.tin` files.

## Installing as a Dev Extension

1. Build `tinfold-lsp` via `./tools/lsp/build.sh` and place `tinfold-lsp` on your `PATH`, or point `lsp.tinfold.binary.path` in `.zed/settings.json` to `./build/lsp/tinfold-lsp`.
2. In Zed, open the Command Palette (`Cmd+Shift+P` / `Ctrl+Shift+P`) and run **zed: install dev extension**.
3. Select this `tools/zed/` directory.

## Language Server Binary Resolution

`src/lib.rs` resolves `tinfold-lsp` in the following order:

1. Explicit Zed setting `lsp.tinfold.binary.path` in `settings.json` (or `.zed/settings.json` for local repo dogfooding):
   ```json
   {
     "lsp": {
       "tinfold": {
         "binary": {
           "path": "/path/to/tinfold-lsp",
           "arguments": ["--lib", "/path/to/tinfold/lib"]
         },
         "initialization_options": {
           "libraryRoot": "/path/to/tinfold/lib"
         }
       }
     }
   }
   ```
2. `tinfold-lsp` found on `$PATH` (`worktree.which("tinfold-lsp")`).

If `tinfold-lsp` is installed outside the Tinfold repository (for example on `$PATH`), configure the standard library root via `lsp.tinfold.initialization_options.libraryRoot` or `lsp.tinfold.binary.arguments: ["--lib", "/path/to/tinfold/lib"]` (when opening the Tinfold repo itself, `<workspace>/lib` is also discovered automatically).

## Queries

The query files in `languages/tinfold/` (`highlights.scm`, `brackets.scm`, `indents.scm`, `outline.scm`) are kept in sync with `tools/tree-sitter-tinfold/queries/`.

## Building the Extension Crate

```sh
rustup target add wasm32-wasip1
cargo build --target wasm32-wasip1 --release
```
