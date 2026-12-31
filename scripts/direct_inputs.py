"""Read direct case inputs from immutable Git trees. Never walk imported modules."""
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import posixpath as posix
import re
import runpy
import subprocess

SCAN = runpy.run_path(str(Path(__file__).with_name("module-deps.py")))["parse_text"]
NATIVE = set("--release --release-small --debugger --no-overflow-checks --prove-checks "
             "--mem-hooks --mem-profile --cpu-profile --interpret --target --cc".split())
HEADER = re.compile(r"(stdout|stderr)\s*<<\s*(\w+)", re.ASCII)


def git(*args, **opts):
    return subprocess.check_output(["git", *args], **opts)


def snapshot(tree):
    result = {}
    for row in git("ls-tree", "-rz", tree).split(b"\0"):
        if row:
            meta, path = row.split(b"\t", 1)
            result[path.decode()] = meta
    return result


def read_blobs(ids):
    """One git process for all distinct case sources across both revisions."""
    if not ids:
        return {}
    data = git("cat-file", "--batch", input=b"\n".join(ids) + b"\n")
    blobs = {}
    offset = 0
    while offset < len(data):
        end = data.index(b"\n", offset)
        oid, kind, size = data[offset:end].split()
        if kind != b"blob":
            raise ValueError("expected a Git blob")
        offset = end + int(size) + 2
        blobs[oid] = data[end + 1:offset - 1]
    return blobs


def checked(path):
    if (not path or path.startswith("/") or "\\" in path or "\0" in path
            or any(p in ("", ".", "..") for p in path.split("/"))):
        raise ValueError(f"invalid repository path {path!r}")
    return path


def join(base, name):
    return checked(posix.normpath(posix.join(base, name)))


def fields(data):
    """Match expect.tin, including exact heredoc delimiters and repeated keys."""
    items = defaultdict(list)
    lines = iter(data.decode(errors="replace").replace("\r\n", "\n").split("\n"))
    for raw in lines:
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        header = HEADER.fullmatch(line)
        if header:
            key, delim = header.groups()
            body = []
            for part in lines:
                if part == delim:
                    break
                body.append(part + "\n")
            else:
                raise ValueError("unclosed expectation block")
            value = "".join(body)
        else:
            key, sep, value = line.partition("=")
            if not sep:
                raise ValueError(f"invalid expectation {line!r}")
            key, value = key.strip(), value.strip()
        items[key].append(value)
    return items


def interprets(meta, args):
    if meta.get("command", ["run"]) != ["run"] or "toolchain" in meta:
        return False
    if any(a.partition("=")[0] in NATIVE for a in args):
        return False
    if any(k.startswith(("TINFOLD_TARGET=", "TINFOLD_CC=")) for k in meta["env"]):
        return False
    silent = not any(meta["stdout"] + meta["stdout_any"] + meta["stdout_hex"])
    errors = meta["stderr"] + meta["stderr_contains"] + meta["interpret_stderr_contains"]
    errors += [bytes.fromhex(h).decode(errors="replace") for h in meta["stderr_hex"]]
    rejected = any(s.startswith(("error[E", "\033[1;31merror[E")) for s in errors)
    return not (silent and rejected and meta["exit"] in (["1"], ["2"]))


@dataclass(frozen=True)
class Case:
    inputs: frozenset
    peer: str
    interpret: bool
    requires: tuple
    uncertain: bool


