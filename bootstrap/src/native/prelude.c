// Runtime of a program that the seed compiles through C (native/build.c).
// Parts 1..N-1 include only the minimal inline helpers and extern prototypes;
// Part 0 defines SEED_PART0 and provides all out-of-line runtime/sys helpers once.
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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint64_t u64;
typedef void Fun(u8 *ret, const u8 *const *args);

#define HOT static inline __attribute__((always_inline, unused))

extern const u64 seed_rodata[];
extern Fun *const seed_functions[];
extern const u8 seed_has_env[];
extern int seed_argc;
extern char **seed_argv;

void f_stub(u8 *ret, const u8 *const *args);
_Noreturn void trap(const char *code, u64 at, const char *text);
_Noreturn void trap_ovf(u64 at);
_Noreturn void trap_div0(u64 at);
_Noreturn void trap_oob(u64 at);
_Noreturn void trap_cast(u64 at);

HOT u64 ld1(const u8 *p) { return *p; }
HOT u64 ld2(const u8 *p) { uint16_t v; memcpy(&v, p, 2); return v; }
HOT u64 ld4(const u8 *p) { uint32_t v; memcpy(&v, p, 4); return v; }
HOT u64 ld8(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }
HOT void st1(u8 *p, u64 v) { *p = (u8)v; }
HOT void st2(u8 *p, u64 v) { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); }
HOT void st4(u8 *p, u64 v) { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); }
HOT void st8(u8 *p, u64 v) { memcpy(p, &v, 8); }

HOT u8 *at(u64 storage, u64 offset) {
    return (storage ? (u8 *)storage : (u8 *)seed_rodata) + offset;
}
HOT u8 *deref(const u8 *ptr, u64 offset) { return at(ld8(ptr), ld8(ptr + 8) + offset); }
HOT void put_ptr(u8 *dst, u64 storage, u64 offset) { st8(dst, storage); st8(dst + 8, offset); }
HOT void put_slice(u8 *dst, u64 storage, u64 offset, u64 len) { put_ptr(dst, storage, offset); st8(dst + 16, len); }

HOT void add8(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v;
    if (__builtin_expect(__builtin_add_overflow(ld8(l), ld8(r), &v), 0)) trap_ovf(span);
    st8(dst, v);
}
HOT void sub8(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 a = ld8(l), b = ld8(r);
    if (__builtin_expect(a < b, 0)) trap_ovf(span);
    st8(dst, a - b);
}
HOT void mul8(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v;
    if (__builtin_expect(__builtin_mul_overflow(ld8(l), ld8(r), &v), 0)) trap_ovf(span);
    st8(dst, v);
}
HOT void div8(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 b = ld8(r);
    if (__builtin_expect(b == 0, 0)) trap_div0(span);
    st8(dst, ld8(l) / b);
}
HOT void rem8(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 b = ld8(r);
    if (__builtin_expect(b == 0, 0)) trap_div0(span);
    st8(dst, ld8(l) % b);
}
HOT void add4(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v = ld4(l) + ld4(r);
    if (__builtin_expect(v > 0xffffffffull, 0)) trap_ovf(span);
    st4(dst, v);
}
HOT void sub4(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 a = ld4(l), b = ld4(r);
    if (__builtin_expect(a < b, 0)) trap_ovf(span);
    st4(dst, a - b);
}
HOT void mul4(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v = ld4(l) * ld4(r);
    if (__builtin_expect(v > 0xffffffffull, 0)) trap_ovf(span);
    st4(dst, v);
}
HOT void div4(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 b = ld4(r);
    if (__builtin_expect(b == 0, 0)) trap_div0(span);
    st4(dst, ld4(l) / b);
}
HOT void rem4(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 b = ld4(r);
    if (__builtin_expect(b == 0, 0)) trap_div0(span);
    st4(dst, ld4(l) % b);
}
HOT void add1(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v = (u64)*l + (u64)*r;
    if (__builtin_expect(v > 0xffull, 0)) trap_ovf(span);
    *dst = (u8)v;
}
HOT void sub1(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    if (__builtin_expect(*l < *r, 0)) trap_ovf(span);
    *dst = (u8)(*l - *r);
}
HOT void add2(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 v = ld2(l) + ld2(r);
    if (__builtin_expect(v > 0xffffull, 0)) trap_ovf(span);
    st2(dst, v);
}
HOT void sub2(u8 *dst, const u8 *l, const u8 *r, u64 span) {
    u64 a = ld2(l), b = ld2(r);
    if (__builtin_expect(a < b, 0)) trap_ovf(span);
    st2(dst, a - b);
}
HOT void ctz8(u8 *dst, const u8 *l) {
    u64 a = ld8(l);
    st8(dst, a ? (u64)__builtin_ctzll(a) : 64ull);
}
HOT void clz8(u8 *dst, const u8 *l) {
    u64 a = ld8(l);
    st8(dst, a ? (u64)__builtin_clzll(a) : 64ull);
}
HOT u64 element(const u8 *slice, const u8 *index, u64 size, u64 span) {
    u64 i = ld8(index);
    if (__builtin_expect(i >= ld8(slice + 16), 0)) trap_oob(span);
    return ld8(slice + 8) + i * size;
}
HOT void call_object(const u8 *object, u8 *ret, const u8 *const *with_object) {
    u64 callee = ld8(deref(object, 0));
    seed_functions[callee](ret, with_object + !seed_has_env[callee]);
}

