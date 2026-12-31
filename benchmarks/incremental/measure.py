"""Phase 0 measurements. Run from any directory with Python 3.10+."""
import argparse
import json
import os
from pathlib import Path
import platform
import re
import shutil
from statistics import median
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build"
CC = BUILD / "release2/tinfold"
LIB = BUILD / "tinfold-lib"
EVAL = BUILD / "eval-runner/tinfold-evals"
MAIN = ROOT / "evals/mainline"
MAC = platform.system() == "Darwin"


def environment(cache, jobs):
    env = {k: v for k, v in os.environ.items() if not k.startswith("TINFOLD_")}
    return dict(env, TINFOLD_HOME=str(ROOT), TINFOLD_CACHE_DIR=str(cache),
                TINFOLD_JOBS=str(jobs), LC_ALL="C")


def workloads(work, jobs):
    # The driver recognizes compiler sources by their sibling runtime.
    (work / "runtime").symlink_to(ROOT / "runtime")
    for name, folder in (("compiler", "compiler/src"), ("runner", "eval-runner/src")):
        src = shutil.copytree(ROOT / folder, work / folder) / "main.tin"
        shared = (ROOT / "compiler/src/driver/cache_options.tin").exists()
        roots = ["--import-root", ROOT / "compiler/src"] if name == "runner" and shared else []
        if name == "runner" and (ROOT / "tools/runner").is_dir():
            roots.extend(["--import-root", ROOT / "tools"])
        yield "check-" + name, [CC, "check", "--verbose", *roots, src], src
    hello = work / "hello.tin"
    shutil.copyfile(ROOT / "examples/hello.tin", hello)
    yield "check-hello", [CC, "check", "--verbose", hello], hello
    yield "run-hello", [CC, "run", "--verbose", hello], hello
    scale = work / "scale.tin"
    shutil.copyfile(MAIN / "tooling/scale.tin", scale)
    yield "run-scale", [CC, "run", "--verbose", scale], scale
    yield "build-hello", [CC, "build", "--verbose", "-o", work / "hello", hello], hello
    tests = work / "tests"
    tests.mkdir()
    (tests / "tinfold.json").write_text('{"name":"sample"}')
    shutil.copyfile(MAIN / "libraries/test_attr_skipped.tin", tests / "mixed.tin")
    extra = tests / "extra.tin"
    extra.write_text("@test\nfun second_file() {}\n")
    yield "test", [CC, "test", tests, "--verbose"], extra
    yield "test-isolate", [CC, "test", tests, "--verbose", "--isolate"], extra
    for kind in ("named", "unnamed"):
        folder = work / kind
        folder.mkdir()
        if kind == "named":
            (folder / "tinfold.json").write_text('{"name":"sample"}')
        source = folder / "constant.tin"
        source.write_text("@test(comptime)\nfun constant() {}\n")
        flags = ["--no-manifest"] if kind == "unnamed" else []
        yield "comptime-" + kind, [CC, "test", source, "--verbose", *flags], source
    library = work / "library"
    library.mkdir()
    (library / "tinfold.json").write_text('{"name":"sample"}')
    for n in range(4):
        source = library / f"item{n}.tin"
        source.write_text(f'import io "std:io"\nfun main() {{\n    io.println("item{n}")!;\n}}\n')
        source.with_suffix(".expect").write_text(f"exit=0\nstdout <<EOF\nitem{n}\nEOF\n")
    yield "library-eval", [CC, "eval", library], source
    suite = work / "suite"
    for theme in ("adler32", "bits"):
        shutil.copytree(MAIN / theme, suite / theme)
    yield "eval", [EVAL, "--compiler", CC, "--suite", suite, "--jobs", str(jobs)], (
        suite / "adler32/adler32_basic.tin")


def memory(path):
    report = path.read_text()
    if MAC:
        return dict(rss_bytes=int(re.search(r"(\d+) +maximum resident", report)[1]),
                    footprint_bytes=int(re.search(r"(\d+) +peak memory footprint", report)[1]))
    return dict(rss_bytes=1024 * int(re.search(r"Maximum resident set size .*: (\d+)", report)[1]))


def gate_error(result, report, state):
    # The caller deletes the whole sample directory, including its suite.
    dest = Path(tempfile.mkdtemp(prefix="gate-failure-", dir=BUILD))
    meta = dict(state=state, cwd=str(ROOT), argv=list(map(str, result.args)),
                returncode=result.returncode)
    (dest / "command.json").write_text(json.dumps(meta, indent=2) + "\n")
    (dest / "stdout").write_bytes(result.stdout)
    (dest / "stderr").write_bytes(result.stderr)
    streams = rb"^  stdout_hex=([0-9a-fA-F]*)\n  stderr_hex=([0-9a-fA-F]*)$"
    for index, pair in enumerate(re.findall(streams, result.stdout, re.M)):
        for stream, data in zip(("stdout", "stderr"), pair):
            (dest / f"child-{index}.{stream}").write_bytes(bytes.fromhex(data.decode()))
    if report.exists():
        shutil.copyfile(report, dest / "time.txt")
    shutil.copytree(report.parent / "suite", dest / "suite")
    detail = (result.stdout + result.stderr).decode(errors="replace")
    return RuntimeError(f"Gate {state} failed. Diagnostics in {dest}\n{detail}")


