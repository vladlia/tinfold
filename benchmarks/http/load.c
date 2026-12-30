// HTTP benchmark load generator and cross-platform process stats tool.
// Supports macOS and Linux, local loopback only.
//
// Modes:
//   load --stat-pid <pid>
//   load --port <p> --clients <c> --mode <new|keepalive|mixed>
//        [--close <reset|normal>] [--duration-ms <ms>] [--max-conns <n>]
//        [--start-at-ns <monotonic_ns>] [--server-pid <pid>] [--no-latencies]
//   load --now-ns
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/proc_info.h>
#elif defined(__linux__)
#include <dirent.h>
#endif

// ---- Monotonic time ----

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until_ns(uint64_t target_ns) {
    for (;;) {
        uint64_t cur = now_ns();
        if (cur >= target_ns) return;
        uint64_t diff = target_ns - cur;
        struct timespec req;
        req.tv_sec = (time_t)(diff / 1000000000ULL);
        req.tv_nsec = (long)(diff % 1000000000ULL);
        nanosleep(&req, NULL);
    }
}

static uint64_t self_cpu_ns(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    uint64_t u = (uint64_t)ru.ru_utime.tv_sec * 1000000000ULL + (uint64_t)ru.ru_utime.tv_usec * 1000ULL;
    uint64_t s = (uint64_t)ru.ru_stime.tv_sec * 1000000000ULL + (uint64_t)ru.ru_stime.tv_usec * 1000ULL;
    return u + s;
}

// ---- Cross-platform process stats ----

typedef struct {
    bool ok;
    uint64_t cpu_ns;
    uint64_t main_cpu_ns;
    uint64_t footprint_bytes;
    uint64_t rss_bytes;
    int threads;
    int fds;
    int sockets;
} proc_stats_t;

#if defined(__APPLE__)
static uint64_t mach_ticks_to_ns(uint64_t ticks) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    return (uint64_t)((__uint128_t)ticks * tb.numer / tb.denom);
}

static proc_stats_t read_proc_stats(pid_t pid) {
    proc_stats_t st;
    memset(&st, 0, sizeof(st));
    if (pid <= 0) return st;

    struct proc_taskinfo ti;
    int ret = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti));
    if (ret != (int)sizeof(ti)) return st;

    st.ok = true;
    st.cpu_ns = mach_ticks_to_ns(ti.pti_total_user + ti.pti_total_system);
    st.threads = ti.pti_threadnum;
    st.rss_bytes = ti.pti_resident_size;

    struct rusage_info_v4 ri;
    memset(&ri, 0, sizeof(ri));
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) == 0) {
        st.footprint_bytes = ri.ri_phys_footprint;
        if (ri.ri_resident_size > 0) st.rss_bytes = ri.ri_resident_size;
    }

    // Main thread CPU: PROC_PIDLISTTHREADS returns thread handles in creation order,
    // so tids[0] is the main thread.
    int nthreads = ti.pti_threadnum > 0 ? ti.pti_threadnum + 16 : 32;
    uint64_t *tids = malloc((size_t)nthreads * sizeof(uint64_t));
    if (tids) {
        int bytes = proc_pidinfo(pid, PROC_PIDLISTTHREADS, 0, tids, nthreads * (int)sizeof(uint64_t));
        if (bytes > 0) {
            uint64_t main_tid = tids[0];
            struct proc_threadinfo th;
            if (proc_pidinfo(pid, PROC_PIDTHREADINFO, main_tid, &th, sizeof(th)) == (int)sizeof(th)) {
                // pth_user_time and pth_system_time are in nanoseconds on macOS.
                st.main_cpu_ns = th.pth_user_time + th.pth_system_time;
            }
        }
        free(tids);
    }

    // Open FDs and sockets.
    int buf_sz = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (buf_sz > 0) {
        struct proc_fdinfo *fds = malloc((size_t)buf_sz);
        if (fds) {
            int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, buf_sz);
            if (got > 0) {
                int count = got / (int)sizeof(struct proc_fdinfo);
                st.fds = count;
                int socks = 0;
                for (int i = 0; i < count; i++) {
                    if (fds[i].proc_fdtype == PROX_FDTYPE_SOCKET) socks++;
                }
                st.sockets = socks;
            }
            free(fds);
        }
    }
    return st;
}
#elif defined(__linux__)
static bool schedstat_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        FILE *f = fopen("/proc/sys/kernel/sched_schedstats", "r");
        if (!f) {
            cached = 0;
        } else {
            int val = 0;
            cached = (fscanf(f, "%d", &val) == 1 && val == 1) ? 1 : 0;
            fclose(f);
        }
    }
    return cached == 1;
}

