// Custom in-process Mach-O and ELF + DWARF 4 reader and frame-pointer walker.
// Pure C11, system libraries only, zero malloc/calloc/free calls. Included by
// tinfold-rt.c after tinfold-os.h.

#include "tinfold-dwarf.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach-o/stab.h>
#endif

// ---------------------------------------------------------------------------
// 1. mmap-backed allocator and growable vector (never touches malloc/free)
// ---------------------------------------------------------------------------

typedef struct TfMmapChunk {
    struct TfMmapChunk *next;
    size_t cap;
    size_t used;
    uint8_t data[];
} TfMmapChunk;

typedef struct {
    TfMmapChunk *head;
} TfArenaPool;

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t mapped_bytes;
} TfMmapVec;

static size_t page_round(size_t n) {
    const size_t page = 4096;
    return (n + page - 1) & ~(page - 1);
}

static void *mmap_anon(size_t bytes) {
    bytes = page_round(bytes);
    if (bytes == 0) return NULL;
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void *pool_alloc(TfArenaPool *pool, size_t size, size_t align) {
    if (size == 0) return NULL;
    if (align < 1) align = 1;
    TfMmapChunk *c = pool->head;
    if (c) {
        size_t aligned = (c->used + align - 1) & ~(align - 1);
        if (aligned <= c->cap && size <= c->cap - aligned) {
            c->used = aligned + size;
            return c->data + aligned;
        }
    }
    size_t min_bytes = sizeof(TfMmapChunk) + size + align;
    size_t map_bytes = min_bytes < (256u * 1024u) ? (256u * 1024u) : page_round(min_bytes);
    TfMmapChunk *fresh = (TfMmapChunk *)mmap_anon(map_bytes);
    if (!fresh) return NULL;
    fresh->next = pool->head;
    fresh->cap = map_bytes - sizeof(TfMmapChunk);
    fresh->used = 0;
    pool->head = fresh;
    size_t aligned = (align - 1) & ~(align - 1);
    fresh->used = aligned + size;
    return fresh->data + aligned;
}

static const uint8_t *pool_join_path(TfArenaPool *pool, const char *dir, const char *file, uint64_t *out_len) {
    size_t dlen = dir ? strlen(dir) : 0;
    size_t flen = file ? strlen(file) : 0;
    if (flen == 0) {
        *out_len = 0;
        return (const uint8_t *)"";
    }
    if (file[0] == '/' || dlen == 0 || (dlen == 1 && dir[0] == '.')) {
        *out_len = flen;
        return (const uint8_t *)file;
    }
    int need_slash = dir[dlen - 1] != '/';
    size_t total = dlen + (size_t)need_slash + flen;
    uint8_t *dst = (uint8_t *)pool_alloc(pool, total + 1, 1);
    if (!dst) {
        *out_len = flen;
        return (const uint8_t *)file;
    }
    memcpy(dst, dir, dlen);
    if (need_slash) dst[dlen] = '/';
    memcpy(dst + dlen + (size_t)need_slash, file, flen);
    dst[total] = '\0';
    *out_len = total;
    return dst;
}

static void vec_init(TfMmapVec *v) {
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
    v->mapped_bytes = 0;
}

static void vec_free(TfMmapVec *v) {
    if (v->data && v->mapped_bytes) munmap(v->data, v->mapped_bytes);
    vec_init(v);
}

static int vec_reserve(TfMmapVec *v, size_t elem_size, size_t need) {
    if (need <= v->cap) return 1;
    size_t new_cap = v->cap ? v->cap * 2 : 64;
    while (new_cap < need) new_cap *= 2;
    size_t new_bytes = page_round(new_cap * elem_size);
    uint8_t *fresh = (uint8_t *)mmap_anon(new_bytes);
    if (!fresh) return 0;
    if (v->data && v->len) memcpy(fresh, v->data, v->len * elem_size);
    if (v->data && v->mapped_bytes) munmap(v->data, v->mapped_bytes);
    v->data = fresh;
    v->cap = new_bytes / elem_size;
    v->mapped_bytes = new_bytes;
    return 1;
}

static void *vec_push_uninit(TfMmapVec *v, size_t elem_size) {
    if (!vec_reserve(v, elem_size, v->len + 1)) return NULL;
    void *slot = v->data + v->len * elem_size;
    v->len++;
    return slot;
}

// ---------------------------------------------------------------------------
// 2. Bounds-checked binary reader and LEB128
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *base;
    size_t len;
    size_t pos;
} TfReader;

static TfReader rd_make(const uint8_t *base, size_t len, size_t pos) {
    TfReader r = {base, len, pos > len ? len : pos};
    return r;
}

static int rd_has(const TfReader *r, size_t n) {
    return n <= r->len - r->pos;
}

static int rd_skip(TfReader *r, size_t n) {
    if (!rd_has(r, n)) { r->pos = r->len; return 0; }
    r->pos += n;
    return 1;
}

static int rd_u8(TfReader *r, uint8_t *out) {
    if (!rd_has(r, 1)) return 0;
    *out = r->base[r->pos++];
    return 1;
}

static int rd_u16(TfReader *r, uint16_t *out) {
    if (!rd_has(r, 2)) return 0;
    uint16_t v;
    memcpy(&v, r->base + r->pos, 2);
    r->pos += 2;
    *out = v;
    return 1;
}

static int rd_u32(TfReader *r, uint32_t *out) {
    if (!rd_has(r, 4)) return 0;
    uint32_t v;
    memcpy(&v, r->base + r->pos, 4);
    r->pos += 4;
    *out = v;
    return 1;
}

static int rd_u64(TfReader *r, uint64_t *out) {
    if (!rd_has(r, 8)) return 0;
    uint64_t v;
    memcpy(&v, r->base + r->pos, 8);
    r->pos += 8;
    *out = v;
    return 1;
}

static int rd_sized(TfReader *r, uint8_t sz, uint64_t *out) {
    if (sz == 4) {
        uint32_t v;
        if (!rd_u32(r, &v)) return 0;
        *out = v;
        return 1;
    }
    if (sz == 8) return rd_u64(r, out);
    return 0;
}

static int rd_uleb128(TfReader *r, uint64_t *out) {
    uint64_t result = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b;
        if (!rd_u8(r, &b)) return 0;
        if (shift < 64) result |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
        if (shift > 70) return 0;
    }
    *out = result;
    return 1;
}

static int rd_sleb128(TfReader *r, int64_t *out) {
    uint64_t result = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (;;) {
        if (!rd_u8(r, &b)) return 0;
        if (shift < 64) result |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
        if (shift > 70) return 0;
    }
    if (shift < 64 && (b & 0x40u)) result |= (~0ull) << shift;
    *out = (int64_t)result;
    return 1;
}

static const char *rd_cstr(TfReader *r) {
    if (r->pos >= r->len) return NULL;
    const char *s = (const char *)(r->base + r->pos);
    const void *nul = memchr(s, '\0', r->len - r->pos);
    if (!nul) { r->pos = r->len; return NULL; }
    r->pos = (size_t)((const uint8_t *)nul - r->base) + 1;
    return s;
}

// ---------------------------------------------------------------------------
// 3. DWARF 4 constants and .debug_abbrev decoder
// ---------------------------------------------------------------------------

enum {
    DW_TAG_compile_unit       = 0x11,
    DW_TAG_inlined_subroutine = 0x1d,
    DW_TAG_subprogram         = 0x2e
};

enum {
    DW_AT_name              = 0x03,
    DW_AT_stmt_list         = 0x10,
    DW_AT_low_pc            = 0x11,
    DW_AT_high_pc           = 0x12,
    DW_AT_comp_dir          = 0x1b,
    DW_AT_abstract_origin   = 0x31,
    DW_AT_decl_file         = 0x3a,
    DW_AT_decl_line         = 0x3b,
    DW_AT_specification     = 0x47,
    DW_AT_ranges            = 0x55,
    DW_AT_call_column       = 0x57,
    DW_AT_call_file         = 0x58,
    DW_AT_call_line         = 0x59,
    DW_AT_linkage_name      = 0x6e,
    DW_AT_MIPS_linkage_name = 0x2007
};

enum {
    DW_FORM_addr           = 0x01,
    DW_FORM_block2         = 0x03,
    DW_FORM_block4         = 0x04,
    DW_FORM_data2          = 0x05,
    DW_FORM_data4          = 0x06,
    DW_FORM_data8          = 0x07,
    DW_FORM_string         = 0x08,
    DW_FORM_block          = 0x09,
    DW_FORM_block1         = 0x0a,
    DW_FORM_data1          = 0x0b,
    DW_FORM_flag           = 0x0c,
    DW_FORM_sdata          = 0x0d,
    DW_FORM_strp           = 0x0e,
    DW_FORM_udata          = 0x0f,
    DW_FORM_ref_addr       = 0x10,
    DW_FORM_ref1           = 0x11,
    DW_FORM_ref2           = 0x12,
    DW_FORM_ref4           = 0x13,
    DW_FORM_ref8           = 0x14,
    DW_FORM_ref_udata      = 0x15,
    DW_FORM_indirect       = 0x16,
    DW_FORM_sec_offset     = 0x17,
    DW_FORM_exprloc        = 0x18,
    DW_FORM_flag_present   = 0x19,
    DW_FORM_ref_sig8       = 0x20,
    DW_FORM_implicit_const = 0x21
};

