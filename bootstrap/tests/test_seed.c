#undef NDEBUG
#include "../src/check/check.h"
#include <assert.h>

static bool run_source(const char *src, Buf *out, Diag *diag) {
    memset(diag, 0, sizeof(*diag));
    buf_clear(out);
    Program prog;
    memset(&prog, 0, sizeof(prog));
    if (!check_compile(str_from_cstr(src), NULL, NULL, &prog, diag)) {
        return false;
    }
    FILE *tmp = tmpfile();
    assert(tmp != NULL);
    FILE *err = tmpfile();
    assert(err != NULL);
    uint8_t exit_code = 0;
    EvalStatus st = eval_run_program(&prog, 0, NULL, tmp, err, &exit_code, diag);
    if (st == EVAL_OK) {
        rewind(tmp);
        uint8_t chunk[256];
        size_t n;
        while ((n = fread(chunk, 1, sizeof(chunk), tmp)) > 0) {
            buf_push_bytes(out, chunk, n);
        }
    }
    fclose(tmp);
    fclose(err);
    program_free(&prog);
    return st == EVAL_OK;
}

static void assert_ok(const char *src, const uint8_t *expect, size_t len) {
    Buf out;
    buf_init(&out, 64);
    Diag d;
    bool ok = run_source(src, &out, &d);
    if (!ok) {
        fprintf(stderr, "FAIL: expected ok, got %s: %s\n", d.code ? d.code : "?", d.msg);
        abort();
    }
    if (out.len != len || (len > 0 && memcmp(out.data, expect, len) != 0)) {
        fprintf(stderr, "FAIL: output mismatch (got %zu bytes, expected %zu)\n", out.len, len);
        abort();
    }
    buf_free(&out);
}

static void assert_err(const char *src, const char *code) {
    Buf out;
    buf_init(&out, 64);
    Diag d;
    bool ok = run_source(src, &out, &d);
    buf_free(&out);
    if (ok) {
        fprintf(stderr, "FAIL: expected error %s, got ok\n", code);
        abort();
    }
    if (!d.code || strcmp(d.code, code) != 0) {
        fprintf(stderr, "FAIL: expected error %s, got %s (%s)\n", code, d.code ? d.code : "NULL", d.msg);
        abort();
    }
}

static void test_arena_mark_restore(void) {
    Arena a;
    arena_init(&a, 256);
    uint8_t *p1 = arena_alloc(&a, 32, 8);
    memset(p1, 0xAA, 32);
    ArenaMark m1 = arena_mark(&a);
    uint8_t *p2 = arena_alloc(&a, 64, 8);
    memset(p2, 0xBB, 64);
    ArenaMark m2 = arena_mark(&a);
    uint8_t *p3 = arena_alloc(&a, 512, 8); /* forces a new chunk */
    memset(p3, 0xCC, 512);
    arena_restore(&a, m2);
    for (int i = 0; i < 64; i++) assert(p2[i] == 0xBB);
    arena_restore(&a, m1);
    for (int i = 0; i < 32; i++) assert(p1[i] == 0xAA);
    /* Allocate again into recycled chunk */
    uint8_t *p4 = arena_alloc(&a, 512, 8);
    memset(p4, 0xDD, 512);
    for (int i = 0; i < 512; i++) assert(p4[i] == 0xDD);
    arena_free(&a);
}

static void test_seed_compute_int(void) {
    uint64_t out = 0;
    /* u8 shift widens to u64, masks count by 63, masks result to u8 */
    assert(seed_compute_int(BIN_SHL, 1, 1, 8, &out) && out == 0);
    assert(seed_compute_int(BIN_SHL, 1, 1, 7, &out) && out == 128);
    assert(seed_compute_int(BIN_SHR, 1, 128, 8, &out) && out == 0);
    assert(seed_compute_int(BIN_ADD, 1, 255, 1, &out) == false);
    assert(seed_compute_int(BIN_WADD, 1, 255, 1, &out) && out == 0);
    assert(seed_compute_int(BIN_SUB, 1, 0, 1, &out) == false);
    assert(seed_compute_int(BIN_WSUB, 1, 0, 1, &out) && out == 255);
    assert(seed_compute_int(BIN_CTZ, 1, 0, 0, &out) && out == 8);
    assert(seed_compute_int(BIN_CLZ, 1, 0, 0, &out) && out == 8);
    assert(seed_compute_int(BIN_CLZ, 1, 1, 0, &out) && out == 7);
}

