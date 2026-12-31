// Vector types and operations of the CPU kernels. arm64 uses NEON itself. Other
// processors get the same names on Clang vectors, so every kernel has one body.
#if defined(__aarch64__)
#include <arm_neon.h>
#include <arm_sme.h>
#else
#include "tensor-simd-portable.h"
#endif
