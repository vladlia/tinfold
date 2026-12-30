#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
compiler=${TINFOLD_COMPILER:-"$root/build/stage2/tinfold"}
destination=${1:-"$root/build/memory-profiler/Tinfold Memory Profiler.app"}
contents="$destination/Contents"
scratch="$(dirname -- "$destination")/.build"
mkdir -p "$contents/MacOS" "$scratch/module-cache"
"$compiler" build --release -o "$scratch/tinfold-replay" tools/memory-profiler/engine/main.tin
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wno-override-module \
    -fno-unwind-tables -fno-asynchronous-unwind-tables \
    "$scratch/tinfold-replay.ll" lib/runtime/tinfold-rt.c -o "$contents/MacOS/tinfold-replay"
xcrun swiftc -target arm64-apple-macosx14.0 -module-cache-path "$scratch/module-cache" \
    -swift-version 5 -O -framework AppKit -framework MetalKit \
    tools/memory-profiler/app/*.swift -o "$contents/MacOS/TinfoldMemoryProfiler"
cp tools/memory-profiler/app/Info.plist "$contents/Info.plist"
printf '%s\n' "$destination"
