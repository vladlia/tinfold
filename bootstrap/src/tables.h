#ifndef SEED_TABLES_H
#define SEED_TABLES_H

#include "seed.h"

/* Well-known string constants (seed name table) */
extern const char NAME_BITS_WORD[];
#define NAME_RUN_CMD "run"
#define NAME_BUILD_CMD "build"
#define NAME_VERBOSE_FLAG "--verbose"
#define NAME_OUTPUT_FLAG "-o"
#define NAME_JOBS_FLAG "--jobs"
#define NAME_JOBS_PREFIX "--jobs="
#define NAME_CC_FLAG "--cc"
#define NAME_CC_PREFIX "--cc="
#define NAME_SOURCE_ROOT_FLAG "--source-root"
#define NAME_LIB_DIRECTORY "lib"
#define NAME_RUNTIME_SOURCE "runtime/tinfold-rt.c"
#define NAME_SOURCE_SUFFIX ".tin"
#define NAME_USER_ROOT "user"
#define NAME_ENTRY_STEM "main"
#define NAME_STD_ROOT "std"
#define NAME_STD_DOT_PREFIX "std."
#define NAME_TUPLE_TYPE "tuple"
#define NAME_MODULE_WORD "module"
#define NAME_ALIAS_WORD "alias"
#define NAME_LIB_PREFIX "lib:"
#define NAME_ENTRY "main"
#define NAME_IO_MODULE "std/io"
#define NAME_PRINT_BYTES "print_bytes"
#define NAME_BUF_MODULE "std/buf"
#define NAME_CLOSURE_MODULE "std/closure"
#define NAME_CLOSURE_HEAP "heap"
#define NAME_BUF_GROW "grow"
#define NAME_BUF_RELEASE "release"
#define NAME_DROP_TRAIT "Drop"
#define NAME_DROP_METHOD "drop"
#define NAME_COPY_TRAIT "Copy"
#define NAME_ARENA_WORD "arena"
#define NAME_HEAP_WORD "heap"
#define NAME_ENABLE_WORD "enable"
#define NAME_PRIV_WORD "priv"
#define NAME_WHERE_WORD "where"
#define NAME_CONST_WORD "const"
#define NAME_SELF_TYPE "Self"
#define NAME_VARIANTS "@variants"
#define NAME_FIELDS "@fields"
#define NAME_PAYLOAD_TYPE "Payload"
#define NAME_INDEX "index"
#define NAME_TAG "tag"
#define NAME_IS_LINEAR "is_linear"
#define NAME_IS_STRUCT "is_struct"
#define NAME_HAS_PAYLOAD "has_payload"
#define NAME_OFFSET "offset"
#define NAME_LEN_FIELD "len"
#define NAME_CAP_FIELD "cap"
#define NAME_SLICE_TYPE "Slice"
#define NAME_MAP_TYPE "Map"
#define NAME_MAP_PATH "std.map"
#define NAME_MAP_NEW "new"
#define NAME_STR_TYPE "str"
#define NAME_CHAR_TYPE "char"
#define NAME_BYTE_TYPE "u8"
#define NAME_BUFFER_TYPE "VecBuffer"
#define NAME_HEX_PREFIX "0x"
#define NAME_BIN_PREFIX "0b"
#define NAME_OPTIONAL_SOME "Some"
#define NAME_OPTIONAL_NONE "None"
#define NAME_RESULT_OK "Ok"
#define NAME_RESULT_ERR "Err"

/* Fixed Type IDs for primitives, built-in errors, and &Slice[u8] */
enum {
    TY_U8 = 1,
    TY_U16 = 2,
    TY_U32 = 3,
    TY_USIZE = 4,
    TY_BOOL = 5,
    TY_ANY = 6,
    TY_VOID = 7,
    TY_ALLOC_ERR = 8,
    TY_IO_ERR = 9,
    TY_SLICE_U8 = 10,
    TY_FIRST_DYNAMIC = 11
};

typedef enum {
    INT_U8 = 0,
    INT_U16 = 1,
    INT_U32 = 2,
    INT_USIZE = 3
} IntType;

static inline uint32_t int_type_width(IntType t) {
    static const uint32_t w[4] = {1, 2, 4, 8};
    return w[t];
}

static inline Type int_type_to_type(IntType t) {
    switch (t) {
        case INT_U8:    return TY_U8;
        case INT_U16:   return TY_U16;
        case INT_U32:   return TY_U32;
        case INT_USIZE: return TY_USIZE;
    }
    return TY_U8;
}

typedef enum {
    BIN_ADD = 0,
    BIN_SUB,
    BIN_MUL,
    BIN_DIV,
    BIN_REM,
    BIN_BITAND,
    BIN_BITXOR,
    BIN_BITOR,
    BIN_WMUL,
    BIN_WADD,
    BIN_WSUB,
    BIN_CTZ,
    BIN_CLZ,
    BIN_SHL,
    BIN_SHR
} BinOp;

typedef enum {
    CMP_EQ = 0,
    CMP_NE,
    CMP_LT,
    CMP_LE,
    CMP_GT,
    CMP_GE
} CmpOp;

