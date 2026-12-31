"""Compiler, exhaustive search, incremental refresh and context checks for expression functions."""
import json
import os
import shutil
import subprocess
import tempfile
import sys
import time

import test_root as root

METHOD = "tinfold/expressionFunctions"
MAIN = "fun main() { n: usize = 4; _x := n; }\n"
PAIR = "pub fun pair(x: usize, y: usize) -> usize { return x + y; }\n"


def query(p, needle="_x := |n", *, wait=True, name="main.tin", **kwargs):
    params = p.params(name, needle, limit=500, **kwargs)
    deadline = time.monotonic() + 15
    while True:
        result = p.client.request(METHOD, params)[0]
        if not wait:
            return result
        if result["status"] != "indexing":
            break
        assert time.monotonic() < deadline, "index never became ready"
        time.sleep(.01)
    exhaustive = p.client.request(METHOD, dict(params, exhaustive=True))[0]
    assert result == exhaustive, "Bloom changed the ordered response"
    return result


def test_bare_values():
    prefix = ('fun signed(x: i8) {}\n'
              'fun probe8(x: u8) {}\nfun probe16(x: u16) {}\n'
              'fun probeText(x: &str) {}\nfun probeSize(x: usize) {}\n')
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for setup, token, typ, names in [
            ("", "255", "integer literal", {"probe8", "probe16", "probeSize"}),
            ("", "255u16", "u16", {"probe16"}),
            ("", "0u", "usize", {"probeSize"}),
            ("", "256", "integer literal", {"probe16", "probeSize"}),
            ("", '"abc"', "&str", {"probeText"}),
            ("", '""', "&str", {"probeText"}),
            ("n: usize = 1;", "n", "usize", {"probeSize"}),
            ("n := 256;", "n", "integer literal", {"probe16", "probeSize"}),
            ('n := "hi";', "n", "&str", {"probeText"}),
        ]:
            p.edit("main.tin", prefix + "fun main() { " + setup + "\n    " + token + "\n}\n")
            hit = query(p, "    " + token + "|", query="probe")
            assert hit["type"] == typ and hit["canWrap"], hit
            assert {row["name"] for row in hit["items"]} == names, hit
            assert hit["exprRange"] == {"start": {"line": 6, "character": 4},
                                        "end": {"line": 6, "character": 4 + len(token)}}, hit

        for value, fits in [("-128", True), ("-129", False)]:
            p.edit("main.tin", prefix + "fun main() { " + value + " }")
            hit = query(p, value + "|", query="signed", scope="local")
            assert bool(hit["items"]) == fits and hit["exprRange"]["start"]["character"] == 13
        p.edit("main.tin", prefix + "fun gen[T](x: i8) { _a := x * -128; }")
        hit = query(p, "x * -128|", query="signed", scope="local")
        assert hit["items"] and hit["exprRange"]["start"] == p.place("main.tin", "x * |-128")
        for text in ("fun gen[T](x: [u8; 4|]) {}", "fun gen[T](x: usize) { match x { 1| -> {} _ -> {} } }"):
            p.edit("main.tin", text.replace("|", ""))
            assert query(p, text, wait=False)["status"] == "noExpression"
        for value, typ in [('42', 'integer literal'), ('"abc"', '&str')]:
            p.edit("main.tin", value)
            assert query(p, value + "|")["type"] == typ


def test_integer_wrappers():
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for prefix, term in [("", "wrapping_mul"), ('import num "std:num"\n', "num.wrapping_mul")]:
            p.edit("main.tin", prefix + MAIN)
            rows = query(p, query=term)["items"]
            assert [(r["module"], r["name"]) for r in rows] == [("std:num", "wrapping_mul")] * 2, rows
            assert bool(rows[0]["importEdit"]) == (not prefix), rows
            assert query(p, query="UM.wrapPING_m")["items"] == rows
            assert query(p, query=".wrapping_mul")["items"] == rows
            assert not any(r["name"] == "wrapping_mul" for r in query(p, query="num.mul")["items"])
        for args, expected in [("n, 2", True), ("2, n", True), ("n, m", False), ("n, 256", False),
                               ("true", False), ('"hi"', False), ("2", True), ("2, 3", True)]:
            p.edit("main.tin", "fun main() { n: u8 = 1; m: u16 = 2; _x := " + args + "; }")
            hit = query(p, "_x := " + args + "|", query="wrapping_mul")
            assert bool(hit["items"]) == expected, (args, hit)
            if expected:
                parts = hit["items"][0]["callPlan"]["parts"]
                assert ({"hole": "T"} in parts) == (args in ("2", "2, 3")), parts
        p.edit("main.tin", 'import arithmetic "std:num"\n' + MAIN.replace("usize", "i64"))
        assert query(p, query="arithmetic.wrapping_mul", scope="imported")["items"]
        assert not query(p, query="arithmetic.mul_high")["items"]


