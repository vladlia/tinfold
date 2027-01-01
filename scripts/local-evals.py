#!/usr/bin/env python3
"""Native feedback for uncommitted edits. Never publishes verification state."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time
from threading import Lock

sys.dont_write_bytecode = True
from direct_inputs import Tree, git, snapshot
from direct_jobs import account
from direct_plan import MAC, LINUX, request, select


def changes(base):
    # Use Git's deletion status even if the new spelling resolves at the old path.
    tracked = git("diff", "--no-renames", "--name-status", "-z", base, "--")
    fields = iter(tracked.rstrip(b"\0").split(b"\0"))
    present = {path.decode(): status != b"D" for status, path in zip(fields, fields)}
    added = git("ls-files", "--others", "--exclude-standard", "-z")
    present.update((p.decode(), True) for p in added.split(b"\0") if p)
    return present


class WorkingTree(Tree):
    """Read only changed inputs from disk. Leave Git objects and staging untouched."""
    def __init__(self, old, delta):
        self.delta = delta
        files = old.files.copy()
        for name, present in delta.items():
            path = Path(name)
            if not present:
                files.pop(name, None)
            elif path.is_symlink():
                files[name] = b"120000"
            elif path.is_file():
                files[name] = b"100644"
            else:
                files.pop(name, None)
        super().__init__(files, old.blobs)

    def populate(self, paths):
        super().populate(p for p in paths if p not in self.delta)

    def data(self, path):
        if path not in self.delta or path not in self.files:
            return super().data(path)
        if self.files[path] == b"120000":
            return os.readlink(path).encode()
        return Path(path).read_bytes()


def selection(base, target, delta):
    if not delta:
        return {}, [], set()
    old = Tree(snapshot(base), {})
    cases, triggers = select(old, WorkingTree(old, delta), set(delta))
    # A full job supersedes evals in CI. Keep direct matches for local feedback.
    full = triggers.pop("job:full", None)
    plan = request(base, target, cases, triggers)
    suites = {group.split("/")[0]: ids for group, ids in plan["cases"].items()
              if group.endswith("/debug")}
    # Compiling the compiler inside an eval costs more than optimizing stage 0.
    heavy = {(suite, name) for suite, names in suites.items() for name in names
             if any(p.startswith("compiler/src/") for p in cases[f"evals/{suite}/{name[:-4]}.expect"].inputs)}
    return suites, plan["jobs"] + (["full"] if full else []), heavy


def build(work, env, optimize):
    compiler, runner = work / "tinfold", work / "evals"
    # The C seed locates std relative to its own executable.
    (work / "std").symlink_to(Path.cwd() / "std")
    seed_env = env
    if not optimize:
        cc = work / "cc"
        cc.write_text('#!/bin/sh\nexec "$LOCAL_SEED_CC" "$@" -O0\n')
        cc.chmod(0o700)
        seed_env = dict(env, CC=str(cc), LOCAL_SEED_CC=env.get("CC") or "cc")
    subprocess.run([work / "seed", "build", "-o", compiler, "compiler/src/main.tin"],
                   env=seed_env, check=True)
    subprocess.run([compiler, "build", "--import-root", "compiler/src", "--import-root", "tools",
                    "--source-root", "eval-runner/src", "-o", runner, "eval-runner/src/main.tin"],
                   env=env, check=True)
    return compiler, runner


output_lock = Lock()


def report(message):
    with output_lock:
        print(message, flush=True)


def run_cases(compiler, runner, suites, jobs, work, env, modes, batch):
    failures = []
    work.mkdir()
    env = dict(env, TINFOLD_JOBS=str(jobs), TMPDIR=str(work), TINFOLD_TEMP_DIR=str(work),
               TINFOLD_CACHE_DIR=str(work / "cache"))
    for suite, ids in sorted(suites.items()):
        if any("," in name or not name.endswith(".tin") for name in ids):
            raise ValueError(f"invalid case list for {suite}")
        only = work / "cases"
        only.write_text(",".join(ids))
        for mode in modes:
            flags = ["--release", "--no-panic-snippets"] if mode == "release" else []
            label = f"{suite}/{mode}{batch}"
            report(f"== {label} ({len(ids)})")
            results = work / f"{suite}-{mode}"
            command = [runner, "--compiler", compiler, "--suite", "evals/" + suite,
                       "--only-file", only, "--observations", results, "--jobs", str(jobs),
                       "--cache-mode=off", "--timeout-ms", "300000", *flags]
            try:
                with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True, errors="backslashreplace") as child:
                    for line in child.stdout:
                        report(f"[{label}] " + line.rstrip("\n"))
                if child.returncode:
                    failures.append(f"{label} exited with {child.returncode}")
                else:
                    account(results, ids)
            except (OSError, ValueError) as error:
                failures.append(f"{label} {error}")
    return failures


def schedule(suites, jobs, heavy):
    # Already enough independent work to fill the pool? Keep the runner's normal batching.
    if not heavy or jobs < 4 or sum(map(len, suites.values())) > jobs:
        return [(suites, jobs, ("debug", "release"), "")]
    small, large = {}, {}
    for suite, ids in suites.items():
        for name in ids:
            group = large if (suite, name) in heavy else small
            group.setdefault(suite, []).append(name)
    # Release spends more time optimizing. Leave a worker for ordinary cases.
    available = jobs - bool(small)
    debug = available // 3
    tasks = [(large, available - debug, ("release",), "/compiler"),
             (large, debug, ("debug",), "/compiler")]
    if small:
        tasks.append((small, 1, ("debug", "release"), "/ordinary"))
    return tasks


def evaluate(suites, jobs, work, env, heavy):
    compiler, runner = build(work, env, bool(heavy))
    tasks = schedule(suites, jobs, heavy)
    with ThreadPoolExecutor(len(tasks)) as pool:
        running = [pool.submit(run_cases, compiler, runner, cases, budget, work / str(i), env, modes, batch)
                   for i, (cases, budget, modes, batch) in enumerate(tasks)]
        failures = [failure for task in running for failure in task.result()]
    if failures:
        raise ValueError("\n".join(failures))


def local(base, target, args):
    delta = changes(base)
    if not delta:
        print("No local changes.")
        return
    print("Local native evals only (stage 0). No interpreter, LLD or fixed-point checks.", flush=True)
    def plan():
        suites, deferred, heavy = selection(base, target, delta)
        if deferred:
            print("Deferred jobs:", ", ".join(deferred), flush=True)
        if not suites:
            print("No directly selected native evals.")
        return suites, heavy

    if args.plan:
        suites, _ = plan()
        for suite, ids in sorted(suites.items()):
            for name in ids:
                print(f"{suite}/{name}")
        return

    with tempfile.TemporaryDirectory(prefix="tinfold-local-") as temp, ThreadPoolExecutor(1) as pool:
        work = Path(temp).resolve()
        env = dict(os.environ, TINFOLD_HOME=str(Path.cwd()), TINFOLD_CACHE_MODE="off",
                   TINFOLD_JOBS=str(args.jobs), TINFOLD_SHARED_CACHE="none", TINFOLD_TEMP_DIR=str(work),
                   TMPDIR=str(work), TINFOLD_CACHE_DIR=str(work / "cache"))

        env.pop("TINFOLD_TARGET", None)

        def seed():
            subprocess.run(["bootstrap/build.sh", "-o", work / "seed"], env=dict(env, CFLAGS="-O0"), check=True)

        # Overlap the C build with planning for likely source edits.
        early = args.jobs > 1 and any(p.endswith((".tin", ".expect")) for p in delta)
        pending = pool.submit(seed) if early else None
        suites, heavy = plan()
        if not suites:
            return
        if pending:
            pending.result()
        else:
            seed()
        evaluate(suites, args.jobs, work, env, heavy)


def main():
    start = time.monotonic()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default="HEAD", help="compare the working tree with this revision")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--plan", action="store_true")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("jobs must be positive")
    os.chdir(Path(__file__).resolve().parents[1])
    target = {("Darwin", "arm64"): MAC, ("Linux", "x86_64"): LINUX}.get(
        (platform.system(), platform.machine()))
    if not target:
        parser.error("requires macOS arm64 or Linux x64")
    base = git("rev-parse", "--verify", "--end-of-options", args.base + "^{tree}").decode().strip()
    local(base, target, args)
    print(f"Local elapsed: {time.monotonic() - start:.2f}s")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"local evals: {error}")
