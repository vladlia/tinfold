#include "seed.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <sched.h>
#endif

extern char **environ;

static bool g_verbose = false;
static uint64_t g_start_us = 0;
static volatile sig_atomic_t g_sigint = 0;

const char *const SEED_TEMP_DIR_WATCH =
    "(while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; rm -rf -- \"$2\") </dev/null >/dev/null 2>&1 &";

uint64_t os_clock_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_nsec / 1000ull;
}

static void ensure_start(void) {
    if (!g_start_us) g_start_us = os_clock_us();
}

void seed_set_verbose(bool on) {
    ensure_start();
    g_verbose = on;
}

bool seed_verbose(void) {
    return g_verbose;
}

uint64_t os_elapsed_us(void) {
    ensure_start();
    return os_clock_us() - g_start_us;
}

uint64_t os_elapsed_ms(void) {
    return os_elapsed_us() / 1000ull;
}

void seed_log(const char *fmt, ...) {
    if (!g_verbose) return;
    fprintf(stderr, "seed: %8llu ms ", (unsigned long long)os_elapsed_ms());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

uint64_t os_unix_time(void) {
    return (uint64_t)time(NULL);
}

uint64_t os_unix_time_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return (uint64_t)time(NULL) * 1000ULL;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

uint64_t os_host_target(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__linux__) && defined(__x86_64__)
    return 2;
#else
    return 0;
#endif
}

uint64_t os_baseline_cpu_features(void) {
#if defined(__aarch64__)
    return 8;
#elif defined(__x86_64__)
    return 1;
#else
    return 0;
#endif
}

#if defined(__linux__)
static uint64_t linux_cgroup_cpu_quota(void) {
    /* Try cgroup v2 cpu.max first (via /proc/self/cgroup or root), then v1 cfs_quota_us. */
    char path[PATH_MAX];
    const char *candidates[2] = {"/sys/fs/cgroup/cpu.max", NULL};
    FILE *cg = fopen("/proc/self/cgroup", "r");
    if (cg) {
        char line[512];
        while (fgets(line, sizeof(line), cg)) {
            if (strncmp(line, "0::", 3) == 0) {
                char *p = line + 3;
                size_t len = strlen(p);
                while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r')) p[--len] = '\0';
                if (len > 0 && p[0] == '/') {
                    int n = snprintf(path, sizeof(path), "/sys/fs/cgroup%s/cpu.max", p);
                    if (n > 0 && (size_t)n < sizeof(path)) {
                        candidates[1] = candidates[0];
                        candidates[0] = path;
                    }
                }
                break;
            }
        }
        fclose(cg);
    }
    for (int i = 0; i < 2; i++) {
        if (!candidates[i]) continue;
        FILE *f = fopen(candidates[i], "r");
        if (!f) continue;
        char qbuf[64];
        unsigned long long period = 0;
        int got = fscanf(f, "%63s %llu", qbuf, &period);
        fclose(f);
        if (got == 2 && strcmp(qbuf, "max") != 0 && period > 0) {
            char *end = NULL;
            unsigned long long quota = strtoull(qbuf, &end, 10);
            if (end && *end == '\0' && quota > 0) {
                uint64_t cpus = (uint64_t)((quota + period - 1ull) / period);
                return cpus > 0 ? cpus : 1u;
            }
        }
    }
    return 0;
}
#endif

uint64_t os_cpu_count(void) {
    uint64_t count = 0;
#if defined(__linux__)
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) count = (uint64_t)n;
    }
#endif
    if (count == 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        count = n > 0 ? (uint64_t)n : 1u;
    }
#if defined(__linux__)
    uint64_t quota = linux_cgroup_cpu_quota();
    if (quota > 0 && quota < count) count = quota;
#endif
    return count > 0 ? count : 1u;
}

bool os_exe_path(char *buf, size_t cap) {
#if defined(__APPLE__)
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(buf, &sz) != 0) return false;
    return true;
#else
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n <= 0 || (size_t)n >= cap) return false;
    buf[n] = '\0';
    return true;
#endif
}

bool os_realpath(const char *path, char *out, size_t cap) {
    char tmp[PATH_MAX];
    if (!realpath(path, tmp)) return false;
    size_t len = strlen(tmp);
    if (len + 1 > cap) return false;
    memcpy(out, tmp, len + 1);
    return true;
}

bool os_file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

bool os_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool os_read_file(Arena *a, const char *path, Str *out, char *err, size_t err_cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_cap) snprintf(err, err_cap, "%s", strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        if (err && err_cap) snprintf(err, err_cap, "%s", strerror(e));
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        if (err && err_cap) snprintf(err, err_cap, "is a directory");
        return false;
    }
    size_t hint = (S_ISREG(st.st_mode) && st.st_size > 0) ? (size_t)st.st_size + 1u : 4096u;
    Buf tmp;
    buf_init(&tmp, hint);
    for (;;) {
        buf_reserve(&tmp, 4096u);
        size_t avail = tmp.cap - tmp.len;
        ssize_t n = read(fd, tmp.data + tmp.len, avail);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            buf_free(&tmp);
            if (err && err_cap) snprintf(err, err_cap, "%s", strerror(e));
            return false;
        }
        if (n == 0) break;
        tmp.len += (size_t)n;
    }
    close(fd);
    char *buf = (char *)arena_alloc_raw(a, tmp.len + 1u, 1);
    if (tmp.len > 0) memcpy(buf, tmp.data, tmp.len);
    buf[tmp.len] = '\0';
    out->ptr = buf;
    out->len = (uint32_t)tmp.len;
    buf_free(&tmp);
    return true;
}