def test_generic_body():
    prefix = ("fun probeCopy[U: Copy](a: U) {}\nfun probeSize(a: usize) {}\n"
              "fun gen[T: Copy](x: T) { y := x; _a := y; }\n")
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for calls in ("", "gen[usize](1); gen[bool](true);", "gen[bool](true); gen[usize](1);"):
            p.edit("main.tin", prefix + "fun main() { " + calls + " }\n")
            assert not query(p, "|y := x", query="probe")["canWrap"]
            for needle in ("y := x|", "_a := y|"):
                hit = query(p, needle, query="probe")
                assert hit["type"] == "T" and [i["name"] for i in hit["items"]] == ["probeCopy"], hit

        p.edit("main.tin", 'fun gen[T](x: T) { n := "hi"; n }')
        assert query(p, "; n|")["type"] == "&str"


def test_recovered_ranges():
    text = ('fun signed(x: i8) {} fun unsigned(x: u8) {}\n'
            'fun gen[T](x: usize) { n := -128; alias := n; _v := alias; x = 1; _s := "hello"; }')
    with root.project({"main.tin": text}) as p:
        p.open("main.tin")
        hit = query(p, "_v := alias|", scope="local")
        assert [i["name"] for i in hit["items"]] == ["signed"], hit
        assert hit["exprRange"]["start"] == p.place("main.tin", "_v := |alias")
        assert query(p, "|x = 1")["status"] == "noExpression"
        selection = {"start": p.place("main.tin", "h|ello"), "end": p.place("main.tin", "hello|")}
        hit = query(p, "h|ello", range=selection)
        assert hit["exprRange"] == {"start": p.place("main.tin", '|"hello"'),
                                    "end": p.place("main.tin", '"hello"|')}


def test_cold_import():
    text = 'import ops "ops"\nfun gen[T](x: ops.Value) { _y := x; }'
    with root.project({"main.tin": text, "ops.tin": "pub type Value = usize;"}) as p:
        p.open("main.tin")
        assert query(p, "_y := x|")["type"] == "usize"


def test_missed_notifications():
    with root.project({"main.tin": MAIN, "ops.tin": PAIR}) as p:
        p.open("main.tin")

        def names():
            return {i["name"] for i in query(p, scope="workspace")["items"] if i["name"] in ("pair", "join")}

        assert names() == {"pair"}
        before_dirs = query(p, query="pair")
        for i in range(3):
            folder = p.root / f"temporary{i}"
            folder.mkdir()
            assert query(p, query="pair") == before_dirs
            folder.rmdir()
            assert query(p, query="pair") == before_dirs
        path = p.root / "ops.tin"
        before = path.stat()
        p.write("ops.tin", PAIR.replace("pair", "join"))
        os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
        assert names() == {"join"}
        path.unlink()
        assert not names()
        p.write("nested/new.tin", PAIR)
        assert names() == {"pair"}
        (p.root / "nested/new.tin").unlink()
        (p.root / "nested").rmdir()
        assert not names()
        p.write("nested/new.tin", PAIR)
        assert names() == {"pair"}
        p.open("nested/new.tin")
        p.write("nested/new.tin", PAIR.replace("pair", "join"))
        assert names() == {"pair"}


