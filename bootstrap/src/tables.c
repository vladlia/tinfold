#include "tables.h"

const char NAME_BITS_WORD[] = "bits";
const char *const SEED_FEATURES[] = {"comptime_if"};
const size_t SEED_FEATURES_LEN = sizeof(SEED_FEATURES) / sizeof(SEED_FEATURES[0]);

const PrimSpec SEED_PRIMS[] = {
    {"u8", TY_U8, "U8_RANGE"},
    {"u16", TY_U16, "U16_RANGE"},
    {"u32", TY_U32, "U32_RANGE"},
    /* After `u32`, so that a type of this representation is named `u32`. */
    {NAME_CHAR_TYPE, TY_U32, "U32_RANGE"},
    {"usize", TY_USIZE, "USIZE_RANGE"},
    {"bool", TY_BOOL, ""},
    {"any", TY_ANY, ""},
    {"void", TY_VOID, ""},
};
const size_t SEED_PRIMS_LEN = sizeof(SEED_PRIMS) / sizeof(SEED_PRIMS[0]);

const ErrorSpec SEED_ERRORS[] = {
    {"AllocErr", "OutOfMemory"},
    {"IoErr", "IoFailure"},
};
const size_t SEED_ERRORS_LEN = sizeof(SEED_ERRORS) / sizeof(SEED_ERRORS[0]);

const BuiltinSpec SEED_BUILTINS[] = {
    {"heap_reserve", BI_HEAP_RESERVE},
    {"heap_alloc", BI_HEAP_ALLOC},
    {"heap_free", BI_HEAP_FREE},
    {"push_within_cap", BI_PUSH_WITHIN_CAP},
    {"extend_within_cap", BI_EXTEND_WITHIN_CAP},
    {"heap_grow", BI_HEAP_GROW},
    {"@buf_reserve", BI_HEAP_RESERVE},
    {"@buf_reserve_like", BI_BUF_RESERVE_LIKE},
    {"@buf_alloc", BI_HEAP_ALLOC},
    {"@buf_alloc_slots", BI_HEAP_ALLOC},
    {"@buf_raw_grow", BI_BUF_RAW_GROW},
    {"@buf_raw_view", BI_BUF_RAW_VIEW},
    {"@slot_take", BI_SLOT_TAKE},
    {"@slot_init", BI_SLOT_INIT},
    {"@buf_truncate_slots", BI_BUF_TRUNCATE_SLOTS},
    {"@require_drop", BI_REQUIRE_DROP},
    {"pop", BI_POP},
    {"@buf_push_unchecked", BI_PUSH_WITHIN_CAP},
    {"@buf_extend_unchecked", BI_EXTEND_WITHIN_CAP},
    {"@buf_pop", BI_POP},
    {"@buf_empty", BI_BUF_EMPTY},
    {"@opt_borrow", BI_OPT_BORROW},
    {"@opt_expect_none", BI_OPT_EXPECT_NONE},
    {"@mem_replace", BI_MEM_REPLACE},
    {"@ctz", BI_CTZ},
    {"@clz", BI_CLZ},
    {"@buf_release_empty", BI_HEAP_FREE},
    {"@buf_release_backing", BI_HEAP_FREE},
    {"checked_add", BI_CHECKED_ADD},
    {"checked_sub", BI_CHECKED_SUB},
    {"checked_mul", BI_CHECKED_MUL},
    {"checked_div", BI_CHECKED_DIV},
    {"@checked_add", BI_CHECKED_ADD},
    {"@checked_sub", BI_CHECKED_SUB},
    {"@checked_mul", BI_CHECKED_MUL},
    {"@checked_div", BI_CHECKED_DIV},
    {"@enum_tag", BI_ENUM_TAG},
    {"@str_as_bytes", BI_STR_VIEW},
    {"@str_from_bytes_unchecked", BI_STR_VIEW},
    {"@char_from_u32_unchecked", BI_STR_VIEW},
    {"@meta_size_of", BI_META_SIZE_OF},
    {"@meta_align_of", BI_META_ALIGN_OF},
    {"@meta_publish_slice", BI_META_PUBLISH_SLICE},
    {"@meta_publish_value", BI_META_PUBLISH_VALUE},
    {"@meta_error", BI_META_DIAGNOSTIC},
    {"@meta_error_at", BI_META_DIAGNOSTIC},
    {"@panic", BI_PANIC},
    {"@buf_clear", BI_BUF_CLEAR},
};
const size_t SEED_BUILTINS_LEN = sizeof(SEED_BUILTINS) / sizeof(SEED_BUILTINS[0]);

