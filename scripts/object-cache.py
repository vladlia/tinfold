#!/usr/bin/env python3
"""Checks when builds reuse compiled objects, and where they write.

    scripts/object-cache.py <compiler>

Works on a copy of the library, whose cache starts empty.
"""

import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
SUITE = ROOT / "evals/mainline"
SMALL = SUITE / "support/empty_program.tin"
# Large enough for several modules.
LARGE = SUITE / "tooling/scale.tin"
TENSOR = ROOT / "evals/ml/tensor/review.tin"
MACOS = platform.system() == "Darwin"
CLANG = "cc" if MACOS else "clang"

# Records how many compiles run at once.
COUNTING_CC = """#!/bin/sh
dir={dir}
mkdir "$dir/run.$$"
ls -d "$dir"/run.* | wc -l >> "$dir/counts"
{cc} "$@"
status=$?
rmdir "$dir/run.$$"
exit $status
"""

# Edits a header after it was preprocessed, and undoes the edit.
EDITING_CC = """#!/bin/sh
case " $* " in
    *" -c "*-rt.i*)
        cp "{header}" "{saved}"
        echo '#error edited during the compile' >> "{header}"
        {cc} "$@"
        status=$?
        cp "{saved}" "{header}"
        exit $status ;;
esac
exec {cc} "$@"
"""


