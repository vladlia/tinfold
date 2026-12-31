#pragma once
// Runs `fn(context, i)` for every i below `jobs` and returns when all are done.
// Each job must be independent of the others.
#include <stddef.h>
#include <stdint.h>
#if defined(__APPLE__)
#include <algorithm>
#include <dispatch/dispatch.h>
#include <unistd.h>

static inline size_t cpu_cores() {
  static const size_t cores = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
  return cores;
}

static inline void parallel_for(size_t jobs, void *context,
                                void (*fn)(void *, size_t)) {
  dispatch_apply_f(jobs, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                   context, fn);
}
#else
extern "C" uint64_t tf_cpu_count(void);
static inline size_t cpu_cores() {
  static const size_t cores = tf_cpu_count();
  return cores;
}
#include "tensor-pool.h"
#endif
