"""Plan and execute verification with only Git IDs and environment hashes retained."""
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
from direct_plan import MAC, LINUX, plan, full

SCHEMA = 1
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
        image = output("docker", "image", "inspect", "--format", "{{.Id}}", tag)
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


def prepare(tree, targets, records, force=False, base=None):
    identities = {}
    groups = {}
    requests = {}
    for target in targets:
        env = image = None
        if not base:
            env, image = identity(target, tree)
        identities[target] = (env, image)
        old = base or prior(records.get(target), env)
        if force or not old:
            requests[target] = full(tree, target, ["forced" if force else "missing baseline or environment change"])
        else:
            groups.setdefault(old, []).append(target)
    for old, group in groups.items():
        for request in plan(old, tree, group):
            requests[request["target"]] = request
    return [requests[t] for t in targets], identities


def check_paths(tree):
    files = snapshot(tree)
    links = {k: v.split()[-1] for k, v in files.items() if v.startswith(b"120000")}
    values = read_blobs(set(links.values()))
    for path, oid in links.items():
        join(os.path.dirname(path), values[oid].decode())
    if len({k.casefold() for k in files}) != len(files):
        raise ValueError("case collision in verification tree")


def invoke(argv, **kwargs):
    child = subprocess.Popen(argv, start_new_session=True, **kwargs)
    try:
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


def docker(root, command, image):
    # Anonymous writable container layer. Neither legacy Docker volume is mounted.
    archive = root.parent / "source.tar"
    subprocess.run(["tar", "--no-xattrs", "-cf", archive, "-C", root, "."], check=True, env=dict(os.environ, COPYFILE_DISABLE="1"))
    cid = root.parent / "cid"
    opts = [arg for key, value in FLAGS.items() for arg in ("-e", f"{key}={value}")]
    startup = 'mkdir /work/tinfold; cd /work/tinfold; tar -xf -; cmp docker/linux-x64-clang.sh /usr/local/bin/clang; exec "$@"'
    try:
        with archive.open("rb") as stream:
            invoke(["docker", "run", "--rm", "--pull=never", "--cidfile", cid, "-i", "--platform", "linux/amd64",
                    *opts, image, "sh", "-ec", startup, "verify", *command], stdin=stream)
    finally:
        if cid.exists():
            identifier = cid.read_text().strip()
            if len(identifier) == 64 and identifier.isalnum():
                if output("docker", "ps", "-aq", "--filter", "id=" + identifier):
                    subprocess.run(["docker", "rm", "-f", identifier], check=True)


def execute(request, image, jobs, parent):
    if not (request["jobs"] or request["cases"]):
        return
    tree = request["tree"]
    check_paths(tree)
    with tempfile.TemporaryDirectory(dir=parent, prefix="work-") as temp:
        base = Path(temp)
        repo = base / "tinfold"
        repo.mkdir()
        with tempfile.TemporaryFile(dir=base) as stream:
            subprocess.run(["git", "archive", "--format=tar", tree], stdout=stream, check=True)
            stream.seek(0)
            subprocess.run(["tar", "-xf", "-", "-C", repo], stdin=stream, check=True)
        (repo / "direct.json").write_text(json.dumps(request))
        command = ["python3", "-B", "scripts/direct_jobs.py", "--start", "direct.json", str(jobs)]
        if request["target"] == LINUX:
            docker(repo, command, image)
        else:
            env = {k: v for k, v in os.environ.items() if not k.startswith(("TINFOLD_", "GIT_"))}
            env.update(FLAGS, TMPDIR=str(base), HOME=str(base), CLANG_MODULE_CACHE_PATH=str(base / "modules"))
            invoke(command, cwd=repo, env=env)


@contextmanager
def exclusive(root):
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (root / "lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for orphan in root.glob("work-*"):
            if orphan.is_dir() and not orphan.is_symlink():
                shutil.rmtree(orphan)
        yield


def verify(targets, *, ref=None, jobs=4, force=False, root=STATE, base=None, dry=False):
    """Explicit bases are for replay. They never seed a trusted baseline."""
    if jobs < 1 or not targets or any(t not in (MAC, LINUX) for t in targets):
        raise ValueError("invalid jobs or targets")
    if not ref and git("status", "--porcelain"):
        raise ValueError("commit changes or name an immutable revision with --ref")
    commit = revision(ref or "HEAD")
    tree = tree_of(commit)
    old = tree_of(revision(base)) if base else None
    if dry:
        return prepare(tree, targets, read_state(root), force, old)[0]
    with exclusive(root):
        records = read_state(root)
        requests, identities = prepare(tree, targets, records, force, old)
        for request in requests:
            target = request["target"]
            env, image = identity(target, tree) if base else identities[target]
            started = time.monotonic()
            execute(request, image, jobs, root)
            if identity(target, tree)[0] != env or (not ref and revision("HEAD") != commit):
                raise ValueError("inputs changed during verification")
            previous = records.get(target, {})
            records[target] = dict(tree=tree, commit=commit, policy=SCHEMA, env=env,
                                   full=tree if "full" in request["jobs"] else previous.get("full"))
            print(f"{target} {tree[:12]} {time.monotonic()-started:.2f}s", flush=True)
        if not base:
            publish(root, records)
        return requests
