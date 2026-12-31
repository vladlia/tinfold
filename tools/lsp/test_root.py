#!/usr/bin/env python3
"""Tests of what tinfold-lsp knows about the whole root: files that are not open, renames, quick fixes and libraries.

Usage: test_root.py [server] [compiler]"""

import contextlib
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_lsp import LspClient, to_uri

REPOSITORY = Path(__file__).resolve().parents[2]
SERVER = str(REPOSITORY / "build/lsp/tinfold-lsp")
COMPILER = next((str(p) for p in (REPOSITORY / "build/release2/tinfold", REPOSITORY / "build/stage2/tinfold")
                 if p.exists()), "tinfold")
REFUSED, CANCELLED = -32803, -32800

SHAPES = """// What can be drawn.
pub type Drawn trait {
    fun area(self: &Self) -> usize;
}

pub type Square struct {
    side: usize;
}

impl Drawn for Square {
    fun area(self: &Self) -> usize {
        return self.side * self.side;
    }
}

pub fun square(side: usize) -> Square {
    return Square { side };
}

pub fun unused[T: Drawn](_shape: &T, square_of: &Square) -> usize {
    return square_of.side;
}
"""
SIZES = """import shapes "shapes"

pub fun total() -> usize {
    /* 🐦 */ s := shapes.square(3);
    return s.side + shapes.Drawn.area[shapes.Square](&s);
}
"""
MAIN = """import sizes "sizes"
import shapes "shapes"

fun main() {
    _n := sizes.total() + shapes.square(2).side;
}
"""


