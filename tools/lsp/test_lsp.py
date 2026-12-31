#!/usr/bin/env python3
"""Automated stdio JSON-RPC 2.0 protocol and latency test suite for tinfold-lsp."""

import json
import os
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path


class LspClient:
    def __init__(self, binary: str):
        self.proc = subprocess.Popen(
            [binary],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.next_id = 1
        self.rx_buf = bytearray()
        self.notifications = []

    def send(self, msg: dict):
        body = json.dumps(msg).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        assert self.proc.stdin is not None
        self.proc.stdin.write(frame)
        self.proc.stdin.flush()

    def _read_message(self, timeout: float = 10.0) -> dict:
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

    def request(self, method: str, params: dict, timeout: float = 10.0):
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

    def request_raw(self, method: str, params: dict, timeout: float = 10.0) -> dict:
        req_id = self.next_id
        self.next_id += 1
        self.send({"jsonrpc": "2.0", "id": req_id, "method": method, "params": params})
        while True:
            msg = self._read_message(timeout=timeout)
            if msg.get("id") == req_id:
                return msg
            self.notifications.append(msg)

    def notify(self, method: str, params: dict):
        self.send({"jsonrpc": "2.0", "method": method, "params": params})

    def wait_diagnostics(self, uri: str, predicate=None, timeout: float = 5.0):
        t0 = time.perf_counter()
        # Check already-queued notifications first.
        for idx, n in enumerate(self.notifications):
            if n.get("method") == "textDocument/publishDiagnostics":
                p = n.get("params", {})
                if p.get("uri") == uri and (predicate is None or predicate(p["diagnostics"])):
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
                if p.get("uri") == uri and (predicate is None or predicate(p["diagnostics"])):
                    return p["diagnostics"], (time.perf_counter() - t0) * 1000.0
            self.notifications.append(msg)

    def close(self) -> int:
        res, _ = self.request("shutdown", {})
        assert res is None, f"Expected null shutdown result, got {res!r}"
        self.notify("exit", {})
        return self.proc.wait(timeout=5)


def to_uri(path: Path) -> str:
    return "file://" + str(path.resolve())


def test_lexeme_isolation(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "lexemes.tin")}
    src = 'fun main() { value: usize = 1; _tokens := @[["]"] /* ] */ value @foo]; _x := value; }'
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def request(method, col, **params):
        return client.request("textDocument/" + method, {
            "textDocument": doc, "position": {"line": 0, "character": col}, **params,
        })[0]

    inside = src.index("value @") + 2
    for method in ("hover", "definition", "completion", "references", "signatureHelp"):
        assert request(method, inside) is None, method
    assert request("rename", inside, newName="other") is None
    assert request("completion", src.index("@foo") + 1) is None
    edits = request("rename", src.index("value") + 1, newName="other")
    assert len(edits["changes"][doc["uri"]]) == 2, edits
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2}, "contentChanges": [{"text": src[:inside]}],
    })
    assert request("completion", inside) is None
    client.wait_diagnostics(doc["uri"], lambda ds: any(d["code"] == "E0112" for d in ds))
    assert any(s["name"] == "main" for s in request("documentSymbol", 0))
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] lexeme isolation and incomplete literal")


def test_tagged_docs(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "tagged.tin")}
    lines = [
        "// New type.", "@c_layout", "pub type NewPoint struct { x: i32; }",
        "@c_layout", "// Old type.", "pub type OldPoint struct { x: i32; }",
        "// New function.", "// Second line.", "@internal", "@inline", "pub fun newer() {}",
        "@inline", "// Old function.", "pub fun older() {}",
        "// Detached.", "", "@inline", "pub fun detached() {}",
        "// Together.", "@internal @inline", "fun stacked() {}",
        "// Runtime test.", "@test", "fun runtime_case() {}",
        "// Compile test.", "@test(comptime)", "fun compile_case() {}",
        "// Separated.", "@test", "", "fun separate_case() {}",
    ]
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": "\r\n".join(lines)},
    })

    def hover(name):
        row = next(i for i, line in enumerate(lines) if name in line)
        result, _ = client.request("textDocument/hover", {
            "textDocument": doc, "position": {"line": row, "character": lines[row].index(name)},
        })
        return result["contents"]["value"]

    diags, _ = client.wait_diagnostics(doc["uri"], lambda ds: any(d["code"] == "E0817" for d in ds))
    warnings = [d for d in diags if d["code"] == "E0817"]
    assert [(d["range"]["start"]["line"], d["severity"]) for d in warnings] == [
        (lines.index("// Old type."), 2), (lines.index("// Old function."), 2)
    ], diags
    assert "New type." in hover("NewPoint")
    assert "Old type." in hover("OldPoint")
    assert "New function.\nSecond line." in hover("newer")
    assert "Old function." in hover("older")
    assert "Detached." not in hover("detached")
    assert "Together." in hover("stacked")
    assert "Runtime test." in hover("runtime_case")
    assert "Compile test." in hover("compile_case")
    assert "Separated." not in hover("separate_case")
    client.notify("textDocument/didClose", {"textDocument": doc})


