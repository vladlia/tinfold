// Cross-language CPU benchmark suite — C implementation.
// Usage: bench_c <bench_name> <fixtures_dir>
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
#include <curl/curl.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <yyjson.h>
#include <zlib.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static const uint64_t FNV_OFFSET = 0xcbf29ce484222325ULL;
static const uint64_t FNV_PRIME = 0x100000001b3ULL;

static inline uint64_t fnv_byte(uint64_t h, uint8_t b) {
    return (h ^ (uint64_t)b) * FNV_PRIME;
}

static uint64_t fnv_bytes(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (uint64_t)data[i]) * FNV_PRIME;
    }
    return h;
}

static uint64_t fnv_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        h = fnv_byte(h, (uint8_t)((v >> (i * 8)) & 0xff));
    }
    return h;
}

static inline uint64_t xorshift64(uint64_t x) {
    x ^= x << 13;
    x ^= x >> 7;
    return x ^ (x << 17);
}

static inline uint64_t f64_bits(double f) {
    uint64_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static void die(const char *msg) {
    fprintf(stderr, "error: %s\n", msg);
    exit(1);
}

static uint8_t *read_fixture(const char *dir, const char *name, size_t *out_len) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) die("failed to open fixture");
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) die("ftell failed");
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) die("oom");
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) die("fread failed");
    buf[sz] = 0;
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void print_result_u64(const char *name, uint64_t elapsed_ns, uint64_t iters,
                             uint64_t work_units, const char *unit, uint64_t cs) {
    printf("RESULT bench=%s elapsed_ns=%llu iters=%llu work_units=%llu unit=%s checksum=%llu\n",
           name, (unsigned long long)elapsed_ns, (unsigned long long)iters,
           (unsigned long long)work_units, unit, (unsigned long long)cs);
}

static void print_result_hex(const char *name, uint64_t elapsed_ns, uint64_t iters,
                             uint64_t work_units, const char *unit, const uint8_t *bytes, size_t n) {
    printf("RESULT bench=%s elapsed_ns=%llu iters=%llu work_units=%llu unit=%s checksum=",
           name, (unsigned long long)elapsed_ns, (unsigned long long)iters,
           (unsigned long long)work_units, unit);
    for (size_t i = 0; i < n; i++) printf("%02x", bytes[i]);
    printf("\n");
}

// --- 1.1 JSON (yyjson) ---

static uint64_t hash_api_yyjson(yyjson_val *root) {
    uint64_t h = FNV_OFFSET;
    yyjson_val *ver = yyjson_obj_get(root, "version");
    if (ver) h = fnv_u64(h, (uint64_t)yyjson_get_sint(ver));
    yyjson_val *items = yyjson_obj_get(root, "items");
    if (items) {
        size_t n = yyjson_arr_size(items);
        h = fnv_u64(h, (uint64_t)n);
        size_t idx, max;
        yyjson_val *item;
        yyjson_arr_foreach(items, idx, max, item) {
            yyjson_val *idv = yyjson_obj_get(item, "id");
            if (idv) h = fnv_u64(h, (uint64_t)yyjson_get_sint(idv));
            yyjson_val *nv = yyjson_obj_get(item, "name");
            if (nv) h = fnv_bytes(h, (const uint8_t *)yyjson_get_str(nv), yyjson_get_len(nv));
            yyjson_val *av = yyjson_obj_get(item, "active");
            if (av) h = fnv_byte(h, yyjson_get_bool(av) ? 1 : 0);
            yyjson_val *sv = yyjson_obj_get(item, "score");
            if (sv) h = fnv_u64(h, f64_bits(yyjson_get_num(sv)));
            yyjson_val *tv = yyjson_obj_get(item, "tags");
            if (tv) {
                size_t tidx, tmax;
                yyjson_val *tag;
                yyjson_arr_foreach(tv, tidx, tmax, tag) {
                    h = fnv_bytes(h, (const uint8_t *)yyjson_get_str(tag), yyjson_get_len(tag));
                }
            }
        }
    }
    return h;
}

static void bench_json_dom(const char *dir) {
    size_t len = 0;
    uint8_t *raw = read_fixture(dir, "api.json", &len);
    size_t warmup = 5, iters = 60;
    uint64_t last_h = 0;
    for (size_t w = 0; w < warmup; w++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        last_h = hash_api_yyjson(yyjson_doc_get_root(doc));
        yyjson_doc_free(doc);
    }
    uint64_t acc = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        last_h = hash_api_yyjson(yyjson_doc_get_root(doc));
        acc ^= last_h;
        yyjson_doc_free(doc);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("json_dom", dt, iters, len, "bytes", last_h ^ acc);
    free(raw);
}

typedef struct {
    int64_t id;
    const char *name;
    size_t name_len;
    bool active;
    double score;
    const char *tags[8];
    size_t tag_lens[8];
    size_t tag_count;
} ApiItem;

