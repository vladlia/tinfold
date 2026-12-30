"""Release builds for the local benchmark programs."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = ROOT / "build/plb"
LANGS = ("tinfold", "rust", "zig")
GROUPS = {
    "bench": ("helloworld", "nsieve", "spectral-norm", "fannkuch-redux", "coro-prime-sieve"),
    "numeric": ("mandelbrot", "nbody"),
    "trees": ("binarytrees", "merkletrees", "lru"),
    "digits": ("edigits", "pidigits"),
    "dna": ("fasta", "knucleotide"),
    "regex": ("regex-redux",),
    "jsonbench": ("json-serde",),
    "httpbench": ("http-server",),
    "curve": ("secp256k1",),
}
PROGRAM = {case: group for group, cases in GROUPS.items() for case in cases}
CARGO = {"curve": "curve-rust", "jsonbench": "json-rust"}


def compiler():
    if "TINFOLD" in os.environ:
        return os.environ["TINFOLD"]
    roots = [ROOT]
    if (ROOT / ".git").is_file():
        common = subprocess.check_output(
            ["git", "rev-parse", "--git-common-dir"], cwd=ROOT, text=True
        ).strip()
        roots.append((ROOT / common).resolve().parent)
    for root in roots:
        for path in ("stage1/tinfold", "release3/tinfold", "tinfold"):
            candidate = root / "build" / path
            if candidate.is_file():
                return str(candidate)
    return "tinfold"


def toolchain(lang):
    name = compiler() if lang == "tinfold" else {"rust": "rustc", "zig": "zig"}[lang]
    exe = shutil.which(name)
    if not exe:
        raise SystemExit(f"Missing {name}. See benchmarks/plb/README.md.")
    exe = os.path.abspath(exe)
    if lang == "tinfold":
        version = "sha256:" + hashlib.sha256(Path(exe).read_bytes()).hexdigest()
    else:
        flag = "version" if lang == "zig" else "-V"
        version = subprocess.check_output([exe, flag], text=True).strip()
    return exe, version


def binary(group, lang):
    if lang == "rust" and group in CARGO:
        return OUT / "cargo/release" / group
    return OUT / f"{group}-{lang}"


def command(group, lang, exe):
    dest = str(binary(group, lang))
    if lang == "tinfold":
        return [exe, "build", f"--home={ROOT}", "--release", "-o", dest, group + ".tin"]
    if lang == "zig":
        return [exe, "build-exe", "-OReleaseFast", "-femit-bin=" + dest, group + ".zig"]
    if group in CARGO:
        return ["cargo", "build", "--release", "--locked", "--manifest-path",
                CARGO[group] + "/Cargo.toml", "--target-dir", str(OUT / "cargo")]
    return [exe, "-O", "-o", dest, group + ".rs"]


def build(lang, groups):
    exe, version = toolchain(lang)
    print(f"Building {lang} with {exe} ({version})", flush=True)
    env = os.environ.copy()
    env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(OUT / "zig-cache"))
    programs = {}
    for group in groups:
        cmd = command(group, lang, exe)
        subprocess.run(cmd, cwd=HERE, env=env, check=True)
        programs[group] = dict(command=cmd, binary_bytes=binary(group, lang).stat().st_size)
    return dict(version=version, programs=programs)
