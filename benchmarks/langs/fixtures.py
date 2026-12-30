#!/usr/bin/env python3
"""Generate deterministic shared benchmark fixtures for benchmarks/langs."""

import gzip
import hashlib
import json
import os
import struct
import subprocess
import tempfile
from pathlib import Path


def xorshift64(x: int) -> int:
    x &= 0xFFFFFFFFFFFFFFFF
    x ^= (x << 13) & 0xFFFFFFFFFFFFFFFF
    x ^= (x >> 7) & 0xFFFFFFFFFFFFFFFF
    x ^= (x << 17) & 0xFFFFFFFFFFFFFFFF
    return x


def write_api_json(path: Path) -> None:
    items = []
    state = 0x123456789ABCDEF0
    tags_pool = ["alpha", "beta", "gamma", "delta", "perf", "core", "net", "io"]
    for i in range(1800):
        state = xorshift64(state)
        n_tags = 1 + (state % 4)
        tags = [tags_pool[(state >> (k * 3)) & 7] for k in range(n_tags)]
        score = round(((state % 100000) / 100.0) - 500.0, 2)
        items.append({
            "id": i + 1,
            "name": f"record_{i:05d}_{state & 0xffff:04x}",
            "active": (state & 1) == 0,
            "score": score,
            "tags": tags,
        })
    doc = {"version": 2, "count": len(items), "items": items}
    data = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    path.write_bytes(data)


def write_floats_json(path: Path) -> None:
    rows = []
    state = 0xCAFEBABE12345678
    for _ in range(4500):
        vals = []
        for _k in range(4):
            state = xorshift64(state)
            sign = -1.0 if (state & 1) else 1.0
            mant = ((state >> 1) % 1_000_000_000) / 1_000_000.0
            vals.append(round(sign * mant, 6))
        rows.append({"x": vals[0], "y": vals[1], "z": vals[2], "w": vals[3]})
    data = json.dumps(rows, separators=(",", ":")).encode("utf-8")
    path.write_bytes(data)


