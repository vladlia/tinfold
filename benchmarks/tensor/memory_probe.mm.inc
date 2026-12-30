// Compiled into private benchmark copies only, sampled outside timers.
// Scope exit precedes sample 35. Sample 36 follows explicit trimming.
#include <mach/mach.h>
#include <sys/resource.h>
extern "C" void measure_pools(void) {
  static unsigned tick;
  ++tick;
  if (tick != 2 && tick != 4 && tick != 34 && tick != 35 && tick != 36) return;
  mach_task_basic_info_data_t info = {};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  struct rusage r = {};
  if(task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count)
       != KERN_SUCCESS || getrusage(RUSAGE_SELF, &r)) abort();
  size_t cache=0, scratch=0, live=0;
  for(auto &v:decoded)cache+=v.data.capacity()*4+v.source.capacity();
  std::lock_guard<std::mutex> lock(resident_lock);
#ifndef TF_NO_RESIDENT
  for(auto &entry:residents)live+=entry.second.rows*entry.second.cols*4;
#endif
  pthread_mutex_lock(&gpu_lock);
  for(auto &buffer:buffers)scratch+=buffer.length;
  pthread_mutex_unlock(&gpu_lock);
  fprintf(stderr,"sample %llu %ld %zu %zu %zu\n",
          (unsigned long long)info.resident_size,r.ru_maxrss,cache,scratch,live);
}
