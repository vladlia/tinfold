// Nonblocking event loop, wakeup, process-watch, and page-discard runtime
// helpers for std/net/loop (docs/NET.md §7). Included from tinfold-rt.c.
#ifndef TINFOLD_LOOP_H
#define TINFOLD_LOOP_H

#include <netdb.h>
#include <poll.h>
#include <sys/un.h>
#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif

enum {
    TF_EV_READ = 1,
    TF_EV_WRITE = 2,
    TF_EV_EOF = 4,
    TF_EV_ERR = 8,
    TF_EV_WAKE = 16,
    TF_EV_EXIT = 32,
    TF_EV_SIGNAL = 64,
    TF_STOP_TOKEN = 1
};

static _Atomic int tf_loop_sigpipe_flag = 0;
static TfLock tf_loop_sig_lock = TF_LOCK_INIT;

static void tf_loop_ignore_sigpipe(void) {
    if (atomic_load_explicit(&tf_loop_sigpipe_flag, memory_order_acquire)) return;
    tf_lock(&tf_loop_sig_lock);
    if (!atomic_load_explicit(&tf_loop_sigpipe_flag, memory_order_relaxed)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPIPE, &sa, 0);
        atomic_store_explicit(&tf_loop_sigpipe_flag, 1, memory_order_release);
    }
    tf_unlock(&tf_loop_sig_lock);
}

static int tf_loop_sigpipe_ignored(void) {
    return atomic_load_explicit(&tf_loop_sigpipe_flag, memory_order_acquire);
}

u64 tf_page_size(void) {
    return tf_rt_page_size();
}

void tf_pages_discard(u8 *ptr, u64 len) {
    if (!ptr || !len) return;
    u64 page = tf_page_size();
    uintptr_t raw_start = (uintptr_t)ptr;
    uintptr_t raw_end = raw_start + (uintptr_t)len;
    if (raw_end < raw_start) return;
    uintptr_t start = (raw_start + page - 1) & ~(uintptr_t)(page - 1);
    uintptr_t end = raw_end & ~(uintptr_t)(page - 1);
    if (end <= start) return;
#if defined(__APPLE__)
    madvise((void *)start, (size_t)(end - start), MADV_FREE_REUSABLE);
#elif defined(__linux__)
    madvise((void *)start, (size_t)(end - start), MADV_DONTNEED);
#endif
}

static void tf_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int tf_set_cloexec_checked(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

static int tf_set_nosigpipe_checked(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0;
#else
    (void)fd;
    return 1;
#endif
}

int64_t tf_loop_open(void) {
    tf_loop_ignore_sigpipe();
#if defined(__APPLE__)
    int fd = kqueue();
    if (fd < 0) return -1;
    tf_set_cloexec(fd);
    return (int64_t)fd;
#elif defined(__linux__)
    int fd = epoll_create1(EPOLL_CLOEXEC);
    return fd < 0 ? -1 : (int64_t)fd;
#endif
}

int64_t tf_loop_wake_open(u64 loop_fd) {
#if defined(__APPLE__)
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0);
    if (kevent((int)loop_fd, &ev, 1, 0, 0, 0) < 0) return -1;
    return (int64_t)loop_fd;
#elif defined(__linux__)
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = 0;
    if (epoll_ctl((int)loop_fd, EPOLL_CTL_ADD, efd, &ev) < 0) {
        close(efd);
        return -1;
    }
    return (int64_t)efd;
#endif
}

void tf_loop_wake(u64 wake_fd) {
#if defined(__APPLE__)
    struct kevent ev;
    EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0);
    kevent((int)wake_fd, &ev, 1, 0, 0, 0);
#elif defined(__linux__)
    uint64_t one = 1;
    ssize_t r;
    do {
        r = write((int)wake_fd, &one, sizeof(one));
    } while (r < 0 && errno == EINTR);
    (void)r;
#endif
}

void tf_loop_close(u64 loop_fd, u64 wake_fd) {
    if (wake_fd != loop_fd) close((int)wake_fd);
    close((int)loop_fd);
}