class Project:
    """A folder with files, and a server that has it as its root."""

    def __init__(self, folder: Path, files: dict, **options):
        self.root = folder.resolve() / "project"
        for name, text in files.items():
            self.write(name, text)
        self.versions, self.texts = {}, {}
        self.client = LspClient(SERVER)
        self.capabilities = self.client.request("initialize", {
            "rootUri": to_uri(self.root),
            "capabilities": {"workspace": {"didChangeWatchedFiles": {"dynamicRegistration": True}}},
            "initializationOptions": {"home": str(REPOSITORY), **options}})[0]["capabilities"]
        self.client.notify("initialized", {})

    def write(self, name: str, text: str):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def uri(self, name: str) -> str:
        return to_uri(self.root / name)

    def open(self, name: str, text: str | None = None):
        self.texts[name] = (self.root / name).read_text() if text is None else text
        self.versions[name] = 1
        self.client.notify("textDocument/didOpen", {"textDocument": {
            "uri": self.uri(name), "languageId": "tinfold", "version": 1, "text": self.texts[name]}})

    def edit(self, name: str, text: str):
        self.versions[name] += 1
        self.texts[name] = text
        self.client.notify("textDocument/didChange", {
            "textDocument": {"uri": self.uri(name), "version": self.versions[name]}, "contentChanges": [{"text": text}]})

    def changed(self, *names: str):
        self.client.notify("workspace/didChangeWatchedFiles", {"changes": [
            {"uri": self.uri(name), "type": 2} for name in names]})

    def place(self, name: str, needle: str) -> dict:
        """The position of `needle`, or of the part of it after `|`."""
        text = self.texts[name]
        before, _, after = needle.rpartition("|")
        at = text.index(before + after) + len(before)
        line = text[:at].rpartition("\n")[2]
        return {"line": text.count("\n", 0, at), "character": len(line.encode("utf-16-le")) // 2}

    def params(self, name: str, needle: str, **more) -> dict:
        return {"textDocument": {"uri": self.uri(name)}, "position": self.place(name, needle), **more}

    def ask(self, method: str, name: str, needle: str, **more) -> dict:
        return self.client.request_raw("textDocument/" + method, self.params(name, needle, **more), 30)

    def uses(self, name: str, needle: str, declaration=True) -> list:
        found = self.ask("references", name, needle, context={"includeDeclaration": declaration})["result"]
        return sorted((self.name_of(r["uri"]), r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in found)

    def name_of(self, uri: str) -> str:
        return uri.removeprefix(to_uri(self.root) + "/")

    def symbols(self, query: str) -> list:
        found, _ = self.client.request("workspace/symbol", {"query": query})
        return [(s["name"], self.name_of(s["location"]["uri"])) for s in found]

    def problems(self, name: str) -> list:
        """The diagnostics that the server shows for the text as it is now."""
        self.ask("documentSymbol", name, "")
        shown = [n["params"] for n in self.client.notifications
                 if n.get("method") == "textDocument/publishDiagnostics" and n["params"]["uri"] == self.uri(name)]
        return shown[-1]["diagnostics"]

    def apply(self, changes: dict):
        """Writes the edits to the files, last one first."""
        for uri, edits in changes.items():
            path = Path(uri.removeprefix("file://"))
            lines = path.read_text().split("\n")
            starts = [0]
            for line in lines:
                starts.append(starts[-1] + len((line + "\n").encode("utf-16-le")))
            data = path.read_text().encode("utf-16-le")
            offset = lambda p: starts[p["line"]] + 2 * p["character"]
            for e in sorted(edits, key=lambda e: offset(e["range"]["start"]), reverse=True):
                data = data[:offset(e["range"]["start"])] + e["newText"].encode("utf-16-le") + data[offset(e["range"]["end"]):]
            path.write_text(data.decode("utf-16-le"))

    def check(self, name: str = "main.tin"):
        done = subprocess.run([COMPILER, "check", str(self.root / name)], capture_output=True, text=True)
        assert done.returncode == 0, done.stderr


@contextlib.contextmanager
def project(files: dict, **options):
    with tempfile.TemporaryDirectory(prefix="tinfold-lsp-root-") as folder:
        p = Project(Path(folder), files, **options)
        yield p
        assert p.client.close() == 0


def shapes_project(**options):
    return project({"shapes.tin": SHAPES, "sizes.tin": SIZES, "main.tin": MAIN}, **options)


def test_references():
    with shapes_project() as p:
        p.open("shapes.tin")
        square = [("main.tin", 4, 33), ("shapes.tin", 15, 8), ("sizes.tin", 3, 25)]
        assert p.uses("shapes.tin", "fun |square") == square, p.uses("shapes.tin", "fun |square")
        assert p.uses("shapes.tin", "fun |square", declaration=False) == [square[0], square[2]]
        # A field has uses in closed files, in a pun and in a generic function that nothing uses.
        side = p.uses("shapes.tin", "    |side: usize;")
        assert [(f, l) for f, l, _ in side] == [
            ("main.tin", 4), ("shapes.tin", 6), ("shapes.tin", 11), ("shapes.tin", 11), ("shapes.tin", 16),
            ("shapes.tin", 20), ("sizes.tin", 4)], side
        area = p.uses("shapes.tin", "    fun |area(self: &Self) -> usize;")
        assert [(f, l) for f, l, _ in area] == [("shapes.tin", 2), ("shapes.tin", 10), ("sizes.tin", 4)], area
        assert p.uses("shapes.tin", "|// What") == []
        # The text in the editor wins over the file, and what is saved wins over what was read before.
        p.open("sizes.tin", SIZES.replace("shapes.square(3)", "shapes.square(shapes.square(3).side)"))
        assert len(p.uses("shapes.tin", "fun |square")) == 4
        p.write("main.tin", 'fun main() {\n}\n')
        p.write("more/new.tin", 'import shapes "shapes"\npub fun one() -> shapes.Square {\n    return shapes.square(1);\n}\n')
        p.changed("main.tin", "more")
        found = p.uses("shapes.tin", "fun |square")
        assert [f for f, _, _ in found] == ["more/new.tin", "shapes.tin", "sizes.tin", "sizes.tin"], found


def test_rename():
    with shapes_project() as p:
        p.open("shapes.tin")
        for needle, name in [("fun |square", "make"), ("    |side: usize;", "width"), ("type |Square", "Box"),
                             ("    fun |area(self: &Self) -> usize;", "surface"), ("type |Drawn", "Shape")]:
            answer = p.ask("rename", "shapes.tin", needle, newName=name)
            p.apply(answer["result"]["changes"])
            p.check()
            p.edit("shapes.tin", (p.root / "shapes.tin").read_text())
            p.changed("sizes.tin", "main.tin")
        assert "🐦 */ s := shapes.make(3)" in (p.root / "sizes.tin").read_text()


def test_imports_without_a_name():
    """An import can take its name from its path, and can say that the module is one of the library."""
    lib = "pub fun two() -> usize {\n    return 2;\n}\n"
    files = {"tinfold.json": json.dumps({"deps": {"kit": {"path": "tool"}}}), "tool/text.tin": lib, "tool/words.tin": lib,
             "far.tin": 'import text "kit:text"\n\npub fun far() -> usize {\n    return text.two();\n}\n',
             "main.tin": 'import // Counts.\n    "tool/text"\n\nfun main() {\n    _n := text.two();\n}\n'}
    with project(files) as p:
        p.open("main.tin")
        p.apply(p.ask("rename", "main.tin", ":= |text", newName="words")["result"]["changes"])
        assert (p.root / "main.tin").read_text() == files["main.tin"].replace('    "tool', ' words    "tool').replace("text.two", "words.two")
        p.check()
        assert [f for f, _, _ in p.uses("main.tin", "text.|two", declaration=False)] == ["main.tin"]


def test_namespace_paths():
    """A slash and a colon select different modules even with the same logical path."""
    source = ('import local "image/png"\nimport ext "image:png"\n'
              'fun main() { _n := local.size() + ext.size(); }\n')
    files = {"tinfold.json": json.dumps({"deps": {"image": {"path": "../dep"}}}),
             "image/png.tin": "pub fun size() -> usize { return 1; }\n",
             "../dep/png.tin": "pub fun size() -> usize { return 2; }\n",
             "main.tin": source}
    with project(files) as p:
        p.open("main.tin")
        assert p.problems("main.tin") == [], p.problems("main.tin")
        for alias, target in (("local", p.root / "image/png.tin"), ("ext", p.root.parent / "dep/png.tin")):
            assert p.ask("definition", "main.tin", alias + ".|size")["result"]["uri"] == to_uri(target)
        p.edit("main.tin", 'import "image"\n')
        names = {item["label"] for item in p.ask("completion", "main.tin", '"image|')["result"]}
        assert {"image/png", "image:png"} <= names, names

    # Both names can even refer to a single physical file. References still
    # follow the selected module, including when the external import is second.
    files["tinfold.json"] = json.dumps({"deps": {"image": {"path": "image"}}})
    with project(files) as p:
        p.open("main.tin")
        for alias in ("local", "ext"):
            needle = alias + ".|size"
            assert p.uses("main.tin", needle, declaration=False) == [
                ("main.tin", 2, p.place("main.tin", needle)["character"])]
        p.open("image/png.tin")
        assert len(p.uses("image/png.tin", "fun |size", declaration=False)) == 2


def test_values_with_branches():
    """A list can hold an `if` or a `match`, also while the server looks for lists that aren't closed."""
    text = """fun both(a: usize, b: usize) -> usize {
    return a + b;
}

fun main() {
    n: usize = 2;
    _s := both(if n > 1 { n } else { 0 }, match n { 2 -> n, _ -> 1 });
}
"""
    with project({"main.tin": text}) as p:
        p.open("main.tin")
        assert p.problems("main.tin") == [], p.problems("main.tin")
        assert [line for _, line, _ in p.uses("main.tin", "    |n: usize")] == [5, 6, 6, 6, 6]
        p.edit("main.tin", text.replace("both(if n > 1 { n } else { 0 }, match n { 2 -> n, _ -> 1 })", "both(n, "))
        codes = [d["code"] for d in p.problems("main.tin")]
        assert codes == ["E0201", "E0505"], codes


def test_rename_is_refused():
    with shapes_project() as p:
        p.open("shapes.tin")
        p.open("main.tin")

        def refusal(name, needle, new):
            answer = p.ask("rename", name, needle, newName=new)
            assert answer.get("error", {}).get("code") == REFUSED, answer
            return answer["error"]["message"]
        assert "clash" in refusal("shapes.tin", "fun |square", "unused")
        assert "can't be a name" in refusal("shapes.tin", "fun |square", "fun")
        p.edit("main.tin", MAIN.replace("    _n", "    width: usize = 1;\n    _m := width;\n    _n"))
        assert "clash" in refusal("main.tin", "|_m", "width")
        p.write("sizes.tin", SIZES.replace("return", "return return"))
        p.changed("sizes.tin")
        assert "sizes.tin" in refusal("shapes.tin", "fun |square", "make")


def test_workspace_symbols():
    with shapes_project() as p:
        assert p.symbols("square")[:2] == [("square", "shapes.tin"), ("Square", "shapes.tin")] or \
            p.symbols("square")[:2] == [("Square", "shapes.tin"), ("square", "shapes.tin")], p.symbols("square")
        assert p.symbols("ttl") == [("total", "sizes.tin")]
        assert ("area", "shapes.tin") in p.symbols("area")
        p.open("sizes.tin", SIZES.replace("total", "sum"))
        assert p.symbols("total") == [] and p.symbols("sum") == [("sum", "sizes.tin")]
        p.write("late.tin", "pub const LIMIT: usize = 3;\n")
        p.changed("late.tin")
        assert p.symbols("limit") == [("LIMIT", "late.tin")]
        (p.root / "late.tin").unlink()
        p.changed("late.tin")
        assert p.symbols("limit") == []


FIXES = """// Counts what it is given.

import vec "std:vec"
import bytes "std:bytes"

fun main() {
    count: usize = 3;
    first := bytes.find_byte(b"ab", b'b');
}
"""


def test_quick_fixes():
    with project({"main.tin": FIXES, "tool/text.tin": "pub fun size() -> usize {\n    return 1;\n}\n"}) as p:
        p.open("main.tin")

        def fixes(needle, **context):
            at = p.place("main.tin", needle)
            return p.client.request("textDocument/codeAction", {
                "textDocument": {"uri": p.uri("main.tin")}, "range": {"start": at, "end": at},
                "context": {"diagnostics": [], **context}})[0]

        assert fixes("fun |main") == [] and not fixes("import |vec", only=["refactor"])
        for needle in ("import |vec", "    |count", "    |first"):
            action, = fixes(needle, only=["quickfix"])
            problem, = action["diagnostics"]
            p.apply(action["edit"]["changes"])
            p.edit("main.tin", (p.root / "main.tin").read_text())
            assert problem["message"] not in [d["message"] for d in p.problems("main.tin")], action
            p.check()
        assert p.problems("main.tin") == [], p.problems("main.tin")
        assert "std:vec" not in p.texts["main.tin"] and "_count: usize" in p.texts["main.tin"]
        # An import goes as a whole, and the code that shares its lines stays.
        rest = "fun main() {}\n"
        for unused, left in [('import vec "std:vec" ', ""), ('import\n    vec\n    "std:vec" // Lists.\n', ""),
                             ('import "std:vec"\n', ""), ('import vec "std:vec" /* Lists\nand more. */\n', "/* Lists\nand more. */\n")]:
            p.write("main.tin", unused + rest)
            p.edit("main.tin", unused + rest)
            action, = fixes("|vec")
            p.apply(action["edit"]["changes"])
            assert (p.root / "main.tin").read_text().lstrip() == left + rest, unused
        # A name that stands for a module of the library or of the root.
        for text, module in [("// Runs.\nfun main() {\n    _a := vec.new[u8]();\n}\n", "std:vec"),
                             ('import vec "std:vec"\n\nfun main() {\n    _a := vec.new[u8]();\n    _b := text.size();\n}\n', "tool/text")]:
            p.write("main.tin", text)
            p.edit("main.tin", text)
            action = next(a for a in fixes(":= |" + module.replace(":", "/").split("/")[-1]) if module in a["title"])
            p.apply(action["edit"]["changes"])
            p.edit("main.tin", (p.root / "main.tin").read_text())
            assert p.problems("main.tin") == [], (p.texts["main.tin"], p.problems("main.tin"))
            p.check()


def test_semantic_tokens():
    with shapes_project() as p:
        legend = p.capabilities["semanticTokensProvider"]["legend"]
        p.open("sizes.tin")
        data = p.client.request("textDocument/semanticTokens/full", {"textDocument": {"uri": p.uri("sizes.tin")}})[0]["data"]
        lines = SIZES.split("\n")
        found, line, start = {}, 0, 0
        for i in range(0, len(data), 5):
            start = data[i + 1] + (0 if data[i] else start)
            line += data[i]
            text = lines[line].encode("utf-16-le")[2 * start:2 * (start + data[i + 2])].decode("utf-16-le")
            found[(line, text)] = legend["tokenTypes"][data[i + 3]]
        for place, kind in {(2, "total"): "function", (3, "s"): "variable", (3, "shapes"): "namespace",
                            (3, "square"): "function", (4, "side"): "property"}.items():
            assert found.get(place) == kind, (place, found)


def test_searches_give_way():
    many = {f"part{i}.tin": f'import shapes "shapes"\npub fun part{i}() -> usize {{\n    return shapes.square({i}).side;\n}}\n'
            for i in range(300)}
    with project({"shapes.tin": SHAPES, "main.tin": MAIN, "sizes.tin": SIZES, **many}) as p:
        c = p.client
        p.open("shapes.tin")
        p.open("main.tin")

        def start(number, **more):
            c.send({"jsonrpc": "2.0", "id": number, "method": "textDocument/references", "params": p.params(
                "shapes.tin", "fun |square", context={"includeDeclaration": True}, workDoneToken=number, **more)})

        def progress(number):
            return [n["params"]["value"]["kind"] for n in c.notifications
                    if n.get("method") == "$/progress" and n["params"]["token"] == number]

        def answer(number):
            waiting = [n for n in c.notifications if n.get("id") == number]
            while not waiting:
                c.notifications.append(c._read_message(30))
                waiting = [n for n in c.notifications if n.get("id") == number]
            return waiting[0]

        start(9001)
        # A hover and an edit are answered before the search is, and the edit is part of its answer.
        assert p.ask("hover", "main.tin", "shapes.|square")["result"]
        assert not [n for n in c.notifications if n.get("id") == 9001]
        p.edit("main.tin", MAIN.replace("shapes.square(2)", "shapes.square(shapes.square(2).side)"))
        assert len(answer(9001)["result"]) == 304, len(answer(9001)["result"])
        assert progress(9001)[0] == "begin" and progress(9001)[-1] == "end", progress(9001)

        start(9002)
        c.notify("$/cancelRequest", {"id": 9002})
        t0 = time.monotonic()
        assert answer(9002)["error"]["code"] == CANCELLED
        assert time.monotonic() - t0 < 2 and progress(9002)[-1:] in ([], ["end"])
        # The client is asked to report changes on disk.
        patterns = [w["globPattern"] for n in c.notifications if n.get("method") == "client/registerCapability"
                    for r in n["params"]["registrations"] for w in r["registerOptions"]["watchers"]]
        assert "**/*.tin" in patterns and any("json" in g for g in patterns), patterns


def test_libraries():
    manifest = json.dumps({"name": "app", "source_root": "src", "deps": {"tool": {"path": "../tool"}}})
    main = 'import text "tool:text"\nimport near "near"\n\nfun main() {\n    _n := text.two() + near.three();\n}\n'
    files = {
        "tinfold.json": manifest, "src/main.tin": main,
        "src/near.tin": 'import text "tool:text"\n\npub fun three() -> usize {\n    return text.two() + 1;\n}\n',
        "../tool/tinfold.json": json.dumps({"name": "tool", "source_root": "code"}),
        "../tool/code/one.tin": "pub fun one() -> usize {\n    return 1;\n}\n",
        "../tool/code/text.tin": 'import one "tool:one"\n\npub fun two() -> usize {\n    return one.one() + 1;\n}\n'}
    with project(files) as p:
        p.check("src/main.tin")
        p.open("src/main.tin")
        assert p.problems("src/main.tin") == []
        library = to_uri(p.root.parent / "tool/code/text.tin")
        assert p.ask("definition", "src/main.tin", "text.|two")["result"]["uri"] == library
        assert [f for f, _, _ in p.uses("src/main.tin", "text.|two", declaration=False)] == ["src/main.tin", "src/near.tin"]
        # The library may have uses that the root doesn't show.
        assert p.ask("rename", "src/main.tin", "text.|two", newName="pair")["error"]["code"] == REFUSED
        # A file of the library finds its neighbours by the name of its own package.
        p.open("../tool/code/text.tin")
        assert p.ask("definition", "../tool/code/text.tin", "one.|one")["result"]["uri"].endswith("tool/code/one.tin")
        callers = p.uses("../tool/code/text.tin", "fun |two", declaration=False)
        assert [f for f, _, _ in callers] == ["src/main.tin", "src/near.tin"], callers
        p.edit("src/main.tin", main.replace('"near"', '"to"'))
        offered = [i["label"] for i in p.ask("completion", "src/main.tin", 'near "to|')["result"]]
        assert sorted(offered) == ["tool:one", "tool:text"], offered
        # An error in the manifest is shown, and the rest of the file still works.
        p.edit("src/main.tin", main)
        p.write("tinfold.json", '{"deps": 3')
        p.changed("tinfold.json")
        assert "E0929" in [d["code"] for d in p.problems("src/main.tin")]
        assert p.ask("hover", "src/main.tin", "|_n")["result"]
        p.write("tinfold.json", manifest)
        p.changed("tinfold.json")
        assert p.problems("src/main.tin") == []


def test_import_lists_fix_the_root():
    """A list names its module by the path from the workspace, whatever the manifest says."""
    lists = {"modules": {"src/main": ["src/near"]}, "default": "any"}
    files = {"tinfold.json": json.dumps({"name": "app", "source_root": "src"}), "src/near.tin": "pub const N: usize = 1;\n",
             "src/main.tin": 'import near "src/near"\n\nfun main() {\n    _n := near.N;\n}\n'}
    with project(files, imports=lists) as p:
        p.open("src/main.tin")
        assert p.problems("src/main.tin") == [], p.problems("src/main.tin")


def test_home():
    """`TINFOLD_HOME` holds the toolchain and the libraries that every project can use."""
    with tempfile.TemporaryDirectory(prefix="tinfold-lsp-home-") as folder:
        home = Path(folder).resolve()
        (home / "std").symlink_to(REPOSITORY / "std")
        (home / "runtime").symlink_to(REPOSITORY / "runtime")
        (home / "tool").mkdir()
        (home / "tool/text.tin").write_text("pub fun two() -> usize {\n    return 2;\n}\n")
        (home / "config.json").write_text(json.dumps({"deps": {"tool": {"path": str(home / "tool")}}}))
        main = ('import text "tool:text"\nimport vec "std:vec"\n\n'
                'fun main() {\n    _n := text.two();\n    _v := vec.new[u8]();\n}\n')
        with project({"main.tin": main}, home=str(home)) as p:
            p.open("main.tin")
            assert p.problems("main.tin") == [], p.problems("main.tin")
            assert p.ask("definition", "main.tin", "vec.|new")["result"]["uri"] == to_uri(REPOSITORY / "std/vec.tin")
            assert p.ask("definition", "main.tin", "text.|two")["result"]["uri"] == to_uri(home / "tool/text.tin")


if __name__ == "__main__":
    if len(sys.argv) > 1:
        SERVER = sys.argv[1]
    if len(sys.argv) > 2:
        COMPILER = sys.argv[2]
    failed = 0
    for title, test in [(n, f) for n, f in list(globals().items()) if n.startswith("test_") and callable(f)]:
        try:
            test()
            print(f"[PASS] {title[5:].replace('_', ' ')}")
        except Exception as error:
            failed += 1
            import traceback
            traceback.print_exc()
            print(f"[FAIL] {title[5:].replace('_', ' ')}: {error}")
    sys.exit(failed > 0)
