#ifndef SEED_H
#define SEED_H

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t Sym;
typedef uint32_t Type;
typedef uint32_t FnId;
typedef uint32_t ModuleId;

#define SYM_NONE ((Sym)0)
#define TYPE_NONE ((Type)0)
#define FN_NONE ((FnId)UINT32_MAX)

typedef struct {
    uint32_t start;
    uint32_t end;
} Span;

typedef struct {
    const char *ptr;
    uint32_t len;
} Str;

typedef struct {
    Str text;
    Span span;
} Text;

static inline Str str_from_cstr(const char *s) {
    Str r = {s, (uint32_t)strlen(s)};
    return r;
}

static inline Str str_slice(const char *src, uint32_t start, uint32_t end) {
    Str r = {src + start, end - start};
    return r;
}

static inline bool str_eq(Str a, Str b) {
    return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);
}

static inline bool str_eq_cstr(Str a, const char *b) {
    size_t blen = strlen(b);
    return (size_t)a.len == blen && (blen == 0 || memcmp(a.ptr, b, blen) == 0);
}

static inline bool str_starts_with(Str a, const char *prefix) {
    size_t plen = strlen(prefix);
    return (size_t)a.len >= plen && (plen == 0 || memcmp(a.ptr, prefix, plen) == 0);
}

static inline bool str_ends_with(Str a, const char *suffix) {
    size_t slen = strlen(suffix);
    return (size_t)a.len >= slen && (slen == 0 || memcmp(a.ptr + a.len - slen, suffix, slen) == 0);
}

static inline uint32_t align_up_u32(uint32_t n, uint32_t align) {
    if (align <= 1) return n;
    return (n + align - 1u) & ~(align - 1u);
}

static inline size_t align_up_sz(size_t n, size_t align) {
    if (align <= 1) return n;
    return (n + align - 1u) & ~(align - 1u);
}

/* Diagnostics */
typedef struct {
    bool active;
    bool is_trap;
    const char *code;
    Span span;
    char msg[512];
} Diag;

void diag_set(Diag *d, const char *code, Span span, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void diag_set_trap(Diag *d, const char *code, Span span, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

/* Bump arena with nested mark/restore and optional ASan poisoning */
typedef struct ArenaChunk {
    struct ArenaChunk *prev;
    size_t cap;
    size_t used;
    bool oversized;
    _Alignas(16) uint8_t data[];
} ArenaChunk;

typedef struct {
    ArenaChunk *cur;
    ArenaChunk *free_list;
    size_t default_cap;
    size_t total_allocated;
} Arena;

typedef struct {
    ArenaChunk *chunk;
    size_t used;
} ArenaMark;

void arena_init(Arena *a, size_t default_cap);
void arena_free(Arena *a);
void *arena_alloc(Arena *a, size_t size, size_t align);
void *arena_alloc_raw(Arena *a, size_t size, size_t align);
char *arena_strdup(Arena *a, const char *s, size_t len);
ArenaMark arena_mark(const Arena *a);
void arena_restore(Arena *a, ArenaMark mark);

#define ARENA_NEW(a, T) ((T *)arena_alloc((a), sizeof(T), _Alignof(T)))
#define ARENA_ARR(a, T, n) ((T *)arena_alloc((a), sizeof(T) * (size_t)(n), _Alignof(T)))
#define ARENA_ARR_RAW(a, T, n) ((T *)arena_alloc_raw((a), sizeof(T) * (size_t)(n), _Alignof(T)))

/* Growable byte buffer (malloc/realloc backed) */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} Buf;

void buf_init(Buf *b, size_t initial_cap);
void buf_free(Buf *b);
void buf_clear(Buf *b);
void buf_reserve(Buf *b, size_t extra);
void buf_push_bytes(Buf *b, const void *src, size_t n);
void buf_push_cstr(Buf *b, const char *s);
void buf_push_u64(Buf *b, uint64_t v);
void buf_push_hex64(Buf *b, uint64_t v);
void buf_printf(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static inline void buf_push_byte(Buf *b, uint8_t c) {
    if (b->len >= b->cap) buf_reserve(b, 1);
    b->data[b->len++] = c;
}

/* Generic dynamic array helpers (explicitly managed) */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);

#define VEC_DEF(Name, T) \
    typedef struct {     \
        T *data;         \
        uint32_t len;    \
        uint32_t cap;    \
    } Name

#define VEC_INIT(v) do { (v)->data = NULL; (v)->len = 0; (v)->cap = 0; } while (0)
#define VEC_FREE(v) do { free((v)->data); (v)->data = NULL; (v)->len = 0; (v)->cap = 0; } while (0)
#define VEC_RESERVE(v, need) do { \
    uint32_t _need = (need); \
    if (_need > (v)->cap) { \
        size_t _nc = (v)->cap ? (size_t)(v)->cap * 2u : 8u; \
        while (_nc < (size_t)_need) _nc *= 2u; \
        if (_nc > (size_t)UINT32_MAX) { \
            fprintf(stderr, "out of memory: vector capacity overflow\n"); \
            abort(); \
        } \
        (v)->data = xrealloc((v)->data, _nc * sizeof(*(v)->data)); \
        (v)->cap = (uint32_t)_nc; \
    } \
} while (0)
#define VEC_PUSH(v, item) do { \
    VEC_RESERVE((v), (v)->len + 1u); \
    (v)->data[(v)->len++] = (item); \
} while (0)