static bool read_schedstat_ns(const char *path, uint64_t *out_ns) {
    if (!schedstat_enabled()) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    unsigned long long run_ns = 0;
    int ok = fscanf(f, "%llu", &run_ns);
    fclose(f);
    if (ok == 1) {
        *out_ns = (uint64_t)run_ns;
        return true;
    }
    return false;
}

static bool read_stat_cpu_ns(const char *path, uint64_t *out_ns) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *rparen = strrchr(buf, ')');
    if (!rparen || rparen[1] == '\0') return false;
    char *p = rparen + 2;
    // Fields after ')': 3=state, ..., 14=utime, 15=stime
    unsigned long long utime = 0, stime = 0;
    int field = 3;
    while (*p && field <= 15) {
        while (*p == ' ') p++;
        if (field == 14) utime = strtoull(p, &p, 10);
        else if (field == 15) stime = strtoull(p, &p, 10);
        else {
            while (*p && *p != ' ') p++;
        }
        field++;
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    *out_ns = (uint64_t)((utime + stime) * (1000000000ULL / (uint64_t)hz));
    return true;
}

static proc_stats_t read_proc_stats(pid_t pid) {
    proc_stats_t st;
    memset(&st, 0, sizeof(st));
    if (pid <= 0) return st;

    char path[256];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    if (access(path, R_OK) != 0) return st;
    st.ok = true;

    // Main thread CPU (TID == PID on Linux).
    snprintf(path, sizeof(path), "/proc/%d/task/%d/schedstat", (int)pid, (int)pid);
    if (!read_schedstat_ns(path, &st.main_cpu_ns)) {
        snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", (int)pid, (int)pid);
        read_stat_cpu_ns(path, &st.main_cpu_ns);
    }

    // Total CPU across all threads + thread count.
    snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    DIR *td = opendir(path);
    uint64_t sum_sched = 0;
    bool all_sched = true;
    if (td) {
        struct dirent *de;
        while ((de = readdir(td)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            st.threads++;
            char spath[512];
            snprintf(spath, sizeof(spath), "/proc/%d/task/%s/schedstat", (int)pid, de->d_name);
            uint64_t tns = 0;
            if (read_schedstat_ns(spath, &tns)) {
                sum_sched += tns;
            } else {
                all_sched = false;
            }
        }
        closedir(td);
    }
    if (all_sched && st.threads > 0) {
        st.cpu_ns = sum_sched;
    } else {
        snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
        read_stat_cpu_ns(path, &st.cpu_ns);
    }

    // Memory: Pss and Rss from smaps_rollup (fallback to statm).
    snprintf(path, sizeof(path), "/proc/%d/smaps_rollup", (int)pid);
    FILE *sf = fopen(path, "r");
    if (sf) {
        char line[256];
        while (fgets(line, sizeof(line), sf)) {
            unsigned long long kb = 0;
            if (sscanf(line, "Pss: %llu kB", &kb) == 1) {
                st.footprint_bytes = (uint64_t)kb * 1024ULL;
            } else if (sscanf(line, "Rss: %llu kB", &kb) == 1) {
                st.rss_bytes = (uint64_t)kb * 1024ULL;
            }
        }
        fclose(sf);
    }
    if (st.rss_bytes == 0) {
        snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
        FILE *mf = fopen(path, "r");
        if (mf) {
            unsigned long long size = 0, resident = 0;
            if (fscanf(mf, "%llu %llu", &size, &resident) == 2) {
                long ps = sysconf(_SC_PAGESIZE);
                st.rss_bytes = (uint64_t)resident * (uint64_t)(ps > 0 ? ps : 4096);
                if (st.footprint_bytes == 0) st.footprint_bytes = st.rss_bytes;
            }
            fclose(mf);
        }
    }

    // Open FDs and sockets.
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    DIR *fd_dir = opendir(path);
    if (fd_dir) {
        struct dirent *de;
        while ((de = readdir(fd_dir)) != NULL) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
            st.fds++;
            char lpath[512], target[128];
            snprintf(lpath, sizeof(lpath), "/proc/%d/fd/%s", (int)pid, de->d_name);
            ssize_t rlen = readlink(lpath, target, sizeof(target) - 1);
            if (rlen > 0) {
                target[rlen] = '\0';
                if (strncmp(target, "socket:[", 8) == 0) st.sockets++;
            }
        }
        closedir(fd_dir);
    }
    return st;
}
#else
static proc_stats_t read_proc_stats(pid_t pid) {
    (void)pid;
    proc_stats_t st;
    memset(&st, 0, sizeof(st));
    return st;
}
#endif

