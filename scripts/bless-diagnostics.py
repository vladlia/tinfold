#!/usr/bin/env python3
"""Rewrite the expected stderr of evals/mainline cases from the Tinfold compiler.

    scripts/bless-diagnostics.py CASE_PREFIX...

For each matching case, the .expect keeps its other lines and gets the
compiler's stderr as a `stderr <<EOF` text block. Output that is not
newline-terminated UTF-8 text, or that contains escape bytes (color), is
written as `stderr_hex` instead. Review the diff before committing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SUITE = os.path.join(REPO, "evals", "mainline")
COMPILER = os.path.join(REPO, "build", "stage2", "tinfold")


def parse(lines):
    """Split an .expect into kept lines and invocation settings."""
    kept, settings = [], {}
    delimiter = None
    drop_block = False
    for line in lines:
        if delimiter is not None:
            if not drop_block:
                kept.append(line)
            if line == delimiter:
                delimiter = None
            continue
        stripped = line.strip()
        if "<<" in stripped:
            stream, marker = [part.strip() for part in stripped.split("<<", 1)]
            if stream in ("stdout", "stderr"):
                delimiter, drop_block = marker, stream == "stderr"
                if not drop_block:
                    kept.append(line)
                continue
        key, _, value = stripped.partition("=")
        key, value = key.strip(), value.strip()
        if key in ("stderr_hex", "stderr_contains", "stderr_file"):
            continue
        if key in ("command", "args", "file", "toolchain", "source_root", "scratch", "exit", "signal"):
            settings[key] = value
        if key == "env":
            settings.setdefault("env", []).append(value)
        kept.append(line)
    return kept, settings


def run(case, settings):
    env = dict(os.environ, NO_COLOR="1")
    for pair in settings.get("env", []):
        name, value = pair.split("=", 1)
        env[name] = value
    flags = settings.get("args", "").split()
    if (settings.get("command") != "fmt" and os.path.dirname(case)
            and settings.get("source_root") != "entry" and "--source-root" not in flags):
        flags[:0] = ["--source-root", SUITE if settings.get("scratch") else "."]
    argv = [COMPILER, settings.get("command", "run"), *flags,
            settings.get("file", case + ".tin")]
    with tempfile.TemporaryDirectory() as temp:
        if "toolchain" in settings:
            argv[0] = shutil.copy2(COMPILER, os.path.join(temp, "tinfold"))
            if overlay := settings["toolchain"]:
                for tree in ("std", "runtime"):
                    shutil.copytree(os.path.join(REPO, tree), os.path.join(temp, tree))
                shutil.copytree(os.path.join(SUITE, overlay), temp, dirs_exist_ok=True)
        cwd = SUITE
        scratch = settings.get("scratch")
        if scratch:
            cwd = os.path.join(temp, "scratch")
            os.mkdir(cwd)
            source = os.path.join(SUITE, argv[-1])
            if scratch == "readonly":
                argv[-1] = os.path.basename(source)
                shutil.copy2(source, os.path.join(cwd, argv[-1]))
                os.chmod(cwd, 0o555)
            else:
                argv[-1] = source
        try:
            done = subprocess.run(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        finally:
            if scratch == "readonly":
                os.chmod(cwd, 0o700)
        expected = int(settings["exit"]) if "exit" in settings else -int(settings["signal"])
        if done.returncode != expected:
            raise SystemExit(f"{case}: expected status {expected}, got {done.returncode}")
        return done.stderr


def stderr_lines(stderr):
    try:
        text = stderr.decode("utf-8")
    except UnicodeDecodeError:
        text = None
    if text and text.endswith("\n") and "\x1b" not in text and "\nEOF\n" not in "\n" + text:
        return ["stderr <<EOF"] + text[:-1].split("\n") + ["EOF"]
    return ["stderr_hex=" + " ".join(f"{b:02x}" for b in stderr)]


def bless(case):
    path = os.path.join(SUITE, case + ".expect")
    with open(path) as f:
        kept, settings = parse(f.read().split("\n"))
    while kept and kept[-1] == "":
        kept.pop()
    stderr = run(case, settings)
    lines = kept + (stderr_lines(stderr) if stderr else [])
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    prefixes = sys.argv[1:] or ["diag_"]
    subprocess.run([os.path.join(REPO, "scripts", "compiler-evals.sh"),
                    "--suite", "bootstrap", "--case", "syntax/empty.tin"],
                   check=True, stdout=subprocess.DEVNULL)
    cases = []
    for directory, children, files in os.walk(SUITE):
        children[:] = [name for name in children if name != "support"]
        for name in files:
            relative = os.path.relpath(os.path.join(directory, name), SUITE)
            if name.endswith(".expect") and any(
                name.startswith(p) or relative.startswith(p) for p in prefixes
            ):
                cases.append(relative[:-len(".expect")])
    for case in sorted(cases):
        bless(case)


if __name__ == "__main__":
    main()