static uint64_t json_typed_once(const uint8_t *raw, size_t len, bool verify_roundtrip) {
    yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
    if (!doc) die("yyjson_read failed");
    yyjson_val *root = yyjson_doc_get_root(doc);
    int64_t version = yyjson_get_sint(yyjson_obj_get(root, "version"));
    yyjson_val *jitems = yyjson_obj_get(root, "items");
    size_t n = yyjson_arr_size(jitems);
    ApiItem *items = (ApiItem *)malloc(n * sizeof(ApiItem));
    if (!items) die("oom");
    size_t idx, max;
    yyjson_val *it;
    yyjson_arr_foreach(jitems, idx, max, it) {
        items[idx].id = yyjson_get_sint(yyjson_obj_get(it, "id"));
        yyjson_val *nv = yyjson_obj_get(it, "name");
        items[idx].name = yyjson_get_str(nv);
        items[idx].name_len = yyjson_get_len(nv);
        items[idx].active = yyjson_get_bool(yyjson_obj_get(it, "active"));
        items[idx].score = yyjson_get_num(yyjson_obj_get(it, "score"));
        yyjson_val *tv = yyjson_obj_get(it, "tags");
        size_t tc = 0, tidx, tmax;
        yyjson_val *tag;
        yyjson_arr_foreach(tv, tidx, tmax, tag) {
            if (tc < 8) {
                items[idx].tags[tc] = yyjson_get_str(tag);
                items[idx].tag_lens[tc] = yyjson_get_len(tag);
                tc++;
            }
        }
        items[idx].tag_count = tc;
    }
    uint64_t h = FNV_OFFSET;
    h = fnv_u64(h, (uint64_t)version);
    h = fnv_u64(h, (uint64_t)n);
    for (size_t k = 0; k < n; k++) {
        h = fnv_u64(h, (uint64_t)items[k].id);
        h = fnv_bytes(h, (const uint8_t *)items[k].name, items[k].name_len);
        h = fnv_byte(h, items[k].active ? 1 : 0);
        h = fnv_u64(h, f64_bits(items[k].score));
        for (size_t j = 0; j < items[k].tag_count; j++) {
            h = fnv_bytes(h, (const uint8_t *)items[k].tags[j], items[k].tag_lens[j]);
        }
    }
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);
    yyjson_mut_obj_add_sint(mdoc, mroot, "version", version);
    yyjson_mut_obj_add_sint(mdoc, mroot, "count", (int64_t)n);
    yyjson_mut_val *marr = yyjson_mut_arr(mdoc);
    yyjson_mut_obj_add_val(mdoc, mroot, "items", marr);
    for (size_t k = 0; k < n; k++) {
        yyjson_mut_val *mo = yyjson_mut_obj(mdoc);
        yyjson_mut_obj_add_sint(mdoc, mo, "id", items[k].id);
        yyjson_mut_obj_add_strn(mdoc, mo, "name", items[k].name, items[k].name_len);
        yyjson_mut_obj_add_bool(mdoc, mo, "active", items[k].active);
        yyjson_mut_obj_add_real(mdoc, mo, "score", items[k].score);
        yyjson_mut_val *mt = yyjson_mut_arr(mdoc);
        for (size_t j = 0; j < items[k].tag_count; j++) {
            yyjson_mut_arr_add_strn(mdoc, mt, items[k].tags[j], items[k].tag_lens[j]);
        }
        yyjson_mut_obj_add_val(mdoc, mo, "tags", mt);
        yyjson_mut_arr_add_val(marr, mo);
    }
    size_t out_len = 0;
    char *out_s = yyjson_mut_write(mdoc, 0, &out_len);
    if (!out_s || out_len < 1000) die("yyjson_mut_write failed");
    if (verify_roundtrip) {
        yyjson_doc *rt = yyjson_read(out_s, out_len, 0);
        if (!rt) die("json_typed roundtrip parse failed");
        if (hash_api_yyjson(yyjson_doc_get_root(rt)) != h) die("json_typed roundtrip mismatch");
        yyjson_doc_free(rt);
    }
    free(out_s);
    yyjson_mut_doc_free(mdoc);
    free(items);
    yyjson_doc_free(doc);
    return h;
}

static void bench_json_typed(const char *dir) {
    size_t len = 0;
    uint8_t *raw = read_fixture(dir, "api.json", &len);
    size_t warmup = 5, iters = 60;
    uint64_t last_h = 0;
    for (size_t w = 0; w < warmup; w++) {
        last_h = json_typed_once(raw, len, w == 0);
    }
    uint64_t acc = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        last_h = json_typed_once(raw, len, false);
        acc ^= last_h;
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("json_typed", dt, iters, len, "bytes", last_h ^ acc);
    free(raw);
}

static void bench_json_floats(const char *dir) {
    size_t len = 0;
    uint8_t *raw = read_fixture(dir, "floats.json", &len);
    size_t warmup = 3, iters = 40;
    uint64_t last_h = 0;
    for (size_t w = 0; w < warmup; w++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        yyjson_val *root = yyjson_doc_get_root(doc);
        size_t n = yyjson_arr_size(root), idx, max;
        yyjson_val *pt;
        uint64_t h = 0;
        yyjson_arr_foreach(root, idx, max, pt) {
            h ^= f64_bits(yyjson_get_num(yyjson_obj_get(pt, "x")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "y")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "z")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "w")));
        }
        last_h = h ^ (uint64_t)n;
        yyjson_doc_free(doc);
    }
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        yyjson_val *root = yyjson_doc_get_root(doc);
        size_t n = yyjson_arr_size(root), idx, max;
        yyjson_val *pt;
        uint64_t h = 0;
        yyjson_arr_foreach(root, idx, max, pt) {
            h ^= f64_bits(yyjson_get_num(yyjson_obj_get(pt, "x")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "y")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "z")))
               ^ f64_bits(yyjson_get_num(yyjson_obj_get(pt, "w")));
        }
        last_h = h ^ (uint64_t)n;
        yyjson_doc_free(doc);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("json_floats", dt, iters, len, "bytes", last_h);
    free(raw);
}