enum {
    DW_LNS_copy               = 1,
    DW_LNS_advance_pc         = 2,
    DW_LNS_advance_line       = 3,
    DW_LNS_set_file           = 4,
    DW_LNS_set_column         = 5,
    DW_LNS_negate_stmt        = 6,
    DW_LNS_set_basic_block    = 7,
    DW_LNS_const_add_pc       = 8,
    DW_LNS_fixed_advance_pc   = 9,
    DW_LNS_set_prologue_end   = 10,
    DW_LNS_set_epilogue_begin = 11,
    DW_LNS_set_isa            = 12
};

enum {
    DW_LNE_end_sequence      = 1,
    DW_LNE_set_address       = 2,
    DW_LNE_define_file       = 3,
    DW_LNE_set_discriminator = 4
};

typedef struct {
    uint64_t name;
    uint64_t form;
    int64_t implicit_const;
} TfAbbrevAttr;

typedef struct {
    uint64_t code;
    uint64_t tag;
    uint8_t has_children;
    uint32_t attr_start;
    uint32_t attr_count;
} TfAbbrevDecl;

typedef struct {
    TfMmapVec decls; // TfAbbrevDecl
    TfMmapVec attrs; // TfAbbrevAttr
} TfAbbrevTable;

static void abbrev_free(TfAbbrevTable *t) {
    vec_free(&t->decls);
    vec_free(&t->attrs);
}

static int abbrev_parse(const uint8_t *sec, size_t sec_len, uint64_t offset, TfAbbrevTable *out) {
    out->decls.len = 0;
    out->attrs.len = 0;
    if (!sec || offset >= sec_len) return 0;
    TfReader r = rd_make(sec, sec_len, (size_t)offset);
    for (;;) {
        uint64_t code = 0;
        if (!rd_uleb128(&r, &code)) return 0;
        if (code == 0) break;
        uint64_t tag = 0;
        uint8_t has_children = 0;
        if (!rd_uleb128(&r, &tag) || !rd_u8(&r, &has_children)) return 0;
        uint32_t attr_start = (uint32_t)out->attrs.len;
        for (;;) {
            uint64_t aname = 0, aform = 0;
            if (!rd_uleb128(&r, &aname) || !rd_uleb128(&r, &aform)) return 0;
            if (aname == 0 && aform == 0) break;
            int64_t imp = 0;
            if (aform == DW_FORM_implicit_const && !rd_sleb128(&r, &imp)) return 0;
            TfAbbrevAttr *a = (TfAbbrevAttr *)vec_push_uninit(&out->attrs, sizeof(TfAbbrevAttr));
            if (!a) return 0;
            a->name = aname;
            a->form = aform;
            a->implicit_const = imp;
        }
        TfAbbrevDecl *d = (TfAbbrevDecl *)vec_push_uninit(&out->decls, sizeof(TfAbbrevDecl));
        if (!d) return 0;
        d->code = code;
        d->tag = tag;
        d->has_children = has_children;
        d->attr_start = attr_start;
        d->attr_count = (uint32_t)out->attrs.len - attr_start;
    }
    return 1;
}

