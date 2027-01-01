// Tinfold native runtime (docs/COMPILER.md §8), linked with the LLVM IR
// the compiler emits. Heap blocks and arena chunks share the allocation-ID
// counter and memory hooks.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <unwind.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#endif

extern char **environ;

typedef uint64_t u64;
typedef uint8_t u8;
// A plain function value called by the runtime (memory hook, panic reporter):
// (tls, depth, env, event, arena). Plain functions ignore env, which is NULL.
typedef void (*tf_callback)(void *tls, void *env, void *event, void *arena);

#ifndef TF_MEM_HOOKS
#define TF_MEM_HOOKS 0
#endif
#ifndef TF_MEM_PROFILE
#define TF_MEM_PROFILE 0
#endif
#ifndef TF_CPU_PROFILE
#define TF_CPU_PROFILE 0
#endif
#define TF_MEM_EVENT_PROFILE (TF_MEM_PROFILE == 1 || TF_MEM_PROFILE == 2)
#define TF_PROFILE_ARENA_CHUNKS (TF_MEM_PROFILE == 3)
#define TF_PROFILE_TRACE (TF_MEM_PROFILE == 4)
#define TF_PROFILE_COPIES (TF_MEM_PROFILE == 5)
#define TF_HAS_MEM_OBS (TF_MEM_HOOKS || TF_MEM_EVENT_PROFILE || TF_PROFILE_TRACE)

#include "tinfold-os.h"
#include "tinfold-simd.h"

// The current thread's walkable stack; tinfold-stack.h defines it.
static int tf_stack_bounds(uintptr_t *low, uintptr_t *high);
#include "tinfold-dwarf.c"

// Global program state and arena layout.
u64 tf_argc = 0;
char **tf_argv = 0;

typedef struct TfArenaChunk {
    struct TfArenaChunk *previous;
    void *bytes;
    u64 id;
    u64 capacity;
    u64 charged;
    u64 used; // Bytes handed out, padding included. Set when a newer chunk is attached.
#if TF_PROFILE_ARENA_CHUNKS
    u64 live; // On the newest chunk: the arena's chunks now, and at most.
    u64 peak;
#endif
} TfArenaChunk;

typedef struct {
    u8 *cursor;
    u8 *end; // Exclusive fast bump bound; NULL when empty, bounded, or closing.
    TfArenaChunk *chunk;
    u64 chunk_size;
    u64 id;
    u64 limit;
    u64 used; // Logical bytes allocated; maintained only when limited != 0.
    u64 limited;
} TfArena;

_Static_assert(sizeof(TfArena) == 64, "arena frame size must match MIR");
_Static_assert(offsetof(TfArena, cursor) == 0, "arena cursor offset must match MIR");
_Static_assert(offsetof(TfArena, end) == 8, "arena end offset must match MIR");
_Static_assert(offsetof(TfArena, chunk) == 16, "arena chunk offset must match MIR");
_Static_assert(offsetof(TfArena, chunk_size) == 24, "arena size offset must match MIR");
_Static_assert(offsetof(TfArena, limit) == 40, "arena limit offset must match MIR");
_Static_assert(offsetof(TfArena, used) == 48, "arena used offset must match MIR");
_Static_assert(offsetof(TfArena, limited) == 56, "arena limited offset must match MIR");

// Runtime-private per-thread state (consolidated into one TLS block).
typedef struct {
    u64 in_unwind;
    u64 in_report;
    int main_arena_closed;
    int in_exit;
    TfArena *closing_arena;
    // OS guard-page stack overflow state (per thread).
    uintptr_t stack_low;
    uintptr_t stack_high;
    uintptr_t guard_addr;
    size_t guard_size;
    void *alt_stack;
    size_t alt_stack_size;
    volatile sig_atomic_t guard_state;
    uintptr_t fault_pc;
    uintptr_t fault_fp;
    uintptr_t fault_lr;
    int fault_has_own_fp;
    struct _Unwind_Exception exc;
#if TF_MEM_HOOKS
    u64 in_hook;
#endif
#if TF_CPU_PROFILE
    volatile sig_atomic_t ffi_sym;
#endif
#if !TF_HAS_MEM_OBS
    TfArenaChunk *arena_chunk_cache;
    u64 arena_chunk_cache_count;
    TfArenaChunk *arena_large_cache;
#endif
} TfRtPrivate;

static _Thread_local TfRtPrivate tf_rt_priv = {0};
#define tf_in_unwind (tf_rt_priv.in_unwind)
#define tf_in_report (tf_rt_priv.in_report)
#define main_arena_closed (tf_rt_priv.main_arena_closed)
#if TF_MEM_HOOKS
// Packed atomic hook config: 0 when unset, otherwise
// (address_off + 1) | (op_off << 8) | (id_off << 16) | (bytes_off << 24).
// The hook's code address is published first in tf_hook_fn; every hook takes
// the same MemEvent layout, so a racing replacement still sees valid offsets.
static _Atomic u64 tf_hook_state = 0;
static _Atomic(tf_callback) tf_hook_fn = 0;
#define tf_in_hook (tf_rt_priv.in_hook)
#endif
#if TF_CPU_PROFILE
#define tf_ffi_sym (tf_rt_priv.ffi_sym)
#endif
#if !TF_HAS_MEM_OBS
#define arena_chunk_cache (tf_rt_priv.arena_chunk_cache)
#define arena_chunk_cache_count (tf_rt_priv.arena_chunk_cache_count)
#define arena_large_cache (tf_rt_priv.arena_large_cache)
#endif
// The panic reporter's code address, or 0 when unset.
static _Atomic(tf_callback) tf_reporter_state = 0;
static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;

void tf_mem_set_hook(u64 set, tf_callback fn, u64 op_off, u64 id_off, u64 bytes_off, u64 address_off) {
#if TF_MEM_HOOKS
    if (!set) {
        atomic_store_explicit(&tf_hook_state, 0, memory_order_release);
        return;
    }
    u64 packed = (address_off + 1)
        | ((op_off & 0xffull) << 8)
        | ((id_off & 0xffull) << 16)
        | ((bytes_off & 0xffull) << 24);
    atomic_store_explicit(&tf_hook_fn, fn, memory_order_release);
    atomic_store_explicit(&tf_hook_state, packed, memory_order_release);
#else
    (void)set; (void)fn; (void)op_off; (void)id_off; (void)bytes_off; (void)address_off;
#endif
}

void tf_mem_clear_hook(void) {
#if TF_MEM_HOOKS
    atomic_store_explicit(&tf_hook_state, 0, memory_order_release);
#endif
}

void tf_panic_set_reporter(tf_callback fn) {
    atomic_store_explicit(&tf_reporter_state, fn, memory_order_release);
}

void tf_panic_clear_reporter(void) {
    atomic_store_explicit(&tf_reporter_state, 0, memory_order_release);
}

// Defined by the generated IR.
typedef struct { const u8 *ptr; u64 len; } tf_name;
static void *default_arena(void);
extern const uint32_t tf_fn_name_offs[];
extern const u8 tf_fn_name_text[];
extern const uint32_t tf_file_offs[];
extern const u8 tf_file_text[];
typedef struct {
    // Offsets 0..31: hot fields accessed by generated LLVM IR via `%tls`.
    u64 stack_limit;    //  0
    u64 panicking;      //  8
    u64 boundary;       // 16
    u64 panic_code;     // 24
    // Offsets 32..95: default thread arena (64 bytes).
    TfArena main_arena; // 32
    // Offset 96..103: explicit source site for instrumented allocator/arena calls.
    u64 alloc_site;     // 96
    // Offset 104..135: caught panic site (frame 0: file slice, line, column).
    u8 panic_site[32];  // 104
} TfTls;
_Static_assert(sizeof(TfTls) == 136, "TfTls size");
_Static_assert(offsetof(TfTls, stack_limit) == 0, "TfTls.stack_limit offset");
_Static_assert(offsetof(TfTls, panicking) == 8, "TfTls.panicking offset");
_Static_assert(offsetof(TfTls, boundary) == 16, "TfTls.boundary offset");
_Static_assert(offsetof(TfTls, panic_code) == 24, "TfTls.panic_code offset");
_Static_assert(offsetof(TfTls, main_arena) == 32, "TfTls.main_arena offset");
_Static_assert(offsetof(TfTls, alloc_site) == 96, "TfTls.alloc_site offset");
_Static_assert(offsetof(TfTls, panic_site) == 104, "TfTls.panic_site offset");
extern _Thread_local TfTls tf_tls;
#define tf_stack_limit (tf_tls.stack_limit)
#define tf_panicking (tf_tls.panicking)
#define tf_boundary (tf_tls.boundary)
#define tf_panic_code (tf_tls.panic_code)
#define tf_main_arena (tf_tls.main_arena)
#define tf_alloc_site (tf_tls.alloc_site)
extern const uint32_t tf_site_table[];
extern const u64 tf_site_stride;
extern const uint32_t tf_lines[];
extern const u8 tf_line_text[];
extern const tf_name tf_panic_codes[];
extern const tf_name tf_panic_msgs[];
extern const u64 tf_color;
extern const u64 tf_stack_code;
extern const u64 tf_trace_head;
extern const u64 tf_trace_tail;
extern const u64 tf_frames_cap;
extern u8 tf_pframes[];
extern const u8 tf_double_text[];
extern const u64 tf_double_len;

#include "tinfold-stack.h"

__attribute__((constructor)) static void tf_init_main_stack(void) {
    tf_init_text_bounds();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = tf_sigsegv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    // The profiler must not sample a half-changed guard.
    sigaddset(&sa.sa_mask, SIGALRM);
    sigaddset(&sa.sa_mask, SIGPROF);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    tf_stack_guard_install(1);
    tf_stack_limit = 0;
    tf_boundary = 0;
    tf_alloc_site = UINT64_MAX;
}

#if TF_HAS_MEM_OBS
static _Atomic u64 next_id = 1;
static inline u64 alloc_id(void) {
    return atomic_fetch_add_explicit(&next_id, 1, memory_order_relaxed);
}

// TINFOLD_FAIL_ALLOC_AFTER=<n>: the heap allocation that would get ID n fails.
static u64 fail_alloc_id;
__attribute__((constructor)) static void fail_alloc_open(void) {
    const char *value = getenv("TINFOLD_FAIL_ALLOC_AFTER");
    if (value && *value) fail_alloc_id = strtoull(value, NULL, 10);
}
#endif

static void put64(u8 *at, u64 value) { memcpy(at, &value, 8); }
static u64 get64(const u8 *at) { u64 value; memcpy(&value, at, 8); return value; }

#if TF_CPU_PROFILE
enum {
    FFI_ALLOC = 1, FFI_FREE = 2, FFI_GROW = 3,
    FFI_ARENA_COPY = 4, FFI_ARENA_BOX = 5, FFI_ARENA_CLOSE = 6,
    FFI_WRITE_ALL = 7, FFI_OPEN = 8, FFI_FILE_SIZE = 9,
    FFI_READ_FILL = 10, FFI_CLOSE = 11, FFI_SPAWN = 12,
    FFI_EXEC = 13, FFI_CLOCK_MS = 14,
    CPU_FFI_COUNT = 15
};
#define TF_FFI_ENTER(id) sig_atomic_t tf_prev_ffi = tf_ffi_sym; tf_ffi_sym = (id)
#define TF_FFI_EXIT()    tf_ffi_sym = tf_prev_ffi
#else
#define TF_FFI_ENTER(id) ((void)0)
#define TF_FFI_EXIT()    ((void)0)
#endif

static int tf_wait_fd_or_sigint(int fd, short events);
u8 tf_sigint_received(void);

// One write(2). A closed socket reports an error instead of raising SIGPIPE;
// closed pipes keep the default signal, so `app | head` still ends quietly.
static ssize_t tf_write_once(int fd, const u8 *ptr, size_t len) {
#if defined(__linux__)
    // macOS sets SO_NOSIGPIPE on the socket instead.
    ssize_t n = send(fd, ptr, len, MSG_NOSIGNAL);
    if (n >= 0 || errno != ENOTSOCK) return n;
#endif
    return write(fd, ptr, len);
}

u8 tf_write_all(u64 fd, const u8 *ptr, u64 len) {
    TF_FFI_ENTER(FFI_WRITE_ALL);
    while (len > 0) {
        if (fd > 2) {
            int w = tf_wait_fd_or_sigint((int)fd, POLLOUT);
            if (w <= 0) { TF_FFI_EXIT(); return 0; }
        }
        ssize_t n = tf_write_once((int)fd, ptr, len);
        if (n < 0 && errno == EINTR) {
            if (fd > 2 && tf_sigint_received()) { TF_FFI_EXIT(); return 0; }
            continue;
        }
        if (n <= 0) { TF_FFI_EXIT(); return 0; }
        ptr += n;
        len -= (u64)n;
    }
    TF_FFI_EXIT();
    return 1;
}

#if TF_MEM_EVENT_PROFILE || TF_PROFILE_ARENA_CHUNKS || TF_PROFILE_COPIES || TF_CPU_PROFILE
static u64 buf_put(u8 *dst, u64 len, u64 cap, const u8 *src, u64 n) {
    while (n > 0 && len < cap) {
        dst[len++] = *src++;
        n--;
    }
    return len;
}

static u64 buf_str(u8 *dst, u64 len, u64 cap, const char *s) {
    return buf_put(dst, len, cap, (const u8 *)s, strlen(s));
}

static u64 buf_pad(u8 *dst, u64 len, u64 cap, u64 count) {
    while (count > 0 && len < cap) {
        dst[len++] = ' ';
        count--;
    }
    return len;
}

static u64 buf_left(u8 *dst, u64 len, u64 cap, const char *s, u64 width) {
    u64 slen = strlen(s);
    len = buf_put(dst, len, cap, (const u8 *)s, slen);
    if (slen < width) len = buf_pad(dst, len, cap, width - slen);
    return len;
}

static u64 buf_dec_right(u8 *dst, u64 len, u64 cap, u64 value, u64 width) {
    u8 digits[24];
    u8 *end = digits + sizeof digits;
    u8 *p = end;
    do {
        *--p = (u8)('0' + value % 10);
        value /= 10;
    } while (value);
    u64 dlen = (u64)(end - p);
    if (dlen < width) len = buf_pad(dst, len, cap, width - dlen);
    return buf_put(dst, len, cap, p, dlen);
}

static u64 buf_dec(u8 *dst, u64 len, u64 cap, u64 value) {
    return buf_dec_right(dst, len, cap, value, 0);
}
#endif

#if TF_PROFILE_ARENA_CHUNKS
typedef struct ArenaChunkSample {
    u64 site;
    u64 chunks;
    u64 count;
    struct ArenaChunkSample *next;
} ArenaChunkSample;

static TfLock arena_profile_lock = TF_LOCK_INIT;
static ArenaChunkSample *arena_profile_samples;
static u64 arena_profile_dropped;
static int arena_profile_finished;

// Use file and position so specializations of the same declaration share a row.
static u64 arena_profile_site(int thread_arena) {
    if (thread_arena || tf_alloc_site == UINT64_MAX) return UINT64_MAX;
    u64 base = tf_alloc_site * tf_site_stride;
    u64 file = (tf_site_table[base] >> 6) & 0x3ffu;
    return (file << 32) | tf_site_table[base + 1];
}

static void arena_profile_record(u64 site, u64 chunks) {
    tf_lock(&arena_profile_lock);
    if (!arena_profile_finished) {
        ArenaChunkSample **at = &arena_profile_samples;
        while (*at && ((*at)->site < site || ((*at)->site == site && (*at)->chunks < chunks))) {
            at = &(*at)->next;
        }
        if (*at && (*at)->site == site && (*at)->chunks == chunks) {
            ++(*at)->count;
        } else {
            ArenaChunkSample *sample = malloc(sizeof(*sample));
            if (sample) {
                *sample = (ArenaChunkSample){site, chunks, 1, *at};
                *at = sample;
            } else {
                ++arena_profile_dropped;
            }
        }
    }
    tf_unlock(&arena_profile_lock);
}

static void arena_profile_print(const ArenaChunkSample *sample) {
    u8 row[128];
    u64 n = 0;
    if (sample->site == UINT64_MAX) {
        n = buf_str(row, n, sizeof(row), "<thread arena>");
    } else {
        u64 file = sample->site >> 32;
        uint32_t position = (uint32_t)sample->site;
        u64 start = tf_file_offs[file];
        tf_write_all(2, tf_file_text + start, tf_file_offs[file + 1] - start);
        n = buf_str(row, n, sizeof(row), ":");
        n = buf_dec(row, n, sizeof(row), position >> 12);
        n = buf_str(row, n, sizeof(row), ":");
        n = buf_dec(row, n, sizeof(row), position & 0xfffu);
    }
    n = buf_str(row, n, sizeof(row), "\t");
    n = buf_dec(row, n, sizeof(row), sample->chunks);
    n = buf_str(row, n, sizeof(row), "\t");
    n = buf_dec(row, n, sizeof(row), sample->count);
    row[n++] = '\n';
    tf_write_all(2, row, n);
}

static void arena_profile_finish(void) {
    tf_lock(&arena_profile_lock);
    if (arena_profile_finished) {
        tf_unlock(&arena_profile_lock);
        return;
    }
    arena_profile_finished = 1;
    ArenaChunkSample *sample = arena_profile_samples;
    u64 dropped = arena_profile_dropped;
    arena_profile_samples = NULL;
    tf_unlock(&arena_profile_lock);

    static const char header[] = "arena chunk profile:\nSITE\tPEAK_CHUNKS\tARENAS\n";
    tf_write_all(2, (const u8 *)header, sizeof(header) - 1);
    while (sample) {
        ArenaChunkSample *next = sample->next;
        arena_profile_print(sample);
        free(sample);
        sample = next;
    }
    if (dropped) {
        u8 line[64];
        u64 n = buf_str(line, 0, sizeof(line), "dropped samples: ");
        n = buf_dec(line, n, sizeof(line), dropped);
        line[n++] = '\n';
        tf_write_all(2, line, n);
    }
}
#endif

#if TF_PROFILE_COPIES
// Each site's number of copies over 8 bytes, and their total bytes.
typedef struct {
    _Atomic u64 count;
    _Atomic u64 bytes;
} CopyTotals;

extern const u64 tf_site_count;
static CopyTotals *copy_totals;
static _Atomic int copy_profile_printed = 0;
static _Atomic int copy_profile_enabled = 1;

__attribute__((constructor)) static void copy_profile_open(void) {
    copy_totals = calloc(tf_site_count + 1, sizeof(*copy_totals));
}

void tf_profile_copies(u64 enabled) {
    atomic_store_explicit(&copy_profile_enabled, enabled != 0, memory_order_relaxed);
}

void tf_count_copy(u64 site, u64 bytes) {
    if (!atomic_load_explicit(&copy_profile_enabled, memory_order_relaxed)) return;
    if (bytes <= 8 || !copy_totals || site >= tf_site_count) return;
    atomic_fetch_add_explicit(&copy_totals[site].count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&copy_totals[site].bytes, bytes, memory_order_relaxed);
}

// A copy that the runtime makes for the site in `tf_alloc_site`.
#define runtime_copy(bytes) tf_count_copy(tf_alloc_site, (bytes))

typedef struct {
    u64 site;
    u64 count;
    u64 bytes;
} CopyRow;

static int copy_row_order(const void *a, const void *b) {
    const CopyRow *x = a, *y = b;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? 1 : -1;
    return x->site < y->site ? -1 : x->site > y->site;
}

static void copy_row_print(CopyRow row) {
    u64 base = row.site * tf_site_stride;
    uint32_t w0 = tf_site_table[base];
    uint32_t w1 = tf_site_table[base + 1];
    u64 fun = w0 >> 16;
    u64 file = (w0 >> 6) & 0x3ffu;
    // Names have no length limit, so only the numbers go through the buffer.
    u8 line[128];
    u64 cap = sizeof line - 1;
    u64 n = buf_dec(line, 0, cap, row.bytes);
    n = buf_str(line, n, cap, "\t");
    n = buf_dec(line, n, cap, row.count);
    n = buf_str(line, n, cap, "\t");
    tf_write_all(2, line, n);
    tf_write_all(2, tf_fn_name_text + tf_fn_name_offs[fun], tf_fn_name_offs[fun + 1] - tf_fn_name_offs[fun]);
    tf_write_all(2, (const u8 *)"\t", 1);
    tf_write_all(2, tf_file_text + tf_file_offs[file], tf_file_offs[file + 1] - tf_file_offs[file]);
    n = buf_str(line, 0, cap, ":");
    n = buf_dec(line, n, cap, w1 >> 12);
    n = buf_str(line, n, cap, ":");
    n = buf_dec(line, n, cap, w1 & 0xfffu);
    line[n++] = '\n';
    tf_write_all(2, line, n);
}

