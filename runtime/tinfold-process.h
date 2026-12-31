// Child process lifecycle, exit watching, and process limits
// (docs/TINSTUDY-TINFOLD-SERVER.md Phase 4, docs/NET.md §7).
// Included by tinfold-rt.c after tf_clock_ns and tf_mem_account.
#ifndef TINFOLD_PROCESS_H
#define TINFOLD_PROCESS_H

#include <sys/time.h>
#if defined(__linux__)
#include <sys/epoll.h>
#endif

enum {
    TF_PROC_ERR_INVALID = -1,
    TF_PROC_ERR_PIPE = -2,
    TF_PROC_ERR_START = -3
};

enum {
    TF_STDIO_NULL = 0,
    TF_STDIO_PIPE = 1,
    TF_STDIO_FD = 2
};

// Track live managed child PIDs so legacy `tf_wait` cannot reap a live `Child`
// handle and break the PID-reservation contract. `tf_managed_rwlock` lets
// concurrent `tf_proc_start` calls run in parallel (rdlock) while ensuring
// legacy `tf_wait` (wrlock during lookup) cannot race with an in-flight spawn.
enum { TF_MANAGED_INLINE = 64 };
static pthread_rwlock_t tf_managed_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static TfLock tf_managed_lock = TF_LOCK_INIT;
static pid_t tf_managed_inline[TF_MANAGED_INLINE];
static pid_t *tf_managed_pids = tf_managed_inline;
static size_t tf_managed_len = 0;
static size_t tf_managed_cap = TF_MANAGED_INLINE;
static u64 tf_managed_charged = 0;

static int tf_managed_add(pid_t pid) {
    tf_lock(&tf_managed_lock);
    if (tf_managed_len == tf_managed_cap) {
        size_t new_cap = tf_managed_cap * 2;
        if (new_cap <= tf_managed_cap || new_cap > ((1ull << 62) / sizeof(pid_t))) {
            tf_unlock(&tf_managed_lock);
            return 0;
        }
        u64 new_bytes = (u64)new_cap * (u64)sizeof(pid_t);
        u64 charge = 0;
        if (!tf_mem_try_charge(new_bytes, &charge)) {
            tf_unlock(&tf_managed_lock);
            return 0;
        }
        pid_t *fresh = malloc(new_bytes);
        if (!fresh) {
            if (charge) tf_mem_unaccount(charge);
            tf_unlock(&tf_managed_lock);
            return 0;
        }
        memcpy(fresh, tf_managed_pids, tf_managed_len * sizeof(pid_t));
        if (tf_managed_pids != tf_managed_inline) {
            u64 old_charge = tf_managed_charged;
            free(tf_managed_pids);
            if (old_charge) tf_mem_unaccount(old_charge);
        }
        tf_managed_pids = fresh;
        tf_managed_cap = new_cap;
        tf_managed_charged = charge;
    }
    tf_managed_pids[tf_managed_len++] = pid;
    tf_unlock(&tf_managed_lock);
    return 1;
}

static void tf_managed_remove(pid_t pid) {
    tf_lock(&tf_managed_lock);
    for (size_t i = 0; i < tf_managed_len; i++) {
        if (tf_managed_pids[i] == pid) {
            tf_managed_pids[i] = tf_managed_pids[--tf_managed_len];
            break;
        }
    }
    tf_unlock(&tf_managed_lock);
}

static int tf_proc_is_managed_synced(pid_t pid) {
    pthread_rwlock_wrlock(&tf_managed_rwlock);
    int found = 0;
    tf_lock(&tf_managed_lock);
    for (size_t i = 0; i < tf_managed_len; i++) {
        if (tf_managed_pids[i] == pid) {
            found = 1;
            break;
        }
    }
    tf_unlock(&tf_managed_lock);
    pthread_rwlock_unlock(&tf_managed_rwlock);
    return found;
}

typedef struct {
    u64 stdio_kind[3];
    u64 stdio_fd[3];
    char *program;
    char *cwd;
    char **argv;
    char **envp;
    u64 argc;
    u64 envc;
} TfProcSpec;