static const TfAbbrevDecl *abbrev_find(const TfAbbrevTable *t, uint64_t code) {
    const TfAbbrevDecl *decls = (const TfAbbrevDecl *)t->decls.data;
    if (code > 0 && code - 1 < t->decls.len && decls[code - 1].code == code) {
        return &decls[code - 1];
    }
    for (size_t i = 0; i < t->decls.len; i++) {
        if (decls[i].code == code) return &decls[i];
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// 4. .debug_line (v2/v3/v4) header cache & state machine
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *ptr;
    uint64_t len;
} TfSlice;

typedef struct {
    uint64_t program_start;
    uint64_t program_end;
    uint16_t version;
    uint8_t min_inst_len;
    uint8_t max_ops;
    uint8_t default_is_stmt;
    int8_t line_base;
    uint8_t line_range;
    uint8_t opcode_base;
    uint8_t addr_size;
    const uint8_t *std_opcode_lens;
    TfSlice *files;     // 0-based; DWARF file index 1 -> files[0]
    uint32_t file_count;
} TfLineProg;

static int line_parse_header(TfArenaPool *pool, const uint8_t *sec, size_t sec_len,
                             uint64_t stmt_list, uint8_t addr_size, TfLineProg *out) {
    memset(out, 0, sizeof(*out));
    if (!sec || stmt_list >= sec_len) return 0;
    TfReader r = rd_make(sec, sec_len, (size_t)stmt_list);

    uint32_t len32 = 0;
    if (!rd_u32(&r, &len32)) return 0;
    uint8_t off_size = 4;
    uint64_t unit_len = len32;
    if (len32 == 0xffffffffu) {
        off_size = 8;
        if (!rd_u64(&r, &unit_len)) return 0;
    }
    if (unit_len > sec_len - r.pos) return 0;
    uint64_t unit_end = r.pos + unit_len;

    uint16_t ver = 0;
    if (!rd_u16(&r, &ver) || ver < 2 || ver > 4) return 0;
    uint64_t hdr_len = 0;
    if (!rd_sized(&r, off_size, &hdr_len)) return 0;
    if (hdr_len > unit_end - r.pos) return 0;
    uint64_t prog_start = r.pos + hdr_len;

    uint8_t min_inst = 0, max_ops = 1, def_stmt = 0, lrange = 0, op_base = 0;
    uint8_t lbase_u8 = 0;
    if (!rd_u8(&r, &min_inst)) return 0;
    if (ver >= 4 && !rd_u8(&r, &max_ops)) return 0;
    if (max_ops == 0) max_ops = 1;
    if (!rd_u8(&r, &def_stmt) || !rd_u8(&r, &lbase_u8) ||
        !rd_u8(&r, &lrange) || !rd_u8(&r, &op_base)) return 0;
    if (lrange == 0 || op_base == 0) return 0;
    if (!rd_has(&r, (size_t)(op_base - 1))) return 0;
    const uint8_t *std_lens = r.base + r.pos;
    r.pos += (size_t)(op_base - 1);

    // Collect include directories (1-based in DWARF).
    TfMmapVec dirs;
    vec_init(&dirs);
    while (r.pos < prog_start) {
        const char *d = rd_cstr(&r);
        if (!d || d[0] == '\0') break;
        const char **slot = (const char **)vec_push_uninit(&dirs, sizeof(const char *));
        if (!slot) { vec_free(&dirs); return 0; }
        *slot = d;
    }

    // Collect file entries (1-based in DWARF).
    TfMmapVec files;
    vec_init(&files);
    const char **dir_arr = (const char **)dirs.data;
    while (r.pos < prog_start) {
        const char *fname = rd_cstr(&r);
        if (!fname || fname[0] == '\0') break;
        uint64_t dir_idx = 0, mtime = 0, fsize = 0;
        if (!rd_uleb128(&r, &dir_idx) || !rd_uleb128(&r, &mtime) || !rd_uleb128(&r, &fsize)) {
            vec_free(&dirs);
            vec_free(&files);
            return 0;
        }
        const char *dir = (dir_idx > 0 && dir_idx <= dirs.len) ? dir_arr[dir_idx - 1] : NULL;
        TfSlice *slot = (TfSlice *)vec_push_uninit(&files, sizeof(TfSlice));
        if (!slot) { vec_free(&dirs); vec_free(&files); return 0; }
        slot->ptr = pool_join_path(pool, dir, fname, &slot->len);
    }

    TfSlice *stored = NULL;
    if (files.len > 0) {
        stored = (TfSlice *)pool_alloc(pool, files.len * sizeof(TfSlice), _Alignof(TfSlice));
        if (stored) memcpy(stored, files.data, files.len * sizeof(TfSlice));
    }
    uint32_t fcount = stored ? (uint32_t)files.len : 0;
    vec_free(&dirs);
    vec_free(&files);

    out->program_start = prog_start;
    out->program_end = unit_end;
    out->version = ver;
    out->min_inst_len = min_inst;
    out->max_ops = max_ops;
    out->default_is_stmt = def_stmt;
    out->line_base = (int8_t)lbase_u8;
    out->line_range = lrange;
    out->opcode_base = op_base;
    out->addr_size = addr_size;
    out->std_opcode_lens = std_lens;
    out->files = stored;
    out->file_count = fcount;
    return 1;
}

static TfSlice line_file_slice(const TfLineProg *lp, uint64_t file_idx) {
    if (lp && file_idx >= 1 && file_idx <= lp->file_count) {
        return lp->files[file_idx - 1];
    }
    TfSlice unk = {(const uint8_t *)"<unknown>", 9};
    return unk;
}

typedef struct {
    uint64_t address;
    uint64_t op_index;
    uint64_t file;
    int64_t line;
    uint64_t column;
    uint8_t is_stmt;
    uint8_t end_sequence;
} TfLineRegs;

static void line_regs_reset(TfLineRegs *st, uint8_t default_is_stmt) {
    st->address = 0;
    st->op_index = 0;
    st->file = 1;
    st->line = 1;
    st->column = 0;
    st->is_stmt = default_is_stmt;
    st->end_sequence = 0;
}

static void line_advance_pc(const TfLineProg *lp, TfLineRegs *st, uint64_t op_adv) {
    if (lp->max_ops <= 1) {
        st->address += op_adv * lp->min_inst_len;
    } else {
        uint64_t total = st->op_index + op_adv;
        st->address += (total / lp->max_ops) * lp->min_inst_len;
        st->op_index = total % lp->max_ops;
    }
}

typedef struct {
    int has_prev;
    uint64_t prev_addr;
    uint64_t prev_file;
    int64_t prev_line;
    uint64_t prev_col;
} TfLineMatch;

static int line_emit_row(TfLineMatch *m, const TfLineRegs *st, uint64_t target_pc,
                         uint64_t *out_file, uint64_t *out_line, uint64_t *out_col) {
    if (m->has_prev && target_pc >= m->prev_addr && target_pc < st->address) {
        *out_file = m->prev_file;
        *out_line = m->prev_line > 0 ? (uint64_t)m->prev_line : 0;
        uint64_t col = m->prev_col;
        if (col == 0 && !st->end_sequence && st->file == m->prev_file && st->line == m->prev_line) {
            col = st->column;
        }
        *out_col = col;
        return 1;
    }
    if (st->end_sequence) {
        m->has_prev = 0;
    } else {
        m->has_prev = 1;
        m->prev_addr = st->address;
        m->prev_file = st->file;
        m->prev_line = st->line;
        m->prev_col = st->column;
    }
    return 0;
}

static int line_exec_extended(const TfLineProg *lp, TfReader *r, TfLineRegs *st,
                              TfLineMatch *m, uint64_t target_pc,
                              uint64_t *out_file, uint64_t *out_line, uint64_t *out_col,
                              int *matched) {
    uint64_t ext_len = 0;
    if (!rd_uleb128(r, &ext_len) || !rd_has(r, (size_t)ext_len)) return 0;
    size_t ext_end = r->pos + (size_t)ext_len;
    uint8_t sub_op = 0;
    if (ext_len > 0 && rd_u8(r, &sub_op)) {
        if (sub_op == DW_LNE_end_sequence) {
            st->end_sequence = 1;
            if (line_emit_row(m, st, target_pc, out_file, out_line, out_col)) {
                *matched = 1;
                return 1;
            }
            line_regs_reset(st, lp->default_is_stmt);
        } else if (sub_op == DW_LNE_set_address) {
            uint64_t addr = 0;
            if (rd_sized(r, lp->addr_size, &addr)) {
                st->address = addr;
                st->op_index = 0;
            }
        }
    }
    r->pos = ext_end;
    return 1;
}

static int line_exec_standard(const TfLineProg *lp, TfReader *r, uint8_t op,
                              TfLineRegs *st, TfLineMatch *m, uint64_t target_pc,
                              uint64_t *out_file, uint64_t *out_line, uint64_t *out_col,
                              int *matched) {
    uint64_t uval = 0;
    int64_t sval = 0;
    uint16_t u16 = 0;
    switch (op) {
        case DW_LNS_copy:
            if (line_emit_row(m, st, target_pc, out_file, out_line, out_col)) *matched = 1;
            return 1;
        case DW_LNS_advance_pc:
            if (!rd_uleb128(r, &uval)) return 0;
            line_advance_pc(lp, st, uval);
            return 1;
        case DW_LNS_advance_line:
            if (!rd_sleb128(r, &sval)) return 0;
            st->line += sval;
            return 1;
        case DW_LNS_set_file:
            if (!rd_uleb128(r, &uval)) return 0;
            st->file = uval;
            return 1;
        case DW_LNS_set_column:
            if (!rd_uleb128(r, &uval)) return 0;
            st->column = uval;
            return 1;
        case DW_LNS_negate_stmt:
            st->is_stmt = !st->is_stmt;
            return 1;
        case DW_LNS_set_basic_block:
        case DW_LNS_set_prologue_end:
        case DW_LNS_set_epilogue_begin:
            return 1;
        case DW_LNS_const_add_pc:
            line_advance_pc(lp, st, (uint64_t)(255u - lp->opcode_base) / lp->line_range);
            return 1;
        case DW_LNS_fixed_advance_pc:
            if (!rd_u16(r, &u16)) return 0;
            st->address += u16;
            st->op_index = 0;
            return 1;
        case DW_LNS_set_isa:
            return rd_uleb128(r, &uval);
        default: {
            uint8_t argc = lp->std_opcode_lens[op - 1];
            for (uint8_t i = 0; i < argc; i++) {
                if (!rd_uleb128(r, &uval)) return 0;
            }
            return 1;
        }
    }
}

static int line_lookup_pc(const uint8_t *sec, size_t sec_len, const TfLineProg *lp,
                          uint64_t target_pc, uint64_t *out_file,
                          uint64_t *out_line, uint64_t *out_col) {
    if (!sec || !lp || lp->program_end > sec_len || lp->program_start >= lp->program_end) {
        return 0;
    }
    TfReader r = rd_make(sec, (size_t)lp->program_end, (size_t)lp->program_start);
    TfLineRegs st;
    line_regs_reset(&st, lp->default_is_stmt);
    TfLineMatch m = {0};

    while (r.pos < r.len) {
        uint8_t op = 0;
        if (!rd_u8(&r, &op)) break;
        int matched = 0;
        if (op == 0) {
            if (!line_exec_extended(lp, &r, &st, &m, target_pc, out_file, out_line, out_col, &matched)) break;
        } else if (op < lp->opcode_base) {
            if (!line_exec_standard(lp, &r, op, &st, &m, target_pc, out_file, out_line, out_col, &matched)) break;
        } else {
            uint8_t adj = (uint8_t)(op - lp->opcode_base);
            line_advance_pc(lp, &st, adj / lp->line_range);
            st.line += lp->line_base + (int64_t)(adj % lp->line_range);
            if (line_emit_row(&m, &st, target_pc, out_file, out_line, out_col)) matched = 1;
        }
        if (matched) return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 5. .debug_info & .debug_ranges CU scanner and symbolizer
// ---------------------------------------------------------------------------

typedef struct {
    const uint8_t *info;   size_t info_len;
    const uint8_t *abbrev; size_t abbrev_len;
    const uint8_t *str;    size_t str_len;
    const uint8_t *line;   size_t line_len;
    const uint8_t *ranges; size_t ranges_len;
} TfDwarfSections;

typedef struct {
    uint64_t low_pc;
    uint64_t stmt_list;
    int has_stmt_list;
    int has_line_prog;
    TfLineProg line_prog;
} TfCuEntry;

typedef struct {
    uint64_t die_offset;    // section-relative offset in .debug_info
    const uint8_t *name;
    uint64_t name_len;
    uint64_t origin_offset; // section-relative offset of abstract_origin/specification, or UINT64_MAX
    uint32_t decl_file;
    uint32_t decl_line;
} TfDieEntry;

typedef struct {
    uint64_t low_pc;
    uint64_t high_pc;
    uint32_t cu_idx;
    uint32_t die_idx;
} TfAddrRange;

typedef struct {
    uint64_t low_pc;
    uint64_t high_pc;
    uint32_t die_idx;
    uint32_t parent_sub;
    uint32_t depth;
    uint32_t call_file;
    uint32_t call_line;
    uint32_t call_col;
} TfInlineRange;

typedef struct {
    TfDwarfSections sec;
    TfMmapVec cus;           // TfCuEntry
    TfMmapVec dies;          // TfDieEntry (sorted by die_offset)
    TfMmapVec sub_ranges;    // TfAddrRange (sorted by low_pc)
    TfMmapVec inline_ranges; // TfInlineRange (sorted by parent_sub, depth)
} TfDwarfIndex;

typedef struct {
    uint16_t version;
    uint8_t addr_size;
    uint8_t off_size;
    uint64_t cu_offset;
} TfCuFmt;

typedef struct {
    int has_low_pc;
    uint64_t low_pc;
    int has_high_pc;
    int high_pc_is_offset;
    uint64_t high_pc;
    int has_ranges;
    uint64_t ranges_off;
    int has_stmt_list;
    uint64_t stmt_list;
    const uint8_t *name;
    uint64_t name_len;
    const uint8_t *linkage_name;
    uint64_t linkage_len;
    uint64_t origin_offset;
    uint32_t decl_file;
    uint32_t decl_line;
    uint32_t call_file;
    uint32_t call_line;
    uint32_t call_col;
} TfDieAttrs;

static int dwarf_skip_form(TfReader *r, uint64_t form, const TfCuFmt *fmt) {
    uint64_t uval = 0;
    int64_t sval = 0;
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    for (;;) {
        switch (form) {
            case DW_FORM_addr:
                return rd_skip(r, fmt->addr_size);
            case DW_FORM_block1:
                return rd_u8(r, &u8) && rd_skip(r, u8);
            case DW_FORM_block2:
                return rd_u16(r, &u16) && rd_skip(r, u16);
            case DW_FORM_block4:
                return rd_u32(r, &u32) && rd_skip(r, u32);
            case DW_FORM_block:
            case DW_FORM_exprloc:
                return rd_uleb128(r, &uval) && rd_skip(r, (size_t)uval);
            case DW_FORM_data1:
            case DW_FORM_flag:
            case DW_FORM_ref1:
                return rd_skip(r, 1);
            case DW_FORM_data2:
            case DW_FORM_ref2:
                return rd_skip(r, 2);
            case DW_FORM_data4:
            case DW_FORM_ref4:
                return rd_skip(r, 4);
            case DW_FORM_data8:
            case DW_FORM_ref8:
            case DW_FORM_ref_sig8:
                return rd_skip(r, 8);
            case DW_FORM_sdata:
                return rd_sleb128(r, &sval);
            case DW_FORM_udata:
            case DW_FORM_ref_udata:
                return rd_uleb128(r, &uval);
            case DW_FORM_string:
                return rd_cstr(r) != NULL;
            case DW_FORM_strp:
            case DW_FORM_sec_offset:
                return rd_skip(r, fmt->off_size);
            case DW_FORM_ref_addr:
                return rd_skip(r, fmt->version <= 2 ? fmt->addr_size : fmt->off_size);
            case DW_FORM_flag_present:
            case DW_FORM_implicit_const:
                return 1;
            case DW_FORM_indirect:
                if (!rd_uleb128(r, &form)) return 0;
                continue;
            default:
                return 0;
        }
    }
}

static int dwarf_read_uint_form(TfReader *r, uint64_t form, int64_t imp,
                                const TfCuFmt *fmt, uint64_t *out, int *is_addr) {
    *is_addr = 0;
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    int64_t sval = 0;
    switch (form) {
        case DW_FORM_addr:
            *is_addr = 1;
            return rd_sized(r, fmt->addr_size, out);
        case DW_FORM_data1:
            if (!rd_u8(r, &u8)) return 0;
            *out = u8;
            return 1;
        case DW_FORM_data2:
            if (!rd_u16(r, &u16)) return 0;
            *out = u16;
            return 1;
        case DW_FORM_data4:
            if (!rd_u32(r, &u32)) return 0;
            *out = u32;
            return 1;
        case DW_FORM_data8:
            return rd_u64(r, out);
        case DW_FORM_udata:
            return rd_uleb128(r, out);
        case DW_FORM_sdata:
            if (!rd_sleb128(r, &sval)) return 0;
            *out = (uint64_t)sval;
            return 1;
        case DW_FORM_sec_offset:
            return rd_sized(r, fmt->off_size, out);
        case DW_FORM_implicit_const:
            *out = (uint64_t)imp;
            return 1;
        default:
            return 0;
    }
}

static int dwarf_read_ref_form(TfReader *r, uint64_t form, const TfCuFmt *fmt, uint64_t *out) {
    uint8_t u8 = 0;
    uint16_t u16 = 0;
    uint32_t u32 = 0;
    uint64_t u64 = 0;
    switch (form) {
        case DW_FORM_ref1:
            if (!rd_u8(r, &u8)) return 0;
            *out = fmt->cu_offset + u8;
            return 1;
        case DW_FORM_ref2:
            if (!rd_u16(r, &u16)) return 0;
            *out = fmt->cu_offset + u16;
            return 1;
        case DW_FORM_ref4:
            if (!rd_u32(r, &u32)) return 0;
            *out = fmt->cu_offset + u32;
            return 1;
        case DW_FORM_ref8:
            if (!rd_u64(r, &u64)) return 0;
            *out = fmt->cu_offset + u64;
            return 1;
        case DW_FORM_ref_udata:
            if (!rd_uleb128(r, &u64)) return 0;
            *out = fmt->cu_offset + u64;
            return 1;
        case DW_FORM_ref_addr:
            return rd_sized(r, fmt->version <= 2 ? fmt->addr_size : fmt->off_size, out);
        default:
            return 0;
    }
}

static int dwarf_read_str_form(TfReader *r, uint64_t form, const TfCuFmt *fmt,
                               const TfDwarfSections *sec, const uint8_t **ptr, uint64_t *len) {
    if (form == DW_FORM_string) {
        const char *s = rd_cstr(r);
        if (!s) return 0;
        *ptr = (const uint8_t *)s;
        *len = strlen(s);
        return 1;
    }
    if (form == DW_FORM_strp) {
        uint64_t off = 0;
        if (!rd_sized(r, fmt->off_size, &off)) return 0;
        if (!sec->str || off >= sec->str_len) { *ptr = NULL; *len = 0; return 1; }
        const char *s = (const char *)(sec->str + off);
        const void *nul = memchr(s, '\0', sec->str_len - (size_t)off);
        *ptr = (const uint8_t *)s;
        *len = nul ? (uint64_t)((const uint8_t *)nul - (const uint8_t *)s) : (uint64_t)(sec->str_len - (size_t)off);
        return 1;
    }
    return 0;
}

static int dwarf_read_die_attrs(TfReader *r, const TfAbbrevTable *ab, const TfAbbrevDecl *decl,
                                const TfCuFmt *fmt, const TfDwarfSections *sec,
                                int want_attrs, TfDieAttrs *out) {
    const TfAbbrevAttr *attrs = (const TfAbbrevAttr *)ab->attrs.data;
    if (want_attrs) {
        memset(out, 0, sizeof(*out));
        out->origin_offset = UINT64_MAX;
    }
    for (uint32_t i = 0; i < decl->attr_count; i++) {
        uint64_t aname = attrs[decl->attr_start + i].name;
        uint64_t aform = attrs[decl->attr_start + i].form;
        int64_t imp = attrs[decl->attr_start + i].implicit_const;
        while (aform == DW_FORM_indirect) {
            if (!rd_uleb128(r, &aform)) return 0;
        }
        if (!want_attrs) {
            if (!dwarf_skip_form(r, aform, fmt)) return 0;
            continue;
        }
        uint64_t uval = 0;
        int is_addr = 0;
        switch (aname) {
            case DW_AT_low_pc:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) {
                    out->has_low_pc = 1;
                    out->low_pc = uval;
                } else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_high_pc:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) {
                    out->has_high_pc = 1;
                    out->high_pc_is_offset = !is_addr;
                    out->high_pc = uval;
                } else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_ranges:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) {
                    out->has_ranges = 1;
                    out->ranges_off = uval;
                } else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_stmt_list:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) {
                    out->has_stmt_list = 1;
                    out->stmt_list = uval;
                } else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_name:
                if (!dwarf_read_str_form(r, aform, fmt, sec, &out->name, &out->name_len)) {
                    if (!dwarf_skip_form(r, aform, fmt)) return 0;
                }
                break;
            case DW_AT_linkage_name:
            case DW_AT_MIPS_linkage_name:
                if (!dwarf_read_str_form(r, aform, fmt, sec, &out->linkage_name, &out->linkage_len)) {
                    if (!dwarf_skip_form(r, aform, fmt)) return 0;
                }
                break;
            case DW_AT_abstract_origin:
            case DW_AT_specification:
                if (dwarf_read_ref_form(r, aform, fmt, &uval)) {
                    if (out->origin_offset == UINT64_MAX) out->origin_offset = uval;
                } else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_decl_file:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) out->decl_file = (uint32_t)uval;
                else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_decl_line:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) out->decl_line = (uint32_t)uval;
                else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_call_file:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) out->call_file = (uint32_t)uval;
                else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_call_line:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) out->call_line = (uint32_t)uval;
                else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            case DW_AT_call_column:
                if (dwarf_read_uint_form(r, aform, imp, fmt, &uval, &is_addr)) out->call_col = (uint32_t)uval;
                else if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
            default:
                if (!dwarf_skip_form(r, aform, fmt)) return 0;
                break;
        }
    }
    return 1;
}