static void copy_profile_finish(void) {
    if (atomic_exchange_explicit(&copy_profile_printed, 1, memory_order_acq_rel)) return;
    CopyRow *rows = copy_totals ? malloc((tf_site_count + 1) * sizeof(*rows)) : NULL;
    if (!rows) {
        static const char failed[] = "copy profile: out of memory\n";
        tf_write_all(2, (const u8 *)failed, sizeof failed - 1);
        return;
    }
    u64 used = 0, count = 0, bytes = 0;
    for (u64 i = 0; i < tf_site_count; ++i) {
        CopyRow row = {i, atomic_load_explicit(&copy_totals[i].count, memory_order_relaxed),
                       atomic_load_explicit(&copy_totals[i].bytes, memory_order_relaxed)};
        if (!row.count) continue;
        count += row.count;
        bytes += row.bytes;
        rows[used++] = row;
    }
    qsort(rows, used, sizeof(*rows), copy_row_order);
    u8 head[128];
    u64 cap = sizeof head;
    u64 n = buf_str(head, 0, cap, "copy profile: ");
    n = buf_dec(head, n, cap, bytes);
    n = buf_str(head, n, cap, " bytes in ");
    n = buf_dec(head, n, cap, count);
    n = buf_str(head, n, cap, " copies\nBYTES\tCOUNT\tFUNCTION\tSITE\n");
    tf_write_all(2, head, n);
    for (u64 i = 0; i < used; ++i) copy_row_print(rows[i]);
    free(rows);
}
#else
#define runtime_copy(bytes) ((void)0)

void tf_profile_copies(u64 enabled) { (void)enabled; }
#endif

#if TF_MEM_EVENT_PROFILE
#if TF_MEM_PROFILE == 2
static const char *mem_op_name(u8 op) {
    static const char *const names[6] = {
        "alloc", "free", "arena-create", "arena-alloc", "arena-reset", "arena-destroy"
    };
    return op < 6 ? names[op] : "unknown";
}

static _Atomic int profile_header_printed = 0;

// Allocation-free stderr logger for `--mem-profile=verbose`.
static void profile_event(u8 op, u64 id, u64 bytes) {
    if (!atomic_exchange_explicit(&profile_header_printed, 1, memory_order_acq_rel)) {
        static const char header[] =
            "OP                   ID         BYTES  SITE\n"
            "----------------------------------------------------------------\n";
        tf_write_all(2, (const u8 *)header, sizeof header - 1);
    }
    u8 line[512];
    u64 cap = sizeof line - 1;
    u64 n = 0;
    n = buf_left(line, n, cap, mem_op_name(op), 14);
    n = buf_str(line, n, cap, " ");
    n = buf_dec_right(line, n, cap, id, 8);
    n = buf_str(line, n, cap, "  ");
    n = buf_dec_right(line, n, cap, bytes, 12);
    n = buf_str(line, n, cap, "  ");
    if (tf_alloc_site != UINT64_MAX) {
        u64 site_idx = tf_alloc_site;
        u64 base = site_idx * tf_site_stride;
        uint32_t w0 = tf_site_table[base];
        uint32_t w1 = tf_site_table[base + 1];
        u64 file_idx = (w0 >> 6) & 0x3ffu;
        const u8 *fpath = tf_file_text + tf_file_offs[file_idx];
        u64 flen = tf_file_offs[file_idx + 1] - tf_file_offs[file_idx];
        n = buf_put(line, n, cap, fpath, flen);
        n = buf_str(line, n, cap, ":");
        n = buf_dec(line, n, cap, w1 >> 12);
        n = buf_str(line, n, cap, ":");
        n = buf_dec(line, n, cap, w1 & 0xfffu);
    } else {
        n = buf_str(line, n, cap, "-");
    }
    line[n++] = '\n';
    tf_write_all(2, line, n);
}
#endif

static u64 profile_start_ns = 0;
static _Atomic int profile_printed = 0;
static _Atomic u64 profile_counts[6] = {0};
static _Atomic u64 profile_bytes[6] = {0};

__attribute__((constructor)) static void profile_init(void) {
    profile_start_ns = tf_clock_ns(CLOCK_MONOTONIC);
}

static void profile_record(u8 op, u64 bytes) {
    if (op < 6) {
        atomic_fetch_add_explicit(&profile_counts[op], 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&profile_bytes[op], bytes, memory_order_relaxed);
    }
}

static u64 buf_stat(u8 *dst, u64 n, u64 cap, const char *label, u64 count, u64 bytes) {
    n = buf_left(dst, n, cap, label, 14);
    n = buf_str(dst, n, cap, " ");
    n = buf_dec_right(dst, n, cap, count, 8);
    n = buf_str(dst, n, cap, "  ");
    n = buf_dec_right(dst, n, cap, bytes, 12);
    n = buf_str(dst, n, cap, "\n");
    return n;
}

static void mem_profile_finish(void) {
    if (atomic_exchange_explicit(&profile_printed, 1, memory_order_acq_rel)) return;
    u64 now = tf_clock_ns(CLOCK_MONOTONIC);
    u64 elapsed_ms = now >= profile_start_ns ? (now - profile_start_ns) / 1000000 : 0;
    u8 buf[512];
    u64 cap = sizeof buf - 1;
    u64 n = 0;
#if TF_MEM_PROFILE == 2
    if (atomic_load_explicit(&profile_header_printed, memory_order_acquire)) n = buf_str(buf, n, cap, "\n");
#endif
    n = buf_str(buf, n, cap, "mem-profile summary:\n");
    n = buf_str(buf, n, cap, "OP                COUNT         BYTES\n");
    n = buf_str(buf, n, cap, "-------------------------------------\n");
    n = buf_stat(buf, n, cap, "heap alloc",
        atomic_load_explicit(&profile_counts[0], memory_order_relaxed),
        atomic_load_explicit(&profile_bytes[0], memory_order_relaxed));
    n = buf_stat(buf, n, cap, "heap free",
        atomic_load_explicit(&profile_counts[1], memory_order_relaxed),
        atomic_load_explicit(&profile_bytes[1], memory_order_relaxed));
    n = buf_stat(buf, n, cap, "arena create",
        atomic_load_explicit(&profile_counts[2], memory_order_relaxed),
        atomic_load_explicit(&profile_bytes[2], memory_order_relaxed));
    n = buf_stat(buf, n, cap, "arena alloc",
        atomic_load_explicit(&profile_counts[3], memory_order_relaxed),
        atomic_load_explicit(&profile_bytes[3], memory_order_relaxed));
    n = buf_stat(buf, n, cap, "arena destroy",
        atomic_load_explicit(&profile_counts[5], memory_order_relaxed),
        atomic_load_explicit(&profile_bytes[5], memory_order_relaxed));
    n = buf_str(buf, n, cap, "time: ");
    n = buf_dec(buf, n, cap, elapsed_ms);
    n = buf_str(buf, n, cap, " ms\n");
    tf_write_all(2, buf, n);
}
#else
static inline void mem_profile_finish(void) {}
#endif

// Stops the timer and gives SIGALRM its default action, which ends the process.
// Ignoring the signal first drops one that is pending.
static void tf_reset_alarm(void) {
    struct itimerval zero;
    memset(&zero, 0, sizeof zero);
    (void)setitimer(ITIMER_REAL, &zero, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGALRM, &sa, NULL);
    sa.sa_handler = SIG_DFL;
    (void)sigaction(SIGALRM, &sa, NULL);
}

// Ends the process with SIGALRM after `micros`. The kernel does it, whatever
// the code is doing then, and also after an `exec`. Async-signal-safe. A later
// limit replaces the timer in one step, so an `exec` meanwhile keeps a limit.
static void tf_arm_life_timer(u64 micros) {
    struct sigaction now;
    if (sigaction(SIGALRM, NULL, &now) != 0 || now.sa_handler != SIG_DFL) tf_reset_alarm();
    struct itimerval it;
    memset(&it, 0, sizeof it);
    it.it_value.tv_sec = (time_t)(micros / 1000000);
    it.it_value.tv_usec = (suseconds_t)(micros % 1000000);
    (void)setitimer(ITIMER_REAL, &it, NULL);
}

#if TF_CPU_PROFILE
enum { CPU_MAX_SLOTS = 4096, CPU_MAX_SAMPLES = 32768, CPU_MAX_PCS = 32, CPU_MAX_STACK = 64 };

typedef struct {
    uintptr_t pcs[CPU_MAX_PCS];
    uint8_t pc_count;
    uint8_t is_cpu;
    uint8_t ffi_sym;
} TfCpuSample;

typedef struct {
    const u8 *ptr;
    u64 len;
    u64 wall_self;
    u64 wall_total;
    u64 on_self;
    u64 on_total;
} TfCpuSlot;

static TfCpuSample cpu_samples[CPU_MAX_SAMPLES];
static _Atomic u64 cpu_sample_count = 0;
static _Atomic u64 cpu_wall_samples = 0;
static _Atomic u64 cpu_on_samples = 0;
static TfCpuSlot cpu_slots[CPU_MAX_SLOTS];
static u64 cpu_slot_count = 0;
static u64 cpu_start_wall_ns = 0;
static u64 cpu_start_proc_ns = 0;
static _Atomic int cpu_profile_printed = 0;

#if TF_CPU_PROFILE == 2
enum { FOLDED_MAX_SAMPLES = CPU_MAX_SAMPLES, FOLDED_MAX_DEPTH = 32 };
static uint16_t folded_frames[FOLDED_MAX_SAMPLES][FOLDED_MAX_DEPTH];
static uint8_t folded_lens[FOLDED_MAX_SAMPLES];
static u64 folded_count = 0;
#endif

static const char *ffi_sym_name(u64 ffi_id) {
    static const char *const names[CPU_FFI_COUNT] = {
        "[ffi] unknown",
        "[ffi] tf_alloc", "[ffi] tf_free", "[ffi] tf_grow",
        "[ffi] tf_arena_copy", "[ffi] tf_arena_box", "[ffi] tf_arena_close",
        "[ffi] tf_write_all", "[ffi] tf_open", "[ffi] tf_file_size",
        "[ffi] tf_read_fill", "[ffi] tf_close", "[ffi] tf_spawn",
        "[ffi] tf_exec", "[ffi] tf_clock_ms"
    };
    return ffi_id < CPU_FFI_COUNT ? names[ffi_id] : "[ffi] unknown";
}

// Async-signal-safe sampler: captures interrupted PC + raw frame-pointer return PCs.
static void cpu_sample(int is_cpu, void *raw_uc) {
    ucontext_t *uc = (ucontext_t *)raw_uc;
    uintptr_t pc = 0, fp = 0;
    if (uc) tf_context_pc_fp(uc, &pc, &fp);
    u64 idx = atomic_fetch_add_explicit(&cpu_sample_count, 1, memory_order_relaxed);
    if (idx >= CPU_MAX_SAMPLES) return;
    if (is_cpu) {
        atomic_fetch_add_explicit(&cpu_on_samples, 1, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&cpu_wall_samples, 1, memory_order_relaxed);
    }
    TfCpuSample *s = &cpu_samples[idx];
    s->pc_count = (uint8_t)tf_dwarf_capture_raw_pcs(pc, fp, s->pcs, CPU_MAX_PCS);
    s->is_cpu = (uint8_t)is_cpu;
    s->ffi_sym = (uint8_t)(tf_ffi_sym > 0 && tf_ffi_sym < CPU_FFI_COUNT ? tf_ffi_sym : 0);
}

// A process has only one ITIMER_REAL. While the profiler samples, its handler
// also ends the process at the time that `die_after` set; afterwards the kernel
// timer does. The lock covers that time, `cpu_profile_printed` and the timer.
static u64 cpu_deadline_ns = 0;
static atomic_flag cpu_life_busy = ATOMIC_FLAG_INIT;

static int cpu_life_try(void) { return !atomic_flag_test_and_set_explicit(&cpu_life_busy, memory_order_acquire); }
static void cpu_life_lock(void) { while (!cpu_life_try()) sched_yield(); }
static void cpu_life_unlock(void) { atomic_flag_clear_explicit(&cpu_life_busy, memory_order_release); }

// Ends the process if its time is up. A handler can't wait for the lock, which
// the code that it interrupted may hold, so then the next sample tries again.
static void cpu_check_deadline(void) {
    if (!cpu_life_try()) return;
    int due = cpu_deadline_ns && tf_clock_ns(CLOCK_MONOTONIC) >= cpu_deadline_ns;
    if (due && !atomic_load(&cpu_profile_printed)) tf_arm_life_timer(1);
    cpu_life_unlock();
}

static void cpu_sigalrm(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    cpu_check_deadline();
    cpu_sample(0, uc);
}
static void cpu_sigprof(int sig, siginfo_t *si, void *uc) { (void)sig; (void)si; cpu_sample(1, uc); }

__attribute__((constructor)) static void cpu_profile_init(void) {
    cpu_start_wall_ns = tf_clock_ns(CLOCK_MONOTONIC);
    cpu_start_proc_ns = tf_clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    struct sigaction sa_alrm;
    memset(&sa_alrm, 0, sizeof sa_alrm);
    sa_alrm.sa_sigaction = cpu_sigalrm;
    sa_alrm.sa_flags = SA_RESTART | SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa_alrm.sa_mask);
    sigaddset(&sa_alrm.sa_mask, SIGPROF);
    sigaction(SIGALRM, &sa_alrm, 0);

    struct sigaction sa_prof;
    memset(&sa_prof, 0, sizeof sa_prof);
    sa_prof.sa_sigaction = cpu_sigprof;
    sa_prof.sa_flags = SA_RESTART | SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa_prof.sa_mask);
    sigaddset(&sa_prof.sa_mask, SIGALRM);
    sigaction(SIGPROF, &sa_prof, 0);

    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000;
    it.it_value.tv_sec = 0;
    it.it_value.tv_usec = 1000;
    setitimer(ITIMER_REAL, &it, 0);
    setitimer(ITIMER_PROF, &it, 0);
}

static u64 cpu_intern_slot(const u8 *ptr, u64 len) {
    for (u64 i = 0; i < cpu_slot_count; i++) {
        if (cpu_slots[i].len == len && memcmp(cpu_slots[i].ptr, ptr, len) == 0) return i;
    }
    if (cpu_slot_count >= CPU_MAX_SLOTS) return CPU_MAX_SLOTS;
    u64 id = cpu_slot_count++;
    cpu_slots[id].ptr = ptr;
    cpu_slots[id].len = len;
    cpu_slots[id].wall_self = 0;
    cpu_slots[id].wall_total = 0;
    cpu_slots[id].on_self = 0;
    cpu_slots[id].on_total = 0;
    return id;
}

static void cpu_symbolize_samples(void) {
    u64 recorded = atomic_load_explicit(&cpu_sample_count, memory_order_acquire);
    if (recorded > CPU_MAX_SAMPLES) recorded = CPU_MAX_SAMPLES;
    for (u64 i = 0; i < recorded; i++) {
        const TfCpuSample *s = &cpu_samples[i];
        uint16_t stack[CPU_MAX_STACK];
        u64 depth = 0;
        if (s->ffi_sym > 0 && s->ffi_sym < CPU_FFI_COUNT) {
            const char *fname = ffi_sym_name(s->ffi_sym);
            u64 slot = cpu_intern_slot((const u8 *)fname, strlen(fname));
            if (slot < CPU_MAX_SLOTS) stack[depth++] = (uint16_t)slot;
        }
        for (u8 k = 0; k < s->pc_count && depth < CPU_MAX_STACK; k++) {
            TfDwarfFrame resolved[16];
            uint32_t n = tf_dwarf_symbolize_pc(s->pcs[k], resolved, 16);
            uint32_t avail = n < 16 ? n : 16;
            for (uint32_t j = 0; j < avail && depth < CPU_MAX_STACK; j++) {
                u64 slot = cpu_intern_slot(resolved[j].fn_ptr, resolved[j].fn_len);
                if (slot < CPU_MAX_SLOTS) stack[depth++] = (uint16_t)slot;
            }
        }
        if (depth == 0) continue;

        u64 leaf = stack[0];
        if (s->is_cpu) cpu_slots[leaf].on_self++;
        else cpu_slots[leaf].wall_self++;

        u8 seen[(CPU_MAX_SLOTS + 7) / 8];
        memset(seen, 0, sizeof seen);
        for (u64 k = 0; k < depth; k++) {
            u64 slot = stack[k];
            if (!(seen[slot >> 3] & (u8)(1u << (slot & 7)))) {
                seen[slot >> 3] |= (u8)(1u << (slot & 7));
                if (s->is_cpu) cpu_slots[slot].on_total++;
                else cpu_slots[slot].wall_total++;
            }
        }
#if TF_CPU_PROFILE == 2
        if (!s->is_cpu && folded_count < FOLDED_MAX_SAMPLES) {
            u64 fidx = folded_count++;
            u64 keep = depth < FOLDED_MAX_DEPTH ? depth : FOLDED_MAX_DEPTH;
            for (u64 k = 0; k < keep; k++) {
                folded_frames[fidx][k] = stack[depth - 1 - k];
            }
            folded_lens[fidx] = (uint8_t)keep;
        }
#endif
    }
}

static u64 buf_slot_name(u8 *dst, u64 len, u64 cap, u64 slot) {
    if (slot < cpu_slot_count) {
        return buf_put(dst, len, cap, cpu_slots[slot].ptr, cpu_slots[slot].len);
    }
    return buf_str(dst, len, cap, "<unknown>");
}

#if TF_CPU_PROFILE == 1
static u64 buf_pct(u8 *dst, u64 len, u64 cap, u64 num, u64 den, u64 width) {
    u64 tenths = den > 0 ? (num * 1000 + den / 2) / den : 0;
    u8 tmp[16];
    u64 n = 0;
    n = buf_dec(tmp, n, sizeof tmp, tenths / 10);
    n = buf_str(tmp, n, sizeof tmp, ".");
    n = buf_dec(tmp, n, sizeof tmp, tenths % 10);
    n = buf_str(tmp, n, sizeof tmp, "%");
    if (n < width) len = buf_pad(dst, len, cap, width - n);
    return buf_put(dst, len, cap, tmp, n);
}

static int cmp_cpu_slot(const void *a, const void *b) {
    u64 ia = *(const u64 *)a;
    u64 ib = *(const u64 *)b;
    if (cpu_slots[ib].wall_self != cpu_slots[ia].wall_self)
        return cpu_slots[ib].wall_self > cpu_slots[ia].wall_self ? 1 : -1;
    if (cpu_slots[ib].on_self != cpu_slots[ia].on_self)
        return cpu_slots[ib].on_self > cpu_slots[ia].on_self ? 1 : -1;
    if (cpu_slots[ib].wall_total != cpu_slots[ia].wall_total)
        return cpu_slots[ib].wall_total > cpu_slots[ia].wall_total ? 1 : -1;
    return ia < ib ? -1 : (ia > ib ? 1 : 0);
}