def test_materialize():
    with root.project({"main.tin": MAIN, "ops.tin": PAIR + "pub fun wrong(x: bool) -> bool { return x; }\n"}) as p:
        p.open("main.tin")
        result = query(p, query="ops")
        items = [i for i in result["items"] if i["module"] == "ops"]
        assert [i["name"] for i in items] == ["pair", "pair"], items
        assert not query(p, "|n: usize")["canWrap"]
        for item in items:
            parts = item["callPlan"]["parts"]
            assert sum(bool(part.get("expression")) for part in parts) == 1
            call = "".join(part.get("text", "n" if part.get("expression") else "1") for part in parts)
            p.write("main.tin", MAIN)
            p.apply({p.uri("main.tin"): [item["importEdit"], {"range": result["exprRange"], "newText": call}]})
            p.check()
            loc = item["sourceLocator"]
            peek = p.client.request("tinfold/resolveSource", {
                "textDocument": {"uri": p.uri("main.tin")}, "path": loc["path"],
                "position": {"line": loc["line"], "character": loc["character"]}})[0]
            assert peek["name"] == "pair"


def test_argument_forms():
    # Check both included and excluded slots against the real type checker.
    forms = {"value": "usize", "shared": "&usize", "mutable": "&!usize", "wrong": "bool"}
    ops = "".join(f"pub fun {name}(_arg: {ty}) {{}}\n" for name, ty in forms.items())
    with root.project({"main.tin": MAIN, "ops.tin": ops}) as p:
        p.open("main.tin")
        items = query(p, query="ops")["items"]
        actual = {i["name"]: part["borrow"] for i in items if i["module"] == "ops"
                  for part in i["callPlan"]["parts"] if part.get("expression")}
        expected = {}
        for function in forms:
            for borrow, prefix in (("none", ""), ("ref", "&"), ("mutRef", "&!")):
                code = MAIN.replace("_x := n", f"ops.{function}({prefix}n)")
                p.write("main.tin", 'import ops "ops"\n' + code)
                check = subprocess.run([root.COMPILER, "check", str(p.root / "main.tin")], capture_output=True)
                if check.returncode == 0:
                    expected[function] = borrow
                    break
        assert "value" in expected and "wrong" not in expected, expected
        assert actual == expected, (actual, expected)


def matches(p, **kwargs):
    return [(i["id"], i["signature"], i["callPlan"], i["importEdit"])
            for i in query(p, query="probe", **kwargs)["items"] if i["module"] == "ops"]


def test_refresh():
    ops = "type Arg = usize;\npub fun probe(x: Arg) -> Arg { return x; }\n"
    files = {"main.tin": MAIN, "ops.tin": ops}
    with root.project(files) as p:
        p.open("main.tin")
        p.open("ops.tin")
        for text in (ops, ops + "// body\n", ops.replace("usize", "bool"), ops.replace("probe", "probe2"), ops):
            p.edit("ops.tin", text)
            with root.project(dict(files, **{"ops.tin": text})) as fresh:
                fresh.open("main.tin")
                expected = matches(fresh)
                assert bool(expected) == ("usize" in text)
                assert matches(p) == expected, text


def test_idle_edits():
    # Leave time for ordinary diagnostics and several idle slices between
    # edits. A transient signature must never reach the search index.
    with root.project({"main.tin": MAIN, "ops.tin": PAIR}) as p:
        p.open("main.tin")
        p.open("ops.tin")
        initial = query(p, query="pair")
        for text in (PAIR.replace("usize", "bool"), PAIR):
            p.edit("ops.tin", text)
            time.sleep(.35)
            assert p.ask("hover", "main.tin", "_x := |n")["result"]
        assert query(p, query="pair") == initial
        p.edit("ops.tin", PAIR.replace("pair", "renamed"))
        assert query(p, query="renamed")["indexRevision"] > initial["indexRevision"]


def test_disk_batch():
    with root.project({"main.tin": MAIN, "ops.tin": PAIR}) as p:
        p.open("main.tin")
        assert query(p, query="pair", scope="workspace")["items"]

        def event(kind):
            p.client.notify("workspace/didChangeWatchedFiles", {"changes": [
                {"uri": p.uri("ops.tin"), "type": kind}]})

        for _ in range(3):
            (p.root / "ops.tin").unlink()
            event(3)
            p.write("ops.tin", PAIR.replace("pair", "new_name"))
            event(1)
        assert len(query(p, query="new_name")["items"]) == 2
        (p.root / "ops.tin").unlink()
        event(3)
        assert not query(p, query="new_name")["items"]


