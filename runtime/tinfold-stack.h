// Guard-page stack overflow detection (docs/LINUX-X64.md §5.5). Included by
// tinfold-rt.c after TfRtPrivate. A fault in the guard opens it as recovery
// reserve and resumes in a trampoline that raises E0607.
//
//   low        guard          guard + guard_size                      high
//   | floor | reserve | guard |  usable stack ...                       |
//
// Only Linux's main thread has a floor: its mapping would grow past `low`.

enum {
    TF_STACK_REDZONE = 64u * 1024u,
    TF_ALT_STACK_SIZE = 64u * 1024u,
    TF_MAIN_STACK_SIZE = 8u * 1024u * 1024u,
    TF_MIN_STACK_SIZE = 256u * 1024u,
    TF_LINUX_GUARD_SIZE = 32u * 1024u
};

// Order matters: bounds are valid from TF_GUARD_ARMED on.
enum { TF_GUARD_NONE, TF_GUARD_INSTALLING, TF_GUARD_ARMED, TF_GUARD_RECOVERING };

static uintptr_t tf_text_start = 0;
static uintptr_t tf_text_end = 0;

#if defined(__APPLE__)
static void tf_init_text_bounds(void) {
    if (tf_text_start != 0) return;
    const struct mach_header_64 *hdr = (const struct mach_header_64 *)_dyld_get_image_header(0);
    if (!hdr) return;
    unsigned long seg_size = 0;
    uint8_t *seg = getsegmentdata(hdr, "__TEXT", &seg_size);
    if (seg && seg_size > 0) {
        tf_text_start = (uintptr_t)seg;
        tf_text_end = tf_text_start + (uintptr_t)seg_size;
    }
}
#else
static void tf_init_text_bounds(void) {
    TfElfImage image;
    if (tf_text_start != 0 || !tf_elf_main_image(&image)) return;
    tf_text_start = image.text_start;
    tf_text_end = image.text_end;
}
#endif

// Async-signal-safe: the walkable part of the current thread's stack, without
// a closed guard. 0 before the bounds are published.
static int tf_stack_bounds(uintptr_t *low, uintptr_t *high) {
    if (tf_rt_priv.stack_high == 0) return 0;
    *low = tf_rt_priv.guard_state == TF_GUARD_ARMED
        ? tf_rt_priv.guard_addr + tf_rt_priv.guard_size
        : tf_rt_priv.stack_low;
    *high = tf_rt_priv.stack_high;
    return 1;
}

static void tf_panic_stack_from_fault(void);

#if defined(__aarch64__)
__attribute__((cold, noinline, noreturn)) static void tf_panic_stack_trampoline(void) {
    tf_panic_stack_from_fault();
    abort();
}

static int tf_pc_has_own_fp(uintptr_t pc) {
    if (pc < tf_text_start || pc >= tf_text_end) return 0;
    uintptr_t lo = (pc - tf_text_start > 128) ? (pc - 128) : tf_text_start;
    for (uintptr_t p = pc; p > lo; ) {
        p -= 4;
        uint32_t insn = *(const uint32_t *)p;
        // `add x29, sp, #imm` or `mov x29, sp` (`add x29, sp, #0`)
        if ((insn & 0xff8003ffu) == 0x910003fdu) return 1;
        // Stop at previous function's `ret` or unconditional `b`.
        if (insn == 0xd65f03c0u || (insn & 0xfc000000u) == 0x14000000u) return 0;
    }
    return 0;
}

static void tf_context_pc_fp(const ucontext_t *uc, uintptr_t *pc, uintptr_t *fp) {
    *pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    *fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
}