static void cpu_print_summary(u64 wall_ms, u64 cpu_ms) {
    u64 wall_total = atomic_load_explicit(&cpu_wall_samples, memory_order_relaxed);
    u64 on_total = atomic_load_explicit(&cpu_on_samples, memory_order_relaxed);
    static u64 active[CPU_MAX_SLOTS];
    u64 count = 0;
    for (u64 i = 0; i < cpu_slot_count; i++) {
        if (cpu_slots[i].wall_self || cpu_slots[i].on_self ||
            cpu_slots[i].wall_total || cpu_slots[i].on_total) {
            active[count++] = i;
        }
    }
    qsort(active, (size_t)count, sizeof active[0], cmp_cpu_slot);

    u8 line[512];
    u64 cap = sizeof line - 1;
    u64 n = 0;
    n = buf_str(line, n, cap, "cpu-profile summary (wall: ");
    n = buf_dec(line, n, cap, wall_ms);
    n = buf_str(line, n, cap, " ms, cpu: ");
    n = buf_dec(line, n, cap, cpu_ms);
    n = buf_str(line, n, cap, " ms, samples: ");
    n = buf_dec(line, n, cap, wall_total);
    n = buf_str(line, n, cap, " wall / ");
    n = buf_dec(line, n, cap, on_total);
    n = buf_str(line, n, cap, " cpu @ 1000 Hz):\n");
    n = buf_str(line, n, cap, "FUNCTION                         WALL%     CPU%   WALL_S    CPU_S   WALL_T    CPU_T\n");
    n = buf_str(line, n, cap, "-----------------------------------------------------------------------------------\n");
    tf_write_all(2, line, n);

    u64 limit = count < 30 ? count : 30;
    for (u64 i = 0; i < limit; i++) {
        u64 s = active[i];
        n = 0;
        u64 start = n;
        n = buf_slot_name(line, n, cap, s);
        if (n - start > 30) n = start + 30;
        if (n - start < 30) n = buf_pad(line, n, cap, 30 - (n - start));
        n = buf_str(line, n, cap, "  ");
        n = buf_pct(line, n, cap, cpu_slots[s].wall_self, wall_total, 6);
        n = buf_str(line, n, cap, "   ");
        n = buf_pct(line, n, cap, cpu_slots[s].on_self, on_total, 6);
        n = buf_str(line, n, cap, "  ");
        n = buf_dec_right(line, n, cap, cpu_slots[s].wall_self, 7);
        n = buf_str(line, n, cap, "  ");
        n = buf_dec_right(line, n, cap, cpu_slots[s].on_self, 7);
        n = buf_str(line, n, cap, "  ");
        n = buf_dec_right(line, n, cap, cpu_slots[s].wall_total, 7);
        n = buf_str(line, n, cap, "  ");
        n = buf_dec_right(line, n, cap, cpu_slots[s].on_total, 7);
        line[n++] = '\n';
        tf_write_all(2, line, n);
    }
}
#else
static int cmp_folded(const void *a, const void *b) {
    u64 ia = *(const u64 *)a;
    u64 ib = *(const u64 *)b;
    u8 la = folded_lens[ia], lb = folded_lens[ib];
    u8 m = la < lb ? la : lb;
    for (u8 i = 0; i < m; i++) {
        if (folded_frames[ia][i] != folded_frames[ib][i]) {
            return folded_frames[ia][i] < folded_frames[ib][i] ? -1 : 1;
        }
    }
    return la < lb ? -1 : (la > lb ? 1 : 0);
}

static int folded_eq(u64 ia, u64 ib) {
    if (folded_lens[ia] != folded_lens[ib]) return 0;
    for (u8 i = 0; i < folded_lens[ia]; i++) {
        if (folded_frames[ia][i] != folded_frames[ib][i]) return 0;
    }
    return 1;
}

static void cpu_print_folded(void) {
    static u64 order[FOLDED_MAX_SAMPLES];
    for (u64 i = 0; i < folded_count; i++) order[i] = i;
    qsort(order, (size_t)folded_count, sizeof order[0], cmp_folded);
    u8 line[1024];
    u64 cap = sizeof line - 1;
    u64 i = 0;
    while (i < folded_count) {
        u64 j = i + 1;
        while (j < folded_count && folded_eq(order[i], order[j])) j++;
        u64 idx = order[i];
        u64 n = 0;
        u64 name_cap = cap - 24;
        for (u8 k = 0; k < folded_lens[idx]; k++) {
            if (k > 0) n = buf_str(line, n, name_cap, ";");
            n = buf_slot_name(line, n, name_cap, folded_frames[idx][k]);
        }
        n = buf_str(line, n, cap, " ");
        n = buf_dec(line, n, cap, j - i);
        line[n++] = '\n';
        tf_write_all(2, line, n);
        i = j;
    }
}
#endif

static void tf_limit_life(u64 seconds) {
    cpu_life_lock();
    cpu_deadline_ns = tf_clock_ns(CLOCK_MONOTONIC) + seconds * 1000000000ull;
    if (atomic_load(&cpu_profile_printed)) tf_arm_life_timer(seconds * 1000000ull);
    cpu_life_unlock();
}

// Gives a deadline the timer for the time that is left, so it holds while the
// profile prints and after an `exec`, which keeps timers but not handlers.
static void cpu_stop_timers(void) {
    struct itimerval zero;
    memset(&zero, 0, sizeof zero);
    setitimer(ITIMER_PROF, &zero, 0);
    if (!cpu_deadline_ns) {
        setitimer(ITIMER_REAL, &zero, 0);
        return;
    }
    u64 now = tf_clock_ns(CLOCK_MONOTONIC);
    tf_arm_life_timer(cpu_deadline_ns > now ? (cpu_deadline_ns - now) / 1000 + 1 : 1);
}

// Only the first caller stops the timers. The others wait for that.
static int cpu_stop_sampling(void) {
    cpu_life_lock();
    int first = !atomic_exchange(&cpu_profile_printed, 1);
    if (first) cpu_stop_timers();
    cpu_life_unlock();
    return first;
}

static void cpu_profile_finish(void) {
    if (!cpu_stop_sampling()) return;
    u64 wall_now = tf_clock_ns(CLOCK_MONOTONIC);
    u64 proc_now = tf_clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    u64 wall_ms = wall_now >= cpu_start_wall_ns ? (wall_now - cpu_start_wall_ns) / 1000000 : 0;
    u64 cpu_ms = proc_now >= cpu_start_proc_ns ? (proc_now - cpu_start_proc_ns) / 1000000 : 0;
    cpu_symbolize_samples();
#if TF_CPU_PROFILE == 1
    cpu_print_summary(wall_ms, cpu_ms);
#else
    (void)wall_ms;
    (void)cpu_ms;
    cpu_print_folded();
#endif
}
#else
static inline void tf_limit_life(u64 seconds) { tf_arm_life_timer(seconds * 1000000ull); }
static inline void cpu_profile_finish(void) {}
#endif

#if TF_PROFILE_TRACE
extern const u64 tf_site_count, tf_file_count;

typedef struct {
    u64 sequence, ns, id, arena, address, bytes, site, op;
} TfTraceEvent;

_Static_assert(sizeof(TfTraceEvent) == 64, "trace event layout");
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static int trace_fd = -1;
static u64 trace_sequence;
static TfTraceEvent trace_batch[1024];
static size_t trace_count;

static void trace_error(void) {
    static const char message[] = "tinfold: cannot write memory trace\n";
    tf_write_all(2, (const u8 *)message, sizeof(message) - 1);
}

static int trace_write(const void *data, size_t size) {
    if (trace_fd < 0) return 0;
    if (tf_write_all(trace_fd, data, size)) return 1;
    close(trace_fd);
    trace_fd = -1;
    trace_error();
    return 0;
}

static void trace_flush_locked(void) {
    if (trace_count) trace_write(trace_batch, trace_count * sizeof(*trace_batch));
    trace_count = 0;
}

static void *trace_flush_periodically(void *unused) {
    (void)unused;
    const struct timespec interval = {.tv_nsec = 30000000};
    for (;;) {
        nanosleep(&interval, NULL);
        pthread_mutex_lock(&trace_lock);
        int active = trace_fd >= 0;
        if (active) trace_flush_locked();
        pthread_mutex_unlock(&trace_lock);
        if (!active) return NULL;
    }
}

__attribute__((constructor)) static void trace_open(void) {
    const char *path = getenv("TINFOLD_MEM_TRACE");
    if (!path || !*path || (trace_fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) < 0) {
        trace_error();
        exit(2);
    }
    const u64 counts[] = {tf_file_count, tf_site_count};
    if (!trace_write("TFMEM002", 8) || !trace_write(counts, sizeof(counts))) exit(2);
    for (u64 i = 0; i < tf_file_count; ++i) {
        u64 start = tf_file_offs[i], length = tf_file_offs[i + 1] - start;
        if (!trace_write(&length, sizeof(length)) || !trace_write(tf_file_text + start, length)) exit(2);
    }
    for (u64 i = 0; i < tf_site_count; ++i) {
        u64 base = i * tf_site_stride;
        const u64 site[] = {(tf_site_table[base] >> 6) & 0x3ffu, tf_site_table[base + 1]};
        if (!trace_write(site, sizeof(site))) exit(2);
    }
    const char *live = getenv("TINFOLD_MEM_TRACE_LIVE");
    if (live && strcmp(live, "1") == 0) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, trace_flush_periodically, NULL) != 0) {
            trace_error();
            exit(2);
        }
        pthread_detach(thread);
    }
}

static void trace_append(u64 op, u64 id, u64 arena, uintptr_t address, u64 bytes) {
    u64 site = tf_alloc_site != UINT64_MAX ? tf_alloc_site : 0;
    trace_batch[trace_count++] = (TfTraceEvent){
        ++trace_sequence, tf_clock_ns(CLOCK_MONOTONIC), id, arena, address, bytes, site, op
    };
    if (trace_count == sizeof(trace_batch) / sizeof(*trace_batch)) trace_flush_locked();
}

static void trace_event(u64 op, u64 id, u64 arena, uintptr_t address, u64 bytes) {
    pthread_mutex_lock(&trace_lock);
    if (trace_fd >= 0) trace_append(op, id, arena, address, bytes);
    pthread_mutex_unlock(&trace_lock);
}

// Only lexical arenas belong to this stack. The default thread arena may
// initialize lazily inside a lexical scope and lives until thread exit.
static _Thread_local u64 *trace_scopes;
static _Thread_local size_t trace_scope_count;
static _Thread_local size_t trace_scope_capacity;

static void trace_scope_open(int thread_arena, u64 id, u64 bytes) {
    if (thread_arena) {
        trace_event(258, id, id, 0, bytes);
        return;
    }
    size_t count = trace_scope_count;
    if (count == trace_scope_capacity) {
        size_t capacity = count ? count * 2 : 16;
        u64 *scopes = realloc(trace_scopes, capacity * sizeof(*scopes));
        if (!scopes) {
            static const char message[] = "tinfold: cannot track memory trace arena scopes\n";
            tf_write_all(2, (const u8 *)message, sizeof(message) - 1);
            exit(2);
        }
        trace_scopes = scopes;
        trace_scope_capacity = capacity;
    }
    u64 parent = count ? trace_scopes[count - 1] : 0;
    trace_scopes[count] = id;
    trace_scope_count = count + 1;
    trace_event(2, id, id, parent, bytes);
}

static void trace_scope_close(u64 id) {
    size_t i = trace_scope_count;
    while (i && trace_scopes[i - 1] != id) --i;
    if (!i) return;
    memmove(trace_scopes + i - 1, trace_scopes + i, (trace_scope_count - i) * sizeof(*trace_scopes));
    --trace_scope_count;
}

static void trace_scope_clear(void) {
    free(trace_scopes);
    trace_scopes = NULL;
    trace_scope_count = 0;
    trace_scope_capacity = 0;
}

static void trace_finish(int complete) {
    pthread_mutex_lock(&trace_lock);
    if (trace_fd >= 0) {
        if (complete) trace_append(255, 0, 0, 0, 0);
        trace_flush_locked();
        if (complete && trace_fd >= 0) {
            if (close(trace_fd) != 0) trace_error();
            trace_fd = -1;
        }
    }
    pthread_mutex_unlock(&trace_lock);
}
#else
#define trace_event(op, id, arena, address, bytes) ((void)0)
#define trace_finish(complete) ((void)0)
#define trace_scope_open(thread_arena, id, bytes) ((void)0)
#define trace_scope_close(id) ((void)0)
#define trace_scope_clear() ((void)0)
#endif

static inline void profile_finish(void) {
    mem_profile_finish();
#if TF_PROFILE_ARENA_CHUNKS
    arena_profile_finish();
#endif
#if TF_PROFILE_COPIES
    copy_profile_finish();
#endif
    cpu_profile_finish();
}

#if TF_MEM_HOOKS || TF_MEM_EVENT_PROFILE
// Fast check for an active, non-reentrant memory hook or profiler.
static inline int hook_active(void) {
#if TF_MEM_HOOKS && TF_MEM_EVENT_PROFILE
    return __builtin_expect(!tf_in_hook, 1);
#elif TF_MEM_HOOKS
    u64 hs = atomic_load_explicit(&tf_hook_state, memory_order_relaxed);
    return __builtin_expect(hs != 0 && !tf_in_hook, 0);
#else
    return 1;
#endif
}

// Cold slow path: logs to `--mem-profile` and/or invokes the installed memory hook.
static __attribute__((noinline, cold)) void fire_slow(u8 op, u64 id, u64 bytes, uintptr_t address) {
#if TF_MEM_EVENT_PROFILE
    profile_record(op, bytes);
#if TF_MEM_PROFILE == 2
    profile_event(op, id, bytes);
#endif
#endif
#if TF_MEM_HOOKS
    u64 hs = atomic_load_explicit(&tf_hook_state, memory_order_acquire);
    if (!hs) return;
    u64 address_off = (hs & 0xffull) - 1;
    u64 op_off = (hs >> 8) & 0xffull;
    u64 id_off = (hs >> 16) & 0xffull;
    u64 bytes_off = (hs >> 24) & 0xffull;
    tf_callback fn = atomic_load_explicit(&tf_hook_fn, memory_order_acquire);
    u8 event[64] = {0};
    event[op_off] = op;
    put64(event + id_off, id);
    put64(event + bytes_off, bytes);
    put64(event + address_off, address);
    // The hook's own allocations name other sites.
    u64 site = tf_alloc_site;
    tf_in_hook = 1;
    fn(&tf_tls, NULL, event, default_arena());
    tf_in_hook = 0;
    tf_alloc_site = site;
#else
    (void)id;
    (void)address;
#endif
}

static inline void fire(u8 op, u64 id, u64 bytes, uintptr_t address) {
    if (hook_active()) fire_slow(op, id, bytes, address);
}
#else
#define hook_active() 0
#define fire_slow(op, id, bytes, address) ((void)0)
#define fire(op, id, bytes, address) ((void)0)
#endif

// Products link the strong page allocator in tensor-pages.h. Keep the
// ordinary allocator for small blocks, non-tensor programs and failed maps.
// Unzeroed thread-arena reserves >= TF_MAIN_MMAP_THRESHOLD also use anonymous
// mmap so medium long-lived buffers (e.g. net loop slabs) avoid malloc-small
// retention without adding mmap/munmap churn to short-lived lexical arenas.
enum {
    TF_PAGE_THRESHOLD = 65536,
    TF_MAIN_MMAP_THRESHOLD = 16384
};
#define TF_CHUNK_MMAP (1ull << 63)

static u64 tf_rt_page_size(void) {
    static _Atomic u64 cached = 0;
    u64 p = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!p) {
        long sz = sysconf(_SC_PAGESIZE);
        p = sz > 0 ? (u64)sz : 4096u;
        atomic_store_explicit(&cached, p, memory_order_relaxed);
    }
    return p;
}

static inline u64 tf_chunk_cap(const TfArenaChunk *chunk) {
    return chunk->capacity & ~TF_CHUNK_MMAP;
}

static size_t tf_mmap_extent(u64 cap) {
    u64 page = tf_rt_page_size();
    return (size_t)((cap + page - 1u) & ~(page - 1u));
}

__attribute__((weak,noinline)) void *tf_tensor_pages_alloc(size_t bytes) {
    (void)bytes;
    return NULL;
}
__attribute__((weak,noinline)) int tf_tensor_pages_release(void *base) {
    (void)base;
    return 0;
}
static void tf_release_block(void *block, size_t bytes) {
    if (bytes >= TF_PAGE_THRESHOLD && tf_tensor_pages_release(block)) return;
    free(block);
}

static void tf_release_arena_chunk(TfArenaChunk *chunk) {
    u64 cap = chunk->capacity;
    if (cap & TF_CHUNK_MMAP) {
        munmap(chunk->bytes, tf_mmap_extent(tf_chunk_cap(chunk)));
        free(chunk);
        return;
    }
    tf_release_block(chunk->bytes, cap);
}

// Process-wide allocation limit (std/process.limit_memory).
// Covers blocks obtained from the system after activation; reusable by
// reserved-address-space callers via tf_mem_account / tf_mem_unaccount.
static _Atomic int tf_mem_limit_active = 0;
static _Atomic u64 tf_mem_limit = 0;
static _Atomic u64 tf_mem_used = 0;

int tf_mem_account(u64 bytes) {
    if (__builtin_expect(!atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire), 1)) {
        return 1;
    }
    u64 limit = atomic_load_explicit(&tf_mem_limit, memory_order_acquire);
    u64 used = atomic_load_explicit(&tf_mem_used, memory_order_relaxed);
    for (;;) {
        if (bytes > limit || used > limit - bytes) return 0;
        if (atomic_compare_exchange_weak_explicit(
                &tf_mem_used, &used, used + bytes,
                memory_order_acq_rel, memory_order_relaxed)) {
            return 1;
        }
    }
}

void tf_mem_unaccount(u64 bytes) {
    if (bytes == 0) return;
    atomic_fetch_sub_explicit(&tf_mem_used, bytes, memory_order_release);
}

u64 tf_mem_used_bytes(void) {
    return atomic_load_explicit(&tf_mem_used, memory_order_acquire);
}

#if !TF_HAS_MEM_OBS
static void arena_cache_drain(void) {
    while (arena_chunk_cache) {
        TfArenaChunk *chunk = arena_chunk_cache;
        arena_chunk_cache = chunk->previous;
        tf_release_arena_chunk(chunk);
    }
    arena_chunk_cache_count = 0;
    if (arena_large_cache) {
        tf_release_arena_chunk(arena_large_cache);
        arena_large_cache = 0;
    }
}
#endif

void tf_limit_memory(u64 bytes) {
#if !TF_HAS_MEM_OBS
    arena_cache_drain();
#endif
    atomic_store_explicit(&tf_mem_limit, bytes, memory_order_release);
    atomic_store_explicit(&tf_mem_limit_active, 1, memory_order_release);
}

enum {
    TF_HDR_SIZE_BITS = 62
};
#define TF_HDR_LIVE_BIT    (1ull << 63)
#define TF_HDR_CHARGED_BIT (1ull << 62)
#define TF_HDR_SIZE_MASK   (TF_HDR_CHARGED_BIT - 1ull)

static inline int tf_mem_try_charge(u64 bytes, u64 *charged) {
    *charged = 0;
    if (__builtin_expect(atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire), 0)) {
        if (!tf_mem_account(bytes)) return 0;
        *charged = bytes;
    }
    return 1;
}

static void *tf_rt_malloc(size_t bytes) {
    if (bytes >= (1ull << 62) - 8) return NULL;
    u64 charge = 0;
    if (!tf_mem_try_charge((u64)bytes + 8, &charge)) return NULL;
    u8 *raw = malloc(bytes + 8);
    if (!raw) {
        if (charge) tf_mem_unaccount(charge);
        return NULL;
    }
    put64(raw, charge);
    return raw + 8;
}

static void *tf_rt_calloc(size_t count, size_t elem) {
    if (elem > 0 && count > (((1ull << 62) - 8) / elem)) return NULL;
    size_t bytes = count * elem;
    void *p = tf_rt_malloc(bytes);
    if (p && bytes > 0) memset(p, 0, bytes);
    return p;
}

static void tf_rt_free(void *ptr) {
    if (!ptr) return;
    u8 *raw = (u8 *)ptr - 8;
    u64 charge = get64(raw);
    free(raw);
    if (charge) tf_mem_unaccount(charge);
}