static int tf_proc_read_u64(const u8 **cur, const u8 *end, u64 *out) {
    if ((u64)(end - *cur) < 8) return 0;
    *out = get64(*cur);
    *cur += 8;
    return 1;
}

// Returns 1 on success, 0 on invalid spec, -1 on OOM.
static int tf_proc_read_cstr(const u8 **cur, const u8 *end, int allow_empty, int forbid_eq, char **out) {
    u64 len = 0;
    if (!tf_proc_read_u64(cur, end, &len)) return 0;
    if (len > (u64)(end - *cur)) return 0;
    if (!allow_empty && len == 0) return 0;
    if (len > 0 && memchr(*cur, 0, len)) return 0;
    if (forbid_eq && len > 0 && memchr(*cur, '=', len)) return 0;
    char *s = tf_rt_malloc(len + 1);
    if (!s) return -1;
    if (len > 0) memcpy(s, *cur, len);
    s[len] = 0;
    *cur += len;
    *out = s;
    return 1;
}

static void tf_proc_spec_free(TfProcSpec *spec) {
    tf_rt_free(spec->program);
    tf_rt_free(spec->cwd);
    if (spec->argv) {
        // argv[0] aliases spec->program.
        for (u64 i = 1; i < spec->argc + 1; i++) tf_rt_free(spec->argv[i]);
        tf_rt_free(spec->argv);
    }
    if (spec->envp) {
        for (u64 i = 0; i < spec->envc; i++) tf_rt_free(spec->envp[i]);
        tf_rt_free(spec->envp);
    }
    memset(spec, 0, sizeof(*spec));
}

// Returns 1 on success, 0 on invalid spec, -1 on OOM.
static int tf_proc_parse_env_entry(const u8 **cur, const u8 *end, char **out) {
    char *name = NULL;
    char *val = NULL;
    int rc = tf_proc_read_cstr(cur, end, 0, 1, &name);
    if (rc != 1) return rc;
    rc = tf_proc_read_cstr(cur, end, 1, 0, &val);
    if (rc != 1) {
        tf_rt_free(name);
        return rc;
    }
    size_t nlen = strlen(name);
    size_t vlen = strlen(val);
    char *entry = tf_rt_malloc(nlen + 1 + vlen + 1);
    if (!entry) {
        tf_rt_free(name);
        tf_rt_free(val);
        return -1;
    }
    memcpy(entry, name, nlen);
    entry[nlen] = '=';
    memcpy(entry + nlen + 1, val, vlen);
    entry[nlen + 1 + vlen] = 0;
    tf_rt_free(name);
    tf_rt_free(val);
    *out = entry;
    return 1;
}