static void dwarf_emit_sub_range(TfDwarfIndex *idx, uint64_t lo, uint64_t hi,
                                 uint32_t cu_idx, uint32_t die_idx) {
    if (hi <= lo) return;
    TfAddrRange *ar = (TfAddrRange *)vec_push_uninit(&idx->sub_ranges, sizeof(TfAddrRange));
    if (!ar) return;
    ar->low_pc = lo;
    ar->high_pc = hi;
    ar->cu_idx = cu_idx;
    ar->die_idx = die_idx;
}

static void dwarf_emit_inline_range(TfDwarfIndex *idx, uint64_t lo, uint64_t hi,
                                    uint32_t die_idx, uint32_t parent_sub,
                                    uint32_t depth, const TfDieAttrs *a) {
    if (hi <= lo) return;
    TfInlineRange *ir = (TfInlineRange *)vec_push_uninit(&idx->inline_ranges, sizeof(TfInlineRange));
    if (!ir) return;
    ir->low_pc = lo;
    ir->high_pc = hi;
    ir->die_idx = die_idx;
    ir->parent_sub = parent_sub;
    ir->depth = depth;
    ir->call_file = a->call_file;
    ir->call_line = a->call_line;
    ir->call_col = a->call_col;
}

static void dwarf_add_die_ranges(TfDwarfIndex *idx, const TfDieAttrs *a, uint64_t cu_low_pc,
                                 uint8_t addr_size, int is_inline, uint32_t cu_idx,
                                 uint32_t die_idx, uint32_t parent_sub, uint32_t depth) {
    if (a->has_low_pc && a->has_high_pc) {
        uint64_t hi = a->high_pc_is_offset ? (a->low_pc + a->high_pc) : a->high_pc;
        if (is_inline) dwarf_emit_inline_range(idx, a->low_pc, hi, die_idx, parent_sub, depth, a);
        else dwarf_emit_sub_range(idx, a->low_pc, hi, cu_idx, die_idx);
        return;
    }
    if (!a->has_ranges || !idx->sec.ranges || a->ranges_off >= idx->sec.ranges_len) return;
    TfReader rr = rd_make(idx->sec.ranges, idx->sec.ranges_len, (size_t)a->ranges_off);
    uint64_t base = cu_low_pc;
    uint64_t base_marker = addr_size == 4 ? 0xffffffffull : UINT64_MAX;
    for (;;) {
        uint64_t b = 0, e = 0;
        if (!rd_sized(&rr, addr_size, &b) || !rd_sized(&rr, addr_size, &e)) break;
        if (b == 0 && e == 0) break;
        if (b == base_marker) { base = e; continue; }
        if (e > b) {
            if (is_inline) dwarf_emit_inline_range(idx, base + b, base + e, die_idx, parent_sub, depth, a);
            else dwarf_emit_sub_range(idx, base + b, base + e, cu_idx, die_idx);
        }
    }
}

enum { DIE_STACK_MAX = 128 };

typedef struct {
    uint32_t active_sub;
    uint32_t inline_depth;
} TfDieFrame;