// ---- Portable barrier ----

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int count;
    int total;
    int generation;
} barrier_t;

static void barrier_init(barrier_t *b, int total) {
    pthread_mutex_init(&b->mu, NULL);
    pthread_cond_init(&b->cv, NULL);
    b->count = 0;
    b->total = total;
    b->generation = 0;
}

static void barrier_wait(barrier_t *b) {
    pthread_mutex_lock(&b->mu);
    int gen = b->generation;
    b->count++;
    if (b->count == b->total) {
        b->count = 0;
        b->generation++;
        pthread_cond_broadcast(&b->cv);
    } else {
        while (gen == b->generation) {
            pthread_cond_wait(&b->cv, &b->mu);
        }
    }
    pthread_mutex_unlock(&b->mu);
}

static void barrier_destroy(barrier_t *b) {
    pthread_mutex_destroy(&b->mu);
    pthread_cond_destroy(&b->cv);
}

// ---- Load config and per-client state ----

typedef enum {
    MODE_NEW = 0,
    MODE_KEEPALIVE = 1,
    MODE_MIXED = 2,
} run_mode_t;

typedef struct {
    int port;
    int clients;
    run_mode_t mode;
    bool reset_close;
    uint64_t duration_ns;
    uint64_t timeout_ns;
    uint64_t max_conns_per_client;
    uint64_t start_at_ns;
    pid_t server_pid;
    bool record_latencies;
} config_t;

typedef struct {
    uint32_t *lat_us;
    size_t lat_len;
    size_t lat_cap;
    uint64_t answers;
    uint64_t errors;
    uint64_t unfinished;
    uint64_t reconnects;
    uint64_t total_ops;
    bool timed_out;
} client_result_t;

typedef struct {
    int id;
    const config_t *cfg;
    barrier_t *ready_barrier;
    barrier_t *go_barrier;
    uint64_t *shared_end_ns;
    client_result_t res;
} client_arg_t;

static void record_lat(client_result_t *r, uint64_t ns) {
    if (r->lat_cap == 0) return;
    if (r->lat_len == r->lat_cap) {
        size_t new_cap = r->lat_cap * 2;
        uint32_t *nb = realloc(r->lat_us, new_cap * sizeof(uint32_t));
        if (!nb) return;
        r->lat_us = nb;
        r->lat_cap = new_cap;
    }
    uint64_t us = ns / 1000ULL;
    r->lat_us[r->lat_len++] = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static void close_sock(int fd, bool reset_close) {
    if (fd < 0) return;
    if (reset_close) {
        struct linger lg;
        lg.l_onoff = 1;
        lg.l_linger = 0;
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    }
    close(fd);
}

static int poll_wait_until(int fd, short events, uint64_t deadline_ns) {
    for (;;) {
        uint64_t cur = now_ns();
        if (deadline_ns > 0 && cur >= deadline_ns) return 0; // timeout
        int timeout_ms = -1;
        if (deadline_ns > 0) {
            uint64_t rem_ns = deadline_ns - cur;
            timeout_ms = (int)((rem_ns + 999999ULL) / 1000000ULL);
            if (timeout_ms < 1) timeout_ms = 1;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) return 0;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        return 1;
    }
}

// Returns fd >= 0 on success, -1 on error, -2 on deadline reached.
static int connect_nb(int port, uint64_t deadline_ns) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) return fd;
    if (errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    int pr = poll_wait_until(fd, POLLOUT, deadline_ns);
    if (pr == 0) {
        close_sock(fd, true);
        return -2;
    }
    if (pr < 0) {
        close(fd);
        return -1;
    }
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Returns 1 on success, -1 on error, -2 on deadline reached.
static int write_all_nb(int fd, const char *buf, size_t len, uint64_t deadline_ns) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int pr = poll_wait_until(fd, POLLOUT, deadline_ns);
            if (pr == 0) return -2;
            if (pr < 0) return -1;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 1;
}

