"""Build entry-only reports with the freshly verified compiler, in disposable scratch."""
from collections import defaultdict
import os
from pathlib import Path
import struct
import subprocess
import time

from direct_inputs import Tree, checked, fields

# Only options affecting the module namespace belong in a batch.
VALUES = {"--source-root", "--import-root", "--manifest", "--lib", "--module", "--imports", "--home"}
SWITCHES = {"--no-manifest", "--no-overrides"}


def options(meta):
    words = iter(" ".join(meta["args"]).split())
    flags = []
    for word in words:
        name, sep, _ = word.partition("=")
        if name in VALUES:
            flags.append(word)
            if not sep:
                flags.append(next(words, ""))
        elif word in SWITCHES:
            flags.append(word)
    if not meta["source_root"] and not any(f.partition("=")[0] == "--source-root" for f in flags):
        flags.extend(["--source-root", "."])
    home = next((v[13:] for v in meta["env"] if v.startswith("TINFOLD_HOME=")), str(Path.cwd()))
    return home, tuple(flags)


def decode(payload):
    parts = iter(payload.decode().split("\0"))
    if next(parts) != "TFD1":
        raise ValueError("unsupported compiler dependency protocol")
    bindings, queries = {}, {}
    for tag in parts:
        if not tag:
            break
        name = next(parts)
        if tag == "I":
            dest = next(parts)
            bindings[name] = checked(str(Path(dest).relative_to(Path.cwd()))) if dest else ""
        elif tag in ("0", "1"):
            queries[name] = tag == "1"
        else:
            raise ValueError("bad dependency record")
    return bindings, queries


def batch(compiler, suite, home, flags, sources):
    frames = bytearray()
    for src in sources:
        body = b"\0deps\0" + os.path.relpath(src, suite).encode()
        frames.extend(struct.pack("<I", len(body)))
        frames.extend(body)
    env = dict(os.environ, TINFOLD_HOME=home, TINFOLD_CACHE_MODE="off")
    result = subprocess.run([compiler, "batch-check", "--cache-mode=off", *flags], cwd=suite, env=env,
                            input=frames, capture_output=True, timeout=120)
    if result.returncode or not result.stdout.startswith(b"OK"):
        if result.returncode == 2 and flags != ("--source-root", "."):
            return dict.fromkeys(sources)  # Invalid command-line fixtures.
        raise ValueError(f"dependency worker failed for {suite} {flags}: {result.stderr[:300]}")
    data, pos = result.stdout, 2
    reports = {}
    for src in sources:
        status, size = struct.unpack_from("<BI", data, pos)
        pos += 5
        if pos + size > len(data) or status not in (0, 1, 2):
            raise ValueError(f"bad dependency frame for {src}")
        reports[src] = None if status else decode(data[pos:pos+size])
        pos += size
    if pos != len(data):
        raise ValueError("extra dependency frames")
    return reports


class Checkout(Tree):
    """Reuse expectation and candidate-path handling without Git inside Docker."""
    def __init__(self, keys, files):
        self.entries = keys
        self.files = files
        self.libs = {}

    def data(self, path):
        if path not in self.files:
            return b""
        if self.files[path].startswith(b"120000"):
            return os.readlink(path).encode()
        return Path(path).read_bytes()


def collect(compiler, keys, files):
    start = time.monotonic()
    source = Checkout(keys, files)
    groups = defaultdict(lambda: defaultdict(list))
    inputs = source.sources()
    for key, suite, meta, _, src in inputs:
        groups[suite, *options(meta)][src].append(key)
    reports = {}
    for (suite, home, flags), entries in groups.items():
        for src, report in batch(str(Path(compiler).resolve()), suite, home, flags, entries).items():
            for key in entries[src]:
                reports[key] = report
    rows = {}
    for key, case in source.cases(reports, inputs):
        # Negative syntax/manifest fixtures may fail before the compiler can report.
        if reports[key] is None and fields(source.data(key))["exit"] == ["0"]:
            raise ValueError(f"missing compiler report for positive fixture {key}")
        features = reports[key][1] if reports[key] is not None else {}
        rows[key] = [sorted(case.inputs - {key}), case.peer, case.interpret, case.requires,
                     case.uncertain, features, reports[key] is None]
    print(f"dependencies: {len(rows)} cases, {sum(v[-1] for v in rows.values())} fallback, "
          f"{time.monotonic()-start:.3f}s", flush=True)
    return rows