static void bench_json_strings(const char *dir) {
    size_t len = 0;
    uint8_t *raw = read_fixture(dir, "strings.json", &len);
    size_t warmup = 3, iters = 40;
    uint64_t last_h = 0;
    for (size_t w = 0; w < warmup; w++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        yyjson_val *root = yyjson_doc_get_root(doc);
        size_t idx, max;
        yyjson_val *s;
        uint64_t h = FNV_OFFSET;
        yyjson_arr_foreach(root, idx, max, s) {
            h = fnv_bytes(h, (const uint8_t *)yyjson_get_str(s), yyjson_get_len(s));
        }
        last_h = h;
        yyjson_doc_free(doc);
    }
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        yyjson_doc *doc = yyjson_read((const char *)raw, len, 0);
        if (!doc) die("yyjson_read failed");
        yyjson_val *root = yyjson_doc_get_root(doc);
        size_t idx, max;
        yyjson_val *s;
        uint64_t h = FNV_OFFSET;
        yyjson_arr_foreach(root, idx, max, s) {
            h = fnv_bytes(h, (const uint8_t *)yyjson_get_str(s), yyjson_get_len(s));
        }
        last_h = h;
        yyjson_doc_free(doc);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("json_strings", dt, iters, len, "bytes", last_h);
    free(raw);
}

// --- 1.2 Sort (libc qsort) ---

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void fill_sort_input(uint64_t *dst, size_t n, int kind) {
    if (kind == 0) {
        uint64_t s = 0x123456789abcdef0ULL;
        for (size_t i = 0; i < n; i++) { s = xorshift64(s); dst[i] = s; }
    } else if (kind == 1) {
        for (size_t i = 0; i < n; i++) dst[i] = (uint64_t)i;
        uint64_t s = 0xfeedfacecafebeefULL;
        size_t swaps = n / 100;
        for (size_t i = 0; i < swaps; i++) {
            s = xorshift64(s); size_t a = (size_t)(s % n);
            s = xorshift64(s); size_t b = (size_t)(s % n);
            uint64_t tmp = dst[a]; dst[a] = dst[b]; dst[b] = tmp;
        }
    } else {
        uint64_t s = 0x0123456789abcdefULL;
        for (size_t i = 0; i < n; i++) { s = xorshift64(s); dst[i] = s & 15; }
    }
}

static uint64_t verify_sorted(const uint64_t *data, size_t n) {
    uint64_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && data[i] < data[i - 1]) die("sort verification failed");
        acc = ((acc << 1) | (acc >> 63)) ^ data[i];
    }
    return acc;
}

static void bench_sort(const char *name, int kind) {
    size_t n = 4000000;
    uint64_t *orig = (uint64_t *)malloc(n * sizeof(uint64_t));
    uint64_t *work = (uint64_t *)malloc(n * sizeof(uint64_t));
    if (!orig || !work) die("oom");
    fill_sort_input(orig, n, kind);
    memcpy(work, orig, n * sizeof(uint64_t));
    qsort(work, n, sizeof(uint64_t), cmp_u64);
    (void)verify_sorted(work, n);

    size_t iters = 3;
    uint64_t total_ns = 0, cs = 0;
    for (size_t i = 0; i < iters; i++) {
        memcpy(work, orig, n * sizeof(uint64_t));
        uint64_t t0 = now_ns();
        qsort(work, n, sizeof(uint64_t), cmp_u64);
        total_ns += now_ns() - t0;
        cs = verify_sorted(work, n);
    }
    print_result_u64(name, total_ns, iters, n, "items", cs);
    free(orig);
    free(work);
}

// --- 1.3 HashMap (idiomatic C open-addressing) ---

typedef struct { uint64_t key; uint64_t val; uint8_t used; } U64Slot;
typedef struct { U64Slot *slots; size_t cap; size_t len; } U64Map;

static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void u64map_grow(U64Map *m, size_t new_cap) {
    U64Slot *ns = (U64Slot *)calloc(new_cap, sizeof(U64Slot));
    if (!ns) die("oom");
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].used) {
            size_t idx = (size_t)mix64(m->slots[i].key) & mask;
            while (ns[idx].used) idx = (idx + 1) & mask;
            ns[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = new_cap;
}

static void u64map_insert(U64Map *m, uint64_t key, uint64_t val) {
    if (m->len * 10 >= m->cap * 7) u64map_grow(m, m->cap ? m->cap * 2 : 16);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)mix64(key) & mask;
    while (m->slots[idx].used) {
        if (m->slots[idx].key == key) { m->slots[idx].val = val; return; }
        idx = (idx + 1) & mask;
    }
    m->slots[idx].key = key;
    m->slots[idx].val = val;
    m->slots[idx].used = 1;
    m->len++;
}

static bool u64map_get(const U64Map *m, uint64_t key, uint64_t *out) {
    if (!m->cap) return false;
    size_t mask = m->cap - 1;
    size_t idx = (size_t)mix64(key) & mask;
    while (m->slots[idx].used) {
        if (m->slots[idx].key == key) { *out = m->slots[idx].val; return true; }
        idx = (idx + 1) & mask;
    }
    return false;
}

static uint64_t map_u64_once(size_t n) {
    U64Map m = {0};
    uint64_t s = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < n; i++) {
        s = xorshift64(s);
        u64map_insert(&m, s & 0x7ffffULL, (uint64_t)i);
    }
    uint64_t sum = 0;
    s = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < n; i++) {
        s = xorshift64(s);
        uint64_t v = 0;
        if (u64map_get(&m, s & 0x7ffffULL, &v)) sum += v;
    }
    uint64_t cs = sum ^ ((uint64_t)m.len * 0x9e3779b97f4a7c15ULL);
    free(m.slots);
    return cs;
}