// `fd_and_op` packs `(fd << 4) | op`.
// op: 0/4 = ET read+write, 1 = listener ET read, 2 = adopted ET read, 3 = adopted ET write,
//     5 = delete, 6 = LT add read, 7 = LT mod read, 8 = LT mod read+write, 9 = LT mod write,
//     10 = LT add write, 11 = LT add read+write.
u8 tf_loop_ctl(u64 loop_fd, u64 fd_and_op, u64 token) {
    int lfd = (int)loop_fd;
    int fd = (int)(fd_and_op >> 4);
    u64 op = fd_and_op & 15u;
#if defined(__APPLE__)
    struct kevent evs[2];
    if (op == 5) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, 0);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, 0);
        kevent(lfd, &evs[0], 1, 0, 0, 0);
        kevent(lfd, &evs[1], 1, 0, 0, 0);
        return 1;
    }
    if (op == 6) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, (void *)(uintptr_t)token);
        return kevent(lfd, evs, 1, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 7) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, (void *)(uintptr_t)token);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, 0);
        int ok = kevent(lfd, &evs[0], 1, 0, 0, 0) == 0;
        kevent(lfd, &evs[1], 1, 0, 0, 0);
        return ok ? 1 : 0;
    }
    if (op == 8 || op == 11) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, (void *)(uintptr_t)token);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_ADD, 0, 0, (void *)(uintptr_t)token);
        return kevent(lfd, evs, 2, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 9) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_DISABLE, 0, 0, 0);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_ADD, 0, 0, (void *)(uintptr_t)token);
        kevent(lfd, &evs[0], 1, 0, 0, 0);
        return kevent(lfd, &evs[1], 1, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 10) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_WRITE, EV_ADD, 0, 0, (void *)(uintptr_t)token);
        return kevent(lfd, evs, 1, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 1 || op == 2) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)token);
        return kevent(lfd, evs, 1, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 3) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)token);
        return kevent(lfd, evs, 1, 0, 0, 0) == 0 ? 1 : 0;
    }
    if (op == 0 || op == 4) {
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)token);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, (void *)(uintptr_t)token);
        if (kevent(lfd, evs, 2, 0, 0, 0) == 0) return 1;
        EV_SET(&evs[0], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, 0);
        EV_SET(&evs[1], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, 0);
        kevent(lfd, &evs[0], 1, 0, 0, 0);
        kevent(lfd, &evs[1], 1, 0, 0, 0);
        return 0;
    }
    return 0;
#elif defined(__linux__)
    if (op == 5) {
        epoll_ctl(lfd, EPOLL_CTL_DEL, fd, 0);
        return 1;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.data.u64 = token;
    int ctl = EPOLL_CTL_ADD;
    if (op == 1) {
        ev.events = EPOLLIN | EPOLLET;
    } else if (op == 2) {
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
    } else if (op == 3) {
        ev.events = EPOLLOUT | EPOLLET;
    } else if (op == 0 || op == 4) {
        ev.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    } else if (op == 6) {
        ev.events = EPOLLIN | EPOLLRDHUP;
    } else if (op == 7) {
        ctl = EPOLL_CTL_MOD;
        ev.events = EPOLLIN | EPOLLRDHUP;
    } else if (op == 8) {
        ctl = EPOLL_CTL_MOD;
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLOUT;
    } else if (op == 9) {
        ctl = EPOLL_CTL_MOD;
        ev.events = EPOLLOUT;
    } else if (op == 10) {
        ev.events = EPOLLOUT;
    } else if (op == 11) {
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLOUT;
    } else {
        return 0;
    }
    return epoll_ctl(lfd, ctl, fd, &ev) == 0 ? 1 : 0;
#endif
}