// Validates complete HTTP/1.1 200 response with exact body "ok".
// Returns 1 on valid "ok", 0 on invalid/bad response, -1 on IO error, -2 on deadline reached.
static int read_healthz_response(int fd, char *buf, size_t cap, uint64_t deadline_ns, bool *server_closed) {
    size_t used = 0;
    size_t head_end = 0;
    long content_len = -1;
    *server_closed = false;

    for (;;) {
        if (head_end == 0) {
            for (size_t i = 0; i + 3 < used; i++) {
                if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
                    head_end = i + 4;
                    break;
                }
            }
            if (head_end > 0) {
                // Verify status line starts with "HTTP/1.1 200 " or "HTTP/1.0 200 "
                if (head_end < 13 || (memcmp(buf, "HTTP/1.1 200 ", 13) != 0 && memcmp(buf, "HTTP/1.0 200 ", 13) != 0)) {
                    return 0;
                }
                // Parse Content-Length and Connection headers
                const char *p = buf;
                const char *end = buf + head_end;
                while (p < end) {
                    const char *nl = memchr(p, '\n', (size_t)(end - p));
                    if (!nl) break;
                    size_t ll = (size_t)(nl - p);
                    if (ll > 0 && p[ll - 1] == '\r') ll--;
                    if (ll >= 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
                        const char *v = p + 15;
                        while (v < p + ll && (*v == ' ' || *v == '\t')) v++;
                        content_len = strtol(v, NULL, 10);
                    } else if (ll >= 11 && strncasecmp(p, "Connection:", 11) == 0) {
                        const char *v = p + 11;
                        while (v < p + ll && (*v == ' ' || *v == '\t')) v++;
                        if ((size_t)(p + ll - v) >= 5 && strncasecmp(v, "close", 5) == 0) {
                            *server_closed = true;
                        }
                    }
                    p = nl + 1;
                }
                if (content_len != 2) return 0;
            }
        }

        if (head_end > 0 && used >= head_end + 2) {
            if (used == head_end + 2 && buf[head_end] == 'o' && buf[head_end + 1] == 'k') {
                return 1;
            }
            return 0;
        }

        if (used >= cap) return 0;

        ssize_t n = recv(fd, buf + used, cap - used, 0);
        if (n > 0) {
            used += (size_t)n;
            continue;
        }
        if (n == 0) {
            *server_closed = true;
            return -1;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int pr = poll_wait_until(fd, POLLIN, deadline_ns);
            if (pr == 0) return -2;
            if (pr < 0) return -1;
            continue;
        }
        if (errno == EINTR) continue;
        return -1;
    }
}

static void run_mode_new(const config_t *cfg, client_result_t *res, uint64_t end_ns, uint64_t max_ops, bool fixed_count) {
    static const char req_close[] =
        "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    char rbuf[2048];
    uint64_t ops = 0;
    for (;;) {
        if (max_ops > 0 && ops >= max_ops) break;
        uint64_t t0 = now_ns();
        if (end_ns > 0 && t0 >= end_ns) {
            if (fixed_count) res->timed_out = true;
            break;
        }
        ops++;

        int fd = connect_nb(cfg->port, end_ns);
        if (fd == -2) {
            res->unfinished++;
            if (fixed_count) res->timed_out = true;
            break;
        }
        if (fd < 0) {
            res->errors++;
            continue;
        }

        int wr = write_all_nb(fd, req_close, sizeof(req_close) - 1, end_ns);
        if (wr == -2) {
            close_sock(fd, true);
            res->unfinished++;
            if (fixed_count) res->timed_out = true;
            break;
        }
        if (wr < 0) {
            close_sock(fd, cfg->reset_close);
            res->errors++;
            continue;
        }

        bool srv_closed = false;
        int rr = read_healthz_response(fd, rbuf, sizeof(rbuf), end_ns, &srv_closed);
        uint64_t t1 = now_ns();
        close_sock(fd, cfg->reset_close);

        if (rr == -2 || (!fixed_count && end_ns > 0 && t1 > end_ns)) {
            res->unfinished++;
            if (fixed_count && rr == -2) res->timed_out = true;
            break;
        }
        if (rr == 1) {
            res->answers++;
            record_lat(res, t1 - t0);
        } else {
            res->errors++;
        }
    }
    res->total_ops = ops;
}

