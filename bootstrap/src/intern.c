#include "seed.h"

void intern_init(Intern *in, Arena *arena) {
    in->arena = arena;
    in->cap = 1024;
    in->count = 1; /* Sym 0 is SYM_NONE */
    in->entries = (Str *)xcalloc(in->cap, sizeof(Str));
    in->slot_cap = 2048;
    in->slots = (uint32_t *)xcalloc(in->slot_cap, sizeof(uint32_t));
}

void intern_free(Intern *in) {
    free(in->entries);
    free(in->slots);
    in->entries = NULL;
    in->slots = NULL;
    in->count = 0;
    in->cap = 0;
    in->slot_cap = 0;
}

static void intern_grow(Intern *in) {
    uint32_t ncap = in->slot_cap * 2;
    uint32_t *nslots = (uint32_t *)xcalloc(ncap, sizeof(uint32_t));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < in->slot_cap; i++) {
        Sym s = in->slots[i];
        if (!s) continue;
        Str st = in->entries[s];
        uint32_t idx = (uint32_t)hash_bytes(st.ptr, st.len) & mask;
        while (nslots[idx]) idx = (idx + 1) & mask;
        nslots[idx] = s;
    }
    free(in->slots);
    in->slots = nslots;
    in->slot_cap = ncap;
}

Sym intern_str(Intern *in, const char *ptr, uint32_t len) {
    if ((in->count + 1) * 10 >= in->slot_cap * 7) {
        intern_grow(in);
    }
    uint32_t mask = in->slot_cap - 1;
    uint32_t idx = (uint32_t)hash_bytes(ptr, len) & mask;
    while (in->slots[idx]) {
        Sym s = in->slots[idx];
        Str cur = in->entries[s];
        if (cur.len == len && (len == 0 || memcmp(cur.ptr, ptr, len) == 0)) {
            return s;
        }
        idx = (idx + 1) & mask;
    }
    if (in->count >= in->cap) {
        in->cap *= 2;
        in->entries = (Str *)xrealloc(in->entries, (size_t)in->cap * sizeof(Str));
    }
    Sym id = in->count++;
    char *copy = arena_strdup(in->arena, ptr, len);
    in->entries[id].ptr = copy;
    in->entries[id].len = len;
    in->slots[idx] = id;
    return id;
}

Sym intern_cstr(Intern *in, const char *s) {
    return intern_str(in, s, (uint32_t)strlen(s));
}

/* Open-addressed U64Map */
void u64map_init(U64Map *m, uint32_t initial_cap) {
    uint32_t cap = 16;
    while (cap < initial_cap) cap *= 2;
    m->cap = cap;
    m->len = 0;
    m->used = 0;
    m->slots = (U64Slot *)xcalloc(cap, sizeof(U64Slot));
}

void u64map_free(U64Map *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap = 0;
    m->len = 0;
    m->used = 0;
}

void u64map_clear(U64Map *m) {
    if (m->slots && m->used) {
        memset(m->slots, 0, (size_t)m->cap * sizeof(U64Slot));
    }
    m->len = 0;
    m->used = 0;
}

static void u64map_rehash(U64Map *m, uint32_t ncap) {
    U64Slot *ns = (U64Slot *)xcalloc(ncap, sizeof(U64Slot));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state == 1) {
            uint32_t idx = (uint32_t)hash_u64(m->slots[i].key) & mask;
            while (ns[idx].state == 1) idx = (idx + 1) & mask;
            ns[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = ncap;
    m->used = m->len;
}

bool u64map_get(const U64Map *m, uint64_t key, uint32_t *out) {
    if (!m->len) return false;
    uint32_t mask = m->cap - 1;
    uint32_t idx = (uint32_t)hash_u64(key) & mask;
    for (;;) {
        uint32_t st = m->slots[idx].state;
        if (st == 0) return false;
        if (st == 1 && m->slots[idx].key == key) {
            if (out) *out = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}

bool u64map_put(U64Map *m, uint64_t key, uint32_t val) {
    if (!m->slots) u64map_init(m, 16);
    if ((m->used + 1) * 10 >= m->cap * 7) {
        uint32_t ncap = (m->len * 2 >= m->cap) ? m->cap * 2 : m->cap;
        u64map_rehash(m, ncap);
    }
    uint32_t mask = m->cap - 1;
    uint32_t idx = (uint32_t)hash_u64(key) & mask;
    uint32_t first_tomb = UINT32_MAX;
    for (;;) {
        uint32_t st = m->slots[idx].state;
        if (st == 0) {
            uint32_t dst = first_tomb != UINT32_MAX ? first_tomb : idx;
            if (dst == idx) m->used++;
            m->slots[dst].key = key;
            m->slots[dst].val = val;
            m->slots[dst].state = 1;
            m->len++;
            return true;
        }
        if (st == 1 && m->slots[idx].key == key) {
            m->slots[idx].val = val;
            return false;
        }
        if (st == 2 && first_tomb == UINT32_MAX) {
            first_tomb = idx;
        }
        idx = (idx + 1) & mask;
    }
}

bool u64map_del(U64Map *m, uint64_t key) {
    if (!m->len) return false;
    uint32_t mask = m->cap - 1;
    uint32_t idx = (uint32_t)hash_u64(key) & mask;
    for (;;) {
        uint32_t st = m->slots[idx].state;
        if (st == 0) return false;
        if (st == 1 && m->slots[idx].key == key) {
            m->slots[idx].state = 2;
            m->len--;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}