// Writes `(token: u64, flags: u64)` pairs in little-endian bytes to `out`.
int64_t tf_loop_wait(u64 fds_packed, int64_t timeout_ms, u8 *out, u64 out_len) {
    int loop_fd = (int)(fds_packed & 0xffffffffu);
    int wake_fd = (int)(fds_packed >> 32);
    int max_ev = (int)(out_len / 16u);
    if (max_ev <= 0) return 0;
    if (max_ev > 128) max_ev = 128;
#if defined(__APPLE__)
    struct kevent evs[128];
    struct timespec ts;
    struct timespec *tsp = 0;
    if (timeout_ms >= 0) {
        ts.tv_sec = (time_t)(timeout_ms / 1000);
        ts.tv_nsec = (long)((timeout_ms % 1000) * 1000000);
        tsp = &ts;
    }
    int n = kevent(loop_fd, 0, 0, evs, max_ev, tsp);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        u64 token = 0;
        u64 flags = 0;
        if (evs[i].filter == EVFILT_USER) {
            token = 0;
            flags = TF_EV_WAKE;
        } else if (evs[i].filter == EVFILT_PROC) {
            token = (u64)(uintptr_t)evs[i].udata;
            flags = TF_EV_EXIT;
        } else if ((u64)(uintptr_t)evs[i].udata == TF_STOP_TOKEN) {
            token = TF_STOP_TOKEN;
            flags = TF_EV_SIGNAL;
        } else {
            token = (u64)(uintptr_t)evs[i].udata;
            if (evs[i].filter == EVFILT_READ) flags |= TF_EV_READ;
            if (evs[i].filter == EVFILT_WRITE) flags |= TF_EV_WRITE;
            if (evs[i].flags & EV_EOF) flags |= TF_EV_EOF;
            if ((evs[i].flags & EV_ERROR) || ((evs[i].flags & EV_EOF) && evs[i].fflags != 0)) {
                flags |= TF_EV_ERR;
            }
        }
        put64(out + (u64)i * 16u, token);
        put64(out + (u64)i * 16u + 8u, flags);
    }
    return (int64_t)n;
#elif defined(__linux__)
    struct epoll_event evs[128];
    int t = timeout_ms < 0 ? -1 : (timeout_ms > INT_MAX ? INT_MAX : (int)timeout_ms);
    int n = epoll_wait(loop_fd, evs, max_ev, t);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        u64 token = evs[i].data.u64;
        u64 flags = 0;
        if (token == 0) {
            uint64_t v = 0;
            // Non-semaphore eventfd consumes the full counter in one successful read.
            while (read(wake_fd, &v, sizeof(v)) < 0 && errno == EINTR) {}
            flags = TF_EV_WAKE;
        } else if (token == TF_STOP_TOKEN) {
            flags = TF_EV_SIGNAL;
        } else {
            uint32_t m = evs[i].events;
            if (m & EPOLLIN) flags |= TF_EV_READ;
            if (m & EPOLLOUT) flags |= TF_EV_WRITE;
            if (m & (EPOLLRDHUP | EPOLLHUP)) flags |= TF_EV_EOF;
            if (m & EPOLLERR) flags |= TF_EV_ERR;
        }
        put64(out + (u64)i * 16u, token);
        put64(out + (u64)i * 16u + 8u, flags);
    }
    return (int64_t)n;
#endif
}

// --- Stop signals (SIGINT / SIGTERM) ---

static _Atomic int tf_stop_flag = 0;
static _Atomic int tf_stop_active = 0;
static _Atomic int tf_stop_write_fd = -1;
static int tf_stop_pipe[2] = {-1, -1};
static int tf_stop_loops = 0;
static struct sigaction tf_prev_sigint;
static struct sigaction tf_prev_sigterm;
static TfLock tf_stop_lock = TF_LOCK_INIT;

static void tf_loop_notify_stop_from_signal(void) {
    if (!atomic_load_explicit(&tf_stop_active, memory_order_acquire)) return;
    atomic_store_explicit(&tf_stop_flag, 1, memory_order_release);
    int wfd = atomic_load_explicit(&tf_stop_write_fd, memory_order_relaxed);
    if (wfd >= 0) {
        u8 b = 1;
        ssize_t r = write(wfd, &b, 1);
        (void)r;
    }
}