def test_trailing_lexemes(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "trailing.tin")}
    src = """import meta "std:meta"
fun count(ts: &Slice[meta.Lexeme]) -> usize { return ts.len; }
fun plus(n: usize, ts: &Slice[meta.Lexeme]) -> usize { return n + ts.len; }
fun main() {
    _a := count /* call */   @[count  -5];
    _b := plus(1)   @[plus /* ] */ - 5];
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def request(method, line, col, **params):
        return client.request("textDocument/" + method, {
            "textDocument": doc, "position": {"line": line, "character": col}, **params,
        })[0]

    for param, name in enumerate(("count", "plus")):
        line = 4 + param
        call = src.splitlines()[line]
        col = call.index(name)
        at = call.index("@")
        assert name in request("hover", line, col)["contents"]["value"]
        definition = request("definition", line, col)["range"]["start"]
        assert definition == {"line": 1 + param, "character": 4}, definition
        edits = request("rename", line, col, newName="renamed")["changes"][doc["uri"]]
        assert [e["range"]["start"] for e in edits] == [definition, {"line": line, "character": col}], edits
        for cursor in (at, at + 1):
            help_info = request("signatureHelp", line, cursor)
            assert help_info["activeParameter"] == param, (name, cursor, help_info)
        for method in ("hover", "definition", "completion", "signatureHelp"):
            assert request(method, line, at + 3) is None, method

    edits, _ = client.request("textDocument/formatting", {
        "textDocument": doc, "options": {"tabSize": 4, "insertSpaces": True},
    })
    assert "count /* call */ @[count  -5]" in edits[0]["newText"], edits
    assert "plus(1) @[plus /* ] */ - 5]" in edits[0]["newText"], edits
    nested = src.replace("plus(1)", "plus(count @[a , b])")
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2}, "contentChanges": [{"text": nested}],
    })
    line = nested.splitlines()[5]
    for col, name, active in ((line.index("@"), "count", 0), (line.rindex("@"), "plus", 1)):
        info = request("signatureHelp", 5, col)
        assert info["activeParameter"] == active and name in info["signatures"][0]["label"], info

    marker = src[:src.index("@[plus") + 1]
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 3}, "contentChanges": [{"text": marker}],
    })
    cursor = len(marker.splitlines()[-1])
    assert request("signatureHelp", 5, cursor)["activeParameter"] == 1
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 4}, "contentChanges": [{"text": marker + ";\n}"}],
    })
    assert request("signatureHelp", 5, cursor)["activeParameter"] == 1
    incomplete = src[:src.index("/* ]")]
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 5}, "contentChanges": [{"text": incomplete}],
    })
    assert request("signatureHelp", 5, cursor)["activeParameter"] == 1
    assert request("completion", 5, len(incomplete.splitlines()[-1])) is None
    client.wait_diagnostics(doc["uri"], lambda ds: any(d["code"] == "E0112" for d in ds))
    assert any(s["name"] == "main" for s in request("documentSymbol", 0, 0))
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] trailing lexeme navigation, rename, signature help, formatting and recovery")


TYPE_SOURCE = """import vec "std:vec"
type Id = u64;
type Color enum { Red; Blue; }
// Counts bytes.
// A } in a comment or "}" in a string does not end it.
fun count(text: &Slice[u8], big: bool) -> usize {
    brace := "}"; // }
    if big { return text.len + brace.len; }
    return text.len;
}
fun main() {
    id: Id = 3;
    buf: VecBuffer[u8] = vec.new[u8]();
    c: Color = Color.Red;
    n := count(b"ab", true);
    usize_like := vec.len[u8](&buf);
    text := "Color u8"; // count bool
}
type Key struct { id: usize; }
type Sized trait { fun size(self: &Self) -> usize; }
impl Sized for Key { fun size(self: &Key) -> usize { return self.id; } }
fun apply(f: |usize| -> usize) -> usize { return f(1); }
"""


def request_at_marker(client, doc, src):
    def ask(method, marker):
        before, after = marker.split("|")
        at = src.index(before + after) + len(before)
        pos = {"line": src.count("\n", 0, at), "character": at - src.rfind("\n", 0, at) - 1}
        return client.request("textDocument/" + method, {"textDocument": doc, "position": pos})[0]
    return ask


def test_scoped_any(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "snapshots.tin")}
    src = '''import mem "std:arena"
fun save(n: usize) -> any<out> ! AllocErr {
    return mem.any(n)<out>;
}
fun main() {
    with arena settings {
        item := mem.any(8080)<settings>!;
        other := save(42)<settings>!;
    }
}
'''
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    diagnostics, _ = client.wait_diagnostics(doc["uri"])
    assert not [d for d in diagnostics if d["severity"] == 1], diagnostics

    ask = request_at_marker(client, doc, src)
    items = ask("completion", "mem.a|ny(8080)")
    assert "any" in {item["label"] for item in items}, items
    for marker, detail in [
        ("mem.a|ny(8080)", "selected arena"), ("mem.a|ny(n)", "without type arguments"),
        ("it|em :=", "item: any"),
        ("ot|her :=", "other: any"), ("a|ny<out>", "tagged borrow"),
    ]:
        hover = ask("hover", marker)
        assert hover and detail in hover["contents"]["value"], (marker, hover)
    target = ask("definition", "mem.a|ny(8080)")
    assert target and target["uri"].endswith("/std/arena.tin"), target
    help_ = ask("signatureHelp", "mem.any(|8080)")
    assert help_ and "any<out> ! AllocErr" in help_["signatures"][0]["label"], help_
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2},
        "contentChanges": [{"text": src.replace("mem.any(8080)<settings>", "mem.any(8080)<heap>")}],
    })
    client.wait_diagnostics(doc["uri"], lambda ds: any(d.get("code") == "E0438" for d in ds))
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 3},
        "contentChanges": [{"text": src.replace("save(42)", "mem.any(item)")}],
    })
    client.wait_diagnostics(doc["uri"], lambda ds: any(d.get("code") == "E0446" for d in ds))
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] arena snapshots, result scopes and lifetime diagnostics")


def test_ini(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "config.tin")}
    src = r'''import cfg "std:ini"
import "std:map"
import "std:fmt"
import "std:str"
type Server struct { port: u16; }
type Config struct { server: Server; }
fun main() {
    text := "[server]\nport=80";
    settings := cfg.decode[Config](text)!;
    _field := settings.server.port;
    doc := cfg.parse(text)!;
    port := cfg.get[u16](&doc, "server", "port")!!;
    entry := map.get_in_ref(&doc, "server", "port");
    _value := cfg.Value.Text("ok");
    _err := cfg.IniErr.MissingField;
    out := str.new();
    fmt.debug(&!out, &settings)!;
}
'''
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    diagnostics, _ = client.wait_diagnostics(doc["uri"])
    assert not [d for d in diagnostics if d["severity"] == 1], diagnostics

    ask = request_at_marker(client, doc, src)
    for marker, label in [
        ("cfg.de|code", "decode"), ("settings.server.p|ort", "port"), ("map.get_i|n_ref", "get_in_ref"),
        ("fmt.de|bug", "debug"), ("cfg.Value.Te|xt", "Text"), ("cfg.IniErr.Miss|ingField", "MissingField"),
    ]:
        items = ask("completion", marker)
        assert label in {item["label"] for item in items}, (marker, items)
    for marker, detail in [
        ("sett|ings :=", "settings: Config"), ("po|rt :=", "port: u16"), ("ent|ry :=", "entry: ?&Value"),
        ("cfg.de|code", "String fields borrow text"), ("cfg.Value.Te|xt", "Text: &str"),
    ]:
        hover = ask("hover", marker)
        assert detail in hover["contents"]["value"], (marker, hover)
    target = ask("definition", "map.get_i|n_ref")
    assert target["uri"].endswith("/std/map.tin"), target
    help_ = ask("signatureHelp", 'map.get_in_ref(&doc, "server", |"port"')
    sig = help_["signatures"][0]
    assert help_["activeParameter"] == 2 and sig["label"].endswith("-> ?&<o>V"), help_
    assert [p["label"] for p in sig["parameters"]] == [
        "outer: &<o>Map[K, Map[J, V]]", "first: K", "second: J",
    ], sig
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2},
        "contentChanges": [{"text": src.replace('Text("ok")', 'Text(true)')}],
    })
    client.wait_diagnostics(doc["uri"], lambda ds: any(d.get("code") == "E0501" for d in ds))
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] INI, debug formatting and nested map editor support")


def test_comptime_maps(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "static_maps.tin")}
    src = '''import maps "std:map.tin"
type Code enum { Ok = 1; }
const EMPTY: &<static>Map[u8, bool] = comptime [:];
fun main() {
    table := comptime [b"ok": 200];
    codes := comptime Map[u8, Code] { 1: Code.Ok };
    _a := maps.get(table, b"ok");
    _b := maps.get(codes, 1);
    _c := maps.len(EMPTY);
    _typed := comptime Map[u8, usize] { KEY: VALUE };
    _inferred := comptime [KEY: VALUE];
}
const KEY: u8 = 1;
const VALUE: usize = 2;
const KEYS: &Slice[u8] = b"ok";
type Handler struct { callback: &fun(usize) -> usize; }
fun extra() {
    _nested := comptime [KEYS[0]: VALUE];
    _grouped := comptime (/* typed */ Map[u8, usize] { 1: VALUE });
    _handler := Handler { callback = |x: usize| -> usize { return x; } };
    _array := [|x: usize| -> usize { local: usize = x; return local; }];
}
'''
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def request(method, line, name, shift=0):
        pos = {"line": line, "character": src.splitlines()[line].index(name) + shift}
        return client.request("textDocument/" + method, {"textDocument": doc, "position": pos})[0]

    diagnostics, _ = client.wait_diagnostics(doc["uri"])
    assert not [d for d in diagnostics if d["severity"] == 1], diagnostics
    for line, name, ty in [(6, "table", "&Map[&Slice[u8], usize]"), (7, "codes", "&Map[u8, Code]")]:
        hover = request("hover", line, name)
        assert ty in hover["contents"]["value"], hover
    target = request("definition", 5, "Map")
    assert target and target["uri"].endswith("/std/map.tin"), target
    assert "type Map[" in request("hover", 5, "Map")["contents"]["value"]
    for line in (2, 5, 18):
        items = request("completion", line, "Map", 2)
        assert "Map" in {item["label"] for item in items}, items

    for line, word, shift, expected in [
        (17, "VALUE", 2, "VALUE"), (19, "usize", 2, "usize"), (20, "local: usize", 9, "usize"),
    ]:
        items = request("completion", line, word, shift)
        assert expected in {item["label"] for item in items}, (line, items)

    for line in (9, 10):
        for name in ("KEY", "VALUE"):
            labels = {item["label"] for item in request("completion", line, name)}
            assert name in labels and not {"entries", "slots", "return"} & labels, labels

    for version, (replacement, code) in enumerate([
        ('comptime [b"ok": 200]<heap>', "E0736"),
        ('comptime [b"ok": 200, b"ok": 201]', "E0599"),
        ('comptime [b"ok": 200]; _old := maps.insert[&Slice[u8], usize](&!table, b"ok", 1)!', "E0501"),
    ], 2):
        client.notify("textDocument/didChange", {
            "textDocument": {**doc, "version": version},
            "contentChanges": [{"text": src.replace('comptime [b"ok": 200]', replacement)}],
        })
        client.wait_diagnostics(doc["uri"], lambda ds: any(d.get("code") == code for d in ds))
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] comptime map hover, definition, completion and diagnostics")


def test_types_and_source(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "types.tin")}
    lines = TYPE_SOURCE.splitlines()
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": TYPE_SOURCE},
    })

    def request(method, line, col):
        return client.request(method, {"textDocument": doc, "position": {"line": line, "character": col}})[0]

    def check_hovers():
        for line, word, expected in [
            (5, "Slice", "Slice[T]"), (5, "u8", "0 to 255"), (5, "bool", "`true` or `false`"), (5, "usize", "pointer"),
            (1, "u64", "64-bit"), (11, "Id", "type Id = u64;"), (12, "VecBuffer", "move-only"), (13, "Color.", "type Color enum"),
        ]:
            col = lines[line].index(word)
            info = request("textDocument/hover", line, col)
            assert expected in info["contents"]["value"], (word, info)
            assert info["range"]["start"] == {"line": line, "character": col}, (word, info)

    def source(line, word):
        return request("tinfold/source", line, lines[line].index(word) + 1)

    check_hovers()
    whole = "\n".join(lines[3:10])
    for line, word in ((5, "count"), (14, "count"), (14, "true")):
        got = source(line, word)
        assert (got["name"], got["line"], got["code"]) == ("count", 3, whole), got
    assert source(13, "Color")["code"] == lines[2]
    assert source(11, "Id")["code"] == lines[1]
    library = source(15, "len")
    assert library["path"].endswith("lib/std/vec.tin") and "fun len" in library["code"], library
    assert library["code"].endswith("}") and library["code"].count("fun ") == 1, library
    for line, word in ((11, "id"), (5, "usize"), (5, "u8")):
        assert source(line, word) is None, word

    for line, word in ((0, "vec"), (0, "std"), (15, "vec")):
        module = source(line, word)
        assert module["name"] == "vec.tin" and module["code"] == (Path(__file__).resolve().parents[2] / "lib/std/vec.tin").read_text(), word
    for word in ("Color", "u8", "count", "bool"):
        info = request("textDocument/hover", 16, lines[16].index(word))
        assert source(16, word) is None, word
        assert info is None or "&str" in info["contents"]["value"], (word, info)
    assert source(20, "size")["code"] == "fun size(self: &Key) -> usize { return self.id; }"
    assert source(21, "(1") is None, "A parameter has no source"

    # The file's own types stay known while the code does not parse.
    broken = TYPE_SOURCE.replace("    id: Id = 3;", "    id: Id = (;")
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2}, "contentChanges": [{"text": broken}],
    })
    check_hovers()
    assert source(14, "count")["code"] == whole
    assert "fun count" in request("textDocument/hover", 14, lines[14].index("count"))["contents"]["value"]
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] type hovers and whole declarations")


NAMES_SOURCE = """import vec "std:vec"
type P struct { x: usize; }
type D trait { fun dub(self: &Self) -> usize; }
impl D for P { fun dub(self: &P) -> usize { return self.x; } }
fun helper(n: usize) -> usize { return n + 1; }
fun solution(text: &Slice[u8]) -> usize {
    BROKEN
    total: usize = helper(vec.len[u8](text)); // note
    p := P { x = total };
    if first := vec.first[u8](text) { total = total + 1; }
    for i in 0..text.len { total = total + i; }
    q := "é";
    return helper(p.x) + D.dub(&p);
}
"""


# The index has nothing about a generic function that is not used.
UNUSED_SOURCE = """fun unused[T](x: usize, end: usize) -> usize {
    i: usize = 0;
    for i < end {
        i = i + x;
    }
    return i;
}
fun main() {
    x := true;
    i := false;
    if x && i { return; }
}
"""


def test_unindexed_locals(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "unused.tin")}
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": UNUSED_SOURCE},
    })
    for line, character, shown in [(0, 14, "x: usize"), (3, 16, "x: usize"), (2, 8, "i: usize = 0"), (3, 12, "i: usize = 0")]:
        where = {"textDocument": doc, "position": {"line": line, "character": character}}
        value = client.request("textDocument/hover", where)[0]["contents"]["value"]
        assert shown in value, (line, character, value)
        if shown.startswith("i"):
            found = client.request("tinfold/source", {**where, "definition": True})[0]
            assert (found["cursorLine"], found["cursorCharacter"]) == (1, 4), (line, found)
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] locals that the index does not know")


def test_names_under_cursor(client: LspClient, root: Path):
    """The name under the cursor comes before the call around it, also after an error."""
    for n, broken in enumerate(("", "zz: bool = 3;", "zz := (;")):
        text = NAMES_SOURCE.replace("BROKEN", broken)
        lines = text.splitlines()
        doc = {"uri": to_uri(root / f"names{n}.tin")}
        client.notify("textDocument/didOpen", {
            "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": text},
        })

        def request(method, line, word, extra=0, **params):
            position = {"line": line, "character": lines[line].index(word) + extra}
            return client.request(method, {"textDocument": doc, "position": position, **params})[0]

        def hover(line, word, extra=0):
            return request("textDocument/hover", line, word, extra)["contents"]["value"]

        for extra in range(4):
            assert "fun helper(" in hover(12, "helper", extra), broken
            assert request("tinfold/source", 12, "helper", extra)["name"] == "helper", broken
        assert "fun len[T]" in hover(7, "len"), broken
        assert request("tinfold/source", 7, "len")["name"] == "len", broken
        assert "fun dub(" in hover(12, "dub"), broken
        for line, word, extra, shown in [
            (7, "total", 0, "total: usize = helper(vec.len[u8](text))"), (9, "total = ", 0, "total: usize = helper("),
            (7, "text", 0, "text: &Slice[u8]\n"), (10, "text", 0, "text: &Slice[u8]\n"), (12, "p.x", 0, "= P { x = total }"),
            (12, "&p", 1, "= P { x = total }"), (10, "i in", 0, "in 0..text.len"), (3, "self.x", 0, "self: &P"),
        ]:
            assert shown in hover(line, word, extra), (broken, word, hover(line, word, extra))
        # A definition opens the declaration around it, with the cursor on the name.
        for line, word, name, at in [(12, "p.x", "solution", (8, 4)), (4, "n + 1", "helper", (4, 11)), (12, "helper", "helper", (4, 4))]:
            found = request("tinfold/source", line, word, definition=True)
            assert found["name"] == name, (broken, word, found)
            assert (found["cursorLine"], found["cursorCharacter"]) == at, (broken, word, found)
        client.notify("textDocument/didClose", {"textDocument": doc})
    # A half-typed value must not stop the server.
    doc = {"uri": to_uri(root / "half.tin")}
    for version, value in enumerate(("];", ");", "};", "[(;", "", "'", "\"")):
        text = f"fun main() {{\n    half: usize = {value}"
        client.notify("textDocument/didOpen", {
            "textDocument": {**doc, "languageId": "tinfold", "version": version, "text": text},
        })
        found = client.request("textDocument/hover", {"textDocument": doc, "position": {"line": 1, "character": 5}})[0]
        # An open quote leaves no declarations to look in.
        if value not in ("'", '"'):
            assert found and "half: usize" in found["contents"]["value"], (value, found)
        client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] names under the cursor, with and without errors")


def test_ast_call(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "transform.tin")}
    src = """@ast
fun apply(x: usize, @ast pred: &fun(usize) -> usize) -> usize {
    return pred(x);
}