static int dwarf_parse_cu(TfArenaPool *pool, TfDwarfIndex *idx, TfAbbrevTable *ab,
                          uint64_t *cached_ab_off, TfReader *r) {
    uint64_t cu_offset = r->pos;
    uint32_t len32 = 0;
    if (!rd_u32(r, &len32) || len32 == 0) return 0;
    uint8_t off_size = 4;
    uint64_t unit_len = len32;
    if (len32 == 0xffffffffu) {
        off_size = 8;
        if (!rd_u64(r, &unit_len)) return 0;
    }
    if (unit_len > r->len - r->pos) return 0;
    uint64_t cu_end = r->pos + unit_len;

    uint16_t ver = 0;
    uint64_t ab_off = 0;
    uint8_t addr_size = 0;
    if (!rd_u16(r, &ver) || ver < 2 || ver > 4 ||
        !rd_sized(r, off_size, &ab_off) || !rd_u8(r, &addr_size)) {
        r->pos = (size_t)cu_end;
        return 1;
    }
    if (*cached_ab_off != ab_off) {
        if (!abbrev_parse(idx->sec.abbrev, idx->sec.abbrev_len, ab_off, ab)) {
            r->pos = (size_t)cu_end;
            return 1;
        }
        *cached_ab_off = ab_off;
    }

    uint32_t cu_idx = (uint32_t)idx->cus.len;
    TfCuEntry *cu = (TfCuEntry *)vec_push_uninit(&idx->cus, sizeof(TfCuEntry));
    if (!cu) { r->pos = (size_t)cu_end; return 0; }
    memset(cu, 0, sizeof(*cu));

    TfCuFmt fmt = {ver, addr_size, off_size, cu_offset};
    TfDieFrame stack[DIE_STACK_MAX];
    uint32_t tree_depth = 0;
    uint64_t cu_low_pc = 0;

    while (r->pos < cu_end) {
        uint64_t die_offset = r->pos;
        uint64_t code = 0;
        if (!rd_uleb128(r, &code)) break;
        if (code == 0) {
            if (tree_depth == 0) break;
            tree_depth--;
            continue;
        }
        const TfAbbrevDecl *decl = abbrev_find(ab, code);
        if (!decl) break;

        int is_cu = decl->tag == DW_TAG_compile_unit;
        int is_sub = decl->tag == DW_TAG_subprogram;
        int is_inl = decl->tag == DW_TAG_inlined_subroutine;
        TfDieAttrs a;
        if (!dwarf_read_die_attrs(r, ab, decl, &fmt, &idx->sec, is_cu || is_sub || is_inl, &a)) break;

        uint32_t cur_sub = (tree_depth > 0 && tree_depth <= DIE_STACK_MAX)
                               ? stack[tree_depth - 1].active_sub : UINT32_MAX;
        uint32_t cur_inl = (tree_depth > 0 && tree_depth <= DIE_STACK_MAX)
                               ? stack[tree_depth - 1].inline_depth : 0;

        if (is_cu) {
            if (a.has_low_pc) cu_low_pc = a.low_pc;
            TfCuEntry *cu_ptr = &((TfCuEntry *)idx->cus.data)[cu_idx];
            cu_ptr->low_pc = cu_low_pc;
            if (a.has_stmt_list) {
                cu_ptr->has_stmt_list = 1;
                cu_ptr->stmt_list = a.stmt_list;
                cu_ptr->has_line_prog = line_parse_header(
                    pool, idx->sec.line, idx->sec.line_len, a.stmt_list, addr_size, &cu_ptr->line_prog);
            }
        } else if (is_sub || is_inl) {
            uint32_t die_idx = (uint32_t)idx->dies.len;
            TfDieEntry *de = (TfDieEntry *)vec_push_uninit(&idx->dies, sizeof(TfDieEntry));
            if (!de) break;
            de->die_offset = die_offset;
            de->name = a.name ? a.name : a.linkage_name;
            de->name_len = a.name ? a.name_len : a.linkage_len;
            de->origin_offset = a.origin_offset;
            de->decl_file = a.decl_file;
            de->decl_line = a.decl_line;
            if (is_sub && (a.has_low_pc || a.has_ranges)) {
                dwarf_add_die_ranges(idx, &a, cu_low_pc, addr_size, 0, cu_idx, die_idx, UINT32_MAX, 0);
                cur_sub = die_idx;
                cur_inl = 0;
            } else if (is_inl && cur_sub != UINT32_MAX) {
                cur_inl++;
                if (a.has_low_pc || a.has_ranges) {
                    dwarf_add_die_ranges(idx, &a, cu_low_pc, addr_size, 1, cu_idx, die_idx, cur_sub, cur_inl);
                }
            }
        }

        if (decl->has_children) {
            if (tree_depth < DIE_STACK_MAX) {
                stack[tree_depth].active_sub = cur_sub;
                stack[tree_depth].inline_depth = cur_inl;
            }
            tree_depth++;
        }
    }

    r->pos = (size_t)cu_end;
    return 1;
}

// Allocation-free heapsorts for sorted index tables.
static int addr_range_less(const TfAddrRange *a, const TfAddrRange *b) {
    return a->low_pc < b->low_pc || (a->low_pc == b->low_pc && a->high_pc < b->high_pc);
}

static void sort_addr_ranges(TfAddrRange *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start-- > 0;) {
        size_t root = start;
        while (root * 2 + 1 < n) {
            size_t child = root * 2 + 1;
            if (child + 1 < n && addr_range_less(&a[child], &a[child + 1])) child++;
            if (!addr_range_less(&a[root], &a[child])) break;
            TfAddrRange tmp = a[root]; a[root] = a[child]; a[child] = tmp;
            root = child;
        }
    }
    for (size_t end = n; end-- > 1;) {
        TfAddrRange tmp = a[0]; a[0] = a[end]; a[end] = tmp;
        size_t root = 0;
        while (root * 2 + 1 < end) {
            size_t child = root * 2 + 1;
            if (child + 1 < end && addr_range_less(&a[child], &a[child + 1])) child++;
            if (!addr_range_less(&a[root], &a[child])) break;
            TfAddrRange t = a[root]; a[root] = a[child]; a[child] = t;
            root = child;
        }
    }
}

static int inline_range_less(const TfInlineRange *a, const TfInlineRange *b) {
    if (a->parent_sub != b->parent_sub) return a->parent_sub < b->parent_sub;
    return a->depth < b->depth;
}

static void sort_inline_ranges(TfInlineRange *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start-- > 0;) {
        size_t root = start;
        while (root * 2 + 1 < n) {
            size_t child = root * 2 + 1;
            if (child + 1 < n && inline_range_less(&a[child], &a[child + 1])) child++;
            if (!inline_range_less(&a[root], &a[child])) break;
            TfInlineRange tmp = a[root]; a[root] = a[child]; a[child] = tmp;
            root = child;
        }
    }
    for (size_t end = n; end-- > 1;) {
        TfInlineRange tmp = a[0]; a[0] = a[end]; a[end] = tmp;
        size_t root = 0;
        while (root * 2 + 1 < end) {
            size_t child = root * 2 + 1;
            if (child + 1 < end && inline_range_less(&a[child], &a[child + 1])) child++;
            if (!inline_range_less(&a[root], &a[child])) break;
            TfInlineRange t = a[root]; a[root] = a[child]; a[child] = t;
            root = child;
        }
    }
}

static int dwarf_build_index(TfArenaPool *pool, const TfDwarfSections *sec, TfDwarfIndex *idx) {
    memset(idx, 0, sizeof(*idx));
    idx->sec = *sec;
    if (!sec->info || sec->info_len == 0 || !sec->abbrev || sec->abbrev_len == 0) return 0;

    TfAbbrevTable ab;
    vec_init(&ab.decls);
    vec_init(&ab.attrs);
    uint64_t cached_ab_off = UINT64_MAX;

    TfReader r = rd_make(sec->info, sec->info_len, 0);
    while (r.pos < r.len) {
        if (!dwarf_parse_cu(pool, idx, &ab, &cached_ab_off, &r)) break;
    }
    abbrev_free(&ab);

    sort_addr_ranges((TfAddrRange *)idx->sub_ranges.data, idx->sub_ranges.len);
    sort_inline_ranges((TfInlineRange *)idx->inline_ranges.data, idx->inline_ranges.len);
    return idx->sub_ranges.len > 0;
}

static const TfDieEntry *dwarf_find_die_by_offset(const TfDwarfIndex *idx, uint64_t offset) {
    const TfDieEntry *dies = (const TfDieEntry *)idx->dies.data;
    size_t lo = 0, hi = idx->dies.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (dies[mid].die_offset < offset) lo = mid + 1;
        else hi = mid;
    }
    if (lo < idx->dies.len && dies[lo].die_offset == offset) return &dies[lo];
    return NULL;
}

static TfSlice dwarf_resolve_name(const TfDwarfIndex *idx, uint32_t die_idx) {
    const TfDieEntry *dies = (const TfDieEntry *)idx->dies.data;
    if (die_idx >= idx->dies.len) {
        TfSlice unk = {(const uint8_t *)"<unknown>", 9};
        return unk;
    }
    const TfDieEntry *cur = &dies[die_idx];
    for (int hop = 0; hop < 8 && cur; hop++) {
        if (cur->name && cur->name_len > 0) {
            TfSlice s = {cur->name, cur->name_len};
            return s;
        }
        if (cur->origin_offset == UINT64_MAX) break;
        cur = dwarf_find_die_by_offset(idx, cur->origin_offset);
    }
    TfSlice unk = {(const uint8_t *)"<unknown>", 9};
    return unk;
}

