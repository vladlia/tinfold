// Operating-system layer of the Tinfold runtime: clocks, locks, the running
// executable, and the host's target and CPU features (docs/LINUX-X64.md §5).
#ifndef TINFOLD_OS_H
#define TINFOLD_OS_H

#include <errno.h>
#include <signal.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <os/lock.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <sys/syscall.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#else
#error "unsupported Tinfold host platform"
#endif

static uint64_t tf_clock_ns(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

// Waits until process `pid`, which need not be a child, ends.
static inline void tf_wait_exit(pid_t pid) {
#if defined(__APPLE__)
    int queue = kqueue();
    struct kevent change, event;
    EV_SET(&change, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, 0);
    while (queue >= 0) {
        int found = kevent(queue, &change, 1, &event, 1, 0);
        if (found > 0 || (found < 0 && errno == ESRCH)) return;
        if (errno != EINTR) break;
    }
#elif defined(SYS_pidfd_open)
    int handle = (int)syscall(SYS_pidfd_open, pid, 0);
    if (handle < 0 && errno == ESRCH) return;
    struct pollfd wait = {handle, POLLIN, 0};
    while (handle >= 0) {
        if (poll(&wait, 1, -1) > 0) return;
        if (errno != EINTR) break;
    }
#endif
    // Without a notification, look for the process now and then.
    while (kill(pid, 0) == 0 || errno == EPERM) usleep(50000);
}

// The caller's address inside the call that produced `ret`.
static inline uintptr_t tf_call_pc(uintptr_t ret) {
#if defined(__aarch64__)
    return ret - 4;
#else
    return ret - 1;
#endif
}

// Zero-initialized 4-byte lock with no init or destroy.
#if defined(__APPLE__)
typedef os_unfair_lock TfLock;
#define TF_LOCK_INIT OS_UNFAIR_LOCK_INIT
static inline void tf_lock(TfLock *lock) { os_unfair_lock_lock(lock); }
static inline void tf_unlock(TfLock *lock) { os_unfair_lock_unlock(lock); }
#else
// 0 unlocked, 1 locked, 2 locked with possible waiters.
typedef struct { _Atomic uint32_t state; } TfLock;
#define TF_LOCK_INIT {0}
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "TfLock needs lock-free atomics");

static __attribute__((cold, noinline)) void tf_lock_wait(TfLock *lock) {
    int saved = errno;
    // EINTR, EAGAIN and spurious wakeups all retry the exchange.
    while (atomic_exchange_explicit(&lock->state, 2, memory_order_acquire) != 0) {
        syscall(SYS_futex, &lock->state, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
    }
    errno = saved;
}

static inline void tf_lock(TfLock *lock) {
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&lock->state, &expected, 1,
            memory_order_acquire, memory_order_relaxed)) {
        tf_lock_wait(lock);
    }
}

static inline void tf_unlock(TfLock *lock) {
    if (atomic_exchange_explicit(&lock->state, 0, memory_order_release) == 2) {
        int saved = errno;
        syscall(SYS_futex, &lock->state, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        errno = saved;
    }
}
#endif
_Static_assert(sizeof(TfLock) == 4 && _Alignof(TfLock) == 4, "TfLock layout");

// Writes the NUL-terminated path of the running executable. 0 on failure.
static int tf_executable_path(char *out, size_t cap) {
#if defined(__APPLE__)
    uint32_t size = (uint32_t)cap;
    return _NSGetExecutablePath(out, &size) == 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, cap);
    if (n <= 0 || (size_t)n >= cap) return 0;
    out[n] = 0;
    return 1;
#endif
}

// Matches `Target` in compiler/src/tables/target.tin; 0 is an unknown host.
uint64_t tf_host_target(void) {
#if defined(__APPLE__) && defined(__aarch64__)
    return 1;
#elif defined(__linux__) && defined(__x86_64__)
    return 2;
#else
    return 0;
#endif
}

// Processors this process may run on. A container's CPU quota is not counted.
uint64_t tf_cpu_count(void) {
#if defined(__linux__)
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return (uint64_t)n;
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint64_t)n : 1;
}

// Matches the feature bits in lib/std/simd.tin (bits 0..4); higher bits are
// ISA extensions queried by std crypto backends.
enum {
    TF_CPU_SSE2 = 1, TF_CPU_AVX2 = 2, TF_CPU_AVX512 = 4,
    TF_CPU_NEON = 8, TF_CPU_SME2 = 16,
    TF_CPU_BMI2 = 32, TF_CPU_ADX = 64, TF_CPU_SHA = 128,
    TF_CPU_PCLMUL = 256
};

#if defined(__x86_64__)
static uint64_t tf_cpu_detect(void) {
    unsigned a, b, c, d;
    uint64_t features = TF_CPU_SSE2;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return features;
    if (c & bit_PCLMUL) features |= TF_CPU_PCLMUL;
    unsigned a7 = 0, b7 = 0, c7 = 0, d7 = 0;
    int has_leaf7 = __get_cpuid_count(7, 0, &a7, &b7, &c7, &d7);
    if (has_leaf7) {
        if (b7 & bit_BMI2) features |= TF_CPU_BMI2;
        if (b7 & bit_ADX) features |= TF_CPU_ADX;
        if ((b7 & bit_SHA) && (c & bit_SSSE3) && (c & bit_SSE4_1)) features |= TF_CPU_SHA;
    }
    const unsigned need = bit_OSXSAVE | bit_AVX | bit_FMA | bit_F16C;
    if (!has_leaf7 || (c & need) != need) return features;
    // The CPU flags alone are not enough: the OS must save the registers.
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 0x6u) != 0x6u || !(b7 & bit_AVX2)) return features;
    features |= TF_CPU_AVX2;
    const unsigned wide = bit_AVX512F | bit_AVX512BW | bit_AVX512DQ | bit_AVX512VL;
    if ((lo & 0xe6u) == 0xe6u && (b7 & wide) == wide) {
        features |= TF_CPU_AVX512;
    }
    return features;
}
#else
static uint64_t tf_cpu_detect(void) {
#if defined(__APPLE__)
    int sme2 = 0;
    size_t size = sizeof sme2;
    if (sysctlbyname("hw.optional.arm.FEAT_SME2", &sme2, &size, NULL, 0) == 0 && sme2) {
        return TF_CPU_NEON | TF_CPU_SME2;
    }
#endif
    return TF_CPU_NEON;
}
#endif

uint64_t tf_cpu_features(void) {
    static _Atomic uint64_t cached;
    uint64_t features = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!features) {
        features = tf_cpu_detect();
        atomic_store_explicit(&cached, features, memory_order_relaxed);
    }
    return features;
}

#endif // TINFOLD_OS_H
