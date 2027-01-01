"""Plan and execute verification with only Git IDs and environment hashes retained."""
from concurrent.futures import ThreadPoolExecutor, as_completed
from threading import Event
from contextlib import contextmanager
import fcntl
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import signal
import shutil
import subprocess
import tempfile
import time

from direct_inputs import git, snapshot, read_blobs, join
from direct_plan import MAC, LINUX, plan, full, Tree, inventory, needs_compiler

import direct_index as index

SCHEMA = 2
STATE = Path.home() / ".cache/tinfold/direct/local"
FLAGS = {"TINFOLD_CACHE_MODE": "off", "TINFOLD_SHARED_CACHE": "none",
         "TINFOLD_EVAL_TIMEOUT_MS": "300000", "PYTHONDONTWRITEBYTECODE": "1"}


def digest(value):
    return sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def revision(ref):
    return git("rev-parse", "--verify", "--end-of-options", ref + "^{commit}").decode().strip()


def tree_of(commit):
    return git("rev-parse", "--verify", "--end-of-options", commit + "^{tree}").decode().strip()


def identity(target, tree):
    if target == LINUX:
        dockerfile = git("show", tree + ":docker/linux-x64.Dockerfile")
        tag = "tinfold-linux-x64:" + sha256(dockerfile).hexdigest()[:12]
        try:
            image = output("docker", "image", "inspect", "--format", "{{.Id}}", tag)
        except subprocess.CalledProcessError as error:
            raise ValueError(f"check Docker and provision {tag} from docker/linux-x64.Dockerfile before verification") from error
        info = output("docker", "info", "--format", "{{.Architecture}} {{.ServerVersion}} {{.KernelVersion}}")
        return digest([image, info, platform.machine(), git("rev-parse", tree + ":docker").decode()]), image
    if target != MAC or (platform.system(), platform.machine()) != ("Darwin", "arm64"):
        raise ValueError("native verification requires macOS arm64")
    sdk = output("xcrun", "--show-sdk-path")
    tools = [output("xcrun", "-f", t) for t in ("clang", "ld")]
    files = [os.stat(p) for p in (*tools, sdk + "/SDKSettings.plist")]
    info = [(s.st_ino, s.st_mtime_ns, s.st_size) for s in files]
    cpu = output("sysctl", "-n", "machdep.cpu.brand_string")
    return digest([sdk, tools, info, cpu, platform.platform(), os.getenv("PATH")]), None


def read_state(root):
    try:
        raw = (root / "verified.json").read_bytes()
        if len(raw) > 8192:
            return {}
        data = json.loads(raw)
        records = data["records"]
        if data["checksum"] == digest(records) and isinstance(records, dict):
            return records
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return {}


def publish(root, records):
    tmp = root / "pending"
    body = json.dumps(dict(records=records, checksum=digest(records)), sort_keys=True)
    if len(body) > 8192:
        raise ValueError("oversized verification state")
    with tmp.open("w") as f:
        f.write(body)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, root / "verified.json")


def prior(record, env):
    if not isinstance(record, dict) or record.get("policy") != SCHEMA or record.get("env") != env:
        return None
    tree = record.get("tree", "")
    if not isinstance(tree, str) or len(tree) not in (40, 64) or any(c not in "0123456789abcdef" for c in tree):
        return None
    if subprocess.run(["git", "cat-file", "-e", tree + "^{tree}"], stderr=subprocess.DEVNULL).returncode:
        return None
    return tree


def prepare(tree, targets, records, force=False, base=None, root=STATE):
    identities = {}
    groups = {}
    changes = {}
    cached = {}
    requests = {}
    for target in targets:
        env = image = None
        if not base:
            env, image = identity(target, tree)
        identities[target] = (env, image)
        old = base or prior(records.get(target), env)
        if force or not old:
            requests[target] = full(tree, target, ["forced" if force else "missing baseline or environment change"])
        elif base:
            groups.setdefault(old, []).append(target)
        else:
            token = records[target].get("index")
            if not isinstance(token, str):
                requests[target] = full(tree, target, ["missing dependency index"])
                continue
            if token not in cached:
                cached[token] = index.load(root, token)
            if cached[token] is None:
                requests[target] = full(tree, target, ["missing or corrupt dependency index"])
                continue
            if old == tree:
                groups.setdefault(old, []).append(target)
                continue
            if old not in changes:
                delta = index.modified(old, tree)
                changes[old] = delta, index.mappings(index.Owners(tree), only=delta)[0] if delta else None
            delta, owners = changes[old]
            if delta is None:
                groups.setdefault(old, []).append(target)
            else:
                requests[target] = index.lookup(cached[token], tree, target, delta, owners)
    for old, group in groups.items():
        for request in plan(old, tree, group):
            # Test modules do not affect import resolution. For plans with no
            # compiler, reconcile any removed or platform-filtered entries locally.
            if old != tree and not base and needs_compiler(request):
                request["refresh"] = "all"
                request["feature_checks"] = index.queried(cached[records[request["target"]]["index"]])
            elif old != tree and not base:
                request["reconcile"] = True
            requests[request["target"]] = request
    return [requests[t] for t in targets], identities