class Tree:
    def __init__(self, files, blobs, *, metadata_only=False):
        self.files = files
        self.blobs = blobs
        self.populate(p for p in files if p.endswith((".expect", ".json"))
                      or files[p].startswith(b"120000") or p in ("evals/suites.txt", "evals/owners.tsv"))
        self.suites = {"bootstrap", "mainline"}
        for line in self.data("evals/suites.txt").decode().splitlines():
            if line.strip() and not line.startswith("#"):
                self.suites.add(checked(line.split(":")[0]))
        self.entries = [p for p in files if p.startswith("evals/") and p.endswith(".expect")
                        and p.split("/")[1] in self.suites and "/support/" not in p]
        if not metadata_only:
            self.populate(p for p in files if p.startswith("evals/") and p.endswith(".tin"))
        self.libs = {}

    def oid(self, path):
        return self.files[path].rsplit(b" ", 1)[1]

    def populate(self, paths):
        ids = {self.oid(p) for p in paths if p in self.files}
        self.blobs.update(read_blobs(ids - self.blobs.keys()))

    def data(self, path):
        if path not in self.files:
            return b""
        return self.blobs[self.oid(path)]

    def resolve(self, path, inputs):
        """Record the symlink and its target, including missing candidates."""
        if not self.links:
            inputs.add(path)
            return path
        seen = set()
        while True:
            link = next((p for p in self.links if path == p or path.startswith(p + "/")), None)
            if not link:
                inputs.add(path)
                return path
            if link in seen:
                raise ValueError(f"cyclic symlink {link}")
            seen.add(link)
            inputs.add(link)
            path = join(posix.dirname(link), self.data(link).decode() + path[len(link):])

    def libraries(self, manifest):
        if manifest not in self.libs:
            deps = json.loads(self.data(manifest) or b"{}").get("deps", {})
            self.libs[manifest] = {k: join(posix.dirname(manifest), v["path"])
                                   for k, v in deps.items() if isinstance(v, dict) and "path" in v}
        return self.libs[manifest]

    def sources(self):
        self.links = {p for p, m in self.files.items() if m.startswith(b"120000")}
        entries = []
        for path in self.entries:
            try:
                meta = fields(self.data(path))
                suite = "/".join(path.split("/")[:2])
                source = join(suite, meta["file"][0]) if meta["file"] else path[:-7] + ".tin"
                inputs = {path}
                for watch in meta["watch"]:
                    if checked(watch) not in self.files:
                        raise ValueError(f"missing watch {watch}")
                    self.resolve(watch, inputs)
                entries.append((path, suite, meta, inputs, self.resolve(source, inputs)))
            except ValueError as e:
                raise ValueError(f"{path}: {e}") from e
        return entries

    def cases(self, reports=None, entries=None):
        if entries is None:
            entries = self.sources()
        parsed = {}
        self.feature_cases = set()
        if reports is None:
            self.populate(src for *_, src in entries)
        for path, suite, meta, inputs, src in entries:
            args = " ".join(meta["args"]).split()
            report = reports.get(path) if reports is not None else None
            if report is None:
                if b"@has_feature" in self.data(src):
                    self.feature_cases.add(path)
                if src not in parsed:
                    parsed[src] = SCAN(self.data(src).decode(errors="replace"), explicit_only=True)
                imports, _, ok = parsed[src]
            else:
                bindings, _queries = report
                imports = list(bindings)
                # The runner overlays a private copy of std. Map its paths back
                # to the fixture files before adding any base std destination.
                inputs.update(p for spec, p in bindings.items() if p and not (
                    meta.get("toolchain") and spec.startswith("std:")))
                ok = True
            try:
                self.bind(suite, src, args, meta, imports, inputs)
            except (ValueError, AttributeError, KeyError, TypeError):
                # Malformed flags and manifests can be intentional negative cases.
                ok = False
            peer = join(suite, meta["same_as"][0]).removesuffix(".tin") + ".expect" if meta["same_as"] else ""
            yield path, Case(frozenset(inputs), peer, interprets(meta, args), tuple(meta["requires"]), not ok and not (meta["watch"] and meta["exit"] in (["1"], ["2"])))

    def bind(self, suite, src, args, meta, imports, inputs):
        def values(flag):
            return [args[i + 1] for i, a in enumerate(args[:-1]) if a == flag] + [
                a[len(flag)+1:] for a in args if a.startswith(flag + "=")]

        roots = [posix.dirname(src) if meta["source_root"] else suite]
        roots += [join(suite, p) for p in values("--source-root") + values("--import-root")]
        libs = {}
        if "--no-manifest" not in args:
            manifest = join(suite, values("--manifest")[0]) if values("--manifest") else "tinfold.json"
            if manifest != "tinfold.json":
                inputs.add(manifest)
            libs.update(self.libraries(manifest))
        for val in values("--lib"):
            key, _, location = val.partition("=")
            libs[key] = join(suite, location)
        homes = values("--home") or [e[13:] for e in meta["env"] if e.startswith("TINFOLD_HOME=")]
        libs["std"] = join(suite, homes[0] + "/std") if homes else "std"
        named = {}
        for val in values("--module"):
            name, _, location = val.partition("=")
            named[name] = self.resolve(join(suite, location), inputs)
        for spec in imports:
            name, sep, rel = spec.partition(":")
            if not sep and spec in named:
                continue
            if sep and name not in libs:
                continue
            leaf = (rel if sep else spec).removesuffix(".tin") + ".tin"
            if name == "std" and sep and meta.get("toolchain") and meta["toolchain"][0]:
                overlay = join(suite, meta["toolchain"][0] + "/std/" + leaf)
                if overlay in self.files:
                    self.resolve(overlay, inputs)
                    continue
            for root in ([libs[name]] if sep else roots):
                candidate = self.resolve(join(root, leaf), inputs)
                if candidate in self.files:
                    break
