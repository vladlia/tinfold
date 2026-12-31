// Parallelize columns, never the reduction. Stream a contiguous stripe of
// each depth row, reusing the same weights for a short batch of tokens.
#include <algorithm>
#include <unistd.h>

constexpr size_t projection_grain = 1024 * 1024;
static bool short_projection(Product p, Panel b) {
  return p.m <= 4 && p.n >= 16 && p.n % 4 == 0 &&
         (p.m == 1 || b.bytes >= projection_grain) &&
         (b.width == 16 || b.width == 8);
}

static size_t projection_jobs(Product p, Panel b) {
  const size_t cores = cpu_cores();
  size_t cap = projection_workers ? std::min(cores, projection_workers) : cores;
  // A single BF16 row streams each weight once. Amortize work submission
  // and the extra strided reads over at least twice the ordinary grain.
  size_t grain = projection_grain * (p.m == 1 && b.bf16 ? 2 : 1);
  return std::min({cap, (p.n + 63) / 64, 1 + b.bytes / grain});
}

static void project_short(Product p, Panel b) {
  size_t jobs = projection_jobs(p, b);
  Projection work = {p, b, jobs};
  if (jobs == 1)
    return project_job(&work, 0);
  parallel_for(jobs, &work, project_job);
}