fun main() {
    _v := apply(5) |n| { return n; };
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def request(method, column):
        return client.request("textDocument/" + method, {
            "textDocument": doc, "position": {"line": 6, "character": column},
        })[0]

    hover = request("hover", 12)["contents"]["value"]
    assert "@ast\nfun apply" in hover and "@ast pred" in hover, hover
    assert request("definition", 12)["range"]["start"]["line"] == 1
    assert request("signatureHelp", 16)["activeParameter"] == 0
    assert request("signatureHelp", 19)["activeParameter"] == 1
    assert request("signatureHelp", 24)["activeParameter"] == 1
    assert request("signatureHelp", 36) is None
    client.notify("textDocument/didClose", {"textDocument": doc})


def test_ast_capture_rename(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "capture.tin")}
    fixture = Path(__file__).resolve().parents[2] / "evals/mainline/ast/ast_capture.tin"
    src = fixture.read_text()
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    lines = src.splitlines()
    declaration = next(i for i, text in enumerate(lines) if "uid: usize = 2" in text)
    use = next(i for i, text in enumerate(lines) if "n > uid" in text)
    position = {"line": use, "character": lines[use].index("uid") + 1}
    edits, _ = client.request("textDocument/rename", {
        "textDocument": doc, "position": position, "newName": "key",
    })
    starts = [edit["range"]["start"]["line"] for edit in edits["changes"][doc["uri"]]]
    assert sorted(starts) == [declaration, use], edits
    client.notify("textDocument/didClose", {"textDocument": doc})


def test_ast_recovery(client: LspClient, root: Path):
    prefix = """type Row struct {
    key: usize;
}

@ast
fun test(@ast f: &fun(&Row) -> bool) -> bool {
    return true;
}

fun main() {
"""
    for i, line in enumerate(["_x := test(|r| r.);", "_x := @splice(e, b -> );", "if x := y, { }"]):
        doc = {"uri": to_uri(root / f"recover{i}.tin")}
        src = prefix + line + "\n}\n"
        client.notify("textDocument/didOpen", {
            "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
        })
        client.wait_diagnostics(doc["uri"], lambda ds: any(d["code"] == "E0201" for d in ds))
        if i == 0:
            position = {"line": len(prefix.splitlines()), "character": line.index("r.") + 2}
            entries, _ = client.request("textDocument/completion", {"textDocument": doc, "position": position})
            assert any(item["label"] == "key" for item in entries), entries
        client.notify("textDocument/didClose", {"textDocument": doc})


def test_ast_related_locations(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "expansion.tin")}
    src = """@ast
fun discard(@ast n: usize) -> usize { return 0; }
fun main() {
    _v := discard(missing());
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    ds, _ = client.wait_diagnostics(doc["uri"], lambda ds: any(d.get("code") == "E0735" for d in ds))
    error = next(d for d in ds if d.get("code") == "E0735")
    related = error["relatedInformation"]
    assert [r["location"]["range"]["start"]["line"] for r in related] == [3, 1], related
    assert all(r["location"]["uri"] == doc["uri"] for r in related)
    client.notify("textDocument/didClose", {"textDocument": doc})


def test_trailing_signature_context(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "signature_context.tin")}
    src = """import meta "std:meta"
import slice "std:slice"
fun plus(n: usize, ts: &Slice[meta.Lexeme]) -> usize { return n + ts.len; }
fun main() {
    _a := plus /* comment */ (1) @[x];
    _c := plus(1) /* @ */ @[x];
    with arena scratch {
        _b := slice.from()<scratch /* scope */> @[x]!;
    }
}
"""

    def signature(line, column):
        return client.request("textDocument/signatureHelp", {
            "textDocument": doc, "position": {"line": line, "character": column},
        })[0]

    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    lines = src.splitlines()
    assert signature(5, lines[5].index("@") + 1) is None
    assert signature(4, lines[4].rindex("@"))["activeParameter"] == 1
    assert signature(7, lines[7].index("@"))["activeParameter"] == 0
    client.notify("textDocument/didClose", {"textDocument": doc})

    # A fresh document has no previous successful semantic index.
    doc = {"uri": to_uri(root / "incomplete_signature.tin")}
    partial = src[:src.index("_a :=")] + "_a := plus(1) @;"
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": partial},
    })
    assert signature(4, partial.splitlines()[4].index("@") + 1)["activeParameter"] == 1
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] trailing signature help across comments, scopes and a fresh incomplete buffer")


def test_flow_symbols(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "graph.tin")}
    src = """type Graph flow {
    in edge { src: u32; dst: u32; };
    rel node { id: u32; };
    index edge(dst);
    node(x) :- edge { src = x, .. };
}
fun main() {
    _e := Graph.edge { src = 0, dst = 1 };
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    symbols, _ = client.request("textDocument/documentSymbol", {"textDocument": doc})
    graph, = [s for s in symbols if s["name"] == "Graph"]
    assert graph["kind"] == 23, graph
    edge, node = graph["children"]
    assert (edge["name"], node["name"]) == ("edge", "node")
    assert [f["name"] for f in edge["children"]] == ["src", "dst"]
    for line, col, target in [(3, 16, 24), (4, 17, 7), (4, 23, 14)]:
        loc, _ = client.request("textDocument/definition", {
            "textDocument": doc, "position": {"line": line, "character": col},
        })
        assert loc["range"]["start"] == {"line": 1, "character": target}, loc
    items, _ = client.request("textDocument/completion", {
        "textDocument": doc, "position": {"line": 4, "character": 22},
    })
    assert {it["label"] for it in items} == {"src", "dst"}, items
    rename, _ = client.request("textDocument/rename", {
        "textDocument": doc, "position": {"line": 7, "character": 17}, "newName": "arc",
    })
    edits = [e["range"] for e in rename["changes"][doc["uri"]]]
    assert sorted((r["start"]["line"], r["start"]["character"]) for r in edits) == [
        (1, 7), (3, 10), (4, 15), (7, 16),
    ], edits
    client.notify("textDocument/didClose", {"textDocument": doc})


def test_bit_completion(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "bits.tin")}
    (root / "bit_types.tin").write_text("pub type Word = u8;\npub type Lane = usize;\n")
    src = """type Index = usize;
type Cursor bits[u8] { lane: usize(3); group: Index(5); }
fun main() {
    c := Cursor { lane = 0, group = 1 };
    _x := c.lane;
}
type Chain = Index;
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    version = 1

    def complete(line, content):
        nonlocal version
        version += 1
        lines = src.splitlines()
        lines[line] = content.replace("§", "")
        lines.insert(0, 'import bt "bit_types"')
        client.notify("textDocument/didChange", {
            "textDocument": {**doc, "version": version}, "contentChanges": [{"text": "\n".join(lines)}],
        })
        result, _ = client.request("textDocument/completion", {
            "textDocument": doc, "position": {"line": line + 1, "character": content.index("§")},
        })
        return {item["label"]: item for item in result}

    members = complete(4, "    _x := c.§;")
    assert set(members) == {"lane", "group"}, members
    assert "usize(3)" in members["lane"]["detail"], members
    assert set(complete(3, "    c := Cursor { lane = 0, § };")) == {"group"}
    assert set(complete(3, "    c := Cursor { §, group };")) == {"lane"}
    middle = complete(4, "    _x := c.la§ne;")["lane"]["textEdit"]
    assert middle["newText"] == "lane" and middle["range"]["end"]["character"] == len("    _x := c.lane")
    keyword = complete(1, "type Cursor bi§ts")["bits"]["textEdit"]
    assert keyword["range"]["end"]["character"] == len("type Cursor bits"), keyword
    assert keyword["newText"] == "bits", keyword
    ordinary = complete(4, "    bits := [u8; 1] { 0 }; _x := bits[§];")
    assert "u8" not in ordinary or "bool" in ordinary, ordinary
    unsigned = {"u8", "u16", "u32", "u64", "usize"}
    words = complete(1, "type Cursor bits[§] {}")
    assert unsigned <= words.keys() and "bool" not in words, words
    fields = complete(1, "type Cursor bits[u8] { lane: §; }")
    assert "8 bits remaining" in fields["usize"]["detail"] and "width required" in fields["usize"]["detail"]
    assert unsigned | {"bool"} <= fields.keys() and "i8" not in fields, fields
    widths = complete(1, "type Cursor bits[u8] { lane: usize(3); group: usize(§); }")
    assert set(widths) == set("12345"), widths
    assert "bits" in complete(1, "type Cursor struct { f: bi§; }")
    inline = complete(1, "type Cursor struct { f: bits[u8] { lane: usize(3); group: usize(§); }; }")
    assert set(inline) == set("12345"), inline
    assert "Chain" in words, words
    for source in ("type Cursor bits[u8] { lane: Chain(3); group: Chain(§); }",
                   "type Cursor bits[bt.Word] { lane: bt.Lane(3); group: bt.Lane(§); }"):
        items = complete(1, source)
        assert set(items) == set("12345"), (source, items)
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] bit-field completion")


def test_bit_constraint_rename(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "pair.tin")}
    src = """type Pair bits[u8] {
    start: u8(4);
    end: u8(4);
    where end <= start;
}
fun main() {
    p := Pair { start = 2, end = 1 };
    _ok := proven(p.end <= p.start);
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def check_rename(line, column, old, new, expected):
        rename, _ = client.request("textDocument/rename", {
            "textDocument": doc, "position": {"line": line, "character": column}, "newName": new,
        })
        edits = rename["changes"][doc["uri"]]
        positions = []
        for edit in edits:
            start, end = edit["range"]["start"], edit["range"]["end"]
            assert start["line"] == end["line"] and edit["newText"] == new, edit
            assert src.splitlines()[start["line"]][start["character"]:end["character"]] == old, edit
            positions.append(start["line"])
        assert sorted(positions) == expected, edits

    check_rename(1, 6, "start", "limit", [1, 3, 6, 7])
    check_rename(6, 4, "p", "pair", [6, 7, 7])
    src = """fun main() {
    x: bits[u8] { a: u8(4); b: u8(4); where a <= b; } = { 1, 2 };
    y: bits[u8] { a: u8(4); b: u8(4); where a <= b; } = { 3, 4 };
    _ok := proven(y.a <= y.b);
    _r := y.a;
}
"""
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2}, "contentChanges": [{"text": src}],
    })
    check_rename(2, 18, "a", "low", [2, 2, 3, 4])
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] bit-field rename includes the constraint and proof")