// A block, or null when out of memory. The caller must overwrite or never read
// the bytes of one that isn't `zeroed`. A 16-byte header in front holds the
// allocation ID (when hooks/profiling are enabled) and the byte count with
// live (bit 63) and memory-limit-charged (bit 62) flags.
// A size of 2^62 or more is refused: it would collide with the header flags,
// and the header must not overflow (a wrapped `count * size` arrives as all
// ones). The failure is AllocErr, with no ID and no hook event.
static __attribute__((noinline)) void *heap_block(u64 bytes, int zeroed) {
    if (bytes >> TF_HDR_SIZE_BITS) return 0;
    TF_FFI_ENTER(FFI_ALLOC);
    u64 charge = 0;
    if (!tf_mem_try_charge(bytes + 16, &charge)) { TF_FFI_EXIT(); return 0; }
#if TF_HAS_MEM_OBS
    u64 id = alloc_id();
    if (__builtin_expect(id == fail_alloc_id, 0)) {
        if (charge) tf_mem_unaccount(charge);
        TF_FFI_EXIT();
        return 0;
    }
#endif
    u8 *block = bytes >= TF_PAGE_THRESHOLD ? tf_tensor_pages_alloc(bytes + 16) : NULL;
    if (!block) block = zeroed ? calloc(1, bytes + 16) : malloc(bytes + 16);
    if (!block) {
        if (charge) tf_mem_unaccount(charge);
        TF_FFI_EXIT();
        return 0;
    }
#if TF_HAS_MEM_OBS
    put64(block, id);
#else
    put64(block, 0);
#endif
    u64 meta = bytes | TF_HDR_LIVE_BIT | (charge ? TF_HDR_CHARGED_BIT : 0);
    atomic_store_explicit((_Atomic u64 *)(block + 8), meta, memory_order_release);
#if TF_HAS_MEM_OBS
    trace_event(0, id, 0, (uintptr_t)(block + 16), bytes);
    fire(0, id, bytes, (uintptr_t)(block + 16));
#endif
    TF_FFI_EXIT();
    return block + 16;
}

// A zeroed block, or null when out of memory.
void *tf_alloc(u64 bytes) { return heap_block(bytes, 1); }

// An unzeroed heap block, or null when out of memory.
void *tf_heap_reserve(u64 bytes) { return heap_block(bytes, 0); }

// 1, or 0 when the block isn't live.
u8 tf_free(void *ptr) {
    if (!ptr) return 1;
    TF_FFI_ENTER(FFI_FREE);
    u8 *block = (u8 *)ptr - 16;
    u64 prev = atomic_fetch_and_explicit((_Atomic u64 *)(block + 8), ~TF_HDR_LIVE_BIT, memory_order_acq_rel);
    if (!(prev & TF_HDR_LIVE_BIT)) { TF_FFI_EXIT(); return 0; }
    u64 size = prev & TF_HDR_SIZE_MASK;
    u64 charged = (prev & TF_HDR_CHARGED_BIT) ? (size + 16) : 0;
    u64 id = get64(block);
    trace_event(1, id, 0, (uintptr_t)ptr, size);
    tf_release_block(block, size);
    if (charged) tf_mem_unaccount(charged);
    if (hook_active()) fire_slow(1, id, size, (uintptr_t)ptr);
    TF_FFI_EXIT();
    return 1;
}

// A new block holding the first `keep` bytes of `ptr`, which is freed; or null
// with `ptr` left live. The bytes after `keep` are uninitialized, as they are
// in an arena: a container writes a slot before it counts as an element.
// Hooks see the alloc, then the free. With hooks, `tf_buf_moved` frees `ptr`
// instead.
__attribute__((noinline)) void *tf_grow(void *ptr, u64 keep, u64 bytes) {
    TF_FFI_ENTER(FFI_GROW);
    void *fresh = heap_block(bytes, 0);
    if (!fresh) { TF_FFI_EXIT(); return 0; }
    if (keep) {
        runtime_copy(keep);
        memcpy(fresh, ptr, keep);
    }
#if !TF_HAS_MEM_OBS
    if (ptr) tf_free(ptr);
#endif
    TF_FFI_EXIT();
    return fresh;
}

// Byte arenas. Only a refill or close touches the chunk chain.
enum { ARENA_ALIGNMENT = 4096 };

static void *default_arena(void) { return &tf_main_arena; }
#if !TF_HAS_MEM_OBS
// Keep up to 8 small 4 KiB chunks plus at most one mmap-backed chunk <= 8 MiB
// per thread so short-lived scoped arenas avoid repeated mmap/munmap + zero-page
// faults. Larger buffers (> 8 MiB) and grown-past vector chunks always return to
// the OS immediately (docs/DECISIONS.md §13).
enum { ARENA_CHUNK_CACHE_MAX = 8, ARENA_LARGE_CACHE_MAX = 8u << 20 };
#endif

void tf_arena_open(TfArena *arena) {
#if TF_HAS_MEM_OBS
    arena->id = alloc_id();
    u64 size = arena->chunk_size;
    if (size < ARENA_ALIGNMENT) size = ARENA_ALIGNMENT;
    trace_scope_open(arena == &tf_main_arena, arena->id, size);
    if (hook_active()) {
        fire_slow(2, arena->id, size, 0);
    }
#else
    (void)arena;
#endif
}

static int arena_limit_allows(const TfArena *arena, u64 bytes) {
    if (!arena->limited) return 1;
    return bytes <= arena->limit && arena->used <= arena->limit - bytes;
}

static inline void arena_set_active(TfArena *arena, u8 *cursor, TfArenaChunk *chunk) {
    if (!chunk) {
        arena->cursor = 0;
        arena->end = 0;
        return;
    }
    arena->cursor = cursor;
    arena->end = arena->limited ? 0 : (u8 *)chunk->bytes + tf_chunk_cap(chunk);
}

static void arena_attach(TfArena *arena, TfArenaChunk *chunk) {
#if TF_PROFILE_ARENA_CHUNKS
    const TfArenaChunk *head = arena->chunk;
    chunk->live = head ? head->live + 1 : 1;
    u64 prev_peak = head ? head->peak : 0;
#if !TF_HAS_MEM_OBS
    if (!head && arena->id > prev_peak) prev_peak = arena->id;
#endif
    chunk->peak = prev_peak > chunk->live ? prev_peak : chunk->live;
#endif
    if (arena->chunk && arena->cursor) {
        arena->chunk->used = (u64)(arena->cursor - (u8 *)arena->chunk->bytes);
    }
    chunk->previous = arena->chunk;
    arena->chunk = chunk;
    arena_set_active(arena, chunk->bytes, chunk);
}

static int arena_refill(TfArena *arena, u64 needed, u64 align, int zero, int *fresh_zeroed) {
    *fresh_zeroed = 0;
    u64 capacity = arena->chunk_size;
    if (arena->limited) {
        u64 budget = arena->used <= arena->limit ? arena->limit - arena->used : 0;
        if (capacity > budget) capacity = budget;
    }
    if (capacity < ARENA_ALIGNMENT) capacity = ARENA_ALIGNMENT;
    if (capacity < needed) capacity = needed;
    if (capacity >= (1ull << 62)) return 0;
    capacity = (capacity + ARENA_ALIGNMENT - 1) & ~((u64)ARENA_ALIGNMENT - 1);
    if (capacity >= (1ull << 62)) return 0;

    int limit_active = atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire);
#if !TF_HAS_MEM_OBS
    if (__builtin_expect(limit_active, 0)) {
        // Another thread may have activated tf_limit_memory; release this thread's cached chunks.
        if (arena_chunk_cache || arena_large_cache) arena_cache_drain();
    } else if (capacity == ARENA_ALIGNMENT && align <= 16 && arena_chunk_cache) {
        TfArenaChunk *chunk = arena_chunk_cache;
        arena_chunk_cache = chunk->previous;
        arena_chunk_cache_count--;
        chunk->id = 0;
        chunk->charged = 0;
        arena_attach(arena, chunk);
        return 1;
    } else if (capacity >= TF_MAIN_MMAP_THRESHOLD && capacity <= ARENA_LARGE_CACHE_MAX
            && align <= ARENA_ALIGNMENT && arena_large_cache) {
        TfArenaChunk *chunk = arena_large_cache;
        u64 cap = tf_chunk_cap(chunk);
        if (cap == capacity || (!arena->limited && cap >= capacity && cap <= capacity * 2)) {
            arena_large_cache = 0;
            chunk->id = 0;
            chunk->charged = 0;
            arena_attach(arena, chunk);
            return 1;
        }
    }
#endif

    u64 charge = 0;
    if (__builtin_expect(limit_active, 0)) {
        charge = capacity + sizeof(TfArenaChunk);
        if (!tf_mem_account(charge)) return 0;
    }
    TfArenaChunk *chunk = 0;
    void *block = capacity >= TF_PAGE_THRESHOLD && align <= ARENA_ALIGNMENT
        ? tf_tensor_pages_alloc(capacity + sizeof(TfArenaChunk)) : NULL;
    u64 stored_cap = capacity;
    u64 mmap_threshold = (!zero && arena == &tf_main_arena) ? TF_MAIN_MMAP_THRESHOLD : TF_PAGE_THRESHOLD;
    if (block) {
        *fresh_zeroed = 1;
    } else if (capacity >= mmap_threshold && align <= ARENA_ALIGNMENT) {
        size_t mapped = tf_mmap_extent(capacity);
        void *m = mmap(0, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m != MAP_FAILED) {
            chunk = (TfArenaChunk *)malloc(sizeof(TfArenaChunk));
            if (!chunk) {
                munmap(m, mapped);
                if (charge) tf_mem_unaccount(charge);
                return 0;
            }
            block = m;
            stored_cap = capacity | TF_CHUNK_MMAP;
            *fresh_zeroed = 1;
        }
    }
    if (!block && align <= 16) {
        block = malloc(capacity + sizeof(TfArenaChunk));
        if (!block) {
            if (charge) tf_mem_unaccount(charge);
            return 0;
        }
    } else if (!block) {
        if (posix_memalign(&block, align, capacity + sizeof(TfArenaChunk))) {
            if (charge) tf_mem_unaccount(charge);
            return 0;
        }
    }
    // Enforce address-headroom invariant once per newly acquired chunk so fast-path
    // speculative bump arithmetic (align <= 4096, size < 65536) cannot wrap uintptr_t.
    const uintptr_t max_end = UINTPTR_MAX - (uintptr_t)TF_PAGE_THRESHOLD - (uintptr_t)ARENA_ALIGNMENT;
    if (__builtin_expect((uintptr_t)block > max_end || capacity > max_end - (uintptr_t)block, 0)) {
        if (stored_cap & TF_CHUNK_MMAP) {
            munmap(block, tf_mmap_extent(capacity));
            free(chunk);
        } else {
            tf_release_block(block, capacity);
        }
        if (charge) tf_mem_unaccount(charge);
        return 0;
    }
    if (!chunk) chunk = (TfArenaChunk *)((u8 *)block + capacity);
#if TF_HAS_MEM_OBS
    u64 chunk_id = alloc_id();
#else
    u64 chunk_id = 0;
#endif
    *chunk = (TfArenaChunk){.bytes = block, .id = chunk_id, .capacity = stored_cap, .charged = charge};
    arena_attach(arena, chunk);
    return 1;
}

static int arena_ready(TfArena *arena) {
#if TF_HAS_MEM_OBS
    if (arena->id) return 1;
    if (arena != &tf_main_arena || main_arena_closed) return 0;
    tf_arena_open(arena);
    return !tf_panicking || tf_in_unwind;
#else
    if (__builtin_expect(!main_arena_closed, 1)) return 1;
    return arena != &tf_main_arena;
#endif
}

static int arena_fits(const TfArena *arena, u64 size, u64 align, u64 *pad_out, u64 *needed_out) {
    if (!arena->chunk || !arena->cursor) return 0;
    u8 *chunk_end = (u8 *)arena->chunk->bytes + tf_chunk_cap(arena->chunk);
    u64 rem = (u64)(chunk_end - arena->cursor);
    u64 addr = (u64)(uintptr_t)arena->cursor;
    u64 pad = (align - (addr & (align - 1))) & (align - 1);
    u64 needed = size + pad;
    if (needed < size || needed > rem) return 0;
    *pad_out = pad;
    *needed_out = needed;
    return 1;
}

#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
static inline void *arena_try_bump_known(TfArena *arena, u64 size, u64 align) {
    if (!arena) return 0;
    if ((u64)(size - 1) >= (u64)(TF_PAGE_THRESHOLD - 1)) return 0;
    uintptr_t cur = (uintptr_t)arena->cursor;
    uintptr_t aligned = align > 1 ? ((cur + (uintptr_t)(align - 1)) & ~(uintptr_t)(align - 1)) : cur;
    uintptr_t next = aligned + (uintptr_t)size;
    if (__builtin_expect(next <= (uintptr_t)arena->end, 1)) {
        u8 *p = align > 1 ? (arena->cursor + (aligned - cur)) : arena->cursor;
        arena->cursor = p + size;
        return p;
    }
    return 0;
}

static inline void *arena_try_bump(TfArena *arena, u64 size, u64 align) {
    if (align == 0) align = 1;
    if (align > ARENA_ALIGNMENT || (align & (align - 1)) != 0) return 0;
    return arena_try_bump_known(arena, size, align);
}
#endif

static __attribute__((noinline)) void *arena_alloc_slow(TfArena *arena, const void *data, u64 size, u64 align, int zero) {
    _Alignas(ARENA_ALIGNMENT) static const u8 empty = 0;
    if (!arena) return 0;
    if (align == 0) align = 1;
    if (align > ARENA_ALIGNMENT || (align & (align - 1)) != 0) return 0;
    if (!size) {
        if (!arena_ready(arena)) return 0;
        trace_event(3, arena->id, arena->id, (uintptr_t)&empty, 0);
        if (hook_active()) fire_slow(3, arena->id, 0, (uintptr_t)&empty);
        return (void *)&empty;
    }
    if (size >= (1ull << 62)) return 0;
    if (!arena_limit_allows(arena, size)) return 0;
    TfArenaChunk *fresh = 0;
    int fresh_zeroed = 0;
    u64 pad = 0;
    u64 needed = 0;
    int force_page_chunk = !zero && size >= TF_PAGE_THRESHOLD && align <= ARENA_ALIGNMENT
        && (((u64)(uintptr_t)arena->cursor) & (tf_rt_page_size() - 1u)) != 0;
    if (force_page_chunk || !arena_fits(arena, size, align, &pad, &needed)) {
        if (!arena_ready(arena)) return 0;
        // The main arena's create hook may have allocated in it.
        force_page_chunk = !zero && size >= TF_PAGE_THRESHOLD && align <= ARENA_ALIGNMENT
            && (((u64)(uintptr_t)arena->cursor) & (tf_rt_page_size() - 1u)) != 0;
        if (force_page_chunk || !arena_fits(arena, size, align, &pad, &needed)) {
            if (!arena_refill(arena, size, align, zero, &fresh_zeroed)) return 0;
            fresh = arena->chunk;
            pad = 0;
            needed = size;
        }
    }
    u8 *destination = arena->cursor + pad;
    arena->cursor = destination + size;
    if (arena->limited) arena->used += size;
    if (data) {
        runtime_copy(size);
        memcpy(destination, data, size);
    } else if (zero && !fresh_zeroed) {
        memset(destination, 0, size);
    }
    // A hook can allocate in the main arena. Commit this allocation's
    // cursor and bytes before exposing the new chunk to the hook.
    u64 fresh_cap = fresh ? tf_chunk_cap(fresh) : 0;
    if (fresh) trace_event(0, fresh->id, arena->id, (uintptr_t)fresh->bytes, fresh_cap);
    trace_event(3, arena->id, arena->id, (uintptr_t)destination, size);
    if (fresh) fire(0, fresh->id, fresh_cap, (uintptr_t)fresh->bytes);
    if (hook_active() && (!tf_panicking || tf_in_unwind)) fire_slow(3, arena->id, size, (uintptr_t)destination);
    return destination;
}

void *tf_arena_alloc(TfArena *arena, u64 size, u64 align) {
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump(arena, size, align);
    if (__builtin_expect(p != 0, 1)) return memset(p, 0, size);
#endif
    return arena_alloc_slow(arena, 0, size, align, 1);
}

void *tf_arena_box(TfArena *arena, const void *data, u64 size, u64 align) {
#if !TF_HAS_MEM_OBS && !TF_PROFILE_COPIES && !TF_CPU_PROFILE
    // emit_arena_box already inlines the fast bump path for 0 < size < 65536;
    // avoid re-checking arena_try_bump on every refill/empty-arena miss.
    return arena_alloc_slow(arena, data, size, align, 1);
#else
    TF_FFI_ENTER(FFI_ARENA_BOX);
    void *p = arena_alloc_slow(arena, data, size, align, 1);
    TF_FFI_EXIT();
    return p;
#endif
}

void *tf_arena_copy(TfArena *arena, const void *data, u64 bytes, u64 align) {
#if !TF_HAS_MEM_OBS && !TF_PROFILE_COPIES && !TF_CPU_PROFILE
    if (__builtin_expect(data != 0, 1)) {
        void *p = arena_try_bump(arena, bytes, align);
        if (__builtin_expect(p != 0, 1)) return memcpy(p, data, bytes);
    }
    return arena_alloc_slow(arena, data, bytes, align, 1);
#else
    TF_FFI_ENTER(FFI_ARENA_COPY);
    void *p = arena_alloc_slow(arena, data, bytes, align, 1);
    TF_FFI_EXIT();
    return p;
#endif
}

void *tf_buf_reserve(TfArena *arena, u64 bytes, u64 align) {
    if (!arena) return heap_block(bytes, 0);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump(arena, bytes, align);
    if (__builtin_expect(p != 0, 1)) return p;
#endif
    return arena_alloc_slow(arena, 0, bytes, align, 0);
}

void *tf_buf_raw_bytes(TfArena *arena, u64 bytes, u64 align) {
    if (!arena) return tf_alloc(bytes);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump(arena, bytes, align);
    if (__builtin_expect(p != 0, 1)) return p;
#endif
    return arena_alloc_slow(arena, 0, bytes, align, 0);
}

void *tf_buf_alloc(TfArena *arena, u64 bytes, u64 align) {
    if (!arena) return tf_alloc(bytes);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump(arena, bytes, align);
    if (__builtin_expect(p != 0, 1)) return memset(p, 0, bytes);
#endif
    return arena_alloc_slow(arena, 0, bytes, align, 1);
}

// Compile-time align-1 and align-8 specialized entry points (skip runtime align validation).
void *tf_buf_reserve_1(TfArena *arena, u64 bytes) {
    if (!arena) return heap_block(bytes, 0);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump_known(arena, bytes, 1);
    if (__builtin_expect(p != 0, 1)) return p;
#endif
    return arena_alloc_slow(arena, 0, bytes, 1, 0);
}

// Slow-only entry point for inlined local-arena BufReserve/BufRawBytes misses.
void *tf_buf_reserve_slow(TfArena *arena, u64 bytes, u64 align) {
    return arena_alloc_slow(arena, 0, bytes, align, 0);
}

void *tf_buf_reserve_8(TfArena *arena, u64 bytes) {
    if (!arena) return heap_block(bytes, 0);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump_known(arena, bytes, 8);
    if (__builtin_expect(p != 0, 1)) return p;
#endif
    return arena_alloc_slow(arena, 0, bytes, 8, 0);
}

void *tf_buf_raw_bytes_1(TfArena *arena, u64 bytes) {
    if (!arena) return tf_alloc(bytes);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump_known(arena, bytes, 1);
    if (__builtin_expect(p != 0, 1)) return p;
#endif
    return arena_alloc_slow(arena, 0, bytes, 1, 0);
}

void *tf_buf_alloc_1(TfArena *arena, u64 bytes) {
    if (!arena) return tf_alloc(bytes);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump_known(arena, bytes, 1);
    if (__builtin_expect(p != 0, 1)) return memset(p, 0, bytes);
#endif
    return arena_alloc_slow(arena, 0, bytes, 1, 1);
}

void *tf_buf_alloc_8(TfArena *arena, u64 bytes) {
    if (!arena) return tf_alloc(bytes);
#if !TF_HAS_MEM_OBS && !TF_CPU_PROFILE
    void *p = arena_try_bump_known(arena, bytes, 8);
    if (__builtin_expect(p != 0, 1)) return memset(p, 0, bytes);
#endif
    return arena_alloc_slow(arena, 0, bytes, 8, 1);
}

void *tf_arena_copy_1(TfArena *arena, const void *data, u64 bytes) {
#if !TF_HAS_MEM_OBS && !TF_PROFILE_COPIES && !TF_CPU_PROFILE
    if (__builtin_expect(data != 0, 1)) {
        void *p = arena_try_bump_known(arena, bytes, 1);
        if (__builtin_expect(p != 0, 1)) return memcpy(p, data, bytes);
    }
    return arena_alloc_slow(arena, data, bytes, 1, 1);
#else
    return tf_arena_copy(arena, data, bytes, 1);
#endif
}