static void tf_resume_in_trampoline(ucontext_t *uc) {
    uintptr_t pc = tf_rt_priv.fault_pc;
    tf_rt_priv.fault_lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
    tf_rt_priv.fault_has_own_fp = tf_pc_has_own_fp(pc);
    if (tf_rt_priv.fault_has_own_fp) {
        uc->uc_mcontext->__ss.__lr = (uint64_t)(pc + 4);
    }
    uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)&tf_panic_stack_trampoline;
}
#elif defined(__x86_64__)
// Entered from the signal handler with every interrupted register intact
// except %rsp and %rip. (%rsp) holds the faulting pc + 1, because unwinders
// look up `return address - 1`, and 8(%rsp) the interrupted %rsp, which is
// the CFA. The caller's frame needs no prologue: .eh_frame describes it.
void tf_panic_stack_trampoline(void) __attribute__((visibility("hidden")));
__asm__(
    ".pushsection .text\n"
    ".p2align 4\n"
    ".globl tf_panic_stack_trampoline\n"
    ".hidden tf_panic_stack_trampoline\n"
    ".type tf_panic_stack_trampoline, @function\n"
    "tf_panic_stack_trampoline:\n"
    ".cfi_startproc\n"
    ".cfi_escape 0x0f, 0x03, 0x77, 0x08, 0x06\n"  // CFA = *(rsp + 8)
    ".cfi_escape 0x10, 0x10, 0x02, 0x77, 0x00\n"  // rip saved at rsp + 0
    "nop\n"
    "callq tf_fault_entry\n"
    "ud2\n"
    ".cfi_endproc\n"
    ".size tf_panic_stack_trampoline, . - tf_panic_stack_trampoline\n"
    ".popsection\n");

__attribute__((cold, noinline, used, visibility("hidden"))) void tf_fault_entry(void) {
    tf_panic_stack_from_fault();
    abort();
}

static void tf_context_pc_fp(const ucontext_t *uc, uintptr_t *pc, uintptr_t *fp) {
    *pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    *fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
}

static void tf_resume_in_trampoline(ucontext_t *uc) {
    uintptr_t rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    // Skip the 128-byte red zone and align for the trampoline's call.
    uintptr_t *slot = (uintptr_t *)((rsp - 128 - 16) & ~(uintptr_t)15);
    slot[0] = tf_rt_priv.fault_pc + 1;
    slot[1] = rsp;
    uc->uc_mcontext.gregs[REG_RSP] = (greg_t)(uintptr_t)slot;
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)&tf_panic_stack_trampoline;
}
#endif

__attribute__((cold, noreturn)) static void tf_stack_guard_fail(void) {
    static const char text[] = "tinfold: cannot install the stack guard\n";
    (void)!write(2, text, sizeof text - 1);
    _exit(3);
}

static void tf_sigsegv_handler(int sig, siginfo_t *si, void *uctx) {
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t low = tf_rt_priv.stack_low;
    uintptr_t guard = tf_rt_priv.guard_addr;
    size_t size = tf_rt_priv.guard_size;
    int state = tf_rt_priv.guard_state;
    if (state == TF_GUARD_INSTALLING) tf_stack_guard_fail();
    if (state != TF_GUARD_NONE && addr >= low - size && addr < guard + size) {
        int saved = errno;
        ucontext_t *uc = (ucontext_t *)uctx;
        tf_context_pc_fp(uc, &tf_rt_priv.fault_pc, &tf_rt_priv.fault_fp);
        // Reserve already open and exhausted: async-signal-safe abort.
        if (state == TF_GUARD_RECOVERING
                || mprotect((void *)guard, size, PROT_READ | PROT_WRITE) != 0) {
            (void)!write(2, tf_double_text, (size_t)tf_double_len);
            _exit(3);
        }
        tf_rt_priv.guard_state = TF_GUARD_RECOVERING;
        tf_resume_in_trampoline(uc);
        errno = saved;
        return;
    }
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    // A fault happens again on return. A signal another process sent does not:
    // Linux gives it a code of zero or less, and macOS a fault address of zero.
    if (si->si_code > 0 && addr != 0) return;
    // Unblocked, the signal ends the process here, not after a return that an
    // emulator may lose it in.
    sigset_t only;
    sigemptyset(&only);
    sigaddset(&only, sig);
    pthread_sigmask(SIG_UNBLOCK, &only, NULL);
    raise(sig);
}

#if defined(__APPLE__)
static size_t tf_guard_bytes(size_t page) { return page; }

static int tf_thread_stack(uintptr_t *low, uintptr_t *high) {
    pthread_t self = pthread_self();
    *high = (uintptr_t)pthread_get_stackaddr_np(self);
    size_t size = pthread_get_stacksize_np(self);
    if (*high < size) return 0;
    *low = *high - size;
    return 1;
}