def test_inline_bits(client: LspClient, root: Path):
    doc = {"uri": to_uri(root / "inline.tin")}
    src = """type Packet struct {
    flags: bits[u8] { enabled: bool; priority: usize(3); };
}
fun main() {
    p := Packet { flags = { enabled = true, priority = 3 } };
    _x := p.flags.priority;
}
"""
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })
    lines = src.splitlines()
    for line in (4, 5):
        pos = {"line": line, "character": lines[line].index("priority")}
        params = {"textDocument": doc, "position": pos}
        hover, _ = client.request("textDocument/hover", params)
        assert "bits 1..=3" in str(hover) and "0..=7" in str(hover), hover
        definition, _ = client.request("textDocument/definition", params)
        assert definition["range"]["start"] == {"line": 1, "character": lines[1].index("priority")}, definition
    members, _ = client.request("textDocument/completion", params)
    assert {item["label"] for item in members} == {"enabled", "priority"}, members
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 2},
        "contentChanges": [{"text": src.replace("priority = 3", "")}],
    })
    remaining, _ = client.request("textDocument/completion", {
        "textDocument": doc, "position": {"line": 4, "character": lines[4].index("priority")},
    })
    assert {item["label"] for item in remaining} == {"priority"}, remaining
    assert remaining[0]["textEdit"]["newText"] == "priority = ", remaining
    repeated = """type Pair struct {
    x: bits[u8] { lane: u8(3); };
    y: bits[u8] { lane: u8(3); };
}
fun main() {
    p := Pair { x = { lane = 1 }, y = { lane = 2 } };
    _sum := p.x.lane + p.y.lane;
}
"""
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 3}, "contentChanges": [{"text": repeated}],
    })
    for line in (5, 6):
        pos = {"line": line, "character": repeated.splitlines()[line].rindex("lane")}
        params = {"textDocument": doc, "position": pos}
        definition, _ = client.request("textDocument/definition", params)
        assert definition["range"]["start"]["line"] == 2, definition
        hover, _ = client.request("textDocument/hover", params)
        assert "bits 0..=2" in str(hover), hover
    positional = "fun main() { handy: u8 = 3; x: struct { a: u8; b: bool; } = { ha, false }; }"
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 4}, "contentChanges": [{"text": positional}],
    })
    values, _ = client.request("textDocument/completion", {
        "textDocument": doc, "position": {"line": 0, "character": positional.index("ha,") + 2},
    })
    assert "handy" in {item["label"] for item in values}, values
    nested = repeated.replace("p := Pair { x = { lane = 1 }, y = ", "p: Pair = { { lane = 1 }, ")
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 5}, "contentChanges": [{"text": nested}],
    })
    definition, _ = client.request("textDocument/definition", {
        "textDocument": doc, "position": {"line": 5, "character": nested.splitlines()[5].rindex("lane")},
    })
    assert definition["range"]["start"]["line"] == 2, definition
    argument = """fun take(x: bits[u8] { lane: u8(3); }) -> u8 { return x.lane; }
fun main() { _value := take({ lane = 3 }); }
"""
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": 6}, "contentChanges": [{"text": argument}],
    })
    params = {"textDocument": doc, "position": {"line": 1, "character": argument.splitlines()[1].index("lane")}}
    fields, _ = client.request("textDocument/completion", params)
    assert {item["label"] for item in fields} == {"lane"}, fields
    definition, _ = client.request("textDocument/definition", params)
    assert definition["range"]["start"]["line"] == 0, definition
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] inline bit members, hover and navigation")


def test_bit_edits(binary: str, root: Path, encoding: str):
    client = LspClient(binary)
    caps = {"general": {"positionEncodings": [encoding]},
            "textDocument": {"completion": {"completionItem": {"snippetSupport": True}}}}
    client.request("initialize", {"rootUri": to_uri(root), "capabilities": caps})
    client.notify("initialized", {})
    doc = {"uri": to_uri(root / "bit_edits.tin")}
    left = "type Cursor bits[u8] { /* 🐦 */ lane: u8(3); group: "
    source = left + "usize; }"
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": source},
    })
    col = len(left.encode("utf-8")) if encoding == "utf-8" else len(left.encode("utf-16-le")) // 2
    items, _ = client.request("textDocument/completion", {
        "textDocument": doc, "position": {"line": 0, "character": col + 2},
    })
    item = next(i for i in items if i["label"] == "usize")
    assert item["insertTextFormat"] == 2 and "5 bits remaining" in item["detail"], item
    assert item["textEdit"] == {"range": {"start": {"line": 0, "character": col},
                                          "end": {"line": 0, "character": col + 5}},
                                "newText": "usize(${1:5})"}, item
    assert client.close() == 0
    print(f"[PASS] bit-field snippets and {encoding} edit ranges")


def test_enum_integration(client: LspClient, root: Path):
    uri = to_uri(root / "events.tin")
    src = """type E enum[u16] {
    Unit;
    Tuple: usize;
    Pair { x: usize; y: u8; } = 17;
    Other { z: usize; }
}
fun main() {
    x: usize = 3;
    e := E.Pair { x, y = 2 };
    _tag := @enum_tag(e);
    _val := E.Tuple(3);
    match e {
        E.Unit -> {}
        Tuple(v) -> { _t := v; }
        E.Pair { x, .. } -> { _value := x; }
        E.Other(p) -> { _o := p.z; }
    }
}
"""
    doc = {"uri": uri}
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": src},
    })

    def request(method, line=0, col=0, **params):
        return client.request("textDocument/" + method, {
            "textDocument": doc, "position": {"line": line, "character": col}, **params,
        })[0]

    symbols = request("documentSymbol")
    enum = next(s for s in symbols if s["name"] == "E")
    pair = next(s for s in enum["children"] if s["name"] == "Pair")
    assert (enum["kind"], pair["kind"]) == (10, 22)
    assert [(f["name"], f["kind"]) for f in pair["children"]] == [("x", 8), ("y", 8)]
    assert "E.Pair { x: usize; y: u8; } = 17" in request("hover", 8, 12)["contents"]["value"]
    assert "u16" in request("hover", 9, 15)["contents"]["value"]
    assert "E.Other" in request("hover", 15, 16)["contents"]["value"]
    for use, target in [((8, 18), (7, 4)), ((14, 17), (3, 11)), ((15, 32), (4, 12)), ((13, 9), (2, 4))]:
        start = request("definition", *use)["range"]["start"]
        assert (start["line"], start["character"]) == target, (use, start)
    refs = request("references", 3, 11, context={"includeDeclaration": True})
    assert sorted(r["range"]["start"]["line"] for r in refs) == [3, 8, 14]
    for target, expected in [
        ((3, 11), ["ready", "ready = x", "ready = x"]),
        ((8, 18), ["ready", "x = ready"]),
        ((14, 40), ["x = ready", "ready"]),
    ]:
        edits = request("rename", *target, newName="ready")["changes"][uri]
        assert [e["newText"] for e in edits] == expected, edits
    assert "usize" in request("signatureHelp", 10, 20)["signatures"][0]["label"]
    assert "repr_ty" in request("signatureHelp", 9, 22)["signatures"][0]["label"]
    arm = "        E.Tuple(x) | E.Pair { x, .. } | E.Other { z = x } -> { _value := x; }"
    changed = src[:src.index("        Tuple(v)")] + arm + "\n    }\n}\n"
    version = 2
    client.notify("textDocument/didChange", {
        "textDocument": {**doc, "version": version}, "contentChanges": [{"text": changed}],
    })
    edits = request("rename", 13, arm.rindex("x"), newName="ready")["changes"][uri]
    assert [e["newText"] for e in edits] == ["ready", "x = ready", "ready", "ready"], edits

    def complete(line):
        nonlocal version
        version += 1
        col = line.index("§")
        changed = src[:src.index("    match")] + line.replace("§", "") + "\n}\n"
        client.notify("textDocument/didChange", {
            "textDocument": {**doc, "version": version}, "contentChanges": [{"text": changed}],
        })
        return {i["label"]: i for i in request("completion", 11, len(line[:col].encode()))}

    items = complete("_v := E.§;")
    assert set(items) == {"Unit", "Tuple", "Pair", "Other"}
    assert "$" not in items["Pair"]["textEdit"]["newText"]
    assert set(complete("E.Pair { x, § };")) == {"y"}
    assert set(complete("E.Other { §")) == {"z"}
    assert set(complete("if &e is (E.Pair { §")) == {"x", "y", ".."}
    assert not complete("match e { E.Pair { .., § } -> {} }")
    assert "Unit" not in complete("match e { E.Unit -> {} E.§ }")
    assert "Unit" in complete("match e { E.Unit if false -> {} E.§ }")
    assert not complete("match e { _ -> {} E.§ }")
    choices = complete("match e { E.Tuple(x) | E.§ }")
    assert set(choices) == {"Pair", "Other"}, choices
    assert choices["Other"]["textEdit"]["newText"].startswith("Other { z = x }")
    assert "Unit" not in complete("if e is E.Unit | E.§ {}")
    wrap = complete("if e is E.Tuple(x) | E.§ {}")["Other"]["textEdit"]
    assert wrap["newText"] == "(E.Tuple(x) | E.Other { z = x })", wrap
    grouped = complete("/* λ */ if e is E.§ {}")["(E.Pair { x, y })"]["textEdit"]
    assert grouped["range"]["start"]["character"] == len("/* λ */ if e is ".encode())
    assert grouped["newText"] == "(E.Pair { x, y })"
    client.notify("textDocument/didClose", {"textDocument": doc})
    print("[PASS] enum symbols, references, rename, hover, signature help, completion and recovery")


def test_cross_file_enum(binary: str, root: Path):
    client = LspClient(binary)
    client.request("initialize", {"rootUri": to_uri(root), "capabilities": {}})
    client.notify("initialized", {})
    model = to_uri(root / "model.tin")
    user = to_uri(root / "user.tin")
    prefix = "pub type Choice enum { /* 🐦 */ "
    use = "fun main() { /* 🐦 */ x := model.Choice."
    sources = {model: prefix + "One; Two; }",
               user: 'import model "model"\n' + use + 'One; match x { One -> {} Two -> {} } }'}
    for uri, src in sources.items():
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "tinfold", "version": 1, "text": src}})

    def pos(line, text):
        return {"line": line, "character": len(text.encode("utf-16-le")) // 2}

    expected = {model: [pos(0, prefix)], user: [pos(1, use), pos(1, use + "One; match x { ")]}
    for uri in sources:
        params = {"textDocument": {"uri": uri}, "position": expected[uri][0]}
        refs, _ = client.request("textDocument/references", {
            **params, "context": {"includeDeclaration": True}})
        assert len(refs) == 3, refs
        edits, _ = client.request("textDocument/rename", {**params, "newName": "First"})
        for path, starts in expected.items():
            assert [r["range"]["start"] for r in refs if r["uri"] == path] == starts, refs
            assert [e["range"]["start"] for e in edits["changes"][path]] == starts, edits
            assert all(e["newText"] == "First" for e in edits["changes"][path]), edits
    assert client.close() == 0
    print("[PASS] cross-file enum references and rename in UTF-16")


def test_import_lists(binary: str, root: Path):
    """The solution's list limits every feature, and the file itself can't change its root."""
    (root / "nested").mkdir()
    (root / "shapes.tin").write_text("// Shape helpers.\npub type Shape struct { side: u32; }\n")
    (root / "kit.tin").write_text(
        'import shapes "shapes"\n// Makes a square.\npub fun square(side: u32) -> shapes.Shape {\n'
        "    return shapes.Shape { side = side };\n}\n")

    def session(lists):
        client = LspClient(binary)
        client.request("initialize", {"rootUri": to_uri(root), "capabilities": {},
                                      "initializationOptions": {"lint": False, "imports": lists}})
        client.notify("initialized", {})
        return client

    def open_file(client, name, text):
        doc = {"uri": to_uri(root / name)}
        client.notify("textDocument/didOpen", {
            "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": text}})
        found, _ = client.wait_diagnostics(doc["uri"], lambda ds: True)
        if not found:
            found, _ = client.wait_diagnostics(doc["uri"], lambda ds: True)

        def ask(method, line, word, after=False, **params):
            at = text.splitlines()[line].index(word) + (len(word) if after else 0)
            return client.request(method, {
                "textDocument": doc, "position": {"line": line, "character": at}, **params})[0]
        return found, ask

    client = session({"solution": ["std:num", "kit"], "nested/solution": [], "linked": ["link"], "invalid": ["std:vec,kit", "std:vec.tin"]})
    source = 'import num "std:num"\nimport kit "kit"\nfun f() -> u32 {\n    s := kit.square(num.max[u32](2, 3));\n    return s.side;\n}\n'
    found, ask = open_file(client, "solution.tin", source)
    assert found == [], found
    assert ask("textDocument/definition", 3, "square")["uri"] == to_uri(root / "kit.tin")
    assert ask("tinfold/source", 3, "max")["name"] == "max"
    assert "Makes a square." in ask("textDocument/hover", 3, "square")["contents"]["value"]
    members = [i["label"] for i in ask("textDocument/completion", 3, "kit.", after=True)]
    assert "square" in members, members
    # `Shape` comes from a module that the list leaves out: its name and fields
    # are known, and its source isn't.
    assert "side" in ask("textDocument/hover", 4, "side")["contents"]["value"]
    assert ask("textDocument/definition", 4, "side") is None
    assert ask("tinfold/source", 4, "side", definition=True) is None

    side = lambda **params: ask("textDocument/references", 4, "side", context={"includeDeclaration": True}, **params)
    # `kit` is on the list, and `shapes`, which declares the name, is not.
    assert sorted(r["uri"] for r in side()) == [to_uri(root / name) for name in ("kit.tin", "solution.tin")], side()
    refused = client.request_raw("textDocument/rename", {
        "textDocument": {"uri": to_uri(root / "solution.tin")},
        "position": {"line": 4, "character": source.splitlines()[4].index("side")}, "newName": "edge"})
    assert refused["error"]["code"] == -32803, refused
    assert "edge" in str(ask("textDocument/rename", 3, "s :=", newName="edge"))
    # The list names a link, and the module behind it is what the file imports.
    (root / "link.tin").symlink_to(root / "shapes.tin")
    linked, ask = open_file(client, "linked.tin", 'import link "link"\nfun f(s: link.Shape) -> u32 { return s.side; }\n')
    assert linked == [], linked
    assert ask("textDocument/definition", 1, "side")["uri"] == to_uri(root / "shapes.tin")

    denied, _ = open_file(client, "invalid.tin", 'import vec "std:vec"\n')
    assert [d["code"] for d in denied] == ["E0326"], denied
    found, ask = open_file(client, "other.tin", 'import vec "std:v"\n')
    offered = [i["label"] for i in ask("textDocument/completion", 0, "std:v", after=True)]
    assert "std:vec" in offered, offered
    client.notify("textDocument/didChange", {
        "textDocument": {"uri": to_uri(root / "solution.tin"), "version": 2},
        "contentChanges": [{"text": 'import x ""\nfun f() {}\n'}]})
    items, _ = client.request("textDocument/completion", {
        "textDocument": {"uri": to_uri(root / "solution.tin")}, "position": {"line": 0, "character": 10}})
    assert sorted(i["label"] for i in items) == ["kit", "std:num"], items

    # The import resolves from `nested`, but the module is still `nested/solution`.
    (root / "nested" / "near.tin").write_text("pub fun near() {}\n")
    found, ask = open_file(client, "nested/solution.tin", 'import near "near"\nfun f() { near.near(); }\n')
    assert [d["code"] for d in found] == ["E0326"], found
    assert found[0]["message"].startswith("`nested/solution` can't import `near`"), found
    assert found[0]["range"]["start"] == {"line": 0, "character": 13}, found
    assert ask("textDocument/definition", 1, "near.near") is None
    assert client.close() == 0
    print("[PASS] import lists limit diagnostics, completion, hover, definition and source")