def test_transitive():
    files = {"main.tin": MAIN, "ops.tin": 'import b "b"\npub fun probe(x: b.Arg) -> b.Arg { return x; }\n',
             "b.tin": 'import c "c"\npub type Arg = c.Value;\n', "c.tin": "pub type Value = usize;\n"}
    with root.project(files) as p:
        p.open("main.tin")
        assert matches(p)
        p.write("c.tin", "pub type Value = bool;\n")
        assert not matches(p, wait=False)
        assert not matches(p)
        p.write("c.tin", files["c.tin"])
        assert matches(p)
        p.open("c.tin")
        assert matches(p)
        p.edit("c.tin", "pub type Value = bool;\n")
        assert not matches(p, wait=False)
        assert not matches(p)
        p.edit("c.tin", files["c.tin"])
        assert matches(p)


def test_reverse_edges():
    cycle = 'import m "main"\n' + PAIR
    with root.project({"main.tin": MAIN, "ops.tin": cycle}) as p:
        p.open("main.tin")
        p.open("ops.tin")
        for text in (cycle, PAIR, cycle, "", PAIR):
            p.edit("ops.tin", text)
            assert bool(query(p, query="pair", scope="workspace")["items"]) == (text == PAIR), text


def test_shared_module():
    files = {"main.tin": MAIN, "sub/main.tin": MAIN,
             "types.tin": "pub type Value = usize;\n", "sub/types.tin": "pub type Value = bool;\n",
             "sub/ops.tin": 'import t "types"\npub fun shared_probe(_x: t.Value) {}\n'}
    with root.project(files) as p:
        p.open("main.tin")
        p.open("sub/main.tin")
        for name in ("main.tin", "sub/main.tin", "main.tin"):
            items = query(p, name=name, query="shared_probe")["items"]
            assert bool(items) == (name == "main.tin"), (name, items)


def test_checked_shapes():
    for size in (0, 2):
        code = f"""const N: usize = 2;
fun probe(_x: [usize; N]) {{}}
fun go(xs: [usize; {size}]) {{ _a := xs; }}
fun main() {{}}
"""
        with root.project({"main.tin": code}) as p:
            p.open("main.tin")
            assert bool(query(p, "_a := |xs", query="probe")["items"]) == (size == 2)
    for prefix, call in (("&", "_n := vec.len"), ("&!", "vec.clear")):
        code = f"""import vec "std:vec"
fun main() {{ xs := vec.new[usize](); {call}[usize]({prefix}xs); }}
"""
        with root.project({"main.tin": code, "other.tin": f"pub fun probe(x: {prefix}Slice[usize]) {{}}\n"}) as p:
            p.open("main.tin")
            span = {"start": p.place("main.tin", "|" + prefix + "xs"), "end": p.place("main.tin", prefix + "xs|")}
            items = query(p, "|" + prefix + "xs", range=span, query="probe")["items"]
            assert any(i["name"] == "probe" and any(part.get("borrow") == "none"
                       for part in i["callPlan"]["parts"]) for i in items), items
    for order in ("gen[usize](1); gen[bool](true);", "gen[bool](true); gen[usize](1);"):
        code = "fun probe(x: usize) {} fun gen[T](x: T) { _a := x; } fun main() { " + order + " }"
        with root.project({"main.tin": code}) as p:
            p.open("main.tin")
            assert not query(p, "_a := |x", query="probe", wait=False)["items"]