def validate_full(tree):
    candidate = Tree(snapshot(tree), {})
    missing = inventory(candidate)
    if missing:
        raise ValueError("missing owners for " + ", ".join(missing))
    for key, case in candidate.cases():
        if case.peer and case.peer not in candidate.files:
            raise ValueError(f"{key}: missing same_as {case.peer}")


def check_paths(tree):
    files = snapshot(tree)
    links = {k: v.split()[-1] for k, v in files.items() if v.startswith(b"120000")}
    values = read_blobs(set(links.values()))
    for path, oid in links.items():
        join(os.path.dirname(path), values[oid].decode())
    if len({k.casefold() for k in files}) != len(files):
        raise ValueError("case collision in verification tree")
    return files


def invoke(argv, cancel=None, **kwargs):
    child = subprocess.Popen(argv, start_new_session=True, **kwargs)
    try:
        while cancel is not None and child.poll() is None:
            if cancel.wait(0.1):
                raise InterruptedError("verification cancelled")
        if child.wait():
            raise subprocess.CalledProcessError(child.returncode, argv)
    finally:
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGTERM)
            try:
                child.wait(timeout=4)
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                child.wait()


def cleanup_container(base):
    cid = base / "cid"
    if not cid.is_file():
        return
    identifier = cid.read_text().strip()
    if len(identifier) == 64 and identifier.isalnum():
        if output("docker", "ps", "-aq", "--filter", "id=" + identifier,
                  "--filter", "label=tinfold.direct=" + base.name):
            subprocess.run(["docker", "rm", "-f", identifier], check=True)


def docker(root, command, image, cancel):
    # Anonymous writable container layer. Neither legacy Docker volume is mounted.
    archive = root.parent / "source.tar"
    subprocess.run(["tar", "--no-xattrs", "-cf", archive, "-C", root, "."], check=True, env=dict(os.environ, COPYFILE_DISABLE="1"))
    cid = root.parent / "cid"
    opts = [arg for key, value in FLAGS.items() for arg in ("-e", f"{key}={value}")]
    startup = 'mkdir /work/tinfold; cd /work/tinfold; tar -xf -; cmp docker/linux-x64-clang.sh /usr/local/bin/clang; exec "$@"'
    try:
        with archive.open("rb") as stream:
            invoke(["docker", "run", "--rm", "--pull=never", "--label", "tinfold.direct=" + root.parent.name, "--cidfile", cid, "-i", "--platform", "linux/amd64",
                    "--mount", f"type=bind,src={root.parent / 'reports'},dst=/reports", *opts, image, "sh", "-ec", startup, "verify", *command], stdin=stream, cancel=cancel)
    finally:
        cleanup_container(root.parent)


def execute(request, image, jobs, parent, cancel=None):
    if not (request["jobs"] or request["cases"]):
        return
    tree = request["tree"]
    files = check_paths(tree)
    with tempfile.TemporaryDirectory(dir=parent, prefix="work-") as temp:
        base = Path(temp)
        (base / ".direct-scratch").touch()
        repo = base / "tinfold"
        repo.mkdir()
        with tempfile.TemporaryFile(dir=base) as stream:
            subprocess.run(["git", "archive", "--format=tar", tree], stdout=stream, check=True)
            stream.seek(0)
            subprocess.run(["tar", "-xf", "-", "-C", repo], stdin=stream, check=True)
        reports = base / "reports"
        reports.mkdir()
        reports.chmod(0o777)  # Private parent, writable by the container's unprivileged UID.
        refresh = request.get("refresh")
        if refresh:
            keys = Tree(files, {}, metadata_only=True).entries if refresh == "all" else refresh
            request = dict(request, collect=[keys, {p: m.startswith(b"120000") for p, m in files.items()}])
        (repo / "direct.json").write_text(json.dumps(request))
        command = ["python3", "-B", "scripts/direct_jobs.py", "--start", "direct.json", str(jobs)]
        if request["target"] == LINUX:
            docker(repo, command, image, cancel)
        else:
            env = {k: os.environ[k] for k in ("PATH", "LANG", "LC_ALL", "DEVELOPER_DIR", "SDKROOT") if k in os.environ}
            env.update(FLAGS, TMPDIR=str(base), HOME=str(base), CLANG_MODULE_CACHE_PATH=str(base / "modules"))
            invoke(command, cwd=repo, env=env, cancel=cancel)
        if refresh:
            report = reports / "rows"
            if report.is_symlink() or not report.is_file():
                raise ValueError("missing compiler dependency reports")
            rows = json.loads(report.read_bytes())
            if set(rows) != set(keys):
                raise ValueError("incomplete compiler dependency reports")
            return rows