static const TfAddrRange *dwarf_find_sub_range(const TfDwarfIndex *idx, uint64_t pc) {
    const TfAddrRange *ar = (const TfAddrRange *)idx->sub_ranges.data;
    size_t n = idx->sub_ranges.len;
    if (n == 0) return NULL;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ar[mid].low_pc <= pc) lo = mid + 1;
        else hi = mid;
    }
    // Scan backward from `lo` in case of nested/overlapping ranges.
    while (lo > 0) {
        lo--;
        if (pc >= ar[lo].low_pc && pc < ar[lo].high_pc) return &ar[lo];
        if (ar[lo].high_pc <= pc && lo + 8 < hi) break;
    }
    return NULL;
}

static uint32_t dwarf_collect_inlines(const TfDwarfIndex *idx, uint32_t sub_die, uint64_t pc,
                                      const TfInlineRange **hits, uint32_t max_hits) {
    const TfInlineRange *ir = (const TfInlineRange *)idx->inline_ranges.data;
    size_t n = idx->inline_ranges.len;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ir[mid].parent_sub < sub_die) lo = mid + 1;
        else hi = mid;
    }
    uint32_t count = 0;
    for (size_t i = lo; i < n && ir[i].parent_sub == sub_die; i++) {
        if (pc >= ir[i].low_pc && pc < ir[i].high_pc) {
            if (count < max_hits) hits[count++] = &ir[i];
        }
    }
    // Insertion sort by depth descending (innermost first).
    for (uint32_t i = 1; i < count; i++) {
        const TfInlineRange *key = hits[i];
        uint32_t j = i;
        while (j > 0 && hits[j - 1]->depth < key->depth) {
            hits[j] = hits[j - 1];
            j--;
        }
        hits[j] = key;
    }
    return count;
}

static int slice_contains(TfSlice s, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || s.len < nlen) return 0;
    for (uint64_t i = 0; i <= s.len - nlen; i++) {
        if (memcmp(s.ptr + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

// LLVM moves unlikely blocks to `<function>.cold.<n>`, which only that function
// calls. When it holds inlined calls, the two physical frames are one: the cold
// one knows those calls, and its caller knows the function's name.
typedef struct {
    int pending;
    TfSlice file;
    uint64_t line, column;
} TfColdCall;

static uint32_t dwarf_symbolize_in_index(const TfDwarfIndex *idx, uint64_t pc,
                                         TfDwarfFrame *out, uint32_t max_frames, TfColdCall *cold) {
    const TfAddrRange *sr = dwarf_find_sub_range(idx, pc);
    if (!sr) return 0;

    const TfCuEntry *cu = &((const TfCuEntry *)idx->cus.data)[sr->cu_idx];
    const TfLineProg *lp = cu->has_line_prog ? &cu->line_prog : NULL;

    uint64_t cur_file_idx = 0, cur_line = 0, cur_col = 0;
    int got_line = lp && line_lookup_pc(idx->sec.line, idx->sec.line_len, lp, pc,
                                        &cur_file_idx, &cur_line, &cur_col);
    if (!got_line && sr->die_idx < idx->dies.len) {
        const TfDieEntry *sub_die = &((const TfDieEntry *)idx->dies.data)[sr->die_idx];
        cur_file_idx = sub_die->decl_file;
        cur_line = sub_die->decl_line;
        cur_col = 0;
    }

    const TfInlineRange *inlines[64];
    uint32_t inl_count = dwarf_collect_inlines(idx, sr->die_idx, pc, inlines, 64);
    int continues = cold && cold->pending;

    uint32_t emitted = 0;
    for (uint32_t i = 0; i < inl_count; i++) {
        if (!continues && emitted < max_frames) {
            TfSlice fn = dwarf_resolve_name(idx, inlines[i]->die_idx);
            TfSlice file = line_file_slice(lp, cur_file_idx);
            out[emitted].fn_ptr = fn.ptr;
            out[emitted].fn_len = fn.len;
            out[emitted].file_ptr = file.ptr;
            out[emitted].file_len = file.len;
            out[emitted].line = cur_line;
            out[emitted].column = cur_col;
        }
        if (!continues) emitted++;
        cur_file_idx = inlines[i]->call_file;
        cur_line = inlines[i]->call_line;
        cur_col = inlines[i]->call_col;
    }

    TfSlice sub_fn = dwarf_resolve_name(idx, sr->die_idx);
    TfSlice file = line_file_slice(lp, cur_file_idx);
    if (continues) {
        cold->pending = 0;
        if (cold->line != 0) {
            file = cold->file;
            cur_line = cold->line;
            cur_col = cold->column;
        }
    }
    if (slice_contains(sub_fn, ".cold.")) {
        if (cold) *cold = (TfColdCall){inl_count > 0, file, cur_line, cur_col};
    } else {
        if (emitted < max_frames) {
            out[emitted].fn_ptr = sub_fn.ptr;
            out[emitted].fn_len = sub_fn.len;
            out[emitted].file_ptr = file.ptr;
            out[emitted].file_len = file.len;
            out[emitted].line = cur_line;
            out[emitted].column = cur_col;
        }
        emitted++;
    }
    return emitted;
}

// ---------------------------------------------------------------------------
// 6. Linked images: ELF, or Mach-O with .dSYM and N_OSO / N_FUN STABS
// ---------------------------------------------------------------------------

typedef struct {
    const char *path;
    int has_dwarf;
    TfDwarfIndex dwarf;
} TfOsoEntry;

typedef struct {
    uint64_t linked_addr;
    uint64_t size;
    uint64_t obj_addr;
    const char *sym_name;
    uint32_t oso_idx;
    uint8_t has_obj_addr;
} TfFunMap;

typedef struct {
    intptr_t slide;
    uintptr_t text_start;
    uintptr_t text_end;
    int has_debug_info;
    int has_image_index;
    TfArenaPool pool;
    TfDwarfIndex image_index;
    TfMmapVec osos;     // TfOsoEntry
    TfMmapVec fun_maps; // TfFunMap (sorted by linked_addr)
} TfDwarfState;

static TfDwarfState g_dwarf;
static _Atomic int g_dwarf_ready = 0;
static pthread_mutex_t g_dwarf_lock = PTHREAD_MUTEX_INITIALIZER;

static const uint8_t *mmap_file_ro(const char *path, size_t *out_size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    void *p = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    *out_size = sz;
    return (const uint8_t *)p;
}

#if defined(__APPLE__)
static int macho_parse_dwarf_sections(const uint8_t *buf, size_t len,
                                      uint8_t out_uuid[16], int *has_uuid,
                                      TfDwarfSections *sec) {
    memset(sec, 0, sizeof(*sec));
    if (has_uuid) *has_uuid = 0;
    if (len < sizeof(struct mach_header_64)) return 0;
    const struct mach_header_64 *mh = (const struct mach_header_64 *)buf;
    if (mh->magic != MH_MAGIC_64) return 0;

    size_t pos = sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (len - pos < sizeof(struct load_command)) break;
        const struct load_command *lc = (const struct load_command *)(buf + pos);
        if (lc->cmdsize < sizeof(struct load_command) || lc->cmdsize > len - pos) break;
        size_t cmd_end = pos + lc->cmdsize;

        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command) && has_uuid) {
            const struct uuid_command *uc = (const struct uuid_command *)lc;
            memcpy(out_uuid, uc->uuid, 16);
            *has_uuid = 1;
        } else if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            size_t sect_pos = pos + sizeof(struct segment_command_64);
            for (uint32_t s = 0; s < seg->nsects; s++) {
                if (cmd_end - sect_pos < sizeof(struct section_64)) break;
                const struct section_64 *sc = (const struct section_64 *)(buf + sect_pos);
                sect_pos += sizeof(struct section_64);
                if (strncmp(sc->segname, "__DWARF", 16) != 0) continue;
                if (sc->offset > len || sc->size > len - sc->offset) continue;
                const uint8_t *data = buf + sc->offset;
                if (strncmp(sc->sectname, "__debug_info", 16) == 0) {
                    sec->info = data; sec->info_len = (size_t)sc->size;
                } else if (strncmp(sc->sectname, "__debug_abbrev", 16) == 0) {
                    sec->abbrev = data; sec->abbrev_len = (size_t)sc->size;
                } else if (strncmp(sc->sectname, "__debug_str", 16) == 0) {
                    sec->str = data; sec->str_len = (size_t)sc->size;
                } else if (strncmp(sc->sectname, "__debug_line", 16) == 0) {
                    sec->line = data; sec->line_len = (size_t)sc->size;
                } else if (strncmp(sc->sectname, "__debug_ranges", 16) == 0) {
                    sec->ranges = data; sec->ranges_len = (size_t)sc->size;
                }
            }
        }
        pos += lc->cmdsize;
    }
    return sec->info != NULL && sec->abbrev != NULL;
}

static int try_load_dsym_at(const char *exe_path, const uint8_t exe_uuid[16], int has_exe_uuid) {
    const char *slash = strrchr(exe_path, '/');
    const char *base = slash ? slash + 1 : exe_path;
    size_t exe_len = strlen(exe_path);
    size_t base_len = strlen(base);
    static const char mid[] = ".dSYM/Contents/Resources/DWARF/";
    if (exe_len + sizeof(mid) + base_len >= PATH_MAX) return 0;

    char dsym_path[PATH_MAX];
    memcpy(dsym_path, exe_path, exe_len);
    memcpy(dsym_path + exe_len, mid, sizeof(mid) - 1);
    memcpy(dsym_path + exe_len + sizeof(mid) - 1, base, base_len + 1);

    size_t sz = 0;
    const uint8_t *buf = mmap_file_ro(dsym_path, &sz);
    if (!buf) return 0;

    uint8_t dsym_uuid[16];
    int has_dsym_uuid = 0;
    TfDwarfSections sec;
    if (!macho_parse_dwarf_sections(buf, sz, dsym_uuid, &has_dsym_uuid, &sec)) {
        munmap((void *)buf, sz);
        return 0;
    }
    if (has_exe_uuid && (!has_dsym_uuid || memcmp(exe_uuid, dsym_uuid, 16) != 0)) {
        munmap((void *)buf, sz);
        return 0;
    }
    if (!dwarf_build_index(&g_dwarf.pool, &sec, &g_dwarf.image_index)) {
        munmap((void *)buf, sz);
        return 0;
    }
    g_dwarf.has_image_index = 1;
    g_dwarf.has_debug_info = 1;
    return 1;
}

