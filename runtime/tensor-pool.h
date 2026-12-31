// The worker threads behind parallel_for where there is no libdispatch. They
// start on first use and stay for the life of the process.
#include <algorithm>
#include <atomic>
#include <pthread.h>

struct ParallelWork {
  size_t jobs;
  void *context;
  void (*run)(void *, size_t);
  std::atomic<size_t> next{0};

  void drain() {
    for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < jobs;)
      run(context, i);
  }
};

struct WorkerPool {
  // Held by the one caller whose work the pool is running.
  pthread_mutex_t owner = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
  pthread_cond_t idle = PTHREAD_COND_INITIALIZER;
  ParallelWork *work = nullptr;
  size_t workers = 0, active = 0, round = 0;

  static void *serve(void *self) {
    static_cast<WorkerPool *>(self)->loop();
    return nullptr;
  }

  void loop() {
    size_t seen = 0;
    pthread_mutex_lock(&lock);
    for (;;) {
      while (!work || round == seen)
        pthread_cond_wait(&ready, &lock);
      seen = round;
      ParallelWork *current = work;
      ++active;
      pthread_mutex_unlock(&lock);
      current->drain();
      pthread_mutex_lock(&lock);
      if (--active == 0)
        pthread_cond_signal(&idle);
    }
  }

  // The caller holds `owner`. Fewer threads than asked for is not an error,
  // because the calling thread does whatever is left.
  void start(size_t wanted) {
    pthread_attr_t attr;
    if (workers >= wanted || pthread_attr_init(&attr))
      return;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    while (workers < wanted && !pthread_create(&thread, &attr, serve, this))
      ++workers;
    pthread_attr_destroy(&attr);
  }

  void run(ParallelWork &job, size_t cores) {
    start(std::min(job.jobs, cores) - 1);
    pthread_mutex_lock(&lock);
    work = &job;
    ++round;
    pthread_cond_broadcast(&ready);
    pthread_mutex_unlock(&lock);
    job.drain();
    // Every job has been taken. A worker that has not woken yet must not see
    // this work once it goes out of scope.
    pthread_mutex_lock(&lock);
    work = nullptr;
    while (active)
      pthread_cond_wait(&idle, &lock);
    pthread_mutex_unlock(&lock);
  }
};

// A nested call, or one made while another thread has the pool, runs in order
// on its own thread. Results do not depend on which thread ran a job.
static inline void parallel_for(size_t jobs, void *context,
                                void (*fn)(void *, size_t)) {
  static WorkerPool &pool = *new WorkerPool;
  ParallelWork work{jobs, context, fn};
  size_t cores = cpu_cores();
  if (jobs < 2 || cores < 2 || pthread_mutex_trylock(&pool.owner)) {
    work.drain();
    return;
  }
  pool.run(work, cores);
  pthread_mutex_unlock(&pool.owner);
}