void *tf_arena_copy_8(TfArena *arena, const void *data, u64 bytes) {
#if !TF_HAS_MEM_OBS && !TF_PROFILE_COPIES && !TF_CPU_PROFILE
    if (__builtin_expect(data != 0, 1)) {
        void *p = arena_try_bump_known(arena, bytes, 8);
        if (__builtin_expect(p != 0, 1)) return memcpy(p, data, bytes);
    }
    return arena_alloc_slow(arena, data, bytes, 8, 1);
#else
    return tf_arena_copy(arena, data, bytes, 8);
#endif
}

// The link to the older chunk that holds only the buffer at `old`, or null when
// it isn't among the `steps` chunks before the newest.
static TfArenaChunk **arena_buffer_chunk(TfArena *arena, const void *old, u64 reserved, u64 steps) {
    if (!arena->chunk) return 0;
    TfArenaChunk **link = &arena->chunk->previous;
    for (; *link && steps; --steps) {
        TfArenaChunk *chunk = *link;
        if (chunk->bytes == old) return chunk->used == reserved ? link : 0;
        link = &chunk->previous;
    }
    return 0;
}

// Reports a chunk's release. It fires at most once for each chunk: a hook that
// panics leaves the chunk attached for the arena's close.
static void arena_report_free(TfArenaChunk *chunk, u64 arena_id) {
#if TF_HAS_MEM_OBS
    u64 id = chunk->id;
    if (!id) return;
    u64 capacity = tf_chunk_cap(chunk);
    uintptr_t address = (uintptr_t)chunk->bytes;
    chunk->id = 0;
    trace_event(1, id, arena_id, address, capacity);
    fire(1, id, capacity, address);
#else
    (void)chunk;
    (void)arena_id;
#endif
}

// Releases the storage that a buffer has just moved out of. No view of it can
// be live, as when a heap buffer grows. Report the release first: the hook can
// panic, which leaves the chunk attached for the arena's close.
static void arena_release_moved(TfArena *arena, const void *old, u64 reserved) {
    u64 min_reclaim = (arena == &tf_main_arena) ? TF_MAIN_MMAP_THRESHOLD : TF_PAGE_THRESHOLD;
    if (reserved < min_reclaim) return;
    // Bounded by the buffer's size, so many small chunks can't make growth slow.
    TfArenaChunk **link = arena_buffer_chunk(arena, old, reserved, reserved / 64);
    if (!link) return;
    arena_report_free(*link, arena->id);
#if TF_HAS_MEM_OBS
    // The hook can attach any number of chunks to this arena.
    link = arena_buffer_chunk(arena, old, reserved, UINT64_MAX);
    if (!link) return;
#endif
    TfArenaChunk *chunk = *link;
    u64 charged = chunk->charged;
    *link = chunk->previous;
#if TF_PROFILE_ARENA_CHUNKS
    --arena->chunk->live;
#endif
    tf_release_arena_chunk(chunk);
    if (charged) tf_mem_unaccount(charged);
}

static __attribute__((noinline)) void *buf_grow_slow(TfArena *arena, void *old, u64 keep, u64 reserved, u64 bytes, u64 align) {
    // Bounded (or instrumented) tip extension still tries in-place growth first.
    if (reserved > 0 && bytes > reserved && bytes < (1ull << 62) && arena->chunk && arena->cursor) {
        uintptr_t old_addr = (uintptr_t)old;
        uintptr_t base_addr = (uintptr_t)arena->chunk->bytes;
        uintptr_t cur_addr = (uintptr_t)arena->cursor;
        uintptr_t end_addr = base_addr + (uintptr_t)tf_chunk_cap(arena->chunk);
        u64 extra = bytes - reserved;
        if (old_addr >= base_addr && old_addr <= cur_addr
                && (u64)(cur_addr - old_addr) == reserved && extra <= (u64)(end_addr - cur_addr)) {
            if (!arena_limit_allows(arena, extra)) return 0;
            arena->cursor += extra;
            if (arena->limited) arena->used += extra;
            trace_event(3, arena->id, arena->id, cur_addr, extra);
            if (hook_active() && (!tf_panicking || tf_in_unwind)) fire_slow(3, arena->id, extra, cur_addr);
            return old;
        }
    }
    void *fresh = arena_alloc_slow(arena, 0, bytes, align, 0);
    if (!fresh) return 0;
    if (keep) {
        runtime_copy(keep);
        memcpy(fresh, old, keep);
    }
#if !TF_HAS_MEM_OBS
    arena_release_moved(arena, old, reserved);
#endif
    return fresh;
}

void *tf_buf_grow(TfArena *arena, void *old, u64 keep, u64 reserved, u64 bytes, u64 align) {
    if (!arena) return tf_grow(old, keep, bytes);
#if !TF_HAS_MEM_OBS
    // Leaf in-place tip-extension fast path for unlimited active arenas.
    if (__builtin_expect(reserved != 0 && bytes > reserved && bytes < (1ull << 62) && arena->end != 0, 1)) {
        uintptr_t old_addr = (uintptr_t)old;
        uintptr_t cur_addr = (uintptr_t)arena->cursor;
        uintptr_t end_addr = (uintptr_t)arena->end;
        uintptr_t base_addr = (uintptr_t)arena->chunk->bytes;
        u64 extra = bytes - reserved;
        if (old_addr >= base_addr && old_addr <= cur_addr
                && (u64)(cur_addr - old_addr) == reserved && extra <= (u64)(end_addr - cur_addr)) {
            arena->cursor = (u8 *)old + bytes;
            return old;
        }
    }
#endif
    return buf_grow_slow(arena, old, keep, reserved, bytes, align);
}

// Releases what `tf_buf_grow` moved a buffer out of, once the buffer points at
// `fresh`. The hook can panic, and unwinding then drops the buffer. Without
// hooks, `tf_buf_grow` has already released it.
void tf_buf_moved(TfArena *arena, void *old, const void *fresh, u64 reserved) {
#if TF_HAS_MEM_OBS
    if (!old || old == fresh) return;
    if (arena) arena_release_moved(arena, old, reserved);
    else tf_free(old);
#else
    (void)arena;
    (void)old;
    (void)fresh;
    (void)reserved;
#endif
}

#if !TF_HAS_MEM_OBS
static int arena_try_cache_large(TfArenaChunk *chunk, int limit_active) {
    if (!limit_active && !chunk->charged && (chunk->capacity & TF_CHUNK_MMAP)
            && tf_chunk_cap(chunk) >= TF_MAIN_MMAP_THRESHOLD
            && tf_chunk_cap(chunk) <= ARENA_LARGE_CACHE_MAX) {
        if (arena_large_cache) tf_release_arena_chunk(arena_large_cache);
        chunk->previous = 0;
        arena_large_cache = chunk;
        return 1;
    }
    return 0;
}

static void arena_release_or_cache_large(TfArenaChunk *chunk) {
    u64 charged = chunk->charged;
    int limit_active = atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire);
    if (__builtin_expect(limit_active, 0) && (arena_chunk_cache || arena_large_cache)) {
        arena_cache_drain();
    }
    if (arena_try_cache_large(chunk, limit_active)) return;
    tf_release_arena_chunk(chunk);
    if (charged) tf_mem_unaccount(charged);
}
#endif

// Releases a dropped buffer's backing chunk when it owns a dedicated mmap
// arena chunk (such as temporary buffers allocated in the thread arena).
u8 tf_buf_free(TfArena *arena, void *ptr, u64 reserved) {
    if (!ptr) return 1;
    if (!arena) return tf_free(ptr);
#if !TF_HAS_MEM_OBS
    u64 min_reclaim = (arena == &tf_main_arena) ? TF_MAIN_MMAP_THRESHOLD : TF_PAGE_THRESHOLD;
    if (reserved < min_reclaim || !arena->chunk) return 1;
    if (arena->chunk->bytes == ptr
            && (u64)((u8 *)arena->cursor - (u8 *)ptr) == reserved) {
        TfArenaChunk *chunk = arena->chunk;
        TfArenaChunk *prev = chunk->previous;
#if TF_PROFILE_ARENA_CHUNKS
        u64 live = chunk->live;
        u64 peak = chunk->peak;
#endif
        arena->chunk = prev;
        if (prev) {
            arena_set_active(arena, (u8 *)prev->bytes + prev->used, prev);
#if TF_PROFILE_ARENA_CHUNKS
            prev->live = live > 0 ? live - 1 : 0;
            if (peak > prev->peak) prev->peak = peak;
#endif
        } else {
            arena_set_active(arena, 0, 0);
#if TF_PROFILE_ARENA_CHUNKS
            // Under !TF_HAS_MEM_OBS, `arena->id` is unused; preserve the peak
            // across an empty chunk list until the next attach or close.
            if (peak > arena->id) arena->id = peak;
#endif
        }
        arena_release_or_cache_large(chunk);
        return 1;
    }
    TfArenaChunk **link = arena_buffer_chunk(arena, ptr, reserved, reserved / 64);
    if (link) {
        TfArenaChunk *chunk = *link;
        *link = chunk->previous;
#if TF_PROFILE_ARENA_CHUNKS
        if (arena->chunk->live > 0) --arena->chunk->live;
#endif
        arena_release_or_cache_large(chunk);
    }
#else
    (void)reserved;
#endif
    return 1;
}

static __attribute__((noinline)) void arena_close(TfArena *arena, int notify) {
    u64 id = arena->id;
    if (!id && !arena->chunk) return;
    // A nested terminal exit can drain the remaining chain without callbacks.
    if (!id) notify = 0;
    if (id && arena != &tf_main_arena) trace_scope_close(id);
    arena->id = 0;
    arena->cursor = 0;
    arena->end = 0;
    if (!notify || (!hook_active() && !TF_PROFILE_TRACE)) {
#if !TF_HAS_MEM_OBS
        int limit_active = atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire);
        if (__builtin_expect(limit_active, 0) && (arena_chunk_cache || arena_large_cache)) {
            arena_cache_drain();
        }
        int cached_large = 0;
#endif
        while (arena->chunk) {
            TfArenaChunk *chunk = arena->chunk;
            arena->chunk = chunk->previous;
            u64 charged = chunk->charged;
#if !TF_HAS_MEM_OBS
            if (!limit_active && !charged && chunk->capacity == ARENA_ALIGNMENT
                    && arena_chunk_cache_count < ARENA_CHUNK_CACHE_MAX) {
                chunk->previous = arena_chunk_cache;
                arena_chunk_cache = chunk;
                arena_chunk_cache_count++;
                continue;
            }
            if (!cached_large && arena_try_cache_large(chunk, limit_active)) {
                cached_large = 1;
                continue;
            }
#endif
            tf_release_arena_chunk(chunk);
            if (charged) tf_mem_unaccount(charged);
        }
        return;
    }
    u64 total = 0;
    u64 was_panicking = tf_panicking;
    TfArena *prev_closing = tf_rt_priv.closing_arena;
    tf_rt_priv.closing_arena = arena;
    while (arena->chunk) {
        TfArenaChunk *chunk = arena->chunk;
        arena->chunk = chunk->previous;
        u64 chunk_id = chunk->id;
        u64 capacity = tf_chunk_cap(chunk);
        u64 charged = chunk->charged;
        total += capacity;
        uintptr_t address = (uintptr_t)chunk->bytes;
        // A chunk without an ID was reported by a growth that unwound.
        if (chunk_id) trace_event(1, chunk_id, id, address, capacity);
        tf_release_arena_chunk(chunk);
        if (charged) tf_mem_unaccount(charged);
        if (chunk_id && (was_panicking || !tf_panicking)) fire(1, chunk_id, capacity, address);
    }
    tf_rt_priv.closing_arena = prev_closing;
    trace_event(5, id, id, 0, total);
    if (was_panicking || !tf_panicking) fire(5, id, total, 0);
}

void tf_arena_close(TfArena *arena) {
#if !TF_HAS_MEM_OBS && !TF_PROFILE_ARENA_CHUNKS && !TF_CPU_PROFILE
    TfArenaChunk *chunk = arena->chunk;
    if (!chunk) {
        arena->id = 0;
        arena->cursor = 0;
        arena->end = 0;
        return;
    }
    if (__builtin_expect(!chunk->previous && chunk->capacity == ARENA_ALIGNMENT && !chunk->charged, 1)) {
        int limit_active = atomic_load_explicit(&tf_mem_limit_active, memory_order_acquire);
        if (__builtin_expect(!limit_active && arena_chunk_cache_count < ARENA_CHUNK_CACHE_MAX, 1)) {
            arena->id = 0;
            arena->cursor = 0;
            arena->end = 0;
            arena->chunk = 0;
            chunk->previous = arena_chunk_cache;
            arena_chunk_cache = chunk;
            arena_chunk_cache_count++;
            return;
        }
    }
    arena_close(arena, 1);
#else
    TF_FFI_ENTER(FFI_ARENA_CLOSE);
#if TF_PROFILE_ARENA_CHUNKS
    int thread_arena = arena == &tf_main_arena;
    u64 peak = arena->chunk ? arena->chunk->peak : 0;
#if !TF_HAS_MEM_OBS
    if (!arena->chunk && arena->id > peak) peak = arena->id;
#endif
    if (!thread_arena || arena->chunk || peak > 0) {
        arena_profile_record(arena_profile_site(thread_arena), peak);
    }
#endif
    arena_close(arena, 1);
    TF_FFI_EXIT();
#endif
}

static void tf_thread_arena_close(void) {
    main_arena_closed = 1;
    tf_alloc_site = UINT64_MAX;
    u64 unwinding = tf_in_unwind;
    u64 pending = tf_panicking;
    if (pending) {
        // Match an unwind rung: callback calls can finish, but a second
        // panic still takes the fatal path.
        tf_in_unwind = 1;
        tf_panicking = 0;
    }
    tf_arena_close(&tf_main_arena);
    trace_scope_clear();
#if !TF_HAS_MEM_OBS
    arena_cache_drain();
#endif
    if (pending) tf_panicking = pending;
    tf_in_unwind = unwinding;
}

void tf_main_arena_close(void) {
    tf_thread_arena_close();
    trace_finish(1);
    profile_finish();
}

// Owned and scoped OS threads (docs/RUNTIME.md §2, §3, §5).
// The trampoline calls `fn`, the thread function's code address.
typedef void (*tf_tramp_fn)(void *tls, void *arg, void *ret, void *fn);

typedef struct TfThread TfThread;
struct TfThread {
    pthread_t tid;
    tf_tramp_fn tramp;
    void *fn;
    u64 arg_size;
    u64 ret_size;
    u64 panicked;
    u64 panic_code;
    TfThread **prev_link;
    u64 charged;
    TfThread *next;
    u8 payload[];
};
_Static_assert(sizeof(TfThread) == 80, "TfThread size must match interpreter accounting");

static u64 thread_ret_offset(u64 arg_size) {
    return (arg_size + 7ull) & ~7ull;
}

static void *tf_thread_start(void *raw) {
    TfThread *t = (TfThread *)raw;
    tf_stack_guard_install(0);
    tf_stack_limit = 0;
    tf_boundary = (u64)(uintptr_t)__builtin_frame_address(0);
    tf_panicking = 0;
    tf_panic_code = 0;
    tf_alloc_site = UINT64_MAX;
    tf_in_unwind = 0;
    tf_in_report = 0;
    u8 *arg_ptr = t->payload;
    u8 *ret_ptr = t->payload + thread_ret_offset(t->arg_size);
    t->tramp(&tf_tls, arg_ptr, ret_ptr, t->fn);
    tf_thread_arena_close();
    if (tf_panicking) {
        t->panicked = 1;
        t->panic_code = tf_panic_code;
    }
    tf_stack_guard_teardown();
    return 0;
}

static void *tf_thread_spawn(tf_tramp_fn tramp, void *fn, const void *arg, u64 arg_size, u64 ret_size, u64 stack_size) {
    size_t stack = TF_MAIN_STACK_SIZE;
    if (stack_size != 0) {
        if (stack_size < TF_MIN_STACK_SIZE || stack_size >= (1ull << 62)) return 0;
        long sys_page = sysconf(_SC_PAGESIZE);
        u64 page = sys_page > 0 ? (u64)sys_page : 16384ull;
        u64 rounded = (stack_size + page - 1) & ~(page - 1);
        if (rounded < stack_size || rounded > (u64)SIZE_MAX) return 0;
        stack = (size_t)rounded;
    }
    const u64 *fn_obj = (const u64 *)fn;
    u64 fn_hdr = fn_obj[0];
    u64 fn_size = (fn_hdr & 1ull) ? fn_obj[1] : 0ull;
    u64 ret_off = thread_ret_offset(arg_size);
    u64 fn_off = ret_off + thread_ret_offset(ret_size);
    u64 total = fn_size ? (sizeof(TfThread) + fn_off + fn_size) : (sizeof(TfThread) + ret_off + ret_size);
    if (total < sizeof(TfThread) || total >= (1ull << 62)) return 0;
    u64 charge = 0;
    if (!tf_mem_try_charge(total, &charge)) return 0;
    TfThread *t = (TfThread *)calloc(1, total);
    if (!t) goto fail_no_free;
    t->charged = charge;
    t->tramp = tramp;
    t->arg_size = arg_size;
    t->ret_size = ret_size;
    if (arg_size) {
        runtime_copy(arg_size);
        memcpy(t->payload, arg, arg_size);
    }
    if (fn_size) {
        runtime_copy(fn_size);
        memcpy(t->payload + fn_off, fn, fn_size);
        t->fn = (void *)((uintptr_t)(t->payload + fn_off) | 1ull);
    } else {
        t->fn = (void *)(uintptr_t)(fn_hdr & ~3ull);
    }
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) goto fail;
    if (pthread_attr_setstacksize(&attr, stack) != 0) {
        pthread_attr_destroy(&attr);
        goto fail;
    }
    int rc = pthread_create(&t->tid, &attr, tf_thread_start, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) goto fail;
    return t;
fail:
    free(t);
fail_no_free:
    if (charge) tf_mem_unaccount(charge);
    return 0;
}

void *tf_scope_spawn(void **scope_head, tf_tramp_fn tramp, void *fn,
        const void *arg, u64 arg_size, u64 ret_size, u64 stack_size) {
    TfThread *t = (TfThread *)tf_thread_spawn(tramp, fn, arg, arg_size, ret_size, stack_size);
    if (!t) return 0;
    TfThread **head_ptr = (TfThread **)scope_head;
    TfThread *first = *head_ptr;
    t->next = first;
    t->prev_link = head_ptr;
    if (first) first->prev_link = &t->next;
    *head_ptr = t;
    return t;
}

u64 tf_scope_join(void *raw, void *ret_out) {
    TfThread *t = (TfThread *)raw;
    pthread_join(t->tid, 0);
    u64 result = 0;
    u64 charge = t->charged;
    if (t->panicked) {
        result = t->panic_code + 1;
    } else if (t->ret_size) {
        runtime_copy(t->ret_size);
        memcpy(ret_out, t->payload + thread_ret_offset(t->arg_size), t->ret_size);
    }
    if (t->prev_link) {
        *(t->prev_link) = t->next;
        if (t->next) t->next->prev_link = t->prev_link;
    }
    free(t);
    if (charge) tf_mem_unaccount(charge);
    return result;
}

void tf_scope_join_all(void *raw_head) {
    TfThread *cur = (TfThread *)raw_head;
    while (cur) {
        TfThread *next = cur->next;
        u64 charge = cur->charged;
        pthread_join(cur->tid, 0);
        free(cur);
        if (charge) tf_mem_unaccount(charge);
        cur = next;
    }
}

void tf_panic1(u64 site, u64 msg_id, u64 code, u64 n);

// Bounded MPMC channels (docs/RUNTIME.md §4).
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t not_full;
    pthread_cond_t not_empty;
    _Atomic u64 refs;
    u64 cap;
    u64 elem_size;
    u64 head;
    u64 tail;
    u64 len;
    u64 closed;
    u64 charged;
    u8 buf[];
} TfChan;