class Tree:
    """A compiler with its own library, cache and temporary directory."""

    def __init__(self, root, compiler):
        self.root = root
        self.cache = root / "build/cache"
        self.temp = root / "temp"
        self.header = root / "runtime/tinfold-stack.h"
        self.outputs = 0
        (root / "build").mkdir()
        self.temp.mkdir()
        shutil.copy(compiler, root / "build/tinfold")
        for tree in ("std", "runtime"):
            shutil.copytree(ROOT / tree, root / tree)

    def start(self, source, *flags, env=None, output=None):
        self.outputs += 1
        output = output or self.root / f"out{self.outputs}"
        command = [self.root / "build/tinfold", "build", "--source-root", source.parents[1], *flags, "-o", output, source]
        settings = {k: v for k, v in os.environ.items() if not k.startswith("TINFOLD_")}
        settings.update({"TINFOLD_TEMP_DIR": str(self.temp)}, **(env or {}))
        process = subprocess.Popen(command, env=settings, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return output, process

    def finish(self, started, what, fails=False):
        output, process = started
        log = process.communicate()[0]
        if (process.returncode != 0) != fails:
            raise SystemExit(f"object cache: {what}: exit {process.returncode}\n{log}")
        self.check_empty(what)
        return output

    def check_empty(self, what):
        """A build's directory goes when its process ends, so allow a moment."""
        deadline = time.monotonic() + 5
        while (left := [path.name for path in self.temp.iterdir()]) and time.monotonic() < deadline:
            time.sleep(0.05)
        check(not left, f"{what} left temporary files: {left}")

    def build(self, what, source, *flags, env=None, output=None, fails=False):
        return self.finish(self.start(source, *flags, env=env, output=output), what, fails)

    def entries(self, kind="", directory=None):
        """Entries with their modification times, so a rewritten one counts as changed."""
        found = sorted((directory or self.cache).glob(f"*/{kind}*"))
        return {path.name: path.stat().st_mtime_ns for path in found
                if not kind or path.suffix != ".sha256"}


def check(condition, message):
    if not condition:
        raise SystemExit(f"object cache: {message}")


def write_script(path, text, **values):
    for name, value in values.items():
        text = text.replace("{" + name + "}", str(value))
    path.write_text(text)
    path.chmod(0o755)
    return path


def check_reuse(tree):
    pair = [tree.start(LARGE), tree.start(LARGE)]
    # The other build's temporary files may still exist when the first ends.
    logs = [process.communicate()[0] for _, process in pair]
    check(all(process.returncode == 0 for _, process in pair), f"concurrent builds failed: {logs}")
    first = tree.entries()
    modules = len(tree.entries("cgu-"))
    check(modules > 1, "the large program is one module")
    check(len(tree.entries("rt-")) == 1, "concurrent builds stored several runtimes")
    check(all(name.endswith((".o", ".o.sha256")) or name == ".last-prune" for name in first), f"unfinished entries remain: {list(first)}")
    for name in first:
        if name.endswith(".o"):
            check(name + ".sha256" in first, f"missing digest for {name}")
    outputs = [output.with_suffix(".ll").read_bytes() for output, _ in pair]
    again = tree.build("repeated build", LARGE)
    check(first == tree.entries(), "a repeated build compiled something again")
    check(again.with_suffix(".ll").read_bytes() == outputs[0] == outputs[1], "the IR changed between builds")

    with tree.header.open("a") as header:
        header.write("#define TF_CACHE_PROBE 1\n")
    tree.build("build after a header change", LARGE)
    check(len(tree.entries("rt-")) == 2, "a changed header reused the runtime")
    check(len(tree.entries("cgu-")) == modules, "a changed header recompiled the program")
    tree.build("build with a runtime option", SMALL, "--mem-hooks")
    check(len(tree.entries("rt-")) == 3, "a runtime option did not change the runtime")


def check_failure(tree):
    before, text = tree.entries(), tree.header.read_text()
    tree.header.write_text(text + "this does not compile\n")
    tree.build("broken runtime", SMALL, fails=True)
    tree.build("broken runtime, repeated", SMALL, fails=True)
    check(before == tree.entries(), "a failed compile left an entry")
    tree.header.write_text(text + "#define TF_CACHE_PROBE_EDIT 1\n")
    script = write_script(
        tree.root / "editing-cc", EDITING_CC, cc=CLANG, header=tree.header, saved=tree.root / "saved.h"
    )
    tree.build("header edited during the compile", SMALL, f"--cc={script}")
    check((tree.root / "saved.h").exists(), "the compile was not intercepted")
    missing = tree.root / "missing/program"
    for source in (SMALL, LARGE):
        tree.build("missing output directory", source, output=missing, fails=True)


LOGGING_CC = """#!/bin/sh
echo "$*" >> "{log}"
exec {cc} "$@"
"""

# Fails to compile LLVM IR.
FAILING_CC = """#!/bin/sh
case " $* " in
    *" -c "*.ll*) exit 1 ;;
esac
exec {cc} "$@"
"""


def check_read_only(tree):
    programs = [("small", SMALL, ()), ("large", LARGE, ()), ("debugger", SMALL, ("--debugger",))]
    for name, source, flags in programs:
        tree.build(f"{name} program", source, *flags)
    target = next(tree.cache.iterdir())
    empty = tree.root / "empty"
    (empty / target.name).mkdir(parents=True)
    for directory in (target, empty / target.name):
        directory.chmod(0o555)
        before = tree.entries(directory=directory.parent)
        for name, source, flags in programs:
            what = f"{name} program with a read-only cache of {len(before)}"
            output = tree.build(what, source, f"--cache-dir={directory.parent}", *flags)
            # A debugger build waits for its debugger.
            if name != "debugger":
                subprocess.run([output], check=True, stdout=subprocess.DEVNULL)
        check(before == tree.entries(directory=directory.parent), "a read-only cache changed")
        directory.chmod(0o755)
    script = write_script(tree.root / "failing-cc", FAILING_CC, cc=CLANG)
    (empty / target.name).chmod(0o555)
    for source in (SMALL, LARGE):
        flags = (f"--cc={script}", f"--cache-dir={empty}", "--jobs=1")
        tree.build("failed compile without a cache", source, *flags, fails=True)
    (empty / target.name).chmod(0o755)
    check_run_trace(tree, empty / target.name)


def check_run_trace(tree, cache):
    """A program run from its debug map needs the objects of the build."""
    source = tree.root / "large_panic.tin"
    marker = "fun main() {\n"
    text = LARGE.read_text().replace(marker, f"{marker}    total_probe := divide_probe(0);\n")
    source.write_text(text + "\nfun divide_probe(by: usize) -> usize {\n    return 1 / by;\n}\n")
    cache.chmod(0o555)
    command = [tree.root / "build/tinfold", "run", f"--cache-dir={cache.parent}", f"--temp-dir={tree.temp}", source]
    log = subprocess.run(command, capture_output=True, text=True).stderr
    cache.chmod(0o755)
    check(re.search(r"`main` at \S*large_panic\.tin:\d+", log), f"no trace from temporary objects:\n{log}")
    tree.check_empty("a panicking program")


def check_shared_temp(tree):
    """Containers share process numbers, so a number alone must not name a file."""
    script = write_script(tree.root / "logging-cc", LOGGING_CC, cc=CLANG, log=tree.root / "names")
    tree.build("temporary names", SMALL, f"--cc={script}", f"--cache-dir={tree.root}/names-cache")
    names = re.findall(r"tinfold-\d[\w.-]+", (tree.root / "names").read_text())
    check(names and all(re.match(r"tinfold-\d+-\d+", name) for name in names), f"names without a time: {names}")


def check_settings(tree):
    default = tree.entries()
    from_flag, from_env = tree.root / "flag", tree.root / "env"
    env = {"TINFOLD_CACHE_DIR": str(from_env)}
    tree.build("cache directory from the environment", SMALL, env=env)
    tree.build("cache directory from a flag", SMALL, f"--cache-dir={from_flag}", env=env)
    check(len(tree.entries("rt-", from_env)) == 1, "TINFOLD_CACHE_DIR was not used")
    check(len(tree.entries("rt-", from_flag)) == 1, "--cache-dir was not used")
    check(default == tree.entries(), "a configured cache directory left the default in use")

    counts = {}
    for name, flags, env in (
        ("flag", ["--jobs=2"], {"TINFOLD_JOBS": "1"}),
        ("environment", [], {"TINFOLD_JOBS": "1"}),
    ):
        where = tree.root / f"jobs-{name}"
        where.mkdir()
        script = write_script(where / "cc", COUNTING_CC, cc=CLANG, dir=where)
        tree.build(f"job limit from the {name}", LARGE, f"--cc={script}", *flags, env=env)
        counts[name] = max(int(line) for line in (where / "counts").read_text().split())
    where = tree.root / "jobs-small"
    where.mkdir()
    script = write_script(where / "cc", COUNTING_CC, cc=CLANG, dir=where)
    tree.build("job limit for a small program", SMALL, f"--cc={script}", f"--cache-dir={where}/cache", "--jobs=1")
    counts["small"] = max(int(line) for line in (where / "counts").read_text().split())
    check(counts == {"flag": 2, "environment": 1, "small": 1}, f"wrong number of processes at once: {counts}")


# With two slots, holding the first module until the runtime starts
# requires reusing the second slot and overlapping the runtime with IR.
SCHEDULING_CC = """#!/bin/sh
dir={dir}
for arg do last="$arg"; done
case "$last" in
    *-c0.ll)
        touch "$dir/held"
        n=0
        while [ ! -f "$dir/runtime" ]; do
            n=$((n+1))
            if [ "$n" -gt 200 ]; then echo "timed out waiting for runtime" >&2; exit 1; fi
            sleep 0.05
        done ;;
    *-c2.ll) touch "$dir/refill" ;;
    *-rt.i) touch "$dir/runtime" ;;
esac
exec {cc} "$@"
"""


def check_scheduling(tree):
    where = tree.root / "scheduling"
    where.mkdir()
    script = write_script(where / "cc", SCHEDULING_CC, dir=where, cc=CLANG)
    flags = ("--jobs=2", f"--cc={script}", f"--cache-dir={where}/cache")
    tree.build("refill and overlap", LARGE, *flags)
    for name in ("held", "refill", "runtime"):
        check((where / name).exists(), f"missing scheduling event: {name}")


def check_programs(tree):
    """`run` keeps its program, and removes the ones that no run used lately."""
    source = tree.root / "kept.tin"
    cache = tree.root / "programs"

    def run(what, text, *, expect_hit=False):
        source.write_text(f'import io "std:io"\n\nfun main() {{\n    io.printlnf("{text}", [])!;\n}}\n')
        command = [tree.root / "build/tinfold", "run", "--verbose", f"--cache-dir={cache}",
                   f"--temp-dir={tree.temp}", source]
        settings = {k: v for k, v in os.environ.items() if not k.startswith("TINFOLD_")}
        result = subprocess.run(command, env=settings, capture_output=True, text=True, check=True)
        check(result.stdout == f"{text}\n", f"{what} printed {result.stdout!r}")
        if expect_hit:
            check("ms executable cache hit" in result.stderr, f"{what} missed the cache\n{result.stderr}")
        tree.check_empty(what)
        # A use changes the time, so only a new file counts as linked again.
        return {path.name: path.stat().st_ino for path in cache.glob("*/run-*")
                if not path.suffix}

    first = run("a first run", "one")
    check(len(first) == 1, f"a run kept {len(first)} programs")
    check(run("a repeated run", "one", expect_hit=True) == first, "a repeated run linked the program again")
    check(len(run("a changed program", "two")) == 2, "a changed program was reused")
    with tree.header.open("a") as header:
        header.write("#define TF_PROGRAM_PROBE 1\n")
    check(len(run("a changed runtime", "two")) == 3, "a changed runtime was reused")
    old = time.time() - 3 * 24 * 60 * 60
    for path in cache.glob("*/*"):
        os.utime(path, (old, old))
    (next(cache.iterdir()) / ".last-prune").write_text(str(int(old)))
    check(len(run("a run after three days", "three")) == 1, "old programs stayed")
    check(run("a run with an old object", "two"), "the program of an old object was not kept")


def check_tensor(tree):
    tree.build("tensor program", TENSOR)
    first = tree.entries("tensor-")
    expected = 2 if MACOS else 1
    check(len(first) == expected, f"expected {expected} tensor entries, found {len(first)}")
    output = tree.build("repeated tensor program", TENSOR)
    check(first == tree.entries("tensor-"), "a repeated build compiled the tensor runtime again")
    subprocess.run([output], check=True, stdout=subprocess.DEVNULL)
    # The test policy changes only the host object.
    tree.build("tensor test policy", TENSOR, "--tensor-test")
    check(len(tree.entries("tensor-")) == expected + 1, "the test policy reused the tensor runtime")
    with (tree.root / "runtime/tensor-memory.h").open("a") as header:
        header.write("#define TF_CACHE_PROBE 1\n")
    tree.build("tensor header change", TENSOR)
    check(len(tree.entries("tensor-")) == expected + 2, "a changed header reused the tensor runtime")
    if MACOS:
        with (tree.root / "runtime/product.metal").open("a") as shader:
            shader.write("#define TF_CACHE_PROBE 1\n")
        tree.build("shader change", TENSOR)
        check(len(tree.entries("tensor-")) == expected + 3, "a changed shader was reused")


def main(compiler):
    with tempfile.TemporaryDirectory() as directory:
        tree = Tree(Path(directory).resolve(), compiler)
        for step in (
            check_reuse, check_failure, check_read_only, check_shared_temp,
            check_settings, check_scheduling, check_programs, check_tensor,
        ):
            step(tree)
            print(f"{step.__name__.removeprefix('check_')}: ok", flush=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