@contextmanager
def exclusive(root):
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (root / "lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for orphan in root.glob("work-*"):
            if not orphan.is_symlink() and (orphan / ".direct-scratch").is_file():
                cleanup_container(orphan)
                shutil.rmtree(orphan)
        yield


def small_selection(request):
    return (needs_compiler(request)
            and set(request["jobs"]) <= {"sources", "planner", "runner", "library", "coverage"}
            # The fast build invokes stage0 directly for the debug runner.
            and "eval-runner/build.sh" not in request.get("reasons", {}).get("job:runner", ())
            and not request.get("feature_checks") and request.get("refresh") != "all"
            and sum(map(len, request["cases"].values())) <= 18
            and all(group.startswith("mainline/") and "lld-" not in group for group in request["cases"]))


def run_targets(requests, identities, jobs, root, replay):
    def run(request, budget, cancel=None):
        target = request["target"]
        started = time.monotonic()
        image = identity(target, request["tree"])[1] if replay else identities[target][1]
        rows = execute(request, image, budget, root, cancel)
        print(f"{target} {request['tree'][:12]} {time.monotonic()-started:.2f}s", flush=True)
        return rows

    # A manual budget keeps the existing serial schedule. On a ten-core
    # host give emulated Linux more of the stage1 build parallelism.
    if jobs is None and all(map(small_selection, requests)) and (os.cpu_count() or 1) >= 10:
        cancel = Event()
        with ThreadPoolExecutor(2) as pool:
            try:
                tasks = [pool.submit(run, dict(r, stage1=True), 6 if r["target"] == LINUX else 4, cancel)
                         for r in requests]
                # Notice either failure immediately, but preserve target order for index publication.
                results = {task: task.result() for task in as_completed(tasks)}
                return [results[task] for task in tasks]
            finally:
                cancel.set()
    return [run(r, jobs or 4) if r["jobs"] or r["cases"] else None for r in requests]


def verify(targets, *, ref=None, jobs=None, force=False, root=STATE, base=None, dry=False, shadow=False):
    """Explicit bases are for replay. They never seed a trusted baseline."""
    if (jobs is not None and jobs < 1) or not targets or any(t not in (MAC, LINUX) for t in targets):
        raise ValueError("invalid jobs or targets")
    if not ref and git("status", "--porcelain"):
        raise ValueError("commit changes or name an immutable revision with --ref")
    commit = revision(ref or "HEAD")
    tree = tree_of(commit)
    old = tree_of(revision(base)) if base else None
    if shadow and (base or force):
        raise ValueError("shadow requires a trusted incremental plan")
    if dry:
        return prepare(tree, targets, read_state(root), force, old, root)[0]
    with exclusive(root):
        records = read_state(root)
        index.prune(root, records)
        requests, identities = prepare(tree, targets, records, force, old, root)
        if shadow:
            print("Shadow selection", json.dumps(requests, sort_keys=True), flush=True)
            requests = [full(tree, t, ["shadow"]) for t in targets]
        if any("full" in r["jobs"] for r in requests):
            validate_full(tree)
        updates = {}
        for request in requests:
            target = request["target"]
            if "full" in request["jobs"]:
                print(f"{target} full verification triggered by " + ", ".join(request["reasons"]["job:full"]), flush=True)
            if not request["jobs"] and not request["cases"]:
                print(f"{target} {tree[:12]} no applicable changes", flush=True)
            if not base and "full" in request["jobs"]:
                request["refresh"] = "all"
                request.pop("feature_checks", None)
        results = run_targets(requests, identities, jobs, root, bool(base))
        for request, rows in zip(requests, results):
            if base:
                continue
            target = request["target"]
            env = identities[target][0]
            previous = records.get(target, {})
            token = previous.get("index") if isinstance(previous, dict) else None
            if request.get("reconcile"):
                updates[target] = index.reconcile(index.load(root, token), Tree(snapshot(tree), {}), target)
            if request.get("refresh") and (request["jobs"] or request["cases"]):
                if rows is None:
                    raise ValueError("missing index update")
                if request["refresh"] != "all":
                    prior_rows = index.unpack(index.load(root, token))
                    prior_rows.update(rows)
                    rows = prior_rows
                updates[target] = index.build(rows)
            if isinstance(previous, dict):
                last = previous.get("commit")
                if last and last != commit and not subprocess.run(
                        ["git", "merge-base", "--is-ancestor", commit, last],
                        stderr=subprocess.DEVNULL).returncode:
                    raise ValueError("older revision cannot replace a newer baseline")
            records[target] = dict(tree=tree, commit=commit, policy=SCHEMA, env=env, index=token,
                                   full=tree if "full" in request["jobs"] else previous.get("full"))
        if not base:
            if not ref and revision("HEAD") != commit:
                raise ValueError("HEAD changed during verification")
            if any(identity(t, tree)[0] != identities[t][0] for t in targets):
                raise ValueError("environment changed during verification")
            for target, update in updates.items():
                records[target]["index"] = index.save(root, update)
            if read_state(root) != records:
                publish(root, records)
                index.prune(root, records)
        return requests
