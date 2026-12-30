// Stands in for tensor-metal.h where there is no Metal device. Nothing reports
// a device, so every operation runs on the CPU or is refused.
#include <pthread.h>

typedef struct NoDeviceBuffer *DeviceBuffer;
#define TF_POOL

#include "tensor-staging.h"

static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static const bool warming = false;
static size_t pending_output;

extern "C" void *tf_tensor_pages_alloc(size_t bytes);
extern "C" int tf_tensor_pages_release(void *base);

static bool ensure_device() { return false; }
static bool shared_memory() { return false; }
static size_t max_buffer_bytes() { return 0; }
static size_t working_set_bytes() { return 0; }
static DeviceBuffer new_buffer(size_t) { return nullptr; }
static void *buffer_bytes(DeviceBuffer) { return nullptr; }
static DeviceBuffer bind_pages(const float *, size_t, size_t &) { return nullptr; }
static void clear_staging() { staging.used = pending_output; }
static void wait_prepared() {}
static void warm_gpu(size_t, size_t, size_t, bool, bool) {}
static bool reserve_for_plan(size_t, size_t, size_t) { return false; }
static bool submit_product(Product, DeviceBuffer const *) { return false; }
static bool gpu_run(Product, bool) { return false; }
static bool gpu_product(Product, bool) { return false; }
static size_t scratch_request(bool) { return 0; }