static size_t tf_prepare_main_stack(uintptr_t *low, uintptr_t high) {
    (void)low; (void)high;
    return 0;
}
#else
static size_t tf_guard_bytes(size_t page) {
    return page > TF_LINUX_GUARD_SIZE ? page : TF_LINUX_GUARD_SIZE;
}

// Allocates and, on the main thread, reads /proc/self/maps, so it runs once
// per thread and never in a signal handler.
static int tf_thread_stack(uintptr_t *low, uintptr_t *high) {
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return 0;
    void *base = NULL;
    size_t size = 0;
    int rc = pthread_attr_getstack(&attr, &base, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0) return 0;
    *low = (uintptr_t)base;
    *high = *low + size;
    return 1;
}

// Linux grows the main stack on demand, so its lower pages are not mapped yet
// and mprotect would fail. One store at the lowest address maps the range
// without touching the pages between. %rsp moves there for the store because
// older kernels reject stack accesses far below it.
static size_t tf_prepare_main_stack(uintptr_t *low, uintptr_t high) {
    if (high - *low > TF_MAIN_STACK_SIZE) *low = high - TF_MAIN_STACK_SIZE;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    *low = (*low + page - 1) & ~(uintptr_t)(page - 1);
    sigset_t all, old;
    sigfillset(&all);
    sigdelset(&all, SIGSEGV);
    sigdelset(&all, SIGBUS);
    pthread_sigmask(SIG_SETMASK, &all, &old);
#if defined(__x86_64__)
    __asm__ volatile(
        "movq %%rsp, %%rbx\n\t"
        "movq %0, %%rsp\n\t"
        "movq $0, (%%rsp)\n\t"
        "movq %%rbx, %%rsp\n\t"
        : : "r"(*low) : "rbx", "memory", "cc");
#endif
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    // Growth stops here even when RLIMIT_STACK allows more.
    if (mprotect((void *)*low, page, PROT_NONE) != 0) tf_stack_guard_fail();
    return page;
}
#endif

static size_t tf_alt_stack_bytes(void) {
    size_t size = TF_ALT_STACK_SIZE;
#if defined(_SC_MINSIGSTKSZ)
    // Extended register state can make the signal frame itself large.
    long min = sysconf(_SC_MINSIGSTKSZ);
    if (min > 0 && (size_t)min + 32768 > size) size = ((size_t)min + 32768 + 4095) & ~(size_t)4095;
#endif
    return size;
}

static int tf_alt_stack_install(void) {
    size_t size = tf_alt_stack_bytes();
    void *alt = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (alt == MAP_FAILED) return 0;
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp = alt;
    ss.ss_size = size;
    if (sigaltstack(&ss, NULL) != 0) {
        munmap(alt, size);
        return 0;
    }
    tf_rt_priv.alt_stack = alt;
    tf_rt_priv.alt_stack_size = size;
    return 1;
}

static void tf_alt_stack_remove(void) {
    if (tf_rt_priv.alt_stack == NULL) return;
    stack_t dis;
    memset(&dis, 0, sizeof dis);
    dis.ss_flags = SS_DISABLE;
    // macOS rejects a size below MINSIGSTKSZ even here.
    dis.ss_size = tf_rt_priv.alt_stack_size;
    // A signal must not find the stack unmapped, so one still in use stays.
    if (sigaltstack(&dis, NULL) != 0) return;
    munmap(tf_rt_priv.alt_stack, tf_rt_priv.alt_stack_size);
    tf_rt_priv.alt_stack = NULL;
}

static int tf_stack_guard_try(int is_main) {
    long sys_page = sysconf(_SC_PAGESIZE);
    size_t page = sys_page > 0 ? (size_t)sys_page : 16384;
    size_t size = tf_guard_bytes(page);
    uintptr_t low, high;
    if (!tf_thread_stack(&low, &high)) return 0;
    tf_rt_priv.stack_low = low;
    tf_rt_priv.stack_high = high;
    if (high - low < TF_MIN_STACK_SIZE || !tf_alt_stack_install()) return 0;
    tf_rt_priv.guard_state = TF_GUARD_INSTALLING;
    atomic_signal_fence(memory_order_seq_cst);
    size_t floor = is_main ? tf_prepare_main_stack(&low, high) : 0;
    uintptr_t guard = (low + floor + TF_STACK_REDZONE + page - 1) & ~(uintptr_t)(page - 1);
    if (mprotect((void *)guard, size, PROT_NONE) != 0) {
        tf_rt_priv.guard_state = TF_GUARD_NONE;
        tf_alt_stack_remove();
        return 0;
    }
    tf_rt_priv.stack_low = low + floor;
    tf_rt_priv.guard_addr = guard;
    tf_rt_priv.guard_size = size;
    atomic_signal_fence(memory_order_seq_cst);
    tf_rt_priv.guard_state = TF_GUARD_ARMED;
    return 1;
}

