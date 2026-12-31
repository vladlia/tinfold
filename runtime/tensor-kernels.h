// Every CPU kernel. Shapes and spans have been checked before entering one.
#include "tensor-simd.h"
#include "tensor-types.h"
#include "tensor-matrix.h"
#include "tensor-attention-tiles.h"
#include "tensor-dispatch.h"
#include "tensor-parallel.h"