// Returns 0 on success, TF_PROC_ERR_INVALID or TF_PROC_ERR_START on error.
static int tf_proc_parse_spec(const u8 *ptr, u64 len, TfProcSpec *spec) {
    memset(spec, 0, sizeof(*spec));
    if (!ptr && len > 0) return TF_PROC_ERR_INVALID;
    const u8 *cur = ptr;
    const u8 *end = ptr + len;
    u64 version = 0, has_cwd = 0, argc = 0, envc = 0;
    if (!tf_proc_read_u64(&cur, end, &version) || version != 1) return TF_PROC_ERR_INVALID;
    for (int i = 0; i < 3; i++) {
        if (!tf_proc_read_u64(&cur, end, &spec->stdio_kind[i])) return TF_PROC_ERR_INVALID;
        if (!tf_proc_read_u64(&cur, end, &spec->stdio_fd[i])) return TF_PROC_ERR_INVALID;
        if (spec->stdio_kind[i] > TF_STDIO_FD) return TF_PROC_ERR_INVALID;
        if (spec->stdio_kind[i] == TF_STDIO_FD && spec->stdio_fd[i] > (u64)INT_MAX) {
            return TF_PROC_ERR_INVALID;
        }
    }
    if (!tf_proc_read_u64(&cur, end, &has_cwd) || has_cwd > 1) return TF_PROC_ERR_INVALID;
    if (!tf_proc_read_u64(&cur, end, &argc)) return TF_PROC_ERR_INVALID;
    if (!tf_proc_read_u64(&cur, end, &envc)) return TF_PROC_ERR_INVALID;
    u64 rem = (u64)(end - cur);
    if (argc > rem / 8 || envc > rem / 16) return TF_PROC_ERR_INVALID;
    spec->argc = argc;
    spec->envc = envc;
    int err = TF_PROC_ERR_INVALID;
    int rc = tf_proc_read_cstr(&cur, end, 0, 0, &spec->program);
    if (rc != 1) { if (rc < 0) err = TF_PROC_ERR_START; goto fail; }
    spec->argv = tf_rt_calloc(argc + 2, sizeof(char *));
    if (!spec->argv) { err = TF_PROC_ERR_START; goto fail; }
    spec->argv[0] = spec->program;
    for (u64 i = 0; i < argc; i++) {
        rc = tf_proc_read_cstr(&cur, end, 1, 0, &spec->argv[i + 1]);
        if (rc != 1) { if (rc < 0) err = TF_PROC_ERR_START; goto fail; }
    }
    if (has_cwd) {
        rc = tf_proc_read_cstr(&cur, end, 0, 0, &spec->cwd);
        if (rc != 1) { if (rc < 0) err = TF_PROC_ERR_START; goto fail; }
    }
    spec->envp = tf_rt_calloc(envc + 1, sizeof(char *));
    if (!spec->envp) { err = TF_PROC_ERR_START; goto fail; }
    for (u64 i = 0; i < envc; i++) {
        rc = tf_proc_parse_env_entry(&cur, end, &spec->envp[i]);
        if (rc != 1) { if (rc < 0) err = TF_PROC_ERR_START; goto fail; }
    }
    if (cur != end) goto fail;
    return 0;
fail:
    tf_proc_spec_free(spec);
    return err;
}

static const char *tf_proc_env_path(const TfProcSpec *spec) {
    for (u64 i = 0; i < spec->envc; i++) {
        if (strncmp(spec->envp[i], "PATH=", 5) == 0) return spec->envp[i] + 5;
    }
    const char *p = getenv("PATH");
    return p ? p : "/bin:/usr/bin";
}

static int tf_proc_is_executable(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

// Checks `cand` relative to `cwd` when `cand` is not absolute and `cwd` is set.
static int tf_proc_check_candidate(const char *cwd, const char *cand) {
    if (!cwd || cand[0] == '/') return tf_proc_is_executable(cand);
    size_t clen = strlen(cwd);
    size_t plen = strlen(cand);
    int need_slash = clen > 0 && cwd[clen - 1] != '/';
    char *joined = tf_rt_malloc(clen + (size_t)need_slash + plen + 1);
    if (!joined) return 0;
    memcpy(joined, cwd, clen);
    if (need_slash) joined[clen] = '/';
    memcpy(joined + clen + (size_t)need_slash, cand, plen + 1);
    int ok = tf_proc_is_executable(joined);
    tf_rt_free(joined);
    return ok;
}

// Resolves `program` against PATH when it has no '/'. Relative and empty PATH
// entries are checked against `spec->cwd` to match execution after `chdir`.
static char *tf_proc_resolve_exec(const TfProcSpec *spec) {
    if (strchr(spec->program, '/')) {
        size_t n = strlen(spec->program);
        char *copy = tf_rt_malloc(n + 1);
        if (!copy) return NULL;
        memcpy(copy, spec->program, n + 1);
        return copy;
    }
    const char *path = tf_proc_env_path(spec);
    size_t plen = strlen(spec->program);
    for (;;) {
        size_t n = strcspn(path, ":");
        size_t dlen = n > 0 ? n : 1;
        const char *dir = n > 0 ? path : ".";
        int need_slash = dir[dlen - 1] != '/';
        char *cand = tf_rt_malloc(dlen + (size_t)need_slash + plen + 1);
        if (!cand) return NULL;
        memcpy(cand, dir, dlen);
        if (need_slash) cand[dlen] = '/';
        memcpy(cand + dlen + (size_t)need_slash, spec->program, plen + 1);
        if (tf_proc_check_candidate(spec->cwd, cand)) return cand;
        tf_rt_free(cand);
        if (path[n] == 0) return NULL;
        path += n + 1;
    }
}

static void tf_proc_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int tf_proc_pipe_cloexec(int fds[2]) {
#if defined(__linux__)
    return pipe2(fds, O_CLOEXEC) == 0 ? 0 : -1;
#else
    if (pipe(fds) != 0) return -1;
    tf_proc_set_cloexec(fds[0]);
    tf_proc_set_cloexec(fds[1]);
    return 0;
#endif
}

// Guarantees the returned fd is >= 3 and FD_CLOEXEC, closing `orig` if moved.
static int tf_proc_dup_high_cloexec(int orig, int close_orig) {
    if (orig >= 3 && close_orig) {
        tf_proc_set_cloexec(orig);
        return orig;
    }
    int duped = fcntl(orig, F_DUPFD_CLOEXEC, 3);
    if (close_orig) close(orig);
    return duped;
}

static void tf_proc_close_fds(int fds[3]) {
    for (int i = 0; i < 3; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
            fds[i] = -1;
        }
    }
}