def test_generic_shapes():
    code = """type Point struct { x: usize; }
type Choice[T] enum[u16] { Empty; One: T; }
fun convert[T, U](xs: &Slice[T]) -> U { @panic("unused"); }
fun take[T: Copy](xs: &Slice[T]) {}
fun accept(x: Choice[usize]) {}
fun reject(x: Choice[bool]) {}
fun probe(xs: &Slice[usize], points: &Slice[Point], choice: Choice[usize]) {
    _a := xs;
    _b := points;
    _c := choice;
}
fun main() {}
"""
    with root.project({"main.tin": code}) as p:
        p.open("main.tin")
        result = query(p, "_c := |choice")
        names = {i["name"] for i in result["items"]}
        assert "accept" in names and "reject" not in names, names
        assert query(p, "_b := |points", query="take")["items"]
        item = next(i for i in query(p, "_a := |xs", query="convert")["items"] if i["name"] == "convert")
        parts = item["callPlan"]["parts"]
        assert [x["hole"] for x in parts if "hole" in x] == ["U"], parts
        assert {"text": "usize"} in parts, parts


        item = next(i for i in query(p, "_b := |points", query="convert")["items"] if i["name"] == "convert")
        assert {"text": "Point"} in item["callPlan"]["parts"], item


def test_callables_and_projections():
    code = """type Point struct { x: usize; }
fun callback(f: fun(usize) -> void) {}
fun take_ref(x: &usize) {}
fun inspect(xs: &Slice[Point], f: fun(usize) -> void) {
    _a := xs[0].x;
    callback(f);
}
fun main() {}
"""
    with root.project({"main.tin": code}) as p:
        p.open("main.tin")
        assert query(p, "callback(|f)", query="callback")["items"]
        start = p.place("main.tin", "|xs[0].x")
        end = p.place("main.tin", "xs[0].x|")
        result = query(p, "xs[0].|x", range={"start": start, "end": end}, query="take_ref")
        assert result["status"] == "complete" and not result["items"], result


def test_impl_evidence():
    code = 'import vec "std:vec"\nfun main() { xs := vec.new[usize](); _n := vec.len[usize](&xs); }\n'
    with root.project({"main.tin": code}) as p:
        p.open("main.tin")
        items = query(p, "&|xs", query="len")["items"]
        assert any(i["module"] == "std:col" and i["name"] == "len" and "C: Len" in i["signature"]
                   for i in items), items


def test_file_aliases():
    for module in ("my-ops", "123ops"):
        with root.project({"main.tin": MAIN, module + ".tin": PAIR}) as p:
            p.open("main.tin")
            item = query(p, query="pair", scope="workspace")["items"][0]
            call = item["qualifier"] + ".pair(n, n)"
            p.write("main.tin", item["importEdit"]["newText"] + MAIN.replace("_x := n", "_x := " + call))
            p.check()


def test_replaced_std():
    with tempfile.TemporaryDirectory() as folder:
        home = root.Path(folder).resolve()
        std = home / "std"
        shutil.copytree(root.REPOSITORY / "std", std)
        (home / "runtime").symlink_to(root.REPOSITORY / "runtime")
        (std / "oldmodule.tin").write_text(PAIR)
        with root.project({"main.tin": MAIN}, home=str(home)) as p:
            p.open("main.tin")

            def modules():
                return {i["module"] for i in query(p, scope="std", query="pair")["items"]}

            assert "std:oldmodule" in modules()
            std.rename(home / "old")
            assert "std:oldmodule" not in modules()
            (home / "old/oldmodule.tin").rename(home / "old/newmodule.tin")
            (home / "old").rename(std)
            assert "std:newmodule" in modules()


def test_directory_events():
    with root.project({"main.tin": MAIN, "sub/ops.tin": PAIR}) as p:
        p.open("main.tin")
        assert query(p, query="pair", scope="workspace")["items"]
        (p.root / "sub/ops.tin").unlink()
        (p.root / "sub").rmdir()
        p.changed("sub")
        assert not query(p, query="pair", scope="workspace")["items"]
        p.write("sub/ops.tin", PAIR)
        p.changed("sub")
        assert query(p, query="pair", scope="workspace")["items"]
        (p.root / "sub/ops.tin").unlink()
        p.changed(".")
        assert not query(p, query="pair", scope="workspace")["items"]


