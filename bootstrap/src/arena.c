#include "seed.h"
#include <stdarg.h>

#if defined(SEED_ASAN_POISON) && defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#endif
#elif defined(SEED_ASAN_POISON) && defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define POISON(p, n) ASAN_POISON_MEMORY_REGION((p), (n))
#define UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))
#endif

#ifndef POISON
#define POISON(p, n) ((void)(p), (void)(n))
#define UNPOISON(p, n) ((void)(p), (void)(n))
#endif

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "seed: out of memory allocating %zu bytes\n", n);
        exit(2);
    }
    return p;
}

void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n ? n : 1, sz ? sz : 1);
    if (!p) {
        fprintf(stderr, "seed: out of memory allocating %zu bytes\n", n * sz);
        exit(2);
    }
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *r = realloc(p, n ? n : 1);
    if (!r) {
        fprintf(stderr, "seed: out of memory reallocating %zu bytes\n", n);
        exit(2);
    }
    return r;
}

void diag_set(Diag *d, const char *code, Span span, const char *fmt, ...) {
    if (!d) return;
    d->active = true;
    d->is_trap = false;
    d->code = code;
    d->span = span;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->msg, sizeof(d->msg), fmt, ap);
    va_end(ap);
}

void diag_set_trap(Diag *d, const char *code, Span span, const char *fmt, ...) {
    if (!d) return;
    d->active = true;
    d->is_trap = true;
    d->code = code;
    d->span = span;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d->msg, sizeof(d->msg), fmt, ap);
    va_end(ap);
}

void arena_init(Arena *a, size_t default_cap) {
    a->cur = NULL;
    a->free_list = NULL;
    a->default_cap = default_cap ? default_cap : 65536;
    a->total_allocated = 0;
}

void arena_free(Arena *a) {
    ArenaChunk *c = a->cur;
    while (c) {
        ArenaChunk *prev = c->prev;
        UNPOISON(c->data, c->cap);
        free(c);
        c = prev;
    }
    c = a->free_list;
    while (c) {
        ArenaChunk *prev = c->prev;
        UNPOISON(c->data, c->cap);
        free(c);
        c = prev;
    }
    a->cur = NULL;
    a->free_list = NULL;
    a->total_allocated = 0;
}

void *arena_alloc_raw(Arena *a, size_t size, size_t align) {
    if (align < 1) align = 1;
    if (size == 0) size = 1;
    ArenaChunk *c = a->cur;
    if (c) {
        size_t off = align_up_sz(c->used, align);
        if (off + size <= c->cap) {
            c->used = off + size;
            void *p = c->data + off;
            UNPOISON(p, size);
            return p;
        }
    }
    bool oversized = size + align > a->default_cap;
    ArenaChunk *nc = NULL;
    if (!oversized && a->free_list) {
        nc = a->free_list;
        a->free_list = nc->prev;
        nc->used = 0;
    } else {
        size_t cap = oversized ? align_up_sz(size + align, 16) : a->default_cap;
        nc = (ArenaChunk *)xmalloc(sizeof(ArenaChunk) + cap);
        nc->cap = cap;
        nc->used = 0;
        nc->oversized = oversized;
        a->total_allocated += cap;
        POISON(nc->data, cap);
    }
    nc->prev = a->cur;
    a->cur = nc;
    size_t off = align_up_sz(0, align);
    nc->used = off + size;
    void *p = nc->data + off;
    UNPOISON(p, size);
    return p;
}

void *arena_alloc(Arena *a, size_t size, size_t align) {
    void *p = arena_alloc_raw(a, size, align);
    if (size) memset(p, 0, size);
    return p;
}

char *arena_strdup(Arena *a, const char *s, size_t len) {
    char *p = (char *)arena_alloc_raw(a, len + 1, 1);
    if (len) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

ArenaMark arena_mark(const Arena *a) {
    ArenaMark m;
    m.chunk = a->cur;
    m.used = a->cur ? a->cur->used : 0;
    return m;
}

void arena_restore(Arena *a, ArenaMark mark) {
    while (a->cur && a->cur != mark.chunk) {
        ArenaChunk *c = a->cur;
        a->cur = c->prev;
        if (c->oversized) {
            UNPOISON(c->data, c->cap);
            a->total_allocated -= c->cap;
            free(c);
        } else {
            POISON(c->data, c->cap);
            c->used = 0;
            c->prev = a->free_list;
            a->free_list = c;
        }
    }
    if (a->cur) {
        if (a->cur->used > mark.used) {
            POISON(a->cur->data + mark.used, a->cur->used - mark.used);
        }
        a->cur->used = mark.used;
    }
}

/* Buf implementation */
void buf_init(Buf *b, size_t initial_cap) {
    b->len = 0;
    b->cap = initial_cap;
    b->data = initial_cap ? (uint8_t *)xmalloc(initial_cap) : NULL;
}

void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void buf_clear(Buf *b) {
    b->len = 0;
}

void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra) nc *= 2;
    b->data = (uint8_t *)xrealloc(b->data, nc);
    b->cap = nc;
}

void buf_push_bytes(Buf *b, const void *src, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

void buf_push_cstr(Buf *b, const char *s) {
    buf_push_bytes(b, s, strlen(s));
}

void buf_push_u64(Buf *b, uint64_t v) {
    char tmp[32];
    char *p = tmp + sizeof(tmp);
    do {
        *--p = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    buf_push_bytes(b, p, (size_t)((tmp + sizeof(tmp)) - p));
}

void buf_push_hex64(Buf *b, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[20];
    char *p = tmp + sizeof(tmp);
    do {
        *--p = hex[v & 0xf];
        v >>= 4;
    } while (v);
    *--p = 'x';
    *--p = '0';
    buf_push_bytes(b, p, (size_t)((tmp + sizeof(tmp)) - p));
}

void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        buf_reserve(b, (size_t)n + 1);
        vsnprintf((char *)(b->data + b->len), (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}