static void run_mode_keepalive(const config_t *cfg, client_result_t *res, uint64_t end_ns, uint64_t max_ops, bool fixed_count) {
    static const char req_ka[] =
        "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n";
    char rbuf[2048];
    int fd = -1;
    uint64_t ops = 0;
    for (;;) {
        if (max_ops > 0 && ops >= max_ops) break;
        uint64_t t0 = now_ns();
        if (end_ns > 0 && t0 >= end_ns) {
            if (fixed_count) res->timed_out = true;
            break;
        }
        ops++;

        if (fd < 0) {
            fd = connect_nb(cfg->port, end_ns);
            if (fd == -2) {
                res->unfinished++;
                if (fixed_count) res->timed_out = true;
                break;
            }
            if (fd < 0) {
                res->errors++;
                continue;
            }
        }

        int wr = write_all_nb(fd, req_ka, sizeof(req_ka) - 1, end_ns);
        if (wr == -2) {
            close_sock(fd, true);
            fd = -1;
            res->unfinished++;
            if (fixed_count) res->timed_out = true;
            break;
        }
        if (wr < 0) {
            close_sock(fd, cfg->reset_close);
            fd = -1;
            res->errors++;
            res->reconnects++;
            continue;
        }

        bool srv_closed = false;
        int rr = read_healthz_response(fd, rbuf, sizeof(rbuf), end_ns, &srv_closed);
        uint64_t t1 = now_ns();
        if (rr == -2 || (!fixed_count && end_ns > 0 && t1 > end_ns)) {
            close_sock(fd, true);
            fd = -1;
            res->unfinished++;
            if (fixed_count && rr == -2) res->timed_out = true;
            break;
        }
        if (rr == 1) {
            res->answers++;
            record_lat(res, t1 - t0);
            if (srv_closed) {
                close_sock(fd, cfg->reset_close);
                fd = -1;
                res->reconnects++;
            }
        } else {
            close_sock(fd, cfg->reset_close);
            fd = -1;
            res->errors++;
            res->reconnects++;
        }
    }
    if (fd >= 0) close_sock(fd, cfg->reset_close);
    res->total_ops = ops;
}

static void run_mode_mixed(const config_t *cfg, client_result_t *res, int id, uint64_t end_ns, uint64_t max_ops, bool fixed_count) {
    static const char req_close[] =
        "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    static const char req_partial[] = "GET /healthz HTTP/1.1\r\nHo";
    static const char req_invalid[] = "GARBAGE_REQUEST\r\n\r\n";
    char rbuf[2048];
    uint64_t ops = 0;
    for (;;) {
        if (max_ops > 0 && ops >= max_ops) break;
        uint64_t t0 = now_ns();
        if (end_ns > 0 && t0 >= end_ns) {
            if (fixed_count) res->timed_out = true;
            break;
        }
        uint64_t kind = (ops + (uint64_t)id) % 20;
        ops++;

        int fd = connect_nb(cfg->port, end_ns);
        if (fd == -2) {
            res->unfinished++;
            if (fixed_count) res->timed_out = true;
            break;
        }
        if (fd < 0) {
            res->errors++;
            continue;
        }

        if (kind == 17) {
            int wr = write_all_nb(fd, req_partial, sizeof(req_partial) - 1, end_ns);
            close_sock(fd, true);
            if (wr == -2) {
                res->unfinished++;
                if (fixed_count) res->timed_out = true;
                break;
            }
        } else if (kind == 18) {
            int wr = write_all_nb(fd, req_invalid, sizeof(req_invalid) - 1, end_ns);
            if (wr == -2) {
                close_sock(fd, true);
                res->unfinished++;
                if (fixed_count) res->timed_out = true;
                break;
            }
            uint64_t short_dl = now_ns() + 100000000ULL;
            if (end_ns > 0 && end_ns < short_dl) short_dl = end_ns;
            (void)poll_wait_until(fd, POLLIN, short_dl);
            (void)recv(fd, rbuf, sizeof(rbuf), 0);
            close_sock(fd, true);
        } else if (kind == 19) {
            int wr = write_all_nb(fd, req_close, sizeof(req_close) - 1, end_ns);
            close_sock(fd, true);
            if (wr == -2) {
                res->unfinished++;
                if (fixed_count) res->timed_out = true;
                break;
            }
        } else {
            int wr = write_all_nb(fd, req_close, sizeof(req_close) - 1, end_ns);
            if (wr == -2) {
                close_sock(fd, true);
                res->unfinished++;
                if (fixed_count) res->timed_out = true;
                break;
            }
            if (wr < 0) {
                close_sock(fd, true);
                res->errors++;
                continue;
            }
            bool srv_closed = false;
            int rr = read_healthz_response(fd, rbuf, sizeof(rbuf), end_ns, &srv_closed);
            uint64_t t1 = now_ns();
            close_sock(fd, true);
            if (rr == -2 || (!fixed_count && end_ns > 0 && t1 > end_ns)) {
                res->unfinished++;
                if (fixed_count && rr == -2) res->timed_out = true;
                break;
            }
            if (rr == 1) {
                res->answers++;
            } else {
                res->errors++;
            }
        }
    }
    res->total_ops = ops;
}