void *tf_chan_open(u64 cap, u64 elem_size) {
    if (cap == 0) cap = 1;
    if (elem_size > 0 && cap > ((1ull << 62) - sizeof(TfChan)) / elem_size) return 0;
    u64 total = sizeof(TfChan) + cap * elem_size;
    u64 charge = 0;
    if (!tf_mem_try_charge(total, &charge)) return 0;
    TfChan *c = (TfChan *)calloc(1, total);
    if (!c) goto fail_no_free;
    c->charged = charge;
    if (pthread_mutex_init(&c->mu, 0) != 0) goto fail_free;
    if (pthread_cond_init(&c->not_full, 0) != 0) goto fail_mu;
    if (pthread_cond_init(&c->not_empty, 0) != 0) goto fail_cond;
    atomic_init(&c->refs, 1);
    c->cap = cap;
    c->elem_size = elem_size;
    return c;
fail_cond:
    pthread_cond_destroy(&c->not_full);
fail_mu:
    pthread_mutex_destroy(&c->mu);
fail_free:
    free(c);
fail_no_free:
    if (charge) tf_mem_unaccount(charge);
    return 0;
}

void *tf_chan_clone(void *raw) {
    TfChan *c = (TfChan *)raw;
    atomic_fetch_add_explicit(&c->refs, 1, memory_order_relaxed);
    return c;
}

// Returns 0 on success (value moved into queue), 1 if closed (caller keeps value).
u64 tf_chan_send(void *raw, const void *val) {
    TfChan *c = (TfChan *)raw;
    pthread_mutex_lock(&c->mu);
    while (!c->closed && c->len == c->cap) {
        pthread_cond_wait(&c->not_full, &c->mu);
    }
    if (c->closed) {
        pthread_mutex_unlock(&c->mu);
        return 1;
    }
    if (c->elem_size > 0) {
        runtime_copy(c->elem_size);
        memcpy(c->buf + c->tail * c->elem_size, val, c->elem_size);
    }
    c->tail = (c->tail + 1) % c->cap;
    c->len++;
    pthread_cond_signal(&c->not_empty);
    pthread_mutex_unlock(&c->mu);
    return 0;
}

// Returns 1 on success (value copied to `out`), 0 if closed and empty.
u64 tf_chan_recv(void *raw, void *out) {
    TfChan *c = (TfChan *)raw;
    pthread_mutex_lock(&c->mu);
    while (!c->closed && c->len == 0) {
        pthread_cond_wait(&c->not_empty, &c->mu);
    }
    if (c->len == 0) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    if (c->elem_size > 0) {
        runtime_copy(c->elem_size);
        memcpy(out, c->buf + c->head * c->elem_size, c->elem_size);
    }
    c->head = (c->head + 1) % c->cap;
    c->len--;
    pthread_cond_signal(&c->not_full);
    pthread_mutex_unlock(&c->mu);
    return 1;
}

void tf_chan_close(void *raw) {
    TfChan *c = (TfChan *)raw;
    pthread_mutex_lock(&c->mu);
    c->closed = 1;
    pthread_cond_broadcast(&c->not_empty);
    pthread_cond_broadcast(&c->not_full);
    pthread_mutex_unlock(&c->mu);
}

void tf_chan_release(void *raw, u64 has_linear, u64 site, u64 msg_id, u64 code) {
    TfChan *c = (TfChan *)raw;
    if (atomic_fetch_sub_explicit(&c->refs, 1, memory_order_acq_rel) != 1) return;
    u64 rem = c->len;
    u64 charge = c->charged;
    pthread_cond_destroy(&c->not_empty);
    pthread_cond_destroy(&c->not_full);
    pthread_mutex_destroy(&c->mu);
    free(c);
    if (charge) tf_mem_unaccount(charge);
    if (has_linear && rem > 0) tf_panic1(site, msg_id, code, rem);
}

// Inline 4-byte-lock mutexes with poisoning (docs/RUNTIME.md §4).
typedef struct {
    TfLock lock;
    uint32_t poisoned;
} TfMutexHdr;
_Static_assert(sizeof(TfMutexHdr) == 8, "TfMutexHdr size");
_Static_assert(offsetof(TfMutexHdr, poisoned) == 4, "TfMutexHdr.poisoned offset");

u64 tf_mutex_lock(void *raw) {
    TfMutexHdr *m = (TfMutexHdr *)raw;
    tf_lock(&m->lock);
    if (m->poisoned) {
        tf_unlock(&m->lock);
        return 1;
    }
    return 0;
}

void tf_mutex_unlock(void *raw) {
    TfMutexHdr *m = (TfMutexHdr *)raw;
    if (tf_in_unwind || tf_panicking) m->poisoned = 1;
    tf_unlock(&m->lock);
}

// The report being rendered (docs/RUNTIME.md).
#define TEXT_CAP 65536
static u8 text[TEXT_CAP];
static u64 text_len = 0;

static void tput(const u8 *ptr, u64 len) {
    while (len > 0 && text_len < TEXT_CAP) {
        text[text_len++] = *ptr++;
        len--;
    }
}

static void tstr(const char *s) { tput((const u8 *)s, strlen(s)); }

static void tdec(u64 value) {
    u8 digits[24];
    u8 *end = digits + sizeof digits;
    u8 *p = end;
    do {
        *--p = (u8)('0' + value % 10);
        value /= 10;
    } while (value);
    tput(p, (u64)(end - p));
}

static void tflush(void) { tf_write_all(2, text, text_len); }

static u64 digits(u64 value) {
    u64 count = 1;
    while (value >= 10) {
        value /= 10;
        count++;
    }
    return count;
}

static void tspaces(u64 count) {
    while (count-- > 0) tstr(" ");
}

static void tstyle(const char *code) {
    if (tf_color) tstr(code);
}

static void tgutter(u64 line, u64 width) {
    tstyle("\x1b[1;34m");
    if (line == 0) {
        tspaces(width);
    } else {
        tspaces(width - digits(line));
        tdec(line);
    }
    tstr(" |");
    tstyle("\x1b[0m");
}

// Expands a message template with hole bytes 1..3 (n, m, k) and 4 (msg).
static void texpand(const u8 *tpl, u64 len, u64 n, u64 m, u64 k, const u8 *msg, u64 msg_len,
                    int n_signed) {
    u64 from = 0;
    for (u64 i = 0; i < len; i++) {
        u8 b = tpl[i];
        if (b == 0 || b > 4) continue;
        tput(tpl + from, i - from);
        if (b == 4) {
            tput(msg, msg_len);
        } else {
            u64 value = b == 1 ? n : b == 2 ? m : k;
            if (b == 1 && n_signed && value >> 63) {
                tstr("-");
                value = 0 - value;
            }
            tdec(value);
        }
        from = i + 1;
    }
    tput(tpl + from, len - from);
}

// Renders a panic diagnostic from the compact source-site table, matching
// `compiler/src/diagnostics/render.tin` byte for byte.
static void render_site(u64 site_idx, u64 msg_id, u64 n, u64 m, u64 k, const u8 *msg, u64 msg_len) {
    text_len = 0;
    // Bit 7 says that `n` is an `i64`.
    int n_signed = (msg_id >> 7) & 1;
    msg_id &= 127;
    u64 base = site_idx * tf_site_stride;
    uint32_t w0 = tf_site_table[base];
    uint32_t w1 = tf_site_table[base + 1];
    const tf_name *code = &tf_panic_codes[msg_id];
    const tf_name *tmpl = &tf_panic_msgs[msg_id];
    u64 file_idx = (w0 >> 6) & 0x3ffu;
    u64 lead = w0 & 0x3fu;
    u64 line = w1 >> 12;
    u64 col = w1 & 0xfffu;
    const u8 *fpath = tf_file_text + tf_file_offs[file_idx];
    u64 flen = tf_file_offs[file_idx + 1] - tf_file_offs[file_idx];

    tstyle("\x1b[1;31m");
    tstr("error[");
    tput(code->ptr, code->len);
    tstr("]");
    tstyle("\x1b[0m");
    tstyle("\x1b[1m");
    tstr(": ");
    texpand(tmpl->ptr, tmpl->len, n, m, k, msg, msg_len, n_signed);
    tstyle("\x1b[0m");
    tstr(" at ");
    tput(fpath, flen);
    tstr(":");
    tdec(line);
    tstr(":");
    tdec(col);
    tstr("\n");

    if (tf_site_stride < 3) return;
    uint32_t w2 = tf_site_table[base + 2];
    u64 line_idx = w2 >> 17;
    u64 indent = (w2 >> 9) & 0xffu;
    u64 caret = (w2 >> 1) & 0xffu;
    u64 multiline = w2 & 1u;

    u64 width = digits(line) + 1;
    tgutter(line, width);
    u64 lstart = tf_lines[line_idx];
    u64 llen = tf_lines[line_idx + 1] - lstart;
    if (lead > 0 || llen > 0) {
        tstr(" ");
        tspaces(lead);
        for (u64 i = 0; i < llen; i++) {
            u8 b = tf_line_text[lstart + i];
            if (b == '\t') {
                tstr("    ");
            } else {
                tput(&b, 1);
            }
        }
    }
    tstr("\n");

    tgutter(0, width);
    tstr(" ");
    tspaces(indent);
    tstyle("\x1b[1;31m");
    for (u64 i = 0; i < caret; i++) tstr("^");
    if (multiline) tstr("...");
    tstyle("\x1b[0m");
    tstr("\n");
}

// Stack traces (§7): frame 0 comes from the trap's source-site table;
// caller frames are walked from native frame pointers via DWARF 4.

// One std/stack Frame (48 bytes): function and file slices, line, column.
static void fill_frame(u8 *dst, u64 site_idx) {
    u64 base = site_idx * tf_site_stride;
    uint32_t w0 = tf_site_table[base];
    uint32_t w1 = tf_site_table[base + 1];
    u64 fn_idx = w0 >> 16;
    u64 file_idx = (w0 >> 6) & 0x3ffu;
    const u8 *fn_ptr = tf_fn_name_text + tf_fn_name_offs[fn_idx];
    u64 fn_len = tf_fn_name_offs[fn_idx + 1] - tf_fn_name_offs[fn_idx];
    const u8 *file_ptr = tf_file_text + tf_file_offs[file_idx];
    u64 file_len = tf_file_offs[file_idx + 1] - tf_file_offs[file_idx];
    memset(dst, 0, 48);
    put64(dst, (u64)fn_ptr);
    put64(dst + 8, fn_len);
    put64(dst + 16, (u64)file_ptr);
    put64(dst + 24, file_len);
    put64(dst + 32, w1 >> 12);
    put64(dst + 40, w1 & 0xfffu);
}

static void fill_unknown_frame(u8 *dst) {
    static const u8 unk[] = "<unknown>";
    memset(dst, 0, 48);
    put64(dst, (u64)(uintptr_t)unk);
    put64(dst + 8, sizeof(unk) - 1);
    put64(dst + 16, (u64)(uintptr_t)unk);
    put64(dst + 24, sizeof(unk) - 1);
}

static void tslice(const u8 *slice) { tput((const u8 *)get64(slice), get64(slice + 8)); }

static void tframe(const u8 *frame, int first) {
    tstr(first ? "  in `" : "  called from `");
    tslice(frame);
    tstr("` at ");
    tslice(frame + 16);
    tstr(":");
    tdec(get64(frame + 32));
    tstr(":");
    tdec(get64(frame + 40));
    tstr("\n");
}

// Past head + tail frames, the middle ones collapse into one line.
static void trace(const u8 *frames, u64 n, u64 total_depth) {
    for (u64 i = 0; i < n; i++) {
        if (total_depth > tf_trace_head + tf_trace_tail && i == tf_trace_head) {
            tstr("  ... ");
            tdec(total_depth - tf_trace_head - tf_trace_tail);
            tstr(" more frames\n");
            i = n - tf_trace_tail;
        }
        tframe(frames + i * 48, i == 0);
    }
}

// Renders the header line for E0607 (native stack overflow) from frame 0.
static void render_stack_overflow(const u8 *frame0) {
    text_len = 0;
    const tf_name *code = &tf_panic_codes[9];
    const tf_name *tmpl = &tf_panic_msgs[9];
    const u8 *fpath = (const u8 *)get64(frame0 + 16);
    u64 flen = get64(frame0 + 24);
    u64 line = get64(frame0 + 32);
    u64 col = get64(frame0 + 40);

    tstyle("\x1b[1;31m");
    tstr("error[");
    tput(code->ptr, code->len);
    tstr("]");
    tstyle("\x1b[0m");
    tstyle("\x1b[1m");
    tstr(": ");
    tput(tmpl->ptr, tmpl->len);
    tstyle("\x1b[0m");
    tstr(" at ");
    tput(fpath, flen);
    tstr(":");
    tdec(line);
    tstr(":");
    tdec(col);
    tstr("\n");
}

static uint64_t eh_read_uleb(const uint8_t **p) {
    uint64_t r = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b = *(*p)++;
        r |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) break;
        shift += 7;
    }
    return r;
}

static uintptr_t eh_read_enc(const uint8_t **p, uint8_t enc) {
    if (enc == 0xffu) return 0;
    uintptr_t base = (uintptr_t)(*p);
    uintptr_t val = 0;
    switch (enc & 0x0fu) {
        case 0x00u: { uintptr_t v; memcpy(&v, *p, sizeof(v)); *p += sizeof(v); val = v; break; }
        case 0x01u: val = (uintptr_t)eh_read_uleb(p); break;
        case 0x03u: { uint32_t v; memcpy(&v, *p, 4); *p += 4; val = v; break; }
        case 0x04u: { uint64_t v; memcpy(&v, *p, 8); *p += 8; val = (uintptr_t)v; break; }
        case 0x0bu: { int32_t v; memcpy(&v, *p, 4); *p += 4; val = (uintptr_t)(intptr_t)v; break; }
        // Clang never emits another format for Tinfold code. Guessing would skip
        // a cleanup.
        default: abort();
    }
    if ((enc & 0x70u) == 0x10u) val += base;
    return val;
}

// Zero-cost Itanium/DWARF personality routine for Tinfold (system unwinder only).
// Every landing pad is either a cleanup (`action == 0`) or a catch-all
// recovery boundary (`action != 0`).
_Unwind_Reason_Code tf_personality(int version, _Unwind_Action actions,
        uint64_t exc_class, struct _Unwind_Exception *exc, struct _Unwind_Context *ctx) {
    (void)version;
    (void)exc_class;
    const uint8_t *lsda = (const uint8_t *)_Unwind_GetLanguageSpecificData(ctx);
    if (!lsda) return _URC_CONTINUE_UNWIND;

    uintptr_t func_start = _Unwind_GetRegionStart(ctx);
    uintptr_t ip = _Unwind_GetIP(ctx) - 1;
    uintptr_t ip_off = ip - func_start;

    const uint8_t *p = lsda;
    uint8_t lp_enc = *p++;
    uintptr_t lp_start = (lp_enc != 0xffu) ? eh_read_enc(&p, lp_enc) : func_start;
    uint8_t tt_enc = *p++;
    if (tt_enc != 0xffu) (void)eh_read_uleb(&p);
    uint8_t cs_enc = *p++;
    uint64_t cs_len = eh_read_uleb(&p);
    const uint8_t *cs_end = p + cs_len;

    while (p < cs_end) {
        uintptr_t start = eh_read_enc(&p, cs_enc);
        uintptr_t len = eh_read_enc(&p, cs_enc);
        uintptr_t lp = eh_read_enc(&p, cs_enc);
        uint64_t action = eh_read_uleb(&p);
        if (ip_off >= start && ip_off < start + len) {
            if (lp == 0) return _URC_CONTINUE_UNWIND;
            if (actions & _UA_SEARCH_PHASE) {
                return (action != 0) ? _URC_HANDLER_FOUND : _URC_CONTINUE_UNWIND;
            }
            if (actions & _UA_CLEANUP_PHASE) {
                _Unwind_SetGR(ctx, __builtin_eh_return_data_regno(0), (uintptr_t)exc);
                _Unwind_SetGR(ctx, __builtin_eh_return_data_regno(1), action ? 1 : 0);
                _Unwind_SetIP(ctx, lp_start + lp);
                return _URC_INSTALL_CONTEXT;
            }
        }
    }
    return _URC_CONTINUE_UNWIND;
}

static void drain_closing_arena(void) {
    TfArena *a = tf_rt_priv.closing_arena;
    if (!a) return;
    tf_rt_priv.closing_arena = NULL;
    while (a->chunk) {
        TfArenaChunk *chunk = a->chunk;
        a->chunk = chunk->previous;
        u64 charged = chunk->charged;
        tf_release_arena_chunk(chunk);
        if (charged) tf_mem_unaccount(charged);
    }
}

__attribute__((cold, noinline, noreturn)) static void tf_unwind_throw(void) {
#if TF_MEM_HOOKS
    tf_in_hook = 0;
#endif
#if TF_CPU_PROFILE
    tf_ffi_sym = 0;
#endif
    drain_closing_arena();
    tf_rt_priv.exc.exception_class = 0x54464f4c4450414eULL; // "TFOLDPAN"
    tf_rt_priv.exc.exception_cleanup = NULL;
    _Unwind_RaiseException(&tf_rt_priv.exc);
    // Unreachable when inside `@main` or `tf_thread_start`, fallback to exit(3).
    arena_close(&tf_main_arena, 0);
    trace_finish(0);
    profile_finish();
    exit(3);
}

// Hands the report to the custom reporter: code, site (file, line,
// column), text, frames. After an E0607 overflow, the guard page is already
// unprotected so the reporter runs with the 64 KiB reserve.
static void report(u64 code, u64 frames, tf_callback fn) {
    u8 rep[72];
    memset(rep, 0, sizeof rep);
    rep[0] = (u8)code;
    memcpy(rep + 8, tf_tls.panic_site, 32);
    put64(rep + 40, (u64)text);
    put64(rep + 48, text_len);
    put64(rep + 56, (u64)tf_pframes);
    put64(rep + 64, frames);
    u64 boundary = tf_boundary;
    tf_in_report = 1;
    tf_boundary = (u64)(uintptr_t)__builtin_frame_address(0);
    fn(&tf_tls, NULL, rep, default_arena());
    tf_boundary = boundary;
    tf_in_report = 0;
}

__attribute__((cold, noinline, noreturn)) static void panic_finish(u64 code, u64 frames, int locked) {
    if (tf_in_unwind || tf_in_report) {
        tflush();
        tf_write_all(2, tf_double_text, tf_double_len);
        drain_closing_arena();
        arena_close(&tf_main_arena, 0);
        trace_finish(0);
        profile_finish();
        if (locked) pthread_mutex_unlock(&report_lock);
        exit(3);
    }
    tf_panic_code = code;
    if (tf_frames_cap > 0) memcpy(tf_tls.panic_site, tf_pframes + 16, 32);
    else memset(tf_tls.panic_site, 0, 32);
    tf_callback rep_fn = atomic_load_explicit(&tf_reporter_state, memory_order_acquire);
    if (rep_fn) {
        report(code, frames, rep_fn);
    } else {
        tflush();
    }
    tf_panicking = 1;
    if (locked) pthread_mutex_unlock(&report_lock);
    if (tf_rt_priv.in_exit) {
        drain_closing_arena();
        arena_close(&tf_main_arena, 0);
        trace_finish(0);
        profile_finish();
        exit(3);
    }
    tf_unwind_throw();
}

// The trap: captures the trace, renders the report and reports it (stderr
// by default), then returns with `panicking` set so the unwind checks leave
// every frame up to the boundary. A panic while unwinding or reporting is a
// double panic: the reports go to stderr, then E0610, and the process exits 3.
// A bit of the template index, set for a check that `--prove-checks=audit` proved.
// The program ends there, so that nothing can recover from a wrong proof.
#define TF_WRONG_PROOF 64u