enum { ADD, SUB, MUL, DIV, REM, BITAND, BITXOR, BITOR, WMUL, WADD, WSUB, CTZ, CLZ, SHL, SHR };

void binary(int op, int width, u8 *dst, const u8 *l, int lw, const u8 *r, int rw, u64 span);
void checked(int op, int width, u8 *dst, int size, const u8 *l, const u8 *r, int rw, int payload);
void cast(u8 *dst, int dw, const u8 *src, int sw, u64 span);
void sub_slice(u8 *dst, const u8 *slice, const u8 *start, const u8 *end, u64 size, u64 span);
void heap_reserve(u8 *dst, int width, const u8 *cap, u64 size, int payload, bool full);
void heap_grow(u8 *dst, int width, const u8 *buffer, const u8 *cap, u64 size, bool raw, u64 span);
void heap_push(const u8 *buffer, const u8 *value, u64 size, u64 span);
void heap_extend(const u8 *buffer, const u8 *src, u64 size, u64 span);
void heap_pop(u8 *dst, int width, const u8 *buffer, u64 size, int payload);
void closure_heap(u8 *dst, const u8 *object);

void set_opt(u8 *dst, int width, int payload, int size, bool some, u64 value);
void set_bool(u8 *dst, bool value);
void set_word(u8 *dst, u64 value);
bool write_all(int fd, const u8 *data, u64 len);
bool sys_write(const u8 *fd, const u8 *data);
int sys_open(const u8 *path, const u8 *mode);
void sys_file_size(u8 *dst, int width, int payload, const u8 *fd);
bool sys_read(const u8 *fd, const u8 *buffer);
bool sys_close(const u8 *fd);
void fill(const u8 *buffer, const char *text);
const char *sys_arg(const u8 *index);
bool sys_canonical_path(const u8 *input, const u8 *buffer);
u64 sys_env_get(const u8 *name, const u8 *buffer);
u64 sys_getpid(void);
u64 clock_us(void);
u64 sys_unix_time(void);
u64 sys_unix_time_ms(void);
u64 sys_cpu_count(void);
bool sys_random(const u8 *slice);
void sys_wipe(const u8 *slice);
int64_t sys_start(const u8 *args);
int sys_wait(int64_t pid);
void sys_exec(const u8 *args);
bool sys_replace_file(const u8 *path, const u8 *data);
bool sys_temp_dir(const u8 *path);
void sys_sigint_trap(void);
bool sys_sigint_received(void);
void sys_sigint_reset(void);

#ifdef SEED_PART0

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <spawn.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <sched.h>
#endif

extern char **environ;

void f_stub(u8 *ret, const u8 *const *args) { (void)ret; (void)args; }

static u64 load(const u8 *p, int width) {
    if (width == 1) return *p;
    if (width == 2) return ld2(p);
    if (width == 4) return ld4(p);
    return ld8(p);
}
static void store(u8 *p, int width, u64 v) { memcpy(p, &v, (size_t)width); }
static u8 *slice_data(const u8 *slice) { return deref(slice, 0); }

__attribute__((cold, noinline)) _Noreturn void trap(const char *code, u64 at_byte, const char *text) {
    fprintf(stderr, "error[%s]: %s at byte %llu\n", code, text, (unsigned long long)at_byte);
    exit(3);
}
__attribute__((cold, noinline)) _Noreturn void trap_ovf(u64 at_byte) {
    trap("TRAP_OVERFLOW", at_byte, "integer arithmetic overflow");
}
__attribute__((cold, noinline)) _Noreturn void trap_div0(u64 at_byte) {
    trap("TRAP_DIV_ZERO", at_byte, "division by zero");
}
__attribute__((cold, noinline)) _Noreturn void trap_oob(u64 at_byte) {
    trap("TRAP_BOUNDS", at_byte, "index out of bounds");
}
__attribute__((cold, noinline)) _Noreturn void trap_cast(u64 at_byte) {
    trap("TRAP_CAST_OVERFLOW", at_byte, "value is out of range");
}