static void test_native_jobs_config(void) {
    uint32_t j = 0;
    assert(!native_parse_jobs(NULL, &j));
    assert(!native_parse_jobs("", &j));
    assert(!native_parse_jobs("0", &j));
    assert(!native_parse_jobs("00", &j));
    assert(!native_parse_jobs("04", &j));
    assert(!native_parse_jobs("-1", &j));
    assert(!native_parse_jobs("+1", &j));
    assert(!native_parse_jobs(" 4", &j));
    assert(!native_parse_jobs("4x", &j));
    assert(!native_parse_jobs("4294967296", &j));
    assert(!native_parse_jobs("99999999999999999999", &j));
    assert(native_parse_jobs("1", &j) && j == 1);
    assert(native_parse_jobs("8", &j) && j == 8);
    assert(native_parse_jobs("100", &j) && j == 16);
    assert(native_parse_jobs("4294967295", &j) && j == 16);

    /* Precedence and env validation */
    const char *prev_env = getenv("TINFOLD_JOBS");
    char saved_env[64];
    bool had_env = prev_env != NULL;
    if (had_env) snprintf(saved_env, sizeof(saved_env), "%s", prev_env);

    Diag d;
    memset(&d, 0, sizeof(d));
    native_set_jobs(0);
    setenv("TINFOLD_JOBS", "5", 1);
    assert(native_resolve_jobs(&j, &d) && j == 5);
    native_set_jobs(3);
    assert(native_resolve_jobs(&j, &d) && j == 3);
    native_set_jobs(99);
    assert(native_resolve_jobs(&j, &d) && j == 16);
    native_set_jobs(0);
    setenv("TINFOLD_JOBS", "4294967296", 1);
    assert(!native_resolve_jobs(&j, &d));
    setenv("TINFOLD_JOBS", "-2", 1);
    assert(!native_resolve_jobs(&j, &d));
    unsetenv("TINFOLD_JOBS");
    assert(native_resolve_jobs(&j, &d) && j >= 1 && j <= 16);

    if (had_env) setenv("TINFOLD_JOBS", saved_env, 1);
    else unsetenv("TINFOLD_JOBS");
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1] && argv[1][0]) {
        check_set_std_root(argv[1]);
    }
    test_arena_mark_restore();
    test_seed_compute_int();
    test_native_jobs_config();

    assert_err("import \"lib:std/io\"\nfun main() {}", "LEGACY_IMPORT");
    assert_err("import \"ml:tensor\"\nfun main() {}", "UNSUPPORTED_NAMESPACE");
    assert_err("import \"std:io.tin.tin\"\nfun main() {}", "INVALID_IMPORT_PATH");
    assert_err("import \"std:/io\"\nfun main() {}", "INVALID_IMPORT_PATH");
    assert_err("import \"std:../io\"\nfun main() {}", "INVALID_IMPORT_PATH");
    assert_err("import \"std:io/.tin\"\nfun main() {}", "INVALID_IMPORT_PATH");
    assert_err("import \"std:foo:bar\"\nfun main() {}", "INVALID_IMPORT_PATH");

    /* nested_calls_and_precedence */
    {
        const uint8_t exp[] = {0x2a, 0x90, 0x01};
        assert_ok(
            "io <= @import(\"std:io\");\n"
            "fun main() {\n"
            "    a: u8 = compute(2, 20);\n"
            "    b: u16 = wide(300, 50);\n"
            "    emit(a);\n"
            "    io.print_bytes(&b);\n"
            "}\n"
            "fun emit(x: u8) { io.print_bytes(&x); }\n"
            "fun compute(left: u8, right: u8) -> u8 { return (left + right) * 2 - 4 / 2; }\n"
            "fun wide(a: u16, b: u16) -> u16 { return a + b * 2; }\n",
            exp, sizeof(exp));
    }

    /* rejects_invalid_function_cases */
    assert_err("fun f(x: u8) -> u8 { return x; }\nfun main() { a: u8 = f(1, 2); }", "ARITY_MISMATCH");
    assert_err("fun f(x: u8) -> u8 { return x; }\nfun main() { y: u16 = 1; a: u8 = f(y); }", "TYPE_MISMATCH");
    assert_err("fun f(x: u8) -> u8 { return x + 1; }\nfun main() { a: u8 = f(255); }", "TRAP_OVERFLOW");

    /* slices_casts_and_bounds_traps */
    {
        const uint8_t exp[] = {'c', 'd'};
        assert_ok(
            "io <= @import(\"std:io\");\n"
            "fun main() {\n"
            "    s := \"abcdef\";\n"
            "    sub := s[1..5][1..3];\n"
            "    for i in 0..sub.len {\n"
            "        b := sub[i];\n"
            "        io.print_bytes(&b);\n"
            "    }\n"
            "    for i in 3..3 {\n"
            "        b: u8 = @cast(u8, i);\n"
            "        io.print_bytes(&b);\n"
            "    }\n"
            "}\n",
            exp, sizeof(exp));
    }
    assert_err("fun main() { s := \"abc\"; b := s[3]; }", "TRAP_BOUNDS");
    assert_err("fun main() { s := \"abc\"; sub := s[2..1]; }", "TRAP_BOUNDS");
    assert_err("fun main() { big: u16 = 256; small: u8 = @cast(u8, big); }", "TRAP_CAST_OVERFLOW");

    /* optionals_short_circuit_and_branches */
    {
        const uint8_t exp[] = {1, 2, 2, 3};
        assert_ok(
            "io <= @import(\"std:io\");\n"
            "fun check_first(s: &Slice[u8]) -> u8 {\n"
            "    if s.len > 0 && s[0] == 97 { return 1; }\n"
            "    else if s.len == 0 || s[0] == 98 { return 2; }\n"
            "    else { return 3; }\n"
            "}\n"
            "fun main() {\n"
            "    a := check_first(\"abc\");\n"
            "    b := check_first(\"\");\n"
            "    c := check_first(\"bcd\");\n"
            "    d := check_first(\"xyz\");\n"
            "    io.print_bytes(&a); io.print_bytes(&b); io.print_bytes(&c); io.print_bytes(&d);\n"
            "}\n",
            exp, sizeof(exp));
    }
    assert_err("fun main() { x: u8 = none; }", "TYPE_MISMATCH");

    /* payload_enums_and_match_diagnostics */
    assert_err("Val <= enum { Byte: u8; Word: u16; }\nfun main() { x: u16 = 300; v := Val.Byte(x); }", "TYPE_MISMATCH");

    /* byte_literal_rejections */
    assert_err("fun main() { x := b''; }", "LEX_INVALID_BYTE_LITERAL");
    assert_err("fun main() { x := b'ab'; }", "LEX_INVALID_BYTE_LITERAL");
    assert_err("fun main() { x := b'\xc3\xa9'; }", "LEX_INVALID_BYTE_LITERAL");
    assert_err("fun main() { x := b'\\x'; }", "LEX_INVALID_BYTE_LITERAL");
    assert_err("fun main() { x := b'\t'; }", "LEX_INVALID_BYTE_LITERAL");
    assert_err("fun main() { x := b'a; }", "LEX_UNTERMINATED_BYTE_LITERAL");
    assert_err("fun main() { x := b'\\'; }", "LEX_UNTERMINATED_BYTE_LITERAL");

    /* errors_results_and_try_diagnostics */
    assert_err("ErrA <= error { A; }\nfun f() -> u8 ! ErrA { return ErrA.A; }\nfun main() { x := f()?; }", "TYPE_MISMATCH");
    assert_err("ErrA <= error { A; }\nErrB <= error { B; }\nfun f() -> u8 ! ErrA { return ErrA.A; }\nfun g() -> u8 ! ErrB { x := f()?; return x; }\nfun main() {}", "TYPE_MISMATCH");

    /* buffers_ownership_and_defer */
    assert_err("fun main() { buf := heap_reserve[u8](1) or (err) { return; }; defer heap_free(buf); push_within_cap(&!buf, 1); push_within_cap(&!buf, 2); }", "TRAP_BOUNDS");

    /* generic_functions_and_diagnostics */
    {
        const uint8_t exp[] = {9, 44, 1};
        assert_ok(
            "io <= @import(\"std:io\");\n"
            "fun pick_max[T](a: T, b: T) -> T { if a > b { return a; } return b; }\n"
            "fun push_twice[T](buf: &!VecBuffer[T], v: T) { push_within_cap(buf, v); push_within_cap(buf, v); }\n"
            "fun main() {\n"
            "    a := pick_max[u8](3, 9);\n"
            "    b := pick_max[u16](300, 12);\n"
            "    buf := heap_reserve[u8](2) or (err) { return; };\n"
            "    defer heap_free(buf);\n"
            "    push_twice[u8](&!buf, a);\n"
            "    first := buf[0];\n"
            "    io.print_bytes(&first);\n"
            "    io.print_bytes(&b);\n"
            "}\n",
            exp, sizeof(exp));
    }
    assert_err("fun id[T](x: T) -> T { return x; }\nfun main() { a := id[u8, u16](1); }", "ARITY_MISMATCH");
    assert_err("fun id(x: u8) -> u8 { return x; }\nfun main() { a := id[u8](1); }", "ARITY_MISMATCH");

    /* Unbounded generic inference (>32 distinct type parameters) */
    {
        const uint8_t exp[] = {33};
        assert_ok(
            "io <= @import(\"std:io\");\n"
            "fun take33[T0,T1,T2,T3,T4,T5,T6,T7,T8,T9,T10,T11,T12,T13,T14,T15,T16,T17,T18,T19,T20,T21,T22,T23,T24,T25,T26,T27,T28,T29,T30,T31,T32](\n"
            "    a0:T0,a1:T1,a2:T2,a3:T3,a4:T4,a5:T5,a6:T6,a7:T7,a8:T8,a9:T9,a10:T10,a11:T11,a12:T12,a13:T13,a14:T14,a15:T15,a16:T16,a17:T17,a18:T18,a19:T19,a20:T20,a21:T21,a22:T22,a23:T23,a24:T24,a25:T25,a26:T26,a27:T27,a28:T28,a29:T29,a30:T30,a31:T31,a32:T32) -> T32 { return a32; }\n"
            "fun main() {\n"
            "    v: u8 = 33;\n"
            "    r := take33(v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v,v);\n"
            "    io.print_bytes(&r);\n"
            "}\n",
            exp, sizeof(exp));
    }

    /* Small-chunk arena nested stress test */
    {
        Arena a;
        arena_init(&a, 64);
        ArenaMark marks[32];
        for (uint32_t i = 0; i < 32; i++) {
            marks[i] = arena_mark(&a);
            uint8_t *p = arena_alloc(&a, (i + 1u) * 19u, (i & 1u) ? 16u : 8u);
            memset(p, (int)(0x10u + i), (i + 1u) * 19u);
        }
        for (int i = 31; i >= 0; i--) {
            arena_restore(&a, marks[i]);
            uint8_t *q = arena_alloc(&a, 24, 8);
            memset(q, 0x5A, 24);
        }
        arena_free(&a);
    }

    /* Layout, comptime, zero-size buffer, closure padding, and LIFO cleanup stress */
    {
        const uint8_t exp[] = {16, 8, 99, 3, 2, 1};
        assert_ok(
            "import closure \"std:closure\"\n"
            "import \"std:./io.tin\"\n"
            "import meta \"std:meta\"\n"
            "type Padded struct { a: u8; b: usize; }\n"
            "const SZ: usize = meta.size_of[Padded]();\n"
            "const AL: usize = meta.align_of[Padded]();\n"
            "fun main() {\n"
            "    s: u8 = @cast(u8, SZ); a: u8 = @cast(u8, AL);\n"
            "    io.print_bytes(&s);\n"
            "    io.print_bytes(&a);\n"
            "    z := heap_reserve[u8](0) or (e) { return; };\n"
            "    defer heap_free(z);\n"
            "    heap_grow(&!z, 4) or (e) { return; };\n"
            "    push_within_cap(&!z, 99);\n"
            "    tag: u8 = 1;\n"
            "    idx: usize = 0;\n"
            "    f: fun<heap>() -> u8 = closure.heap(|| -> u8 { if tag == 1 { return z[idx]; } return 0; }) or (e) { return; };\n"
            "    v := f();\n"
            "    io.print_bytes(&v);\n"
            "    d1: u8 = 1; d2: u8 = 2; d3: u8 = 3;\n"
            "    defer io.print_bytes(&d1);\n"
            "    defer io.print_bytes(&d2);\n"
            "    defer io.print_bytes(&d3);\n"
            "}\n",
            exp, sizeof(exp));
    }

    printf("ALL C SEED UNIT TESTS PASSED\n");
    return 0;
}
