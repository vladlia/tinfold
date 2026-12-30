#!/usr/bin/env python3
"""HTTP performance benchmark runner for Tinfold's std/http vs C reference.

Starts the servers, runs the load generator, samples memory/CPU/leaks,
and writes a Markdown report under benchmarks/http/results/.
"""

import argparse
import atexit
import fcntl
import json
import os
import platform
import re
import resource
import selectors
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH_DIR = Path(__file__).resolve().parent
BUILD_DIR = ROOT / "build" / "benchmarks" / "http"
RESULTS_DIR = BENCH_DIR / "results"

ACTIVE_PROCS = []
ACTIVE_PIDS = set()
ACTIVE_LOCK = threading.Lock()


def register_proc(proc):
    with ACTIVE_LOCK:
        ACTIVE_PROCS.append(proc)
        if proc.pid:
            ACTIVE_PIDS.add(proc.pid)


def unregister_proc(proc):
    with ACTIVE_LOCK:
        if proc in ACTIVE_PROCS:
            ACTIVE_PROCS.remove(proc)
        if proc.pid:
            ACTIVE_PIDS.discard(proc.pid)


def stop_proc(proc, timeout=5.0):
    if proc is None:
        return ""
    stderr_text = ""
    stderr_file = getattr(proc, "_stderr_file", None)
    try:
        if proc.poll() is None:
            try:
                proc.send_signal(signal.SIGINT)
            except ProcessLookupError:
                pass
            try:
                proc.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                try:
                    proc.terminate()
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
        if stderr_file is not None:
            try:
                stderr_file.flush()
                stderr_file.seek(0)
                stderr_text = stderr_file.read() or ""
            except Exception:
                pass
        elif proc.stderr is not None:
            try:
                stderr_text = proc.stderr.read() or ""
            except Exception:
                pass
    finally:
        for stream in (proc.stdout, proc.stderr, proc.stdin, stderr_file):
            if stream is not None:
                try:
                    stream.close()
                except Exception:
                    pass
        unregister_proc(proc)
    return stderr_text


def cleanup_all_procs():
    with ACTIVE_LOCK:
        procs = list(ACTIVE_PROCS)
    for p in procs:
        stop_proc(p, timeout=2.0)


atexit.register(cleanup_all_procs)


def _sig_handler(signum, _frame):
    # Signal-safe: do not acquire ACTIVE_LOCK inside a signal handler.
    for pid in list(ACTIVE_PIDS):
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
    os._exit(128 + signum)


signal.signal(signal.SIGINT, _sig_handler)
signal.signal(signal.SIGTERM, _sig_handler)


def raise_nofile_limit(min_fds=4096):
    try:
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        target = min(hard, max(soft, min_fds)) if hard != resource.RLIM_INFINITY else max(soft, min_fds)
        if target > soft:
            resource.setrlimit(resource.RLIMIT_NOFILE, (target, hard))
    except (OSError, ValueError):
        pass


def find_tinfold_compiler(explicit=None):
    if explicit:
        p = Path(explicit)
        if not p.is_file() or not os.access(p, os.X_OK):
            raise SystemExit(f"error: Tinfold compiler not executable: {p}")
        return p
    env_p = os.environ.get("TINFOLD")
    if env_p:
        p = Path(env_p)
        if p.is_file() and os.access(p, os.X_OK):
            return p
    rel_paths = (
        ("build", "release2", "tinfold"),
        ("build", "release3", "tinfold"),
        ("build", "stage2", "tinfold"),
        ("build", "stage1", "tinfold"),
    )
    # Prefer compilers from the current checkout/worktree first so the local stdlib is matched.
    local_existing = [ROOT.joinpath(*rel) for rel in rel_paths if ROOT.joinpath(*rel).is_file() and os.access(ROOT.joinpath(*rel), os.X_OK)]
    if local_existing:
        local_existing.sort(key=lambda p: p.stat().st_mtime, reverse=True)
        return local_existing[0]

    common_existing = []
    try:
        common_git = subprocess.check_output(
            ["git", "rev-parse", "--git-common-dir"], cwd=ROOT, text=True
        ).strip()
        common_root = (ROOT / common_git).resolve().parent
        if common_root != ROOT:
            common_existing = [
                common_root.joinpath(*rel)
                for rel in rel_paths
                if common_root.joinpath(*rel).is_file() and os.access(common_root.joinpath(*rel), os.X_OK)
            ]
    except Exception:
        pass
    if not common_existing:
        raise SystemExit(
            "error: Tinfold compiler not found in build/ (set TINFOLD=... or pass --compiler)"
        )
    common_existing.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return common_existing[0]


def build_binaries(compiler, need_mem_builds=True):
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    cc = os.environ.get("CC", "cc")
    bins = {
        "load": BUILD_DIR / "load",
        "reference": BUILD_DIR / "reference",
        "health": BUILD_DIR / "health",
        "health_hooks": BUILD_DIR / "health_hooks",
        "health_prof": BUILD_DIR / "health_prof",
    }

    print(f"Building C tools with {cc}...", flush=True)
    subprocess.check_call(
        [cc, "-O2", "-Wall", "-Wextra", "-pthread", str(BENCH_DIR / "load.c"), "-o", str(bins["load"])]
    )
    subprocess.check_call(
        [cc, "-O2", "-Wall", "-Wextra", "-pthread", str(BENCH_DIR / "reference.c"), "-o", str(bins["reference"])]
    )

    print(f"Building health.tin with {compiler} (stdlib from {ROOT / 'lib'})...", flush=True)
    lib_args = ["--import-root", str(ROOT / "lib")]
    subprocess.check_call(
        [str(compiler), "build", "--release", *lib_args, "-o", str(bins["health"]), str(BENCH_DIR / "health.tin")]
    )
    if need_mem_builds:
        subprocess.check_call(
            [
                str(compiler),
                "build",
                "--release",
                "--mem-hooks",
                *lib_args,
                "-o",
                str(bins["health_hooks"]),
                str(BENCH_DIR / "health.tin"),
            ]
        )
        subprocess.check_call(
            [
                str(compiler),
                "build",
                "--release",
                "--mem-profile=summary",
                *lib_args,
                "-o",
                str(bins["health_prof"]),
                str(BENCH_DIR / "health.tin"),
            ]
        )
    return bins