static void bench_map_u64(void) {
    size_t n = 2000000, iters = 3;
    (void)map_u64_once(n);
    uint64_t cs = 0;
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        cs = map_u64_once(n);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("map_u64", dt, iters, n * 2, "ops", cs);
}

typedef struct { const uint8_t *key; size_t klen; uint64_t hash; uint64_t val; uint8_t used; } StrSlot;
typedef struct { StrSlot *slots; size_t cap; size_t len; } StrMap;

static void strmap_grow(StrMap *m, size_t new_cap) {
    StrSlot *ns = (StrSlot *)calloc(new_cap, sizeof(StrSlot));
    if (!ns) die("oom");
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].used) {
            size_t idx = (size_t)m->slots[i].hash & mask;
            while (ns[idx].used) idx = (idx + 1) & mask;
            ns[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = new_cap;
}

static void strmap_insert(StrMap *m, const uint8_t *k, size_t klen, uint64_t val) {
    if (m->len * 10 >= m->cap * 7) strmap_grow(m, m->cap ? m->cap * 2 : 16);
    uint64_t h = fnv_bytes(FNV_OFFSET, k, klen);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)h & mask;
    while (m->slots[idx].used) {
        if (m->slots[idx].hash == h && m->slots[idx].klen == klen && memcmp(m->slots[idx].key, k, klen) == 0) {
            m->slots[idx].val = val;
            return;
        }
        idx = (idx + 1) & mask;
    }
    m->slots[idx] = (StrSlot){ k, klen, h, val, 1 };
    m->len++;
}

