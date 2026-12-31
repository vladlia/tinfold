#!/usr/bin/env python3
"""Real-world stdio JSON-RPC 2.0 benchmark suite for tinfold-lsp."""

import argparse
import json
import os
import select
import statistics
import subprocess
import sys
import time
from pathlib import Path


def get_rss_kb(pid: int) -> int:
    try:
        out = subprocess.check_output(
            ["ps", "-o", "rss=", "-p", str(pid)], stderr=subprocess.DEVNULL
        )
        return int(out.strip())
    except Exception:
        return 0


def percentile(values: list[float], p: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    k = (len(s) - 1) * (p / 100.0)
    f = int(k)
    c = min(f + 1, len(s) - 1)
    if f == c:
        return s[f]
    return s[f] + (s[c] - s[f]) * (k - f)


class BenchClient:
    def __init__(self, binary: str):
        self.proc = subprocess.Popen(
            [binary],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.next_id = 1
        self.rx_buf = bytearray()
        self.notifications: list[dict] = []

    def send(self, msg: dict):
        body = json.dumps(msg).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        assert self.proc.stdin is not None
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def _read_message(self, timeout: float = 30.0) -> dict:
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
                assert content_len is not None, f"Missing Content-Length in {headers!r}"
                body_start = sep + 4
                if len(self.rx_buf) >= body_start + content_len:
                    body = bytes(self.rx_buf[body_start : body_start + content_len])
                    del self.rx_buf[: body_start + content_len]
                    return json.loads(body.decode("utf-8"))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                stderr_out = ""
                if self.proc.poll() is not None and self.proc.stderr is not None:
                    stderr_out = self.proc.stderr.read().decode("utf-8", errors="replace")
                raise TimeoutError(f"Timed out waiting for LSP message. stderr={stderr_out!r}")
            r, _, _ = select.select([fd], [], [], remaining)
            if not r:
                continue
            chunk = os.read(fd, 65536)
            if not chunk:
                stderr_out = ""
                if self.proc.stderr is not None:
                    stderr_out = self.proc.stderr.read().decode("utf-8", errors="replace")
                raise EOFError(f"LSP stdout closed unexpectedly. stderr={stderr_out!r}")
            self.rx_buf.extend(chunk)

    def request(self, method: str, params: dict, timeout: float = 30.0):
        req_id = self.next_id
        self.next_id += 1
        t0 = time.perf_counter()
        self.send({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        while True:
            msg = self._read_message(timeout=timeout)
            if msg.get("id") == req_id:
                elapsed_ms = (time.perf_counter() - t0) * 1000.0
                if "error" in msg:
                    raise AssertionError(f"RPC error for {method}: {msg['error']}")
                return msg["result"], elapsed_ms
            self.notifications.append(msg)

    def notify(self, method: str, params: dict):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def drain_notifications(self):
        self.notifications.clear()

    def wait_diagnostics(self, uri: str, timeout: float = 30.0):
        t0 = time.perf_counter()
        for idx, n in enumerate(self.notifications):
            if n.get("method") == "textDocument/publishDiagnostics":
                p = n.get("params", {})
                if p.get("uri") == uri:
                    self.notifications.pop(idx)
                    return p["diagnostics"], (time.perf_counter() - t0) * 1000.0
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"Timed out waiting for diagnostics for {uri}")
            msg = self._read_message(timeout=rem)
            if msg.get("method") == "textDocument/publishDiagnostics":
                p = msg.get("params", {})
                if p.get("uri") == uri:
                    return p["diagnostics"], (time.perf_counter() - t0) * 1000.0
            self.notifications.append(msg)

    def close(self) -> tuple[int, str]:
        self.request("shutdown", {})
        self.notify("exit", {})
        if self.proc.stdin is not None:
            self.proc.stdin.close()
        _, stderr_bytes = self.proc.communicate(timeout=60)
        rc = self.proc.returncode
        stderr_out = stderr_bytes.decode("utf-8", errors="replace") if stderr_bytes else ""
        return rc, stderr_out


def to_uri(path: Path) -> str:
    return "file://" + str(path.resolve())


def find_pos(text: str, needle: str, offset_in_needle: int = 0) -> tuple[int, int]:
    idx = text.find(needle)
    assert idx != -1, f"Needle not found: {needle!r}"
    pos = idx + offset_in_needle
    line = text.count("\n", 0, pos)
    last_nl = text.rfind("\n", 0, pos)
    col = pos if last_nl == -1 else pos - last_nl - 1
    return line, col


def bench_file(
    client: BenchClient,
    path: Path,
    label: str,
    hover_needle: str,
    def_needle: str,
    dot_needle: str,
    dot_offset: int,
    import_needle: str,
    import_offset: int,
    lex_needle: str,
    tier1_iters: int,
    tier2_iters: int,
    req_iters: int,
) -> dict:
    text = path.read_text(encoding="utf-8")
    uri = to_uri(path)
    version = 1

    # Open document (triggers Tier-1)
    client.drain_notifications()
    t0 = time.perf_counter()
    client.notify(
        "textDocument/didOpen",
        {"textDocument": {"uri": uri, "languageId": "tinfold", "version": version, "text": text}},
    )
    _, _ = client.wait_diagnostics(uri)
    open_tier1_ms = (time.perf_counter() - t0) * 1000.0

    # Tier-1 syntax latency over repeated incremental didChange (toggling a trailing space on line 0)
    first_line_len = len(text.splitlines()[0])
    tier1_times: list[float] = []
    for i in range(tier1_iters):
        version += 1
        if i % 2 == 0:
            rng = {"start": {"line": 0, "character": first_line_len}, "end": {"line": 0, "character": first_line_len}}
            new_text = " "
        else:
            rng = {"start": {"line": 0, "character": first_line_len}, "end": {"line": 0, "character": first_line_len + 1}}
            new_text = ""
        client.drain_notifications()
        t0 = time.perf_counter()
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri, "version": version},
                "contentChanges": [{"range": rng, "text": new_text}],
            },
        )
        client.wait_diagnostics(uri)
        tier1_times.append((time.perf_counter() - t0) * 1000.0)
    # Restore exact original text if odd number of edits
    if tier1_iters % 2 == 1:
        version += 1
        client.drain_notifications()
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri, "version": version},
                "contentChanges": [
                    {
                        "range": {
                            "start": {"line": 0, "character": first_line_len},
                            "end": {"line": 0, "character": first_line_len + 1},
                        },
                        "text": "",
                    }
                ],
            },
        )
        client.wait_diagnostics(uri)

    # Tier-2 semantic + lint latency over repeated didSave
    tier2_times: list[float] = []
    for _ in range(tier2_iters):
        client.drain_notifications()
        t0 = time.perf_counter()
        client.notify("textDocument/didSave", {"textDocument": {"uri": uri}})
        client.wait_diagnostics(uri)
        tier2_times.append((time.perf_counter() - t0) * 1000.0)

    # Hover
    h_line, h_col = find_pos(text, hover_needle)
    hover_times: list[float] = []
    hover_non_null = 0
    for _ in range(req_iters):
        res, ms = client.request(
            "textDocument/hover",
            {"textDocument": {"uri": uri}, "position": {"line": h_line, "character": h_col}},
        )
        hover_times.append(ms)
        if res is not None:
            hover_non_null += 1

    # Definition
    d_line, d_col = find_pos(text, def_needle)
    def_times: list[float] = []
    def_non_null = 0
    for _ in range(req_iters):
        res, ms = client.request(
            "textDocument/definition",
            {"textDocument": {"uri": uri}, "position": {"line": d_line, "character": d_col}},
        )
        def_times.append(ms)
        if res is not None:
            def_non_null += 1

    # DocumentSymbol
    sym_times: list[float] = []
    sym_count = 0
    for _ in range(req_iters):
        res, ms = client.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
        sym_times.append(ms)
        if isinstance(res, list):
            sym_count = len(res)

    # Formatting
    fmt_times: list[float] = []
    for _ in range(min(req_iters, 5)):
        _, ms = client.request(
            "textDocument/formatting",
            {"textDocument": {"uri": uri}, "options": {"tabSize": 4, "insertSpaces": True}},
        )
        fmt_times.append(ms)

    # Completion: import path
    imp_line, imp_col = find_pos(text, import_needle, import_offset)
    comp_imp_times: list[float] = []
    comp_imp_count = 0
    for _ in range(req_iters):
        res, ms = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": uri}, "position": {"line": imp_line, "character": imp_col}},
        )
        comp_imp_times.append(ms)
        if isinstance(res, dict):
            comp_imp_count = len(res.get("items", []))
        elif isinstance(res, list):
            comp_imp_count = len(res)

    # Completion: dot
    dot_line, dot_col = find_pos(text, dot_needle, dot_offset)
    comp_dot_times: list[float] = []
    comp_dot_count = 0
    for _ in range(req_iters):
        res, ms = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": uri}, "position": {"line": dot_line, "character": dot_col}},
        )
        comp_dot_times.append(ms)
        if isinstance(res, dict):
            comp_dot_count = len(res.get("items", []))
        elif isinstance(res, list):
            comp_dot_count = len(res)

    # Completion: lexical
    lex_line, lex_col = find_pos(text, lex_needle)
    comp_lex_times: list[float] = []
    comp_lex_count = 0
    for _ in range(req_iters):
        res, ms = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": uri}, "position": {"line": lex_line, "character": lex_col}},
        )
        comp_lex_times.append(ms)
        if isinstance(res, dict):
            comp_lex_count = len(res.get("items", []))
        elif isinstance(res, list):
            comp_lex_count = len(res)

    client.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    client.wait_diagnostics(uri)

    return {
        "label": label,
        "bytes": len(text.encode("utf-8")),
        "lines": len(text.splitlines()),
        "open_tier1_ms": open_tier1_ms,
        "tier1_p50": percentile(tier1_times, 50),
        "tier1_p95": percentile(tier1_times, 95),
        "tier2_p50": percentile(tier2_times, 50),
        "tier2_p95": percentile(tier2_times, 95),
        "hover_p50": percentile(hover_times, 50),
        "hover_p95": percentile(hover_times, 95),
        "hover_hits": hover_non_null,
        "def_p50": percentile(def_times, 50),
        "def_p95": percentile(def_times, 95),
        "def_hits": def_non_null,
        "sym_p50": percentile(sym_times, 50),
        "sym_p95": percentile(sym_times, 95),
        "sym_count": sym_count,
        "fmt_p50": percentile(fmt_times, 50),
        "fmt_p95": percentile(fmt_times, 95),
        "comp_imp_p50": percentile(comp_imp_times, 50),
        "comp_imp_p95": percentile(comp_imp_times, 95),
        "comp_imp_count": comp_imp_count,
        "comp_dot_p50": percentile(comp_dot_times, 50),
        "comp_dot_p95": percentile(comp_dot_times, 95),
        "comp_dot_count": comp_dot_count,
        "comp_lex_p50": percentile(comp_lex_times, 50),
        "comp_lex_p95": percentile(comp_lex_times, 95),
        "comp_lex_count": comp_lex_count,
    }