def test_context():
    files = {"one/main.tin": MAIN, "two/main.tin": MAIN, "one/ops.tin": PAIR,
             "two/ops.tin": PAIR.replace("usize", "i32")}
    with root.project(files) as p:
        for folder in ("one", "two"):
            p.open(folder + "/main.tin")
        for folder in ("one", "two", "one"):
            items = query(p, name=folder + "/main.tin", query="pair")["items"]
            assert len([i for i in items if i["module"] == "ops"]) == (2 if folder == "one" else 0), items


def test_manifest_context():
    # The caller and the candidate stay at the same paths throughout.
    def manifest(folder):
        return json.dumps({"name": "app", "source_root": "src", "deps": {"tool": {"path": "../" + folder}}})

    files = {"tinfold.json": manifest("one"), "src/main.tin": MAIN,
             "src/ops.tin": 'import t "tool:types"\npub fun probe(_x: t.Value) {}\n'}
    for folder, ty in (("one", "usize"), ("two", "bool")):
        files[f"../{folder}/tinfold.json"] = json.dumps({"name": "tool", "source_root": "src"})
        files[f"../{folder}/src/types.tin"] = 'import inner "inner"\npub type Value = inner.Value;\n'
        files[f"../{folder}/src/inner.tin"] = f"pub type Value = {ty};\n"
    with root.project(files) as p:
        p.open("src/main.tin")
        for folder in ("one", "two", "one"):
            p.write("tinfold.json", manifest(folder))
            if folder == "one":
                p.changed("tinfold.json")
            assert bool(matches(p, name="src/main.tin")) == (folder == "one"), folder

    # The opened workspace may itself be the source folder.
    def parent_manifest(folder):
        return json.dumps({"name": "app", "source_root": "project", "deps": {"tool": {"path": folder}}})

    above = {k: v for k, v in files.items() if k.startswith("../")}
    above.update({"main.tin": MAIN, "ops.tin": files["src/ops.tin"], "../tinfold.json": parent_manifest("one")})
    with root.project(above) as p:
        p.open("main.tin")
        assert matches(p)
        for folder in ("two", "one"):
            p.write("../tinfold.json", parent_manifest(folder))
            assert bool(matches(p)) == (folder == "one"), folder


def test_imports():
    main = MAIN.replace("n: usize", "ops := true; _b := ops; n: usize")
    with root.project({"main.tin": main, "ops.tin": PAIR, "via.tin": 'import m "main"\n',
                       "cycle.tin": 'import via "via"\n' + PAIR}) as p:
        p.open("main.tin")
        items = query(p, query="pair")["items"]
        assert not any(item["module"] == "cycle" for item in items)
        item = next(item for item in items if item["module"] == "ops")
        assert item["qualifier"] != "ops"
        assert item["importEdit"]["newText"].startswith(f'import {item["qualifier"]} "ops"')


def test_scopes():
    files = {"main.tin": 'import used "used"\n' + PAIR + MAIN, "used.tin": PAIR, "ops.tin": PAIR}
    with root.project(files) as p:
        p.open("main.tin")
        all_items = query(p, query="pair")["items"]
        # Switch repeatedly without an exhaustive request evicting the cached order.
        replies = []
        for scope in ("local", "workspace", "imported", "std", "all", "workspace"):
            expected = [i for i in all_items if scope == "all" or i["tier"] == scope]
            assert expected or scope == "std"
            args = p.params("main.tin", "_x := |n", query="pair", scope=scope, limit=1)
            reply = p.client.request(METHOD, args)[0]
            assert reply["items"] == expected[:1] and reply["totalMatched"] == len(expected), scope
            replies.append((args, reply))
        for args, reply in replies:
            assert reply == p.client.request(METHOD, dict(args, exhaustive=True))[0]