static bool strmap_get(const StrMap *m, const uint8_t *k, size_t klen, uint64_t *out) {
    if (!m->cap) return false;
    uint64_t h = fnv_bytes(FNV_OFFSET, k, klen);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)h & mask;
    while (m->slots[idx].used) {
        if (m->slots[idx].hash == h && m->slots[idx].klen == klen && memcmp(m->slots[idx].key, k, klen) == 0) {
            *out = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static void bench_map_str(void) {
    size_t n = 200000, key_len = 24, iters = 5;
    uint8_t *key_buf = (uint8_t *)malloc(n * key_len);
    if (!key_buf) die("oom");
    const char *hex = "0123456789abcdef";
    uint64_t s = 0x1122334455667788ULL;
    for (size_t i = 0; i < n; i++) {
        s = xorshift64(s);
        uint8_t *p = key_buf + i * key_len;
        p[0] = 'k'; p[1] = 'e'; p[2] = 'y'; p[3] = '_';
        for (int j = 0; j < 16; j++) p[4 + j] = (uint8_t)hex[(s >> ((15 - j) * 4)) & 15];
        p[20] = '_';
        p[21] = (uint8_t)hex[(i >> 8) & 15];
        p[22] = (uint8_t)hex[(i >> 4) & 15];
        p[23] = (uint8_t)hex[i & 15];
    }
    uint64_t cs = 0;
    // warmup
    {
        StrMap m = {0};
        for (size_t i = 0; i < n; i++) strmap_insert(&m, key_buf + i * key_len, key_len, (uint64_t)i);
        uint64_t sum = 0;
        for (size_t i = 0; i < n; i++) { uint64_t v; if (strmap_get(&m, key_buf + i * key_len, key_len, &v)) sum += v; }
        cs = sum ^ ((uint64_t)m.len * 0x9e3779b97f4a7c15ULL);
        free(m.slots);
    }
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        StrMap m = {0};
        for (size_t i = 0; i < n; i++) strmap_insert(&m, key_buf + i * key_len, key_len, (uint64_t)i);
        uint64_t sum = 0;
        for (size_t i = 0; i < n; i++) { uint64_t v; if (strmap_get(&m, key_buf + i * key_len, key_len, &v)) sum += v; }
        cs = sum ^ ((uint64_t)m.len * 0x9e3779b97f4a7c15ULL);
        free(m.slots);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("map_str", dt, iters, n * 2, "ops", cs);
    free(key_buf);
}

// --- 1.4 Strings, UTF-8, Float parse, Int format ---

static uint64_t count_matches(const uint8_t *data, size_t len, const char *needle, size_t nlen) {
    size_t pos = 0;
    uint64_t count = 0, offset_sum = 0;
    while (pos < len) {
        const uint8_t *p = (const uint8_t *)memmem(data + pos, len - pos, needle, nlen);
        if (!p) break;
        size_t abs = (size_t)(p - data);
        count++;
        offset_sum += (uint64_t)abs;
        pos = abs + nlen;
    }
    return offset_sum ^ (count << 32);
}

static void bench_str_search(const char *dir) {
    size_t len = 0;
    uint8_t *data = read_fixture(dir, "text_4m.txt", &len);
    const char *needle = "TINFOLD_MARK";
    size_t nlen = 12, warmup = 2, iters = 30;
    uint64_t cs = 0;
    for (size_t w = 0; w < warmup; w++) cs = count_matches(data, len, needle, nlen);
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) cs = count_matches(data, len, needle, nlen);
    uint64_t dt = now_ns() - t0;
    print_result_u64("str_search", dt, iters, len, "bytes", cs);
    free(data);
}

// Björn Höhrmann's UTF-8 DFA validator (standard idiomatic C)
static const uint8_t UTF8D[] = {
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
  1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,
  7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7, 7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
  8,8,2,2,2,2,2,2,2,2,2,2,2,2,2,2, 2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,
  10,3,3,3,3,3,3,3,3,3,3,3,3,4,3,3, 11,6,6,6,5,8,8,8,8,8,8,8,8,8,8,8,
  0,12,24,36,60,96,84,12,12,12,48,72, 12,12,12,12,12,12,12,12,12,12,12,12,
  12, 0,12,12,12,12,12, 0,12, 0,12,12, 12,24,12,12,12,12,12,24,12,24,12,12,
  12,12,12,12,12,12,12,24,12,12,12,12, 12,24,12,12,12,12,12,12,12,24,12,12,
  12,12,12,12,12,12,12,36,12,36,12,12, 12,36,12,12,12,12,12,36,12,36,12,12,
  12,36,12,12,12,12,12,12,12,12,12,12,
};

static bool utf8_valid_dfa(const uint8_t *s, size_t len) {
    uint32_t state = 0;
    for (size_t i = 0; i < len; i++) {
        uint32_t type = UTF8D[s[i]];
        state = UTF8D[256 + state + type];
        if (state == 12) return false;
    }
    return state == 0;
}

static void bench_utf8_validate(const char *dir) {
    size_t len = 0;
    uint8_t *data = read_fixture(dir, "text_4m.txt", &len);
    size_t warmup = 2, iters = 50;
    volatile size_t zero_mask = 0;
    uint64_t valid = 0;
    for (size_t w = 0; w < warmup; w++) {
        if (utf8_valid_dfa(data, len - zero_mask)) valid++;
    }
    valid = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        if (utf8_valid_dfa(data, len - (i & zero_mask))) valid += (uint64_t)len;
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("utf8_validate", dt, iters, len, "bytes", valid);
    free(data);
}

static void bench_float_parse(const char *dir) {
    size_t len = 0;
    uint8_t *data = read_fixture(dir, "floats_200k.txt", &len);
    // Replace '\n' with '\0' so strtod works directly on each line
    size_t cap = 200005, n = 0;
    const char **ptrs = (const char **)malloc(cap * sizeof(char *));
    if (!ptrs) die("oom");
    size_t pos = 0;
    for (size_t i = 0; i < len; i++) {
        if (data[i] == '\n') {
            data[i] = '\0';
            if (i > pos) ptrs[n++] = (const char *)(data + pos);
            pos = i + 1;
        }
    }
    size_t iters = 5;
    uint64_t cs = 0;
    // warmup
    {
        uint64_t h = 0;
        for (size_t i = 0; i < n; i++) {
            char *end = NULL;
            double f = strtod(ptrs[i], &end);
            h ^= f64_bits(f);
        }
        cs = h;
    }
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        uint64_t h = 0;
        for (size_t i = 0; i < n; i++) {
            char *end = NULL;
            double f = strtod(ptrs[i], &end);
            h ^= f64_bits(f);
        }
        cs = h;
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("float_parse", dt, iters, n, "ops", cs);
    free(ptrs);
    free(data);
}

static void bench_fmt_ints(void) {
    size_t n = 500000, iters = 5;
    size_t cap = n * 22;
    char *out = (char *)malloc(cap);
    if (!out) die("oom");
    uint64_t cs = 0;
    // warmup
    {
        size_t pos = 0;
        uint64_t s = 0xabcdef0123456789ULL;
        for (size_t i = 0; i < n; i++) {
            s = xorshift64(s);
            int w = snprintf(out + pos, cap - pos, "%llu\n", (unsigned long long)s);
            pos += (size_t)w;
        }
        cs = fnv_bytes(FNV_OFFSET, (const uint8_t *)out, pos);
    }
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        size_t pos = 0;
        uint64_t s = 0xabcdef0123456789ULL;
        for (size_t i = 0; i < n; i++) {
            s = xorshift64(s);
            int w = snprintf(out + pos, cap - pos, "%llu\n", (unsigned long long)s);
            pos += (size_t)w;
        }
        cs = fnv_bytes(FNV_OFFSET, (const uint8_t *)out, pos);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("fmt_ints", dt, iters, n, "ops", cs);
    free(out);
}

// --- 1.5 Arena & Packed Bitset ---

typedef struct {
    uint64_t val;
    int32_t left;
    int32_t right;
    uint64_t pad0;
    uint64_t pad1;
} Node32;

typedef struct {
    uint8_t *base;
    size_t cap;
    size_t pos;
} BumpArena;

static void *arena_alloc(BumpArena *a, size_t size) {
    size_t aligned = (a->pos + 7) & ~(size_t)7;
    if (aligned + size > a->cap) die("arena oom");
    a->pos = aligned + size;
    return a->base + aligned;
}

static uint64_t arena_graph_once(BumpArena *a, size_t n) {
    a->pos = 0;
    Node32 *nodes = (Node32 *)arena_alloc(a, n * sizeof(Node32));
    for (size_t i = 0; i < n; i++) {
        nodes[i] = (Node32){
            .val = (uint64_t)(i * 3 + 1),
            .left = (2 * i + 1 < n) ? (int32_t)(2 * i + 1) : -1,
            .right = (2 * i + 2 < n) ? (int32_t)(2 * i + 2) : -1,
            .pad0 = (uint64_t)i,
            .pad1 = 0,
        };
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += nodes[i].val;
        if (nodes[i].left >= 0) sum += nodes[nodes[i].left].val;
        if (nodes[i].right >= 0) sum += nodes[nodes[i].right].val;
    }
    return sum;
}

static void bench_arena_graph(void) {
    size_t n = 200000, iters = 15;
    BumpArena a = { .base = (uint8_t *)malloc(n * sizeof(Node32) + 64), .cap = n * sizeof(Node32) + 64, .pos = 0 };
    if (!a.base) die("oom");
    (void)arena_graph_once(&a, n);
    uint64_t cs = 0;
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        cs = arena_graph_once(&a, n);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("arena_graph", dt, iters, n, "items", cs);
    free(a.base);
}

static uint64_t sieve_bitset(size_t n) {
    size_t words = (n + 64) / 64;
    uint64_t *bits = (uint64_t *)calloc(words, sizeof(uint64_t));
    if (!bits) die("oom");
    for (size_t p = 2; p * p <= n; p++) {
        if ((bits[p >> 6] & (1ULL << (p & 63))) == 0) {
            for (size_t m = p * p; m <= n; m += p) {
                bits[m >> 6] |= (1ULL << (m & 63));
            }
        }
    }
    uint64_t count = 0;
    for (size_t i = 2; i <= n; i++) {
        if ((bits[i >> 6] & (1ULL << (i & 63))) == 0) count++;
    }
    free(bits);
    return count;
}

static void bench_bitset_sieve(void) {
    size_t n = 50000000, iters = 3;
    (void)sieve_bitset(n);
    uint64_t cs = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) cs = sieve_bitset(n);
    uint64_t dt = now_ns() - t0;
    print_result_u64("bitset_sieve", dt, iters, n, "items", cs);
}