def bench_rss_stability(client: BenchClient, path: Path, iters: int) -> dict:
    text = path.read_text(encoding="utf-8")
    uri = to_uri(path)
    first_line_len = len(text.splitlines()[0])
    h_line, h_col = find_pos(text, "checkslots.span_text")
    dot_line, dot_col = find_pos(text, "checkslots.span_text", len("checkslots."))

    version = 1
    client.drain_notifications()
    client.notify(
        "textDocument/didOpen",
        {"textDocument": {"uri": uri, "languageId": "tinfold", "version": version, "text": text}},
    )
    client.wait_diagnostics(uri)
    client.notify("textDocument/didSave", {"textDocument": {"uri": uri}})
    client.wait_diagnostics(uri)

    pid = client.proc.pid
    rss_start = get_rss_kb(pid)
    rss_samples: list[int] = [rss_start]
    peak_rss = rss_start

    for i in range(1, iters + 1):
        version += 1
        if i % 2 == 1:
            rng = {"start": {"line": 0, "character": first_line_len}, "end": {"line": 0, "character": first_line_len}}
            new_text = " "
        else:
            rng = {"start": {"line": 0, "character": first_line_len}, "end": {"line": 0, "character": first_line_len + 1}}
            new_text = ""
        client.drain_notifications()
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": uri, "version": version},
                "contentChanges": [{"range": rng, "text": new_text}],
            },
        )
        client.wait_diagnostics(uri)

        # Periodically trigger Tier-2 save + requests
        if i % 10 == 0:
            client.drain_notifications()
            client.notify("textDocument/didSave", {"textDocument": {"uri": uri}})
            client.wait_diagnostics(uri)

        client.request(
            "textDocument/completion",
            {"textDocument": {"uri": uri}, "position": {"line": dot_line, "character": dot_col}},
        )
        if i % 10 == 0:
            client.request(
                "textDocument/hover",
                {"textDocument": {"uri": uri}, "position": {"line": h_line, "character": h_col}},
            )
            client.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})

        rss = get_rss_kb(pid)
        rss_samples.append(rss)
        if rss > peak_rss:
            peak_rss = rss

    client.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    client.wait_diagnostics(uri)

    return {
        "iters": iters,
        "rss_start_mb": rss_start / 1024.0,
        "rss_mid_mb": rss_samples[len(rss_samples) // 2] / 1024.0,
        "rss_end_mb": rss_samples[-1] / 1024.0,
        "rss_peak_mb": peak_rss / 1024.0,
        "rss_delta_mb": (rss_samples[-1] - rss_start) / 1024.0,
    }


def cpu_ms(pid: int) -> float:
    """The processor time that the server has used, which other programs don't change."""
    minutes, seconds = subprocess.check_output(["ps", "-o", "time=", "-p", str(pid)], text=True).strip().rsplit(":", 1)
    hours, _, minutes = minutes.rpartition(":")
    return (int(hours or 0) * 3600 + int(minutes) * 60 + float(seconds)) * 1000.0


def bench_root(binary: str, compiler_src: Path) -> list[tuple[str, float, float, int]]:
    """Requests that read every file of `compiler/src`. The first one also reads the root."""
    client = BenchClient(binary)
    capabilities = client.request("initialize", {"rootUri": to_uri(compiler_src), "capabilities": {}})[0]["capabilities"]
    client.notify("initialized", {})
    rows = []

    def measure(label, method, params):
        before = cpu_ms(client.proc.pid)
        found, ms = client.request(method, params, timeout=300)
        rows.append((label, ms, cpu_ms(client.proc.pid) - before, len(found or [])))

    if "workspaceSymbolProvider" in capabilities:
        measure("workspace symbols, first", "workspace/symbol", {"query": "check"})
        measure("workspace symbols, again", "workspace/symbol", {"query": "check"})
    for name, needle in [("check/lookup.tin", "find_nominal("), ("check/state.tin", "no_emit"), ("check/state.tin", "Checker struct")]:
        path = compiler_src / name
        text = path.read_text(encoding="utf-8")
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": to_uri(path), "languageId": "tinfold", "version": 1, "text": text}})
        client.request("textDocument/documentSymbol", {"textDocument": {"uri": to_uri(path)}})
        line, character = find_pos(text, needle)
        measure(f"references of {needle.split()[0].rstrip('(')}", "textDocument/references", {
            "textDocument": {"uri": to_uri(path)}, "position": {"line": line, "character": character},
            "context": {"includeDeclaration": True}})
    client.close()
    return rows


def bench_functions(binary, root, iterations):
    """Measure time to complete, then RPC latency with minimal and normal payloads."""
    client = BenchClient(binary)
    try:
        start = time.perf_counter()
        client.request("initialize", {"rootUri": to_uri(root), "capabilities": {}})
        client.notify("initialized", {})
        uri = to_uri(root / "probe_functions.tin")
        code = "fun probe(n: usize) -> usize { return n + n; }"
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "version": 1, "languageId": "tinfold", "text": code}})
        params = {"textDocument": {"uri": uri}, "position": {"line": 0, "character": code.index("n +")}}
        method = "tinfold/expressionFunctions"
        while True:
            result, _ = client.request(method, dict(params, limit=1))
            if result["status"] == "complete":
                break
            assert time.perf_counter() - start < 60 and result["status"] == "indexing", result["status"]
            time.sleep(.01)
        cold = (time.perf_counter() - start) * 1000
        print(f"{root}: ready {cold:.1f} ms, RSS {get_rss_kb(client.proc.pid)} KiB, {result['totalMatched']} matches")
        queries = ("s", "sl", "sli", "slice", "sl", "s", "", "std", "STD uSiZe", "missing_name", "get", "len")
        for limit, filters in ((1, ("",)), (50, ("",)), (50, queries)):
            samples, matching, encoding = [], [], []
            for i in range(iterations):
                args = dict(params, limit=limit, query=filters[i % len(filters)], profile=True)
                response, elapsed = client.request(method, args)
                samples.append(elapsed)
                matching.append(response["matchUs"])
                encoding.append(response["jsonUs"])
            mode = "varied" if len(filters) > 1 else "empty"
            print(f"  limit {limit}, {mode}: RPC median {statistics.median(samples):.2f} ms, p99 {percentile(samples, 99):.2f} ms,"
                  f" match p99 {percentile(matching, 99):.0f} us, mean {statistics.mean(matching):.1f} us,"
                  f" JSON p99 {percentile(encoding, 99):.0f} us")
        # Alternate targets to measure a fresh lookup with a ready registry.
        positions = [dict(params, position={"line": 0, "character": code.index(token)}, profile=True, limit=50)
                     for token in ("n;", "n +")]
        fresh, rpc = [], []
        for i in range(iterations):
            result, elapsed = client.request(method, positions[i % 2])
            fresh.append(result["matchUs"])
            rpc.append(elapsed)
        print(f"  new target: match median {statistics.median(fresh):.0f} us,"
              f" p99 {percentile(fresh, 99):.0f} us, RPC p99 {percentile(rpc, 99):.2f} ms")
        params["limit"] = max(1, result["totalMatched"])
        full = client.request(method, params)[0]
        for limit in (1, 2, 17, 50):
            assert client.request(method, dict(params, limit=limit))[0]["items"] == full["items"][:limit]
        # Capture the whole typing sequence before exhaustive scans evict the snapshot.
        variants = [dict(params, query=q) for q in dict.fromkeys(("", *queries))]
        replies = [client.request(method, args)[0] for args in variants]
        for args, reply in zip(variants, replies):
            assert reply == client.request(method, dict(args, exhaustive=True))[0], args
        # A rare invocation after typing has no popup snapshot. Keep the
        # edit outside the expression so all measurements use the same type.
        after_edit, rpc = [], []
        for i in range(iterations):
            text = code + (" // comment" if i % 2 == 0 else "")
            client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": i + 2},
                          "contentChanges": [{"text": text}]})
            reply, elapsed = client.request(method, dict(params, limit=50, profile=True))
            assert reply["items"] == full["items"][:50]
            after_edit.append(reply["matchUs"])
            rpc.append(elapsed)
        print(f"  after body edit: match median {statistics.median(after_edit):.0f} us,"
              f" p99 {percentile(after_edit, 99):.0f} us, RPC p99 {percentile(rpc, 99):.2f} ms")
        print("  ordered exhaustive parity passed")
        # A document-local nominal type has one exact helper. Alternate uses
        # to bypass popup reuse and independently check filtered local results.
        rare = ("type RareProbe struct { x: usize; } "
                "fun local_probe(x: RareProbe) -> usize { return x.x; } "
                "fun caller(p: RareProbe) -> usize { return local_probe(p) + local_probe(p); } "
                "fun slice_probe(bs: &Slice[u8]) { _a := bs; _b := bs; }")
        client.notify("textDocument/didChange", {"textDocument": {"uri": uri, "version": iterations + 2},
                      "contentChanges": [{"text": rare}]})
        offsets = (rare.index("(p)") + 1, rare.rindex("(p)") + 1)
        for label, term in (("rare nominal", ""), ("local only", "local_probe"), ("byte slice", "")):
            if label == "byte slice":
                offsets = (rare.index("bs;"), rare.rindex("bs;"))
            args = [dict(params, position={"line": 0, "character": k}, query=term, limit=50) for k in offsets]
            reply = client.request(method, args[0])[0]
            deadline = time.monotonic() + 30
            while reply["status"] == "indexing":
                assert time.monotonic() < deadline, label
                reply = client.request(method, args[0])[0]
            expected = "slice_probe" if label == "byte slice" else "local_probe"
            assert any(i["name"] == expected for i in reply["items"]), (label, reply["status"])
            assert reply == client.request(method, dict(args[0], exhaustive=True))[0]
            times = [client.request(method, dict(args[i % 2], profile=True))[0]["matchUs"]
                     for i in range(iterations)]
            print(f"  {label}: match median {statistics.median(times):.0f} us, p99 {percentile(times, 99):.0f} us")
    finally:
        client.close()