static void tf_stack_guard_install(int is_main) {
    if (tf_stack_guard_try(is_main)) return;
#if defined(__linux__)
    // Running without overflow recovery would break a language guarantee.
    tf_stack_guard_fail();
#endif
}

static void tf_stack_guard_rearm(void) {
    if (tf_rt_priv.guard_state != TF_GUARD_RECOVERING) return;
    if (mprotect((void *)tf_rt_priv.guard_addr, tf_rt_priv.guard_size, PROT_NONE) != 0) {
        tf_stack_guard_fail();
    }
    tf_rt_priv.guard_state = TF_GUARD_ARMED;
}

static void tf_stack_guard_teardown(void) {
    if (tf_rt_priv.guard_state >= TF_GUARD_ARMED) {
        mprotect((void *)tf_rt_priv.guard_addr, tf_rt_priv.guard_size, PROT_READ | PROT_WRITE);
        tf_rt_priv.guard_state = TF_GUARD_NONE;
        tf_rt_priv.guard_addr = 0;
    }
    tf_alt_stack_remove();
}

// The interrupted pcs whose frames may not have a frame record yet, innermost
// first, and the frame pointer from which the ordinary walk continues.
enum { TF_FAULT_PCS = 16 };
typedef struct {
    uintptr_t pcs[TF_FAULT_PCS];
    uint64_t count;
    uintptr_t fp;
    int in_fault;
} TfFaultPrefix;

#if defined(__aarch64__)
static void tf_fault_prefix(TfFaultPrefix *out) {
    uintptr_t pc = tf_rt_priv.fault_pc;
    uintptr_t fp = tf_rt_priv.fault_fp;
    uintptr_t lr = tf_rt_priv.fault_lr;
    out->fp = fp;
    if (pc >= tf_text_start && pc < tf_text_end) {
        out->pcs[out->count++] = pc;
        if (!tf_rt_priv.fault_has_own_fp && lr >= 4 && (tf_boundary == 0 || fp < tf_boundary)) {
            out->pcs[out->count++] = tf_call_pc(lr);
        }
    } else if (lr >= 4) {
        out->pcs[out->count++] = tf_call_pc(lr);
    }
}
#else
// Steps with .eh_frame from the fault to its first Tinfold caller. That
// caller is stopped at a call, so its own frame record exists.
static _Unwind_Reason_Code tf_fault_step(struct _Unwind_Context *ctx, void *raw) {
    TfFaultPrefix *out = (TfFaultPrefix *)raw;
    if (!out->in_fault) {
        out->in_fault = _Unwind_GetRegionStart(ctx) == (uintptr_t)&tf_panic_stack_trampoline;
        return _URC_NO_REASON;
    }
    uintptr_t fp = (uintptr_t)_Unwind_GetGR(ctx, 6);
    int is_caller = out->count > 0;
    if (is_caller && tf_boundary != 0 && fp >= tf_boundary) {
        out->fp = 0;
        return _URC_END_OF_STACK;
    }
    uintptr_t pc = tf_call_pc((uintptr_t)_Unwind_GetIP(ctx));
    out->pcs[out->count++] = pc;
    if (is_caller && tf_dwarf_symbolize_pc(pc, NULL, 0) > 0) {
        out->fp = fp;
        return _URC_END_OF_STACK;
    }
    return out->count < TF_FAULT_PCS ? _URC_NO_REASON : _URC_END_OF_STACK;
}

static void tf_fault_prefix(TfFaultPrefix *out) {
    _Unwind_Backtrace(tf_fault_step, out);
}
#endif