def test_enum_snippets(binary: str, root: Path):
    client = LspClient(binary)
    client.request("initialize", {"rootUri": to_uri(root), "capabilities": {
        "textDocument": {"completion": {"completionItem": {"snippetSupport": True}}},
    }})
    client.notify("initialized", {})
    doc = {"uri": to_uri(root / "snippets.tin")}
    prefix = "fun main() { /* 🐦 */ _e := E."
    source = "type E enum { Pair { x: usize; y: u8; } }\n" + prefix + "; }"
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": source},
    })
    character = len(prefix.encode("utf-16-le")) // 2
    position = {"line": 1, "character": character}
    items, _ = client.request("textDocument/completion", {"textDocument": doc, "position": position})
    pair = next(i for i in items if i["label"] == "Pair")
    assert pair["insertTextFormat"] == 2
    assert pair["textEdit"]["newText"] == "Pair { x = $1, y = $2 }"
    assert pair["textEdit"]["range"] == {"start": position, "end": position}
    assert client.close() == 0
    print("[PASS] enum snippet negotiation and UTF-16 edit ranges")


def test_assertions(binary: str, root: Path, snippets: bool):
    client = LspClient(binary)
    caps = {"textDocument": {"completion": {"completionItem": {"snippetSupport": snippets}}}}
    client.request("initialize", {"rootUri": to_uri(root), "capabilities": caps})
    client.notify("initialized", {})
    doc = {"uri": to_uri(root / "assertions.tin")}
    client.notify("textDocument/didOpen", {
        "textDocument": {**doc, "languageId": "tinfold", "version": 1, "text": ""},
    })

    def ask(src, method="textDocument/completion"):
        left, right = src.split("|")
        client.notifications.clear()
        client.notify("textDocument/didChange", {
            "textDocument": {**doc, "version": client.next_id},
            "contentChanges": [{"text": left + right + "\n"}],
        })
        col = len(left.split("\n")[-1].encode("utf-16-le")) // 2
        pos = {"line": left.count("\n"), "character": col}
        return client.request(method, {"textDocument": doc, "position": pos})[0]

    def labels(src):
        return [item["label"] for item in ask(src)]

    def errors():
        updates = [n["params"]["diagnostics"] for n in client.notifications
                   if n.get("method") == "textDocument/publishDiagnostics" and n["params"]["uri"] == doc["uri"]]
        return [d for d in updates[-1] if d["severity"] == 1]

    imp = '@test import test "std:test"\n'
    body = imp + "@test fun example(t: &!test.T) { "
    methods = ["eq", "expect", "ne", "eq_str", "eq_slice", "approx_f64", "err", "ok",
               "fail", "log", "failed", "temp_dir"]
    items = ask(body + "| }")
    assert [i["label"] for i in items[:12]] == ["test." + m for m in methods], items
    assert sorted(items, key=lambda i: i.get("sortText", i["label"]))[:12] == items[:12]
    assert "want: V, got: V" in items[0]["detail"], items[0]
    mixed = body + "}\nfun normal() { test.| }"
    assert "eq" not in labels(mixed)
    assert len([n for n in client.notifications if n.get("method") == "textDocument/publishDiagnostics"]) == 1
    assert labels(body + "test.| }") == methods
    assert len(errors()) == 1, errors()
    assert labels(body + "for i in 0..3 { if true { eq| } } }")[:3] == [
        "test.eq", "test.eq_str", "test.eq_slice"]
    assert labels(body + "answer := test.|; }") == ["ok", "failed", "temp_dir"]
    assert labels(body + "if test.| {} }") == ["failed"]
    assert labels(body + "test.eq[i32](|); }")[0] == "t"
    assert labels(body + "v: i32 = 1; test.eq(t, v, |v); }")[0] != "test.eq"
    assert not errors(), errors()
    assert "v" in labels(body + "v: i32 = 1; test.eq(t, v, v|); }")
    assert labels(imp + "@test fun example(t: &!test.|) {}") == ["T"]
    assert "std:test" in labels('@test import test "std:te|"')
    assert "@test" in labels("@te|")
    assert "@test" not in labels(body + "@te| }")
    assert "same" in labels('@test import test "std:bytes"\n@test fun f() { test.| }')
    for src in [
        body + 's := b"test.|"; }', body + "// test.|\n}", body + "/* | */ }",
        body + "} fun ordinary() { test.| }", imp + "@test(comptime) fun ct() { test.| }",
        'import "helpers/test"\n@test fun f() { | }',
        'import "helpers/test.tin"\n@test fun f() { | }',
        "@test fun f(t: i32) { | }", "@test fun f() { t: i32 = 1; | }",
        "/* @test fun fake() { */ fun real() { | }", "fun ordinary() { test.| }",
    ]:
        assert not {"eq", "test.eq"}.intersection(labels(src)), src

    renamed = '@test import check "std:test"\n@test fun other(ctx: &!check.T) { '
    assert labels(renamed + "check.eq(|); }")[0] == "ctx"
    assert labels(renamed + "|")[0] == "check.eq"
    assert labels('@test import "std:test"\n@test fun foo(t: &!test.T) { | }')[0] == "test.eq"
    call = body + "test.e|q[i32](t, 1, 2); }"
    assert "want: V" in ask(call, "textDocument/hover")["contents"]["value"]
    assert ask(call, "textDocument/definition")["uri"].endswith("/std/test.tin")
    assert "pub fun eq" in ask(call, "tinfold/source")["code"]
    mixed = "fun normal() {}\n" + call
    outline = ask(mixed, "textDocument/documentSymbol")
    assert {"normal", "example"}.issubset({symbol["name"] for symbol in outline}), outline
    tokens = ask(mixed, "textDocument/semanticTokens/full")["data"]
    assert sum(tokens[::5]) == 2, tokens
    sig = ask(body + "test.eq(t, |true, false); }", "textDocument/signatureHelp")
    assert sig["activeParameter"] == 1 and "want: V" in sig["signatures"][0]["label"]
    ask(body + 'test.expect(t, 1, |"oops"); }')
    assert errors(), "missing semantic error in test body"

    if snippets:
        assert items[0]["insertText"] == "test.eq(t, ${1:expected}, ${2:actual});$0"
        assert items[1]["insertText"] == 'test.expect(t, ${1:condition}, "${2:message}");$0'
        assert all(i["insertTextFormat"] == 2 for i in items[:12])
        assert ask(call)[0]["textEdit"]["newText"] == "eq"
        assert "insertText" not in ask(body + "test.eq|(t, true, true); }")[0]
        assert ask(body + "test.eq|; }")[0]["insertText"].endswith(")$0")
        auto = ask("@test fun example() { | }")[0]
        assert [e["newText"] for e in auto["additionalTextEdits"]] == [
            '@test import test "std:test"\n', "t: &!test.T"]
        assert auto["additionalTextEdits"][1]["range"]["start"] == {"line": 0, "character": 18}
        shortcut = ask(renamed + "/* 🐦 */ ctx.| }")
        assert shortcut[0]["insertText"].startswith("eq(ctx, ")
        assert shortcut[0]["additionalTextEdits"][0]["newText"] == "check"
        assert "name" in [i["label"] for i in shortcut]
    else:
        assert all("insertTextFormat" not in i and "$" not in str(i) for i in items[:12])
    client.notify("textDocument/didClose", {"textDocument": doc})
    assert client.close() == 0
    print(f"[PASS] runtime test completion, diagnostics and navigation (snippets={snippets})")


