"""Prepare and verify all shared input files outside timed runs."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
from urllib.request import urlopen

from builds import OUT, binary
from cases import CASES

JSON_URL = ("https://raw.githubusercontent.com/hanabi1224/Programming-Language-Benchmarks/"
            "ad18b203dd1769724f4eea94fc3ac1e99f6593e0/bench/algorithm/json-serde/")
JSON_HASHES = {
    "sample": "cfa2f1ebf02ef9e09f7a4a78c701664a955de49cbe1b60b9a2ff74aa9881a7a8",
    "canada": "f83b3b354030d5dd58740c68ac4fecef64cb730a0d12a90362a7f23077f50d78",
}


def digest(file):
    h = hashlib.sha256()
    for chunk in iter(lambda: file.read(262144), b""):
        h.update(chunk)
    return h.hexdigest()


def fixture(filename, expected, produce):
    path = OUT / "fixtures" / filename
    if path.is_file():
        with path.open("rb") as file:
            if digest(file) == expected:
                return str(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        new = Path(tmp) / filename
        with new.open("w+b") as file:
            produce(file)
            file.seek(0)
            if digest(file) != expected:
                raise SystemExit(f"Fixture failed SHA-256 verification: {filename}")
        new.replace(path)
    return str(path)


def arguments(case, size, lang):
    if case in ("knucleotide", "regex-redux"):
        def generate(file):
            subprocess.run([binary("dna", lang), "fasta", str(size)], stdout=file, check=True)

        expected = CASES["fasta"][size].removeprefix("sha256:")
        return [fixture(f"{size}.fasta", expected, generate)]
    if case == "json-serde":
        name, count = size.split()
        filename = name + ".json"

        def download(file):
            with urlopen(JSON_URL + filename, timeout=60) as data:
                shutil.copyfileobj(data, file)

        return [fixture(filename, JSON_HASHES[name], download), count]
    return str(size).split()
