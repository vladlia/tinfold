"""Execute exact selected jobs in a disposable checkout, on either target."""
from concurrent.futures import ThreadPoolExecutor
import filecmp
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time

from direct_plan import JOBS, MAC, LINUX, needs_compiler, request
from direct_collect import collect
from direct_inputs import Case

RELEASE = "build/release2/tinfold"
DEBUG = "build/stage2/tinfold"
RUNNER = "build/eval-runner/tinfold-evals"


def run(*args, **options):
    subprocess.run(args, check=True, **options)


def lsp(target):
    run("tools/lsp/build.sh")
    binary = "build/lsp/tinfold-lsp"
    if target == MAC:
        run("python3", "tools/lsp/test_functions.py", binary, RELEASE)
        run("python3", "tools/lsp/test_completion_audit.py", binary)
    else:
        run("python3", "tools/lsp/test_lsp.py", binary)
        run("python3", "tools/lsp/test_root.py", binary, RELEASE)


def linked_env():
    """Use the same Clang driver options as qualify-linux-x64.sh."""
    folder = Path("build/lld").resolve()
    folder.mkdir(exist_ok=True)
    driver = folder / "clang"
    driver.write_text(f'#!/bin/sh\nexec {shutil.which("clang")} -fuse-ld=lld -Wno-unused-command-line-argument "$@"\n')
    driver.chmod(0o755)
    return dict(os.environ, PATH=str(folder) + os.pathsep + os.environ["PATH"])


def account(path, expected):
    left = set(expected)
    for line in path.read_bytes().splitlines():
        observation = json.loads(line)
        case = observation["case"]
        if case not in left:
            raise ValueError(f"duplicate or unexpected result {case}")
        left.remove(case)
        if observation["outcome"] == "skipped":
            print("skip", case, observation["reason"])
    if left:
        raise ValueError(f"missing results for {sorted(left)}")


def evaluate(group, ids, budget, driver=None):
    suite, mode = group.split("/")
    if not ids or len(ids) != len(set(ids)) or any("," in i or not i.endswith(".tin") for i in ids):
        raise ValueError(f"invalid case list for {group}")
    compiler = driver or (DEBUG if mode == "debug" else RELEASE)
    flags = {"debug": [], "release": ["--release", "--no-panic-snippets"], "interpret": ["--engine", "interpret"]}
    args = flags[mode.removeprefix("lld-")]
    env = linked_env() if mode.startswith("lld-") else os.environ.copy()
    env["TINFOLD_HOME"] = str(Path.cwd())
    with tempfile.TemporaryDirectory(dir="build") as temp:
        only, observations = Path(temp, "cases"), Path(temp, "results")
        only.write_text(",".join(ids))
        print(f"== {group} ({len(ids)})", flush=True)
        run(RUNNER, "--compiler", compiler, "--suite", "evals/" + suite, "--only-file", only,
            "--observations", observations, "--jobs", budget, "--timeout-ms", "300000",
            "--cache-mode=off", *args, env=env)
        # The runner judges expected signals and known interpreter gaps.
        account(observations, ids)


def feature_changes(plan, rows):
    changed = {k for k, old in plan.get("feature_checks", {}).items() if k in rows and rows[k][5] != old}
    if not changed:
        return
    affected = changed | {k for k, row in rows.items() if row[1] in changed}
    cases = {k: Case(frozenset(v[0]), v[1], v[2], tuple(v[3]), v[4]) for k, v in rows.items()}
    extra = request(plan["tree"], plan["target"], cases, {k: {"feature changed"} for k in affected})
    for group, ids in extra["cases"].items():
        plan["cases"][group] = sorted(set(plan["cases"].get(group, [])) | set(ids))
    print("Changed feature answers:", sorted(changed), flush=True)