// --- 2.1 SHA-256 & SHA-512 (OpenSSL 3) ---

static void bench_sha256_bulk(void) {
    size_t n = 64 * 1024 * 1024, iters = 5;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) die("oom");
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((i * 31 + 17) & 0xff);
    uint8_t d[32];
    unsigned int dlen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    const EVP_MD *md = EVP_sha256();
    EVP_DigestInit_ex(ctx, md, NULL);
    EVP_DigestUpdate(ctx, buf, n);
    EVP_DigestFinal_ex(ctx, d, &dlen);

    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        EVP_DigestInit_ex(ctx, md, NULL);
        EVP_DigestUpdate(ctx, buf, n);
        EVP_DigestFinal_ex(ctx, d, &dlen);
        buf[0] ^= d[0];
    }
    uint64_t dt = now_ns() - t0;
    print_result_hex("sha256_bulk", dt, iters, n, "bytes", d, 32);
    EVP_MD_CTX_free(ctx);
    free(buf);
}

static void bench_sha256_small(void) {
    size_t n = 200000, iters = 3;
    uint8_t msg[64];
    for (int i = 0; i < 64; i++) msg[i] = (uint8_t)i;
    uint8_t last[32];
    unsigned int dlen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    const EVP_MD *md = EVP_sha256();
    // warmup
    {
        uint8_t tmp[64];
        memcpy(tmp, msg, 64);
        for (size_t i = 0; i < 1000; i++) {
            EVP_DigestInit_ex(ctx, md, NULL);
            EVP_DigestUpdate(ctx, tmp, 64);
            EVP_DigestFinal_ex(ctx, last, &dlen);
            memcpy(tmp, last, 32);
        }
    }
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        uint8_t tmp[64];
        memcpy(tmp, msg, 64);
        for (size_t i = 0; i < n; i++) {
            EVP_DigestInit_ex(ctx, md, NULL);
            EVP_DigestUpdate(ctx, tmp, 64);
            EVP_DigestFinal_ex(ctx, last, &dlen);
            memcpy(tmp, last, 32);
        }
    }
    uint64_t dt = now_ns() - t0;
    print_result_hex("sha256_small", dt, iters, n, "ops", last, 32);
    EVP_MD_CTX_free(ctx);
}

static void bench_sha512_bulk(void) {
    size_t n = 64 * 1024 * 1024, iters = 5;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) die("oom");
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((i * 31 + 17) & 0xff);
    uint8_t d[64];
    unsigned int dlen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    const EVP_MD *md = EVP_sha512();
    EVP_DigestInit_ex(ctx, md, NULL);
    EVP_DigestUpdate(ctx, buf, n);
    EVP_DigestFinal_ex(ctx, d, &dlen);

    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        EVP_DigestInit_ex(ctx, md, NULL);
        EVP_DigestUpdate(ctx, buf, n);
        EVP_DigestFinal_ex(ctx, d, &dlen);
        buf[0] ^= d[0];
    }
    uint64_t dt = now_ns() - t0;
    print_result_hex("sha512_bulk", dt, iters, n, "bytes", d, 64);
    EVP_MD_CTX_free(ctx);
    free(buf);
}

// --- 2.2 Crypto Verify (OpenSSL 3) ---

static uint32_t rd_u32(const uint8_t *buf, size_t *pos) {
    uint32_t v;
    memcpy(&v, buf + *pos, 4);
    *pos += 4;
    return v;
}

static const uint8_t *rd_blob(const uint8_t *buf, size_t *pos, size_t *out_len) {
    uint32_t len = rd_u32(buf, pos);
    const uint8_t *p = buf + *pos;
    *pos += len;
    *out_len = len;
    return p;
}

