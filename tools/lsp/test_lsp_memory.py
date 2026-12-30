#!/usr/bin/env python3
"""Realistic Zed-like LSP workload simulation and memory profiler test.

Runs a multi-file LSP session (open, documentSymbol, hover, completion, edit,
debounced Tier-2 diagnostics, save, close, shutdown) against both:
  1. A `--mem-profile=trace` binary to inspect exact live peak, per-arena peaks,
     cumulative arena churn, and leak-freeness (0 bytes live at exit).
  2. An uninstrumented `--release` binary to measure real macOS `vmmap` peak
     physical footprint and idle physical footprint.
"""

import argparse
import json
import os
import select
import struct
import subprocess
import sys
import tempfile
import time
from collections import defaultdict
from pathlib import Path

WORKLOAD_FILES = [
    "compiler/src/main.tin",
    "compiler/src/ide/analyze.tin",
    "tools/lsp/main.tin",
    "tools/lsp/diagnostics.tin",
]


class LspSession:
    def __init__(self, binary: str, env: dict[str, str]):
        self.proc = subprocess.Popen(
            [binary],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        self.next_id = 1
        self.rx_buf = bytearray()
        self.notifications: list[dict] = []

    def send(self, msg: dict):
        body = json.dumps(msg).encode("utf-8")
        header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
        assert self.proc.stdin is not None
        self.proc.stdin.write(header + body)
        self.proc.stdin.flush()

    def _read_message(self, timeout: float = 60.0) -> dict:
        assert self.proc.stdout is not None
        fd = self.proc.stdout.fileno()
        deadline = time.monotonic() + timeout
        while True:
            sep = self.rx_buf.find(b"\r\n\r\n")
            if sep != -1:
                headers = self.rx_buf[:sep].decode("ascii", errors="replace")
                content_len = None
                for line in headers.split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        content_len = int(line.split(":", 1)[1].strip())
                        break
                assert content_len is not None, f"Missing Content-Length: {headers!r}"
                body_start = sep + 4
                if len(self.rx_buf) >= body_start + content_len:
                    body = bytes(self.rx_buf[body_start : body_start + content_len])
                    del self.rx_buf[: body_start + content_len]
                    return json.loads(body.decode("utf-8"))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Timed out waiting for LSP message")
            r, _, _ = select.select([fd], [], [], remaining)
            if not r:
                continue
            chunk = os.read(fd, 65536)
            if not chunk:
                err = self.proc.stderr.read().decode("utf-8", errors="replace") if self.proc.stderr else ""
                raise EOFError(f"LSP stdout closed unexpectedly. stderr={err!r}")
            self.rx_buf.extend(chunk)

    def request(self, method: str, params: dict | None, timeout: float = 60.0):
        req_id = self.next_id
        self.next_id += 1
        t0 = time.perf_counter()
        self.send({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        while True:
            msg = self._read_message(timeout=timeout)
            if msg.get("id") == req_id:
                if "error" in msg:
                    raise AssertionError(f"RPC error for {method}: {msg['error']}")
                return msg.get("result"), (time.perf_counter() - t0) * 1000.0
            self.notifications.append(msg)

    def notify(self, method: str, params: dict | None):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_diagnostics(self, uri: str, timeout: float = 30.0) -> list[dict]:
        for idx, n in enumerate(self.notifications):
            if n.get("method") == "textDocument/publishDiagnostics":
                p = n.get("params", {})
                if p.get("uri") == uri:
                    self.notifications.pop(idx)
                    return p["diagnostics"]
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"Timed out waiting for diagnostics for {uri}")
            msg = self._read_message(timeout=rem)
            if msg.get("method") == "textDocument/publishDiagnostics":
                p = msg.get("params", {})
                if p.get("uri") == uri:
                    return p["diagnostics"]
            self.notifications.append(msg)


def vmmap_footprint_mb(pid: int) -> tuple[float, float]:
    """Returns (current_footprint_mb, peak_footprint_mb) from macOS vmmap."""
    out = subprocess.check_output(["vmmap", "--summary", str(pid)], text=True, stderr=subprocess.DEVNULL)
    cur = peak = 0.0

    def parse_val(s: str) -> float:
        s = s.strip()
        if s.endswith("G"):
            return float(s[:-1]) * 1024.0
        if s.endswith("M"):
            return float(s[:-1])
        if s.endswith("K"):
            return float(s[:-1]) / 1024.0
        return float(s) / (1024.0 * 1024.0)

    for line in out.splitlines():
        if line.startswith("Physical footprint:"):
            cur = parse_val(line.split(":", 1)[1])
        elif line.startswith("Physical footprint (peak):"):
            peak = parse_val(line.split(":", 1)[1])
    return cur, peak


def run_workload(binary: str, repo_root: Path, trace_path: str | None = None) -> dict:
    env = os.environ.copy()
    if trace_path:
        env["TINFOLD_MEM_TRACE"] = trace_path
        env["TINFOLD_MEM_TRACE_LIVE"] = "1"
    sess = LspSession(binary, env)
    t_start = time.perf_counter()

    capabilities = sess.request("initialize", {"rootUri": repo_root.as_uri(), "capabilities": {}})[0]["capabilities"]
    sess.notify("initialized", {})

    opened: list[tuple[str, str]] = []
    timings: list[tuple[str, float]] = []

    # 1. Open all workload files and request documentSymbol on each (typical Zed tab open)
    for rel in WORKLOAD_FILES:
        path = repo_root / rel
        text = path.read_text(encoding="utf-8")
        uri = path.as_uri()
        opened.append((uri, text))
        sess.notify("textDocument/didOpen", {
            "textDocument": {"uri": uri, "languageId": "tinfold", "version": 1, "text": text}
        })
        syms, ms = sess.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
        assert isinstance(syms, list) and len(syms) > 0, f"Expected symbols for {rel}"
        timings.append((f"open+sym {rel}", ms))

    # 2. Hover + completion in tools/lsp/main.tin
    lsp_uri, lsp_text = opened[2]
    _, hover_ms = sess.request("textDocument/hover", {
        "textDocument": {"uri": lsp_uri},
        "position": {"line": 73, "character": 20},
    })
    timings.append(("hover tools/lsp/main.tin", hover_ms))

    _, comp_ms = sess.request("textDocument/completion", {
        "textDocument": {"uri": lsp_uri},
        "position": {"line": 73, "character": 25},
    })
    timings.append(("completion tools/lsp/main.tin", comp_ms))

    # 3. Simulate a small edit (insert a comment line) + wait for debounced Tier-2
    edited_text = "// simulated edit\n" + lsp_text
    sess.notifications.clear()
    sess.notify("textDocument/didChange", {
        "textDocument": {"uri": lsp_uri, "version": 2},
        "contentChanges": [{"text": edited_text}],
    })
    # Tier-1 arrives immediately, then Tier-2 after 100ms debounce
    t_edit = time.perf_counter()
    sess.wait_diagnostics(lsp_uri)  # Tier-1
    sess.wait_diagnostics(lsp_uri)  # Tier-2
    timings.append(("edit->tier2 tools/lsp/main.tin", (time.perf_counter() - t_edit) * 1000.0))

    # 4. Revert edit and save
    sess.notify("textDocument/didChange", {
        "textDocument": {"uri": lsp_uri, "version": 3},
        "contentChanges": [{"text": lsp_text}],
    })
    sess.notify("textDocument/didSave", {"textDocument": {"uri": lsp_uri}, "text": lsp_text})
    # Ensure save Tier-2 completes by sending a lightweight hover
    _, save_ms = sess.request("textDocument/hover", {
        "textDocument": {"uri": lsp_uri},
        "position": {"line": 73, "character": 20},
    })
    timings.append(("save+hover tools/lsp/main.tin", save_ms))

    # 4b. Search the whole root, and rename in it.
    checker = repo_root / "compiler/src/check/lookup.tin"
    text = checker.read_text(encoding="utf-8")
    before = text[: text.index("find_nominal(")]
    place = {"line": before.count("\n"), "character": len(before.rpartition("\n")[2])}
    sess.notify("textDocument/didOpen", {
        "textDocument": {"uri": checker.as_uri(), "languageId": "tinfold", "version": 1, "text": text}})
    if "workspaceSymbolProvider" in capabilities:
        _, symbols_ms = sess.request("workspace/symbol", {"query": "check"})
        timings.append(("symbols of the root", symbols_ms))
        _, rename_ms = sess.request("textDocument/rename", {
            "textDocument": {"uri": checker.as_uri()}, "position": place, "newName": "find_by_kind"}, timeout=300)
        timings.append(("rename find_nominal", rename_ms))
    _, references_ms = sess.request("textDocument/references", {
        "textDocument": {"uri": checker.as_uri()}, "position": place, "context": {"includeDeclaration": True}}, timeout=300)
    timings.append(("references find_nominal", references_ms))

    cur_mb, peak_mb = vmmap_footprint_mb(sess.proc.pid)

    # 5. Close two files and shut down cleanly
    for uri, _ in opened[:2]:
        sess.notify("textDocument/didClose", {"textDocument": {"uri": uri}})

    sess.request("shutdown", None)
    sess.notify("exit", None)
    _, stderr = sess.proc.communicate(timeout=15)
    assert sess.proc.returncode == 0, f"LSP exited with {sess.proc.returncode}: {stderr.decode()}"

    total_ms = (time.perf_counter() - t_start) * 1000.0
    return {
        "total_ms": total_ms,
        "timings": timings,
        "vmmap_cur_mb": cur_mb,
        "vmmap_peak_mb": peak_mb,
    }


def analyze_trace(trace_path: str, repo_root: Path) -> dict:
    prefix = str(repo_root) + "/"
    with open(trace_path, "rb") as f:
        magic = f.read(8)
        assert magic == b"TFMEM002", f"Unexpected trace magic: {magic!r}"
        file_count, site_count = struct.unpack("<QQ", f.read(16))
        files = []
        for _ in range(file_count):
            (flen,) = struct.unpack("<Q", f.read(8))
            p = f.read(flen).decode("utf-8", errors="replace")
            if p.startswith(prefix):
                p = p[len(prefix):]
            files.append(p)
        sites = []
        for _ in range(site_count):
            fidx, packed = struct.unpack("<QQ", f.read(16))
            fname = files[fidx] if fidx < len(files) else f"<file:{fidx}>"
            sites.append(f"{fname}:{packed >> 12}:{packed & 0xFFF}")

        data = f.read()
        n = len(data) // 64
        live_heap: dict[int, tuple[int, str, int]] = {}
        arena_site: dict[int, str] = {}
        arena_chunks: dict[int, int] = defaultdict(int)
        arena_peak: dict[int, int] = defaultdict(int)
        site_peak: dict[str, int] = defaultdict(int)
        site_total_chunks: dict[str, int] = defaultdict(int)
        site_runs: dict[str, int] = defaultdict(int)
        site_total_payload: dict[str, int] = defaultdict(int)

        cur_direct = cur_chunks = 0
        peak_total = peak_direct = peak_chunks = 0
        peak_arenas: dict[str, int] = {}

        for i in range(n):
            seq, ns, alloc_id, arena_id, addr, nbytes, site_idx, op_raw = struct.unpack_from("<8Q", data, i * 64)
            op = op_raw & 0xFF
            if op == 255:
                break
            s = sites[site_idx] if site_idx < len(sites) else f"<site:{site_idx}>"
            if op == 0:
                live_heap[alloc_id] = (nbytes, s, arena_id)
                if arena_id == 0:
                    cur_direct += nbytes
                else:
                    cur_chunks += nbytes
                    arena_chunks[arena_id] += nbytes
                    if arena_chunks[arena_id] > arena_peak[arena_id]:
                        arena_peak[arena_id] = arena_chunks[arena_id]
                tot = cur_direct + cur_chunks
                if tot > peak_total:
                    peak_total = tot
                    peak_direct = cur_direct
                    peak_chunks = cur_chunks
                    snap: dict[str, int] = defaultdict(int)
                    for b, _, aid in live_heap.values():
                        if aid != 0:
                            snap[arena_site.get(aid, "?")] += b
                    peak_arenas = dict(snap)
            elif op == 1:
                prev = live_heap.pop(alloc_id, None)
                if prev:
                    b, _, aid = prev
                    if aid == 0:
                        cur_direct -= b
                    else:
                        cur_chunks -= b
                        arena_chunks[aid] -= b
            elif op == 2:
                lbl = "<thread arena>" if (op_raw & 0x100) else s
                arena_site[arena_id] = lbl
                site_runs[lbl] += 1
            elif op == 3:
                lbl = arena_site.get(arena_id, s)
                site_total_payload[lbl] += nbytes
            elif op == 5:
                lbl = arena_site.get(arena_id, "<unknown>")
                pk = arena_peak.get(arena_id, 0)
                if pk > site_peak[lbl]:
                    site_peak[lbl] = pk
                site_total_chunks[lbl] += pk

    return {
        "events": n,
        "peak_total_mb": peak_total / (1024 * 1024),
        "peak_direct_mb": peak_direct / (1024 * 1024),
        "peak_chunks_mb": peak_chunks / (1024 * 1024),
        "end_live_bytes": cur_direct + cur_chunks,
        "peak_arenas": sorted(peak_arenas.items(), key=lambda x: -x[1]),
        "site_peaks": [
            (s, site_peak[s] / (1024 * 1024), site_total_chunks[s] / (1024 * 1024),
             site_total_payload[s] / (1024 * 1024), site_runs[s])
            for s in sorted(site_peak, key=lambda k: -site_peak[k])[:10]
        ],
    }


def function_edits(binary, count, trace=None):
    """Force a query after each edit so the server cannot coalesce invalidations."""
    env = os.environ.copy()
    if trace:
        env.update(TINFOLD_MEM_TRACE=trace, TINFOLD_MEM_TRACE_LIVE="1")
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder).resolve()
        uri = (root / "main.tin").as_uri()
        sess = LspSession(binary, env)
        try:
            sess.request("initialize", {"rootUri": root.as_uri(), "capabilities": {}})
            sess.notify("initialized", {})
            code = "pub fun probe(n: usize) -> usize { return n + 0; }"
            sess.notify("textDocument/didOpen", {"textDocument": {
                "uri": uri, "version": 1, "languageId": "tinfold", "text": code}})
            params = {"textDocument": {"uri": uri}, "query": "probe",
                      "position": {"line": 0, "character": code.index("n +")}}
            version = 1
            for phase in ("body", "signature"):
                samples = []
                for i in range(count):
                    version += 1
                    text = code if i % 2 else (code.replace("0", "1") if phase == "body"
                                                else code.replace("usize", "u32"))
                    sess.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": version},
                                                         "contentChanges": [{"text": text}]})
                    params["position"]["character"] = text.index("n +")
                    reply, _ = sess.request("tinfold/expressionFunctions", params)
                    assert reply["items"] and reply["items"][0]["name"] == "probe", reply
                    sess.notifications.clear()
                    if not trace and (i + 1) % max(1, count // 5) == 0:
                        samples.append(vmmap_footprint_mb(sess.proc.pid)[0])
                if samples:
                    print(phase, "footprint MiB", samples, flush=True)
                    assert samples[-1] <= samples[1] + 4, samples
            sess.request("shutdown", None)
            sess.notify("exit", None)
            _, err = sess.proc.communicate(timeout=15)
            assert sess.proc.returncode == 0, err
        finally:
            if sess.proc.poll() is None:
                sess.proc.kill()
                sess.proc.wait()


def main():
    ap = argparse.ArgumentParser(description="Simulate LSP workload and profile memory usage.")
    ap.add_argument("--release-bin", required=True, help="Path to uninstrumented release tinfold-lsp")
    ap.add_argument("--trace-bin", required=True, help="Path to --mem-profile=trace tinfold-lsp")
    ap.add_argument("--max-peak-mb", type=float, default=0.0, help="Optional assertion ceiling for peak live MB")
    ap.add_argument("--keep-trace", default="", help="Optional path to save .tfmem trace")
    ap.add_argument("--function-edits", type=int, help="Body and signature edits per phase (use 10000)")
    args = ap.parse_args()

    repo_root = Path(__file__).resolve().parents[2]

    if args.function_edits:
        function_edits(args.release_bin, args.function_edits)
        with tempfile.TemporaryDirectory() as folder:
            trace = str(Path(folder) / "functions.tfmem")
            function_edits(args.trace_bin, min(100, args.function_edits), trace)
            stats = analyze_trace(trace, repo_root)
            print("Live bytes at exit", stats["end_live_bytes"])
            assert stats["end_live_bytes"] == 0
        return

    print("=== 1. Uninstrumented release run ===")
    rel = run_workload(args.release_bin, repo_root)
    for name, ms in rel["timings"]:
        print(f"  {name:40s}: {ms:7.1f} ms")
    print(f"  Total wall time       : {rel['total_ms']:.1f} ms")
    print(f"  vmmap peak footprint  : {rel['vmmap_peak_mb']:.1f} MB")
    print(f"  vmmap end footprint   : {rel['vmmap_cur_mb']:.1f} MB")

    print("\n=== 2. Trace-instrumented run ===")
    if args.keep_trace:
        trace_path = args.keep_trace
        if os.path.exists(trace_path):
            os.remove(trace_path)
        cleanup = False
    else:
        fd, trace_path = tempfile.mkstemp(suffix=".tfmem", prefix="tinfold-lsp-mem-")
        os.close(fd)
        os.remove(trace_path)
        cleanup = True

    try:
        tr_run = run_workload(args.trace_bin, repo_root, trace_path=trace_path)
        stats = analyze_trace(trace_path, repo_root)
        print(f"  Events recorded       : {stats['events']}")
        print(f"  Peak live total       : {stats['peak_total_mb']:.2f} MB "
              f"(direct={stats['peak_direct_mb']:.2f} MB, arena_chunks={stats['peak_chunks_mb']:.2f} MB)")
        print(f"  End-of-run live bytes : {stats['end_live_bytes']} B")
        print("\n  Live arenas AT PEAK:")
        for s, b in stats["peak_arenas"][:8]:
            print(f"    {b / (1024 * 1024):7.2f} MB  {s}")
        print("\n  Top arena sites (single-instance peak | total chunks | total payload | runs):")
        for s, pk, tot, pay, runs in stats["site_peaks"][:10]:
            print(f"    peak {pk:6.2f} MB | chunks {tot:7.2f} MB | payload {pay:7.2f} MB | runs={runs:5d} | {s}")

        assert stats["end_live_bytes"] == 0, f"Memory leak detected: {stats['end_live_bytes']} bytes live at exit"
        if args.max_peak_mb > 0:
            assert stats["peak_total_mb"] <= args.max_peak_mb, (
                f"Peak live memory {stats['peak_total_mb']:.2f} MB exceeded budget {args.max_peak_mb:.2f} MB"
            )
    finally:
        if cleanup and os.path.exists(trace_path):
            os.remove(trace_path)


if __name__ == "__main__":
    main()