static int try_load_dsym(const uint8_t exe_uuid[16], int has_exe_uuid) {
    char raw[PATH_MAX];
    uint32_t sz = sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) return 0;
    if (try_load_dsym_at(raw, exe_uuid, has_exe_uuid)) return 1;
    char resolved[PATH_MAX];
    if (realpath(raw, resolved) && strcmp(raw, resolved) != 0) {
        return try_load_dsym_at(resolved, exe_uuid, has_exe_uuid);
    }
    return 0;
}

// Temporary open-addressing hash table for resolving symbol addresses in a .o file.
typedef struct {
    const char *name;
    uint64_t addr;
} TfSymSlot;

static uint64_t fnv1a_cstr(const char *s) {
    uint64_t h = 14695981039346656037ull;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 1099511628211ull;
    }
    return h;
}

static int oso_resolve_symbols(const uint8_t *buf, size_t len, uint32_t oso_idx) {
    const struct mach_header_64 *mh = (const struct mach_header_64 *)buf;
    size_t pos = sizeof(struct mach_header_64);
    const struct symtab_command *st = NULL;
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (len - pos < sizeof(struct load_command)) break;
        const struct load_command *lc = (const struct load_command *)(buf + pos);
        if (lc->cmdsize < sizeof(struct load_command) || lc->cmdsize > len - pos) break;
        if (lc->cmd == LC_SYMTAB && lc->cmdsize >= sizeof(struct symtab_command)) {
            st = (const struct symtab_command *)lc;
            break;
        }
        pos += lc->cmdsize;
    }
    if (!st || st->nsyms == 0 || st->strsize == 0) return 0;
    if (st->symoff > len || (size_t)st->nsyms > (len - st->symoff) / sizeof(struct nlist_64)) return 0;
    if (st->stroff > len || st->strsize > len - st->stroff) return 0;

    const struct nlist_64 *syms = (const struct nlist_64 *)(buf + st->symoff);
    const char *strs = (const char *)(buf + st->stroff);
    if (strs[st->strsize - 1] != '\0') return 0;

    size_t cap = 64;
    while (cap < (size_t)st->nsyms * 2) cap *= 2;
    size_t map_bytes = page_round(cap * sizeof(TfSymSlot));
    TfSymSlot *tab = (TfSymSlot *)mmap_anon(map_bytes);
    if (!tab) return 0;

    size_t mask = cap - 1;
    for (uint32_t i = 0; i < st->nsyms; i++) {
        const struct nlist_64 *s = &syms[i];
        if ((s->n_type & N_STAB) != 0) continue;
        if ((s->n_type & N_TYPE) != N_SECT) continue;
        if (s->n_un.n_strx == 0 || s->n_un.n_strx >= st->strsize) continue;
        const char *name = strs + s->n_un.n_strx;
        if (name[0] == '\0') continue;
        size_t idx = (size_t)(fnv1a_cstr(name) & mask);
        while (tab[idx].name) idx = (idx + 1) & mask;
        tab[idx].name = name;
        tab[idx].addr = s->n_value;
    }

    TfFunMap *fms = (TfFunMap *)g_dwarf.fun_maps.data;
    int resolved_any = 0;
    for (size_t i = 0; i < g_dwarf.fun_maps.len; i++) {
        if (fms[i].oso_idx != oso_idx) continue;
        const char *target = fms[i].sym_name;
        size_t idx = (size_t)(fnv1a_cstr(target) & mask);
        while (tab[idx].name) {
            if (strcmp(tab[idx].name, target) == 0) {
                fms[i].obj_addr = tab[idx].addr;
                fms[i].has_obj_addr = 1;
                resolved_any = 1;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    munmap(tab, map_bytes);
    return resolved_any;
}

static void sort_fun_maps(TfFunMap *a, size_t n) {
    if (n < 2) return;
    for (size_t start = n / 2; start-- > 0;) {
        size_t root = start;
        while (root * 2 + 1 < n) {
            size_t child = root * 2 + 1;
            if (child + 1 < n && a[child].linked_addr < a[child + 1].linked_addr) child++;
            if (a[root].linked_addr >= a[child].linked_addr) break;
            TfFunMap tmp = a[root]; a[root] = a[child]; a[child] = tmp;
            root = child;
        }
    }
    for (size_t end = n; end-- > 1;) {
        TfFunMap tmp = a[0]; a[0] = a[end]; a[end] = tmp;
        size_t root = 0;
        while (root * 2 + 1 < end) {
            size_t child = root * 2 + 1;
            if (child + 1 < end && a[child].linked_addr < a[child + 1].linked_addr) child++;
            if (a[root].linked_addr >= a[child].linked_addr) break;
            TfFunMap t = a[root]; a[root] = a[child]; a[child] = t;
            root = child;
        }
    }
}

static void try_load_oso_stabs(const struct symtab_command *st, uintptr_t linkedit_base) {
    if (!st || st->nsyms == 0 || st->strsize == 0 || linkedit_base == 0) return;
    const struct nlist_64 *syms = (const struct nlist_64 *)(linkedit_base + st->symoff);
    const char *strs = (const char *)(linkedit_base + st->stroff);
    if (strs[st->strsize - 1] != '\0') return;

    uint32_t cur_oso = UINT32_MAX;
    for (uint32_t i = 0; i < st->nsyms; i++) {
        const struct nlist_64 *s = &syms[i];
        if ((s->n_type & N_STAB) == 0) continue;
        if (s->n_type == N_OSO) {
            cur_oso = UINT32_MAX;
            if (s->n_un.n_strx == 0 || s->n_un.n_strx >= st->strsize) continue;
            const char *path = strs + s->n_un.n_strx;
            if (path[0] == '\0') continue;
            uint32_t idx = (uint32_t)g_dwarf.osos.len;
            TfOsoEntry *e = (TfOsoEntry *)vec_push_uninit(&g_dwarf.osos, sizeof(TfOsoEntry));
            if (!e) continue;
            memset(e, 0, sizeof(*e));
            e->path = path;
            cur_oso = idx;
        } else if (s->n_type == N_SO &&
                   (s->n_un.n_strx == 0 || s->n_un.n_strx >= st->strsize || strs[s->n_un.n_strx] == '\0')) {
            cur_oso = UINT32_MAX;
        } else if (s->n_type == N_FUN && cur_oso != UINT32_MAX) {
            if (s->n_un.n_strx == 0 || s->n_un.n_strx >= st->strsize) continue;
            const char *name = strs + s->n_un.n_strx;
            if (name[0] == '\0') continue;
            uint64_t fsize = 0;
            if (i + 1 < st->nsyms && syms[i + 1].n_type == N_FUN &&
                (syms[i + 1].n_un.n_strx == 0 || syms[i + 1].n_un.n_strx >= st->strsize ||
                 strs[syms[i + 1].n_un.n_strx] == '\0')) {
                fsize = syms[i + 1].n_value;
                i++;
            }
            if (fsize == 0) continue;
            TfFunMap *fm = (TfFunMap *)vec_push_uninit(&g_dwarf.fun_maps, sizeof(TfFunMap));
            if (!fm) continue;
            fm->linked_addr = s->n_value;
            fm->size = fsize;
            fm->obj_addr = 0;
            fm->sym_name = name;
            fm->oso_idx = cur_oso;
            fm->has_obj_addr = 0;
        }
    }

    if (g_dwarf.fun_maps.len == 0) return;

    TfOsoEntry *osos = (TfOsoEntry *)g_dwarf.osos.data;
    for (uint32_t i = 0; i < (uint32_t)g_dwarf.osos.len; i++) {
        size_t sz = 0;
        const uint8_t *buf = mmap_file_ro(osos[i].path, &sz);
        if (!buf) continue;
        TfDwarfSections sec;
        if (!macho_parse_dwarf_sections(buf, sz, NULL, NULL, &sec)) {
            munmap((void *)buf, sz);
            continue;
        }
        if (dwarf_build_index(&g_dwarf.pool, &sec, &osos[i].dwarf) &&
            oso_resolve_symbols(buf, sz, i)) {
            osos[i].has_dwarf = 1;
            g_dwarf.has_debug_info = 1;
        } else {
            munmap((void *)buf, sz);
        }
    }

    sort_fun_maps((TfFunMap *)g_dwarf.fun_maps.data, g_dwarf.fun_maps.len);
}

static void dwarf_init_locked(void) {
    const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(0);
    if (!mh || mh->magic != MH_MAGIC_64) return;
    intptr_t slide = _dyld_get_image_vmaddr_slide(0);
    g_dwarf.slide = slide;

    uint8_t exe_uuid[16];
    int has_uuid = 0;
    uint64_t linkedit_vmaddr = 0, linkedit_fileoff = 0;
    int has_linkedit = 0;
    const struct symtab_command *symtab = NULL;

    const uint8_t *p = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        const struct load_command *lc = (const struct load_command *)p;
        if (lc->cmd == LC_UUID) {
            const struct uuid_command *uc = (const struct uuid_command *)lc;
            memcpy(exe_uuid, uc->uuid, 16);
            has_uuid = 1;
        } else if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                g_dwarf.text_start = (uintptr_t)((intptr_t)seg->vmaddr + slide);
                g_dwarf.text_end = g_dwarf.text_start + (uintptr_t)seg->vmsize;
            } else if (strncmp(seg->segname, "__LINKEDIT", 16) == 0) {
                linkedit_vmaddr = seg->vmaddr;
                linkedit_fileoff = seg->fileoff;
                has_linkedit = 1;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            symtab = (const struct symtab_command *)lc;
        }
        p += lc->cmdsize;
    }

    if (try_load_dsym(exe_uuid, has_uuid)) return;
    if (symtab && has_linkedit) {
        uintptr_t linkedit_base = (uintptr_t)((intptr_t)linkedit_vmaddr + slide) - (uintptr_t)linkedit_fileoff;
        try_load_oso_stabs(symtab, linkedit_base);
    }
}