static bool compute(int op, int width, u64 l, u64 r, u64 *out) {
    u64 max = width == 8 ? ~0ull : (1ull << (width * 8)) - 1;
    u64 v = 0;
    bool ok = true;
    switch (op) {
        case ADD: ok = !__builtin_add_overflow(l, r, &v) && v <= max; break;
        case SUB: ok = l >= r; v = l - r; break;
        case MUL: ok = !__builtin_mul_overflow(l, r, &v) && v <= max; break;
        case DIV: ok = r != 0; if (ok) v = l / r; break;
        case REM: ok = r != 0; if (ok) v = l % r; break;
        case BITAND: v = l & r; break;
        case BITXOR: v = l ^ r; break;
        case BITOR: v = l | r; break;
        case WMUL: v = l * r; break;
        case WADD: v = l + r; break;
        case WSUB: v = l - r; break;
        case CTZ: v = l ? (u64)__builtin_ctzll(l) : (u64)width * 8; break;
        case CLZ: v = l ? (u64)__builtin_clzll(l) - (64 - width * 8) : (u64)width * 8; break;
        case SHL: v = l << (r & 63); break;
        case SHR: v = l >> (r & 63); break;
    }
    *out = v & max;
    return ok;
}

void binary(int op, int width, u8 *dst, const u8 *l, int lw, const u8 *r, int rw, u64 span) {
    u64 v, right = load(r, rw);
    if (!compute(op, width, load(l, lw), right, &v)) {
        if ((op == DIV || op == REM) && right == 0) trap("TRAP_DIV_ZERO", span, "division by zero");
        trap("TRAP_OVERFLOW", span, "integer arithmetic overflow");
    }
    store(dst, width, v);
}

void checked(int op, int width, u8 *dst, int size, const u8 *l, const u8 *r, int rw, int payload) {
    u64 v;
    bool ok = compute(op, width, load(l, width), load(r, rw), &v);
    memset(dst, 0, (size_t)size);
    if (ok) { dst[0] = 1; store(dst + payload, width, v); }
}

void cast(u8 *dst, int dw, const u8 *src, int sw, u64 span) {
    u64 v = load(src, sw);
    if (dw < 8 && v >> (dw * 8)) trap_cast(span);
    store(dst, dw, v);
}

void sub_slice(u8 *dst, const u8 *slice, const u8 *start, const u8 *end, u64 size, u64 span) {
    u64 s = ld8(start), e = ld8(end);
    if (s > e || e > ld8(slice + 16)) trap_oob(span);
    put_slice(dst, ld8(slice), ld8(slice + 8) + s * size, e - s);
}

static void *zeroed(u64 bytes) { return calloc(bytes ? (size_t)bytes : 1, 1); }

void heap_reserve(u8 *dst, int width, const u8 *cap, u64 size, int payload, bool full) {
    u64 n = ld8(cap), bytes;
    void *block = __builtin_mul_overflow(n, size, &bytes) ? 0 : zeroed(bytes);
    memset(dst, 0, (size_t)width);
    if (!block) { dst[0] = 1; return; }
    put_slice(dst + payload, (u64)block, full ? n : 0, n);
}

void heap_grow(u8 *dst, int width, const u8 *buffer, const u8 *cap, u64 size, bool raw, u64 span) {
    u8 *head = deref(buffer, 0);
    u64 n = ld8(cap), len = ld8(head + 8), old = ld8(head + 16);
    if (n < (raw ? old : len)) trap("TRAP_GROW_BELOW_LEN", span, "grow below length");
    u64 bytes = 0;
    if (__builtin_mul_overflow(n, size, &bytes)) trap("TRAP_MEMORY", span, "out of memory");
    u8 *block = realloc((void *)ld8(head), bytes ? (size_t)bytes : 1);
    if (!block) trap("TRAP_MEMORY", span, "out of memory");
    if (n > old) memset(block + old * size, 0, (size_t)((n - old) * size));
    put_slice(head, (u64)block, len, n);
    memset(dst, 0, (size_t)width);
}

void heap_push(const u8 *buffer, const u8 *value, u64 size, u64 span) {
    u8 *head = deref(buffer, 0);
    u64 len = ld8(head + 8);
    if (len >= ld8(head + 16)) trap_oob(span);
    memcpy((u8 *)ld8(head) + len * size, value, (size_t)size);
    st8(head + 8, len + 1);
}