static void *client_thread(void *vp) {
    client_arg_t *arg = (client_arg_t *)vp;
    barrier_wait(arg->ready_barrier);
    barrier_wait(arg->go_barrier);

    uint64_t end_ns = *arg->shared_end_ns;
    uint64_t max_ops = arg->cfg->max_conns_per_client;
    bool fixed_count = (arg->cfg->duration_ns == 0 && max_ops > 0);

    if (arg->cfg->mode == MODE_NEW) {
        run_mode_new(arg->cfg, &arg->res, end_ns, max_ops, fixed_count);
    } else if (arg->cfg->mode == MODE_KEEPALIVE) {
        run_mode_keepalive(arg->cfg, &arg->res, end_ns, max_ops, fixed_count);
    } else {
        run_mode_mixed(arg->cfg, &arg->res, arg->id, end_ns, max_ops, fixed_count);
    }
    return NULL;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

static uint32_t pct_u32(const uint32_t *sorted, size_t n, double p) {
    if (n == 0) return 0;
    size_t idx = (size_t)(p * (double)(n - 1));
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

static bool parse_u64_arg(const char *s, uint64_t *out) {
    if (!s || s[0] == '\0' || s[0] == '-') return false;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

typedef struct {
    config_t cfg;
    pid_t stat_pid;
    bool print_now;
} cli_opts_t;

static bool parse_cli_args(int argc, char **argv, cli_opts_t *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->cfg.clients = 64;
    opts->cfg.mode = MODE_NEW;
    opts->cfg.reset_close = true;
    opts->cfg.duration_ns = 700000000ULL;
    opts->cfg.timeout_ns = 30000000000ULL;
    opts->cfg.record_latencies = true;

    for (int i = 1; i < argc; i++) {
        uint64_t v = 0;
        if (strcmp(argv[i], "--stat-pid") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->stat_pid = (pid_t)v;
        } else if (strcmp(argv[i], "--now-ns") == 0) {
            opts->print_now = true;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.port = (int)v;
        } else if (strcmp(argv[i], "--clients") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.clients = (int)v;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "new") == 0) opts->cfg.mode = MODE_NEW;
            else if (strcmp(m, "keepalive") == 0) opts->cfg.mode = MODE_KEEPALIVE;
            else if (strcmp(m, "mixed") == 0) opts->cfg.mode = MODE_MIXED;
            else return false;
        } else if (strcmp(argv[i], "--close") == 0 && i + 1 < argc) {
            const char *c = argv[++i];
            if (strcmp(c, "reset") == 0) opts->cfg.reset_close = true;
            else if (strcmp(c, "normal") == 0) opts->cfg.reset_close = false;
            else return false;
        } else if (strcmp(argv[i], "--duration-ms") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.duration_ns = v * 1000000ULL;
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.timeout_ns = v * 1000000ULL;
        } else if (strcmp(argv[i], "--max-conns") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.max_conns_per_client = v;
        } else if (strcmp(argv[i], "--start-at-ns") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.start_at_ns = v;
        } else if (strcmp(argv[i], "--server-pid") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &v)) return false;
            opts->cfg.server_pid = (pid_t)v;
        } else if (strcmp(argv[i], "--no-latencies") == 0) {
            opts->cfg.record_latencies = false;
        } else {
            return false;
        }
    }
    return true;
}