// Creates a child-stdin stream whose parent write end reports EPIPE instead of
// raising SIGPIPE, without changing process-wide SIGPIPE handling.
static int tf_proc_stdin_pipe(int *child_fd, int *parent_fd) {
#if defined(__linux__)
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -1;
    (void)shutdown(sv[0], SHUT_WR);
    (void)shutdown(sv[1], SHUT_RD);
    *child_fd = sv[0];
    *parent_fd = sv[1];
    return 0;
#else
    int p[2];
    if (tf_proc_pipe_cloexec(p) != 0) return -1;
#ifdef F_SETNOSIGPIPE
    (void)fcntl(p[1], F_SETNOSIGPIPE, 1);
#endif
    *child_fd = p[0];
    *parent_fd = p[1];
    return 0;
#endif
}

static int tf_proc_setup_stdio(const TfProcSpec *spec, int child_src[3], int parent_fds[3]) {
    for (int i = 0; i < 3; i++) {
        child_src[i] = -1;
        parent_fds[i] = -1;
    }
    // Validate and duplicate caller-supplied descriptors before opening any
    // temporary streams so a new fd can never masquerade as a supplied one.
    for (int i = 0; i < 3; i++) {
        if (spec->stdio_kind[i] == TF_STDIO_FD) {
            if (fcntl((int)spec->stdio_fd[i], F_GETFD) < 0) return TF_PROC_ERR_INVALID;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (spec->stdio_kind[i] == TF_STDIO_FD) {
            int duped = tf_proc_dup_high_cloexec((int)spec->stdio_fd[i], 0);
            if (duped < 0) {
                tf_proc_close_fds(child_src);
                return TF_PROC_ERR_INVALID;
            }
            child_src[i] = duped;
        }
    }
    for (int i = 0; i < 3; i++) {
        u64 kind = spec->stdio_kind[i];
        if (kind == TF_STDIO_NULL) {
            int flags = (i == 0 ? O_RDONLY : O_WRONLY) | O_CLOEXEC;
            int fd = open("/dev/null", flags);
            if (fd < 0) goto pipe_fail;
            child_src[i] = tf_proc_dup_high_cloexec(fd, 1);
            if (child_src[i] < 0) goto pipe_fail;
        } else if (kind == TF_STDIO_PIPE) {
            int cfd = -1, pfd = -1;
            if (i == 0) {
                if (tf_proc_stdin_pipe(&cfd, &pfd) != 0) goto pipe_fail;
            } else {
                int p[2];
                if (tf_proc_pipe_cloexec(p) != 0) goto pipe_fail;
                cfd = p[1];
                pfd = p[0];
            }
            parent_fds[i] = pfd;
            child_src[i] = tf_proc_dup_high_cloexec(cfd, 1);
            if (child_src[i] < 0) goto pipe_fail;
        }
    }
    return 0;
pipe_fail:
    tf_proc_close_fds(child_src);
    tf_proc_close_fds(parent_fds);
    return TF_PROC_ERR_PIPE;
}

#if defined(__APPLE__)
static int tf_proc_spawn_os(const TfProcSpec *spec, const char *exec_path, int child_src[3], pid_t *out_pid) {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&fa) != 0) return TF_PROC_ERR_START;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return TF_PROC_ERR_START;
    }
    sigset_t all, empty;
    sigfillset(&all);
    sigemptyset(&empty);
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
    int rc = posix_spawnattr_setflags(&attr, flags);
    if (rc == 0) rc = posix_spawnattr_setsigdefault(&attr, &all);
    if (rc == 0) rc = posix_spawnattr_setsigmask(&attr, &empty);
    for (int i = 0; rc == 0 && i < 3; i++) {
        rc = posix_spawn_file_actions_adddup2(&fa, child_src[i], i);
    }
    if (rc == 0 && spec->cwd) {
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
        rc = posix_spawn_file_actions_addchdir(&fa, spec->cwd);
#else
        rc = posix_spawn_file_actions_addchdir_np(&fa, spec->cwd);
#endif
    }
    if (rc == 0) {
        rc = posix_spawn(out_pid, exec_path, &fa, &attr, spec->argv, spec->envp);
    }
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    return rc == 0 ? 0 : TF_PROC_ERR_START;
}
#else
// Async-signal-safe dirent64 layout for closing inherited fds without malloc.
struct tf_linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static int tf_proc_parse_fd(const char *s) {
    if (!s[0]) return -1;
    int val = 0;
    for (size_t i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return -1;
        if (val > (INT_MAX - (c - '0')) / 10) return -1;
        val = val * 10 + (c - '0');
    }
    return val;
}