/* String interner (length-delimited, supports embedded NUL) */
typedef struct {
    Arena *arena;
    Str *entries;     /* 1-indexed: entries[0] unused */
    uint32_t count;
    uint32_t cap;
    uint32_t *slots;  /* hash table storing Sym (0 = empty) */
    uint32_t slot_cap;
} Intern;

void intern_init(Intern *in, Arena *arena);
void intern_free(Intern *in);
Sym intern_str(Intern *in, const char *ptr, uint32_t len);
Sym intern_cstr(Intern *in, const char *s);
static inline Str intern_get(const Intern *in, Sym s) {
    return in->entries[s];
}

/* Open-addressed uint64_t -> uint32_t hash map */
typedef struct {
    uint64_t key;
    uint32_t val;
    uint32_t state; /* 0 = empty, 1 = occupied, 2 = tombstone */
} U64Slot;

typedef struct {
    U64Slot *slots;
    uint32_t cap;
    uint32_t len;
    uint32_t used; /* occupied + tombstones */
} U64Map;

void u64map_init(U64Map *m, uint32_t initial_cap);
void u64map_free(U64Map *m);
void u64map_clear(U64Map *m);
bool u64map_get(const U64Map *m, uint64_t key, uint32_t *out);
bool u64map_put(U64Map *m, uint64_t key, uint32_t val); /* returns true if newly inserted */
bool u64map_del(U64Map *m, uint64_t key);

static inline uint64_t pair_key(uint32_t a, uint32_t b) {
    return ((uint64_t)a << 32) | (uint64_t)b;
}

static inline uint64_t hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static inline uint64_t hash_u64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

/* Verbose logging & OS helpers (os.c) */
void seed_set_verbose(bool on);
bool seed_verbose(void);
void seed_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

uint64_t os_clock_us(void);
uint64_t os_elapsed_ms(void);
uint64_t os_elapsed_us(void);
uint64_t os_unix_time(void);
uint64_t os_unix_time_ms(void);
uint64_t os_host_target(void);
uint64_t os_baseline_cpu_features(void);
uint64_t os_cpu_count(void);
bool os_exe_path(char *buf, size_t cap);
bool os_realpath(const char *path, char *out, size_t cap);
bool os_file_exists(const char *path);
bool os_is_dir(const char *path);
bool os_read_file(Arena *a, const char *path, Str *out, char *err, size_t err_cap);
bool os_valid_utf8(const uint8_t *data, size_t len, size_t *err_start, size_t *err_end);
bool os_random(uint8_t *buf, size_t len);
void os_sigint_trap(void);
bool os_sigint_received(void);
void os_sigint_reset(void);
bool os_temp_dir(const char *path);
bool os_replace_file(const char *path, const uint8_t *data, size_t len);
int os_spawn_start(char *const argv[]);
int os_wait(int pid);
void os_exec(char *const argv[]);
bool os_remove_dir_all(const char *path);

#endif /* SEED_H */