def start_server(binary, threads, extra_args=None):
    cmd = [str(binary), str(threads), "0"] + (extra_args or [])
    stderr_file = tempfile.TemporaryFile(mode="w+t", encoding="utf-8", errors="replace")
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=stderr_file,
        text=True,
        bufsize=1,
    )
    proc._stderr_file = stderr_file
    register_proc(proc)
    line = proc.stdout.readline()
    if not line or not line.startswith("READY "):
        err = stop_proc(proc)
        raise RuntimeError(f"server {binary.name} failed to start: line={line!r} stderr={err!r}")
    port = int(line.strip().split()[1])
    return proc, port


def stat_pid(load_bin, pid):
    out = subprocess.check_output([str(load_bin), "--stat-pid", str(pid)], text=True)
    return json.loads(out)


def now_ns(load_bin):
    out = subprocess.check_output([str(load_bin), "--now-ns"], text=True)
    return int(out.strip())


def run_load_once(
    load_bin,
    port,
    server_pid,
    clients=64,
    mode="new",
    close_mode="reset",
    duration_ms=700,
    max_conns=0,
    timeout_ms=30000,
    start_at_ns=0,
    no_latencies=False,
    sample_mem=True,
):
    cmd = [
        str(load_bin),
        "--port",
        str(port),
        "--clients",
        str(clients),
        "--mode",
        mode,
        "--close",
        close_mode,
        "--duration-ms",
        str(duration_ms),
        "--timeout-ms",
        str(timeout_ms),
        "--server-pid",
        str(server_pid),
    ]
    if max_conns > 0:
        cmd += ["--max-conns", str(max_conns)]
    if start_at_ns > 0:
        cmd += ["--start-at-ns", str(start_at_ns)]
    if no_latencies:
        cmd += ["--no-latencies"]

    stop_evt = threading.Event()
    mem_samples = []

    def sampler():
        while not stop_evt.is_set():
            try:
                st = stat_pid(load_bin, server_pid)
                if st.get("ok"):
                    mem_samples.append((st["footprint_bytes"], st["rss_bytes"]))
            except Exception:
                pass
            stop_evt.wait(0.1)

    t = None
    if sample_mem:
        t = threading.Thread(target=sampler, daemon=True)
        t.start()

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    register_proc(proc)
    wait_s = max(15.0, (duration_ms if duration_ms > 0 else timeout_ms) / 1000.0 + 15.0)
    try:
        out, err = proc.communicate(timeout=wait_s)
    except subprocess.TimeoutExpired:
        stop_proc(proc, timeout=1.0)
        raise RuntimeError(f"load timed out after {wait_s:.1f}s: {' '.join(cmd)}")
    finally:
        unregister_proc(proc)
        stop_evt.set()
        if t is not None:
            t.join(timeout=1.0)

    if not out.strip():
        raise RuntimeError(f"load exited {proc.returncode} with empty output: {err.strip()}")
    res = json.loads(out)
    if proc.returncode != 0 and not res.get("timed_out"):
        raise RuntimeError(f"load exited {proc.returncode}: {err.strip()}")

    if mem_samples:
        res["peak_footprint_bytes"] = max(x[0] for x in mem_samples)
        res["peak_rss_bytes"] = max(x[1] for x in mem_samples)
    else:
        res["peak_footprint_bytes"] = res.get("server_footprint_bytes", 0)
        res["peak_rss_bytes"] = res.get("server_rss_bytes", 0)
    return res


def summarize_repeats(runs):
    def med(key):
        return statistics.median(r[key] for r in runs)

    wall_s = med("wall_ns") / 1e9
    answers = med("answers")
    rps_vals = [r["rps"] for r in runs]
    srv_cpu_cores = [r["server_cpu_ns"] / r["wall_ns"] for r in runs]
    main_cpu_cores = [r["server_main_cpu_ns"] / r["wall_ns"] for r in runs]
    tool_cpu_cores = [r["tool_cpu_ns"] / r["wall_ns"] for r in runs]
    cpu_us_per_ans = [
        (r["server_cpu_ns"] / 1000.0) / r["answers"] if r["answers"] > 0 else 0.0 for r in runs
    ]
    main_us_per_ans = [
        (r["server_main_cpu_ns"] / 1000.0) / r["answers"] if r["answers"] > 0 else 0.0 for r in runs
    ]

    return {
        "runs": runs,
        "rps": statistics.median(rps_vals),
        "rps_min": min(rps_vals),
        "rps_max": max(rps_vals),
        "answers": answers,
        "wall_s": wall_s,
        "p50_us": med("p50_us"),
        "p99_us": med("p99_us"),
        "p999_us": med("p999_us"),
        "max_us": max(r["max_us"] for r in runs),
        "errors": sum(r["errors"] for r in runs),
        "unfinished": int(med("unfinished")),
        "best_client": int(med("best_client")),
        "worst_client": int(med("worst_client")),
        "zero_clients": int(med("zero_clients")),
        "max_zero_clients": max(r["zero_clients"] for r in runs),
        "timed_out": any(r.get("timed_out", False) for r in runs),
        "server_cpu_cores": statistics.median(srv_cpu_cores),
        "main_cpu_cores": statistics.median(main_cpu_cores),
        "tool_cpu_cores": statistics.median(tool_cpu_cores),
        "cpu_us_per_ans": statistics.median(cpu_us_per_ans),
        "cpu_us_min": min(cpu_us_per_ans),
        "cpu_us_max": max(cpu_us_per_ans),
        "main_us_per_ans": statistics.median(main_us_per_ans),
        "peak_footprint_bytes": max(r["peak_footprint_bytes"] for r in runs),
        "peak_rss_bytes": max(r["peak_rss_bytes"] for r in runs),
    }


def maybe_warmup(load_bin, port, server_pid, clients, mode, warmup_ms):
    if warmup_ms <= 0:
        return
    run_load_once(
        load_bin,
        port,
        server_pid,
        clients=clients,
        mode=mode,
        close_mode="reset",
        duration_ms=warmup_ms,
        no_latencies=True,
        sample_mem=False,
    )
    time.sleep(0.05)


