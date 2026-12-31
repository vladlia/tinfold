"""Time framed requests separately from worker startup."""
from contextlib import contextmanager
import os
import re
import shutil
import struct
import subprocess
import tempfile
import time


@contextmanager
def worker(compiler, flags, env, cwd):
    with tempfile.TemporaryFile() as log, subprocess.Popen(
            [compiler, "batch-check", "--verbose", *flags], cwd=cwd, env=env,
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log) as proc:
        try:
            if proc.stdout.read(2) != b"OK":
                log.seek(0)
                raise RuntimeError(log.read())

            def request(source):
                path = os.fsencode(source)
                pos = log.tell()
                start = time.perf_counter_ns()
                proc.stdin.write(struct.pack("<I", len(path)) + path)
                proc.stdin.flush()
                code, size = struct.unpack("<BI", proc.stdout.read(5))
                diagnostics = proc.stdout.read(size)
                wall = (time.perf_counter_ns() - start) / 1e6
                log.seek(pos)
                return code, diagnostics, wall, log.read()

            yield request
        finally:
            proc.stdin.close()
            proc.wait(timeout=10)
        if proc.returncode:
            raise RuntimeError(proc.returncode)


def samples(module, work, name, command, source, opts):
    cache = work / "cache"
    original = source.read_bytes()
    cache.mkdir()
    try:
        start = time.perf_counter_ns()
        with worker(module.CC, command[3:-1], module.environment(cache, opts.jobs), module.ROOT) as request:
            startup = (time.perf_counter_ns() - start) / 1e6
            for state in ("cold", "warm", "edit"):
                if state == "edit":
                    source.write_bytes(original + b"\n// one edit\n")
                code, diagnostics, wall, log = request(source)
                if code or diagnostics:
                    raise RuntimeError((name, code, diagnostics, log))
                row = dict(wall_ms=wall, startup_ms=startup if state == "cold" else "")
                for ms, phase in re.findall(rb"^tinfold: (\d+) ms (parsed|checked|check cache hit)", log, re.M):
                    row[phase.decode().replace(" ", "_") + "_ms"] = int(ms)
                row["preparse"] = b"check cache hit (pre-parse)" in log
                yield state, row
    finally:
        source.write_bytes(original)
        shutil.rmtree(cache)
