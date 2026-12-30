#!/usr/bin/env python3
"""Strictly sequential cross-language benchmark runner (Tinfold vs C, Rust, Zig, Odin).

Supports macOS (arm64/x86_64) and Linux (x86_64/arm64).
"""

import argparse
import json
import os
import platform
import re
import resource
import selectors
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LANGS_DIR = Path(__file__).resolve().parent
BUILD_DIR = ROOT / "build" / "benchmarks" / "langs"
FIXTURES_DIR = BUILD_DIR / "fixtures"
IS_LINUX = platform.system() == "Linux"

sys.path.insert(0, str(LANGS_DIR))
import fixtures as fixmod  # noqa: E402

CPU_LANGS = ["tinfold", "c", "rust", "zig", "odin"]
CPU_BINS = {
    "tinfold": BUILD_DIR / "bench_tin",
    "c": BUILD_DIR / "bench_c",
    "rust": BUILD_DIR / "bench_rs",
    "zig": BUILD_DIR / "bench_zig",
    "odin": BUILD_DIR / "bench_odin",
}

HTTP_BINS = {
    "tinfold": BUILD_DIR / "http_srv_tin",
    "c": BUILD_DIR / "http_srv_c",
    "rust": BUILD_DIR / "http_srv_rs",
    "zig": BUILD_DIR / "http_srv_zig",
    "odin": BUILD_DIR / "http_srv_odin",
}
LOAD_BIN = BUILD_DIR / "http_load"

CPU_BENCHMARKS = [
    ("cat1_json", "json_dom", "JSON DOM parse + walk (api.json)"),
    ("cat1_json", "json_typed", "JSON typed decode + re-encode (api.json)"),
    ("cat1_json", "json_floats", "JSON typed float array decode (floats.json)"),
    ("cat1_json", "json_strings", "JSON typed string array decode (strings.json)"),
    ("cat1_sort", "sort_random", "Unstable sort 4M random u64"),
    ("cat1_sort", "sort_nearly", "Unstable sort 4M nearly-sorted u64"),
    ("cat1_sort", "sort_few", "Unstable sort 4M few-unique u64"),
    ("cat1_map", "map_u64", "HashMap 2M inserts + 2M lookups (u64)"),
    ("cat1_map", "map_str", "HashMap 200K inserts + 200K lookups (24B str)"),
    ("cat1_str", "str_search", "Substring search in 4 MiB text"),
    ("cat1_str", "utf8_validate", "UTF-8 validation of 4 MiB mixed text"),
    ("cat1_str", "float_parse", "Decimal float parse (200K f64)"),
    ("cat1_str", "fmt_ints", "Format 500K u64 integers to buffer"),
    ("cat1_alloc", "arena_graph", "Arena alloc + traverse + reset (200K nodes)"),
    ("cat1_alloc", "bitset_sieve", "Packed bitset Sieve of Eratosthenes (50M)"),
    ("cat1_gzip", "gzip_decompress", "Gzip decompress (4 MiB text_4m.txt.gz)"),
    ("cat2_sha", "crc32_bulk", "IEEE CRC-32 bulk hash (64 MiB)"),
    ("cat2_sha", "sha256_bulk", "SHA-256 bulk hash (64 MiB)"),
    ("cat2_sha", "sha256_small", "SHA-256 small messages (200K × 64 B)"),
    ("cat2_sha", "sha512_bulk", "SHA-512 bulk hash (64 MiB)"),
    ("cat2_sig", "ecdsa_p256", "ECDSA P-256 DER verify (1,000×)"),
    ("cat2_sig", "rsa2048", "RSA-2048 PKCS#1 v1.5 verify (2,000×)"),
    ("cat3_net", "url_parse", "URL parse (500K HTTP/HTTPS URLs)"),
]

SKIP_PAIRS = {
    ("zig", "rsa2048"),
}

RESULT_RE = re.compile(
    r"^RESULT bench=(\S+) elapsed_ns=(\d+) iters=(\d+) work_units=(\d+) unit=(\S+) checksum=(\S+)$"
)
FOOTPRINT_RE = re.compile(r"^\s*(\d+)\s+peak memory footprint", re.MULTILINE)
MAXRSS_RE = re.compile(r"^\s*(\d+)\s+maximum resident set size", re.MULTILINE)
NEEDED_RE = re.compile(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]")

LINUX_SYS_LIB_PREFIXES = (
    "libc.so",
    "libm.so",
    "libpthread.so",
    "libdl.so",
    "librt.so",
    "ld-linux",
    "libgcc_s.so",
    "linux-vdso.so",
)


def read_text_if_exists(path: str) -> str:
    try:
        return Path(path).read_text(errors="replace").strip()
    except OSError:
        return ""


