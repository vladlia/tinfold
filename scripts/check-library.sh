#!/bin/sh
# Checks every function of every module in std and in each library under libs/, whether or not a program uses it.
# A normal build looks only at the library functions that it needs.
# Usage: check-library.sh <compiler>
set -eu
compiler=$1
repo=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/tinfold-library.XXXXXX")
trap 'rm -rf "${work:?}"' EXIT
{
    (cd "$repo" && find std -name '*.tin' | LC_ALL=C sort)
    (cd "$repo/libs" && find . -name '*.tin' | sed 's|^\./||' | LC_ALL=C sort)
} | awk '{ sub(/\.tin$/, ""); sub(/\//, ":"); print "import _m" NR " \"" $0 "\"" } END { print "\nfun main() {\n}" }' > "$work/all.tin"
"$compiler" check --check-library --manifest "$repo/tinfold.json" "$work/all.tin"

# The flag has to find a mistake that a normal check doesn't look at. A compiler uses the
# library beside it.
mkdir "$work/build"
cp "$compiler" "$work/build/tinfold"
cp -R "$repo/std" "$repo/runtime" "$work/"
printf 'pub fun wrong() -> usize {\n    return true;\n}\n' > "$work/std/unused_mistake.tin"
printf 'import _unused "std:unused_mistake"\n\nfun main() {\n}\n' > "$work/one.tin"
"$work/build/tinfold" check "$work/one.tin"
if "$work/build/tinfold" check --check-library "$work/one.tin" 2> "$work/errors"; then
    printf '%s\n' '--check-library missed a mistake in the library' >&2
    exit 1
fi
if ! grep -q 'std/unused_mistake.tin:2:' "$work/errors"; then
    cat "$work/errors" >&2
    exit 1
fi
