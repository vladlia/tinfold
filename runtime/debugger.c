// Only linked for --debugger. A local stream socket on stdin carries records
// independently of the program's stdout and stderr. No socket means run normally.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>

extern const uint64_t tf_debug_source;
static int attached = -1;
static pthread_t owner;

// A closed debugger must reach _exit(125) below, not raise SIGPIPE.
static ssize_t send_some(const void *bytes, size_t length) {
#if defined(__linux__)
    return send(0, bytes, length, MSG_NOSIGNAL);
#else
    return write(0, bytes, length);
#endif
}

static void send_record(uint64_t *record) {
    size_t left = 4 * sizeof(uint64_t);
    while (left) {
        ssize_t n = send_some((char *)(record + 4) - left, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(125);
        left -= n;
    }
}

// Continue in bounded batches. Keep the latest write at each site in
// completion order and a suffix of exact events for reverse inspection.
enum { RECENT = 128, SITES = 256, BATCH = 65536 };
typedef struct { uint64_t words[4]; } Event;
static Event recent[RECENT], writes[SITES];
static size_t used, written, remaining, stop_count;
static uint64_t stops[SITES];

static void receive(void *dst, size_t length) {
    while (length) {
        ssize_t n = read(0, dst, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(125);
        dst = (char *)dst + n;
        length -= n;
    }
}

static void command(void) {
    char op;
    receive(&op, 1);
    if (op == 's') return;
    if (op != 'c') _exit(125);
    receive(&stop_count, sizeof stop_count);
    if (stop_count > SITES) _exit(125);
    receive(stops, stop_count * sizeof *stops);
    remaining = BATCH;
}

static void retain(Event event) {
    if (used >= RECENT) {
        Event old = recent[used % RECENT];
        if (old.words[0] == 3) {
            for (size_t i = 0; i < written; ++i) {
                if (writes[i].words[1] != old.words[1]) continue;
                memmove(&writes[i], &writes[i+1], (written-i-1) * sizeof(Event));
                --written;
                break;
            }
            writes[written++] = old;
        }
    }
    recent[used++ % RECENT] = event;
}

static void flush_events(void) {
    if (used > RECENT) {
        uint64_t gap[] = {6, used - RECENT, written, 0};
        send_record(gap);
        for (size_t i = 0; i < written; ++i) send_record(writes[i].words);
    }
    for (size_t i = used > RECENT ? used - RECENT : 0; i < used; ++i) {
        Event event = recent[i % RECENT];
        if (event.words[0] == 2) event.words[0] = 7; // already executed
        send_record(event.words);
    }
    remaining = used = written = 0;
}

static int should_stop(uint64_t phase, uint64_t site) {
    if (phase != 2 && phase != 3) return 1;
    if (phase == 2) {
        if (--remaining == 0) return 1;
        for (size_t i = 0; i < stop_count; ++i)
            if (stops[i] == site) return 1;
    }
    return written == SITES;
}

void tf_debug(uint64_t phase, uint64_t site, const void *slot, uint64_t width) {
    if (attached < 0) {
        struct sockaddr_storage address;
        socklen_t length = sizeof address;
        attached = getsockname(0, (struct sockaddr *)&address, &length) == 0
            && address.ss_family == AF_UNIX;
        if (!attached) return;
        owner = pthread_self();
        // A trap can exit inside a batch, before the next stop is reached.
        if (atexit(flush_events) != 0) _exit(125);
        uint64_t hello[] = { 5, 1, 0, tf_debug_source };
        send_record(hello);
    }
    if (!attached) return;
    if (!pthread_equal(owner, pthread_self())) _exit(126);
    uint64_t record[] = { phase, site, width, 0 };
    if (slot && width <= 8) memcpy(&record[3], slot, width);
    if (remaining) {
        if (!should_stop(phase, site)) {
            Event event;
            memcpy(event.words, record, sizeof record);
            retain(event);
            return;
        }
        flush_events();
    }
    send_record(record);
    if (phase == 2) command();
}
