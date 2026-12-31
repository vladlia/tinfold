// Custom in-process Mach-O and ELF + DWARF 4 reader and frame-pointer walker.
// Pure C11, system libraries only, zero heap allocations (uses mmap internally so
// Tinfold memory hooks never observe debug-info loading).

#ifndef TINFOLD_DWARF_H
#define TINFOLD_DWARF_H

#include <stddef.h>
#include <stdint.h>

// One symbolized stack frame. `fn_ptr` and `file_ptr` point into
// process-lifetime memory (mmap'd debug info, string pool, or static literals).
typedef struct {
    const uint8_t *fn_ptr;
    uint64_t fn_len;
    const uint8_t *file_ptr;
    uint64_t file_len;
    uint64_t line;
    uint64_t column;
} TfDwarfFrame;

// Returns 1 if DWARF debug info (.dSYM, N_OSO .o or ELF sections) was loaded, 0 if falling
// back to dladdr / <unknown>.
int tf_dwarf_has_debug_info(void);

// Symbolizes an exact instruction address `pc` (callers walking return
// addresses should pass `tf_call_pc(ret)`). Writes up to `max_frames` resolved frames
// into `out`, ordered innermost-first (`DW_TAG_inlined_subroutine` chain
// followed by the enclosing `DW_TAG_subprogram`).
//
// Returns the total number of frames resolved for `pc` (which may exceed
// `max_frames` if truncated). Returns 0 when debug info is loaded and `pc`
// does not belong to any indexed DWARF subprogram (e.g. C runtime or system
// library frames), or when debug info is absent and `pc` is outside the main
// executable's text.
uint32_t tf_dwarf_symbolize_pc(uintptr_t pc, TfDwarfFrame *out, uint32_t max_frames);

// Walks frame pointers (`x29` or `rbp`) starting at `start_fp` within the current
// thread's stack bounds, stopping when `fp >= boundary_fp` or
// `next_fp >= boundary_fp` (when `boundary_fp` is non-zero, so `boundary_fp`'s
// own frame is excluded). Skips frames that do not symbolize (e.g. C runtime /
// system frames), skips the first `skip` symbolized frames, and writes up to
// `cap` 64-byte `std/stack.Frame` records into `out_frames` (may be NULL when
// `cap == 0`). Returns the total number of symbolized frames after `skip`.
uint64_t tf_dwarf_walk_frames(uintptr_t start_fp, uintptr_t boundary_fp,
                              uint8_t *out_frames, uint64_t cap, uint64_t skip);

// Async-signal-safe frame walker for `--cpu-profile` `SA_SIGINFO`
// handlers. Records `pc` (if non-zero) followed by `tf_call_pc(ret)` for each valid
// caller frame within the current thread's stack bounds, up to `max_pcs`.
// Performs no locks, no allocations, and no DWARF parsing.
// Returns the number of PCs written to `out`.
uint32_t tf_dwarf_capture_raw_pcs(uintptr_t pc, uintptr_t fp,
                                  uintptr_t *out, uint32_t max_pcs);

#endif // TINFOLD_DWARF_H