def test_after_expression():
    prefix = "fun inc(n: usize) -> usize { return n + 1; }\nfun main() { n: usize = 4; _x := "
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for expr, gap in (("n", ""), ("inc(n)", ""), ("inc(n)", "  "), ('"Ada"', "\t")):
            p.edit("main.tin", prefix + expr + gap + "\n}\n")
            reply = query(p, "_x := " + expr + gap + "|")
            assert reply["canWrap"] and reply["exprRange"] == {
                "start": p.place("main.tin", "_x := |" + expr),
                "end": p.place("main.tin", "_x := " + expr + "|")}, reply.get("exprRange")
        # Touching the start of the next expression selects it, even inside a larger call.
        for gap in (" ", "\t"):
            p.edit("main.tin", prefix + "inc(n +" + gap + "inc(n)); }")
            reply = query(p, "n +" + gap + "|inc(n)")
            assert reply["exprRange"] == {"start": p.place("main.tin", "n +" + gap + "|inc(n)"),
                                           "end": p.place("main.tin", "n +" + gap + "inc(n)|")}
        for gap in ("; ", "\n  "):
            p.edit("main.tin", prefix + "inc(n)" + gap + "\n}\n")
            assert query(p, "_x := inc(n)" + gap + "|")["status"] == "noExpression"


def test_selection():
    text = 'fun main() {\r\n    /* 🐦 */ _x := "word";\r\n}\r\n'
    with root.project({"main.tin": text}) as p:
        p.open("main.tin", text)
        start = p.place("main.tin", '|"word"')
        end = p.place("main.tin", '"word"|')
        for a, b in ((start, end), (end, start)):
            result = query(p, "wo|rd", range={"start": a, "end": b})
            assert result["exprRange"] == {"start": start, "end": end}, result.get("exprRange")


def test_nonadjacent_borrows():
    # Exercise both ends of the eight-slot mask with non-place arguments between them.
    prefix = ('fun ends(a: &!i64, b: i64, c: i64, d: i64, e: i64, f: i64, g: i64, h: &!i64) {}\n'
              'fun main() { n: i64 = 0; m: i64 = 1;\n    ')
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for last, allowed in (("m", True), ("n", False)):
            expr = "n, 0x10, 0b1, 2, 3, 4, 5, " + last
            p.edit("main.tin", prefix + expr + "\n}")
            result = query(p, expr + "|", scope="local")
            assert result["canWrap"] and len(result["argRanges"]) == 8, result
            assert any(item["name"] == "ends" for item in result["items"]) == allowed, result