const IntrinsicSpec SEED_INTRINSICS[] = {
    {"@sys_write", SYS_WRITE, 2, {SHAPE_USIZE, SHAPE_BYTES, 0}, SHAPE_BOOL},
    {"@sys_replace_file", SYS_REPLACE_FILE, 2, {SHAPE_BYTES, SHAPE_BYTES, 0}, SHAPE_BOOL},
    {"@sys_temp_dir", SYS_TEMP_DIR, 1, {SHAPE_BYTES, 0, 0}, SHAPE_BOOL},
    {"@sys_open", SYS_OPEN, 2, {SHAPE_BYTES, SHAPE_U8, 0}, SHAPE_OPT_USIZE},
    {"@sys_file_size", SYS_FILE_SIZE, 1, {SHAPE_USIZE, 0, 0}, SHAPE_OPT_USIZE},
    {"@sys_read", SYS_READ, 2, {SHAPE_USIZE, SHAPE_BUFFER_REF, 0}, SHAPE_BOOL},
    {"@sys_close", SYS_CLOSE, 1, {SHAPE_USIZE, 0, 0}, SHAPE_VOID},
    {"@sys_file_close", SYS_FILE_CLOSE, 1, {SHAPE_USIZE, 0, 0}, SHAPE_BOOL},
    {"@sys_exit", SYS_EXIT, 1, {SHAPE_U8, 0, 0}, SHAPE_VOID},
    {"@sys_arg_count", SYS_ARG_COUNT, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_arg_len", SYS_ARG_LEN, 1, {SHAPE_USIZE, 0, 0}, SHAPE_USIZE},
    {"@sys_arg_copy", SYS_ARG_COPY, 2, {SHAPE_USIZE, SHAPE_BUFFER_REF, 0}, SHAPE_VOID},
    {"@sys_canonical_path", SYS_CANONICAL_PATH, 2, {SHAPE_BYTES, SHAPE_BUFFER_REF, 0}, SHAPE_BOOL},
    {"@sys_getpid", SYS_GETPID, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_clock_ms", SYS_CLOCK_MS, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_clock_us", SYS_CLOCK_US, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_unix_time", SYS_UNIX_TIME, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_unix_time_ms", SYS_UNIX_TIME_MS, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_random", SYS_RANDOM, 1, {SHAPE_MUT_BYTES, 0, 0}, SHAPE_BOOL},
    {"@wipe", SYS_WIPE, 1, {SHAPE_MUT_BYTES, 0, 0}, SHAPE_VOID},
    {"@sys_host_target", SYS_HOST_TARGET, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_cpu_features", SYS_CPU_FEATURES, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_cpu_count", SYS_CPU_COUNT, 0, {0, 0, 0}, SHAPE_USIZE},
    {"@sys_env_get", SYS_ENV_GET, 2, {SHAPE_BYTES, SHAPE_BUFFER_REF, 0}, SHAPE_USIZE},
    {"@sys_spawn", SYS_SPAWN, 1, {SHAPE_BYTES, 0, 0}, SHAPE_OPT_U8},
    {"@sys_spawn_start", SYS_SPAWN_START, 1, {SHAPE_BYTES, 0, 0}, SHAPE_OPT_USIZE},
    {"@sys_wait", SYS_WAIT, 1, {SHAPE_USIZE, 0, 0}, SHAPE_OPT_U8},
    {"@sys_exec", SYS_EXEC, 1, {SHAPE_BYTES, 0, 0}, SHAPE_VOID},
    {"@sys_sigint_trap", SYS_SIGINT_TRAP, 0, {0, 0, 0}, SHAPE_VOID},
    {"@sys_sigint_received", SYS_SIGINT_RECEIVED, 0, {0, 0, 0}, SHAPE_BOOL},
    {"@sys_sigint_reset", SYS_SIGINT_RESET, 0, {0, 0, 0}, SHAPE_VOID},
};
const size_t SEED_INTRINSICS_LEN = sizeof(SEED_INTRINSICS) / sizeof(SEED_INTRINSICS[0]);

const OpIntrinsicSpec SEED_OP_INTRINSICS[] = {
    {"@wrapping_add", BIN_WADD},
    {"@wrapping_sub", BIN_WSUB},
    {"@wrapping_mul", BIN_WMUL},
};
const size_t SEED_OP_INTRINSICS_LEN = sizeof(SEED_OP_INTRINSICS) / sizeof(SEED_OP_INTRINSICS[0]);

bool tables_has_feature(Str name) {
    for (size_t i = 0; i < SEED_FEATURES_LEN; i++) {
        if (str_eq_cstr(name, SEED_FEATURES[i])) return true;
    }
    return false;
}

/* Strip a suffix supported by the seed's unsigned integer subset. */
Type tables_integer_suffix(Str *word) {
    uint32_t end = word->len;
    while (end > 1 && word->len - end < 2 && word->ptr[end - 1] >= '0' && word->ptr[end - 1] <= '9')
        end--;
    if (end <= 1 || word->ptr[end - 1] != 'u') return TYPE_NONE;
    Str suffix = str_slice(word->ptr, end - 1, word->len);
    Type ty = TY_USIZE;
    if (suffix.len > 1) {
        const PrimSpec *spec = tables_prim_str(suffix);
        if (!spec) return TYPE_NONE;
        ty = spec->ty;
    }
    word->len = end - 1;
    return ty;
}

const PrimSpec *tables_prim_str(Str name) {
    for (size_t i = 0; i < SEED_PRIMS_LEN; i++) {
        if (str_eq_cstr(name, SEED_PRIMS[i].name)) return &SEED_PRIMS[i];
    }
    return NULL;
}

const PrimSpec *tables_prim_of(Type ty) {
    for (size_t i = 0; i < SEED_PRIMS_LEN; i++) {
        if (SEED_PRIMS[i].ty == ty) return &SEED_PRIMS[i];
    }
    return NULL;
}

BuiltinKind tables_builtin_str(Str name) {
    for (size_t i = 0; i < SEED_BUILTINS_LEN; i++) {
        if (str_eq_cstr(name, SEED_BUILTINS[i].name)) return SEED_BUILTINS[i].kind;
    }
    return BI_NONE;
}

const IntrinsicSpec *tables_intrinsic_str(Str name) {
    for (size_t i = 0; i < SEED_INTRINSICS_LEN; i++) {
        if (str_eq_cstr(name, SEED_INTRINSICS[i].name)) return &SEED_INTRINSICS[i];
    }
    return NULL;
}

bool tables_op_intrinsic_str(Str name, BinOp *out) {
    for (size_t i = 0; i < SEED_OP_INTRINSICS_LEN; i++) {
        if (str_eq_cstr(name, SEED_OP_INTRINSICS[i].name)) {
            if (out) *out = SEED_OP_INTRINSICS[i].op;
            return true;
        }
    }
    return false;
}

bool tables_buffer_field_offset(Str name, uint32_t *out) {
    if (str_eq_cstr(name, NAME_LEN_FIELD)) {
        if (out) *out = 8;
        return true;
    }
    if (str_eq_cstr(name, NAME_CAP_FIELD)) {
        if (out) *out = 16;
        return true;
    }
    return false;
}

Str tables_builtin_name(Str name) {
    if (name.len > 0 && name.ptr[0] == '.') {
        name.ptr++;
        name.len--;
    }
    size_t plen = strlen(NAME_STD_DOT_PREFIX);
    if (name.len > plen && memcmp(name.ptr, NAME_STD_DOT_PREFIX, plen) == 0) {
        name.ptr += plen;
        name.len -= (uint32_t)plen;
    }
    return name;
}
