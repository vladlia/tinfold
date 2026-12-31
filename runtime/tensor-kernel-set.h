// Every kernel that depends on the instruction set. tensor-dispatch.h includes
// this once for each one, inside its own namespace.
#include "tensor-wide.h"
#include "tensor-product-kernels.h"
#include "tensor-panel-kernels.h"
#include "tensor-projection-kernels.h"
#include "tensor-attention-kernels.h"
#include "tensor-row-kernels.h"
#undef TF_LANES
#undef TF_WIDE_INLINE