def test_multi_arg():
    with root.project({"main.tin": "fun main() { 255u16, 0u, 2 }"}) as p:
        p.open("main.tin")
        result = query(p, "255u16, 0u, 2|")
        assert result["type"] == "u16, usize, integer literal", result

    # A broken import must not hide the complete arguments to the left of the caret.
    expr = '"x = {}", [x]'
    body = 'fun main() {\n    x: usize = 13;\n    ' + expr + '\n}\n'
    missing = 'import bad "std:missing"\n'
    with root.project({"main.tin": MAIN}) as p:
        p.open("main.tin")
        for snippet in (missing + body, body + missing, 'bad <= @import("std:missing");\n' + body):
            source = 'import "std:io"\n' + snippet
            p.edit("main.tin", source)
            result = query(p, expr + "|", query="printf")
            assert any(i["name"] == "printf" and i["module"] == "std:io" for i in result["items"]), result
            assert result["exprRange"]["end"] == {"line": source[:source.index(expr)].count("\n"), "character": 17}, result

    text = (
        'import vec "std:vec"\n'
        'fun combine(a: i64, b: i64) -> i64 { return a + b; }\n'
        'fun combine3(a: i64, b: i64, c: i64) -> i64 { return a + b + c; }\n'
        'fun make(x: i64) -> i64 { return x; }\n'
        'fun main() {\n'
        '    a: i64 = 1;\n'
        '    b: i64 = 2;\n'
        '    v := vec.new[u8]();\n'
        '    _r := make(a), b + 1\n'
        '    _p := v, b\'x\'\n'
        '}\n'
    )
    with root.project({"main.tin": text}) as p:
        p.open("main.tin", text)
        # query() already asserts exhaustive-vs-Bloom equivalence.
        res = query(p, "make(a), b + 1|", scope="local")
        assert res["canWrap"] and res["type"] == "i64, i64", res
        assert res["exprRange"] == {
            "start": p.place("main.tin", "_r := |make(a), b + 1"),
            "end": p.place("main.tin", "_r := make(a), b + 1|"),
        }
        assert res["argRanges"] == [
            {"start": p.place("main.tin", "_r := |make(a)"), "end": p.place("main.tin", "_r := make(a)|")},
            {"start": p.place("main.tin", "make(a), |b + 1"), "end": p.place("main.tin", "make(a), b + 1|")},
        ]
        names = [i["name"] for i in res["items"]]
        assert names[:2] == ["combine", "combine3"], names
        push_res = query(p, "v, b'x'|", query="push", scope="imported")
        push = next(i for i in push_res["items"] if i["name"] == "push" and i["module"] == "std:vec")
        assert push["callPlan"]["parts"] == [
            {"text": "vec.push("},
            {"expression": True, "index": 0, "borrow": "mutRef"},
            {"text": ", "},
            {"expression": True, "index": 1, "borrow": "none"},
            {"text": ")"},
        ], push["callPlan"]
        # Explicit selection of two arguments also works, including nested inside a call.
        sel = query(p, "make(a)|", scope="local", range={
            "start": p.place("main.tin", "_r := |make(a), b + 1"),
            "end": p.place("main.tin", "_r := make(a), b + 1|"),
        })
        assert sel["argRanges"] == res["argRanges"] and sel["items"] == res["items"]

        # Nested selection inside a valid call resolves directly from the checked index.
        nested = (
            'fun combine(a: i64, b: i64) -> i64 { return a + b; }\n'
            'fun make(x: i64) -> i64 { return x; }\n'
            'fun conv[T, U](x: T, xs: &Slice[T]) -> U { @panic("x"); }\n'
            'fun main() {\n'
            '    a: i64 = 1;\n'
            '    b: i64 = 2;\n'
            '    _n := combine(make(a), b + 1);\n'
            '    s: &Slice[u8] = b"hi";\n'
            '    _c := 1, s\n'
            '}\n'
        )
        p.edit("main.tin", nested)
        nsel = query(p, "combine(|make(a)", scope="local", range={
            "start": p.place("main.tin", "combine(|make(a), b + 1)"),
            "end": p.place("main.tin", "combine(make(a), b + 1|)"),
        })
        assert nsel["type"] == "i64, i64" and any(i["name"] == "combine" for i in nsel["items"]), nsel
        # Deferred integer literal in `1, s` must infer `[u8, U]`, not `[integer literal, U]`.
        conv_res = query(p, "_c := 1, s|", scope="local")
        conv = next(i for i in conv_res["items"] if i["name"] == "conv")
        assert conv["callPlan"]["parts"][:4] == [
            {"text": "conv["},
            {"text": "u8"},
            {"text": ", "},
            {"hole": "U"},
        ], conv["callPlan"]
        # Caret at the start of the first expression (or inside a string with `}` / `;`) still finds the full list.
        first_res = query(p, "_c := |1, s", scope="local")
        assert first_res["argRanges"] == conv_res["argRanges"], first_res
        p.edit("main.tin", 'import "std:io"\nfun main() {\n    x: usize = 1;\n    "x = {}", [x]\n}\n')
        fmt_res = query(p, '"x = |{}", [x]', query="printf")
        assert len(fmt_res["argRanges"]) == 2 and any(i["name"] == "printf" for i in fmt_res["items"]), fmt_res


if __name__ == "__main__":
    root.SERVER = sys.argv[1] if len(sys.argv) > 1 else root.SERVER
    root.COMPILER = sys.argv[2] if len(sys.argv) > 2 else os.getenv("TINFOLD", root.COMPILER)
    for test in (test_bare_values, test_integer_wrappers, test_generic_body, test_recovered_ranges, test_cold_import, test_missed_notifications,
                 test_materialize, test_argument_forms, test_refresh, test_idle_edits, test_disk_batch, test_transitive, test_context,
                 test_manifest_context, test_imports, test_scopes, test_after_expression, test_selection, test_multi_arg,
                 test_nonadjacent_borrows, test_reverse_edges, test_shared_module, test_checked_shapes, test_generic_shapes,
                 test_callables_and_projections, test_impl_evidence, test_file_aliases, test_replaced_std, test_directory_events):
        test()
        print("[PASS]", test.__name__)