void heap_extend(const u8 *buffer, const u8 *src, u64 size, u64 span) {
    u8 *head = deref(buffer, 0);
    u64 len = ld8(head + 8), n = ld8(src + 16);
    if (n > ld8(head + 16) - len) trap("TRAP_BOUNDS", span, "extend_within_cap exceeded capacity");
    if (n * size) memmove((u8 *)ld8(head) + len * size, slice_data(src), (size_t)(n * size));
    st8(head + 8, len + n);
}

void heap_pop(u8 *dst, int width, const u8 *buffer, u64 size, int payload) {
    u8 *head = deref(buffer, 0);
    u64 len = ld8(head + 8);
    memset(dst, 0, (size_t)width);
    if (!len) return;
    dst[0] = 1;
    memcpy(dst + payload, (u8 *)ld8(head) + (len - 1) * size, (size_t)size);
    st8(head + 8, len - 1);
}

void closure_heap(u8 *dst, const u8 *object) {
    const u8 *from = deref(object, 0);
    u64 size = ld8(from + 8);
    u8 *block = zeroed(size);
    if (!block) trap("TRAP_MEMORY", 0, "out of memory");
    memcpy(block, from, (size_t)size);
    put_ptr(dst, (u64)block, 0);
}

void set_opt(u8 *dst, int width, int payload, int size, bool some, u64 value) {
    if (!dst) return;
    memset(dst, 0, (size_t)width);
    if (some) { dst[0] = 1; store(dst + payload, size, value); }
}
void set_bool(u8 *dst, bool value) { if (dst) dst[0] = value; }
void set_word(u8 *dst, u64 value) { if (dst) st8(dst, value); }

static char *text_of(const u8 *slice) {
    u64 len = ld8(slice + 16);
    char *text = zeroed(len + 1);
    if (!text) trap("TRAP_MEMORY", 0, "out of memory");
    memcpy(text, slice_data(slice), (size_t)len);
    return text;
}

bool write_all(int fd, const u8 *data, u64 len) {
    while (len) {
        ssize_t n = write(fd, data, (size_t)len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n; len -= (u64)n;
    }
    return true;
}

bool sys_write(const u8 *fd, const u8 *data) {
    return write_all((int)ld8(fd), slice_data(data), ld8(data + 16));
}

int sys_open(const u8 *path, const u8 *mode) {
    if (*mode > 3) return -1;
    char *name = text_of(path);
    int how = *mode == 0 ? O_RDONLY
            : *mode == 3 ? (O_RDONLY | O_NONBLOCK | O_NOCTTY)
            : O_WRONLY | O_CREAT | (*mode == 2 ? O_APPEND : O_TRUNC);
    int fd = open(name, how | O_CLOEXEC, 0644);
    free(name);
    struct stat st;
    if (*mode == 3 && fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
        close(fd);
        return -1;
    }
    return fd;
}

void sys_file_size(u8 *dst, int width, int payload, const u8 *fd) {
    struct stat info;
    bool ok = fstat((int)ld8(fd), &info) == 0;
    set_opt(dst, width, payload, 8, ok, ok ? (u64)info.st_size : 0);
}

bool sys_read(const u8 *fd, const u8 *buffer) {
    u8 *head = deref(buffer, 0);
    u64 len = ld8(head + 8), cap = ld8(head + 16);
    while (len < cap) {
        ssize_t n = read((int)ld8(fd), (u8 *)ld8(head) + len, (size_t)(cap - len));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        len += (u64)n;
    }
    st8(head + 8, cap);
    return true;
}

bool sys_close(const u8 *fd) { return close((int)ld8(fd)) == 0; }

void fill(const u8 *buffer, const char *text) {
    u8 *head = deref(buffer, 0);
    u64 len = ld8(head + 8), room = ld8(head + 16) - len, n = strlen(text);
    if (n > room) n = room;
    memcpy((u8 *)ld8(head) + len, text, (size_t)n);
    st8(head + 8, len + n);
}

static bool replace(const u8 *buffer, const char *text) {
    u8 *head = deref(buffer, 0);
    if (strlen(text) > ld8(head + 16)) return false;
    st8(head + 8, 0);
    fill(buffer, text);
    return true;
}

const char *sys_arg(const u8 *index) {
    u64 i = ld8(index);
    return i < (u64)seed_argc - 1 ? seed_argv[i + 1] : "";
}

bool sys_canonical_path(const u8 *input, const u8 *buffer) {
    char found[PATH_MAX], *name = text_of(input);
    const char *path = name;
#if defined(__APPLE__)
    char self[PATH_MAX];
    uint32_t size = sizeof self;
    if (!*name && _NSGetExecutablePath(self, &size) == 0) path = self;
#else
    if (!*name) path = "/proc/self/exe";
#endif
    bool ok = realpath(path, found) && replace(buffer, found);
    free(name);
    return ok;
}

u64 sys_env_get(const u8 *name, const u8 *buffer) {
    char *text = text_of(name);
    bool valid = *text && !strchr(text, '=') && strlen(text) == ld8(name + 16);
    const char *value = valid ? getenv(text) : 0;
    free(text);
    if (!value) return 0;
    if (*value) replace(buffer, value);
    return strlen(value) + 1;
}

u64 sys_getpid(void) { return (u64)getpid(); }
u64 sys_unix_time(void) { return (u64)time(0); }
u64 sys_unix_time_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return (u64)time(0) * 1000ULL;
    return (u64)ts.tv_sec * 1000ULL + (u64)ts.tv_nsec / 1000000ULL;
}
u64 sys_cpu_count(void) {
#if defined(__linux__)
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return (u64)n;
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (u64)n : 1;
}