static int tf_proc_close_fds_fallback(int keep_fd) {
    int dirfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd >= 0) {
        char buf[4096];
        for (;;) {
            long n = syscall(SYS_getdents64, dirfd, buf, sizeof(buf));
            if (n <= 0) break;
            for (long pos = 0; pos < n; ) {
                struct tf_linux_dirent64 *d = (struct tf_linux_dirent64 *)(buf + pos);
                int fd = tf_proc_parse_fd(d->d_name);
                if (fd >= 3 && fd != dirfd && fd != keep_fd) close(fd);
                pos += d->d_reclen;
            }
        }
        close(dirfd);
        return 1;
    }
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit <= 0 || limit > 65536) return 0;
    for (int fd = 3; fd < (int)limit; fd++) {
        if (fd != keep_fd) close(fd);
    }
    return 1;
}

static int tf_proc_close_fds_except(int keep_fd) {
#ifdef SYS_close_range
    int ok1 = 1;
    if (keep_fd > 3) ok1 = (syscall(SYS_close_range, 3u, (unsigned int)(keep_fd - 1), 0) == 0);
    int ok2 = (syscall(SYS_close_range, (unsigned int)(keep_fd + 1), ~0u, 0) == 0);
    if (ok1 && ok2) return 1;
#endif
    return tf_proc_close_fds_fallback(keep_fd);
}

static void tf_proc_child_fail(int err_fd, int err) {
    ssize_t wr = write(err_fd, &err, sizeof(err));
    (void)wr;
    _exit(127);
}

