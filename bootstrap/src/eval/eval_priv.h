#ifndef SEED_EVAL_PRIV_H
#define SEED_EVAL_PRIV_H

#include "../check/check.h"

#define EVAL_MAX_CALL_DEPTH 1024u
#define EVAL_HEAP_TAG (1ull << 63)
#define EVAL_FIRST_FILE_FD 3ull
#define EVAL_HEARTBEAT (1ull << 26)

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool live;
} HeapBuf;

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} FrameBuf;

typedef struct {
    const uint8_t *rodata_const;
    size_t rodata_const_len;
    Buf *rodata_mut; /* non-NULL only during comptime eval */

    const MirFunction *functions;
    uint32_t fn_count;

    int argc;
    const char *const *argv;

    int *files;
    uint32_t file_count;
    uint32_t file_cap;

    int *children;
    uint32_t child_count;
    uint32_t child_cap;

    FrameBuf *frames;
    uint32_t frame_count;
    uint32_t frame_cap;

    FrameBuf *frame_pool;
    uint32_t pool_count;
    uint32_t pool_cap;

    HeapBuf *heaps;
    uint32_t heap_count;
    uint32_t heap_cap;

    FILE *out_fp; /* NULL -> sink */
    FILE *err_fp; /* NULL -> sink */

    uint64_t steps;
    uint64_t *profile; /* NULL unless verbose */

    Buf ret;
    Buf scratch;

    uint8_t exit_code;
    Diag *diag;
} Eval;

static inline uint16_t ev_read_u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static inline uint32_t ev_read_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint64_t ev_read_u64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static inline void ev_write_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void ev_write_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void ev_write_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static inline void ev_read_ptr(const uint8_t *p, uint64_t *sid, uint64_t *off) {
    *sid = ev_read_u64(p);
    *off = ev_read_u64(p + 8);
}

static inline void ev_write_ptr(uint8_t *p, uint64_t sid, uint64_t off) {
    ev_write_u64(p, sid);
    ev_write_u64(p + 8, off);
}

static inline void ev_read_slice(const uint8_t *p, uint64_t *sid, uint64_t *off, uint64_t *len) {
    *sid = ev_read_u64(p);
    *off = ev_read_u64(p + 8);
    *len = ev_read_u64(p + 16);
}

static inline void ev_write_slice(uint8_t *p, uint64_t sid, uint64_t off, uint64_t len) {
    ev_write_u64(p, sid);
    ev_write_u64(p + 8, off);
    ev_write_u64(p + 16, len);
}

const uint8_t *ev_storage(const Eval *ev, uint64_t sid, size_t offset);
uint8_t *ev_storage_mut(Eval *ev, uint64_t sid, size_t offset);
void ev_write_storage(Eval *ev, uint64_t sid, size_t offset, const uint8_t *bytes, size_t len);
uint8_t *ev_heap_ptr(Eval *ev, uint64_t heap_id);

EvalStatus ev_exec_sys(Eval *ev, uint32_t fi, SysOp op, bool has_dst, Place dst,
                       const Place *args, uint32_t arg_count, uint32_t payload_offset);

#endif /* SEED_EVAL_PRIV_H */