static void tf_stop_handler(int sig) {
    int saved = errno;
    tf_loop_notify_stop_from_signal();
    if (sig == SIGINT && atomic_load_explicit(&tf_sigint_armed, memory_order_acquire)) {
        tf_sigint_notify_only();
    }
    errno = saved;
}

static void tf_stop_drain(void) {
    if (tf_stop_pipe[0] < 0) return;
    u8 buf[64];
    while (read(tf_stop_pipe[0], buf, sizeof(buf)) > 0) {}
}

static void tf_stop_restore_locked(void) {
    atomic_store_explicit(&tf_stop_active, 0, memory_order_release);
    tf_lock(&tf_sigint_lock);
    if (atomic_load_explicit(&tf_sigint_armed, memory_order_acquire)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = tf_sigint_handler;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, 0);
    } else {
        sigaction(SIGINT, &tf_prev_sigint, 0);
    }
    tf_unlock(&tf_sigint_lock);
    sigaction(SIGTERM, &tf_prev_sigterm, 0);
    tf_stop_drain();
    atomic_store_explicit(&tf_stop_flag, 0, memory_order_release);
}

u8 tf_loop_watch_stop(u64 loop_fd) {
    tf_lock(&tf_stop_lock);
    if (tf_stop_pipe[0] < 0) {
        int p[2];
        if (pipe(p) != 0) {
            tf_unlock(&tf_stop_lock);
            return 0;
        }
        tf_set_nonblock_cloexec(p[0]);
        tf_set_nonblock_cloexec(p[1]);
        tf_stop_pipe[0] = p[0];
        tf_stop_pipe[1] = p[1];
        atomic_store_explicit(&tf_stop_write_fd, p[1], memory_order_release);
    }
    if (tf_stop_loops == 0) {
        tf_stop_drain();
        atomic_store_explicit(&tf_stop_flag, 0, memory_order_release);
        atomic_store_explicit(&tf_stop_active, 1, memory_order_release);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = tf_stop_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        tf_lock(&tf_sigint_lock);
        sigaction(SIGINT, &sa, &tf_prev_sigint);
        tf_unlock(&tf_sigint_lock);
        sigaction(SIGTERM, &sa, &tf_prev_sigterm);
    }
    int rfd = tf_stop_pipe[0];
    tf_stop_loops++;
    tf_unlock(&tf_stop_lock);
    u8 ok = tf_loop_ctl(loop_fd, ((u64)(uint32_t)rfd << 4) | 1u, TF_STOP_TOKEN);
    if (!ok) {
        tf_lock(&tf_stop_lock);
        if (tf_stop_loops > 0 && --tf_stop_loops == 0) {
            tf_stop_restore_locked();
        }
        tf_unlock(&tf_stop_lock);
    }
    return ok;
}

void tf_loop_unwatch_stop(u64 loop_fd) {
    tf_lock(&tf_stop_lock);
    int rfd = tf_stop_pipe[0];
    if (rfd >= 0) {
        tf_loop_ctl(loop_fd, ((u64)(uint32_t)rfd << 4) | 5u, 0);
    }
    if (tf_stop_loops > 0 && --tf_stop_loops == 0) {
        tf_stop_restore_locked();
    }
    tf_unlock(&tf_stop_lock);
}

u8 tf_loop_stop_received(void) {
    return (u8)(atomic_load_explicit(&tf_stop_flag, memory_order_acquire) != 0);
}

// --- Process watching ---

// Returns: 0 (macOS registered), >0 (`tf_proc_exit_fd` + 1 on Linux), -2 (already exited), -1 (error).
int64_t tf_loop_watch_pid(u64 loop_fd, u64 pid_u64, u64 token) {
    if (pid_u64 == 0 || pid_u64 > (u64)INT32_MAX) return -1;
    pid_t pid = (pid_t)pid_u64;
#if defined(__APPLE__)
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, (void *)(uintptr_t)token);
    if (kevent((int)loop_fd, &ev, 1, 0, 0, 0) < 0) {
        return errno == ESRCH ? -2 : -1;
    }
    return 0;
