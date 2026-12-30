#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
compiler=${1:-build/release2/tinfold}
src="$PWD/benchmarks/ini"
out="$PWD/build/ini-bench"
mkdir -p "$out"
"$compiler" build --release -o "$out/ini-tin" "$src/bench.tin"
"$compiler" build --release -o "$out/maps-tin" "$src/maps.tin"
# Rebuild the same loop with only its allocation scope changed.
sed 's/with arena tables(1048576)/with heap/' "$src/maps.tin" >"$out/heap.tin"
grep -q "with heap" "$out/heap.tin"
"$compiler" build --release -o "$out/maps-tin-heap" "$out/heap.tin"
cargo build --locked --manifest-path "$src/Cargo.toml" --release --target-dir build/cargo
cp build/cargo/release/ini-rust "$out/"
rustc -O "$src/maps.rs" -o "$out/maps-rust"
odin build "$src/maps.odin" -file -o:speed -out:"$out/maps-odin"
export ZIG_GLOBAL_CACHE_DIR="$PWD/build/zig-cache" ZIG_LOCAL_CACHE_DIR="$PWD/build/zig-local"
zig build-exe "$src/maps.zig" -O ReleaseFast -femit-bin="$out/maps-zig"
cd "$out"
python3 "$src/inputs.py"
python3 "$src/verify.py"
measure() {
    python3 "$src/measure.py" "$@"
}
measure float 500000 typed.ini
measure debug 500000 typed.ini
measure typed 50000 typed.ini
measure serde 50000 typed.ini
measure file 5000 typed.ini
measure index 100000 10.ini
measure index 1000 1000.ini
measure index 10 100000.ini
measure
