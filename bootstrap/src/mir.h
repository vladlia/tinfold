#ifndef SEED_MIR_H
#define SEED_MIR_H

#include "seed.h"
#include "tables.h"

typedef struct {
    uint32_t offset;
    uint32_t width;
} Place;

typedef enum {
    MIR_STORE = 0,
    MIR_STORE_BOOL,
    MIR_STORE_NONE,
    MIR_WRAP_SOME,
    MIR_IS_SOME,
    MIR_UNWRAP_SOME,
    MIR_STORE_SLICE,
    MIR_STORE_BYTES,
    MIR_PUBLISH_SLICE,
    MIR_PUBLISH_VALUE,
    MIR_COPY,
    MIR_ZERO,
    MIR_ADDR_OF,
    MIR_PTR_OFFSET,
    MIR_LOAD_PTR,
    MIR_STORE_PTR,
    MIR_NOT,
    MIR_PANIC,
    MIR_CAST,
    MIR_BINARY,
    MIR_CHECKED_BINARY,
    MIR_CMP,
    MIR_SLICE_LEN,
    MIR_SUB_SLICE,
    MIR_SLICE_INDEX,
    MIR_SLICE_ELEM_ADDR,
    MIR_HEAP_POP,
    MIR_SLICE_STORE,
    MIR_HEAP_RESERVE,
    MIR_HEAP_FREE,
    MIR_HEAP_GROW,
    MIR_HEAP_PUSH,
    MIR_HEAP_EXTEND,
    MIR_BUFFER_AS_SLICE,
    MIR_FRAME_SLICE,
    MIR_PTR_SLICE,
    MIR_SYS,
    MIR_CALL,
    MIR_CALL_INDIRECT,
    MIR_CALL_OBJECT,
    MIR_CLOSURE_HEAP,
    MIR_CLOSURE_FREE,
    MIR_PRINT_BYTES
} MirOp;

typedef struct {
    uint8_t op;      /* MirOp */
    uint8_t sub0;    /* BinOp / CmpOp / SysOp / IntType / bool */
    uint8_t sub1;    /* dst IntType for Cast / has_dst for Call/Sys */
    uint8_t flag;    /* raw / init_len */
    Span span;
    union {
        struct { Place place; uint64_t val; } store;
        struct { Place dst; Place src; uint32_t offset; } unary_off; /* WrapSome, UnwrapSome, PtrOffset, LoadPtr, StorePtr */
        struct { Place dst; Place src; } pair; /* Copy, AddrOf, Not, IsSome, SliceLen, ClosureHeap, BufferAsSlice */
        struct { Place place; uint64_t storage_id; uint64_t offset; uint64_t len; } store_slice;
        struct { Place place; uint64_t offset; uint32_t len; } store_bytes;
        struct { Place dst; Place src; uint32_t size; uint32_t align; } publish;
        struct { Place dst; Place left; Place right; uint32_t payload_offset; } bin; /* Binary, CheckedBinary, Cmp */
        struct { Place dst; Place slice; Place start; Place end; uint32_t elem_size; } sub_slice;
        struct { Place a; Place b; Place c; uint32_t elem_size; uint32_t payload_offset; } elem_op;
        /* elem_op covers:
           SliceIndex: a=dst, b=slice, c=index, elem_size
           SliceElemAddr: a=dst, b=slice, c=index, elem_size
           SliceStore: a=slice, b=index, c=value, elem_size
           HeapReserve: a=dst, b=cap, elem_size, payload_offset, flag=init_len
           HeapGrow: a=dst, b=buf_ptr, c=cap, elem_size, flag=raw
           HeapPush: a=buf_ptr, b=value, elem_size
           HeapExtend: a=buf_ptr, b=src, elem_size
           HeapPop: a=dst, b=buf_ptr, elem_size, payload_offset
        */
        struct { Place dst; uint32_t offset; uint64_t len; } frame_slice;
        struct { Place dst; Place ptr; uint64_t len; } ptr_slice;
        struct { Place dst; Place callee_place; FnId callee; uint32_t args_start; uint32_t args_len; uint32_t payload_offset; } call;
    } u;
} MirInst;

typedef enum {
    TERM_RETURN = 0,
    TERM_GOTO,
    TERM_BRANCH
} TermKind;

typedef struct {
    uint8_t kind;    /* TermKind */
    bool has_value;  /* for TERM_RETURN */
    Place place;     /* return value or branch cond */
    uint32_t target; /* goto target or then_block */
    uint32_t else_target;
} Terminator;

typedef struct {
    uint32_t inst_start;
    uint32_t inst_len;
    Terminator term;
} MirBlock;

typedef struct {
    const char *name; /* NULL unless verbose; owned by prog arena */
    MirBlock *blocks;
    MirInst *insts;
    Place *args;
    Place *params;
    uint32_t block_count;
    uint32_t inst_count;
    uint32_t arg_count;
    uint32_t param_count;
    uint32_t frame_size;
    bool has_env;
    bool is_placeholder;
} MirFunction;

typedef struct {
    Arena arena; /* owns finalized MIR + verbose function names */
    Buf rodata;
    MirFunction *functions;
    uint32_t fn_count;
    FnId entry;
} Program;

void program_free(Program *p);

#endif /* SEED_MIR_H */
