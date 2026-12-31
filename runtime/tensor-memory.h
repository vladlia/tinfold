// Keep lock order identical to resident_pair. Do not wait for the warmup
// worker while holding a lock it needs.
static size_t memory_request(const size_t *d) {
  if (d[6] == 261)
    wait_prepared();
  std::lock_guard<std::mutex> lock(resident_lock);
  pthread_mutex_lock(&gpu_lock);
  size_t result = 0;
#if !defined(TF_NO_CHAIN) && !defined(TF_NO_RESIDENT)
  if (d[6] == 261 || (d[6] == 260 && d[2] < owned.used)) trim_quant_scratch();
#endif
  if (d[6] == 260) {
    if (d[2] < owned.used)
      result = 1;
    else {
      expansion.limit = d[0];
      staging.limit = d[1];
      owned.limit = d[2];
    }
  }
  if (d[6] == 260 || d[6] == 261) {
    if (d[6] == 261 || expansion.used > expansion.limit)
      clear_decoded();
    if (d[6] == 261 || staging.used > staging.limit)
      clear_staging();
  } else if (d[6] == 262) {
    expansion.peak = expansion.used;
    staging.peak = staging.used;
    owned.peak = owned.used;
  } else {
    TensorPool *pools[] = {&expansion, &staging, &owned};
    auto &pool = *pools[(d[6] - 263) % 3];
    result = d[6] < 266 ? pool.used : d[6] < 269 ? pool.peak : pool.limit;
  }
  pthread_mutex_unlock(&gpu_lock);
  return result;
}
