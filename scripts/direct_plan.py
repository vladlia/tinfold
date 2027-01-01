"""One-hop trigger selection. Reading a selected program's imports never queues another scan."""
from collections import defaultdict
import re

from direct_inputs import Tree, checked, git, snapshot

MAC, LINUX = "macos-arm64", "linux-x64"
TABLE = "evals/owners.tsv"
FEATURES = "compiler/src/tables.tin"
JOBS = {"fixed_point", "library", "sources", "coverage", "langref", "lsp", "runner",
        "linux_object_cache", "linux_inspect_elf", "planner", "profiler", "seed"}
JOB_IDS = {"job:" + name for name in JOBS} | {"job:full"}
LLD = {"runtime", "platform", "concurrency", "debugger"}
# Changes to selection, dependency facts or baseline trust invalidate prior evidence.
POLICY = {"compiler/src/driver/direct_deps.tin", "scripts/direct_collect.py", "scripts/direct_index.py",
          "scripts/direct_inputs.py", "scripts/direct_plan.py", "scripts/direct_verify.py",
          "scripts/verify-direct.py", "scripts/module-deps.py", "scripts/selfhost.sh",
          "scripts/qualify-linux-x64.sh", "evals/suites.txt"}


def needs_compiler(plan):
    return bool(plan["cases"] or set(plan["jobs"]) - {"planner", "coverage"})


def production(p):
    return (p.startswith(("compiler/src/", "tools/", "eval-runner/", "libs/", "std/")) and p.endswith(".tin")
            or p.startswith(("bootstrap/src/", "runtime/")) and p.endswith((".c", ".h", ".S", ".metal")))


