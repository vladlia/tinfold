// Small blocking thread-pool HTTP/1.1 reference server for benchmarks/http.
// Usage: reference <threads> [port]
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define QUEUE_CAP 64
#define READ_BUF_SIZE 8192
#define BIG_BODY_SIZE (1024 * 1024)

static volatile sig_atomic_t g_stop = 0;
static int g_listen_fd = -1;

static uint8_t *g_big_body = NULL;

typedef struct {
    int fds[QUEUE_CAP];
    size_t head;
    size_t tail;
    size_t count;
    bool closed;
    pthread_mutex_t mu;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} fd_queue_t;

static fd_queue_t g_queue;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void queue_init(fd_queue_t *q) {
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->mu, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);
}

static void queue_destroy(fd_queue_t *q) {
    while (q->count > 0) {
        int fd = q->fds[q->head];
        q->head = (q->head + 1) % QUEUE_CAP;
        q->count--;
        if (fd >= 0) close(fd);
    }
    pthread_mutex_destroy(&q->mu);
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
}

static bool queue_push(fd_queue_t *q, int fd) {
    pthread_mutex_lock(&q->mu);
    while (q->count == QUEUE_CAP && !q->closed && !g_stop) {
        pthread_cond_wait(&q->not_full, &q->mu);
    }
    if (q->closed || g_stop) {
        pthread_mutex_unlock(&q->mu);
        return false;
    }
    q->fds[q->tail] = fd;
    q->tail = (q->tail + 1) % QUEUE_CAP;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->mu);
    return true;
}

static int queue_pop(fd_queue_t *q) {
    pthread_mutex_lock(&q->mu);
    while (q->count == 0 && !q->closed) {
        pthread_cond_wait(&q->not_empty, &q->mu);
    }
    if (q->count == 0) {
        pthread_mutex_unlock(&q->mu);
        return -1;
    }
    int fd = q->fds[q->head];
    q->head = (q->head + 1) % QUEUE_CAP;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->mu);
    return fd;
}

static void queue_close(fd_queue_t *q) {
    pthread_mutex_lock(&q->mu);
    q->closed = true;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->mu);
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (g_stop) return false;
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static const char *find_header_end(const char *buf, size_t len) {
    if (len < 4) return NULL;
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i + 4;
        }
    }
    return NULL;
}

static bool header_has_close(const char *buf, size_t head_len) {
    const char *p = buf;
    const char *end = buf + head_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;
        size_t line_len = (size_t)(nl - p);
        if (line_len > 0 && p[line_len - 1] == '\r') line_len--;
        if (line_len >= 11 && strncasecmp(p, "Connection:", 11) == 0) {
            const char *v = p + 11;
            const char *vend = p + line_len;
            while (v < vend && (*v == ' ' || *v == '\t')) v++;
            if ((size_t)(vend - v) >= 5 && strncasecmp(v, "close", 5) == 0) {
                return true;
            }
        }
        p = nl + 1;
    }
    return false;
}