static int tf_proc_spawn_os(const TfProcSpec *spec, const char *exec_path, int child_src[3], pid_t *out_pid) {
    int errp[2];
    if (tf_proc_pipe_cloexec(errp) != 0) return TF_PROC_ERR_PIPE;
    errp[1] = tf_proc_dup_high_cloexec(errp[1], 1);
    if (errp[1] < 0) {
        close(errp[0]);
        return TF_PROC_ERR_PIPE;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(errp[0]);
        close(errp[1]);
        return TF_PROC_ERR_START;
    }
    if (pid == 0) {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        for (int sig = 1; sig < NSIG; sig++) {
            if (sig != SIGKILL && sig != SIGSTOP) (void)sigaction(sig, &dfl, NULL);
        }
        sigset_t empty;
        sigemptyset(&empty);
        (void)sigprocmask(SIG_SETMASK, &empty, NULL);
        for (int i = 0; i < 3; i++) {
            if (dup2(child_src[i], i) < 0) tf_proc_child_fail(errp[1], errno);
        }
        if (!tf_proc_close_fds_except(errp[1])) tf_proc_child_fail(errp[1], EMFILE);
        if (spec->cwd && chdir(spec->cwd) != 0) tf_proc_child_fail(errp[1], errno);
        execve(exec_path, spec->argv, spec->envp);
        tf_proc_child_fail(errp[1], errno);
    }
    close(errp[1]);
    int child_err = 0;
    ssize_t n;
    do {
        n = read(errp[0], &child_err, sizeof(child_err));
    } while (n < 0 && errno == EINTR);
    close(errp[0]);
    if (n != 0) {
        if (n < 0) (void)kill(pid, SIGKILL);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return TF_PROC_ERR_START;
    }
    *out_pid = pid;
    return 0;
}
#endif

// Ensures exited children remain waitable zombies rather than being
// auto-reaped by the kernel when the parent inherited SIGCHLD = SIG_IGN or SA_NOCLDWAIT.
static void tf_proc_ensure_waitable_sigchld(void) {
    struct sigaction cur;
    if (sigaction(SIGCHLD, NULL, &cur) != 0) return;
    if (cur.sa_handler == SIG_IGN || (cur.sa_flags & SA_NOCLDWAIT)) {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        (void)sigaction(SIGCHLD, &dfl, NULL);
    }
}

// Starts a child from the packed command spec and writes `(pid, stdin, stdout, stderr)`
// as 4 little-endian u64 words into `out` (32 bytes, fd slots are -1 when not Pipe).
int64_t tf_proc_start(const u8 *spec_ptr, u64 spec_len, u8 *out_ptr, u64 out_len) {
    if (out_len < 32) return TF_PROC_ERR_INVALID;
    tf_proc_ensure_waitable_sigchld();
    TfProcSpec spec;
    int parse_rc = tf_proc_parse_spec(spec_ptr, spec_len, &spec);
    if (parse_rc != 0) return parse_rc;
    char *exec_path = tf_proc_resolve_exec(&spec);
    if (!exec_path) {
        tf_proc_spec_free(&spec);
        return TF_PROC_ERR_START;
    }
    int child_src[3] = {-1, -1, -1};
    int parent_fds[3] = {-1, -1, -1};
    int rc = tf_proc_setup_stdio(&spec, child_src, parent_fds);
    if (rc != 0) {
        tf_rt_free(exec_path);
        tf_proc_spec_free(&spec);
        return rc;
    }
    pid_t pid = 0;
    pthread_rwlock_rdlock(&tf_managed_rwlock);
    rc = tf_proc_spawn_os(&spec, exec_path, child_src, &pid);
    int registered = (rc == 0) ? tf_managed_add(pid) : 0;
    pthread_rwlock_unlock(&tf_managed_rwlock);
    tf_proc_close_fds(child_src);
    tf_rt_free(exec_path);
    tf_proc_spec_free(&spec);
    if (rc != 0) {
        tf_proc_close_fds(parent_fds);
        return rc;
    }
    if (!registered) {
        (void)kill(pid, SIGKILL);
        tf_proc_close_fds(parent_fds);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return TF_PROC_ERR_START;
    }
    put64(out_ptr + 0, (u64)pid);
    put64(out_ptr + 8, (u64)(int64_t)parent_fds[0]);
    put64(out_ptr + 16, (u64)(int64_t)parent_fds[1]);
    put64(out_ptr + 24, (u64)(int64_t)parent_fds[2]);
    return 0;
}

void tf_proc_stop(u64 pid) {
    if (pid > 0 && pid <= (u64)INT32_MAX) {
        (void)kill((pid_t)pid, SIGKILL);
    }
}

