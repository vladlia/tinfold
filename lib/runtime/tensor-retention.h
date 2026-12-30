// Access only under gpu_lock. Concurrent and nested tensor requests share
// an observation interval. A short decode must not age the prefill slots.
struct ScratchDemand {
  bool needed = false;
  bool cold = false;

  void observe(bool active) {
    cold = false;
    needed = active;
  }

  bool expired() {
    bool release = cold && !needed;
    cold = !needed && !release;
    needed = false;
    return release;
  }
};

struct ScratchRetention {
  size_t active = 0;
  ScratchDemand slots[4], recurrent;

  void reset() {
    // A hard eviction does not close any outstanding scopes.
    for (auto &slot : slots)
      slot = {};
    recurrent = {};
  }

  void record(const size_t words[4]) {
    for (size_t i = 0; i < 4; ++i)
      if (words[i] * sizeof(float) > buffers[i].length / 2)
        slots[i].observe(active != 0);
  }

  void finish() {
    if (!active || --active)
      return;
    for (size_t i = 0; i < 4; ++i) {
      if (slots[i].expired() && buffers[i]) {
        staging.used -= buffers[i].length;
        buffers[i] = nil;
      }
    }
    if (recurrent.expired()) {
      staging.used -= recurrent_staging.bytes;
      recurrent_staging = {};
    }
  }
};
static ScratchRetention retention;

static size_t scratch_request(bool begin) {
  pthread_mutex_lock(&gpu_lock);
  if (begin)
    ++retention.active;
  else
    retention.finish();
  pthread_mutex_unlock(&gpu_lock);
  return 0;
}