def dependencies(plan):
    if "collect" not in plan:
        return
    keys, files = plan["collect"]
    rows = collect(RELEASE, keys, {p: b"120000" if link else b"" for p, link in files.items()})
    # A feature-table edit rebuilds the compiler anyway. Ask the new compiler
    # which answers changed before scheduling the affected programs.
    feature_changes(plan, rows)
    report = Path("/reports" if plan["target"] == LINUX else "../reports") / "rows"
    report.write_text(json.dumps(rows, sort_keys=True))


def standalone(jobs):
    if "seed" in jobs:
        run("bootstrap/build.sh", "--test")
    if "runner" in jobs:
        run("bash", "tools/tinfold-lib/build.sh")
        run("python3", "benchmarks/incremental/shared_runner.py", "RunnerChecks")
    if "profiler" in jobs:
        engine = "build/verify-profiler"
        run(RELEASE, "build", "--release", "-o", engine, "tools/memory-profiler/engine/main.tin")
        run("python3", "tools/memory-profiler/test.py", RELEASE, engine)


def check_sources(plan, jobs):
    if "sources" in jobs:
        sources = plan["reasons"]["job:sources"]
        # Check formatter idempotence on scratch copies. Several tools have
        # intentional formatting, such as generated data or long usage lines.
        with tempfile.TemporaryDirectory(dir="build") as folder:
            copies = []
            for i, source in enumerate(sources):
                copies.append(shutil.copyfile(source, Path(folder, f"{i}.tin")))
            run(RELEASE, "fmt", "--", *copies)
            run(RELEASE, "fmt", "--check", "--", *copies)
        run("python3", "scripts/lint-sources.py", RELEASE, "--", *sources)
    if "library" in jobs:
        run("scripts/check-library.sh", RELEASE)


def selected(plan, budget):
    jobs = set(plan["jobs"])
    if jobs - JOBS:
        raise ValueError(f"unknown jobs {jobs - JOBS}")
    os.environ["TINFOLD"] = str(Path(RELEASE).resolve())
    dependencies(plan)
    if plan["cases"] or jobs & {"runner", "langref"}:
        run("sh", "eval-runner/build.sh")
    check_sources(plan, jobs)
    if "langref" in jobs:
        run("scripts/langref.sh", "--check", "--compiler", RELEASE)
    if "lsp" in jobs:
        lsp(plan["target"])
    standalone(jobs)
    if "linux_object_cache" in jobs:
        run("python3", "scripts/object-cache.py", RELEASE)
    if "linux_inspect_elf" in jobs:
        run("python3", "scripts/inspect-elf.py", RELEASE)
    for group, ids in sorted(plan["cases"].items()):
        evaluate(group, ids, budget)


def planner_tests():
    if not Path("scripts/test_direct.py").is_file():
        raise ValueError("missing planner tests")
    run("python3", "-B", "-m", "unittest", "discover", "-s", "scripts", "-p", "test_*.py")


def build_stage1(plan, budget, pool):
    jobs = set(plan["jobs"])
    tests = pool.submit(planner_tests) if "planner" in jobs else None
    seed = "build/seed/tinfold"
    run("bootstrap/build.sh", "--jobs", budget, "-o", seed, env=dict(os.environ, CFLAGS="-O0"))
    stage0 = Path("build/stage0/tinfold").resolve()
    stage0.parent.mkdir()
    run(seed, "build", "-o", stage0, "compiler/src/main.tin", env=dict(os.environ, TINFOLD_JOBS=budget))
    tools = []
    env = dict(os.environ, TINFOLD=str(stage0), TINFOLD_JOBS="1")
    if plan["cases"] or "runner" in jobs:
        Path(RUNNER).parent.mkdir()
        tools.append(pool.submit(run, stage0, "build", "--import-root", "compiler/src", "--import-root", "tools",
                                 "--source-root", "eval-runner/src", "-o", RUNNER, "eval-runner/src/main.tin", env=env))
    if "runner" in jobs:
        tools.append(pool.submit(run, "bash", "tools/tinfold-lib/build.sh", "--debug", env=env))
    driver = Path("build/stage1/tinfold").resolve()
    driver.parent.mkdir()
    run(stage0, "build", "--release", "-o", driver, "main.tin", cwd="compiler/src",
        env=dict(os.environ, TINFOLD_JOBS=str(int(budget) - len(tools))))
    for task in tools:
        task.result()
    if tests:
        tests.result()
    # RunnerChecks and CompilerReports expect the release driver here.
    # This alias exists only in the disposable archive, never in a developer build.
    Path(RELEASE).parent.mkdir()
    Path(RELEASE).symlink_to(driver)
    return driver


