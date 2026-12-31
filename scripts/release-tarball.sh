#!/usr/bin/env bash
# Packages a self-contained TINFOLD_HOME release tarball for the current platform:
#   scripts/release-tarball.sh <version> [out-dir]
# Example:
#   scripts/release-tarball.sh v0.0.1 build/release
set -euo pipefail

VERSION="${1:?usage: scripts/release-tarball.sh <version> [out-dir]}"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="${2:-$REPO_ROOT/build/release}"

OS="$(uname -s | tr '[:upper:]' '[:lower:]')"
RAW_ARCH="$(uname -m)"
case "$RAW_ARCH" in
    arm64|aarch64) ARCH="arm64" ;;
    x86_64|amd64)  ARCH="x86_64" ;;
    *) echo "error: unsupported arch '$RAW_ARCH'" >&2; exit 1 ;;
esac

STAGE_NAME="tinfold-${VERSION}-${OS}-${ARCH}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

cd "$REPO_ROOT"
mkdir -p build "$OUT_DIR"

echo "==> Bootstrapping C11 seed..."
bootstrap/build.sh -o build/tinfold-seed

echo "==> Building stage1 compiler..."
build/tinfold-seed build -o build/tinfold-stage1 compiler/src/main.tin

echo "==> Building release compiler..."
build/tinfold-stage1 build --release -o build/tinfold-release compiler/src/main.tin

echo "==> Building release tinfold-lib..."
build/tinfold-release build --release --import-root compiler/src --import-root tools \
    -o build/tinfold-lib-release tools/tinfold-lib/main.tin

echo "==> Building release tinfold-lsp..."
build/tinfold-release build --release --import-root compiler/src \
    -o build/tinfold-lsp-release tools/lsp/main.tin

STAGE="$WORK/$STAGE_NAME"
mkdir -p "$STAGE/bin"
cp build/tinfold-release "$STAGE/bin/tinfold"
cp build/tinfold-lib-release "$STAGE/bin/tinfold-lib"
cp build/tinfold-lsp-release "$STAGE/bin/tinfold-lsp"
chmod +x "$STAGE/bin/tinfold" "$STAGE/bin/tinfold-lib" "$STAGE/bin/tinfold-lsp"
cp -R std runtime "$STAGE/"
mkdir -p "$STAGE/deps"
cp LICENSE README.md "$STAGE/"

TARBALL="$OUT_DIR/${STAGE_NAME}.tar.gz"
tar -czf "$TARBALL" -C "$WORK" "$STAGE_NAME"
echo "==> Packaged $TARBALL"
