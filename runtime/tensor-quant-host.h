// Stands in for tensor-quant-metal.h where there is no Metal device, so the
// callers run their CPU path.
#pragma once
static bool quant_project_metal(const QuantMatrix &, size_t, const float *, float *) {
  return false;
}
static bool quant_multi_metal(const QuantMatrix *const *, size_t, size_t, size_t, size_t,
                              const float *, float *) {
  return false;
}
static bool quant_ffn_metal(const QuantMatrix &, const QuantMatrix &, const QuantMatrix &, size_t,
                            const float *, float *) {
  return false;
}
static bool quant_out_ffn_metal(const QuantMatrix &, const QuantMatrix &, const QuantMatrix &,
                                const QuantMatrix &, size_t, const Slice *, float *) {
  return false;
}
static void trim_quant_scratch() {}
static size_t live_metal_bytes() { return owned.used; }
// Without a device no model or session handle exists. Creating one returns 0,
// and the calls that need a handle fail.
static size_t refuse_quant_gpu(size_t op) {
  switch (op) {
  case 361: // add a layer
  case 371: // pool statistics
    return 1;
  case 395: // add a glimmer layer
    return 4;
  case 363: // decode a token
  case 365: // prefill a chunk
    return 5;
  default:
    return 0;
  }
}
