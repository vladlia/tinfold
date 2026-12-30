# Tinfold

Tinfold is a statically typed, self-hosted systems programming language designed for speed, low memory use, explicit ownership and borrowing, and readable source code.

## Highlights

- **Self-hosted compiler** (`compiler/src/`) bootstrapped from a minimal C11 seed (`bootstrap/`), targeting native macOS ARM64 and Linux x86_64 via LLVM.
- **Explicit memory & ownership**: scoped arenas, deterministic `Drop`, compile-time borrow checking, and storage proofs.
- **Source libraries & `TINFOLD_HOME`**: plain-source libraries distributed via GitHub (`tinfold.json` + `tinfold.lock` + `tinfold lib`), with zero central registry.
- **First-party libraries (`libs/`)**: tensors (`ml`), reactive dataflows (`data`), `firebase`, `s3`, `image`, and `apns`.
- **Tooling (`tools/`)**: language server (`lsp`), package/test runner (`tinfold-lib`), memory profiler (`memory-profiler`), Tree-sitter grammar (`tree-sitter-tinfold`), Zed extension (`zed`), and native macOS editor (`tincode`).

## Quick Start

```bash
# Build the C11 seed compiler
bootstrap/build.sh -o build/tinfold-seed

# Bootstrap the self-hosted compiler
build/tinfold-seed build -o build/tinfold compiler/src/main.tin

# Run an example
build/tinfold run examples/hello.tin

# Install into ~/.tinfold (TINFOLD_HOME)
scripts/install-home.sh --link
```

## Documentation

Start with [docs/README.md](docs/README.md):

- [Language specification](docs/LANGUAGE.md)
- [Memory and ownership](docs/MEMORY.md)
- [Runtime](docs/RUNTIME.md)
- [Compiler architecture](docs/COMPILER.md)
- [Source libraries & `TINFOLD_HOME`](docs/LIBRARIES.md)
- [Diagnostics](docs/DIAGNOSTICS.md)

## License

[MIT](LICENSE)