// Reaps `pid`. Bits 0-7: the exit status or signal. Bits 8-9: 0 = exit status,
// 1 = signal, 2 = wait error. Bits 10-63: its CPU time in microseconds (enough
// for 570 years), with that of the children it waited for.
// Keeps `pid` in the managed set until `wait4` finishes so concurrent legacy
// `tf_wait` calls cannot steal the reap while `reap` is waiting.
u64 tf_proc_reap(u64 pid) {
    if (pid == 0 || pid > (u64)INT32_MAX) return 2 << 8;
    int status = 0;
    struct rusage used;
    pid_t w;
    do {
        w = wait4((pid_t)pid, &status, 0, &used);
    } while (w < 0 && errno == EINTR);
    tf_managed_remove((pid_t)pid);
    if (w < 0) return 2 << 8;
    u64 cpu_us = (u64)(used.ru_utime.tv_sec + used.ru_stime.tv_sec) * 1000000
        + (u64)(used.ru_utime.tv_usec + used.ru_stime.tv_usec);
    u64 how = 2 << 8;
    if (WIFEXITED(status)) how = (u64)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) how = 1 << 8 | (u64)WTERMSIG(status);
    return cpu_us << 10 | how;
}

// Ends the calling process with SIGALRM after `seconds`, whatever its code is
// doing then, and also after an `exec`. The CPU profiler does it while it samples.
void tf_die_after(u64 seconds) {
    if (seconds == 0) {
        (void)kill(getpid(), SIGKILL);
        _exit(128 + SIGKILL);
    }
    sigset_t alrm;
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    (void)pthread_sigmask(SIG_BLOCK, &alrm, NULL);
    u64 clamped = seconds > 100000000ull ? 100000000ull : seconds;
    tf_limit_life(clamped);
    (void)pthread_sigmask(SIG_UNBLOCK, &alrm, NULL);
}

#if defined(__linux__)
// Waits for a child, leaves it to be reaped, and closes its end of a socket, so the
// other end is readable.
static void *tf_proc_report_exit(void *arg) {
    pid_t pid = (pid_t)((uintptr_t)arg >> 32);
    int fd = (int)((uintptr_t)arg & 0xffffffffu);
    siginfo_t info;
    while (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT) != 0 && errno == EINTR) {}
    close(fd);
    return NULL;
}

// Stands in for a pidfd of a child with a thread that waits. The thread ends with the
// child, even if nobody watches it any more. Takes no signals from the program.
static int tf_proc_exit_socket(pid_t pid) {
    siginfo_t info;
    info.si_pid = 0;
    if (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT | WNOHANG) != 0) {
        if (errno == ECHILD && kill(pid, 0) != 0 && errno == ESRCH) return -1;
        errno = ENOTSUP;
        return -1;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -1;
    if (info.si_pid == pid) {
        // It has ended already. A closed end is readable too.
        close(sv[1]);
        return sv[0];
    }
    void *arg = (void *)((uintptr_t)pid << 32 | (uintptr_t)sv[1]);
    pthread_attr_t attr;
    pthread_t thread;
    sigset_t all, before;
    sigfillset(&all);
    int rc = pthread_attr_init(&attr);
    if (rc == 0) {
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        (void)pthread_attr_setstacksize(&attr, 128 * 1024);
        (void)pthread_sigmask(SIG_SETMASK, &all, &before);
        rc = pthread_create(&thread, &attr, tf_proc_report_exit, arg);
        (void)pthread_sigmask(SIG_SETMASK, &before, NULL);
        pthread_attr_destroy(&attr);
    }
    if (rc == 0) return sv[0];
    close(sv[0]);
    close(sv[1]);
    errno = rc;
    return -1;
}

// A descriptor that is readable once the child `pid` has ended. gVisor, which some hosts
// run containers in, has no pidfds.
static int tf_proc_exit_fd(pid_t pid) {
#if defined(SYS_pidfd_open)
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    return tf_proc_exit_socket(pid);
}
#endif

int64_t tf_proc_watch_open(void) {
#if defined(__APPLE__)
    int fd = kqueue();
    if (fd >= 0) tf_proc_set_cloexec(fd);
    return fd;
#elif defined(__linux__)
    return epoll_create1(EPOLL_CLOEXEC);
#else
    return -1;
#endif
}

