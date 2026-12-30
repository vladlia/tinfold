#!/usr/bin/env python3
"""Tests for `textDocument/typeDefinition` and `tinfold/typeFunctions` in tinfold-lsp."""

from pathlib import Path
import tempfile
import time
from test_root import Project, to_uri


def main():
    with tempfile.TemporaryDirectory() as tmp:
        p = Project(Path(tmp), {
        "shapes.tin": (
            "pub type Box struct {\n"
            "    w: i64;\n"
            "    h: i64;\n"
            "}\n"
            "\n"
            "pub fun make_box(w: i64, h: i64) -> Box {\n"
            "    return Box { w, h };\n"
            "}\n"
            "\n"
            "pub fun area(b: &Box) -> i64 {\n"
            "    return b.w * b.h;\n"
            "}\n"
            "\n"
            "pub fun scale(b: Box, k: i64) -> Box {\n"
            "    return Box { w = b.w * k, h = b.h * k };\n"
            "}\n"
            "\n"
            "pub fun maybe_box(ok: bool) -> ?Box {\n"
            "    if ok {\n"
            "        return make_box(1, 2);\n"
            "    }\n"
            "    return none;\n"
            "}\n"
            "\n"
            "pub fun identity[T](x: T) -> T {\n"
            "    return x;\n"
            "}\n"
        ),
        "extra.tin": (
            "import shapes \"shapes\"\n"
            "\n"
            "pub fun perimeter(b: &shapes.Box) -> i64 {\n"
            "    return (b.w + b.h) * 2;\n"
            "}\n"
            "\n"
            "pub fun unit_box() -> shapes.Box {\n"
            "    return shapes.make_box(1, 1);\n"
            "}\n"
        ),
        "main.tin": (
            "import shapes \"shapes\"\n"
            "\n"
            "type Wrap struct {\n"
            "    child: shapes.Box;\n"
            "}\n"
            "\n"
            "fun inspect(b: &shapes.Box) -> i64 {\n"
            "    return shapes.area(b);\n"
            "}\n"
            "\n"
            "fun build_local() -> shapes.Box {\n"
            "    return shapes.make_box(3, 4);\n"
            "}\n"
            "\n"
            "fun main() {\n"
            "    bx := shapes.make_box(2, 3);\n"
            "    mb := shapes.maybe_box(true);\n"
            "    n := shapes.area(&bx);\n"
            "    _ := inspect(&bx);\n"
            "    _ := mb;\n"
            "    _ := n;\n"
            "}\n"
        ),
    })
        try:
            run_checks(p)
        finally:
            p.client.close()


def run_checks(p):
    p.open("main.tin")
    shapes_uri = to_uri(p.root / "shapes.tin")

    # 1. textDocument/typeDefinition
    # Local variable usage `bx` -> Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "area(&b|x)")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, loc

    # Local variable declaration `bx := ...` -> Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "b|x := shapes.make_box")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, loc

    # Function call returning Box -> Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "shapes.make_|box(2, 3)")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, loc

    # Optional local `mb` (?Box) -> unwraps to Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "_ := m|b;")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, loc

    # Ref parameter `b: &shapes.Box` -> unwraps to Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "fun inspect(|b: &shapes.Box)")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, (loc, p.ask("hover", "main.tin", "fun inspect(|b: &shapes.Box)"))

    # Declared field `child: shapes.Box` -> Box in shapes.tin
    loc = p.ask("typeDefinition", "main.tin", "ch|ild: shapes.Box;")["result"]
    assert loc is not None and loc["uri"] == shapes_uri and loc["range"]["start"]["line"] == 0, loc

    # Primitive local `n: i64` -> null
    loc = p.ask("typeDefinition", "main.tin", "_ := n|;")["result"]
    assert loc is None, loc

    print("[PASS] textDocument/typeDefinition")

    # 2. tinfold/typeFunctions
    def ask_type_funs(path, marker, **extra):
        for _ in range(80):
            reply = p.client.request_raw("tinfold/typeFunctions", p.params(path, marker, **extra), 30)["result"]
            if reply["status"] != "indexing":
                return reply
            time.sleep(0.05)
        raise AssertionError("tinfold/typeFunctions stayed in indexing state")

    # On variable `bx` (type Box) in main.tin
    res = ask_type_funs("main.tin", "area(&b|x)")
    assert res["status"] == "complete", res
    assert res["type"] == "Box", res
    assert res["canWrap"] is False, res
    by_name = {item["name"]: item for item in res["items"]}

    # Local functions
    assert by_name["inspect"]["tier"] == "local" and by_name["inspect"]["matchRole"] == "arg", by_name["inspect"]
    assert by_name["build_local"]["tier"] == "local" and by_name["build_local"]["matchRole"] == "return", by_name["build_local"]

    # Imported functions (shapes.tin)
    assert by_name["make_box"]["tier"] == "imported" and by_name["make_box"]["matchRole"] == "return", by_name["make_box"]
    assert by_name["area"]["tier"] == "imported" and by_name["area"]["matchRole"] == "arg", by_name["area"]
    assert by_name["scale"]["tier"] == "imported" and by_name["scale"]["matchRole"] == "both", by_name["scale"]
    assert by_name["maybe_box"]["tier"] == "imported" and by_name["maybe_box"]["matchRole"] == "return", by_name["maybe_box"]

    # Workspace functions (extra.tin)
    assert by_name["perimeter"]["tier"] == "workspace" and by_name["perimeter"]["matchRole"] == "arg", by_name["perimeter"]
    assert by_name["unit_box"]["tier"] == "workspace" and by_name["unit_box"]["matchRole"] == "return", by_name["unit_box"]

    # Unconstrained generic `identity[T](x: T) -> T` must NOT match Box!
    assert "identity" not in by_name, by_name.keys()

    # Verify matchParam highlight for return type on `make_box`
    mb = by_name["make_box"]
    s, e = mb["matchParam"]
    assert mb["signature"][s:e] == "Box", mb

    # Query & scope filtering
    qres = ask_type_funs("main.tin", "area(&b|x)", query="unit")
    assert [i["name"] for i in qres["items"]] == ["unit_box"], qres["items"]

    sres = ask_type_funs("main.tin", "area(&b|x)", scope="local")
    assert {i["name"] for i in sres["items"]} == {"inspect", "build_local"}, sres["items"]

    # Local reference in discard `_ := mb;` -> recovers local declaration's type Box
    lres = ask_type_funs("main.tin", "_ := m|b;")
    assert lres["status"] == "complete" and lres["type"] == "Box", lres

    # Declared field `child: shapes.Box` -> resolves field's declared type Box
    fres = ask_type_funs("main.tin", "ch|ild: shapes.Box;")
    assert fres["status"] == "complete" and fres["type"] == "Box", fres
    assert "make_box" in {i["name"] for i in fres["items"]}, fres["items"]

    # On the type declaration `type Box struct` itself in shapes.tin
    p.open("shapes.tin")
    dres = ask_type_funs("shapes.tin", "pub type B|ox struct")
    assert dres["status"] == "complete" and dres["type"] == "Box", dres
    dnames = {i["name"] for i in dres["items"]}
    assert {"make_box", "area", "scale", "maybe_box", "perimeter", "unit_box"}.issubset(dnames), dnames

    # On a primitive type `i64`
    pres = ask_type_funs("shapes.tin", "w: i|64;")
    assert pres["status"] == "complete" and pres["type"] == "i64", pres
    pnames = {i["name"] for i in pres["items"]}
    assert {"make_box", "area", "scale"}.issubset(pnames), pnames

    print("[PASS] tinfold/typeFunctions")


if __name__ == "__main__":
    main()