#elif defined(__linux__)
    int pfd = tf_proc_exit_fd(pid);
    if (pfd < 0) return errno == ESRCH ? -2 : -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.u64 = token;
    if (epoll_ctl((int)loop_fd, EPOLL_CTL_ADD, pfd, &ev) < 0) {
        close(pfd);
        return -1;
    }
    return (int64_t)pfd + 1;
#else
    (void)loop_fd;
    (void)token;
    return -1;
#endif
}

void tf_loop_unwatch(u64 loop_fd, u64 pid_u64, u64 handle) {
#if defined(__APPLE__)
    (void)handle;
    if (pid_u64 == 0 || pid_u64 > (u64)INT32_MAX) return;
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)(pid_t)pid_u64, EVFILT_PROC, EV_DELETE, 0, 0, 0);
    kevent((int)loop_fd, &ev, 1, 0, 0, 0);
#elif defined(__linux__)
    (void)pid_u64;
    if (handle > 0) {
        int pfd = (int)(handle - 1);
        epoll_ctl((int)loop_fd, EPOLL_CTL_DEL, pfd, 0);
        close(pfd);
    }
#endif
}

// --- Nonblocking sockets, pipes, and stream I/O ---

static int tf_loop_new_socket(int domain) {
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int fd = socket(domain, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd >= 0) tf_sock_nosigpipe(fd);
    return fd;
#else
    int fd = socket(domain, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 ||
        !tf_set_cloexec_checked(fd) || !tf_set_nosigpipe_checked(fd)) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

int64_t tf_loop_listen(const u8 *host, u64 len, u64 port) {
    struct sockaddr_in addr;
    if (!tf_parse_ipv4(host, len, port, &addr)) return -1;
    int fd = tf_loop_new_socket(AF_INET);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 1024) != 0) {
        close(fd);
        return -1;
    }
    return (int64_t)fd;
}

static int64_t tf_loop_finish_connect(int fd, int rc, u8 *out, u64 out_len) {
    if (rc == 0) {
        if (out && out_len > 0) out[0] = 0;
        return (int64_t)fd;
    }
    if (errno == EINPROGRESS || errno == EINTR) {
        if (out && out_len > 0) out[0] = 1;
        return (int64_t)fd;
    }
    close(fd);
    return -1;
}

int64_t tf_loop_connect(const u8 *host, u64 len, u64 port, u8 *out, u64 out_len) {
    struct sockaddr_in addr;
    if (!tf_parse_ipv4(host, len, port, &addr)) return -1;
    int fd = tf_loop_new_socket(AF_INET);
    if (fd < 0) return -1;
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    return tf_loop_finish_connect(fd, rc, out, out_len);
}

int64_t tf_loop_connect_unix(const u8 *path, u64 len, u8 *out, u64 out_len) {
    struct sockaddr_un addr;
    if (len == 0 || len >= sizeof(addr.sun_path) || memchr(path, 0, len)) return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, (size_t)len);
    int fd = tf_loop_new_socket(AF_UNIX);
    if (fd < 0) return -1;
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    return tf_loop_finish_connect(fd, rc, out, out_len);
}

// Returns: >=0 fd, -1 EAGAIN, -2 EMFILE/ENFILE, -3 EINTR/ECONNABORTED, -4 other error.
int64_t tf_loop_accept(u64 listen_fd) {
#if defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    int cfd = accept4((int)listen_fd, 0, 0, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int cfd = accept((int)listen_fd, 0, 0);
#endif
    if (cfd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
        if (errno == EMFILE || errno == ENFILE) return -2;
        if (errno == EINTR || errno == ECONNABORTED || errno == ENETDOWN || errno == EPROTO ||
            errno == ENOPROTOOPT || errno == EHOSTDOWN || errno == EHOSTUNREACH ||
            errno == EOPNOTSUPP || errno == ENETUNREACH
#ifdef ENONET
            || errno == ENONET
#endif
        ) {
            return -3;
        }
        return -4;
    }
#if !(defined(__linux__) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC))
    // Darwin inherits O_NONBLOCK from the listener; still enforce CLOEXEC and SO_NOSIGPIPE
    // explicitly because FD_CLOEXEC is not inherited and adopted listeners may have prequeued sockets.
    if (!tf_set_cloexec_checked(cfd) || !tf_set_nosigpipe_checked(cfd)) {
        close(cfd);
        return -3;
    }
#else
    tf_sock_nosigpipe(cfd);
#endif
    return (int64_t)cfd;
}

