#!/bin/sh
# Run after building stage2, release2 and the eval runner.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
unset TINFOLD_HOME
scripts/install-home.sh --link --home "$work/home" >/dev/null
runner=build/eval-runner/tinfold-evals
compiler="$work/home/bin/tinfold"
ln -s home/bin/tinfold "$work/alias"
"$work/alias" check examples/tensor/matmul.tin
"$runner" --compiler "$compiler" --suite evals/mainline --case libraries/standard_siblings.tin

# Replace only the linked target. An unchanged launcher must not mask a new compiler.
mkdir "$work/suite"
printf 'fun main() {}\n' > "$work/suite/test.tin"
printf 'exit=0\n' > "$work/suite/test.expect"
run_case() {
    "$runner" --compiler "$compiler" --suite "$work/suite" --reuse "$work/cache"
}
run_case
run_case > "$work/warm"
grep -q '1 of them unchanged' "$work/warm"
ln -sf "$PWD/build/stage2/tinfold" "$compiler.link"
run_case > "$work/rebuilt"
if grep -q 'unchanged' "$work/rebuilt"; then
    echo 'stale eval result after changing linked compiler' >&2
    exit 1
fi

# Simulate reinstalling from a checkout with only the compiler built.
mkdir -p "$work/repo/scripts" "$work/repo/build/release2"
cp scripts/install-home.sh "$work/repo/scripts/"
for tree in std runtime libs; do
    ln -s "$PWD/$tree" "$work/repo/$tree"
done
ln -s "$PWD/build/release2/tinfold" "$work/repo/build/release2/tinfold"
mkdir -p "$work/upgrade/bin"
printf 'obsolete\n' > "$work/upgrade/bin/tinfold-lib"
"$work/repo/scripts/install-home.sh" --link --home "$work/upgrade" >/dev/null
test ! -e "$work/upgrade/bin/tinfold-lib"
grep -q obsolete "$work/upgrade"/previous.*/tinfold-lib