static void compute_percentiles(const client_arg_t *args, int clients,
                                uint32_t *p50, uint32_t *p99, uint32_t *p999, uint32_t *pmax) {
    size_t total = 0;
    for (int i = 0; i < clients; i++) total += args[i].res.lat_len;
    if (total == 0) return;

    uint32_t *all = malloc(total * sizeof(uint32_t));
    if (!all) return;
    size_t pos = 0;
    for (int i = 0; i < clients; i++) {
        if (args[i].res.lat_len > 0) {
            memcpy(all + pos, args[i].res.lat_us, args[i].res.lat_len * sizeof(uint32_t));
            pos += args[i].res.lat_len;
        }
    }
    qsort(all, total, sizeof(uint32_t), cmp_u32);
    *p50 = pct_u32(all, total, 0.50);
    *p99 = pct_u32(all, total, 0.99);
    *p999 = pct_u32(all, total, 0.999);
    *pmax = all[total - 1];
    free(all);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    cli_opts_t opts;
    if (!parse_cli_args(argc, argv, &opts)) {
        fprintf(stderr, "error: invalid arguments\n");
        return 2;
    }
    config_t cfg = opts.cfg;

    if (opts.print_now) {
        printf("%" PRIu64 "\n", now_ns());
        return 0;
    }
    if (opts.stat_pid > 0) {
        proc_stats_t st = read_proc_stats(opts.stat_pid);
        printf("{\"ok\":%s,\"cpu_ns\":%" PRIu64 ",\"main_cpu_ns\":%" PRIu64
               ",\"footprint_bytes\":%" PRIu64 ",\"rss_bytes\":%" PRIu64
               ",\"threads\":%d,\"fds\":%d,\"sockets\":%d}\n",
               st.ok ? "true" : "false",
               st.cpu_ns, st.main_cpu_ns,
               st.footprint_bytes, st.rss_bytes,
               st.threads, st.fds, st.sockets);
        return st.ok ? 0 : 1;
    }
    if (cfg.port <= 0 || cfg.clients < 1 || (cfg.duration_ns == 0 && cfg.max_conns_per_client == 0)) {
        fprintf(stderr, "error: --port, --clients >= 1, and --duration-ms > 0 or --max-conns > 0 required\n");
        return 2;
    }

    barrier_t ready_b, go_b;
    barrier_init(&ready_b, cfg.clients + 1);
    barrier_init(&go_b, cfg.clients + 1);

    uint64_t shared_end = 0;
    pthread_t *tids = calloc((size_t)cfg.clients, sizeof(pthread_t));
    client_arg_t *args = calloc((size_t)cfg.clients, sizeof(client_arg_t));
    if (!tids || !args) {
        fprintf(stderr, "error: oom\n");
        free(tids);
        free(args);
        return 1;
    }

    for (int i = 0; i < cfg.clients; i++) {
        args[i].id = i;
        args[i].cfg = &cfg;
        args[i].ready_barrier = &ready_b;
        args[i].go_barrier = &go_b;
        args[i].shared_end_ns = &shared_end;
        if (cfg.record_latencies && cfg.mode != MODE_MIXED) {
            args[i].res.lat_us = malloc(16384 * sizeof(uint32_t));
            args[i].res.lat_cap = args[i].res.lat_us ? 16384 : 0;
        }
        if (pthread_create(&tids[i], NULL, client_thread, &args[i]) != 0) {
            fprintf(stderr, "error: pthread_create failed\n");
            return 1;
        }
    }

    barrier_wait(&ready_b);
    if (cfg.start_at_ns > 0) sleep_until_ns(cfg.start_at_ns);

    proc_stats_t srv_before = read_proc_stats(cfg.server_pid);
    uint64_t tool_cpu_before = self_cpu_ns();

    uint64_t shared_start = now_ns();
    if (cfg.duration_ns > 0) {
        shared_end = shared_start + cfg.duration_ns;
    } else {
        uint64_t watchdog = cfg.timeout_ns > 0 ? cfg.timeout_ns : 30000000000ULL;
        shared_end = shared_start + watchdog;
    }

    barrier_wait(&go_b);

    uint64_t tool_cpu_after = 0;
    proc_stats_t srv_after;
    memset(&srv_after, 0, sizeof(srv_after));

    if (cfg.duration_ns > 0) {
        sleep_until_ns(shared_end);
        tool_cpu_after = self_cpu_ns();
        srv_after = read_proc_stats(cfg.server_pid);
        for (int i = 0; i < cfg.clients; i++) pthread_join(tids[i], NULL);
    } else {
        for (int i = 0; i < cfg.clients; i++) pthread_join(tids[i], NULL);
        tool_cpu_after = self_cpu_ns();
        srv_after = read_proc_stats(cfg.server_pid);
    }

    uint64_t actual_end = now_ns();

    uint64_t measured_ns = (cfg.duration_ns > 0) ? cfg.duration_ns : (actual_end - shared_start);
    if (measured_ns == 0) measured_ns = 1;

    uint64_t total_answers = 0, total_errors = 0, total_unfinished = 0;
    uint64_t total_reconnects = 0, total_ops = 0;
    uint64_t best_client = 0, worst_client = UINT64_MAX;
    int zero_clients = 0;
    bool timed_out = false;

    for (int i = 0; i < cfg.clients; i++) {
        uint64_t a = args[i].res.answers;
        total_answers += a;
        total_errors += args[i].res.errors;
        total_unfinished += args[i].res.unfinished;
        total_reconnects += args[i].res.reconnects;
        total_ops += args[i].res.total_ops;
        if (a > best_client) best_client = a;
        if (a < worst_client) worst_client = a;
        if (a == 0) zero_clients++;
        if (args[i].res.timed_out) timed_out = true;
    }
    if (worst_client == UINT64_MAX) worst_client = 0;

    uint32_t p50_us = 0, p99_us = 0, p999_us = 0, max_us = 0;
    compute_percentiles(args, cfg.clients, &p50_us, &p99_us, &p999_us, &max_us);

    uint64_t srv_cpu_ns = (srv_after.ok && srv_before.ok && srv_after.cpu_ns >= srv_before.cpu_ns)
                              ? (srv_after.cpu_ns - srv_before.cpu_ns) : 0;
    uint64_t srv_main_cpu_ns = (srv_after.ok && srv_before.ok && srv_after.main_cpu_ns >= srv_before.main_cpu_ns)
                                   ? (srv_after.main_cpu_ns - srv_before.main_cpu_ns) : 0;
    uint64_t tool_cpu_ns = (tool_cpu_after >= tool_cpu_before) ? (tool_cpu_after - tool_cpu_before) : 0;
    double rps = (double)total_answers / ((double)measured_ns / 1e9);

    printf("{\"answers\":%" PRIu64 ",\"errors\":%" PRIu64 ",\"unfinished\":%" PRIu64
           ",\"reconnects\":%" PRIu64 ",\"total_ops\":%" PRIu64 ",\"timed_out\":%s"
           ",\"wall_ns\":%" PRIu64 ",\"rps\":%.2f"
           ",\"best_client\":%" PRIu64 ",\"worst_client\":%" PRIu64 ",\"zero_clients\":%d"
           ",\"p50_us\":%" PRIu32 ",\"p99_us\":%" PRIu32 ",\"p999_us\":%" PRIu32 ",\"max_us\":%" PRIu32
           ",\"server_cpu_ns\":%" PRIu64 ",\"server_main_cpu_ns\":%" PRIu64 ",\"tool_cpu_ns\":%" PRIu64
           ",\"server_footprint_bytes\":%" PRIu64 ",\"server_rss_bytes\":%" PRIu64 "}\n",
           total_answers, total_errors, total_unfinished,
           total_reconnects, total_ops, timed_out ? "true" : "false",
           measured_ns, rps,
           best_client, worst_client, zero_clients,
           p50_us, p99_us, p999_us, max_us,
           srv_cpu_ns, srv_main_cpu_ns, tool_cpu_ns,
           srv_after.footprint_bytes, srv_after.rss_bytes);

    for (int i = 0; i < cfg.clients; i++) free(args[i].res.lat_us);
    free(args);
    free(tids);
    barrier_destroy(&ready_b);
    barrier_destroy(&go_b);
    return timed_out ? 1 : 0;
}