def detect_host_summary() -> str:
    arch = platform.machine()
    sys_name = platform.system()
    if sys_name == "Darwin":
        try:
            cpu = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
            cores = subprocess.check_output(["sysctl", "-n", "hw.ncpu"], text=True).strip()
            mem_b = int(subprocess.check_output(["sysctl", "-n", "hw.memsize"], text=True).strip())
            return f"{cpu} ({arch}, {cores} cores, {mem_b // (1024**3)} GiB RAM, macOS)"
        except Exception:
            pass
    if sys_name == "Linux":
        cpu = arch
        cpuinfo = read_text_if_exists("/proc/cpuinfo")
        for line in cpuinfo.splitlines():
            if line.startswith("model name"):
                cpu = line.split(":", 1)[1].strip()
                break
        cores = os.cpu_count() or 0
        mem_gib = 0
        meminfo = read_text_if_exists("/proc/meminfo")
        for line in meminfo.splitlines():
            if line.startswith("MemTotal:"):
                kib = int(line.split()[1])
                mem_gib = round(kib / (1024 * 1024))
                break
        os_name = f"Linux {platform.release()}"
        os_rel = read_text_if_exists("/etc/os-release")
        for line in os_rel.splitlines():
            if line.startswith("PRETTY_NAME="):
                os_name = line.split("=", 1)[1].strip().strip('"')
                break
        return f"{cpu} ({arch}, {cores} vCPUs, {mem_gib} GiB RAM, {os_name})"
    return f"{sys_name} ({arch}, {os.cpu_count() or '?'} cores)"


def collect_host_profile() -> dict:
    prof: dict = {
        "summary": detect_host_summary(),
        "system": platform.system(),
        "machine": platform.machine(),
        "release": platform.release(),
        "cpu_count": os.cpu_count(),
        "page_size_bytes": os.sysconf("SC_PAGE_SIZE") if hasattr(os, "sysconf") else None,
        "nofile_limit": list(resource.getrlimit(resource.RLIMIT_NOFILE)),
    }
    if IS_LINUX:
        try:
            prof["cpu_affinity"] = sorted(os.sched_getaffinity(0))
        except Exception:
            prof["cpu_affinity"] = None
        cpuinfo = read_text_if_exists("/proc/cpuinfo")
        flags = ""
        for line in cpuinfo.splitlines():
            if line.startswith("flags"):
                flags = line.split(":", 1)[1].strip()
                break
        flag_set = set(flags.split())
        prof["cpu_flags_subset"] = sorted(
            f for f in ("sse4_2", "avx", "avx2", "avx512f", "aes", "pclmulqdq", "sha_ni", "bmi2", "adx")
            if f in flag_set
        )
        prof["cgroup_cpu_max"] = read_text_if_exists("/sys/fs/cgroup/cpu.max")
        prof["cgroup_memory_max"] = read_text_if_exists("/sys/fs/cgroup/memory.max")
        prof["smaps_rollup_available"] = Path("/proc/self/smaps_rollup").exists()
        # Memory calibration check: allocate and touch 16 MiB in a child process and verify MaxRSS.
        cal_code = "b = bytearray(16 * 1024 * 1024)\nfor i in range(0, len(b), 4096): b[i] = 1\n"
        with tempfile.NamedTemporaryFile(prefix="tf_cal_", delete=False) as tf:
            tpath = tf.name
        try:
            env = os.environ.copy()
            env["LC_ALL"] = "C"
            subprocess.run(
                ["/usr/bin/time", "-f", "%M", "-o", tpath, sys.executable, "-c", cal_code],
                check=True,
                capture_output=True,
                env=env,
                timeout=30,
            )
            kib = int(Path(tpath).read_text().strip().splitlines()[-1])
            prof["memory_calibration_16m_maxrss_bytes"] = kib * 1024
        except Exception as exc:
            prof["memory_calibration_error"] = str(exc)
        finally:
            try:
                os.unlink(tpath)
            except OSError:
                pass
    build_info_path = BUILD_DIR / "build-info.json"
    if build_info_path.exists():
        try:
            prof["build_info"] = json.loads(build_info_path.read_text())
        except Exception:
            pass
    return prof


def find_tinfold() -> Path:
    env_bin = os.environ.get("TINFOLD")
    if env_bin:
        return Path(env_bin)
    local = ROOT / "build" / "tinfold"
    if local.exists():
        return local
    raise FileNotFoundError(
        f"Tinfold compiler not found at {local}. Build it first or set TINFOLD=/path/to/tinfold."
    )


def brew_prefix(pkg: str) -> Path:
    p = Path(f"/opt/homebrew/opt/{pkg}")
    if p.exists():
        return p
    out = subprocess.check_output(["brew", "--prefix", pkg], text=True).strip()
    return Path(out)