def measure(name, command, cache, jobs, state):
    report = cache.parent / "time.txt"
    args = ["/usr/bin/time", "-l" if MAC else "-v", "-o", report, *command]
    if name == "eval":
        args.extend(["--reuse", cache / "reuse"])
    env = environment(cache, jobs)
    if name == "library-eval":
        # Phase 0 captures evals with an empty child environment. Give both
        # tools a private installation so even the default cache is isolated.
        home = cache / "home"
        if not home.exists():
            (home / "bin").mkdir(parents=True)
            (home / "bin/tinfold").symlink_to(CC)
            (home / "bin/tinfold-lib").symlink_to(LIB)
            (home / "std").symlink_to(ROOT / "std")
            shutil.copytree(ROOT / "runtime", home / "runtime")
        env.update(TINFOLD_HOME=str(home), TINFOLD_CACHE_DIR=str(home / "build/cache"))
    start = time.perf_counter_ns()
    result = subprocess.run(args, cwd=ROOT, env=env, capture_output=True)
    wall = (time.perf_counter_ns() - start) / 1e6
    if name == "eval":
        lines = result.stdout.splitlines()
        summary = re.fullmatch(rb"41/41 passed(?:, (\d+) of them unchanged since they last passed)?",
                               lines[-1] if lines else b"")
        count = int(summary[1] or 0) if summary else None
        if result.returncode or count != {"cold": 0, "warm": 41, "edit": 40}[state]:
            raise gate_error(result, report, state)
    if result.returncode:
        raise RuntimeError((result.stdout + result.stderr).decode(errors="replace"))
    row = dict(wall_ms=wall, **memory(report))
    if name in ("test", "test-isolate", "run-hello", "run-scale"):
        row["executable_hits"] = result.stderr.count(b" ms executable cache hit")
    if name == "run-scale" and result.stdout != b"\x3b\x1f":
        raise RuntimeError(result.stdout)
    if name == "run-hello" and result.stdout != b"Hello, world!\n":
        raise RuntimeError(result.stdout)
    if name == "eval":
        row.update(passed=41, reused=count)
    elif name == "library-eval":
        lines = result.stdout.splitlines()
        if sorted(lines[:-1]) != [f"PASS item{i}.expect".encode() for i in range(4)] or lines[-1] != b"4/4 evals passed":
            raise RuntimeError(result.stdout)
        if not list((home / "build/cache").glob("*/rt-*")):
            raise RuntimeError("eval did not populate its private runtime cache")
        row["passed"] = 4
    elif name.startswith("comptime-"):
        if result.stdout:
            raise RuntimeError(result.stdout)
        hit = re.search(rb"^tinfold: (\d+) ms check cache hit", result.stderr, re.M)
        if hit:
            row["check_cache_hit_ms"] = int(hit[1])
    elif name in ("test", "test-isolate"):
        if len(re.findall(rb"^PASS ", result.stdout, re.M)) != 5:
            raise RuntimeError(result.stdout)
    else:
        for ms, phase in re.findall(r"^tinfold: (\d+) ms (parsed|checked|generated LLVM IR|"
                                    r"wrote LLVM IR|linked|check cache hit|executable cache hit)", result.stderr.decode(), re.M):
            row[phase.replace(" ", "_") + "_ms"] = int(ms)
        if name == "check-compiler":
            row["preparse"] = b"check cache hit (pre-parse)" in result.stderr
        if not row.keys() & {"parsed_ms", "check_cache_hit_ms", "executable_cache_hit_ms"}:
            raise RuntimeError(result.stderr)
        if name == "build-hello":
            row["output_bytes"] = (cache.parent / "hello").stat().st_size
    return row


def samples(work, name, command, source, opts):
    original = source.read_bytes()
    cache = work / "cache"
    for _ in range(opts.runs):
        source.write_bytes(original)
        cache.mkdir()
        for state in ("cold", "warm", "edit"):
            if state == "edit":
                source.write_bytes(original + b"\n// one edit\n")
            yield state, measure(name, command, cache, opts.jobs, state)
        shutil.rmtree(cache)
    source.write_bytes(original)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--output", type=Path, default=BUILD / "incremental.json")
    opts = parser.parse_args()
    if min(opts.runs, opts.jobs) < 1:
        parser.error("runs and jobs must be positive")
    data = dict(commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT,
                text=True).strip(), host=platform.platform(), jobs=opts.jobs, runs=opts.runs,
                sizes={p.name: p.stat().st_size for p in (CC, LIB, EVAL)}, samples={})
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        work = Path(tmp)
        for name, command, source in workloads(work, opts.jobs):
            groups = data["samples"][name] = {}
            for state, row in samples(work, name, command, source, opts):
                groups.setdefault(state, []).append(row)
            for state, rows in groups.items():
                print(name, state, {k: round(median(r[k] for r in rows), 2)
                      for k in set.intersection(*(set(r) for r in rows))}, flush=True)
    opts.output.write_text(json.dumps(data, indent=2) + "\n")


if __name__ == "__main__":
    main()