static void bench_crypto_verify(const char *dir, bool do_rsa) {
    size_t flen = 0;
    uint8_t *raw = read_fixture(dir, "crypto_vectors.bin", &flen);
    size_t pos = 0, l;
    (void)rd_blob(raw, &pos, &l); // ec_point
    size_t ec_spki_len = 0;
    const uint8_t *ec_spki = rd_blob(raw, &pos, &ec_spki_len);
    uint32_t ec_count = rd_u32(raw, &pos);
    if (ec_count > 16) die("too many ec vectors");
    const uint8_t *ec_msgs[16], *ec_ders[16];
    size_t ec_mlens[16], ec_dlens[16];
    for (uint32_t i = 0; i < ec_count; i++) {
        ec_msgs[i] = rd_blob(raw, &pos, &ec_mlens[i]);
        ec_ders[i] = rd_blob(raw, &pos, &ec_dlens[i]);
        (void)rd_blob(raw, &pos, &l); // raw64
    }
    (void)rd_blob(raw, &pos, &l); // rsa_n
    (void)rd_blob(raw, &pos, &l); // rsa_e
    size_t rsa_spki_len = 0;
    const uint8_t *rsa_spki = rd_blob(raw, &pos, &rsa_spki_len);
    uint32_t rsa_count = rd_u32(raw, &pos);
    if (rsa_count > 16) die("too many rsa vectors");
    const uint8_t *rsa_msgs[16], *rsa_sigs[16];
    size_t rsa_mlens[16], rsa_slens[16];
    for (uint32_t i = 0; i < rsa_count; i++) {
        rsa_msgs[i] = rd_blob(raw, &pos, &rsa_mlens[i]);
        rsa_sigs[i] = rd_blob(raw, &pos, &rsa_slens[i]);
    }

    const uint8_t *spki = do_rsa ? rsa_spki : ec_spki;
    size_t spki_len = do_rsa ? rsa_spki_len : ec_spki_len;
    const uint8_t *p = spki;
    EVP_PKEY *pkey = d2i_PUBKEY(NULL, &p, (long)spki_len);
    if (!pkey) die("d2i_PUBKEY failed");
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    const EVP_MD *md = EVP_sha256();

    const uint8_t **msgs = do_rsa ? rsa_msgs : ec_msgs;
    const size_t *mlens = do_rsa ? rsa_mlens : ec_mlens;
    const uint8_t **sigs = do_rsa ? rsa_sigs : ec_ders;
    const size_t *slens = do_rsa ? rsa_slens : ec_dlens;
    uint32_t count = do_rsa ? rsa_count : ec_count;

    // Negative check
    uint8_t bad[512];
    memcpy(bad, sigs[0], slens[0]);
    bad[slens[0] - 1] ^= 1;
    EVP_DigestVerifyInit(ctx, NULL, md, NULL, pkey);
    if (EVP_DigestVerify(ctx, bad, slens[0], msgs[0], mlens[0]) == 1) {
        die("negative verify passed");
    }

    for (size_t i = 0; i < 50; i++) {
        uint32_t idx = (uint32_t)(i % count);
        EVP_DigestVerifyInit(ctx, NULL, md, NULL, pkey);
        if (EVP_DigestVerify(ctx, sigs[idx], slens[idx], msgs[idx], mlens[idx]) != 1) {
            die("warmup verify failed");
        }
    }

    size_t iters = do_rsa ? 2000 : 1000;
    uint64_t ok = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        uint32_t idx = (uint32_t)(i % count);
        EVP_DigestVerifyInit(ctx, NULL, md, NULL, pkey);
        if (EVP_DigestVerify(ctx, sigs[idx], slens[idx], msgs[idx], mlens[idx]) == 1) {
            ok++;
        }
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64(do_rsa ? "rsa2048" : "ecdsa_p256", dt, 1, iters, "ops", ok);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pkey);
    free(raw);
}

// --- 3.1 URL Parse (libcurl) ---

static void bench_url_parse(const char *dir) {
    size_t len = 0;
    uint8_t *data = read_fixture(dir, "urls_500k.txt", &len);
    size_t cap = 500005, n = 0;
    const char **ptrs = (const char **)malloc(cap * sizeof(char *));
    if (!ptrs) die("oom");
    size_t pos = 0;
    for (size_t i = 0; i < len; i++) {
        if (data[i] == '\n') {
            data[i] = '\0';
            if (i > pos) ptrs[n++] = (const char *)(data + pos);
            pos = i + 1;
        }
    }
    CURLU *u = curl_url();
    if (!u) die("curl_url failed");
    size_t iters = 5;
    uint64_t cs = 0;
    // warmup
    {
        uint64_t h = FNV_OFFSET;
        for (size_t i = 0; i < n; i++) {
            if (curl_url_set(u, CURLUPART_URL, ptrs[i], 0) != CURLUE_OK) die("curl_url_set failed");
            char *scheme = NULL, *host = NULL, *port = NULL, *path = NULL;
            curl_url_get(u, CURLUPART_SCHEME, &scheme, 0);
            curl_url_get(u, CURLUPART_HOST, &host, 0);
            curl_url_get(u, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT);
            curl_url_get(u, CURLUPART_PATH, &path, 0);
            uint8_t sid = (scheme && strcmp(scheme, "https") == 0) ? 2 : 1;
            uint64_t pnum = port ? (uint64_t)strtoull(port, NULL, 10) : (sid == 2 ? 443 : 80);
            h = fnv_byte(h, sid);
            h = fnv_u64(h, pnum);
            if (host) h = fnv_bytes(h, (const uint8_t *)host, strlen(host));
            if (path) h = fnv_bytes(h, (const uint8_t *)path, strlen(path));
            curl_free(scheme); curl_free(host); curl_free(port); curl_free(path);
        }
        cs = h;
    }
    uint64_t t0 = now_ns();
    for (size_t it = 0; it < iters; it++) {
        uint64_t h = FNV_OFFSET;
        for (size_t i = 0; i < n; i++) {
            if (curl_url_set(u, CURLUPART_URL, ptrs[i], 0) != CURLUE_OK) die("curl_url_set failed");
            char *scheme = NULL, *host = NULL, *port = NULL, *path = NULL;
            curl_url_get(u, CURLUPART_SCHEME, &scheme, 0);
            curl_url_get(u, CURLUPART_HOST, &host, 0);
            curl_url_get(u, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT);
            curl_url_get(u, CURLUPART_PATH, &path, 0);
            uint8_t sid = (scheme && strcmp(scheme, "https") == 0) ? 2 : 1;
            uint64_t pnum = port ? (uint64_t)strtoull(port, NULL, 10) : (sid == 2 ? 443 : 80);
            h = fnv_byte(h, sid);
            h = fnv_u64(h, pnum);
            if (host) h = fnv_bytes(h, (const uint8_t *)host, strlen(host));
            if (path) h = fnv_bytes(h, (const uint8_t *)path, strlen(path));
            curl_free(scheme); curl_free(host); curl_free(port); curl_free(path);
        }
        cs = h;
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("url_parse", dt, iters, n, "ops", cs);
    curl_url_cleanup(u);
    free(ptrs);
    free(data);
}

static void bench_crc32_bulk(void) {
    size_t n = 64 * 1024 * 1024;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) die("oom");
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((i * 31 + 17) & 0xff);
    volatile uint32_t w = (uint32_t)crc32(0L, buf, (uInt)n);
    (void)w;
    size_t iters = 16;
    uint32_t sum = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        sum = (uint32_t)crc32(0L, buf, (uInt)n);
        buf[0] ^= (uint8_t)(sum & 0xff);
    }
    uint64_t dt = now_ns() - t0;
    print_result_u64("crc32_bulk", dt, iters, n, "bytes", (uint64_t)sum);
    free(buf);
}

