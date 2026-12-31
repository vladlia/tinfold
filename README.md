# Tinfold

Tinfold is a statically typed, self-hosted systems programming language designed for speed, low memory use, explicit ownership and borrowing, and readable source code.

## Highlights

- **Self-hosted compiler** (`compiler/src/`) bootstrapped from a minimal C11 seed (`bootstrap/`), targeting native macOS ARM64 and Linux x86_64 via LLVM.
- **Explicit memory & ownership**: scoped arenas, deterministic `Drop`, compile-time borrow checking, and storage proofs.
- **Source libraries & `TINFOLD_HOME`**: plain-source libraries distributed via GitHub (`tinfold.json` + `tinfold.lock` + `tinfold lib`), with zero central registry.
- **First-party libraries (`libs/`)**: tensors (`ml`), reactive dataflows (`data`), `firebase`, `s3`, `image`, and `apns`.
- **Tooling (`tools/`)**: language server (`lsp`), package/test runner (`tinfold-lib`), memory profiler (`memory-profiler`), Tree-sitter grammar (`tree-sitter-tinfold`), Zed extension (`zed`), and native macOS editor (`tincode`).

## Imports

Use `import "std:io"` for the standard library and `import t "ml:tensor"` for a registered dependency. A bare path such as `import "driver/paths"` stays inside the current program or library. When updating a project, change library imports and `--imports` lists together. See [module paths and visibility](docs/LANGUAGE.md#module-paths-and-visibility).

## Installing a Release

Prebuilt toolchains for macOS (Apple Silicon) and Linux (`x86_64`) are published on [GitHub Releases](https://github.com/vladlia/tinfold/releases). Each archive unpacks directly into `$TINFOLD_HOME` (default `~/.tinfold`):

```bash
VERSION=v0.0.1
OS=$(uname -s | tr '[:upper:]' '[:lower:]')
ARCH=$(uname -m)
[ "$ARCH" = "arm64" ] || [ "$ARCH" = "aarch64" ] && ARCH=arm64 || ARCH=x86_64

mkdir -p ~/.tinfold
curl -fsSL "https://github.com/vladlia/tinfold/releases/download/${VERSION}/tinfold-${VERSION}-${OS}-${ARCH}.tar.gz" \
  | tar -xz -C ~/.tinfold --strip-components=1

export PATH="$HOME/.tinfold/bin:$PATH"
tinfold run examples/hello.tin
```

Verify downloads against the release's `SHA256SUMS` file if desired.

A toolchain built from mainline expects `std/drop.tin` and `runtime/tinfold-rt.c` directly under [`TINFOLD_HOME`](docs/LIBRARIES.md#2-tinfold_home-layout-and-discovery). To upgrade an older layout, run `scripts/install-home.sh` after building the compiler. Add `--link` for a development installation that tracks the checkout.

### Using Releases vs. Mainline in Downstream Projects

- **Libraries (`tinfold.json`)**: pin a release tag for stability, or `"main"` to track mainline:
  ```json
  {
    "deps": {
      "ml": { "github": "vladlia/tinfold", "ref": "v0.0.1", "subdir": "libs/ml" }
    }
  }
  ```
  For local co-development against a checkout, redirect without editing `tinfold.json`:
  ```bash
  tinfold lib override ml ../tinfold/libs/ml
  ```
- **Toolchain (`.tinfold-version` / CI / Docker)**: pin `v0.0.1` for reproducible builds, or pass `main` / a commit SHA (or point `TINFOLD_HOME` at a local checkout) to test against mainline.

## Building from Source (Mainline)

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

## Explore Examples in TinCode (macOS)

Tinfold includes **TinCode**, a native macOS editor backed by `tinfold-lsp` for browsing examples with live diagnostics, completion, hover, and go-to-definition:

```bash
# Build the language server
tools/lsp/build.sh

# Open the examples directory (or any file) in TinCode
tools/tincode/run.sh examples/
```

See [docs/TINCODE.md](docs/TINCODE.md) for prerequisites and options (including `--web` to rebuild the editor bundle).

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
