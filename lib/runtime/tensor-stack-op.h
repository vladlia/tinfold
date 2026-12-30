// Shared command numbers with std/tensor/{resident,moe}. Classify once
// so disabled builds decline the same operations as enabled builds.
struct StackOp {
  size_t code;
  bool continuation() const { return code >= 329 && code <= 331; }
  bool dense() const {
    return code == 290 || code == 292 || code == 293 ||
           (code >= 296 && code <= 298) || code == 313 || code == 314 ||
           (code >= 319 && code <= 324) || code == 326 || code == 327 || code == 329 || code == 330;
  }
  bool routed() const {
    return code == 310 || code == 315 || code == 325 || code == 328 || code == 331;
  }
  bool compact() const {
    return code == 296 || code == 298 || code == 314 || code == 320 ||
           code == 322 || code == 324 || code == 327 || code == 330;
  }
  bool token_only() const { return (code >= 321 && code <= 325) || continuation(); }
  bool cache_only() const { return code >= 326 && code <= 328; }
  bool prefill_head() const {
    return code == 319 || code == 320 || code == 323 || code == 324;
  }
  bool greedy() const {
    return (code >= 313 && code <= 315) || prefill_head() || token_only();
  }
  bool projected() const { return code == 297 || code == 298 || greedy(); }
  bool fast() const {
    return code == 293 || code == 296 || projected() || cache_only();
  }
};