u8 tf_loop_adopt(u64 fd_u64) {
    int fd = (int)fd_u64;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return 0;
    if (fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return 0;
    if (!tf_set_cloexec_checked(fd)) return 0;
    if (!tf_set_nosigpipe_checked(fd) && errno != ENOTSOCK) return 0;
    return 1;
}

int64_t tf_loop_sock_err(u64 fd) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt((int)fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) return -1;
    return (int64_t)err;
}

// Returns: >0 bytes read, 0 EOF, -1 EAGAIN, -2 reset, -3 EINTR, -4 error.
int64_t tf_loop_read(u64 fd, u8 *dst, u64 len) {
    ssize_t n = read((int)fd, dst, (size_t)len);
    if (n >= 0) return (int64_t)n;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
    if (errno == ECONNRESET || errno == EPIPE || errno == ETIMEDOUT) return -2;
    if (errno == EINTR) return -3;
    return -4;
}

// Returns: >=0 bytes written, -1 EAGAIN, -2 reset/broken pipe, -3 EINTR, -4 error.
int64_t tf_loop_write(u64 fd, const u8 *src, u64 len) {
    ssize_t n = write((int)fd, src, (size_t)len);
    if (n >= 0) return (int64_t)n;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
    if (errno == EPIPE || errno == ECONNRESET) return -2;
    if (errno == EINTR) return -3;
    return -4;
}

u8 tf_loop_pipe(u8 *out, u64 out_len) {
    if (out_len < 16) return 0;
    int nonblock = (out[0] == 1);
    int p[2];
    if (pipe(p) != 0) return 0;
    if (nonblock) {
        tf_loop_ignore_sigpipe();
        tf_set_nonblock_cloexec(p[0]);
        tf_set_nonblock_cloexec(p[1]);
    } else {
        tf_set_cloexec(p[0]);
        tf_set_cloexec(p[1]);
    }
    put64(out, (u64)p[0]);
    put64(out + 8, (u64)p[1]);
    return 1;
}

u8 tf_loop_socketpair(u8 *out, u64 out_len) {
    if (out_len < 16) return 0;
    int p[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) return 0;
    tf_set_cloexec(p[0]);
    tf_set_cloexec(p[1]);
    tf_sock_nosigpipe(p[0]);
    tf_sock_nosigpipe(p[1]);
    put64(out, (u64)p[0]);
    put64(out + 8, (u64)p[1]);
    return 1;
}

// --- Bounded process-wide async DNS resolver pool (docs/TLS13-SPEC.md §6.1) ---

enum {
    TF_RESOLVE_WORKERS = 2,
    TF_RESOLVE_QUEUE = 8,
    TF_RESOLVE_MAX_ADDRS = 8
};

typedef struct {
    char host[256];
    int write_fd;
} TfResolveJob;

static pthread_once_t tf_resolve_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t tf_resolve_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tf_resolve_cv = PTHREAD_COND_INITIALIZER;
static TfResolveJob tf_resolve_q[TF_RESOLVE_QUEUE];
static int tf_resolve_head = 0;
static int tf_resolve_count = 0;
static int tf_resolve_init_ok = 0;