static size_t gzip_decompress_once(const uint8_t *src, size_t src_len, uint8_t **dst, size_t *dst_cap) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) die("inflateInit2 failed");
    zs.next_in = (Bytef *)src;
    zs.avail_in = (uInt)src_len;
    size_t out_len = 0;
    for (;;) {
        if (out_len == *dst_cap) {
            size_t new_cap = (*dst_cap == 0) ? (5 * 1024 * 1024) : (*dst_cap * 2);
            uint8_t *nb = (uint8_t *)realloc(*dst, new_cap);
            if (!nb) die("oom");
            *dst = nb;
            *dst_cap = new_cap;
        }
        zs.next_out = *dst + out_len;
        zs.avail_out = (uInt)(*dst_cap - out_len);
        int rc = inflate(&zs, Z_NO_FLUSH);
        out_len = (size_t)zs.total_out;
        if (rc == Z_STREAM_END) break;
        if (rc != Z_OK) die("inflate failed");
    }
    inflateEnd(&zs);
    return out_len;
}

static void bench_gzip_decompress(const char *dir) {
    size_t len = 0;
    uint8_t *data = read_fixture(dir, "text_4m.txt.gz", &len);
    uint8_t *out = NULL;
    size_t out_cap = 0;
    size_t out_len = gzip_decompress_once(data, len, &out, &out_cap);
    size_t iters = 21;
    uint64_t acc = 0;
    uint64_t t0 = now_ns();
    for (size_t i = 0; i < iters; i++) {
        out_len = gzip_decompress_once(data, len, &out, &out_cap);
        acc += (uint64_t)out_len + (uint64_t)out[0] + (uint64_t)out[out_len - 1];
    }
    uint64_t dt = now_ns() - t0;
    uint64_t cs = fnv_bytes(FNV_OFFSET, out, out_len) ^ acc;
    print_result_u64("gzip_decompress", dt, iters, out_len, "bytes", cs);
    free(out);
    free(data);
}

int main(int argc, char **argv) {
    if (argc < 3) die("usage: bench_c <bench_name> <fixtures_dir>");
    const char *name = argv[1];
    const char *dir = argv[2];
    if (strcmp(name, "json_dom") == 0) bench_json_dom(dir);
    else if (strcmp(name, "json_typed") == 0) bench_json_typed(dir);
    else if (strcmp(name, "json_floats") == 0) bench_json_floats(dir);
    else if (strcmp(name, "json_strings") == 0) bench_json_strings(dir);
    else if (strcmp(name, "sort_random") == 0) bench_sort("sort_random", 0);
    else if (strcmp(name, "sort_nearly") == 0) bench_sort("sort_nearly", 1);
    else if (strcmp(name, "sort_few") == 0) bench_sort("sort_few", 2);
    else if (strcmp(name, "map_u64") == 0) bench_map_u64();
    else if (strcmp(name, "map_str") == 0) bench_map_str();
    else if (strcmp(name, "str_search") == 0) bench_str_search(dir);
    else if (strcmp(name, "utf8_validate") == 0) bench_utf8_validate(dir);
    else if (strcmp(name, "float_parse") == 0) bench_float_parse(dir);
    else if (strcmp(name, "fmt_ints") == 0) bench_fmt_ints();
    else if (strcmp(name, "arena_graph") == 0) bench_arena_graph();
    else if (strcmp(name, "bitset_sieve") == 0) bench_bitset_sieve();
    else if (strcmp(name, "gzip_decompress") == 0) bench_gzip_decompress(dir);
    else if (strcmp(name, "crc32_bulk") == 0) bench_crc32_bulk();
    else if (strcmp(name, "sha256_bulk") == 0) bench_sha256_bulk();
    else if (strcmp(name, "sha256_small") == 0) bench_sha256_small();
    else if (strcmp(name, "sha512_bulk") == 0) bench_sha512_bulk();
    else if (strcmp(name, "ecdsa_p256") == 0) bench_crypto_verify(dir, false);
    else if (strcmp(name, "rsa2048") == 0) bench_crypto_verify(dir, true);
    else if (strcmp(name, "url_parse") == 0) bench_url_parse(dir);
    else die("unknown benchmark");
    return 0;
}