static void handle_connection(int fd, char *buf) {
    static const char resp_ok_ka[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 2\r\n"
        "Connection: keep-alive\r\n\r\n"
        "ok";
    static const char resp_ok_close[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n\r\n"
        "ok";
    static const char resp_big_ka[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: 1048576\r\n"
        "Connection: keep-alive\r\n\r\n";
    static const char resp_big_close[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Length: 1048576\r\n"
        "Connection: close\r\n\r\n";
    static const char resp_404_close[] =
        "HTTP/1.1 404 Not Found\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 9\r\n"
        "Connection: close\r\n\r\n"
        "Not Found";
    static const char resp_400_close[] =
        "HTTP/1.1 400 Bad Request\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 11\r\n"
        "Connection: close\r\n\r\n"
        "Bad Request";

    size_t used = 0;
    while (!g_stop) {
        const char *head_end = find_header_end(buf, used);
        while (!head_end) {
            if (used >= READ_BUF_SIZE) {
                (void)write_all(fd, resp_400_close, sizeof(resp_400_close) - 1);
                return;
            }
            ssize_t n = read(fd, buf + used, READ_BUF_SIZE - used);
            if (n <= 0) {
                if (n < 0 && errno == EINTR && !g_stop) continue;
                return;
            }
            used += (size_t)n;
            head_end = find_header_end(buf, used);
        }

        size_t head_len = (size_t)(head_end - buf);
        bool keep_alive = !header_has_close(buf, head_len);
        const char *eol = memchr(buf, '\r', head_len);
        if (!eol || eol + 1 >= head_end || eol[1] != '\n') {
            (void)write_all(fd, resp_400_close, sizeof(resp_400_close) - 1);
            return;
        }
        size_t req_line_len = (size_t)(eol - buf);
        if (req_line_len >= 8 && memcmp(eol - 8, "HTTP/1.0", 8) == 0) {
            keep_alive = false;
        } else if (!(req_line_len >= 8 && memcmp(eol - 8, "HTTP/1.1", 8) == 0)) {
            (void)write_all(fd, resp_400_close, sizeof(resp_400_close) - 1);
            return;
        }

        bool ok_write = false;
        if (req_line_len == 21 && memcmp(buf, "GET /healthz HTTP/1.", 20) == 0) {
            if (keep_alive) {
                ok_write = write_all(fd, resp_ok_ka, sizeof(resp_ok_ka) - 1);
            } else {
                ok_write = write_all(fd, resp_ok_close, sizeof(resp_ok_close) - 1);
            }
        } else if (req_line_len == 17 && memcmp(buf, "GET /big HTTP/1.", 16) == 0) {
            if (keep_alive) {
                ok_write = write_all(fd, resp_big_ka, sizeof(resp_big_ka) - 1) &&
                           write_all(fd, g_big_body, BIG_BODY_SIZE);
            } else {
                ok_write = write_all(fd, resp_big_close, sizeof(resp_big_close) - 1) &&
                           write_all(fd, g_big_body, BIG_BODY_SIZE);
            }
        } else if (req_line_len >= 5 && memcmp(buf, "GET /", 5) == 0) {
            (void)write_all(fd, resp_404_close, sizeof(resp_404_close) - 1);
            return;
        } else {
            (void)write_all(fd, resp_400_close, sizeof(resp_400_close) - 1);
            return;
        }

        if (!ok_write || !keep_alive) {
            return;
        }

        size_t rem = used - head_len;
        if (rem > 0) {
            memmove(buf, buf + head_len, rem);
        }
        used = rem;
    }
}

static void *worker_main(void *arg) {
    (void)arg;
    char *buf = malloc(READ_BUF_SIZE);
    if (!buf) return NULL;
    for (;;) {
        int fd = queue_pop(&g_queue);
        if (fd < 0) break;
        handle_connection(fd, buf);
        close(fd);
    }
    free(buf);
    return NULL;
}

int main(int argc, char **argv) {
    int threads = 4;
    int port = 0;
    if (argc >= 2) {
        threads = atoi(argv[1]);
        if (threads < 1) threads = 1;
    }
    if (argc >= 3) {
        port = atoi(argv[2]);
        if (port < 0) port = 0;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    g_big_body = malloc(BIG_BODY_SIZE);
    if (!g_big_body) {
        fprintf(stderr, "error: malloc big body failed\n");
        return 1;
    }
    memset(g_big_body, 'a', BIG_BODY_SIZE);

    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        perror("socket");
        free(g_big_body);
        return 1;
    }
    int yes = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(g_listen_fd);
        free(g_big_body);
        return 1;
    }
    if (listen(g_listen_fd, 1024) < 0) {
        perror("listen");
        close(g_listen_fd);
        free(g_big_body);
        return 1;
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(g_listen_fd, (struct sockaddr *)&addr, &alen) < 0) {
        perror("getsockname");
        close(g_listen_fd);
        free(g_big_body);
        return 1;
    }
    int bound_port = ntohs(addr.sin_port);

    queue_init(&g_queue);
    pthread_t *workers = calloc((size_t)threads, sizeof(pthread_t));
    if (!workers) {
        queue_destroy(&g_queue);
        close(g_listen_fd);
        free(g_big_body);
        return 1;
    }
    for (int i = 0; i < threads; i++) {
        if (pthread_create(&workers[i], NULL, worker_main, NULL) != 0) {
            queue_close(&g_queue);
            for (int j = 0; j < i; j++) pthread_join(workers[j], NULL);
            free(workers);
            queue_destroy(&g_queue);
            close(g_listen_fd);
            free(g_big_body);
            return 1;
        }
    }

    printf("READY %d\n", bound_port);
    fflush(stdout);

    while (!g_stop) {
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) {
                if (g_stop) break;
                continue;
            }
            break;
        }
        if (!queue_push(&g_queue, cfd)) {
            close(cfd);
            break;
        }
    }

    queue_close(&g_queue);
    for (int i = 0; i < threads; i++) {
        pthread_join(workers[i], NULL);
    }
    free(workers);
    queue_destroy(&g_queue);
    close(g_listen_fd);
    free(g_big_body);
    return 0;
}