def build_c_cmd() -> list[str]:
    if IS_LINUX:
        cflags: list[str] = []
        libs: list[str] = []
        for pkg in ("yyjson", "libcrypto", "libcurl", "zlib"):
            res = subprocess.run(["pkg-config", "--cflags", pkg], capture_output=True, text=True)
            if res.returncode == 0:
                cflags.extend(res.stdout.split())
            res = subprocess.run(["pkg-config", "--libs", pkg], capture_output=True, text=True)
            if res.returncode == 0:
                libs.extend(res.stdout.split())
        if not any("yyjson" in x for x in libs):
            cflags.extend(["-I/usr/local/include"])
            libs.extend(["-L/usr/local/lib", "-lyyjson"])
        if not any("crypto" in x for x in libs):
            libs.append("-lcrypto")
        if not any("curl" in x for x in libs):
            libs.append("-lcurl")
        if not any(x == "-lz" for x in libs):
            libs.append("-lz")
        libs.append("-lm")
        return ["clang", "-O3", "-DNDEBUG", *cflags, str(LANGS_DIR / "c" / "bench.c"), *libs, "-o", str(CPU_BINS["c"])]

    yyjson = brew_prefix("yyjson")
    openssl = brew_prefix("openssl@3")
    return [
        "clang", "-O3", "-DNDEBUG",
        f"-I{yyjson}/include", f"-I{openssl}/include",
        f"-L{yyjson}/lib", f"-L{openssl}/lib",
        str(LANGS_DIR / "c" / "bench.c"),
        "-lyyjson", "-lcrypto", "-lcurl", "-lz",
        "-o", str(CPU_BINS["c"]),
    ]


def build_all(skip_http: bool) -> None:
    print("=== Sequential Build Phase ===", flush=True)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    tinfold = find_tinfold()
    zig_cpu = ["-mcpu=x86_64_v2"] if IS_LINUX and platform.machine() == "x86_64" else []

    steps = [
        ("tinfold/bench", [str(tinfold), "build", "--release", "-o", str(CPU_BINS["tinfold"]), str(LANGS_DIR / "tinfold" / "bench.tin")]),
        ("c/bench", build_c_cmd()),
        ("zig/bench", ["zig", "build-exe", "-OReleaseFast", *zig_cpu, f"-femit-bin={CPU_BINS['zig']}", str(LANGS_DIR / "zig" / "bench.zig")]),
        ("odin/bench", ["odin", "build", str(LANGS_DIR / "odin" / "bench"), "-o:speed", f"-out:{CPU_BINS['odin']}"]),
    ]
    if not skip_http:
        steps.extend([
            ("tinfold/http", [str(tinfold), "build", "--release", "-o", str(HTTP_BINS["tinfold"]), str(ROOT / "benchmarks" / "http" / "health.tin")]),
            ("c/http", ["clang", "-O3", "-DNDEBUG", "-pthread", str(ROOT / "benchmarks" / "http" / "reference.c"), "-o", str(HTTP_BINS["c"])]),
            ("zig/http", ["zig", "build-exe", "-OReleaseFast", *zig_cpu, f"-femit-bin={HTTP_BINS['zig']}", str(LANGS_DIR / "zig" / "http_srv.zig")]),
            ("odin/http", ["odin", "build", str(LANGS_DIR / "odin" / "http_srv"), "-o:speed", f"-out:{HTTP_BINS['odin']}"]),
            ("http_load", ["clang", "-O3", "-DNDEBUG", "-pthread", str(ROOT / "benchmarks" / "http" / "load.c"), "-o", str(LOAD_BIN)]),
        ])

    for label, cmd in steps:
        print(f"  building {label}...", flush=True)
        subprocess.check_call(cmd)

    # Rust (cargo build --locked --release)
    rust_dir = LANGS_DIR / "rust"
    cargo_cmd = ["cargo", "build", "--locked", "--release", "--bin", "bench"]
    if not skip_http:
        cargo_cmd.extend(["--bin", "http_srv"])
    print("  building rust...", flush=True)
    subprocess.check_call(cargo_cmd, cwd=rust_dir)
    shutil.copy2(rust_dir / "target" / "release" / "bench", CPU_BINS["rust"])
    if not skip_http:
        shutil.copy2(rust_dir / "target" / "release" / "http_srv", HTTP_BINS["rust"])
    print("All binaries built!\n", flush=True)


