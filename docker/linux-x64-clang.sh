#!/bin/sh
# clang 18 for x86-64, run by the native build of it (linux-x64.Dockerfile).
exec /opt/native-clang/clang --target=x86_64-pc-linux-gnu -resource-dir /usr/lib/llvm-18/lib/clang/18 "$@"