typedef enum {
    SYS_REPLACE_FILE = 0,
    SYS_TEMP_DIR,
    SYS_WRITE,
    SYS_OPEN,
    SYS_FILE_SIZE,
    SYS_READ,
    SYS_CLOSE,
    SYS_FILE_CLOSE,
    SYS_EXIT,
    SYS_ARG_COUNT,
    SYS_ARG_LEN,
    SYS_ARG_COPY,
    SYS_CANONICAL_PATH,
    SYS_GETPID,
    SYS_CLOCK_MS,
    SYS_CLOCK_US,
    SYS_UNIX_TIME,
    SYS_UNIX_TIME_MS,
    SYS_RANDOM,
    SYS_WIPE,
    SYS_HOST_TARGET,
    SYS_CPU_FEATURES,
    SYS_CPU_COUNT,
    SYS_ENV_GET,
    SYS_SPAWN,
    SYS_SPAWN_START,
    SYS_WAIT,
    SYS_EXEC,
    SYS_SIGINT_TRAP,
    SYS_SIGINT_RECEIVED,
    SYS_SIGINT_RESET
} SysOp;

typedef enum {
    BI_NONE = 0,
    BI_HEAP_RESERVE,
    BI_BUF_RESERVE_LIKE,
    BI_HEAP_ALLOC,
    BI_HEAP_FREE,
    BI_PUSH_WITHIN_CAP,
    BI_EXTEND_WITHIN_CAP,
    BI_HEAP_GROW,
    BI_BUF_RAW_GROW,
    BI_BUF_RAW_VIEW,
    BI_SLOT_TAKE,
    BI_SLOT_INIT,
    BI_BUF_TRUNCATE_SLOTS,
    BI_REQUIRE_DROP,
    BI_POP,
    BI_BUF_EMPTY,
    BI_OPT_BORROW,
    BI_OPT_EXPECT_NONE,
    BI_MEM_REPLACE,
    BI_CTZ,
    BI_CLZ,
    BI_CHECKED_ADD,
    BI_CHECKED_SUB,
    BI_CHECKED_MUL,
    BI_CHECKED_DIV,
    BI_ENUM_TAG,
    BI_STR_VIEW,
    BI_META_SIZE_OF,
    BI_META_ALIGN_OF,
    BI_META_PUBLISH_SLICE,
    BI_META_PUBLISH_VALUE,
    BI_META_DIAGNOSTIC,
    BI_PANIC,
    BI_BUF_CLEAR
} BuiltinKind;

typedef enum {
    SHAPE_USIZE = 0,
    SHAPE_U8,
    SHAPE_BOOL,
    SHAPE_BYTES,
    SHAPE_MUT_BYTES,
    SHAPE_BUFFER_REF,
    SHAPE_OPT_USIZE,
    SHAPE_OPT_U8,
    SHAPE_VOID
} Shape;

typedef struct {
    const char *name;
    Type ty;
    const char *range_code;
} PrimSpec;

typedef struct {
    const char *name;
    const char *variant;
} ErrorSpec;

typedef struct {
    const char *name;
    SysOp op;
    uint8_t param_count;
    Shape params[3];
    Shape ret;
} IntrinsicSpec;

typedef struct {
    const char *name;
    BuiltinKind kind;
} BuiltinSpec;

typedef struct {
    const char *name;
    BinOp op;
} OpIntrinsicSpec;

/* Shared integer computation matching native/prelude.c & docs/COMPILER.md §5 */
static inline bool seed_compute_int(BinOp op, uint32_t width, uint64_t l, uint64_t r, uint64_t *out) {
    uint64_t max = width == 8 ? ~0ull : ((1ull << (width * 8)) - 1ull);
    uint64_t v = 0;
    bool ok = true;
    switch (op) {
        case BIN_ADD: ok = !__builtin_add_overflow(l, r, &v) && v <= max; break;
        case BIN_SUB: ok = l >= r; v = l - r; break;
        case BIN_MUL: ok = !__builtin_mul_overflow(l, r, &v) && v <= max; break;
        case BIN_DIV: ok = r != 0; if (ok) v = l / r; break;
        case BIN_REM: ok = r != 0; if (ok) v = l % r; break;
        case BIN_BITAND: v = l & r; break;
        case BIN_BITXOR: v = l ^ r; break;
        case BIN_BITOR: v = l | r; break;
        case BIN_WMUL: v = l * r; break;
        case BIN_WADD: v = l + r; break;
        case BIN_WSUB: v = l - r; break;
        case BIN_CTZ: v = l ? (uint64_t)__builtin_ctzll(l) : (uint64_t)width * 8; break;
        case BIN_CLZ: v = l ? (uint64_t)__builtin_clzll(l) - (64 - width * 8) : (uint64_t)width * 8; break;
        case BIN_SHL: v = l << (r & 63); break;
        case BIN_SHR: v = l >> (r & 63); break;
    }
    *out = v & max;
    return ok;
}

extern const PrimSpec SEED_PRIMS[];
extern const size_t SEED_PRIMS_LEN;
extern const ErrorSpec SEED_ERRORS[];
extern const size_t SEED_ERRORS_LEN;
extern const BuiltinSpec SEED_BUILTINS[];
extern const size_t SEED_BUILTINS_LEN;
extern const IntrinsicSpec SEED_INTRINSICS[];
extern const size_t SEED_INTRINSICS_LEN;
extern const OpIntrinsicSpec SEED_OP_INTRINSICS[];
extern const size_t SEED_OP_INTRINSICS_LEN;
extern const char *const SEED_FEATURES[];
extern const size_t SEED_FEATURES_LEN;

bool tables_has_feature(Str name);
const PrimSpec *tables_prim_str(Str name);
const PrimSpec *tables_prim_of(Type ty);
BuiltinKind tables_builtin_str(Str name);
const IntrinsicSpec *tables_intrinsic_str(Str name);
bool tables_op_intrinsic_str(Str name, BinOp *out);
bool tables_buffer_field_offset(Str name, uint32_t *out);
Str tables_builtin_name(Str name);

#endif /* SEED_TABLES_H */