/* Strict RFC 3629 UTF-8 validation matching Rust std::str::from_utf8 */
bool os_valid_utf8(const uint8_t *s, size_t len, size_t *err_start, size_t *err_end) {
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = s[i];
        if (b0 < 0x80) {
            i++;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = (i + 1 >= len) ? len : i + 1;
                return false;
            }
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 1 >= len) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = len;
                return false;
            }
            uint8_t b1 = s[i + 1];
            bool ok1 = (b0 == 0xE0) ? (b1 >= 0xA0 && b1 <= 0xBF)
                     : (b0 == 0xED) ? (b1 >= 0x80 && b1 <= 0x9F)
                                    : ((b1 & 0xC0) == 0x80);
            if (!ok1) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = i + 1;
                return false;
            }
            if (i + 2 >= len || (s[i + 2] & 0xC0) != 0x80) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = (i + 2 >= len) ? len : i + 2;
                return false;
            }
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 1 >= len) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = len;
                return false;
            }
            uint8_t b1 = s[i + 1];
            bool ok1 = (b0 == 0xF0) ? (b1 >= 0x90 && b1 <= 0xBF)
                     : (b0 == 0xF4) ? (b1 >= 0x80 && b1 <= 0x8F)
                                    : ((b1 & 0xC0) == 0x80);
            if (!ok1) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = i + 1;
                return false;
            }
            if (i + 2 >= len || (s[i + 2] & 0xC0) != 0x80) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = (i + 2 >= len) ? len : i + 2;
                return false;
            }
            if (i + 3 >= len || (s[i + 3] & 0xC0) != 0x80) {
                if (err_start) *err_start = i;
                if (err_end) *err_end = (i + 3 >= len) ? len : i + 3;
                return false;
            }
            i += 4;
        } else {
            if (err_start) *err_start = i;
            if (err_end) *err_end = i + 1;
            return false;
        }
    }
    return true;
}

bool os_random(uint8_t *buf, size_t len) {
    for (size_t at = 0; at < len; at += 256) {
        size_t chunk = len - at < 256 ? len - at : 256;
        if (getentropy(buf + at, chunk) != 0) return false;
    }
    return true;
}

static void on_sigint(int sig) {
    (void)sig;
    g_sigint = 1;
}

void os_sigint_trap(void) {
    signal(SIGINT, on_sigint);
}

bool os_sigint_received(void) {
    return g_sigint != 0;
}

void os_sigint_reset(void) {
    g_sigint = 0;
}

int os_spawn_start(char *const argv[]) {
    if (!argv || !argv[0]) return -1;
    pid_t pid = -1;
    posix_spawnattr_t attr;
    bool have_attr = false;
    if (posix_spawnattr_init(&attr) == 0) {
        sigset_t def_sigs;
        sigemptyset(&def_sigs);
        sigaddset(&def_sigs, SIGPIPE);
        if (posix_spawnattr_setsigdefault(&attr, &def_sigs) == 0 &&
            posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF) == 0) {
            have_attr = true;
        } else {
            posix_spawnattr_destroy(&attr);
        }
    }
    int rc = posix_spawnp(&pid, argv[0], NULL, have_attr ? &attr : NULL, argv, environ);
    if (have_attr) posix_spawnattr_destroy(&attr);
    if (rc != 0) return -1;
    return (int)pid;
}

int os_wait(int pid) {
    if (pid <= 0) return -1;
    int status = 0;
    pid_t done;
    do {
        done = waitpid((pid_t)pid, &status, 0);
    } while (done < 0 && errno == EINTR);
    return (done > 0 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;
}

void os_exec(char *const argv[]) {
    if (argv && argv[0]) {
        signal(SIGPIPE, SIG_DFL);
        execvp(argv[0], argv);
    }
}

static bool write_all_fd(int fd, const uint8_t *data, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

bool os_temp_dir(const char *path) {
    if (mkdir(path, 0700) != 0) return false;
    char owner[32];
    snprintf(owner, sizeof(owner), "%d", (int)getpid());
    char *argv[] = {"/bin/sh", "-c", (char *)SEED_TEMP_DIR_WATCH, "sh", owner, (char *)path, NULL};
    pid_t pid = -1;
    if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0 || os_wait((int)pid) != 0) {
        rmdir(path);
        return false;
    }
    return true;
}

bool os_replace_file(const char *path, const uint8_t *data, size_t len) {
    char target[PATH_MAX];
    char temporary[PATH_MAX + 64];
    struct stat info;
    if (!realpath(path, target) || stat(target, &info) != 0 || !S_ISREG(info.st_mode)) {
        return false;
    }
    const char *slash = strrchr(target, '/');
    int dir_len = slash ? (int)(slash - target + 1) : 0;
    snprintf(temporary, sizeof(temporary), "%.*s.tinfold-fmt-XXXXXX", dir_len, target);
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    bool ok = write_all_fd(fd, data, len) && fchmod(fd, info.st_mode & 07777) == 0 && fsync(fd) == 0;
    ok = (close(fd) == 0) && ok && (rename(temporary, target) == 0);
    if (!ok) unlink(temporary);
    return ok;
}

bool os_remove_dir_all(const char *path) {
    DIR *d = opendir(path);
    if (!d) return unlink(path) == 0;
    struct dirent *ent;
    char child[PATH_MAX];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            os_remove_dir_all(child);
        } else {
            unlink(child);
        }
    }
    closedir(d);
    return rmdir(path) == 0;
}