def compare_ir(driver):
    proof = driver.with_name("proof.ll")
    run(driver, "build", "--release", "--emit-ir", "-o", proof, "main.tin", cwd="compiler/src")
    if not proof.stat().st_size or not filecmp.cmp(proof, driver.with_suffix(".ll"), shallow=False):
        raise ValueError("stage1 and self-compiled release IR differ")
    print("identical release IR", flush=True)


def small_run(plan, budget):
    jobs = set(plan["jobs"])
    temp = Path("build/tmp").resolve()
    temp.mkdir(parents=True)
    os.environ.update(TINFOLD_TEMP_DIR=str(temp), TINFOLD_JOBS="1")
    with ThreadPoolExecutor(6) as pool:
        driver = build_stage1(plan, budget, pool)
        os.environ["TINFOLD"] = str(driver)
        tasks = [pool.submit(compare_ir, driver), pool.submit(check_sources, plan, jobs)]
        if "runner" in jobs:
            tasks.append(pool.submit(run, "python3", "benchmarks/incremental/shared_runner.py", "RunnerChecks"))
        if "planner" in jobs:
            # Discovery during bootstrap skipped the compiler-dependent checks.
            tasks.append(pool.submit(run, "python3", "-B", "scripts/test_direct.py", "CompilerReports"))
        dependencies(plan)
        for group, ids in sorted(plan["cases"].items(), reverse=True):
            slots = min(int(budget) - 1, 4) if group.endswith("/release") else 2
            tasks.append(pool.submit(evaluate, group, ids, str(slots), str(driver)))
        for task in tasks:
            task.result()
    # As in selfhost.sh, allow the asynchronous exit watcher to finish.
    for _ in range(10):
        if not any(temp.iterdir()):
            return
        time.sleep(0.2)
    raise ValueError(f"temporary files left behind: {list(temp.iterdir())}")


def execute(file, budget):
    plan = json.loads(file.read_text())
    actual = {("Darwin", "arm64"): MAC, ("Linux", "x86_64"): LINUX}[platform.system(), platform.machine()]
    if plan["version"] != 1 or actual != plan["target"]:
        raise ValueError("wrong execution platform or plan version")
    jobs = set(plan["jobs"])
    if "coverage" in jobs:
        run("scripts/diagnostics-coverage.sh")
    flags = ["--gate-lock", "none", "--shared-cache", "none", "--fresh", "--jobs", budget]
    if plan.get("stage1"):
        small_run(plan, budget)
    elif jobs == {"full"}:
        script = "scripts/selfhost.sh" if actual == MAC else "scripts/qualify-linux-x64.sh"
        run(script, "--stage3", "--all-suites", *flags)
        dependencies(plan)
        os.environ["TINFOLD"] = str(Path(RELEASE).resolve())
        standalone({"seed", "runner", "profiler"} if actual == MAC else {"seed", "runner"})
        if actual == MAC:
            lsp(actual)
    elif needs_compiler(plan) or "collect" in plan:
        if "fixed_point" in jobs:
            flags.append("--stage3")
        run("scripts/selfhost.sh", "--direct-plan", file.resolve(), *flags)
    # Use the freshly built compiler for protocol tests when this plan needed one.
    if jobs & {"planner", "full"} and not plan.get("stage1"):
        planner_tests()
    print(f"verified {actual} {plan['tree']}", flush=True)


if __name__ == "__main__":
    if sys.argv[1] == "--start":
        execute(Path(sys.argv[2]), sys.argv[3])
    else:
        selected(json.loads(Path(sys.argv[1]).read_text()), sys.argv[2])