def run_tests(binary: str):
    latencies = {}
    with tempfile.TemporaryDirectory(prefix="tinfold-lsp-test-") as tmp:
        root = Path(tmp)
        library = Path(__file__).resolve().parents[2] / "libs" / "data"
        (root / "tinfold.json").write_text(json.dumps({"deps": {"data": {"path": str(library)}}}))
        helper_path = root / "helper.tin"
        helper_path.write_text(
            "// Helper math utilities.\n"
            "pub type Secret struct {\n"
            "    pub_val: i64;\n"
            "    priv hidden: i64;\n"
            "}\n"
            "\n"
            "pub fun double(x: i64) -> i64 {\n"
            "    return x * 2;\n"
            "}\n"
        )
        main_path = root / "sample.tin"
        main_uri = to_uri(main_path)

        client = LspClient(binary)

        # 1. Lifecycle: initialize + initialized
        init_res, init_ms = client.request(
            "initialize",
            {
                "processId": os.getpid(),
                "rootUri": to_uri(root),
                "capabilities": {"general": {"positionEncodings": ["utf-8", "utf-16"]}},
                "initializationOptions": {"lint": True},
            },
        )
        caps = init_res["capabilities"]
        assert caps["positionEncoding"] == "utf-8", caps
        assert "@" in caps["signatureHelpProvider"]["triggerCharacters"], caps
        assert caps["completionProvider"]["triggerCharacters"] == [".", "@", '"', "/"], caps
        assert caps["hoverProvider"] is True
        assert caps["definitionProvider"] is True
        assert caps["documentSymbolProvider"] is True
        assert caps["documentFormattingProvider"] is True
        client.notify("initialized", {})
        print(f"[PASS] lifecycle initialize ({init_ms:.2f} ms)")

        test_lexeme_isolation(client, root)
        test_tagged_docs(client, root)
        test_trailing_lexemes(client, root)
        test_types_and_source(client, root)
        test_comptime_maps(client, root)
        test_scoped_any(client, root)
        test_ini(client, root)
        test_names_under_cursor(client, root)
        test_unindexed_locals(client, root)
        test_ast_call(client, root)
        test_ast_capture_rename(client, root)
        test_ast_recovery(client, root)
        test_ast_related_locations(client, root)
        test_trailing_signature_context(client, root)
        test_flow_symbols(client, root)
        test_bit_completion(client, root)
        test_bit_constraint_rename(client, root)
        test_inline_bits(client, root)
        test_bit_edits(binary, root, "utf-8")
        test_bit_edits(binary, root, "utf-16")
        test_enum_integration(client, root)
        test_enum_snippets(binary, root)
        test_assertions(binary, root, snippets=False)
        test_assertions(binary, root, snippets=True)
        test_import_lists(binary, root)
        test_cross_file_enum(binary, root)

        # 2. Tier-1 realtime syntax diagnostics (multi-error + unclosed `(`)
        broken_src = (
            "fun first() {\n"
            "    x := (1 + 2;\n"
            "}\n"
            "\n"
            "fun second() {\n"
            "    y := ;\n"
            "}\n"
        )
        t0 = time.perf_counter()
        client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": main_uri,
                    "languageId": "tinfold",
                    "version": 1,
                    "text": broken_src,
                }
            },
        )
        diags_t1, _ = client.wait_diagnostics(main_uri, predicate=lambda d: len(d) >= 2)
        latencies["tier1_syntax"] = (time.perf_counter() - t0) * 1000.0
        assert len(diags_t1) >= 2, f"Expected >=2 syntax errors (multi-error recovery), got {diags_t1}"
        print(f"[PASS] Tier-1 multi-error + unclosed '(' recovery ({len(diags_t1)} diags, {latencies['tier1_syntax']:.2f} ms)")

        # 3a. Tier-2 semantic error (type mismatch E0501, standalone no E0301)
        sem_src = (
            'import helper "helper"\n'
            "\n"
            "pub fun check_me(a: i64) -> i64 {\n"
            "    bad: bool = a;\n"
            "    return helper.double(a);\n"
            "}\n"
        )
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": main_uri, "version": 2},
                "contentChanges": [{"text": sem_src}],
            },
        )
        t0 = time.perf_counter()
        diags_t2, _ = client.wait_diagnostics(
            main_uri, predicate=lambda d: any(x.get("code") == "E0501" for x in d), timeout=5.0
        )
        latencies["tier2_semantic"] = (time.perf_counter() - t0) * 1000.0
        codes = {d.get("code") for d in diags_t2}
        assert "E0301" not in codes, f"Standalone module should not emit E0301: {diags_t2}"
        assert "E0501" in codes, f"Expected type mismatch E0501 in {diags_t2}"

        # 3b. Tier-2 lint warning with DiagnosticTag.Unnecessary (unused import / local)
        lint_src = (
            'import vec "std:vec"\n'
            'import helper "helper"\n'
            "\n"
            "pub fun check_lint(a: i64) -> i64 {\n"
            "    unused_var: i64 = 42;\n"
            "    return helper.double(a);\n"
            "}\n"
        )
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": main_uri, "version": 20},
                "contentChanges": [{"text": lint_src}],
            },
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        diags_lint, _ = client.wait_diagnostics(
            main_uri, predicate=lambda d: any(1 in x.get("tags", []) for x in d), timeout=5.0
        )
        unnecessary = [d for d in diags_lint if 1 in d.get("tags", [])]
        assert len(unnecessary) >= 1, f"Expected Unnecessary lint tag, got {diags_lint}"

        # 3c. Tier-2 error with secondary span (`relatedInformation`)
        sec_src = (
            "pub fun dup() -> i64 { return 1; }\n"
            "pub fun dup() -> i64 { return 2; }\n"
        )
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": main_uri, "version": 21},
                "contentChanges": [{"text": sec_src}],
            },
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        diags_sec, _ = client.wait_diagnostics(
            main_uri, predicate=lambda d: any(len(x.get("relatedInformation", [])) >= 1 for x in d), timeout=5.0
        )
        sec_diag = next(x for x in diags_sec if len(x.get("relatedInformation", [])) >= 1)
        assert sec_diag["relatedInformation"][0]["location"]["range"]["start"]["line"] == 0, sec_diag
        print(f"[PASS] Tier-2 semantic + relatedInformation + lint Unnecessary ({latencies['tier2_semantic']:.2f} ms)")

        # 4. Formatting
        unformatted = "fun   add( a:i64,b:i64)->i64{return a+b;}\n"
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": main_uri, "version": 3},
                "contentChanges": [{"text": unformatted}],
            },
        )
        edits, fmt_ms = client.request(
            "textDocument/formatting",
            {"textDocument": {"uri": main_uri}, "options": {"tabSize": 4, "insertSpaces": True}},
        )
        latencies["formatting"] = fmt_ms
        assert len(edits) == 1 and "fun add(a: i64, b: i64) -> i64" in edits[0]["newText"], edits
        print(f"[PASS] textDocument/formatting ({fmt_ms:.2f} ms)")

        # 5. Clean rich document for hover, definition, documentSymbol, signatureHelp, completions
        rich_src = (
            'import vec "std:vec"\n'
            'import helper "helper"\n'
            "\n"
            "// A 2D point.\n"
            "pub type Point struct {\n"
            "    x: i64;\n"
            "    y: i64;\n"
            "}\n"
            "\n"
            "pub type Color enum[u8] {\n"
            "    Red = 0;\n"
            "    Blue = 1;\n"
            "}\n"
            "\n"
            "// Adds two integers.\n"
            "pub fun add(lhs: i64, rhs: i64) -> i64 {\n"
            "    return lhs + rhs;\n"
            "}\n"
            "\n"
            "pub fun demo(p: Point, s: helper.Secret) -> i64 {\n"
            "    total := add(p.x, p.y);\n"
            "    v := vec.new[i64]();\n"
            "    defer Drop.drop(v);\n"
            "    return total + s.pub_val + @cast(i64, vec.len[i64](&v));\n"
            "}\n"
        )
        client.notify(
            "textDocument/didChange",
            {
                "textDocument": {"uri": main_uri, "version": 4},
                "contentChanges": [{"text": rich_src}],
            },
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        diags_clean, _ = client.wait_diagnostics(main_uri, predicate=lambda d: len(d) == 0, timeout=5.0)
        assert diags_clean == [], diags_clean

        # 5a. Hover on `add` call in `demo` (line 20, col 14)
        hover_res, hover_ms = client.request(
            "textDocument/hover",
            {"textDocument": {"uri": main_uri}, "position": {"line": 20, "character": 14}},
        )
        latencies["hover"] = hover_ms
        assert hover_res is not None and "add" in hover_res["contents"]["value"], hover_res
        print(f"[PASS] textDocument/hover ({hover_ms:.2f} ms)")

        # 5b. Go-to-definition on `add` (same file) and `std/vec` (lib/std/vec.tin)
        def_local, _ = client.request(
            "textDocument/definition",
            {"textDocument": {"uri": main_uri}, "position": {"line": 20, "character": 14}},
        )
        assert def_local is not None and def_local["uri"] == main_uri, def_local
        assert def_local["range"]["start"]["line"] == 15, def_local

        def_std, _ = client.request(
            "textDocument/definition",
            {"textDocument": {"uri": main_uri}, "position": {"line": 0, "character": 14}},
        )
        assert def_std is not None and def_std["uri"].endswith("lib/std/vec.tin"), def_std
        print("[PASS] textDocument/definition (local + lib/std/vec.tin)")

        # 5c. Document symbols
        syms, _ = client.request(
            "textDocument/documentSymbol",
            {"textDocument": {"uri": main_uri}},
        )
        sym_names = {s["name"] for s in syms}
        assert {"Point", "Color", "add", "demo"}.issubset(sym_names), sym_names
        point_sym = next(s for s in syms if s["name"] == "Point")
        child_names = {c["name"] for c in point_sym.get("children", [])}
        assert {"x", "y"}.issubset(child_names), point_sym
        print(f"[PASS] textDocument/documentSymbol ({len(syms)} top-level symbols)")

        # 5d. Signature help inside `add(p.x, p.y)` at second arg (line 20, col 22)
        sig_res, _ = client.request(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": main_uri}, "position": {"line": 20, "character": 22}},
        )
        assert sig_res is not None and sig_res["activeParameter"] == 1, sig_res
        assert len(sig_res["signatures"][0]["parameters"]) == 2, sig_res
        print("[PASS] textDocument/signatureHelp (activeParameter=1)")

        # 6. Completions:
        # 6a. `std:` import path completion + explicit `textEdit` range
        imp_src = 'import j "std:ve\n' + rich_src
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 5}, "contentChanges": [{"text": imp_src}]},
        )
        comp_std, comp_ms = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 0, "character": 16}},
        )
        latencies["completion"] = comp_ms
        std_labels = {c["label"] for c in comp_std}
        assert "std:vec" in std_labels, std_labels
        vec_item = next(c for c in comp_std if c["label"] == "std:vec")
        assert vec_item.get("textEdit") == {
            "range": {"start": {"line": 0, "character": 10}, "end": {"line": 0, "character": 16}},
            "newText": "std:vec",
        }, vec_item

        # 6a2. Full `std:` prefix check
        imp_src_all = 'import j "std:\n' + rich_src
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 51}, "contentChanges": [{"text": imp_src_all}]},
        )
        comp_std_all, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 0, "character": 14}},
        )
        std_all_labels = {c["label"] for c in comp_std_all}
        assert {"std:vec", "std:json", "std:stream", "std:dir", "std:ini"}.issubset(std_all_labels), std_all_labels

        # 6b. Local import path completion
        imp_local_src = 'import h "\n' + rich_src
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 6}, "contentChanges": [{"text": imp_local_src}]},
        )
        comp_local, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 0, "character": 10}},
        )
        local_labels = {c["label"] for c in comp_local}
        assert "helper" in local_labels, local_labels

        # 6c. Dot completion on incomplete trailing `.` (struct fields respecting `priv`, module exports, enum)
        dot_src = rich_src.replace(
            "return total + s.pub_val + @cast(i64, vec.len[i64](&v));",
            "a := s.\n    b := vec.\n    c := Color.\n    d := @\n    e := Point { \n    return total;",
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 7}, "contentChanges": [{"text": dot_src}]},
        )
        # `s.` -> should have `pub_val`, NOT `hidden` (priv!)
        comp_struct, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 23, "character": 11}},
        )
        struct_labels = {c["label"] for c in comp_struct}
        assert "pub_val" in struct_labels and "hidden" not in struct_labels, struct_labels

        # `vec.` -> should have `new`, `push`, `len`
        comp_mod, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 24, "character": 13}},
        )
        mod_labels = {c["label"] for c in comp_mod}
        assert {"new", "push", "len"}.issubset(mod_labels), mod_labels

        # `Color.` -> should have `Red`, `Blue`
        comp_enum, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 25, "character": 15}},
        )
        enum_labels = {c["label"] for c in comp_enum}
        assert {"Red", "Blue"}.issubset(enum_labels), enum_labels

        # `@` -> should have `@cast`, `@panic`, `@inline` with textEdit covering `@`
        comp_at, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 26, "character": 10}},
        )
        at_by_label = {c["label"]: c for c in comp_at}
        assert {"@cast", "@panic", "@inline"}.issubset(at_by_label.keys()), at_by_label.keys()
        cast_edit = at_by_label["@cast"].get("textEdit")
        assert cast_edit is not None and cast_edit["newText"] == "@cast", cast_edit
        assert cast_edit["range"]["start"] == {"line": 26, "character": 9}, cast_edit
        assert cast_edit["range"]["end"] == {"line": 26, "character": 10}, cast_edit

        # `Point { ` -> struct literal fields (`x`, `y`)
        comp_slit, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 27, "character": 17}},
        )
        slit_labels = {c["label"] for c in comp_slit}
        assert {"x", "y"}.issubset(slit_labels), slit_labels

        print(f"[PASS] textDocument/completion (std/local imports, dot struct/priv/module/enum, @intrinsics, struct literal; {comp_ms:.2f} ms)")

        # 6d. Signature help ignores commas/parens inside strings and comments
        sig_str_src = (
            "pub fun take2(s: &str, n: i64) -> i64 { return n; }\n"
            'pub fun caller() -> i64 { return take2("a,b(c)", /* (,) */ 1); }\n'
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 8}, "contentChanges": [{"text": sig_str_src}]},
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        sig_str_res, _ = client.request(
            "textDocument/signatureHelp",
            {"textDocument": {"uri": main_uri}, "position": {"line": 1, "character": 60}},
        )
        assert sig_str_res is not None and sig_str_res["activeParameter"] == 1, sig_str_res
        print("[PASS] textDocument/signatureHelp (ignores string/comment punctuation)")

        # 6e. Cross-file overlay invalidation: changing `helper.tin` invalidates open `main.tin`
        helper_uri = to_uri(helper_path)
        client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": helper_uri,
                    "languageId": "tinfold",
                    "version": 1,
                    "text": helper_path.read_text(),
                }
            },
        )
        xfile_src = (
            'import helper "helper"\n'
            "\n"
            "pub fun call_it(x: i64) -> i64 { return helper.double(x); }\n"
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 9}, "contentChanges": [{"text": xfile_src}]},
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        client.wait_diagnostics(main_uri, predicate=lambda d: len(d) == 0, timeout=5.0)
        # Break `helper.double` signature (i64 -> bool) in overlay without touching `main.tin`
        broken_helper = helper_path.read_text().replace(
            "pub fun double(x: i64) -> i64 {\n    return x * 2;\n}",
            "pub fun double(x: bool) -> bool {\n    return x;\n}",
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": helper_uri, "version": 2}, "contentChanges": [{"text": broken_helper}]},
        )
        diags_xfile, _ = client.wait_diagnostics(
            main_uri, predicate=lambda d: any(x.get("code") == "E0501" for x in d), timeout=5.0
        )
        assert any(x.get("code") == "E0501" for x in diags_xfile), diags_xfile
        client.notify("textDocument/didClose", {"textDocument": {"uri": helper_uri}})
        print("[PASS] cross-file overlay invalidation (helper -> main)")

        # 6f. Unsupported RPC method returns -32601 even with empty params `{}`
        unk_msg = client.request_raw("workspace/unknown", {})
        assert "error" in unk_msg and unk_msg["error"].get("code") == -32601, unk_msg
        print("[PASS] unsupported RPC method returns -32601")

        # 6g. Local/param scopes do not leak across functions
        scope_src = (
            "pub fun first_fn(secret_param: i64) -> i64 {\n"
            "    secret_local := secret_param + 1;\n"
            "    return secret_local;\n"
            "}\n"
            "\n"
            "pub fun second_fn(ok_param: i64) -> i64 {\n"
            "    return ok_param;\n"
            "}\n"
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": main_uri, "version": 10}, "contentChanges": [{"text": scope_src}]},
        )
        client.notify("textDocument/didSave", {"textDocument": {"uri": main_uri}})
        client.wait_diagnostics(main_uri, predicate=lambda d: len(d) == 0, timeout=5.0)
        comp_fn2, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": main_uri}, "position": {"line": 6, "character": 4}},
        )
        fn2_labels = {c["label"] for c in comp_fn2}
        assert "ok_param" in fn2_labels, fn2_labels
        assert "secret_param" not in fn2_labels, fn2_labels
        assert "secret_local" not in fn2_labels, fn2_labels
        print("[PASS] local/param completion scopes bounded to enclosing function")

        # 6h. Stdlib files (`lib/std/mem.tin`, `lib/std/iter.tin`) open cleanly without E0314/E0308
        repo_root = Path(__file__).resolve().parents[2]
        for std_rel in ("lib/std/mem.tin", "lib/std/iter.tin"):
            std_path = repo_root / std_rel
            std_uri = to_uri(std_path)
            client.notify(
                "textDocument/didOpen",
                {
                    "textDocument": {
                        "uri": std_uri,
                        "languageId": "tinfold",
                        "version": 1,
                        "text": std_path.read_text(),
                    }
                },
            )
            client.notify("textDocument/didSave", {"textDocument": {"uri": std_uri}})
            std_diags, _ = client.wait_diagnostics(
                std_uri,
                predicate=lambda d: not any(x.get("severity") == 1 for x in d),
                timeout=5.0,
            )
            assert not any(x.get("severity") == 1 for x in std_diags), (std_rel, std_diags)
            client.notify("textDocument/didClose", {"textDocument": {"uri": std_uri}})
        print("[PASS] stdlib files (std/mem, std/iter) analyze without E0314/E0308")

        # 6i. Cross-file source-root refresh + `.tin`-suffixed import normalization
        sub_dir = root / "sub"
        sub_dir.mkdir()
        sub_a_path = sub_dir / "a.tin"
        parent_b_path = root / "parent_b.tin"
        sub_a_src = (
            'import b "parent_b.tin"\n'
            "\n"
            "pub fun use_b() -> i64 { return b.val(); }\n"
        )
        sub_a_uri = to_uri(sub_a_path)
        parent_b_uri = to_uri(parent_b_path)
        client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": sub_a_uri,
                    "languageId": "tinfold",
                    "version": 1,
                    "text": sub_a_src,
                }
            },
        )
        client.wait_diagnostics(
            sub_a_uri,
            predicate=lambda d: any(x.get("code") == "E0307" for x in d),
            timeout=5.0,
        )
        client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": parent_b_uri,
                    "languageId": "tinfold",
                    "version": 1,
                    "text": "pub fun val() -> i64 { return 7; }\n",
                }
            },
        )
        diags_a_ok, _ = client.wait_diagnostics(
            sub_a_uri,
            predicate=lambda d: len(d) == 0,
            timeout=5.0,
        )
        assert len(diags_a_ok) == 0, diags_a_ok
        client.notify("textDocument/didClose", {"textDocument": {"uri": parent_b_uri}})
        client.notify("textDocument/didClose", {"textDocument": {"uri": sub_a_uri}})
        print("[PASS] cross-file source-root refresh + normalized .tin import")

        # 6j. Context-aware autocompletion evals (struct fields, types, errors, storage,
        #     top-level, loop/closure break/continue, comments/strings, match arms, impl body)
        ctx_path = root / "ctx_test.tin"
        ctx_uri = to_uri(ctx_path)
        ctx_base = (
            'import helper "helper"\n'
            'import vec "std:vec"\n'
            "\n"
            "pub type MyErr error {\n"
            "    Boom;\n"
            "}\n"
            "\n"
            "pub type Point struct {\n"
            "    x: i64;\n"
            "    y: i64;\n"
            "    color: Color;\n"
            "}\n"
            "\n"
            "pub type Color enum[u8] {\n"
            "    Red = 0;\n"
            "    Blue = 1;\n"
            "}\n"
            "\n"
            "pub type Greet trait {\n"
            "    fun hello(self: &Self) -> i64;\n"
            "}\n"
            "\n"
            "impl Greet for Point {\n"
            "    \n"
            "    fun hello(self: &Self) -> i64 { return self.x; }\n"
            "}\n"
            "\n"
            "pub fun use_ctx(p: Point, c: Color) -> i64 {\n"
            "    total := p.x;\n"
            "    // comment here\n"
            '    s := "inside string";\n'
            "    \n"
            "    for _i in 0..3 {\n"
            "        \n"
            "        cl: &fun() = || {\n"
            "            \n"
            "        };\n"
            "    }\n"
            "    match c {\n"
            "        Color.Red -> { }\n"
            "        Color.Blue -> { }\n"
            "    }\n"
            "    return total;\n"
            "}\n"
            "\n"
        )
        client.notify(
            "textDocument/didOpen",
            {
                "textDocument": {
                    "uri": ctx_uri,
                    "languageId": "tinfold",
                    "version": 1,
                    "text": ctx_base,
                }
            },
        )

        def comp_at(line_idx: int, col: int) -> set[str]:
            items, _ = client.request(
                "textDocument/completion",
                {"textDocument": {"uri": ctx_uri}, "position": {"line": line_idx, "character": col}},
            )
            return {it["label"] for it in items}

        def set_ctx(ver: int, src: str) -> None:
            client.notify(
                "textDocument/didChange",
                {"textDocument": {"uri": ctx_uri, "version": ver}, "contentChanges": [{"text": src}]},
            )

        def line_of(src: str, needle: str) -> int:
            for idx, ln in enumerate(src.splitlines()):
                if needle in ln:
                    return idx
            raise AssertionError(f"needle not found: {needle!r}")

        # Comments and non-import strings: empty completion list
        assert comp_at(line_of(ctx_base, "// comment here"), 10) == set(), "Line comment should yield no completions"
        assert comp_at(line_of(ctx_base, '"inside string"'), 14) == set(), "String literal should yield no completions"

        # Statement outside loop: stmt keywords yes, break/continue NO
        stmt_no_loop = comp_at(line_of(ctx_base, '"inside string"') + 1, 4)
        assert {"return", "for", "let", "defer", "total", "p"}.issubset(stmt_no_loop), stmt_no_loop
        assert {"break", "continue", "pub", "import", "trait"}.isdisjoint(stmt_no_loop), stmt_no_loop

        # Statement inside `for` loop: break & continue YES
        stmt_in_loop = comp_at(line_of(ctx_base, "for _i in 0..3") + 1, 8)
        assert {"break", "continue", "return", "total"}.issubset(stmt_in_loop), stmt_in_loop

        # Inside closure nested in `for` loop: break & continue NO
        stmt_in_closure = comp_at(line_of(ctx_base, "cl: &fun()") + 1, 12)
        assert {"return", "total"}.issubset(stmt_in_closure), stmt_in_closure
        assert {"break", "continue"}.isdisjoint(stmt_in_closure), stmt_in_closure

        # Match arm pattern position: qualified enum variants (`Color.Red`, `Color.Blue`) + `_`, no stmt keywords
        match_arm = comp_at(line_of(ctx_base, "Color.Red"), 8)
        assert {"Color.Red", "Color.Blue", "_"}.issubset(match_arm), match_arm
        assert {"break", "continue", "let", "defer", "for"}.isdisjoint(match_arm), match_arm

        # Impl body: `fun`, `type`, and trait method `hello`, no stmt keywords
        impl_body = comp_at(line_of(ctx_base, "impl Greet for Point") + 1, 4)
        assert {"fun", "type", "hello"}.issubset(impl_body), impl_body
        assert {"break", "continue", "let", "defer", "return"}.isdisjoint(impl_body), impl_body

        # Top-level module root: decl keywords only
        top_pos = comp_at(len(ctx_base.splitlines()) - 1, 0)
        assert {"pub", "fun", "type", "trait", "impl", "const", "import"}.issubset(top_pos), top_pos
        assert {"break", "continue", "return", "for", "let", "defer", "total"}.isdisjoint(top_pos), top_pos

        # Struct literal positions (root, 2nd field, qualified struct)
        struct_edit = ctx_base.replace(
            "    return total;",
            "    a := Point {  };\n"
            "    b := Point { x = 1,  };\n"
            "    e := helper.Secret {  };\n"
            "    return total;",
        )
        set_ctx(2, struct_edit)
        s_root = comp_at(line_of(struct_edit, "a := Point"), 17)  # `    a := Point { | };`
        assert s_root == {"x", "y", "color"}, f"Struct root should be fields only, got {s_root}"

        s_second = comp_at(line_of(struct_edit, "b := Point"), 24)  # `    b := Point { x = 1, | };`
        assert s_second == {"y", "color"}, f"Struct 2nd field should be remaining fields, got {s_second}"

        s_qual = comp_at(line_of(struct_edit, "e := helper.Secret"), 25)  # `    e := helper.Secret { | };`
        assert s_qual == {"pub_val"}, f"Qualified struct should be only pub_val, got {s_qual}"

        # Edge cases from PR #132 review:
        # 1. top-level `const SECOND: i64 = |;` -> `FIRST` expression completion
        const_edit = "pub const FIRST: i64 = 1;\npub const SECOND: i64 = ;\n" + ctx_base
        set_ctx(5, const_edit)
        const_val = comp_at(line_of(const_edit, "pub const SECOND"), 24)
        assert "FIRST" in const_val, f"const initializer should offer FIRST, got {const_val}"

        # 2. `if c == Color.Red { | }`, `if total<10 { | }`, `match p.color { | }`
        branch_edit = ctx_base.replace(
            "    return total;",
            "    if c == Color.Red {\n"
            "        \n"
            "    }\n"
            "    if total<10 {\n"
            "        \n"
            "    }\n"
            "    match p.color {\n"
            "        Color.Red -> { }\n"
            "        Color.Blue -> { }\n"
            "    }\n"
            "    return total;",
        )
        set_ctx(6, branch_edit)
        if_enum_body = comp_at(line_of(branch_edit, "if c == Color.Red") + 1, 8)
        assert {"total", "return"}.issubset(if_enum_body), if_enum_body
        if_cmp_body = comp_at(line_of(branch_edit, "if total<10") + 1, 8)
        assert {"total", "return"}.issubset(if_cmp_body) and "out" not in if_cmp_body, if_cmp_body
        match_field = comp_at(line_of(branch_edit, "match p.color") + 1, 8)
        assert {"Color.Red", "Color.Blue", "_"}.issubset(match_field), match_field

        # 3. Match guard (`Color.Red if | ->`) -> locals (`total`, `p`), not just variants
        guard_edit = branch_edit.replace("Color.Red -> { }", "Color.Red if  -> { }", 1)
        set_ctx(7, guard_edit)
        match_guard = comp_at(line_of(guard_edit, "Color.Red if"), 21)
        assert {"total", "p", "true"}.issubset(match_guard), match_guard

        # 4. Deleting all declarations must clear documentSymbol (fallback is completion-only!)
        set_ctx(8, "\n")
        empty_syms, _ = client.request("textDocument/documentSymbol", {"textDocument": {"uri": ctx_uri}})
        assert empty_syms == [], f"Expected empty symbols after clearing file, got {empty_syms}"

        # Struct literal value position: expressions/locals allowed, no stmt keywords
        struct_val_edit = ctx_base.replace(
            "    return total;",
            "    d := Point { x =  };\n"
            "    return total;",
        )
        set_ctx(9, struct_val_edit)
        s_val = comp_at(line_of(struct_val_edit, "d := Point"), 21)  # `    d := Point { x = | };`
        assert {"total", "p", "true", "false"}.issubset(s_val), s_val
        assert {"break", "continue", "let", "defer", "for", "return", "pub"}.isdisjoint(s_val), s_val

        # Type position (`v: |`), Error position (`-> i64 ! |`), Storage tag (`<|>`)
        sig_edit = ctx_base + (
            "pub fun sig_test(v: ) -> i64 !  {\n"
            "    buf := vec.new[u8]()<>;\n"
            "    return 0;\n"
            "}\n"
        )
        set_ctx(10, sig_edit)
        sig_line = line_of(sig_edit, "pub fun sig_test")
        type_pos = comp_at(sig_line, 20)
        assert {"Point", "Color", "i64", "usize", "MyErr"}.issubset(type_pos), type_pos
        assert {"break", "continue", "total", "use_ctx", "let"}.isdisjoint(type_pos), type_pos

        err_pos = comp_at(sig_line, 31)
        assert {"MyErr", "AllocErr", "IoErr"}.issubset(err_pos), err_pos
        assert {"Point", "i64", "break", "continue", "total"}.isdisjoint(err_pos), err_pos

        storage_pos = comp_at(sig_line + 1, 25)
        assert {"out", "heap", "static"}.issubset(storage_pos), storage_pos
        assert {"break", "continue", "Point"}.isdisjoint(storage_pos), storage_pos

        client.notify("textDocument/didClose", {"textDocument": {"uri": ctx_uri}})
        print("[PASS] context-aware autocompletion (struct fields, types, errors, storage, loops/closures, match, impl, comments/strings, top-level)")

        # 6b. Comptime, const-generic, and std/meta reflection autocompletion
        ct_path = Path(tmp) / "comptime_ctx.tin"
        ct_uri = ct_path.as_uri()
        ct_base = (
            'import meta "std:meta"\n'
            "\n"
            "type Color enum[u8] {\n"
            "    Red = 1;\n"
            "    Blue = 2;\n"
            "}\n"
            "\n"
            "type Boxed[const N: usize] struct {\n"
            "    data: [u8; N];\n"
            "}\n"
            "\n"
            "fun reflect_test[T, const K: usize](val: &T, c: Color) -> usize {\n"
            "    _sz := meta.size_of[T]();\n"
            "    return K;\n"
            "}\n"
        )
        ct_path.write_text(ct_base)
        client.notify(
            "textDocument/didOpen",
            {"textDocument": {"uri": ct_uri, "languageId": "tinfold", "version": 1, "text": ct_base}},
        )
        client.wait_diagnostics(ct_uri)
        # Wait briefly for Tier-2 semantic cache to populate `import meta "std:meta"`
        client.request("textDocument/documentSymbol", {"textDocument": {"uri": ct_uri}})

        ct_src = (
            'import meta "std:meta"\n'
            "\n"
            "type Color enum[u8] {\n"
            "    Red = 1;\n"
            "    Blue = 2;\n"
            "}\n"
            "\n"
            "type Boxed[const N: usize] struct {\n"
            "    data: [u8; N];\n"
            "}\n"
            "\n"
            "fun reflect_test[T, const K: usize](val: &T, c: Color) -> usize {\n"
            "    meta.\n"
            "    comptime for i, f in @fields[T]() {\n"
            "        _n := f.\n"
            "        _t: f.\n"
            "        _u := \n"
            "    }\n"
            "    match c {\n"
            "        comptime for v in @variants[Color]() {\n"
            "            _vn := v.\n"
            "            _vp: v.\n"
            "            @\n"
            "        }\n"
            "    }\n"
            "    _s := T {  };\n"
            "    _b: Boxed[u8, K];\n"
            "    _c := \n"
            "    return K;\n"
            "}\n"
            "\n"
            "fun gen_head[]() {}\n"
            "fun ret_slice() -> Slice[u] {}\n"
            "fun const_ty[const N: u]() {}\n"
        )
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": ct_uri, "version": 2}, "contentChanges": [{"text": ct_src}]},
        )

        def ct_comp(line_idx: int, col_idx: int) -> set[str]:
            res, _ = client.request(
                "textDocument/completion",
                {"textDocument": {"uri": ct_uri}, "position": {"line": line_idx, "character": col_idx}},
            )
            return {it["label"] for it in res}

        # 1. `meta.` module dot completion
        meta_dot = ct_comp(line_of(ct_src, "    meta."), 9)
        assert {
            "size_of", "align_of", "publish_slice", "publish_value",
            "type_id", "type_name", "type_info", "type_info_by_id", "implements",
            "TypeId", "TypeInfo", "TypeKind", "TypeDetail", "FieldInfo",
            "EnumVariantInfo",
        }.issubset(meta_dot), f"meta. missing items: {meta_dot}"

        # 2. `f.` descriptor dot completion (value vs type position)
        f_val = ct_comp(line_of(ct_src, "_n := f."), 16)
        assert {"name", "offset", "index", "is_priv", "Type"}.issubset(f_val), f_val
        f_ty = ct_comp(line_of(ct_src, "_t: f."), 14)
        assert f_ty == {"Type"}, f"Expected only Type in type position, got {f_ty}"

        # 3. `comptime for` bindings (`i`, `f`) and const generic `K` in scope
        in_cf = ct_comp(line_of(ct_src, "_u := "), 14)
        assert {"i", "f", "K", "comptime"}.issubset(in_cf), in_cf

        # 4. `v.` variant descriptor dot completion (value vs type position)
        v_val = ct_comp(line_of(ct_src, "_vn := v."), 21)
        assert {"name", "index", "tag", "has_payload", "is_struct"}.issubset(v_val), v_val
        v_ty = ct_comp(line_of(ct_src, "_vp: v."), 19)
        assert not v_ty and "Payload" not in v_val, (v_ty, v_val)

        # 5. `@` user-facing reflection forms (and no `@meta_*` without `enable @internals`)
        at_user = ct_comp(line_of(ct_src, "            @"), 13)
        assert {"@fields", "@field", "@field_mut", "@variants", "@variant", "@enum_tag"}.issubset(at_user), at_user
        assert "@meta_size_of" not in at_user and "@meta_type_info" not in at_user, at_user

        # 6. `comptime` inside generic struct literal `T { | }` and expression `_c := |`
        gen_slit = ct_comp(line_of(ct_src, "_s := T {"), 14)
        assert "comptime" in gen_slit, gen_slit
        expr_ct = ct_comp(line_of(ct_src, "_c := "), 10)
        assert {"comptime", "K"}.issubset(expr_ct), expr_ct

        # 7. `const` keyword inside generic parameter brackets `fun gen_head[|]()`,
        #    type completion after `:` in `fun const_ty[const N: u|]()`,
        #    return-type generic args `fun ret_slice() -> Slice[u|]`,
        #    and const generic arg `K` in `Boxed[u8, K|]`
        gen_param = ct_comp(line_of(ct_src, "fun gen_head[]"), 13)
        assert "const" in gen_param, f"Expected const in generic param list, got {gen_param}"
        ret_sl = ct_comp(line_of(ct_src, "fun ret_slice() -> Slice[u]"), 26)
        assert {"u8", "usize"}.issubset(ret_sl) and "const" not in ret_sl, f"Expected types in return Slice[u|], got {ret_sl}"
        const_ty = ct_comp(line_of(ct_src, "fun const_ty[const N: u]"), 23)
        assert "usize" in const_ty and "const" not in const_ty, f"Expected usize after `:`, got {const_ty}"
        boxed_k = ct_comp(line_of(ct_src, "_b: Boxed[u8, K];"), 19)
        assert "K" in boxed_k, f"Expected const param K in Boxed[u8, K|], got {boxed_k}"

        # 8. `@meta_*` shown when `enable @internals` is present
        ct_internal = "enable @internals\n" + ct_src
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": ct_uri, "version": 3}, "contentChanges": [{"text": ct_internal}]},
        )
        at_int = ct_comp(line_of(ct_internal, "            @"), 13)
        assert {"@meta_size_of", "@meta_align_of", "@meta_type_info", "@meta_implements"}.issubset(at_int), at_int

        client.notify("textDocument/didClose", {"textDocument": {"uri": ct_uri}})
        print("[PASS] comptime, const-generic, and std/meta reflection autocompletion")

        # 7. didClose + clean shutdown/exit
        client.notify("textDocument/didClose", {"textDocument": {"uri": main_uri}})
        rc = client.close()
        assert rc == 0, f"Expected exit code 0, got {rc}"
        print("[PASS] didClose + shutdown + exit (rc=0)")

    print("\n--- Latency Summary ---")
    for k, v in latencies.items():
        print(f"  {k}: {v:.2f} ms")


if __name__ == "__main__":
    default_bin = str(Path(__file__).resolve().parents[2] / "build" / "lsp" / "tinfold-lsp")
    binary = sys.argv[1] if len(sys.argv) > 1 else default_bin
    run_tests(binary)