#else
#include "tinfold-elf.h"
#endif

static void dwarf_ensure_init(void) {
    if (atomic_load_explicit(&g_dwarf_ready, memory_order_acquire)) return;
    pthread_mutex_lock(&g_dwarf_lock);
    if (!atomic_load_explicit(&g_dwarf_ready, memory_order_relaxed)) {
        dwarf_init_locked();
        atomic_store_explicit(&g_dwarf_ready, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_dwarf_lock);
}

// ---------------------------------------------------------------------------
// 7. Public API and frame-pointer walker
// ---------------------------------------------------------------------------

static const TfFunMap *find_fun_map(uint64_t unslid_pc) {
    const TfFunMap *fms = (const TfFunMap *)g_dwarf.fun_maps.data;
    size_t n = g_dwarf.fun_maps.len;
    if (n == 0) return NULL;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (fms[mid].linked_addr <= unslid_pc) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return NULL;
    const TfFunMap *fm = &fms[lo - 1];
    if (unslid_pc >= fm->linked_addr && unslid_pc < fm->linked_addr + fm->size) return fm;
    return NULL;
}

static uint32_t symbolize_fallback(uintptr_t pc, TfDwarfFrame *out, uint32_t max_frames) {
    if (pc < g_dwarf.text_start || pc >= g_dwarf.text_end) return 0;
    if (max_frames > 0) {
        Dl_info info;
        const char *name = "<unknown>";
        if (dladdr((const void *)pc, &info) && info.dli_sname && info.dli_sname[0] != '\0') {
            name = info.dli_sname;
        }
        out[0].fn_ptr = (const uint8_t *)name;
        out[0].fn_len = strlen(name);
        out[0].file_ptr = (const uint8_t *)"<unknown>";
        out[0].file_len = 9;
        out[0].line = 0;
        out[0].column = 0;
    }
    return 1;
}

int tf_dwarf_has_debug_info(void) {
    dwarf_ensure_init();
    return g_dwarf.has_debug_info;
}

static uint32_t dwarf_symbolize_call(uintptr_t pc, TfDwarfFrame *out, uint32_t max_frames, TfColdCall *cold) {
    dwarf_ensure_init();
    if (!g_dwarf.has_debug_info) {
        return symbolize_fallback(pc, out, max_frames);
    }
    if (pc < g_dwarf.text_start || pc >= g_dwarf.text_end) return 0;

    uint64_t unslid_pc = (uint64_t)((intptr_t)pc - g_dwarf.slide);
    if (g_dwarf.has_image_index) {
        return dwarf_symbolize_in_index(&g_dwarf.image_index, unslid_pc, out, max_frames, cold);
    }

    const TfFunMap *fm = find_fun_map(unslid_pc);
    if (!fm || !fm->has_obj_addr) return 0;
    const TfOsoEntry *oso = &((const TfOsoEntry *)g_dwarf.osos.data)[fm->oso_idx];
    if (!oso->has_dwarf) return 0;
    uint64_t obj_pc = (unslid_pc - fm->linked_addr) + fm->obj_addr;
    return dwarf_symbolize_in_index(&oso->dwarf, obj_pc, out, max_frames, cold);
}

uint32_t tf_dwarf_symbolize_pc(uintptr_t pc, TfDwarfFrame *out, uint32_t max_frames) {
    return dwarf_symbolize_call(pc, out, max_frames, NULL);
}

static uint32_t dwarf_count_in_index(const TfDwarfIndex *idx, uint64_t pc, TfColdCall *cold) {
    const TfAddrRange *sr = dwarf_find_sub_range(idx, pc);
    if (!sr) return 0;
    if (cold->pending) {
        cold->pending = 0;
        return 1;
    }
    const TfInlineRange *inlines[64];
    uint32_t count = dwarf_collect_inlines(idx, sr->die_idx, pc, inlines, 64);
    if (slice_contains(dwarf_resolve_name(idx, sr->die_idx), ".cold.")) {
        cold->pending = count > 0;
    } else {
        count++;
    }
    return count;
}

static uint32_t dwarf_count_pc(uintptr_t pc, TfColdCall *cold) {
    if (!g_dwarf.has_debug_info) {
        return (pc >= g_dwarf.text_start && pc < g_dwarf.text_end) ? 1 : 0;
    }
    if (pc < g_dwarf.text_start || pc >= g_dwarf.text_end) return 0;
    uint64_t unslid_pc = (uint64_t)((intptr_t)pc - g_dwarf.slide);
    if (g_dwarf.has_image_index) return dwarf_count_in_index(&g_dwarf.image_index, unslid_pc, cold);
    const TfFunMap *fm = find_fun_map(unslid_pc);
    if (!fm || !fm->has_obj_addr) return 0;
    const TfOsoEntry *oso = &((const TfOsoEntry *)g_dwarf.osos.data)[fm->oso_idx];
    if (!oso->has_dwarf) return 0;
    return dwarf_count_in_index(&oso->dwarf, (unslid_pc - fm->linked_addr) + fm->obj_addr, cold);
}

static void put_u64(uint8_t *dst, uint64_t v) {
    memcpy(dst, &v, 8);
}

// Writes one 48-byte `std/stack.Frame`: function slice (16B), file slice (16B),
// line (8B), column (8B).
static void write_stack_frame(uint8_t *dst, const TfDwarfFrame *f) {
    memset(dst, 0, 48);
    put_u64(dst, (uint64_t)(uintptr_t)f->fn_ptr);
    put_u64(dst + 8, f->fn_len);
    put_u64(dst + 16, (uint64_t)(uintptr_t)f->file_ptr);
    put_u64(dst + 24, f->file_len);
    put_u64(dst + 32, f->line);
    put_u64(dst + 40, f->column);
}

uint64_t tf_dwarf_walk_frames(uintptr_t start_fp, uintptr_t boundary_fp,
                              uint8_t *out_frames, uint64_t cap, uint64_t skip) {
    dwarf_ensure_init();
    uintptr_t stack_low, stack_high;
    if (!tf_stack_bounds(&stack_low, &stack_high)) return 0;

    uint64_t count = 0;
    TfColdCall cold = {0};
    uintptr_t fp = start_fp;
    for (uint32_t step = 0; step < 1048576; step++) {
        if (fp == 0 || (fp & 7u) != 0) break;
        if (stack_high < 16 || fp < stack_low || fp > stack_high - 16) break;
        if (boundary_fp != 0 && fp >= boundary_fp) break;

        uintptr_t next_fp = *(const uintptr_t *)fp;
        uintptr_t ret = *(const uintptr_t *)(fp + 8);
        if (boundary_fp != 0 && next_fp >= boundary_fp) break;

        if (ret >= 4) {
            if (!out_frames || count >= cap || skip >= 64) {
                uint32_t n = dwarf_count_pc(tf_call_pc(ret), &cold);
                if (skip >= n) {
                    skip -= n;
                } else {
                    count += n - skip;
                    skip = 0;
                }
            } else {
                TfDwarfFrame resolved[64];
                uint32_t n = dwarf_symbolize_call(tf_call_pc(ret), resolved, 64, &cold);
                uint32_t avail = n < 64 ? n : 64;
                for (uint32_t i = 0; i < avail; i++) {
                    if (skip > 0) {
                        skip--;
                        continue;
                    }
                    if (count < cap) {
                        write_stack_frame(out_frames + count * 48, &resolved[i]);
                    }
                    count++;
                }
            }
        }

        if (next_fp <= fp) break;
        fp = next_fp;
    }
    return count;
}

uint32_t tf_dwarf_capture_raw_pcs(uintptr_t pc, uintptr_t fp,
                                  uintptr_t *out, uint32_t max_pcs) {
    if (!out || max_pcs == 0) return 0;
    uint32_t n = 0;
    if (pc != 0) out[n++] = pc;
    uintptr_t stack_low, stack_high;
    if (!tf_stack_bounds(&stack_low, &stack_high)) return n;

    for (uint32_t step = 0; step < 100000 && n < max_pcs; step++) {
        if (fp == 0 || (fp & 7u) != 0) break;
        if (stack_high < 16 || fp < stack_low || fp > stack_high - 16) break;

        uintptr_t next_fp = *(const uintptr_t *)fp;
        uintptr_t ret = *(const uintptr_t *)(fp + 8);
        if (ret >= 4) out[n++] = tf_call_pc(ret);

        if (next_fp <= fp) break;
        fp = next_fp;
    }
    return n;
}