def run_cpu_once(lang: str, bench: str, bin_path: Path, bench_arg: str | None = None) -> dict:
    arg = bench_arg or bench
    if IS_LINUX:
        with tempfile.NamedTemporaryFile(prefix="tf_time_", delete=False) as tf:
            time_out = tf.name
        try:
            env = os.environ.copy()
            env["LC_ALL"] = "C"
            proc = subprocess.run(
                ["/usr/bin/time", "-f", "%M", "-o", time_out, str(bin_path), arg, str(FIXTURES_DIR)],
                capture_output=True,
                text=True,
                check=True,
                env=env,
                timeout=300,
            )
            raw_kib = Path(time_out).read_text().strip().splitlines()
            maxrss_bytes = int(raw_kib[-1]) * 1024 if raw_kib else None
            footprint_bytes = None
            mem_metric = "maxrss"
        finally:
            try:
                os.unlink(time_out)
            except OSError:
                pass
    else:
        proc = subprocess.run(
            ["/usr/bin/time", "-l", str(bin_path), arg, str(FIXTURES_DIR)],
            capture_output=True,
            text=True,
            check=True,
            timeout=300,
        )
        fp_m = FOOTPRINT_RE.search(proc.stderr)
        rss_m = MAXRSS_RE.search(proc.stderr)
        footprint_bytes = int(fp_m.group(1)) if fp_m else None
        maxrss_bytes = int(rss_m.group(1)) if rss_m else None
        mem_metric = "footprint"

    m = None
    for line in proc.stdout.strip().splitlines():
        m = RESULT_RE.match(line.strip())
        if m:
            break
    if not m:
        raise RuntimeError(f"[{lang}/{bench}] unexpected stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}")

    elapsed_ns = int(m.group(2))
    iters = int(m.group(3))
    work_units = int(m.group(4))
    unit = m.group(5)
    checksum = m.group(6)

    secs = elapsed_ns / 1e9 if elapsed_ns > 0 else 1e-9
    total_work = work_units * iters
    if unit == "bytes":
        throughput = (total_work / (1024.0 * 1024.0)) / secs
        tp_unit = "MiB/s"
    else:
        throughput = total_work / secs
        tp_unit = f"{unit}/s"

    return {
        "lang": lang,
        "bench": bench,
        "elapsed_ns": elapsed_ns,
        "elapsed_ms": elapsed_ns / 1e6,
        "iters": iters,
        "work_units": work_units,
        "unit": unit,
        "throughput": throughput,
        "tp_unit": tp_unit,
        "checksum": checksum,
        "memory_metric": mem_metric,
        "footprint_bytes": footprint_bytes,
        "maxrss_bytes": maxrss_bytes,
    }


def verify_all_cpu(selected: set[str] | None) -> dict[str, dict]:
    print("=== Correctness Gate (Sequential) ===", flush=True)
    expected: dict[str, dict] = {}
    for _cat, bench, _desc in CPU_BENCHMARKS:
        if selected and bench not in selected:
            continue
        row = []
        for lang in CPU_LANGS:
            if (lang, bench) in SKIP_PAIRS:
                row.append(f"{lang}=N/A")
                continue
            r = run_cpu_once(lang, bench, CPU_BINS[lang])
            sig = {
                "checksum": r["checksum"],
                "iters": r["iters"],
                "work_units": r["work_units"],
                "unit": r["unit"],
            }
            if bench not in expected:
                expected[bench] = sig
            elif expected[bench] != sig:
                raise RuntimeError(
                    f"PARITY MISMATCH on {bench}: expected {expected[bench]} vs {lang}={sig}"
                )
            row.append(f"{lang}=OK({r['elapsed_ms']:.1f}ms)")
        if bench in ("map_u64", "map_str"):
            r_fx = run_cpu_once("rust_fx", bench, CPU_BINS["rust"], f"{bench}_fx")
            fx_sig = {
                "checksum": r_fx["checksum"],
                "iters": r_fx["iters"],
                "work_units": r_fx["work_units"],
                "unit": r_fx["unit"],
            }
            if fx_sig != expected[bench]:
                raise RuntimeError(f"PARITY MISMATCH on {bench}_fx: {fx_sig} vs {expected[bench]}")
            row.append(f"rust_fx=OK({r_fx['elapsed_ms']:.1f}ms)")
        print(f"  {bench:<15} {' '.join(row)}", flush=True)
    print("All checksums and work units verified identical!\n", flush=True)
    return expected


def run_cpu_suite(
    rounds: int,
    selected: set[str] | None,
    expected: dict[str, dict],
    checkpoint_fn=None,
) -> dict:
    print(f"=== CPU Benchmarks ({rounds} sequential rounds, rotated language order) ===", flush=True)
    samples: dict[str, dict[str, list[dict]]] = {}
    for _cat, bench, _desc in CPU_BENCHMARKS:
        if selected and bench not in selected:
            continue
        samples[bench] = {}

    for r_idx in range(rounds):
        order = CPU_LANGS[r_idx % len(CPU_LANGS) :] + CPU_LANGS[: r_idx % len(CPU_LANGS)]
        print(f"--- Round {r_idx + 1}/{rounds} (order: {', '.join(order)}) ---", flush=True)
        for _cat, bench, _desc in CPU_BENCHMARKS:
            if selected and bench not in selected:
                continue
            for lang in order:
                if (lang, bench) in SKIP_PAIRS:
                    continue
                res = run_cpu_once(lang, bench, CPU_BINS[lang])
                if res["checksum"] != expected[bench]["checksum"]:
                    raise RuntimeError(f"Checksum drift on {lang}/{bench} round {r_idx}")
                samples[bench].setdefault(lang, []).append(res)
                if lang == "rust" and bench in ("map_u64", "map_str"):
                    res_fx = run_cpu_once("rust_fx", bench, CPU_BINS["rust"], f"{bench}_fx")
                    if res_fx["checksum"] != expected[bench]["checksum"]:
                        raise RuntimeError(f"Checksum drift on rust_fx/{bench}")
                    samples[bench].setdefault("rust_fx", []).append(res_fx)
        if checkpoint_fn:
            checkpoint_fn(samples, {})
    return samples