static __attribute__((noinline)) void panic_at(uintptr_t caller_fp, u64 site_idx, u64 msg_id,
                                               u64 code, u64 n, u64 m, u64 k,
                                               const u8 *msg, u64 msg_len) {
    int wrong_proof = (msg_id & TF_WRONG_PROOF) != 0;
    msg_id &= ~(u64)TF_WRONG_PROOF;
    int locked = !tf_in_report;
    if (locked) pthread_mutex_lock(&report_lock);
    // A reporter that panics: the buffer still holds the first report.
    if (tf_in_report) tflush();
    render_site(site_idx, msg_id, n, m, k, msg, msg_len);
    if (tf_frames_cap > 0) fill_frame(tf_pframes, site_idx);
    u64 skip = 0;
    if (tf_frames_cap > 0) {
        if (!tf_dwarf_has_debug_info()) {
            skip = 1;
        } else {
            u8 first_dwarf[48];
            if (tf_dwarf_walk_frames(caller_fp, tf_boundary, first_dwarf, 1, 0) > 0) {
                u64 d_len = get64(first_dwarf + 8);
                const u8 *d_ptr = (const u8 *)get64(first_dwarf);
                u64 f0_len = get64(tf_pframes + 8);
                const u8 *f0_ptr = (const u8 *)get64(tf_pframes);
                if (d_len == f0_len && memcmp(d_ptr, f0_ptr, f0_len) == 0) skip = 1;
            }
        }
    }
    u64 rest = tf_frames_cap > 1
        ? tf_dwarf_walk_frames(caller_fp, tf_boundary, tf_pframes + 48, tf_frames_cap - 1, skip)
        : 0;
    u64 total_depth = 1 + rest;
    u64 frames = total_depth < tf_frames_cap ? total_depth : tf_frames_cap;
    if (total_depth > tf_frames_cap && tf_frames_cap >= tf_trace_head + tf_trace_tail && tf_trace_tail > 0) {
        tf_dwarf_walk_frames(caller_fp, tf_boundary,
                             tf_pframes + (frames - tf_trace_tail) * 48,
                             tf_trace_tail, total_depth - 1 + skip - tf_trace_tail);
    }
    trace(tf_pframes, frames, total_depth);
    if (wrong_proof) {
        // Not through the buffer, which a long report can fill.
        static const u8 verdict[] = "compiler bug: this check was proved unnecessary, and it failed\n";
        tflush();
        tf_write_all(2, verdict, sizeof verdict - 1);
        abort();
    }
    panic_finish(code, frames, locked);
}

void tf_panic0(u64 site, u64 msg_id, u64 code) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, msg_id, code, 0, 0, 0, 0, 0);
}

void tf_panic1(u64 site, u64 msg_id, u64 code, u64 n) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, msg_id, code, n, 0, 0, 0, 0);
}

void tf_panic2(u64 site, u64 msg_id, u64 code, u64 n, u64 m) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, msg_id, code, n, m, 0, 0, 0);
}

void tf_panic3(u64 site, u64 msg_id, u64 code, u64 n, u64 m, u64 k) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, msg_id, code, n, m, k, 0, 0);
}

void tf_panic_packed0(u64 site, u64 descriptor) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, descriptor & 255, descriptor >> 8, 0, 0, 0, 0, 0);
}

void tf_panic_packed1(u64 site, u64 descriptor, u64 n) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, descriptor & 255, descriptor >> 8, n, 0, 0, 0, 0);
}

void tf_panic_packed2(u64 site, u64 descriptor, u64 n, u64 m) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, descriptor & 255, descriptor >> 8, n, m, 0, 0, 0);
}

void tf_panic_packed3(u64 site, u64 descriptor, u64 n, u64 m, u64 k) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, descriptor & 255, descriptor >> 8, n, m, k, 0, 0);
}

void tf_panic_msg(u64 site, const u8 *msg, u64 msg_len, u64 code) {
    panic_at((uintptr_t)__builtin_frame_address(0), site, 11, code, 0, 0, 0, msg, msg_len);
}

__attribute__((cold, noinline)) void tf_unwind_enter(void) {
    tf_panicking = 0;
    tf_in_unwind = 1;
}

__attribute__((cold, noinline)) void tf_unwind_leave(void) {
    tf_in_unwind = 0;
    tf_panicking = 1;
}

__attribute__((cold, noinline)) void tf_panic_caught(void) {
    tf_panicking = 0;
    tf_stack_guard_rearm();
}

static void write_dwarf_frame(u8 *dst, const TfDwarfFrame *f) {
    memset(dst, 0, 48);
    put64(dst, (u64)(uintptr_t)f->fn_ptr);
    put64(dst + 8, f->fn_len);
    put64(dst + 16, (u64)(uintptr_t)f->file_ptr);
    put64(dst + 24, f->file_len);
    put64(dst + 32, f->line);
    put64(dst + 40, f->column);
}

static u64 collect_fault_frames(u8 *out, u64 cap, u64 skip) {
    TfFaultPrefix prefix = {0};
    tf_fault_prefix(&prefix);
    u64 count = 0;

    for (u64 pi = 0; pi < prefix.count; pi++) {
        TfDwarfFrame resolved[64];
        uint32_t n = tf_dwarf_symbolize_pc(prefix.pcs[pi], resolved, 64);
        uint32_t avail = n < 64 ? n : 64;
        for (uint32_t i = 0; i < avail; i++) {
            if (skip > 0) {
                skip--;
                continue;
            }
            if (out && count < cap) {
                write_dwarf_frame(out + count * 48, &resolved[i]);
            }
            count++;
        }
    }

    u64 rem_cap = (out && count < cap) ? (cap - count) : 0;
    u8 *rem_out = (out && rem_cap > 0) ? (out + count * 48) : NULL;
    count += tf_dwarf_walk_frames(prefix.fp, tf_boundary, rem_out, rem_cap, skip);
    return count;
}

static void tf_panic_stack_from_fault(void) {
    int locked = !tf_in_report;
    if (locked) pthread_mutex_lock(&report_lock);
    if (tf_in_report) tflush();
    u64 total_depth = collect_fault_frames(tf_pframes, tf_frames_cap, 0);
    if (total_depth == 0) {
        if (tf_frames_cap > 0) fill_unknown_frame(tf_pframes);
        total_depth = 1;
    }
    u64 frames = total_depth < tf_frames_cap ? total_depth : tf_frames_cap;
    if (total_depth > tf_frames_cap && tf_frames_cap >= tf_trace_head + tf_trace_tail && tf_trace_tail > 0) {
        collect_fault_frames(tf_pframes + (frames - tf_trace_tail) * 48,
                             tf_trace_tail, total_depth - tf_trace_tail);
    }
    render_stack_overflow(tf_pframes);
    trace(tf_pframes, frames, total_depth);
    panic_finish(tf_stack_code, frames, locked);
}

void tf_panic_stack(void) {
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    int locked = !tf_in_report;
    if (locked) pthread_mutex_lock(&report_lock);
    if (tf_in_report) tflush();
    u64 total_depth = tf_dwarf_walk_frames(fp, tf_boundary, tf_pframes, tf_frames_cap, 0);
    if (total_depth == 0) {
        if (tf_frames_cap > 0) fill_unknown_frame(tf_pframes);
        total_depth = 1;
    }
    u64 frames = total_depth < tf_frames_cap ? total_depth : tf_frames_cap;
    if (total_depth > tf_frames_cap && tf_frames_cap >= tf_trace_head + tf_trace_tail && tf_trace_tail > 0) {
        tf_dwarf_walk_frames(fp, tf_boundary,
                             tf_pframes + (frames - tf_trace_tail) * 48,
                             tf_trace_tail, total_depth - tf_trace_tail);
    }
    render_stack_overflow(tf_pframes);
    trace(tf_pframes, frames, total_depth);
    panic_finish(tf_stack_code, frames, locked);
}

// Appends the frames of the caller of the function that called it to a
// VecBuffer[Frame] (addr, len, cap), up to its capacity; returns the depth.
u64 tf_stack_capture(u8 *buffer) {
    u8 *base = (u8 *)get64(buffer);
    u64 len = get64(buffer + 8);
    u64 room = get64(buffer + 16) - len;
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    u64 depth = tf_dwarf_walk_frames(fp, tf_boundary, base ? base + len * 48 : 0, room, 1);
    put64(buffer + 8, len + (depth < room ? depth : room));
    return depth;
}

// An accounted NUL-terminated copy (freed with `tf_rt_free`), or null.
static char *cstr(const u8 *ptr, u64 len) {
    char *s = tf_rt_malloc(len + 1);
    if (!s) return 0;
    if (len) memcpy(s, ptr, len);
    s[len] = 0;
    return s;
}

// An fd, or -1. Mode 0 reads, 1 truncates, 2 appends, 3 reads regular files only.
int64_t tf_open(const u8 *ptr, u64 len, u64 mode) {
    TF_FFI_ENTER(FFI_OPEN);
    char stack_path[512];
    char *path = stack_path;
    if (len < sizeof(stack_path)) {
        if (len) memcpy(path, ptr, len);
        path[len] = 0;
    } else {
        path = cstr(ptr, len);
        if (!path) { TF_FFI_EXIT(); return -1; }
    }
    int fd = -1;
    if (mode == 0) fd = open(path, O_RDONLY);
    else if (mode == 1) fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    else if (mode == 2) fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    else if (mode == 3) {
        // Avoid blocking on a FIFO before we can check the descriptor.
        fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
        struct stat st;
        if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
            close(fd);
            fd = -1;
        }
    }
    if (path != stack_path) tf_rt_free(path);
    TF_FFI_EXIT();
    return fd;
}

// Replace an existing regular file through a temporary file in the same directory.
u8 tf_replace_file(const u8 *input, u64 len, const u8 *contents, u64 size) {
    if (len == 0 || memchr(input, 0, len)) return 0;
    char *path = cstr(input, len);
    if (!path) return 0;
    char target[PATH_MAX];
    char *resolved = realpath(path, target);
    tf_rt_free(path);
    if (!resolved) return 0;
    struct stat info;
    if (stat(target, &info) != 0 || !S_ISREG(info.st_mode)) return 0;

    char temporary[PATH_MAX];
    size_t dir_len = (size_t)(strrchr(target, '/') - target) + 1;
    const char suffix[] = ".tinfold-fmt-XXXXXX";
    if (dir_len + sizeof suffix > sizeof temporary) return 0;
    memcpy(temporary, target, dir_len);
    memcpy(temporary + dir_len, suffix, sizeof suffix);
    int fd = mkstemp(temporary);
    if (fd < 0) return 0;
    int ok = tf_write_all(fd, contents, size) && fchmod(fd, info.st_mode & 07777) == 0 && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (ok && rename(temporary, target) == 0) return 1;
    unlink(temporary);
    return 0;
}

// Replaces the temporary directory's owner: outlives the process, keeps none of
// its descriptors or its terminal, and ignores the signals sent to its group.
static void tf_detach_watcher(void) {
    sigset_t all;
    sigfillset(&all);
    sigprocmask(SIG_SETMASK, &all, 0);
    setsid();
    int none = open("/dev/null", O_RDWR);
    for (int fd = 0; fd < 3; fd++) dup2(none, fd);
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0 || limit > 4096) limit = 4096;
    for (int fd = 3; fd < limit; fd++) close(fd);
}

// Tools that the process started can outlive it for a moment and still write.
static void tf_remove_tree(char *path) {
    char *argv[] = {"/bin/rm", "-rf", "--", path, 0};
    for (int attempt = 0; attempt < 50; attempt++) {
        pid_t child = fork();
        if (child == 0) {
            execv(argv[0], argv);
            _exit(1);
        }
        while (child > 0 && waitpid(child, 0, 0) < 0 && errno == EINTR) {}
        if (access(path, F_OK) != 0) return;
        usleep(100000);
    }
}

// Creates a private directory and starts a detached process that removes it
// when this process ends, by any cause. `exec` keeps the process number, so the
// directory lasts as long as the program that `exec` starts.
u8 tf_temp_dir(const u8 *input, u64 len) {
    if (len == 0 || memchr(input, 0, len)) return 0;
    char *path = cstr(input, len);
    if (!path) return 0;
    if (mkdir(path, 0700) != 0) { tf_rt_free(path); return 0; }
    char full[PATH_MAX];
    if (!realpath(path, full)) { rmdir(path); tf_rt_free(path); return 0; }
    pid_t owner = getpid();
    pid_t child = fork();
    if (child == 0) {
        // Another thread may have held a lock at the fork, so from here on only
        // system calls are safe. The second fork gives the watcher to init, so
        // the program that `exec` starts never sees a child it didn't create.
        pid_t watcher = fork();
        if (watcher != 0) _exit(watcher < 0);
        tf_detach_watcher();
        tf_wait_exit(owner);
        tf_remove_tree(full);
        _exit(0);
    }
    int status = 1;
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (status != 0) rmdir(path);
    tf_rt_free(path);
    return status == 0;
}

int64_t tf_file_size(u64 fd) {
    TF_FFI_ENTER(FFI_FILE_SIZE);
    off_t size = lseek((int)fd, 0, SEEK_END);
    lseek((int)fd, 0, SEEK_SET);
    TF_FFI_EXIT();
    return size;
}

// 1 when the buffer (addr, len, cap) was filled to capacity.
u8 tf_read_fill(u64 fd, u8 *buffer) {
    TF_FFI_ENTER(FFI_READ_FILL);
    for (;;) {
        u64 len = get64(buffer + 8);
        u64 cap = get64(buffer + 16);
        if (len >= cap) { TF_FFI_EXIT(); return 1; }
        ssize_t n = read((int)fd, (u8 *)get64(buffer) + len, cap - len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { TF_FFI_EXIT(); return 0; }
        put64(buffer + 8, len + (u64)n);
    }
}

u8 tf_file_close(u64 fd) {
    TF_FFI_ENTER(FFI_CLOSE);
    int status = close((int)fd);
    TF_FFI_EXIT();
    return status == 0;
}

void tf_close(u64 fd) {
    (void)tf_file_close(fd);
}

void tf_exit(u64 code) {
    u64 was_panicking = tf_panicking;
    tf_rt_priv.in_exit = 1;
    tf_main_arena_close();
    exit(!was_panicking && tf_panicking ? 3 : (int)code);
}

// Empty input selects the running executable. Otherwise resolve an existing path.
u8 tf_canonical_path(const u8 *input, u64 len, u8 *buffer) {
    char executable[PATH_MAX];
    char *text = NULL;
    const char *path;
    if (len == 0) {
        if (!tf_executable_path(executable, sizeof executable)) return 0;
        path = executable;
    } else {
        if (memchr(input, 0, len)) return 0;
        text = cstr(input, len);
        if (!text) return 0;
        path = text;
    }
    char resolved[PATH_MAX];
    char *result = realpath(path, resolved);
    tf_rt_free(text);
    if (!result) return 0;
    size_t n = strlen(resolved);
    if (n > get64(buffer + 16)) return 0;
    memcpy((void *)get64(buffer), resolved, n);
    put64(buffer + 8, n);
    return 1;
}

// Program arguments, not counting the executable path.
u64 tf_arg_count(void) { return tf_argc - 1; }

u64 tf_arg_len(u64 i) { return strlen(tf_argv[i + 1]); }

// Appends argument i, up to the buffer's capacity.
void tf_arg_copy(u64 i, u8 *buffer) {
    const char *arg = tf_argv[i + 1];
    u64 len = get64(buffer + 8);
    u64 room = get64(buffer + 16) - len;
    u64 n = strlen(arg);
    if (n > room) n = room;
    if (n) memcpy((u8 *)get64(buffer) + len, arg, n);
    put64(buffer + 8, len + n);
}

u64 tf_getpid(void) { return (u64)getpid(); }

// The value's length plus one, or 0 when the variable is absent or `name` is
// not a valid name. Copies the value when it fits the buffer (addr, len, cap),
// so a caller asks for the length, reserves, and calls again.
u64 tf_env_get(const u8 *name, u64 len, u8 *buffer) {
    if (len == 0 || memchr(name, 0, len) || memchr(name, '=', len)) return 0;
    for (char **entry = environ; entry && *entry; entry++) {
        if (strncmp(*entry, (const char *)name, len) != 0 || (*entry)[len] != '=') continue;
        const char *value = *entry + len + 1;
        u64 n = strlen(value);
        if (n <= get64(buffer + 16)) {
            if (n) memcpy((void *)get64(buffer), value, n);
            put64(buffer + 8, n);
        }
        return n + 1;
    }
    return 0;
}

// Milliseconds on a monotonic clock.
u64 tf_clock_ms(void) {
    TF_FFI_ENTER(FFI_CLOCK_MS);
    u64 ms = tf_clock_ns(CLOCK_MONOTONIC) / 1000000;
    TF_FFI_EXIT();
    return ms;
}

// Microseconds on a monotonic clock.
u64 tf_clock_us(void) {
    TF_FFI_ENTER(FFI_CLOCK_MS);
    u64 us = tf_clock_ns(CLOCK_MONOTONIC) / 1000;
    TF_FFI_EXIT();
    return us;
}

// Seconds since 1970 by the system's clock, which someone can set.
u64 tf_unix_time(void) {
    TF_FFI_ENTER(FFI_CLOCK_MS);
    u64 seconds = tf_clock_ns(CLOCK_REALTIME) / 1000000000;
    TF_FFI_EXIT();
    return seconds;
}

// Milliseconds since 1970 by the system's clock, which someone can set.
u64 tf_unix_time_ms(void) {
    TF_FFI_ENTER(FFI_CLOCK_MS);
    u64 ms = tf_clock_ns(CLOCK_REALTIME) / 1000000;
    TF_FFI_EXIT();
    return ms;
}

// Fills the bytes with random ones that are good enough for keys.
u8 tf_random(u8 *ptr, u64 len) {
    while (len) {
        u64 part = len < 256 ? len : 256; // The most that `getentropy` gives at once.
        if (getentropy(ptr, part) != 0) return 0;
        ptr += part;
        len -= part;
    }
    return 1;
}

// Overwrites the bytes with zeros. The empty `asm` claims to read them, so no
// optimizer can drop the `memset`.
void tf_wipe(u8 *ptr, u64 len) {
    if (!len) return;
    memset(ptr, 0, len);
    __asm__ volatile("" : : "r"(ptr) : "memory");
}

// A NULL-terminated argv over a NUL-separated block; empty parts are
// skipped. Uses caller-provided stack buffers when large enough.
static char **argv_from(const u8 *ptr, u64 len, char *stack_s, u64 stack_s_cap,
        char **stack_a, u64 stack_a_cap, char **strings) {
    u64 argc = 0;
    int at_start = 1;
    for (u64 i = 0; i < len; i++) {
        if (ptr[i] == 0) {
            at_start = 1;
        } else if (at_start) {
            argc++;
            at_start = 0;
        }
    }
    char *s = stack_s;
    if (len < stack_s_cap) {
        if (len) memcpy(s, ptr, len);
        s[len] = 0;
    } else {
        s = cstr(ptr, len);
        if (!s) return 0;
    }
    char **argv = stack_a;
    if (argc >= stack_a_cap) {
        argv = tf_rt_malloc((argc + 1) * sizeof *argv);
        if (!argv) {
            if (s != stack_s) tf_rt_free(s);
            return 0;
        }
    }
    u64 n = 0;
    at_start = 1;
    for (u64 i = 0; i < len; i++) {
        if (s[i] == 0) {
            at_start = 1;
        } else if (at_start) {
            argv[n++] = s + i;
            at_start = 0;
        }
    }
    argv[n] = 0;
    *strings = s;
    return argv;
}

#if defined(__linux__)
// Whether an `exec` of `name` would find a program, on PATH unless the name
// has a slash.
static int tf_program_exists(const char *name) {
    if (strchr(name, '/')) return access(name, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) path = "/bin:/usr/bin";
    char candidate[4096];
    for (;;) {
        size_t n = strcspn(path, ":");
        int written = snprintf(candidate, sizeof candidate, "%.*s%s%s", (int)n, path, n ? "/" : "", name);
        if (written > 0 && (size_t)written < sizeof candidate && access(candidate, X_OK) == 0) return 1;
        if (path[n] == 0) return 0;
        path += n + 1;
    }
}
#endif

static int tf_loop_sigpipe_ignored(void);

// Starts `argv`. True when the program started.
static int tf_start_program(pid_t *pid, char **argv) {
    if (!argv[0]) return 0;
#if defined(__linux__)
    // glibc's child reports a failed exec through memory it shares with its
    // parent. Rosetta and QEMU do not share it, so the failure would be lost.
    if (!tf_program_exists(argv[0])) return 0;
#endif
    if (!tf_loop_sigpipe_ignored()) {
        return posix_spawnp(pid, argv[0], 0, 0, argv, environ) == 0;
    }
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        return posix_spawnp(pid, argv[0], 0, 0, argv, environ) == 0;
    }
    sigset_t sigdef;
    sigemptyset(&sigdef);
    sigaddset(&sigdef, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &sigdef);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    int rc = posix_spawnp(pid, argv[0], 0, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    return rc == 0;
}

// The exit status 0-255, or -1 if it couldn't start or was killed.
int64_t tf_spawn(const u8 *ptr, u64 len) {
    TF_FFI_ENTER(FFI_SPAWN);
    char stack_s[1024];
    char *stack_a[64];
    char *strings;
    char **argv = argv_from(ptr, len, stack_s, sizeof(stack_s), stack_a, 64, &strings);
    if (!argv) { TF_FFI_EXIT(); return -1; }
    int64_t result = -1;
    pid_t pid;
    if (tf_start_program(&pid, argv)) {
        int status;
        pid_t w;
        do {
            w = waitpid(pid, &status, 0);
        } while (w < 0 && errno == EINTR);
        if (w >= 0 && WIFEXITED(status)) result = WEXITSTATUS(status);
    }
    if (argv != stack_a) tf_rt_free(argv);
    if (strings != stack_s) tf_rt_free(strings);
    TF_FFI_EXIT();
    return result;
}

// Starts a child process without waiting. Returns child pid (>0) or -1 on error.
int64_t tf_spawn_start(const u8 *ptr, u64 len) {
    TF_FFI_ENTER(FFI_SPAWN);
    char stack_s[1024];
    char *stack_a[64];
    char *strings;
    char **argv = argv_from(ptr, len, stack_s, sizeof(stack_s), stack_a, 64, &strings);
    if (!argv) { TF_FFI_EXIT(); return -1; }
    int64_t result = -1;
    pid_t pid;
    if (tf_start_program(&pid, argv)) {
        result = (int64_t)pid;
    }
    if (argv != stack_a) tf_rt_free(argv);
    if (strings != stack_s) tf_rt_free(strings);
    TF_FFI_EXIT();
    return result;
}

// Waits for a child started by `tf_spawn_start`. Returns exit status 0-255, or -1.
static int tf_proc_is_managed_synced(pid_t pid);
int64_t tf_wait(u64 pid_u64) {
    TF_FFI_ENTER(FFI_SPAWN);
    int64_t result = -1;
    if (pid_u64 > 0 && pid_u64 <= (u64)INT32_MAX) {
        pid_t pid = (pid_t)pid_u64;
        if (tf_proc_is_managed_synced(pid)) { TF_FFI_EXIT(); return -1; }
        int status;
        pid_t w;
        do {
            w = waitpid(pid, &status, 0);
        } while (w < 0 && errno == EINTR);
        if (w >= 0 && WIFEXITED(status)) result = WEXITSTATUS(status);
    }
    TF_FFI_EXIT();
    return result;
}

// Replaces the process; returns only if exec failed.
void tf_exec(const u8 *ptr, u64 len) {
    trace_finish(0);
    profile_finish();
    TF_FFI_ENTER(FFI_EXEC);
    char stack_s[1024];
    char *stack_a[64];
    char *strings;
    char **argv = argv_from(ptr, len, stack_s, sizeof(stack_s), stack_a, 64, &strings);
    if (argv) {
        if (argv[0]) execvp(argv[0], argv);
        if (argv != stack_a) tf_rt_free(argv);
        if (strings != stack_s) tf_rt_free(strings);
    }
    TF_FFI_EXIT();
}

// The clock time when a wait of `timeout_ms` ends. A negative one never ends.
static u64 tf_wait_deadline(int64_t timeout_ms) {
    if (timeout_ms < 0) return UINT64_MAX;
    u64 now = tf_clock_ns(CLOCK_MONOTONIC);
    if ((u64)timeout_ms > (UINT64_MAX - now) / 1000000ull) return UINT64_MAX;
    return now + (u64)timeout_ms * 1000000ull;
}

// The time left for poll(2), rounded up: a signal must not start it again.
static int tf_wait_left_ms(u64 deadline_ns) {
    if (deadline_ns == UINT64_MAX) return -1;
    u64 now = tf_clock_ns(CLOCK_MONOTONIC);
    if (now >= deadline_ns) return 0;
    u64 left = (deadline_ns - now - 1) / 1000000ull + 1;
    return left > (u64)INT_MAX ? INT_MAX : (int)left;
}

#include "tinfold-process.h"
#include "tinfold-confine.h"

// --- TCP networking (std/net) ---

static void tf_sock_nosigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static int tf_parse_ipv4(const u8 *host, u64 len, u64 port, struct sockaddr_in *out) {
    if (port > 65535 || len > 15) return 0;
    char ip[16];
    if (len) memcpy(ip, host, len);
    ip[len] = 0;
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    return inet_pton(AF_INET, ip, &out->sin_addr) == 1;
}

int64_t tf_tcp_listen(const u8 *host, u64 len, u64 port) {
    struct sockaddr_in addr;
    if (!tf_parse_ipv4(host, len, port, &addr)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    tf_sock_nosigpipe(fd);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 128) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int64_t tf_tcp_local_port(u64 fd) {
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    if (getsockname((int)fd, (struct sockaddr *)&addr, &alen) != 0) return -1;
    return (int64_t)ntohs(addr.sin_port);
}

// --- POSIX SIGINT self-pipe & wakeable TCP I/O ---

static _Atomic int tf_sigint_flag = 0;
static _Atomic int tf_sigint_armed = 0;
static int tf_sigint_pipe[2] = {-1, -1};
static TfLock tf_sigint_lock = TF_LOCK_INIT;

static void tf_loop_notify_stop_from_signal(void);

static void tf_sigint_notify_only(void) {
    atomic_store_explicit(&tf_sigint_flag, 1, memory_order_release);
    int wfd = tf_sigint_pipe[1];
    if (wfd >= 0) {
        u8 b = 1;
        ssize_t r = write(wfd, &b, 1);
        (void)r;
    }
}

static void tf_sigint_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    tf_sigint_notify_only();
    tf_loop_notify_stop_from_signal();
    errno = saved_errno;
}

static void tf_set_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
}