def measure_server_mode(
    bins,
    server_key,
    threads,
    mode,
    close_mode="reset",
    clients=64,
    warmup_ms=300,
    duration_ms=700,
    repeats=3,
    max_conns=0,
):
    proc, port = start_server(bins[server_key], threads)
    try:
        maybe_warmup(bins["load"], port, proc.pid, clients, mode, warmup_ms)
        idle_stat = stat_pid(bins["load"], proc.pid)

        runs = []
        for _ in range(repeats):
            r = run_load_once(
                bins["load"],
                port,
                proc.pid,
                clients=clients,
                mode=mode,
                close_mode=close_mode,
                duration_ms=duration_ms,
                max_conns=max_conns,
                sample_mem=True,
            )
            runs.append(r)
            time.sleep(0.05)

        summary = summarize_repeats(runs)
        summary["idle_stat"] = idle_stat
        return summary
    finally:
        stop_proc(proc)


def _run_overlapping_tools(load_bin, port, server_pid, num_tools, total_clients, duration_ms):
    per_tool = max(1, total_clients // num_tools)
    start_at = now_ns(load_bin) + 150_000_000
    cmd_base = [
        str(load_bin),
        "--port",
        str(port),
        "--clients",
        str(per_tool),
        "--mode",
        "new",
        "--close",
        "reset",
        "--duration-ms",
        str(duration_ms),
        "--start-at-ns",
        str(start_at),
        "--server-pid",
        str(server_pid),
    ]
    procs = []
    try:
        for _ in range(num_tools):
            p = subprocess.Popen(cmd_base, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            register_proc(p)
            procs.append(p)
        results = []
        for p in procs:
            out, err = p.communicate(timeout=max(15.0, duration_ms / 1000.0 + 15.0))
            unregister_proc(p)
            if p.returncode != 0:
                raise RuntimeError(f"overlapping load exited {p.returncode}: {err.strip()}")
            results.append(json.loads(out))
        return {
            "rps": sum(r["rps"] for r in results),
            "answers": sum(r["answers"] for r in results),
            "errors": sum(r["errors"] for r in results),
            "tool_cpu_cores": sum(r["tool_cpu_ns"] for r in results) / max(results[0]["wall_ns"], 1),
            "server_cpu_cores": max(r["server_cpu_ns"] for r in results) / max(results[0]["wall_ns"], 1),
        }
    finally:
        for p in procs:
            if p.poll() is None:
                stop_proc(p, timeout=1.0)
            else:
                unregister_proc(p)


def run_two_tool_comparison(bins, threads=4, warmup_ms=300, duration_ms=700, repeats=3):
    proc, port = start_server(bins["health"], threads)
    try:
        maybe_warmup(bins["load"], port, proc.pid, 64, "new", warmup_ms)
        steps = []
        prev_med = None
        for num_tools in (1, 2, 4):
            runs = []
            for _ in range(repeats):
                if num_tools == 1:
                    runs.append(
                        run_load_once(
                            bins["load"],
                            port,
                            proc.pid,
                            clients=64,
                            mode="new",
                            close_mode="reset",
                            duration_ms=duration_ms,
                            sample_mem=False,
                        )
                    )
                else:
                    runs.append(_run_overlapping_tools(bins["load"], port, proc.pid, num_tools, 64, duration_ms))
                time.sleep(0.05)
            med = statistics.median(r["rps"] for r in runs)
            steps.append(
                {
                    "tools": num_tools,
                    "clients_per_tool": 64 // num_tools,
                    "rps": med,
                    "spread": (min(r["rps"] for r in runs), max(r["rps"] for r in runs)),
                }
            )
            if prev_med is not None and med <= prev_med * 1.05:
                break
            prev_med = med

        return {
            "steps": steps,
            "two_tools_higher": len(steps) >= 2 and steps[1]["rps"] > steps[0]["rps"] * 1.05,
        }
    finally:
        stop_proc(proc)


def _close_reset(sock):
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    except OSError:
        pass
    try:
        sock.close()
    except OSError:
        pass


def _valid_healthz_response(raw):
    idx = raw.find(b"\r\n\r\n")
    if idx == -1:
        return None  # need more bytes
    head = bytes(raw[:idx])
    if not (head.startswith(b"HTTP/1.1 200 ") or head.startswith(b"HTTP/1.0 200 ")):
        return False
    cl = None
    for line in head.split(b"\r\n")[1:]:
        if line.lower().startswith(b"content-length:"):
            try:
                cl = int(line.split(b":", 1)[1].strip())
            except ValueError:
                return False
    if cl != 2:
        return False
    if len(raw) < idx + 6:
        return None
    return len(raw) == idx + 6 and raw[idx + 4 : idx + 6] == b"ok"


def _batch_healthz(socks, timeout_s=2.0):
    """Send GET /healthz keep-alive on each socket and wait for complete 200 + ok."""
    req = b"GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n"
    sel = selectors.DefaultSelector()
    state = {}
    for s in socks:
        try:
            s.setblocking(False)
            state[s] = {"w": bytearray(req), "r": bytearray(), "checked": False, "ok": False}
            sel.register(s, selectors.EVENT_WRITE)
        except OSError:
            pass

    deadline = time.monotonic() + timeout_s
    while sel.get_map() and time.monotonic() < deadline:
        rem = max(0.01, deadline - time.monotonic())
        events = sel.select(timeout=min(0.05, rem))
        for key, mask in events:
            s = key.fileobj
            st = state[s]
            failed = False
            if mask & selectors.EVENT_WRITE:
                if not st["checked"]:
                    st["checked"] = True
                    try:
                        if s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) != 0:
                            failed = True
                    except OSError:
                        failed = True
                if not failed and st["w"]:
                    try:
                        n = s.send(st["w"])
                        del st["w"][:n]
                        if not st["w"]:
                            sel.modify(s, selectors.EVENT_READ)
                    except BlockingIOError:
                        pass
                    except OSError:
                        failed = True
            if not failed and (mask & selectors.EVENT_READ):
                try:
                    chunk = s.recv(4096)
                    if not chunk:
                        failed = True
                    else:
                        st["r"].extend(chunk)
                        verdict = _valid_healthz_response(st["r"])
                        if verdict is True:
                            st["ok"] = True
                            sel.unregister(s)
                        elif verdict is False:
                            failed = True
                except BlockingIOError:
                    pass
                except OSError:
                    failed = True
            if failed:
                try:
                    sel.unregister(s)
                except Exception:
                    pass

    sel.close()
    return [s for s in socks if state.get(s, {}).get("ok")]


def _fast_within_tolerance(fast_summary, baseline):
    if (
        fast_summary["errors"] != 0
        or fast_summary["max_zero_clients"] != 0
        or fast_summary["answers"] <= 0
    ):
        return False
    if baseline["rps"] <= 0 or baseline["p50_us"] <= 0:
        return False
    rps_ok = fast_summary["rps"] >= baseline["rps"] * 0.95
    p50_ok = fast_summary["p50_us"] <= baseline["p50_us"] * 1.05
    return rps_ok and p50_ok


def run_idle_clients_test(bins, server_key="health", threads=4, idle_count=1000, warmup_ms=300, duration_ms=700, repeats=3):
    raise_nofile_limit(idle_count + 512)
    baseline = measure_server_mode(
        bins, server_key, threads, mode="new", close_mode="reset", clients=64, warmup_ms=warmup_ms, duration_ms=duration_ms, repeats=repeats
    )

    proc, port = start_server(bins[server_key], threads)
    idle_socks = []
    accepted_socks = []
    try:
        maybe_warmup(bins["load"], port, proc.pid, 64, "new", warmup_ms)
        before_idle_mem = stat_pid(bins["load"], proc.pid)

        # Open and verify in batches of 64 to avoid overflowing listen backlog (somaxconn)
        batch_size = 64
        for offset in range(0, idle_count, batch_size):
            batch = []
            for _ in range(min(batch_size, idle_count - offset)):
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                s.setblocking(False)
                try:
                    s.connect(("127.0.0.1", port))
                except BlockingIOError:
                    pass
                except OSError:
                    _close_reset(s)
                    continue
                batch.append(s)
                idle_socks.append(s)
            ok_batch = _batch_healthz(batch, timeout_s=0.5)
            accepted_socks.extend(ok_batch)
            if len(ok_batch) < len(batch):
                # Server stopped accepting new idle connections (e.g. thread-per-connection saturated)
                break

        with_idle_mem = stat_pid(bins["load"], proc.pid)

        fast_runs = []
        for _ in range(repeats):
            fast_runs.append(
                run_load_once(
                    bins["load"], port, proc.pid, clients=64, mode="new", close_mode="reset", duration_ms=duration_ms, sample_mem=True
                )
            )
            time.sleep(0.05)
        fast_summary = summarize_repeats(fast_runs)

        end_ok_socks = _batch_healthz(accepted_socks, timeout_s=2.0)

        mem_delta = max(0, with_idle_mem["footprint_bytes"] - before_idle_mem["footprint_bytes"])
        per_idle_bytes = mem_delta / len(accepted_socks) if accepted_socks else 0.0

        passed = (
            len(accepted_socks) == idle_count
            and len(end_ok_socks) == idle_count
            and _fast_within_tolerance(fast_summary, baseline)
        )

        return {
            "baseline": baseline,
            "idle_target": idle_count,
            "idle_accepted": len(accepted_socks),
            "idle_answered_end": len(end_ok_socks),
            "mem_before_idle": before_idle_mem["footprint_bytes"],
            "mem_with_idle": with_idle_mem["footprint_bytes"],
            "mem_per_idle_bytes": per_idle_bytes,
            "fast": fast_summary,
            "passed": passed,
        }
    finally:
        for s in idle_socks:
            _close_reset(s)
        stop_proc(proc)


def _socket_unread_bytes(sock):
    buf = struct.pack("i", 0)
    try:
        res = fcntl.ioctl(sock.fileno(), termios.FIONREAD, buf)
        return struct.unpack("i", res)[0]
    except OSError:
        return 0


def run_slow_readers_test(bins, server_key="health", threads=4, slow_count=100, warmup_ms=300, duration_ms=700, repeats=3):
    baseline = measure_server_mode(
        bins, server_key, threads, mode="new", close_mode="reset", clients=64, warmup_ms=warmup_ms, duration_ms=duration_ms, repeats=repeats
    )

    proc, port = start_server(bins[server_key], threads)
    slow_socks = []
    try:
        maybe_warmup(bins["load"], port, proc.pid, 64, "new", warmup_ms)

        # 4 pipelined GET /big requests = 4 MiB response per slow reader
        req = b"GET /big HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n" * 4
        expected_bytes = 4 * 1024 * 1024

        sel = selectors.DefaultSelector()
        state = {}
        for _ in range(slow_count):
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                s.setblocking(False)
                connected = False
                try:
                    s.connect(("127.0.0.1", port))
                    connected = True
                except BlockingIOError:
                    pass
                slow_socks.append(s)
                state[s] = {"connected": connected, "sent": False, "w": bytearray(req)}
                sel.register(s, selectors.EVENT_WRITE)
            except OSError:
                _close_reset(s)

        send_deadline = time.monotonic() + 1.0
        while sel.get_map() and time.monotonic() < send_deadline:
            for key, _mask in sel.select(timeout=0.05):
                s = key.fileobj
                st = state[s]
                if not st["connected"]:
                    try:
                        if s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) != 0:
                            sel.unregister(s)
                            continue
                        st["connected"] = True
                    except OSError:
                        sel.unregister(s)
                        continue
                try:
                    n = s.send(st["w"])
                    del st["w"][:n]
                    if not st["w"]:
                        st["sent"] = True
                        sel.unregister(s)
                except BlockingIOError:
                    pass
                except OSError:
                    try:
                        sel.unregister(s)
                    except Exception:
                        pass
        sel.close()

        connected_socks = [s for s in slow_socks if state[s]["connected"]]
        sent_socks = [s for s in slow_socks if state[s]["sent"]]

        # Give server a moment to start writing and hit TCP backpressure
        time.sleep(0.15)

        fast_runs = []
        for _ in range(repeats):
            fast_runs.append(
                run_load_once(
                    bins["load"], port, proc.pid, clients=64, mode="new", close_mode="reset", duration_ms=duration_ms, sample_mem=True
                )
            )
            time.sleep(0.05)
        fast_summary = summarize_repeats(fast_runs)

        # Verify slow readers still have unsent bytes at the end
        with_buffered = 0
        still_sending = 0
        for s in sent_socks:
            unread = _socket_unread_bytes(s)
            if unread > 0:
                with_buffered += 1
            if unread > 0 and unread < expected_bytes:
                total_read = 0
                drain_end = time.monotonic() + 0.05
                while time.monotonic() < drain_end and total_read <= unread + 65536:
                    try:
                        chunk = s.recv(65536)
                        if not chunk:
                            break
                        total_read += len(chunk)
                    except BlockingIOError:
                        time.sleep(0.005)
                    except OSError:
                        break
                if total_read > unread:
                    still_sending += 1

        passed = still_sending == slow_count and _fast_within_tolerance(fast_summary, baseline)
        return {
            "baseline": baseline,
            "slow_target": slow_count,
            "slow_connected": len(connected_socks),
            "slow_sent": len(sent_socks),
            "slow_with_buffered_data": with_buffered,
            "slow_confirmed_unsent_at_end": still_sending,
            "fast": fast_summary,
            "passed": passed,
        }
    finally:
        for s in slow_socks:
            _close_reset(s)
        stop_proc(proc)