def write_strings_json(path: Path) -> None:
    arr = []
    state = 0xDEADBEEF87654321
    words = [
        "tinfold", "compiler", "benchmark", "latency", "throughput",
        "escaped\"quote", "line\\nbreak", "tab\\there", "unicode_café_日本語",
        "path/to/resource/item", "header:value;param=1",
    ]
    for i in range(6000):
        state = xorshift64(state)
        w1 = words[state % len(words)]
        w2 = words[(state >> 8) % len(words)]
        w3 = words[(state >> 16) % len(words)]
        arr.append(f"{w1}-{i}-{w2}-{w3}")
    data = json.dumps(arr, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    path.write_bytes(data)


def write_text_4m(path: Path) -> None:
    # Deterministic ~4 MiB valid UTF-8 text with ASCII + 2/3/4-byte UTF-8 and known needle.
    needle = b"TINFOLD_MARK"
    chunks = [
        "The quick brown fox jumps over the lazy dog 0123456789. ".encode("utf-8"),
        "Café naïve résumé — naïve über schön. ".encode("utf-8"),
        "日本語テキストの検証と検索ベンチマーク。 ".encode("utf-8"),
        "Systems programming in Tinfold, C, Rust, Zig, and Odin 🚀⚡. ".encode("utf-8"),
    ]
    out = bytearray()
    target = 4 * 1024 * 1024
    i = 0
    while len(out) < target:
        out.extend(chunks[i & 3])
        if (i % 97) == 50:
            out.extend(needle)
            out.extend(b" ")
        i += 1
    # Trim cleanly at an ASCII boundary so UTF-8 stays valid
    while len(out) > target and (out[-1] & 0xC0) == 0x80:
        out.pop()
    if len(out) > target:
        out = out[:target]
        while out and (out[-1] & 0x80) != 0:
            out.pop()
    path.write_bytes(bytes(out))


def write_floats_200k(path: Path) -> None:
    state = 0x9E3779B97F4A7C15
    lines = []
    for i in range(200_000):
        state = xorshift64(state)
        sign = "-" if (state & 1) else ""
        kind = (state >> 1) & 3
        a = (state >> 3) % 100000
        b = (state >> 20) % 1000000
        if kind == 0:
            lines.append(f"{sign}{a}.{b:06d}")
        elif kind == 1:
            exp = ((state >> 40) % 60) - 30
            lines.append(f"{sign}{a % 9 + 1}.{b:06d}e{exp:+d}")
        elif kind == 2:
            lines.append(f"{sign}0.{b:06d}")
        else:
            lines.append(f"{sign}{a}")
    path.write_bytes(("\n".join(lines) + "\n").encode("ascii"))


def write_urls_500k(path: Path) -> None:
    hosts = [
        "example.com", "api.tinfold.dev", "cdn-01.service.internal",
        "metrics.us-west-2.cloud.org", "localhost", "static.assets.io",
    ]
    paths = [
        "/", "/healthz", "/v1/items/42", "/api/v2/users/profile",
        "/search?q=tinfold&lang=en&page=3",
        "/docs/guide/intro.html#section-2",
        "/v1/events?from=1700000000&to=1700003600&limit=100#top",
    ]
    ports = ["", ":80", ":443", ":8080", ":8443", ":3000"]
    state = 0x55AA55AA11223344
    lines = []
    for i in range(500_000):
        state = xorshift64(state)
        scheme = "https" if (state & 1) else "http"
        host = hosts[(state >> 1) % len(hosts)]
        port = ports[(state >> 5) % len(ports)]
        p = paths[(state >> 9) % len(paths)]
        lines.append(f"{scheme}://{host}{port}{p}")
    path.write_bytes(("\n".join(lines) + "\n").encode("ascii"))


def der_ecdsa_to_raw64(der: bytes) -> bytes:
    # SEQUENCE { INTEGER r, INTEGER s }
    assert der[0] == 0x30
    idx = 2 if der[1] < 0x80 else 2 + (der[1] & 0x7F)
    assert der[idx] == 0x02
    r_len = der[idx + 1]
    r_bytes = der[idx + 2 : idx + 2 + r_len]
    idx += 2 + r_len
    assert der[idx] == 0x02
    s_len = der[idx + 1]
    s_bytes = der[idx + 2 : idx + 2 + s_len]
    r = int.from_bytes(r_bytes, "big").to_bytes(32, "big")
    s = int.from_bytes(s_bytes, "big").to_bytes(32, "big")
    return r + s


PINNED_CRYPTO_BIN = Path(__file__).resolve().parent / "data" / "crypto_vectors.bin"
PINNED_CRYPTO_SHA256 = "b3abf7efa684e038eb93a2dfb443c96cc75c4236df6a32cc4ccbed571b2ac524"


def write_crypto_vectors(path: Path) -> None:
    """Copy the checked-in public-only ECDSA/RSA verification fixture and verify its SHA-256."""
    if not PINNED_CRYPTO_BIN.exists():
        raise FileNotFoundError(f"Missing pinned crypto fixture: {PINNED_CRYPTO_BIN}")
    data = PINNED_CRYPTO_BIN.read_bytes()
    got = hashlib.sha256(data).hexdigest()
    if got != PINNED_CRYPTO_SHA256:
        raise RuntimeError(
            f"Pinned crypto fixture SHA-256 mismatch: expected {PINNED_CRYPTO_SHA256}, got {got}"
        )
    path.write_bytes(data)


def write_text_4m_gz(path: Path) -> None:
    raw = (path.parent / "text_4m.txt").read_bytes()
    path.write_bytes(gzip.compress(raw, compresslevel=6, mtime=0))


def ensure_fixtures(out_dir: Path) -> dict[str, dict]:
    out_dir.mkdir(parents=True, exist_ok=True)
    gens = [
        ("api.json", write_api_json),
        ("floats.json", write_floats_json),
        ("strings.json", write_strings_json),
        ("text_4m.txt", write_text_4m),
        ("text_4m.txt.gz", write_text_4m_gz),
        ("floats_200k.txt", write_floats_200k),
        ("urls_500k.txt", write_urls_500k),
        ("crypto_vectors.bin", write_crypto_vectors),
    ]
    manifest = {}
    for name, fn in gens:
        p = out_dir / name
        if not p.exists():
            fn(p)
        data = p.read_bytes()
        manifest[name] = {
            "bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        }
    return manifest


if __name__ == "__main__":
    import sys
    out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("build/benchmarks/langs/fixtures")
    m = ensure_fixtures(out)
    for k, v in m.items():
        print(f"{k:<20} {v['bytes']:>10} bytes  sha256={v['sha256'][:16]}...")