def stat_pid(pid: int) -> tuple[int | None, int | None, str | None]:
    if IS_LINUX:
        smaps = read_text_if_exists(f"/proc/{pid}/smaps_rollup")
        if smaps:
            pss = None
            rss = None
            for line in smaps.splitlines():
                if line.startswith("Pss:"):
                    pss = int(line.split()[1]) * 1024
                elif line.startswith("Rss:"):
                    rss = int(line.split()[1]) * 1024
            if rss is not None or pss is not None:
                return pss, rss, "smaps_rollup"
        statm = read_text_if_exists(f"/proc/{pid}/statm")
        if statm:
            parts = statm.split()
            if len(parts) >= 2:
                page_size = os.sysconf("SC_PAGE_SIZE")
                return None, int(parts[1]) * page_size, "statm"
        return None, None, None

    try:
        out = subprocess.check_output(
            [str(LOAD_BIN), "--stat-pid", str(pid)],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=5,
        )
        d = json.loads(out)
        if not d.get("ok"):
            return None, None, None
        return int(d.get("footprint_bytes", 0)), int(d.get("rss_bytes", 0)), "proc_pid_rusage"
    except Exception:
        return None, None, None


def run_http_once(lang: str, mode: str, clients: int, workers: int, close_mode: str, warmup_ms: int, duration_ms: int) -> dict:
    srv_bin = HTTP_BINS[lang]
    proc = subprocess.Popen(
        [str(srv_bin), str(workers), "0"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        ready_buf = bytearray()
        deadline = time.monotonic() + 15.0
        assert proc.stdout is not None
        sel = selectors.DefaultSelector()
        sel.register(proc.stdout, selectors.EVENT_READ)
        try:
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                events = sel.select(timeout=min(0.1, remaining))
                if events:
                    chunk = os.read(proc.stdout.fileno(), 256)
                    if not chunk:
                        break
                    ready_buf.extend(chunk)
                    if b"\n" in ready_buf:
                        break
                elif proc.poll() is not None:
                    break
        finally:
            sel.close()

        ready_line = ready_buf.decode("utf-8", errors="replace").splitlines()[0].strip() if ready_buf else ""
        if not ready_line.startswith("READY "):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
            _, err_bytes = proc.communicate(timeout=2.0)
            err = err_bytes.decode("utf-8", errors="replace") if err_bytes else ""
            raise RuntimeError(f"[{lang}] server failed to start: stdout={ready_line!r} stderr={err!r}")
        port = int(ready_line.split()[1])

        wcmd = [
            str(LOAD_BIN),
            "--port", str(port),
            "--clients", str(clients),
            "--mode", mode,
            "--close", close_mode,
            "--duration-ms", str(warmup_ms),
            "--no-latencies",
        ]
        subprocess.check_call(wcmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=max(30, warmup_ms // 1000 + 20))

        peak_primary: int | None = None
        peak_rss: int | None = None
        mem_source: str | None = None
        stop_poll = threading.Event()

        def poller():
            nonlocal peak_primary, peak_rss, mem_source
            while not stop_poll.is_set():
                p_val, rss_val, src = stat_pid(proc.pid)
                if src:
                    mem_source = src
                if p_val is not None:
                    peak_primary = p_val if peak_primary is None else max(peak_primary, p_val)
                if rss_val is not None:
                    peak_rss = rss_val if peak_rss is None else max(peak_rss, rss_val)
                stop_poll.wait(0.25)

        t = threading.Thread(target=poller, daemon=True)
        t.start()
        try:
            mcmd = [
                str(LOAD_BIN),
                "--port", str(port),
                "--clients", str(clients),
                "--mode", mode,
                "--close", close_mode,
                "--duration-ms", str(duration_ms),
                "--server-pid", str(proc.pid),
            ]
            out = subprocess.check_output(mcmd, text=True, timeout=max(60, duration_ms // 1000 + 30))
        finally:
            stop_poll.set()
            t.join(timeout=1.0)

        res = json.loads(out.strip())
        res["memory_source"] = mem_source
        if IS_LINUX:
            srv_rss = int(res.get("server_rss_bytes", 0)) or None
            if srv_rss is not None:
                peak_rss = srv_rss if peak_rss is None else max(peak_rss, srv_rss)
            res["sampled_peak_pss_bytes"] = peak_primary
            res["sampled_peak_rss_bytes"] = peak_rss
            res["sampled_peak_footprint_bytes"] = None
        else:
            srv_fp = int(res.get("server_footprint_bytes", 0)) or None
            srv_rss = int(res.get("server_rss_bytes", 0)) or None
            if srv_fp is not None:
                peak_primary = srv_fp if peak_primary is None else max(peak_primary, srv_fp)
            if srv_rss is not None:
                peak_rss = srv_rss if peak_rss is None else max(peak_rss, srv_rss)
            res["sampled_peak_footprint_bytes"] = peak_primary
            res["sampled_peak_rss_bytes"] = peak_rss
        return res
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGINT)
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
        if proc.stdout:
            proc.stdout.close()
        if proc.stderr:
            proc.stderr.close()


def validate_http_workers(workers: int) -> None:
    if workers < 4:
        raise ValueError(
            f"http_workers must be >= 4 (got {workers}): http_ka_c4 runs 4 persistent keep-alive clients "
            "against blocking worker-pool servers."
        )


def run_http_suite(repeats: int, warmup_ms: int, duration_ms: int, workers: int = 4) -> dict:
    validate_http_workers(workers)
    print(f"\n=== HTTP/1.1 Server Benchmarks ({repeats} sequential repeats, {workers} workers, rotated order) ===", flush=True)
    scenarios = [
        ("http_ka_c4", "keepalive", 4, workers, "reset", ["tinfold", "c", "rust", "zig", "odin"]),
        ("http_newconn_c32", "new", 32, workers, "reset", ["tinfold", "c", "rust", "zig", "odin"]),
        # Multiplexed servers only (C, Zig Io.Threaded, and Odin use blocking worker pools).
        ("http_ka_c32", "keepalive", 32, workers, "reset", ["tinfold", "rust"]),
    ]
    out: dict[str, dict[str, list[dict]]] = {}
    for sc_name, mode, clients, w_cnt, close_mode, langs in scenarios:
        print(f"--- Scenario {sc_name} (mode={mode}, clients={clients}, workers={w_cnt}) ---", flush=True)
        out[sc_name] = {}
        for r_idx in range(repeats):
            order = langs[r_idx % len(langs) :] + langs[: r_idx % len(langs)]
            for lang in order:
                res = run_http_once(lang, mode, clients, w_cnt, close_mode, warmup_ms, duration_ms)
                mem_val = res["sampled_peak_rss_bytes"] if IS_LINUX else res["sampled_peak_footprint_bytes"]
                mem_lbl = "rss" if IS_LINUX else "fp"
                mem_str = f"{mem_val/1024/1024:.2f}MiB" if mem_val is not None else "N/A"
                print(
                    f"  [r{r_idx+1}] {lang:<8} rps={res['rps']:>9.0f}  p50={res['p50_us']:>4}us  "
                    f"p99={res['p99_us']:>5}us  err={res['errors']}  zero={res['zero_clients']}  "
                    f"{mem_lbl}={mem_str}",
                    flush=True,
                )
                if res["errors"] != 0 or res["zero_clients"] != 0:
                    raise RuntimeError(
                        f"Invalid HTTP sample on {sc_name}/{lang}: "
                        f"errors={res['errors']} zero_clients={res['zero_clients']}"
                    )
                out[sc_name].setdefault(lang, []).append(res)
                time.sleep(2.0)
    return out


def summarize(vals: list[float]) -> dict:
    s = sorted(vals)
    med = statistics.median(s)
    if len(s) >= 4:
        q1 = statistics.median(s[: len(s) // 2])
        q3 = statistics.median(s[(len(s) + 1) // 2 :])
        iqr = q3 - q1
    else:
        iqr = max(s) - min(s)
    return {"median": med, "min": min(s), "max": max(s), "iqr": iqr}


def collect_binary_info(skip_http: bool) -> dict:
    info = {}
    groups = [("cpu", CPU_BINS)]
    if not skip_http:
        groups.append(("http", HTTP_BINS))
    for group, mapping in groups:
        info[group] = {}
        for lang, path in mapping.items():
            if not path.exists():
                info[group][lang] = {"size_bytes": 0, "non_system_dylibs": []}
                continue
            sz = path.stat().st_size
            if IS_LINUX:
                res = subprocess.run(["readelf", "-d", str(path)], capture_output=True, text=True)
                needed = NEEDED_RE.findall(res.stdout) if res.returncode == 0 else []
                non_sys = [l for l in needed if not l.startswith(LINUX_SYS_LIB_PREFIXES)]
            else:
                otool = subprocess.check_output(["otool", "-L", str(path)], text=True)
                libs = [l.strip().split()[0] for l in otool.splitlines()[1:] if l.strip()]
                non_sys = [l for l in libs if not l.startswith("/usr/lib/") and not l.startswith("/System/")]
            info[group][lang] = {"size_bytes": sz, "non_system_dylibs": non_sys}
    return info


def write_markdown_report(data: dict, out_path: Path) -> None:
    is_linux = data.get("host_profile", {}).get("system") == "Linux"
    mem_header = (
        "Peak MaxRSS (Median `/usr/bin/time -f '%M'`, MiB)"
        if is_linux
        else "Peak Memory Footprint (Median `/usr/bin/time -l`, MiB)"
    )
    http_mem_col = "Peak RSS (PSS)" if is_linux else "Peak Footprint"
    workers = data["config"].get("http_workers", 4)

    lines = []
    lines.append("# Cross-Language Benchmark Results: Tinfold vs C, Rust, Zig, Odin\n")
    lines.append(f"- **Host:** {data['host']}")
    lines.append("- **Execution:** Strictly sequential (1 process at a time), rotated language order per round")
    lines.append(f"- **CPU Rounds:** {data['config']['cpu_rounds']} · **HTTP Repeats:** {data['config']['http_repeats']}")
    lines.append(
        "- **Build Flags:** Tinfold `--release` (`-O2`, bounds+overflow checks on) · "
        "C `clang -O3 -DNDEBUG` · Rust `cargo --release` (`-O3`, bounds checks on) · "
        "Zig `-OReleaseFast` (checks off) · Odin `-o:speed` (bounds checks on)\n"
    )

    lines.append("## Binary Sizes & Dynamic Dependencies\n")
    lines.append("| Suite | Tinfold | C | Rust | Zig | Odin |")
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: |")
    for grp, label in [("cpu", f"CPU suite (all {len(CPU_BENCHMARKS)} benches)"), ("http", "HTTP/1.1 server")]:
        if grp not in data["binaries"]:
            continue
        row = [label]
        for lang in CPU_LANGS:
            sz = data["binaries"][grp][lang]["size_bytes"]
            deps = data["binaries"][grp][lang]["non_system_dylibs"]
            dep_unit = "so" if is_linux else "dylib"
            extra = f" (+{len(deps)} {dep_unit})" if deps else ""
            row.append(f"{sz/1024:,.0f} KiB{extra}")
        lines.append("| " + " | ".join(row) + " |")
    lines.append("")

    lines.append("## Categories 1–3.1: CPU Benchmarks (Median ± IQR Wall Time, lower is faster)\n")
    lines.append("Ratios in parentheses are `other / tinfold` (`>1.0×` means Tinfold is faster, `<1.0×` means the other language is faster).\n")
    lines.append("| Benchmark | Tinfold | C | Rust | Zig | Odin |")
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: |")

    for _cat, bench, _desc in CPU_BENCHMARKS:
        if bench not in data["cpu"]:
            continue
        bdata = data["cpu"][bench]
        tin_st = summarize([x["elapsed_ms"] for x in bdata["tinfold"]])
        tin_ms = tin_st["median"]
        row = [f"`{bench}`"]
        for lang in CPU_LANGS:
            if lang not in bdata:
                row.append("N/A")
                continue
            st = summarize([x["elapsed_ms"] for x in bdata[lang]])
            ms, iqr = st["median"], st["iqr"]
            if lang == "tinfold":
                row.append(f"**{ms:,.1f} ms** (±{iqr:.1f})")
            else:
                ratio = ms / tin_ms if tin_ms > 0 else 0.0
                cell = f"{ms:,.1f} ms (±{iqr:.1f}, {ratio:.2f}×)"
                if lang == "rust" and "rust_fx" in bdata:
                    fx_st = summarize([x["elapsed_ms"] for x in bdata["rust_fx"]])
                    fx_r = fx_st["median"] / tin_ms if tin_ms > 0 else 0.0
                    cell += f"<br>Fx: {fx_st['median']:,.1f} ms ({fx_r:.2f}×)"
                row.append(cell)
        lines.append("| " + " | ".join(row) + " |")
    lines.append("")

    lines.append(f"## Categories 1–3.1: {mem_header}\n")
    lines.append("| Benchmark | Tinfold | C | Rust | Zig | Odin |")
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: |")
    mem_key = "maxrss_bytes" if is_linux else "footprint_bytes"
    for _cat, bench, _desc in CPU_BENCHMARKS:
        if bench not in data["cpu"]:
            continue
        bdata = data["cpu"][bench]
        row = [f"`{bench}`"]
        for lang in CPU_LANGS:
            if lang not in bdata:
                row.append("N/A")
                continue
            vals = [x[mem_key] / (1024 * 1024) for x in bdata[lang] if x.get(mem_key) is not None]
            row.append(f"{summarize(vals)['median']:,.2f} MiB" if vals else "N/A")
        lines.append("| " + " | ".join(row) + " |")
    lines.append("")

    if data.get("http"):
        lines.append(f"## Category 3.2: HTTP/1.1 Server (`GET /healthz`, {workers} workers)\n")
        for sc_name, sc_data in data["http"].items():
            lines.append(f"### `{sc_name}`\n")
            lines.append(f"| Language | Req/s (median) | vs Tinfold | p50 (µs) | p99 (µs) | {http_mem_col} | Errors / Zero |")
            lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
            tin_rps = summarize([x["rps"] for x in sc_data["tinfold"]])["median"]
            for lang in CPU_LANGS:
                if lang not in sc_data:
                    lines.append(f"| {lang} | *(blocking {workers}w)* | — | — | — | — | — |")
                    continue
                runs = sc_data[lang]
                rps = summarize([x["rps"] for x in runs])["median"]
                p50 = summarize([x["p50_us"] for x in runs])["median"]
                p99 = summarize([x["p99_us"] for x in runs])["median"]
                if is_linux:
                    rss_vals = [x["sampled_peak_rss_bytes"] / (1024 * 1024) for x in runs if x.get("sampled_peak_rss_bytes") is not None]
                    pss_vals = [x["sampled_peak_pss_bytes"] / (1024 * 1024) for x in runs if x.get("sampled_peak_pss_bytes") is not None]
                    rss_s = f"{summarize(rss_vals)['median']:,.2f} MiB" if rss_vals else "N/A"
                    mem_s = f"{rss_s} ({summarize(pss_vals)['median']:,.2f})" if pss_vals else rss_s
                else:
                    fp_vals = [x["sampled_peak_footprint_bytes"] / (1024 * 1024) for x in runs if x.get("sampled_peak_footprint_bytes") is not None]
                    mem_s = f"{summarize(fp_vals)['median']:,.2f} MiB" if fp_vals else "N/A"
                errs = sum(x["errors"] for x in runs)
                zeros = sum(x["zero_clients"] for x in runs)
                ratio = f"{rps / tin_rps:.2f}×" if lang != "tinfold" else "1.00×"
                lines.append(f"| **{lang}** | {rps:,.0f} | {ratio} | {p50:,.0f} | {p99:,.0f} | {mem_s} | {errs} / {zeros} |")
            lines.append("")

    out_path.write_text("\n".join(lines) + "\n")
    print(f"Wrote report to {out_path}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=7, help="Sequential rounds per CPU benchmark")
    ap.add_argument("--http-repeats", type=int, default=5 if IS_LINUX else 3, help="Sequential repeats per HTTP scenario")
    ap.add_argument("--http-workers", type=int, default=4, help="HTTP server worker threads (keep 4 for published runs)")
    ap.add_argument("--http-warmup-ms", type=int, default=1000)
    ap.add_argument("--http-duration-ms", type=int, default=4000)
    ap.add_argument("--no-build", action="store_true", help="Skip building binaries")
    ap.add_argument("--build-only", action="store_true", help="Build all binaries, generate fixtures, and exit")
    ap.add_argument("--verify-only", action="store_true")
    ap.add_argument("--skip-http", action="store_true")
    ap.add_argument("--only", type=str, default="", help="Comma-separated subset of CPU benchmarks")
    ap.add_argument("--out-dir", type=str, default="", help="Output directory for results.json and RESULTS.md")
    args = ap.parse_args()

    if not args.skip_http and not args.verify_only and not args.build_only:
        validate_http_workers(args.http_workers)

    out_dir = Path(args.out_dir) if args.out_dir else LANGS_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / "results.json"
    md_path = out_dir / "RESULTS.md"
    partial_json_path = out_dir / "results.partial.json"
    partial_md_path = out_dir / "RESULTS.partial.md"

    if not args.no_build:
        build_all(skip_http=args.skip_http or args.verify_only)
    if args.build_only:
        fixmod.ensure_fixtures(FIXTURES_DIR)
        return

    host_profile = collect_host_profile()
    print(f"Host: {host_profile['summary']}", flush=True)
    if IS_LINUX:
        print(f"  flags={host_profile.get('cpu_flags_subset')} smaps_rollup={host_profile.get('smaps_rollup_available')}", flush=True)

    selected = set(x.strip() for x in args.only.split(",") if x.strip()) if args.only else None
    manifest = fixmod.ensure_fixtures(FIXTURES_DIR)
    expected = verify_all_cpu(selected)
    if args.verify_only:
        return

    binaries = collect_binary_info(skip_http=args.skip_http)

    def save_results(cpu_samples: dict, http_samples: dict, partial: bool = False) -> None:
        completed = min((len(v) for b in cpu_samples.values() for v in b.values()), default=0) if cpu_samples else 0
        data = {
            "host": host_profile["summary"],
            "host_profile": host_profile,
            "partial": partial,
            "config": {
                "cpu_rounds": args.rounds,
                "completed_cpu_rounds": completed,
                "http_repeats": args.http_repeats,
                "http_workers": args.http_workers,
                "http_warmup_ms": args.http_warmup_ms,
                "http_duration_ms": args.http_duration_ms,
            },
            "fixtures": manifest,
            "binaries": binaries,
            "checksums": {k: v["checksum"] for k, v in expected.items()},
            "work_specs": expected,
            "cpu": cpu_samples,
            "http": http_samples,
        }
        target_json = partial_json_path if partial else json_path
        target_md = partial_md_path if partial else md_path
        target_json.write_text(json.dumps(data, separators=(",", ":")) + "\n")
        write_markdown_report(data, target_md)
        if not partial:
            for p in (partial_json_path, partial_md_path):
                try:
                    p.unlink()
                except FileNotFoundError:
                    pass

    cpu_samples = run_cpu_suite(
        args.rounds, selected, expected, checkpoint_fn=lambda c, h: save_results(c, h, partial=True)
    )
    http_samples = {} if args.skip_http else run_http_suite(
        args.http_repeats, args.http_warmup_ms, args.http_duration_ms, workers=args.http_workers
    )
    save_results(cpu_samples, http_samples, partial=False)


if __name__ == "__main__":
    main()
