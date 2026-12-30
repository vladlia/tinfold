#!/usr/bin/env python3
"""Completion resolution & context-scope audit evals for tinfold-lsp."""

from __future__ import annotations

import pathlib
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from test_lsp import LspClient, to_uri


def line_of(src: str, needle: str) -> int:
    for idx, ln in enumerate(src.splitlines()):
        if needle in ln:
            return idx
    raise AssertionError(f"needle not found: {needle!r}")


def run_audit(binary: str) -> int:
    failures: list[str] = []
    passes: list[str] = []

    def check(name: str, cond: bool, detail: object = "") -> None:
        if cond:
            passes.append(name)
            print(f"[PASS] {name}")
        else:
            failures.append(f"{name}: {detail}")
            print(f"[FAIL] {name} -> {detail}")

    with tempfile.TemporaryDirectory(prefix="tinfold-ac-audit-") as td:
        root = pathlib.Path(td)
        doc_path = root / "audit.tin"
        doc_uri = to_uri(doc_path)

        base_src = (
            'import vec "std/vec"\n'
            'import _drop "std/drop"\n'
            "\n"
            "pub type Inner struct {\n"
            "    val: i64;\n"
            "}\n"
            "\n"
            "pub type Outer struct {\n"
            "    inner: Inner;\n"
            "    count: usize;\n"
            "}\n"
            "\n"
            "pub type Box[T] struct {\n"
            "    item: T;\n"
            "}\n"
            "\n"
            "pub type MaybeInner enum {\n"
            "    Some: Inner;\n"
            "    Empty;\n"
            "}\n"
            "\n"
            "pub type MyErr error {\n"
            "    Bad;\n"
            "}\n"
            "\n"
            "pub type Measurable trait {\n"
            "    fun size(c: &Self) -> usize;\n"
            "}\n"
            "\n"
            "impl Measurable for Outer {\n"
            "    fun size(c: &Self) -> usize {\n"
            "        return c.count;\n"
            "    }\n"
            "}\n"
            "\n"
            "fun make_outer() -> Outer {\n"
            "    return Outer { inner = Inner { val = 1 }, count = 2 };\n"
            "}\n"
            "\n"
            "fun fallible() -> Inner ! MyErr {\n"
            "    return Inner { val = 3 };\n"
            "}\n"
            "\n"
            "fun opt_inner() -> ?Inner {\n"
            "    return Inner { val = 4 };\n"
            "}\n"
            "\n"
            "fun generic_use[T](x: T, o: Outer) -> usize {\n"
            "    _x := x;\n"
            "    return o.count;\n"
            "}\n"
            "\n"
            "pub fun driver(o: Outer, u: MaybeInner) -> i64 {\n"
            "    _g := generic_use[i64](1, o);\n"
            "    bx := Box[Inner] { item = o.inner };\n"
            "    arr := vec.new[Inner]();\n"
            "    defer Drop.drop(arr);\n"
            "    _p := vec.push[Inner](&!arr, Inner { val = 5 });\n"
            "    cl: &fun(Inner) -> i64 = |arg| {\n"
            "        return arg.val;\n"
            "    };\n"
            "    _c := cl(o.inner);\n"
            "    for idx in 0..arr.len {\n"
            "        elem := arr[idx];\n"
            "        _ev := elem.val;\n"
            "    }\n"
            "    if got := opt_inner() {\n"
            "        _gv := got.val;\n"
            "    }\n"
            "    res := fallible() or (err) {\n"
            "        _er := err;\n"
            "        return 0;\n"
            "    };\n"
            "    match u {\n"
            "        MaybeInner.Some(payload) -> {\n"
            "            _pv := payload.val;\n"
            "        }\n"
            "        MaybeInner.Empty -> {}\n"
            "    }\n"
            "    let Inner{val} = res;\n"
            "    with arena local_a(4096) {\n"
            "        tmp := vec.new[u8]()<local_a>;\n"
            "        _tl := tmp.len;\n"
            "    }\n"
            "    return val + bx.item.val;\n"
            "}\n"
        )
        doc_path.write_text(base_src)

        client = LspClient(binary)
        client.request("initialize", {"rootUri": to_uri(root), "capabilities": {}})
        client.notify("initialized", {})
        client.notify(
            "textDocument/didOpen",
            {"textDocument": {"uri": doc_uri, "languageId": "tinfold", "version": 1, "text": base_src}},
        )
        ver = 1

        def test_edit(src: str, needle: str, col_offset: int) -> set[str]:
            nonlocal ver
            ver += 1
            client.notify(
                "textDocument/didChange",
                {"textDocument": {"uri": doc_uri, "version": ver}, "contentChanges": [{"text": src}]},
            )
            ln = line_of(src, needle)
            col = src.splitlines()[ln].index(needle) + col_offset
            items, _ = client.request(
                "textDocument/completion",
                {"textDocument": {"uri": doc_uri}, "position": {"line": ln, "character": col}},
            )
            return {it["label"] for it in items}

        # --- PART 1: NAME & DOT RESOLUTION CASES ---

        # 1. impl method &Self parameter dot completion (`return c.`)
        s1 = base_src.replace("return c.count;", "return c.")
        r1 = test_edit(s1, "return c.", len("return c."))
        check("1. impl &Self param dot (`c.`)", {"inner", "count"}.issubset(r1), r1)

        # 2. generic function parameter dot (`o.` inside `generic_use[T]`)
        s2 = base_src.replace("return o.count;", "return o.")
        r2 = test_edit(s2, "return o.", len("return o."))
        check("2. generic fn param dot (`o.`)", {"inner", "count"}.issubset(r2), r2)

        # 3. closure parameter dot (`arg.`)
        s3 = base_src.replace("return arg.val;", "return arg.")
        r3 = test_edit(s3, "return arg.", len("return arg."))
        check("3. closure param dot (`arg.`)", {"val"}.issubset(r3), r3)

        # 4. for-loop local dot (`elem.`)
        s4 = base_src.replace("_ev := elem.val;", "_ev := elem.")
        r4 = test_edit(s4, "_ev := elem.", len("_ev := elem."))
        check("4. for-loop local dot (`elem.`)", {"val"}.issubset(r4), r4)

        # 5. if-let optional binding dot (`got.`)
        s5 = base_src.replace("_gv := got.val;", "_gv := got.")
        r5 = test_edit(s5, "_gv := got.", len("_gv := got."))
        check("5. if-let binding dot (`got.`)", {"val"}.issubset(r5), r5)

        # 6. match enum payload binding dot (`payload.`)
        s6 = base_src.replace("_pv := payload.val;", "_pv := payload.")
        r6 = test_edit(s6, "_pv := payload.", len("_pv := payload."))
        check("6. match payload binding dot (`payload.`)", {"val"}.issubset(r6), r6)

        # 7. chained field dot (`o.inner.`)
        s7 = base_src.replace("return val + bx.item.val;", "return o.inner.")
        r7 = test_edit(s7, "return o.inner.", len("return o.inner."))
        check("7. chained field dot (`o.inner.`)", {"val"}.issubset(r7), r7)

        # 8. generic struct field dot (`bx.` and `bx.item.`)
        s8a = base_src.replace("return val + bx.item.val;", "return bx.")
        r8a = test_edit(s8a, "return bx.", len("return bx."))
        check("8a. generic struct dot (`bx.`)", {"item"}.issubset(r8a), r8a)

        s8b = base_src.replace("return val + bx.item.val;", "return bx.item.")
        r8b = test_edit(s8b, "return bx.item.", len("return bx.item."))
        check("8b. generic struct chained dot (`bx.item.`)", {"val"}.issubset(r8b), r8b)

        # 9. call-result dot (`make_outer().`)
        s9 = base_src.replace("return val + bx.item.val;", "return make_outer().")
        r9 = test_edit(s9, "return make_outer().", len("return make_outer()."))
        check("9. call-result dot (`make_outer().`)", {"inner", "count"}.issubset(r9), r9)

        # 10. indexed element dot (`arr[0].`)
        s10 = base_src.replace("return val + bx.item.val;", "return arr[0].")
        r10 = test_edit(s10, "return arr[0].", len("return arr[0]."))
        check("10. indexed vec element dot (`arr[0].`)", {"val"}.issubset(r10), r10)

        # 11. VecBuffer `.len` / `.cap` dot completion (`arr.`)
        s11 = base_src.replace("return val + bx.item.val;", "return arr.")
        r11 = test_edit(s11, "return arr.", len("return arr."))
        check("11. VecBuffer dot (`arr.` -> len, cap)", {"len", "cap"}.issubset(r11), r11)

        # 12. destructured `let Inner{val} = res;` local `val` in scope
        s12 = base_src.replace("return val + bx.item.val;", "_r12 := ; return val;")
        r12 = test_edit(s12, "_r12 := ", len("_r12 := "))
        check("12. destructured binding `val` in scope", "val" in r12, r12)

        # 13. `or (err)` binding `err` in scope inside `or` block
        s13 = base_src.replace("_er := err;", "_r13 := ;")
        r13 = test_edit(s13, "_r13 := ", len("_r13 := "))
        check("13. `or (err)` binding `err` in scope", "err" in r13, r13)

        # 14. `with arena local_a(...)` arena name in `<|>` storage tag
        s14 = base_src.replace("tmp := vec.new[u8]()<local_a>;", "tmp := vec.new[u8]()<>;")
        r14 = test_edit(s14, "vec.new[u8]()<>", len("vec.new[u8]()<"))
        check("14. `with arena local_a` in `<|>`", "local_a" in r14, r14)

        # --- PART 2: SCOPE & DISALLOWED KEYWORD CHECKS ---

        # 15. `pub |` at top level: only pub-eligible decl keywords (`fun`, `type`, `const`, `alias`), NO `import`/`impl`/`break`
        s15 = base_src + "\npub \n"
        r15 = test_edit(s15, "pub ", len("pub "))
        check(
            "15. after `pub ` at top-level",
            {"fun", "type", "const", "alias"}.issubset(r15) and {"import", "impl", "break", "return"}.isdisjoint(r15),
            r15,
        )

        # 16. `type Foo |`: only type-kind keywords (`struct`, `enum`, `error`, `trait`), NO `break`/`fun`/`return`
        s16 = base_src + "\npub type NewType \n"
        r16 = test_edit(s16, "pub type NewType ", len("pub type NewType "))
        check(
            "16. `type NewType |` type-kind keywords only",
            {"struct", "enum", "error", "trait"}.issubset(r16) and {"fun", "break", "return", "pub"}.isdisjoint(r16),
            r16,
        )

        # 17. Inside struct declaration body `type Foo struct { | }`: field-name pos (only `priv`, NO types/keywords like `i64`/`break`/`fun`)
        s17 = base_src + "\npub type NewStruct struct {\n    \n}\n"
        r17 = test_edit(s17, "pub type NewStruct struct {", 0)
        # query on the empty line inside NewStruct
        ln17 = line_of(s17, "pub type NewStruct struct {") + 1
        items17, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": doc_uri}, "position": {"line": ln17, "character": 4}},
        )
        r17 = {it["label"] for it in items17}
        check(
            "17. struct decl field-name pos (no `break`/`i64`/`Point`)",
            {"break", "continue", "i64", "Outer", "fun"}.isdisjoint(r17),
            r17,
        )

        # 18. Block comment `/* | */` and byte literal `b'|'` -> empty
        s18 = base_src.replace("return val + bx.item.val;", "/* block  */\n    ch := b' ';\n    return val;")
        r18a = test_edit(s18, "/* block  */", len("/* block "))
        ln18b = line_of(s18, "ch := b' '")
        col18b = s18.splitlines()[ln18b].index("b' ") + 2
        items18b, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": doc_uri}, "position": {"line": ln18b, "character": col18b}},
        )
        r18b = {it["label"] for it in items18b}
        check("18. block comment & byte literal empty", r18a == set() and r18b == set(), (r18a, r18b))

        # 19. After `for` loop closes: `break`/`continue` must NOT leak
        s19 = base_src.replace("    if got := opt_inner()", "    \n    if got := opt_inner()")
        ver += 1
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": doc_uri, "version": ver}, "contentChanges": [{"text": s19}]},
        )
        ln19 = line_of(s19, "if got := opt_inner()") - 1
        items19, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": doc_uri}, "position": {"line": ln19, "character": 4}},
        )
        r19 = {it["label"] for it in items19}
        check("19. after `for` loop closes (no `break`/`continue`)", {"break", "continue"}.isdisjoint(r19), r19)

        # 20. `let Outer{ | } = o;` destructuring pattern -> only `Outer` fields, NO keywords
        s20 = base_src.replace("let Inner{val} = res;", "let Outer{  } = o;\n    let Inner{val} = res;")
        r20 = test_edit(s20, "let Outer{ ", len("let Outer{ "))
        check(
            "20. destructuring `let Outer{ | }` fields only",
            r20 == {"inner", "count"},
            r20,
        )

        # 21. Parameter name position `fun f(a: i64, |)` -> NO types/keywords!
        s21 = base_src + "\nfun f_params(a: i64, ) -> i64 { return a; }\n"
        r21 = test_edit(s21, "fun f_params(a: i64, ", len("fun f_params(a: i64, "))
        check(
            "21. param name pos `fun f(a: i64, |)` (no `break`/`fun`/`i64`)",
            {"break", "continue", "fun", "return", "i64", "Outer"}.isdisjoint(r21),
            r21,
        )

        # 22. `fun |` declaration name position at top level -> empty
        s22 = base_src + "\nfun \n"
        ver += 1
        client.notify(
            "textDocument/didChange",
            {"textDocument": {"uri": doc_uri, "version": ver}, "contentChanges": [{"text": s22}]},
        )
        ln22 = len(s22.splitlines()) - 1
        items22, _ = client.request(
            "textDocument/completion",
            {"textDocument": {"uri": doc_uri}, "position": {"line": ln22, "character": 4}},
        )
        r22 = {it["label"] for it in items22}
        check("22. `fun |` decl name pos empty", r22 == set(), r22)

        # 23. short-name / variable-index dot (`arr[idx].`)
        s23 = base_src.replace("elem := arr[idx];", "elem := arr[idx].")
        r23 = test_edit(s23, "elem := arr[idx].", len("elem := arr[idx]."))
        check("23. variable-index dot (`arr[idx].`)", {"val"}.issubset(r23), r23)

        # 24. parenthesized receiver dot (`(o.inner).`)
        s24 = base_src.replace("return val + bx.item.val;", "return (o.inner).")
        r24 = test_edit(s24, "return (o.inner).", len("return (o.inner)."))
        check("24. parenthesized receiver dot (`(o.inner).`)", {"val"}.issubset(r24), r24)

        # 25. generic type decl `type Extra[T] |` -> type-kind keywords only
        s25 = base_src + "\npub type Extra[T] \n"
        r25 = test_edit(s25, "pub type Extra[T] ", len("pub type Extra[T] "))
        check(
            "25. generic `type Extra[T] |` type-kind keywords only",
            {"struct", "enum", "error", "trait"}.issubset(r25) and {"import", "fun", "break"}.isdisjoint(r25),
            r25,
        )

        # 26. non-struct type decl bodies (`enum`) -> NO `priv`, NO `break`/`i64`
        s26a = base_src + "\ntype ExtraU enum {  }\n"
        r26a = test_edit(s26a, "type ExtraU enum { ", len("type ExtraU enum { "))
        s26b = base_src + "\ntype ExtraE enum[u8] {  }\n"
        r26b = test_edit(s26b, "type ExtraE enum[u8] { ", len("type ExtraE enum[u8] { "))
        check(
            "26. enum bodies have no `priv` or keywords",
            r26a == set() and r26b == set(),
            (r26a, r26b),
        )

        # 27. nested tuple & function types in params and struct fields -> types offered
        s27a = base_src + "\nfun extra_t(p: (usize, )) -> i64 { return 0; }\n"
        r27a = test_edit(s27a, "fun extra_t(p: (usize, ", len("fun extra_t(p: (usize, "))
        s27b = base_src + "\nfun extra_cb(cb: &fun()) -> i64 { return 0; }\n"
        r27b = test_edit(s27b, "fun extra_cb(cb: &fun(", len("fun extra_cb(cb: &fun("))
        s27c = base_src + "\ntype ExtraS struct { p: (i64, ); }\n"
        r27c = test_edit(s27c, "type ExtraS struct { p: (i64, ", len("type ExtraS struct { p: (i64, "))
        check(
            "27. nested tuple/fun types in params & struct fields",
            {"i64", "Inner"}.issubset(r27a)
            and {"i64", "Inner"}.issubset(r27b)
            and {"i64", "Inner"}.issubset(r27c)
            and "priv" not in r27c,
            (len(r27a), len(r27b), len(r27c)),
        )

        enum_src = (
            "type Tag enum { A; B; }\n"
            "type UInt = u32;\n"
            "type Item enum { Unit; W: usize; V { x: Tag; y: u8; } }\n"
        )

        def enum_edit(line: str) -> set[str]:
            return test_edit(enum_src + line.replace("§", ""), line.split("§")[0], line.index("§"))

        unsigned = {"u8", "u16", "u32", "u64", "usize", "UInt"}
        r28 = enum_edit("type E enum[§] { A; B: usize; }")
        check("28. payload enum repr", r28 == unsigned | {"Tag"}, r28)
        r29 = enum_edit("type E enum[§] { A; B; }")
        check("29. fieldless enum repr", r29 == unsigned, r29)
        r30 = enum_edit("fun f(i: Item) { if i is § {} }")
        check("30. is-pattern recovery", r30 == {"Item.Unit", "Item.W", "Item.V", "(Item.V { x, y })"}, r30)
        r31 = enum_edit("fun f(i: Item) { _v := Item.V { x = § }; }")
        check("31. enum field expected type", {"Tag.A", "Tag.B", "i"}.issubset(r31), r31)
        r32 = enum_edit("fun f(i: Item) { match i { Item.V(p) -> { _n := p.§; } } }")
        check("32. whole-payload binding", r32 == {"x", "y"}, r32)
        r33 = enum_edit("fun f() { comptime for v in @variants[Item]() { comptime if v.is_struct { _v := v.Payload { § }; } } }")
        check("33. reflected payload fields", r33 == {"x", "y"}, r33)
        r34 = enum_edit("fun f() { comptime for v in @variants[Item]() { _v: v.§; } }")
        check("34. mixed descriptor in type position", not r34, r34)
        r35 = enum_edit("fun f() { comptime for v in @variants[Item]() { comptime if v.has_payload { _v: v.§; } } }")
        check("35. guarded payload type", r35 == {"Payload"}, r35)

        client.close()

    print(f"\nSummary: {len(passes)} passed, {len(failures)} failed")
    return 0 if not failures else 1


if __name__ == "__main__":
    default_bin = str(pathlib.Path(__file__).resolve().parents[2] / "build" / "lsp" / "tinfold-lsp")
    binary = sys.argv[1] if len(sys.argv) > 1 else default_bin
    sys.exit(run_audit(binary))