// Returns -1 on error, 0 if already exited (ESRCH), 1 if registered without a
// separate fd (macOS kqueue), or `pfd + 2` if registered with a descriptor (Linux).
int64_t tf_proc_watch_add(u64 wfd, u64 pid) {
    if (pid == 0 || pid > (u64)INT32_MAX || wfd > (u64)INT_MAX) return -1;
#if defined(__APPLE__)
    struct kevent ev;
    EV_SET(&ev, (pid_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, 0);
    int rc;
    do {
        rc = kevent((int)wfd, &ev, 1, NULL, 0, NULL);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) return errno == ESRCH ? 0 : -1;
    return 1;
#elif defined(__linux__)
    int pfd = tf_proc_exit_fd((pid_t)pid);
    if (pfd < 0) return errno == ESRCH ? 0 : -1;
    tf_proc_set_cloexec(pfd);
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = ((u64)(uint32_t)pfd << 32) | (u64)(uint32_t)pid;
    if (epoll_ctl((int)wfd, EPOLL_CTL_ADD, pfd, &ev) != 0) {
        close(pfd);
        return -1;
    }
    return (int64_t)pfd + 2;
#else
    (void)wfd;
    (void)pid;
    return -1;
#endif
}

void tf_proc_watch_del(u64 wfd, u64 pfd) {
#if defined(__linux__)
    if (wfd <= (u64)INT_MAX && pfd <= (u64)INT_MAX) {
        (void)epoll_ctl((int)wfd, EPOLL_CTL_DEL, (int)pfd, NULL);
        close((int)pfd);
    }
#else
    (void)wfd;
    (void)pfd;
#endif
}

// Writes `(pid, pfd_or_max)` as 2 little-endian u64 words into `out` (16 bytes).
// Returns 1 on exit event, 0 on timeout, -1 on error.
int64_t tf_proc_watch_wait(u64 wfd, int64_t timeout_ms, u8 *out_ptr, u64 out_len) {
    if (out_len < 16 || wfd > (u64)INT_MAX) return -1;
    u64 deadline_ns = tf_wait_deadline(timeout_ms);
    for (;;) {
        int rem_ms = tf_wait_left_ms(deadline_ns);
#if defined(__APPLE__)
        struct kevent ev;
        struct timespec ts;
        struct timespec *tsp = NULL;
        if (rem_ms >= 0) {
            ts.tv_sec = rem_ms / 1000;
            ts.tv_nsec = (rem_ms % 1000) * 1000000L;
            tsp = &ts;
        }
        int rc = kevent((int)wfd, NULL, 0, &ev, 1, tsp);
        if (rc < 0 && errno == EINTR) continue;
        if (rc == 0 && tf_clock_ns(CLOCK_MONOTONIC) < deadline_ns) continue;
        if (rc <= 0) return rc;
        if (ev.flags & EV_ERROR) return -1;
        put64(out_ptr + 0, (u64)ev.ident);
        put64(out_ptr + 8, UINT64_MAX);
        return 1;
#elif defined(__linux__)
        struct epoll_event ev;
        int rc = epoll_wait((int)wfd, &ev, 1, rem_ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc == 0 && tf_clock_ns(CLOCK_MONOTONIC) < deadline_ns) continue;
        if (rc <= 0) return rc;
        int pfd = (int)(uint32_t)(ev.data.u64 >> 32);
        u64 pid = (u64)(uint32_t)(ev.data.u64 & 0xffffffffull);
        (void)epoll_ctl((int)wfd, EPOLL_CTL_DEL, pfd, NULL);
        close(pfd);
        put64(out_ptr + 0, pid);
        put64(out_ptr + 8, (u64)(uint32_t)pfd);
        return 1;
#else
        (void)rem_ms;
        return -1;
#endif
    }
}

void tf_proc_watch_close(u64 wfd) {
    if (wfd <= (u64)INT_MAX) close((int)wfd);
}

#endif // TINFOLD_PROCESS_H