void tf_sigint_trap(void) {
    tf_lock(&tf_sigint_lock);
    if (tf_sigint_pipe[0] < 0) {
        int p[2];
        if (pipe(p) == 0) {
            tf_set_nonblock_cloexec(p[0]);
            tf_set_nonblock_cloexec(p[1]);
            tf_sigint_pipe[0] = p[0];
            tf_sigint_pipe[1] = p[1];
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = tf_sigint_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, 0);
    atomic_store_explicit(&tf_sigint_armed, 1, memory_order_release);
    tf_unlock(&tf_sigint_lock);
}

u8 tf_sigint_received(void) {
    return (u8)(atomic_load_explicit(&tf_sigint_flag, memory_order_acquire) != 0);
}

void tf_sigint_reset(void) {
    tf_lock(&tf_sigint_lock);
    atomic_store_explicit(&tf_sigint_flag, 0, memory_order_release);
    int rfd = tf_sigint_pipe[0];
    if (rfd >= 0) {
        u8 drain[64];
        while (read(rfd, drain, sizeof(drain)) > 0) {}
    }
    tf_unlock(&tf_sigint_lock);
}

// Returns 1 if `fd` is ready (or SIGINT is not armed), 0 if SIGINT arrived,
// or -1 on poll error.
static int tf_wait_fd_or_sigint(int fd, short events) {
    if (!atomic_load_explicit(&tf_sigint_armed, memory_order_acquire)) return 1;
    if (atomic_load_explicit(&tf_sigint_flag, memory_order_acquire)) return 0;
    int pfd = tf_sigint_pipe[0];
    if (pfd < 0) return 1;
    struct pollfd fds[2];
    fds[0].fd = fd;
    fds[0].events = events;
    fds[1].fd = pfd;
    fds[1].events = POLLIN;
    for (;;) {
        fds[0].revents = 0;
        fds[1].revents = 0;
        int rc = poll(fds, 2, -1);
        if (rc < 0 && errno == EINTR) {
            if (atomic_load_explicit(&tf_sigint_flag, memory_order_acquire)) return 0;
            continue;
        }
        if (rc < 0) return -1;
        if (atomic_load_explicit(&tf_sigint_flag, memory_order_acquire)
                || (fds[1].revents & POLLIN)) {
            return 0;
        }
        if (fds[0].revents & (events | POLLERR | POLLHUP | POLLNVAL)) return 1;
    }
}

int64_t tf_tcp_accept(u64 fd) {
    for (;;) {
        int w = tf_wait_fd_or_sigint((int)fd, POLLIN);
        if (w <= 0) return w == 0 ? -2 : -1;
        int cfd = accept((int)fd, 0, 0);
        if (cfd < 0 && errno == EINTR) {
            if (atomic_load_explicit(&tf_sigint_flag, memory_order_acquire)) return -2;
            continue;
        }
        if (cfd < 0) return -1;
        tf_sock_nosigpipe(cfd);
        return cfd;
    }
}

// Waits for a connection that a signal interrupted. The system still makes it,
// and a second connect(2) would fail. Returns 0, or -1 if it can't be made.
static int tf_finish_connect(int fd) {
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    int rc;
    do {
        rc = poll(&pfd, 1, -1);
    } while (rc < 0 && errno == EINTR);
    int failure = 0;
    socklen_t size = sizeof failure;
    if (rc < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &failure, &size) != 0) return -1;
    return failure ? -1 : 0;
}

int64_t tf_tcp_connect(const u8 *host, u64 len, u64 port) {
    struct sockaddr_in addr;
    if (!tf_parse_ipv4(host, len, port, &addr)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    tf_sock_nosigpipe(fd);
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno == EINTR) rc = tf_finish_connect(fd);
    if (rc != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Performs one non-blocking-until-first-chunk read into `buffer` (addr, len, cap).
// Returns bytes read (0 on EOF), or -1 on error / -2 on SIGINT.
int64_t tf_tcp_read(u64 fd, u8 *buffer) {
    u64 len = get64(buffer + 8);
    u64 cap = get64(buffer + 16);
    if (len >= cap) return 0;
    for (;;) {
        int w = tf_wait_fd_or_sigint((int)fd, POLLIN);
        if (w <= 0) return w == 0 ? -2 : -1;
        ssize_t n = read((int)fd, (u8 *)get64(buffer) + len, cap - len);
        if (n < 0 && errno == EINTR) {
            if (atomic_load_explicit(&tf_sigint_flag, memory_order_acquire)) return -2;
            continue;
        }
        if (n < 0) return -1;
        put64(buffer + 8, len + (u64)n);
        return (int64_t)n;
    }
}

// --- Stream & directory primitives (std/stream, std/dir) ---

// Single read(2) call into `buffer` (addr, len, cap).
// Returns bytes read (0 on EOF or full buffer), or -1 on error.
int64_t tf_read_some(u64 fd, u8 *buffer) {
    return tf_tcp_read(fd, buffer);
}

#include "tinfold-loop.h"

// Thin POSIX poll(2) on POLLIN.
// Returns >0 when readable/HUP, 0 on timeout, -1 on error (including POLLNVAL).
int64_t tf_poll_read(u64 fd, int64_t timeout_ms) {
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    u64 deadline = tf_wait_deadline(timeout_ms);
    for (;;) {
        int rc = poll(&pfd, 1, tf_wait_left_ms(deadline));
        if (rc < 0 && errno == EINTR) continue;
        // One poll(2) can't wait as long as the longest timeouts.
        if (rc == 0 && tf_clock_ns(CLOCK_MONOTONIC) < deadline) continue;
        if (rc < 0) return -1;
        if (rc > 0 && (pfd.revents & POLLNVAL)) return -1;
        return (int64_t)rc;
    }
}

// Equality token for a single metadata snapshot. Never open the file or
// retain a descriptor. Include identity and ctime for atomic replacements
// and editors that preserve size and mtime.
u64 tf_file_stamp(const u8 *path_ptr, u64 path_len) {
    if (!path_len || memchr(path_ptr, 0, path_len)) return 0;
    char stack[512], *path = stack;
    if (path_len < sizeof stack) {
        memcpy(stack, path_ptr, path_len);
        stack[path_len] = 0;
    } else if (!(path = cstr(path_ptr, path_len))) return 0;
    struct stat st;
    int rc = stat(path, &st);
    if (path != stack) tf_rt_free(path);
    if (rc != 0) return 0;
#ifdef __APPLE__
    struct timespec m = st.st_mtimespec, c = st.st_ctimespec;
#else
    struct timespec m = st.st_mtim, c = st.st_ctim;
#endif
    u64 h = st.st_ino;
    const u64 parts[] = {st.st_dev, st.st_size, m.tv_sec, m.tv_nsec, c.tv_sec, c.tv_nsec};
    for (size_t i = 0; i < sizeof parts / sizeof *parts; ++i)
        h = (h ^ parts[i]) * UINT64_C(1099511628211);
    return h ? h : 1;
}

u64 tf_open_dir(const u8 *path_ptr, u64 path_len) {
    if (path_len == 0 || memchr(path_ptr, 0, path_len)) return 0;
    char stack_path[512];
    char *path = stack_path;
    if (path_len < sizeof(stack_path)) {
        memcpy(path, path_ptr, (size_t)path_len);
        path[path_len] = 0;
    } else {
        path = cstr(path_ptr, path_len);
        if (!path) return 0;
    }
    DIR *d = opendir(path);
    if (path != stack_path) tf_rt_free(path);
    return (uintptr_t)d;
}

void tf_close_dir(u64 handle) {
    closedir((DIR *)(uintptr_t)handle);
}

// Write one kind byte followed by the raw filename. Zero means EOF, -1 error.
int64_t tf_read_dir(u64 handle, u8 *dst, u64 capacity) {
    DIR *d = (DIR *)(uintptr_t)handle;
    errno = 0;
    struct dirent *ent = readdir(d);
    if (!ent) return errno ? -1 : 0;
    const char *name = ent->d_name;
    u8 kind = 0;
    if (ent->d_type == DT_REG) kind = 1;
    else if (ent->d_type == DT_DIR) kind = 2;
    else if (ent->d_type == DT_LNK) kind = 3;
    else if (ent->d_type == DT_UNKNOWN) {
        struct stat st;
        if (fstatat(dirfd(d), name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            if (S_ISREG(st.st_mode)) kind = 1;
            else if (S_ISDIR(st.st_mode)) kind = 2;
            else if (S_ISLNK(st.st_mode)) kind = 3;
        }
    }
    size_t nlen = strlen(name);
    if (nlen >= capacity) return -1;
    dst[0] = kind;
    memcpy(dst + 1, name, nlen);
    return (int64_t)nlen + 1;
}

// Logical element counts have already been checked against slice lengths.
// Compare distances without constructing one-past-end pointers.
// Programs without the configurable native backend need no Metal linkage.
__attribute__((weak,noinline)) uint64_t tf_tensor_batching(void) { return 1; }

uint64_t tf_tensor_overlap(const float *a, uint64_t n, const float *b, uint64_t m) {
    if (!n || !m) return 0;
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    if (x == y) return 1;
    return (x < y ? (y - x) / sizeof(float) < n : (x - y) / sizeof(float) < m) ? 2 : 0;
}

typedef uint64_t (*tf_tensor_product_fn)(const void *, const void *, const void *);
typedef uint64_t (*tf_tensor_panels_fn)(const void *, const void *, const void *, const void *, const void *, size_t);
typedef uint64_t (*tf_tensor_batching_fn)(void);
typedef void (*tf_tensor_policy_save_fn)(size_t[6]);
typedef void (*tf_tensor_policy_load_fn)(const size_t[6]);
typedef void (*tf_tensor_reset_fn)(void);
typedef void (*tf_tensor_lib_init_fn)(uint64_t (*)(void), uint64_t (*)(void));

static pthread_mutex_t tf_tensor_lib_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(void *) tf_tensor_lib_handle;
static _Atomic uint64_t tf_interp_simd_tier;
static tf_tensor_product_fn tf_tensor_lib_product_fn;
static tf_tensor_panels_fn tf_tensor_lib_panels_fn;
static tf_tensor_batching_fn tf_tensor_lib_batching_fn;
static tf_tensor_policy_save_fn tf_tensor_lib_save_fn;
static tf_tensor_policy_load_fn tf_tensor_lib_load_fn;
static tf_tensor_reset_fn tf_tensor_lib_reset_fn;

static uint64_t tf_tensor_lib_effective_tier(void) {
    uint64_t tier = atomic_load_explicit(&tf_interp_simd_tier, memory_order_relaxed);
    return tier ? tier : tf_simd_tier();
}

uint8_t tf_tensor_lib_open(const uint8_t *path, uint64_t len) {
    if (atomic_load_explicit(&tf_tensor_lib_handle, memory_order_acquire)) {
        return 1;
    }
    pthread_mutex_lock(&tf_tensor_lib_lock);
    if (atomic_load_explicit(&tf_tensor_lib_handle, memory_order_relaxed)) {
        pthread_mutex_unlock(&tf_tensor_lib_lock);
        return 1;
    }
    char *z = (char *)malloc(len + 1);
    if (!z) {
        pthread_mutex_unlock(&tf_tensor_lib_lock);
        return 0;
    }
    if (len) memcpy(z, path, len);
    z[len] = '\0';
    void *h = dlopen(z, RTLD_LAZY | RTLD_LOCAL);
    free(z);
    if (!h) {
        pthread_mutex_unlock(&tf_tensor_lib_lock);
        return 0;
    }
    tf_tensor_product_fn prod = (tf_tensor_product_fn)dlsym(h, "tf_tensor_product");
    tf_tensor_panels_fn pan = (tf_tensor_panels_fn)dlsym(h, "tf_tensor_panels");
    tf_tensor_batching_fn bat = (tf_tensor_batching_fn)dlsym(h, "tf_tensor_batching");
    tf_tensor_policy_save_fn save = (tf_tensor_policy_save_fn)dlsym(h, "tf_tensor_policy_save");
    tf_tensor_policy_load_fn load = (tf_tensor_policy_load_fn)dlsym(h, "tf_tensor_policy_load");
    tf_tensor_reset_fn reset = (tf_tensor_reset_fn)dlsym(h, "tf_tensor_lib_reset");
    tf_tensor_lib_init_fn init = (tf_tensor_lib_init_fn)dlsym(h, "tf_tensor_lib_init");
    if (!prod || !pan) {
        dlclose(h);
        pthread_mutex_unlock(&tf_tensor_lib_lock);
        return 0;
    }
    if (init) init(tf_tensor_lib_effective_tier, tf_cpu_count);
    tf_tensor_lib_product_fn = prod;
    tf_tensor_lib_panels_fn = pan;
    tf_tensor_lib_batching_fn = bat;
    tf_tensor_lib_save_fn = save;
    tf_tensor_lib_load_fn = load;
    tf_tensor_lib_reset_fn = reset;
    atomic_store_explicit(&tf_tensor_lib_handle, h, memory_order_release);
    pthread_mutex_unlock(&tf_tensor_lib_lock);
    return 1;
}

uint64_t tf_tensor_lib_call(uint64_t op, uint64_t *words, uint64_t len) {
    if (op == 7 && len >= 1) {
        atomic_store_explicit(&tf_interp_simd_tier, words[0], memory_order_relaxed);
        return 0;
    }
    void *h = atomic_load_explicit(&tf_tensor_lib_handle, memory_order_acquire);
    if (op == 5) {
        return h != NULL;
    }
    if (!h) {
        return op == 0 ? 1 : 4;
    }
    if (op == 0) {
        return tf_tensor_lib_batching_fn ? tf_tensor_lib_batching_fn() : 1;
    }
    if (op == 1 && len == 18 && tf_tensor_lib_product_fn) {
        return tf_tensor_lib_product_fn(words, words + 6, words + 8);
    }
    if (op == 2 && len == 23 && tf_tensor_lib_panels_fn) {
        return tf_tensor_lib_panels_fn(words, words + 6, words + 8, words + 18, words + 20, (size_t)words[22]);
    }
    if (op == 3 && len == 6) {
        if (tf_tensor_lib_save_fn) tf_tensor_lib_save_fn((size_t *)words);
        return 0;
    }
    if (op == 4 && len == 6) {
        if (tf_tensor_lib_load_fn) tf_tensor_lib_load_fn((const size_t *)words);
        return 0;
    }
    if (op == 6) {
        if (tf_tensor_lib_reset_fn) tf_tensor_lib_reset_fn();
        return 0;
    }
    return 4;
}