def mappings(tree, only=None):
    table = defaultdict(set)
    owned = set()
    shared = []
    entries = set(tree.entries) if only is None else None
    for n, line in enumerate(tree.data(TABLE).decode().splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        # Consecutive module rows can share the same literal contract list.
        path, *columns = line.split("\t")
        if path == "@checks":
            shared = columns
            continue
        role, *keys = columns
        if path == "@cases":
            shared.extend(f"evals/{role}/{name}.expect" for name in keys)
            continue
        if only is not None and path not in only:
            continue
        if role == "owner" and not keys:
            keys = shared
        if (only is None and checked(path) not in tree.files) or role not in ("owner", "input") or not keys:
            raise ValueError(f"{TABLE}:{n}: missing input or invalid role for {path}")
        for key in keys:
            if entries is not None and key not in entries and key not in JOB_IDS:
                raise ValueError(f"{TABLE}:{n}: unknown check {key}")
            if key in table[path] or (role == "input" and not key.startswith("job:")):
                raise ValueError(f"{TABLE}:{n}: duplicate or invalid binding {key}")
            table[path].add(key)
        if role == "owner":
            owned.add(path)
    return table, owned


def inventory(tree):
    registered, owned = mappings(tree)
    return sorted(p for p in tree.files if (production(p) and p not in owned) or unregistered(p, registered))


def unregistered(path, registered):
    return (path.startswith("scripts/") and path.endswith((".py", ".sh"))
            and path not in POLICY and path not in registered and jobs_for(path, registered) == {"full"})


def modes(key, case, target):
    _, suite, theme, *_ = key.split("/")
    tokens = case.requires
    if theme == "platform":
        tokens += (key.split("/")[3],)
    excluded = ("macos-", "metal", "arm64-") if target == LINUX else ("linux-", "x64-")
    if any(token.startswith(excluded) for token in tokens):
        return []
    result = ["debug", "release"]
    if case.interpret:
        result.append("interpret")
    if target == LINUX and suite == "mainline" and theme in LLD:
        result += ["lld-debug", "lld-release"]
    return result


def jobs_for(path, used):
    if path in POLICY:
        return {"full"}
    if path == "scripts/direct_jobs.py":
        return {"planner", "runner"}
    # Match top-level unittest discovery in direct_jobs.
    if path == "scripts/local-evals.py" or re.fullmatch(r"scripts/test_\w*\.py", path):
        return {"planner"}
    if path.startswith(("docs/langref/", "tools/langref/")):
        return {"langref"}
    if path == "docs/DIAGNOSTICS.md":
        return {"coverage"}
    if path.startswith("tools/memory-profiler/"):
        return {"profiler"}
    if path.startswith("tools/lsp/"):
        return {"lsp"}
    if path.startswith(("compiler/src/", "bootstrap/src/", "runtime/")):
        jobs = {"fixed_point"}
        if path.startswith("compiler/src/diagnostics/"):
            jobs.add("coverage")
        return jobs
    if path.startswith(("std/", "libs/")) and path.endswith(".tin"):
        return {"library"}
    if path.startswith(("tools/runner/", "eval-runner/")):
        return {"runner"}
    if path.endswith(".md") and path.startswith(("docs/", "README.")):
        return set()
    if path == "tinfold.json":
        return {"library"}
    if path.startswith("evals/") and "/support/" in path and path.endswith(".tin"):
        return set()
    if path == TABLE or path in used:
        return set()
    return {"full"}


def check_ids(old, new, delta):
    before, former = mappings(old)
    after, owners = mappings(new)
    for path in delta | (before.keys() - after.keys()):
        if path in new.files and unregistered(path, after):
            raise ValueError(f"register a check for script {path} in {TABLE} or classify it in direct_plan.py")
    missing = {p for p in (delta | (former - owners)) if p in new.files and production(p)} - owners
    if missing:
        raise ValueError(f"missing owner in {TABLE} for " + ", ".join(sorted(missing)))
    triggers = defaultdict(set)
    for p in before.keys() | after.keys():
        for key in (before[p] | after[p] if p in delta else before[p] ^ after[p]):
            triggers[key].add(p)
    return triggers, before.keys() | after.keys()


def select(old, new, delta):
    triggers, covered = check_ids(old, new, delta)
    old_cases, cases = dict(old.cases()), dict(new.cases())
    if FEATURES in delta:
        # No verified compiler answers are available for an explicit replay.
        for key in old.feature_cases | new.feature_cases:
            triggers[key].add(FEATURES)
    used = set(covered)
    for source in (old_cases, cases):
        for key, case in source.items():
            used.update(case.inputs)
            hit = case.inputs & delta
            if hit:
                triggers[key].update(hit)
    for key, case in cases.items():
        if old_cases.get(key) != case:
            triggers[key].add("new or changed binding")
        if case.uncertain and any(p.endswith((".tin", ".json")) for p in delta):
            triggers[key].add("unresolved input")
        if case.peer and case.peer not in cases:
            raise ValueError(f"{key}: missing same_as {case.peer}")
    # The runner invokes the comparison peer itself. Do not follow a chain.
    direct = set(triggers)
    for key, case in cases.items():
        if case.peer in direct:
            triggers[key].add(case.peer)
    for path in sorted(delta):
        if path.endswith("/interpreter-gaps.txt"):
            for key in cases:
                if key.startswith(path.rsplit("/", 1)[0] + "/"):
                    triggers[key].add(path)
            continue
        if path.endswith(".tin") and path in new.files and production(path):
            triggers["job:sources"].add(path)
        for job in jobs_for(path, used):
            triggers["job:" + job].add(path)
    return cases, triggers


def request(tree, target, cases, triggers):
    reasons, groups, jobs = {}, defaultdict(list), []
    for key in sorted(triggers):
        if key.startswith("job:"):
            if (key.startswith("job:linux_") and target != LINUX) or (key == "job:profiler" and target != MAC):
                continue
            jobs.append(key[4:])
        elif key in cases:
            suite, _, relative = key[6:].partition("/")
            applicable = modes(key, cases[key], target)
            if not applicable:
                continue
            for mode in applicable:
                groups[suite + "/" + mode].append(relative[:-7] + ".tin")
        else:
            continue  # Deleted case. The new ownership table has already been validated.
        reasons[key] = sorted(triggers[key])
    if "full" in jobs:
        return full(tree, target, reasons["job:full"])
    return dict(version=1, tree=tree, target=target, jobs=jobs, cases=dict(groups), reasons=reasons)


def full(tree, target, reasons):
    return dict(version=1, tree=tree, target=target, jobs=["full"], cases={}, reasons={"job:full": reasons})


def plan(base, tree, targets):
    if base == tree:
        return [request(tree, t, {}, {}) for t in targets]
    names = git("diff-tree", "--no-renames", "-r", "-z", "--name-only", base, tree)
    delta = {p.decode() for p in names.split(b"\0") if p}
    blobs = {}
    old, new = [Tree(snapshot(rev), blobs) for rev in (base, tree)]
    cases, triggers = select(old, new, delta)
    return [request(tree, t, cases, triggers) for t in targets]