def run_memory_and_leak_checks(bins, threads=4, rounds=5, conns_per_round=200000):
    print(f"Running {rounds} growth rounds of {conns_per_round:,} mixed connections...", flush=True)
    proc, port = start_server(bins["health"], threads)
    round_stats = []
    leaks_result = {"available": False, "passed": None, "summary": "not available on this OS"}
    try:
        maybe_warmup(bins["load"], port, proc.pid, 64, "new", 300)
        time.sleep(1.0)
        start_stat = stat_pid(bins["load"], proc.pid)

        per_client = max(1, conns_per_round // 64)
        expected_ops = per_client * 64
        for rnd in range(1, rounds + 1):
            r = run_load_once(
                bins["load"],
                port,
                proc.pid,
                clients=64,
                mode="mixed",
                close_mode="reset",
                duration_ms=0,
                max_conns=per_client,
                timeout_ms=120000,
                no_latencies=True,
                sample_mem=False,
            )
            time.sleep(2.0)
            st = stat_pid(bins["load"], proc.pid)
            round_ok = (not r.get("timed_out")) and r["total_ops"] == expected_ops and r["errors"] == 0
            round_stats.append(
                {
                    "round": rnd,
                    "ops": r["total_ops"],
                    "answers": r["answers"],
                    "errors": r["errors"],
                    "ok": round_ok,
                    "stat": st,
                }
            )
            print(
                f"  round {rnd}: ops={r['total_ops']} errors={r['errors']} footprint={st['footprint_bytes']//1024} KiB "
                f"rss={st['rss_bytes']//1024} KiB threads={st['threads']} sockets={st['sockets']}",
                flush=True,
            )

        if platform.system() == "Darwin" and shutil.which("leaks"):
            lk = subprocess.run(["leaks", str(proc.pid)], capture_output=True, text=True, timeout=60)
            out_lines = [l.strip() for l in lk.stdout.splitlines() if "leaks for" in l.lower()]
            if not out_lines:
                out_lines = [l.strip() for l in lk.stdout.splitlines() if "leak" in l.lower()]
            summary = out_lines[-1] if out_lines else f"exit={lk.returncode}"
            leaks_result = {
                "available": True,
                "passed": lk.returncode == 0,
                "summary": summary,
            }
    finally:
        stop_proc(proc)

    # Steady-state 0 allocs with --mem-hooks
    print("Running --mem-hooks steady-state allocation check...", flush=True)
    hooks_proc, hooks_port = start_server(bins["health_hooks"], threads, extra_args=["--alloc-check", "64"])
    try:
        hooks_load = run_load_once(
            bins["load"],
            hooks_port,
            hooks_proc.pid,
            clients=4,
            mode="new",
            close_mode="reset",
            duration_ms=0,
            max_conns=100,
            timeout_ms=30000,
            no_latencies=True,
            sample_mem=False,
        )
    finally:
        hooks_stderr = stop_proc(hooks_proc)
    hooks_armed = "ALLOC_CHECK_ARMED" in hooks_stderr
    steady_heap = hooks_stderr.count("STEADY_HEAP_ALLOC")
    steady_arena = hooks_stderr.count("STEADY_ARENA_ALLOC")
    steady_workload_ok = (not hooks_load.get("timed_out")) and hooks_load["answers"] == 400 and hooks_load["errors"] == 0

    # Shutdown balance with --mem-profile=summary
    print("Running --mem-profile=summary shutdown check...", flush=True)
    prof_proc, prof_port = start_server(bins["health_prof"], threads)
    try:
        prof_load = run_load_once(
            bins["load"],
            prof_port,
            prof_proc.pid,
            clients=4,
            mode="mixed",
            close_mode="reset",
            duration_ms=0,
            max_conns=100,
            timeout_ms=30000,
            no_latencies=True,
            sample_mem=False,
        )
    finally:
        prof_stderr = stop_proc(prof_proc)

    prof_counts = {}
    for m in re.finditer(r"^(heap alloc|heap free|arena create|arena alloc|arena destroy)\s+(\d+)\s+(\d+)", prof_stderr, re.M):
        prof_counts[m.group(1)] = (int(m.group(2)), int(m.group(3)))

    prof_workload_ok = (not prof_load.get("timed_out")) and prof_load["total_ops"] == 400 and prof_load["errors"] == 0
    heap_balanced = (
        "heap alloc" in prof_counts
        and "heap free" in prof_counts
        and prof_counts["heap alloc"] == prof_counts["heap free"]
    )
    arena_balanced = (
        "arena create" in prof_counts
        and "arena destroy" in prof_counts
        and prof_counts["arena create"][0] == prof_counts["arena destroy"][0]
    )

    r2_fp = round_stats[1]["stat"]["footprint_bytes"] if len(round_stats) >= 2 else 0
    r_last_fp = round_stats[-1]["stat"]["footprint_bytes"] if round_stats else 0
    growth_bytes = r_last_fp - r2_fp
    rounds_ok = all(r["ok"] for r in round_stats)
    growth_ok = rounds_ok and growth_bytes <= 64 * 1024
    sockets_ok = all(r["stat"]["sockets"] == start_stat["sockets"] for r in round_stats)
    threads_ok = all(r["stat"]["threads"] == start_stat["threads"] for r in round_stats)

    return {
        "start_stat": start_stat,
        "rounds": round_stats,
        "rounds_ok": rounds_ok,
        "growth_r2_to_end_bytes": growth_bytes,
        "growth_ok": growth_ok,
        "sockets_ok": sockets_ok,
        "threads_ok": threads_ok,
        "hooks_armed": hooks_armed,
        "steady_heap_allocs": steady_heap,
        "steady_arena_allocs": steady_arena,
        "steady_ok": hooks_armed and steady_workload_ok and steady_heap == 0 and steady_arena == 0,
        "prof_counts": prof_counts,
        "prof_ok": prof_workload_ok and heap_balanced and arena_balanced,
        "leaks": leaks_result,
    }


def fmt_kib(b):
    if b >= 1024 * 1024:
        return f"{b / (1024 * 1024):.2f} MiB"
    return f"{b / 1024:.0f} KiB"


def fmt_us(us):
    if us >= 1000:
        return f"{us / 1000.0:.2f} ms"
    return f"{us:.0f} µs"


def fmt_rps(rps):
    return f"{rps:,.0f}/s"


def get_machine_info():
    sys_name = platform.system()
    arch = platform.machine()
    cpu = platform.processor() or arch
    cores = os.cpu_count() or 1
    perf_str = f"{cores} cores"
    if sys_name == "Darwin":
        try:
            cpu = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
            p_cores = subprocess.check_output(["sysctl", "-n", "hw.perflevel0.logicalcpu"], text=True).strip()
            e_cores = subprocess.check_output(["sysctl", "-n", "hw.perflevel1.logicalcpu"], text=True).strip()
            perf_str = f"{p_cores} fast and {e_cores} slow cores"
        except Exception:
            pass
    elif sys_name == "Linux":
        try:
            with open("/proc/cpuinfo") as f:
                for line in f:
                    if line.startswith("model name"):
                        cpu = line.split(":", 1)[1].strip()
                        break
        except Exception:
            pass
    try:
        commit = subprocess.check_output(["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, text=True).strip()
    except Exception:
        commit = "unknown"
    mem_label = "phys_footprint" if sys_name == "Darwin" else "Pss"
    slug = f"{sys_name.lower()}-{arch.lower()}-{commit}"
    return {
        "os": sys_name,
        "os_release": platform.release(),
        "arch": arch,
        "cpu": cpu,
        "cores_desc": perf_str,
        "commit": commit,
        "mem_label": mem_label,
        "slug": slug,
    }


def _fmt_core_tables(lines, info, data):
    mem_lbl = info["mem_label"]
    lines.append("## New connections (reset close)")
    lines.append("")
    lines.append(
        "| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Err / Unfin | Best / Worst | Server CPU (main) | Tool CPU | CPU/conn | Peak mem (RSS) | Reference |"
    )
    lines.append("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    for th in data["threads"]:
        h = data["new_health"][th]
        r = data["new_ref"][th]
        lines.append(
            f"| {th} | {fmt_rps(h['rps'])} | {h['rps_min']:,.0f}–{h['rps_max']:,.0f} "
            f"| {fmt_us(h['p50_us'])} | {fmt_us(h['p99_us'])} | {fmt_us(h['p999_us'])} "
            f"| {h['errors']} / {h['unfinished']} | {h['best_client']} / {h['worst_client']} "
            f"| {h['server_cpu_cores']:.2f} ({h['main_cpu_cores']:.2f}) | {h['tool_cpu_cores']:.2f} "
            f"| {h['cpu_us_per_ans']:.1f} µs "
            f"| {fmt_kib(h['peak_footprint_bytes'])} ({fmt_kib(h['peak_rss_bytes'])}) "
            f"| {fmt_rps(r['rps'])}, {r['cpu_us_per_ans']:.1f} µs |"
        )
    lines.append("")

    lines.append("## Idle memory (after warm-up)")
    lines.append("")
    lines.append(f"| Threads | Tinfold `{mem_lbl}` | Tinfold RSS | Reference `{mem_lbl}` | Reference RSS |")
    lines.append("| --- | --- | --- | --- | --- |")
    idle_fps = []
    for th in data["threads"]:
        hs = data["new_health"][th]["idle_stat"]
        rs = data["new_ref"][th]["idle_stat"]
        idle_fps.append((th, hs["footprint_bytes"]))
        lines.append(
            f"| {th} | {fmt_kib(hs['footprint_bytes'])} | {fmt_kib(hs['rss_bytes'])} "
            f"| {fmt_kib(rs['footprint_bytes'])} | {fmt_kib(rs['rss_bytes'])} |"
        )
    if len(idle_fps) >= 2:
        t0, m0 = idle_fps[0]
        t1, m1 = idle_fps[-1]
        per_th = (m1 - m0) / (t1 - t0) if t1 > t0 else 0
        lines.append("")
        lines.append(f"Estimated Tinfold cost per thread ({t0} → {t1}): **{per_th / 1024:.1f} KiB/thread**.")
    lines.append("")

    lines.append("## Kept connections (64 clients)")
    lines.append("")
    lines.append(
        "| Threads | Tinfold | Spread | p50 | p99 | p99.9 | Err / Unfin | Best / Worst (0-ans) | Server CPU (main) | Tool CPU | CPU/req | Peak mem (RSS) | Reference |"
    )
    lines.append("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
    for th in data["threads"]:
        h = data["ka_health"][th]
        r = data["ka_ref"][th]
        lines.append(
            f"| {th} | {fmt_rps(h['rps'])} | {h['rps_min']:,.0f}–{h['rps_max']:,.0f} "
            f"| {fmt_us(h['p50_us'])} | {fmt_us(h['p99_us'])} | {fmt_us(h['p999_us'])} "
            f"| {h['errors']} / {h['unfinished']} | {h['best_client']} / {h['worst_client']} ({h['zero_clients']}) "
            f"| {h['server_cpu_cores']:.2f} ({h['main_cpu_cores']:.2f}) | {h['tool_cpu_cores']:.2f} "
            f"| {h['cpu_us_per_ans']:.1f} µs "
            f"| {fmt_kib(h['peak_footprint_bytes'])} ({fmt_kib(h['peak_rss_bytes'])}) "
            f"| {fmt_rps(r['rps'])}, {r['zero_clients']} zero |"
        )
    lines.append("")


def _fmt_contention_and_leaks(lines, info, data):
    mem_lbl = info["mem_label"]
    if "two_tool" in data:
        tt = data["two_tool"]
        lines.append("## Load tool scaling (4 threads, new connections)")
        lines.append("")
        for st in tt["steps"]:
            lines.append(
                f"- **{st['tools']} tool(s) ({st['tools']} × {st['clients_per_tool']} clients):** "
                f"{fmt_rps(st['rps'])} (spread {st['spread'][0]:,.0f}–{st['spread'][1]:,.0f})"
            )
        if not tt["two_tools_higher"]:
            lines.append("- Two overlapping tools did not exceed one tool by more than 5% (both share this machine).")
        lines.append("")

    if "close_cmp" in data:
        cc = data["close_cmp"]
        lines.append("## Normal vs reset closing (4 threads, 5,120 connections)")
        lines.append("")
        lines.append("| Server | Closing | Connections/s | p50 | p99 | p99.9 | Err / Unfin | Best / Worst | CPU/conn | Peak mem (RSS) |")
        lines.append("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
        for srv_label, key in [("Tinfold", "health"), ("Reference", "ref")]:
            for cm in ("normal", "reset"):
                r = cc[f"{key}_{cm}"]
                rps_str = fmt_rps(r["rps"]) + (" (TIMED OUT)" if r.get("timed_out") else "")
                lines.append(
                    f"| {srv_label} | {cm} | {rps_str} | {fmt_us(r['p50_us'])} "
                    f"| {fmt_us(r['p99_us'])} | {fmt_us(r['p999_us'])} | {r['errors']} / {r['unfinished']} "
                    f"| {r['best_client']} / {r['worst_client']} | {r['cpu_us_per_ans']:.1f} µs "
                    f"| {fmt_kib(r['peak_footprint_bytes'])} ({fmt_kib(r['peak_rss_bytes'])}) |"
                )
        lines.append("")

    if "idle_test" in data:
        it = data["idle_test"]
        fr = it["fast"]
        bl = it["baseline"]
        lines.append("## Idle clients (4 threads, 64 fast + 1,000 idle)")
        lines.append("")
        lines.append(f"- **Baseline (64 fast alone):** {fmt_rps(bl['rps'])}, p50 {fmt_us(bl['p50_us'])}, p99 {fmt_us(bl['p99_us'])}, errors {bl['errors']}")
        lines.append(
            f"- **Idle accepted initially:** {it['idle_accepted']} / {it['idle_target']}; "
            f"**answered at end without reconnecting:** {it['idle_answered_end']} / {it['idle_target']}"
        )
        lines.append(
            f"- **Fast clients alongside idle:** {fmt_rps(fr['rps'])} (spread {fr['rps_min']:,.0f}–{fr['rps_max']:,.0f}), "
            f"p50 {fmt_us(fr['p50_us'])}, p99 {fmt_us(fr['p99_us'])}, p99.9 {fmt_us(fr['p999_us'])}, "
            f"errors {fr['errors']}, unfinished {fr['unfinished']}, best/worst {fr['best_client']}/{fr['worst_client']} ({fr['zero_clients']} zero), "
            f"CPU/ans {fr['cpu_us_per_ans']:.1f} µs, peak mem {fmt_kib(fr['peak_footprint_bytes'])} ({fmt_kib(fr['peak_rss_bytes'])})"
        )
        lines.append(
            f"- **Memory delta with idle:** {fmt_kib(it['mem_before_idle'])} → {fmt_kib(it['mem_with_idle'])} "
            f"({it['mem_per_idle_bytes']:.0f} B per accepted idle conn)"
        )
        lines.append(f"- **Pass:** {'PASS' if it['passed'] else 'FAIL'}")
        lines.append("")

    if "slow_test" in data:
        st = data["slow_test"]
        fr = st["fast"]
        bl = st["baseline"]
        lines.append("## Slow readers (4 threads, 64 fast + 100 slow reading `/big`)")
        lines.append("")
        lines.append(f"- **Baseline (64 fast alone):** {fmt_rps(bl['rps'])}, p50 {fmt_us(bl['p50_us'])}, p99 {fmt_us(bl['p99_us'])}, errors {bl['errors']}")
        lines.append(
            f"- **Slow readers connected / sent:** {st['slow_connected']} / {st['slow_sent']} (of {st['slow_target']}); "
            f"**buffered data:** {st['slow_with_buffered_data']}; "
            f"**confirmed unsent bytes at end:** {st['slow_confirmed_unsent_at_end']}"
        )
        lines.append(
            f"- **Fast clients alongside slow readers:** {fmt_rps(fr['rps'])} (spread {fr['rps_min']:,.0f}–{fr['rps_max']:,.0f}), "
            f"p50 {fmt_us(fr['p50_us'])}, p99 {fmt_us(fr['p99_us'])}, p99.9 {fmt_us(fr['p999_us'])}, "
            f"errors {fr['errors']}, unfinished {fr['unfinished']}, best/worst {fr['best_client']}/{fr['worst_client']} ({fr['zero_clients']} zero), "
            f"CPU/ans {fr['cpu_us_per_ans']:.1f} µs, peak mem {fmt_kib(fr['peak_footprint_bytes'])} ({fmt_kib(fr['peak_rss_bytes'])})"
        )
        lines.append(f"- **Pass:** {'PASS' if st['passed'] else 'FAIL'}")
        lines.append("")

    if "leaks" in data:
        lk = data["leaks"]
        ss = lk["start_stat"]
        lines.append("## Memory and leaks (Tinfold, 4 threads)")
        lines.append("")
        lines.append(
            f"- **Start (after warm-up):** `{mem_lbl}` {fmt_kib(ss['footprint_bytes'])}, "
            f"RSS {fmt_kib(ss['rss_bytes'])}, threads {ss['threads']}, sockets {ss['sockets']}"
        )
        lines.append("")
        lines.append(f"| Round | Mixed conns | Good answers | Errors | `{mem_lbl}` | RSS | Threads | Sockets |")
        lines.append("| --- | --- | --- | --- | --- | --- | --- | --- |")
        for r in lk["rounds"]:
            st = r["stat"]
            lines.append(
                f"| {r['round']} | {r['ops']:,} | {r['answers']:,} | {r['errors']} "
                f"| {fmt_kib(st['footprint_bytes'])} | {fmt_kib(st['rss_bytes'])} "
                f"| {st['threads']} | {st['sockets']} |"
            )
        lines.append("")
        lines.append(
            f"- **Growth (round 2 → {len(lk['rounds'])}):** {lk['growth_r2_to_end_bytes'] / 1024:+.1f} KiB "
            f"({'PASS' if lk['growth_ok'] else 'FAIL'})"
        )
        lines.append(f"- **Threads and sockets returned to start:** {'PASS' if (lk['threads_ok'] and lk['sockets_ok']) else 'FAIL'}")
        lines.append(
            f"- **Allocations (`--mem-hooks`, steady state):** armed={lk['hooks_armed']}, "
            f"heap={lk['steady_heap_allocs']}, arena={lk['steady_arena_allocs']} ({'PASS' if lk['steady_ok'] else 'FAIL'})"
        )
        pc = lk["prof_counts"]
        ha = pc.get("heap alloc", (0, 0))
        hf = pc.get("heap free", (0, 0))
        ac = pc.get("arena create", (0, 0))
        ad = pc.get("arena destroy", (0, 0))
        lines.append(
            f"- **Shutdown balance (`--mem-profile=summary`):** heap alloc/free {ha[0]}/{hf[0]} ({ha[1]}/{hf[1]} B), "
            f"arena create/destroy {ac[0]}/{ad[0]} ({'PASS' if lk['prof_ok'] else 'FAIL'})"
        )
        sys_lk = lk["leaks"]
        if sys_lk["available"]:
            lines.append(f"- **System `leaks`:** {sys_lk['summary']} ({'PASS' if sys_lk['passed'] else 'FAIL'})")
        else:
            lines.append(f"- **System `leaks`:** {sys_lk['summary']}")
        lines.append("")


def format_report(info, data, args):
    mem_lbl = info["mem_label"]
    lines = [
        f"# HTTP benchmark results ({info['slug']})",
        "",
        f"- **Machine:** {info['cpu']} ({info['cores_desc']}), {info['os']} {info['os_release']} ({info['arch']})",
        f"- **Commit:** `{info['commit']}`",
        f"- **Mode:** {'quick' if args.quick else 'full'} (warmup {args.warmup_ms} ms, {args.repeats} × {args.duration_ms} ms per row, 64 clients)",
        f"- **Memory metric:** `{mem_lbl}` (with RSS in parentheses)",
        "",
    ]
    _fmt_core_tables(lines, info, data)
    _fmt_contention_and_leaks(lines, info, data)
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description="Run Tinfold HTTP performance benchmark.")
    ap.add_argument("--quick", action="store_true", help="Run new & kept connections for 1 and 4 threads (~15s)")
    ap.add_argument("--skip-leaks", action="store_true", help="Skip the 5x200k growth/leak rounds")
    ap.add_argument("--compiler", help="Path to tinfold compiler binary")
    ap.add_argument("--warmup-ms", type=int, default=300)
    ap.add_argument("--duration-ms", type=int, default=700)
    ap.add_argument("--repeats", type=int, default=3)
    ap.add_argument("--out", help="Output report path (default: benchmarks/http/results/<machine>-<commit>.md)")
    args = ap.parse_args()

    if args.warmup_ms < 0:
        raise SystemExit("error: --warmup-ms must be >= 0")
    if args.duration_ms <= 0:
        raise SystemExit("error: --duration-ms must be > 0")
    if args.repeats < 1:
        raise SystemExit("error: --repeats must be >= 1")

    compiler = find_tinfold_compiler(args.compiler)
    need_mem = not args.quick and not args.skip_leaks
    bins = build_binaries(compiler, need_mem_builds=need_mem)
    info = get_machine_info()

    threads_list = [1, 4] if args.quick else [1, 2, 4, 8]
    data = {
        "threads": threads_list,
        "new_health": {},
        "new_ref": {},
        "ka_health": {},
        "ka_ref": {},
    }

    for th in threads_list:
        print(f"Measuring new connections ({th} threads)...", flush=True)
        data["new_health"][th] = measure_server_mode(
            bins, "health", th, mode="new", close_mode="reset", warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )
        data["new_ref"][th] = measure_server_mode(
            bins, "reference", th, mode="new", close_mode="reset", warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )

    for th in threads_list:
        print(f"Measuring kept connections ({th} threads)...", flush=True)
        data["ka_health"][th] = measure_server_mode(
            bins, "health", th, mode="keepalive", close_mode="reset", warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )
        data["ka_ref"][th] = measure_server_mode(
            bins, "reference", th, mode="keepalive", close_mode="reset", warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )

    if not args.quick:
        print("Measuring 1 vs 2 overlapping load tools (4 threads)...", flush=True)
        data["two_tool"] = run_two_tool_comparison(
            bins, threads=4, warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )

        print("Measuring normal vs reset closing (4 threads, 5,120 connections)...", flush=True)
        close_cmp = {}
        for key, srv_key in [("health", "health"), ("ref", "reference")]:
            close_cmp[f"{key}_reset"] = measure_server_mode(
                bins, srv_key, 4, mode="new", close_mode="reset", clients=64, warmup_ms=args.warmup_ms, duration_ms=0, repeats=args.repeats, max_conns=80
            )
            close_cmp[f"{key}_normal"] = measure_server_mode(
                bins, srv_key, 4, mode="new", close_mode="normal", clients=64, warmup_ms=args.warmup_ms, duration_ms=0, repeats=1, max_conns=80
            )
        data["close_cmp"] = close_cmp

        print("Measuring idle clients (4 threads, 64 fast + 1,000 idle)...", flush=True)
        data["idle_test"] = run_idle_clients_test(
            bins, "health", threads=4, idle_count=1000, warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )

        print("Measuring slow readers (4 threads, 64 fast + 100 slow)...", flush=True)
        data["slow_test"] = run_slow_readers_test(
            bins, "health", threads=4, slow_count=100, warmup_ms=args.warmup_ms, duration_ms=args.duration_ms, repeats=args.repeats
        )

        if not args.skip_leaks:
            data["leaks"] = run_memory_and_leak_checks(bins, threads=4, rounds=5, conns_per_round=200000)

    report = format_report(info, data, args)

    if args.out:
        out_path = Path(args.out)
    else:
        RESULTS_DIR.mkdir(parents=True, exist_ok=True)
        suffix = "-quick" if args.quick else ""
        out_path = RESULTS_DIR / f"{info['slug']}{suffix}.md"

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(report, encoding="utf-8")
    print(f"\nReport written to {out_path}\n", flush=True)
    print(report)


if __name__ == "__main__":
    main()