static void tf_resolve_write_all(int fd, const u8 *buf, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        ssize_t n = write(fd, buf + pos, len - pos);
        if (n > 0) {
            pos += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void *tf_resolve_worker(void *arg) {
    (void)arg;
    for (;;) {
        TfResolveJob job;
        pthread_mutex_lock(&tf_resolve_mu);
        while (tf_resolve_count == 0) {
            pthread_cond_wait(&tf_resolve_cv, &tf_resolve_mu);
        }
        job = tf_resolve_q[tf_resolve_head];
        tf_resolve_head = (tf_resolve_head + 1) % TF_RESOLVE_QUEUE;
        tf_resolve_count--;
        pthread_mutex_unlock(&tf_resolve_mu);

        // Skip getaddrinfo if caller already closed the read end while queued.
        struct pollfd pfd;
        pfd.fd = job.write_fd;
        pfd.events = 0;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(job.write_fd);
            continue;
        }

        u8 frame[2 + TF_RESOLVE_MAX_ADDRS * 4];
        u8 count = 0;
        u8 status = 0;
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = 0;
        int rc = getaddrinfo(job.host, 0, &hints, &res);
        if (rc == 0 && res) {
            for (struct addrinfo *p = res; p && count < TF_RESOLVE_MAX_ADDRS; p = p->ai_next) {
                if (p->ai_family != AF_INET || !p->ai_addr) continue;
                const struct sockaddr_in *sin = (const struct sockaddr_in *)p->ai_addr;
                const u8 *ip = (const u8 *)&sin->sin_addr.s_addr;
                int dup = 0;
                for (u8 i = 0; i < count; i++) {
                    if (memcmp(frame + 2 + i * 4, ip, 4) == 0) {
                        dup = 1;
                        break;
                    }
                }
                if (!dup) {
                    memcpy(frame + 2 + count * 4, ip, 4);
                    count++;
                }
            }
            freeaddrinfo(res);
            if (count == 0) status = 1;
        } else {
            if (res) freeaddrinfo(res);
            if (rc == EAI_NONAME
#ifdef EAI_NODATA
                || rc == EAI_NODATA
#endif
            ) {
                status = 1;
            } else {
                status = 2;
            }
        }
        frame[0] = status;
        frame[1] = count;
        tf_resolve_write_all(job.write_fd, frame, (size_t)(2 + count * 4));
        close(job.write_fd);
    }
    return 0;
}

static void tf_resolve_pool_init(void) {
    tf_loop_ignore_sigpipe();
    int started = 0;
    for (int i = 0; i < TF_RESOLVE_WORKERS; i++) {
        pthread_t th;
        if (pthread_create(&th, 0, tf_resolve_worker, 0) == 0) {
            pthread_detach(th);
            started++;
        }
    }
    tf_resolve_init_ok = (started > 0) ? 1 : 0;
}

// Returns: >=0 pipe read fd, -1 queue full, -2 init/pipe error, -3 invalid hostname.
int64_t tf_resolve_start(const u8 *host, u64 len) {
    if (!host || len == 0 || len > 253 || memchr(host, 0, (size_t)len)) return -3;
    pthread_once(&tf_resolve_once, tf_resolve_pool_init);
    if (!tf_resolve_init_ok) return -2;

    int p[2];
    if (pipe(p) != 0) return -2;
    tf_set_nonblock_cloexec(p[0]);
    tf_set_cloexec(p[1]);

    pthread_mutex_lock(&tf_resolve_mu);
    if (tf_resolve_count >= TF_RESOLVE_QUEUE) {
        pthread_mutex_unlock(&tf_resolve_mu);
        close(p[0]);
        close(p[1]);
        return -1;
    }
    int tail = (tf_resolve_head + tf_resolve_count) % TF_RESOLVE_QUEUE;
    memcpy(tf_resolve_q[tail].host, host, (size_t)len);
    tf_resolve_q[tail].host[len] = '\0';
    tf_resolve_q[tail].write_fd = p[1];
    tf_resolve_count++;
    pthread_cond_signal(&tf_resolve_cv);
    pthread_mutex_unlock(&tf_resolve_mu);
    return (int64_t)p[0];
}

#endif // TINFOLD_LOOP_H
