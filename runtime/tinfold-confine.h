// Gives up what a process that handles untrusted input doesn't need
// (docs/TINSTUDY-TINFOLD-SERVER.md, "The sandbox").
// Included by tinfold-rt.c. Only Linux on x86-64 can do it.
#ifndef TINFOLD_CONFINE_H
#define TINFOLD_CONFINE_H

// What `tf_confinement` finds, and what `tf_confine` did.
enum {
    TF_CONFINE_FAILED = -1,
    TF_CONFINE_NONE = 0,
    TF_CONFINE_CALLS = 1,
    TF_CONFINE_CALLS_AND_FILES = 2
};

#if defined(__linux__) && defined(__x86_64__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>

// Landlock's interface is stable, but older system headers don't have it.
enum {
    TF_LANDLOCK_CREATE = 444,
    TF_LANDLOCK_ADD_RULE = 445,
    TF_LANDLOCK_RESTRICT = 446,
    TF_LANDLOCK_VERSION = 1,  // a flag of `create`
    TF_LANDLOCK_PATH_BENEATH = 1,
    TF_LANDLOCK_READ_FILE = 1 << 2,
    TF_LANDLOCK_READ_DIR = 1 << 3,
    // Every access to files that the first version knows.
    TF_LANDLOCK_ALL = (1 << 13) - 1
};

struct tf_landlock_path {
    uint64_t allowed;
    int32_t folder;
} __attribute__((packed));

static long tf_landlock_version(void) {
    return syscall(TF_LANDLOCK_CREATE, NULL, 0, TF_LANDLOCK_VERSION);
}

// Limits files to reading below `folders`, which end with a 0 byte each.
static int tf_confine_files(const u8 *folders, u64 len) {
    uint64_t handled = TF_LANDLOCK_ALL;
    int rules = (int)syscall(TF_LANDLOCK_CREATE, &handled, sizeof handled, 0);
    if (rules < 0) return 0;
    int ok = 1;
    for (u64 at = 0; ok && at < len; at += strlen((const char *)folders + at) + 1) {
        struct tf_landlock_path rule = { .allowed = TF_LANDLOCK_READ_FILE | TF_LANDLOCK_READ_DIR };
        rule.folder = open((const char *)folders + at, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (rule.folder < 0 && errno == ENOENT) continue;  // It has nothing to read.
        ok = rule.folder >= 0 && syscall(TF_LANDLOCK_ADD_RULE, rules, TF_LANDLOCK_PATH_BENEATH, &rule, 0) == 0;
        if (rule.folder >= 0) close(rule.folder);
    }
    ok = ok && syscall(TF_LANDLOCK_RESTRICT, rules, 0) == 0;
    close(rules);
    return ok;
}

#define TF_LOAD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define TF_ANSWER(what) BPF_STMT(BPF_RET | BPF_K, what)
#define TF_REFUSE(error) TF_ANSWER(SECCOMP_RET_ERRNO | (error))
#define TF_ALLOW(call) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, call, 0, 1), TF_ANSWER(SECCOMP_RET_ALLOW)
// Allows `call` if its argument `n` has none of the bits in `mask`, which covers its lower half.
#define TF_ALLOW_WITHOUT(call, n, mask) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, call, 0, 4), TF_LOAD(args[n]), \
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, (uint32_t)(mask), 0, 1), TF_REFUSE(EPERM), \
    TF_ANSWER(SECCOMP_RET_ALLOW)

// What is left: memory, time, reading files, writing to the standard streams, and ending.
// It can't change signals, so nothing keeps `tf_die_after` from ending the process.
// A signal handler can't return either, because that could block a signal.
static int tf_confine_calls(void) {
    struct sock_filter filter[] = {
        TF_LOAD(arch),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
        TF_ANSWER(SECCOMP_RET_KILL_PROCESS),
        TF_LOAD(nr),
        TF_ALLOW(SYS_read),
        TF_ALLOW(SYS_lseek),
        TF_ALLOW(SYS_close),
        TF_ALLOW(SYS_fstat),
        TF_ALLOW(SYS_getdents64),
        TF_ALLOW(SYS_readlink),
        TF_ALLOW(SYS_munmap),
        TF_ALLOW(SYS_brk),
        TF_ALLOW(SYS_clock_gettime),
        TF_ALLOW(SYS_sched_getaffinity),
        TF_ALLOW(SYS_exit),
        TF_ALLOW(SYS_exit_group),
        // The runtime tries this before `write`, in case the output is a socket.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_sendto, 0, 1), TF_REFUSE(ENOTSOCK),
        // Only reading, and nothing that creates or changes a file.
        TF_ALLOW_WITHOUT(SYS_openat, 2, ~(O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_NONBLOCK)),
        TF_ALLOW_WITHOUT(SYS_mmap, 2, ~(PROT_READ | PROT_WRITE)),
        // The system uses only the lower half of a file descriptor.
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_write, 1, 0), TF_REFUSE(EPERM),
        TF_LOAD(args[0]),
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, STDERR_FILENO, 0, 1), TF_REFUSE(EPERM),
        TF_ANSWER(SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = { sizeof filter / sizeof filter[0], filter };
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

int64_t tf_confinement(void) {
    // A system with filters can't read this one. gVisor can't answer
    // SECCOMP_GET_ACTION_AVAIL, although it has filters.
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, NULL) == 0 || errno != EFAULT) return TF_CONFINE_NONE;
    return tf_landlock_version() >= 1 ? TF_CONFINE_CALLS_AND_FILES : TF_CONFINE_CALLS;
}

void tf_keep_private(void) { (void)prctl(PR_SET_DUMPABLE, 0, 0, 0, 0); }

// `folders` end with a 0 byte each. After a failure the process may have lost some rights.
int64_t tf_confine(const u8 *folders, u64 len, u64 memory) {
    int64_t kind = tf_confinement();
    if (kind == TF_CONFINE_NONE) return kind;
    if (len > 0 && folders[len - 1] != 0) return TF_CONFINE_FAILED;
    struct rlimit data;
    if (getrlimit(RLIMIT_DATA, &data) != 0) return TF_CONFINE_FAILED;
    // A stricter limit of the system stays.
    if (memory < data.rlim_max) data.rlim_max = memory;
    if (memory < data.rlim_cur) data.rlim_cur = memory;
    if (setrlimit(RLIMIT_DATA, &data) != 0) return TF_CONFINE_FAILED;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return TF_CONFINE_FAILED;
    tf_keep_private();
    if (kind == TF_CONFINE_CALLS_AND_FILES && !tf_confine_files(folders, len)) return TF_CONFINE_FAILED;
    return tf_confine_calls() ? kind : TF_CONFINE_FAILED;
}
#else
int64_t tf_confinement(void) { return TF_CONFINE_NONE; }
void tf_keep_private(void) {}
int64_t tf_confine(const u8 *folders, u64 len, u64 memory) {
    (void)folders; (void)len; (void)memory;
    return TF_CONFINE_NONE;
}
#endif

#endif