u64 clock_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (u64)now.tv_sec * 1000000 + (u64)now.tv_nsec / 1000;
}

bool sys_random(const u8 *slice) {
    u8 *data = slice_data(slice);
    u64 len = ld8(slice + 16);
    for (u64 pos = 0; pos < len; pos += 256) {
        if (getentropy(data + pos, (size_t)(len - pos < 256 ? len - pos : 256)) != 0) return false;
    }
    return true;
}

void sys_wipe(const u8 *slice) {
    u8 *data = slice_data(slice);
    memset(data, 0, (size_t)ld8(slice + 16));
    __asm__ volatile("" : : "r"(data) : "memory");
}

static char **split(const u8 *slice, char **text) {
    u64 len = ld8(slice + 16), n = 0;
    *text = text_of(slice);
    char **argv = zeroed((len + 2) * sizeof *argv);
    if (!argv) trap("TRAP_MEMORY", 0, "out of memory");
    for (u64 i = 0; i < len; i += strlen(*text + i) + 1) {
        if ((*text)[i]) argv[n++] = *text + i;
    }
    return argv;
}

int64_t sys_start(const u8 *args) {
    char *text, **argv = split(args, &text);
    pid_t pid = -1;
    if (!argv[0] || posix_spawnp(&pid, argv[0], 0, 0, argv, environ) != 0) pid = -1;
    free(argv); free(text);
    return (int64_t)pid;
}

int sys_wait(int64_t pid) {
    int status;
    pid_t done;
    if (pid <= 0) return -1;
    do done = waitpid((pid_t)pid, &status, 0); while (done < 0 && errno == EINTR);
    return done > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void sys_exec(const u8 *args) {
    char *text, **argv = split(args, &text);
    if (argv[0]) execvp(argv[0], argv);
    free(argv); free(text);
}

bool sys_replace_file(const u8 *path, const u8 *data) {
    char target[PATH_MAX], temporary[PATH_MAX + 32], *name = text_of(path);
    struct stat info;
    bool ok = realpath(name, target) && stat(target, &info) == 0 && S_ISREG(info.st_mode);
    free(name);
    if (!ok) return false;
    snprintf(temporary, sizeof temporary, "%.*s.tinfold-fmt-XXXXXX", (int)(strrchr(target, '/') - target + 1), target);
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    ok = write_all(fd, slice_data(data), ld8(data + 16)) && fchmod(fd, info.st_mode & 07777) == 0;
    ok = close(fd) == 0 && ok && rename(temporary, target) == 0;
    if (!ok) unlink(temporary);
    return ok;
}

bool sys_temp_dir(const u8 *path) {
    char *name = text_of(path), owner[32];
    bool ok = mkdir(name, 0700) == 0;
    snprintf(owner, sizeof owner, "%d", (int)getpid());
    char *argv[] = {"/bin/sh", "-c", SEED_WATCH, "sh", owner, name, 0};
    pid_t pid;
    if (ok && (posix_spawn(&pid, argv[0], 0, 0, argv, environ) != 0 || sys_wait((int64_t)pid) != 0)) {
        rmdir(name);
        ok = false;
    }
    free(name);
    return ok;
}

_Static_assert(SHR == 14, "op enum sync");
static volatile sig_atomic_t seed_sigint = 0;
static void on_sigint(int number) { (void)number; seed_sigint = 1; }
void sys_sigint_trap(void) { signal(SIGINT, on_sigint); }
bool sys_sigint_received(void) { return seed_sigint != 0; }
void sys_sigint_reset(void) { seed_sigint = 0; }

#endif /* SEED_PART0 */