def main():
    parser = argparse.ArgumentParser(description="Benchmark tinfold-lsp on real Tinfold compiler files.")
    parser.add_argument("binary", nargs="?", default="build/lsp/tinfold-lsp", help="Path to tinfold-lsp binary")
    parser.add_argument("--tier1-iters", type=int, default=20, help="didChange iterations per file")
    parser.add_argument("--tier2-iters", type=int, default=3, help="didSave Tier-2 iterations per file")
    parser.add_argument("--req-iters", type=int, default=15, help="Request iterations per operation")
    parser.add_argument("--rss-iters", type=int, default=50, help="Iterations for RSS stability test")
    parser.add_argument("--profile-mode", action="store_true", help="Compact run for CPU/memory profiling")
    parser.add_argument("--json-out", type=str, default="", help="Write JSON results to path")
    parser.add_argument("--functions", action="store_true", help="Measure expression discovery and check Bloom parity")
    args = parser.parse_args()
    if args.functions:
        repo = Path(__file__).resolve().parents[2]
        for root in (repo / "lib/std", repo / "compiler/src", repo):
            bench_functions(args.binary, root, args.req_iters)
        return

    if args.profile_mode:
        args.tier1_iters = min(args.tier1_iters, 5)
        args.tier2_iters = min(args.tier2_iters, 2)
        args.req_iters = min(args.req_iters, 5)
        args.rss_iters = 0

    repo_root = Path(__file__).resolve().parents[2]
    compiler_src = repo_root / "compiler" / "src"

    client = BenchClient(args.binary)
    init_res, init_ms = client.request(
        "initialize",
        {
            "processId": os.getpid(),
            "rootUri": to_uri(repo_root),
            "capabilities": {"general": {"positionEncodings": ["utf-8", "utf-16"]}},
            "initializationOptions": {"sourceRoot": str(compiler_src), "lint": True},
        },
    )
    client.notify("initialized", {})

    targets = [
        dict(
            path=compiler_src / "main.tin",
            label="compiler/src/main.tin (135-file graph)",
            hover_needle="static_tables.keywords",
            def_needle="index_keywords(keywords",
            dot_needle="static_tables.keywords",
            dot_offset=len("static_tables."),
            import_needle='"std:env"',
            import_offset=len('"std:'),
            lex_needle="keywords := static_tables",
        ),
        dict(
            path=compiler_src / "check" / "lower.tin",
            label="compiler/src/check/lower.tin (~350 KB)",
            hover_needle="checkslots.span_text",
            def_needle="span_text(c, span)",
            dot_needle="checkslots.span_text",
            dot_offset=len("checkslots."),
            import_needle='"std:bytes"',
            import_offset=len('"std:'),
            lex_needle="name := checkslots",
        ),
        dict(
            path=compiler_src / "syntax" / "parser.tin",
            label="compiler/src/syntax/parser.tin",
            hover_needle="parsecursor.peek",
            def_needle="empty_fun_tags()",
            dot_needle="parsecursor.peek",
            dot_offset=len("parsecursor."),
            import_needle='"syntax/asttype"',
            import_offset=len('"syntax/'),
            lex_needle="tags := empty_fun_tags",
        ),
    ]

    results = []
    for t in targets:
        r = bench_file(
            client,
            tier1_iters=args.tier1_iters,
            tier2_iters=args.tier2_iters,
            req_iters=args.req_iters,
            **t,
        )
        results.append(r)

    rss_result = None
    if args.rss_iters > 0:
        rss_result = bench_rss_stability(client, compiler_src / "check" / "lower.tin", args.rss_iters)

    rc, stderr_out = client.close()
    assert rc == 0, f"tinfold-lsp exited with rc={rc}\nstderr:\n{stderr_out}"

    print(f"=== tinfold-lsp Benchmark ({args.binary}) ===")
    print(f"initialize: {init_ms:.2f} ms (encoding={init_res['capabilities'].get('positionEncoding')})\n")
    for r in results:
        print(f"--- {r['label']} ({r['lines']} lines, {r['bytes']} bytes) ---")
        print(f"  Tier-1 syntax (didChange):  p50={r['tier1_p50']:7.2f} ms   p95={r['tier1_p95']:7.2f} ms   (open={r['open_tier1_ms']:.2f} ms)")
        print(f"  Tier-2 semantic+lint:       p50={r['tier2_p50']:7.2f} ms   p95={r['tier2_p95']:7.2f} ms")
        print(f"  hover:                      p50={r['hover_p50']:7.2f} ms   p95={r['hover_p95']:7.2f} ms   (hits={r['hover_hits']})")
        print(f"  definition:                 p50={r['def_p50']:7.2f} ms   p95={r['def_p95']:7.2f} ms   (hits={r['def_hits']})")
        print(f"  documentSymbol:             p50={r['sym_p50']:7.2f} ms   p95={r['sym_p95']:7.2f} ms   (syms={r['sym_count']})")
        print(f"  formatting:                 p50={r['fmt_p50']:7.2f} ms   p95={r['fmt_p95']:7.2f} ms")
        print(f"  completion (import path):   p50={r['comp_imp_p50']:7.2f} ms   p95={r['comp_imp_p95']:7.2f} ms   (items={r['comp_imp_count']})")
        print(f"  completion (dot):           p50={r['comp_dot_p50']:7.2f} ms   p95={r['comp_dot_p95']:7.2f} ms   (items={r['comp_dot_count']})")
        print(f"  completion (lexical):       p50={r['comp_lex_p50']:7.2f} ms   p95={r['comp_lex_p95']:7.2f} ms   (items={r['comp_lex_count']})")
        print()

    if rss_result:
        print(f"--- RSS Stability ({rss_result['iters']} edit+request iterations on lower.tin) ---")
        print(
            f"  start={rss_result['rss_start_mb']:.2f} MB  "
            f"mid={rss_result['rss_mid_mb']:.2f} MB  "
            f"end={rss_result['rss_end_mb']:.2f} MB  "
            f"peak={rss_result['rss_peak_mb']:.2f} MB  "
            f"delta={rss_result['rss_delta_mb']:+.2f} MB\n"
        )

    root_rows = [] if args.profile_mode else bench_root(args.binary, compiler_src)
    if root_rows:
        print("--- Whole root (compiler/src) ---")
        for label, ms, cpu, count in root_rows:
            print(f"  {label:28s} {ms:9.1f} ms   processor {cpu:9.1f} ms   (found={count})")
        print()

    if stderr_out.strip():
        print("--- Server stderr (profiler output) ---")
        print(stderr_out.strip())

    if args.json_out:
        Path(args.json_out).write_text(
            json.dumps({"init_ms": init_ms, "files": results, "rss": rss_result, "root": root_rows}, indent=2)
        )


if __name__ == "__main__":
    main()
