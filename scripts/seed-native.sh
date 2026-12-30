#!/bin/sh
# Runs a program through the seed's native build instead of its interpreter:
# seed-native.sh run [--source-root <dir>] <file.tin>
set -eu
repo=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd)
shift
work=$(mktemp -d "${TINFOLD_TEMP_DIR:-/tmp}/tinfold-seed.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT TERM
"$repo/build/seed/tinfold" build -o "$work/program" "$@"
status=0
"$work/program" || status=$?
exit "$status"
