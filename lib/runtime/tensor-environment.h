// Environment settings that std/llm reads through the tensor entry point.
static size_t storage_env(size_t field, Slice dst) {
  static const char *names[] = {"TINLLM_PLACE", "TINLLM_MEMORY_BUDGET_MB", "TINLLM_KV_HEADROOM_MB"};
  if (field >= 3) return 0;
  const char *v = getenv(names[field]);
  if (!v) return 0;
  size_t n = strlen(v);
  if (n <= dst.len * 4) memcpy(dst.data, v, n);
  return n + 1;
}

// Opcode 372 returns length + 1, or zero for an unset variable.
// Parsing and precedence are shared with the command line in Tinfold.
static size_t quant_cache_environment(size_t index, Slice dst) {
  static const char *const names[] = {"TINLLM_KV_DTYPE", "TINLLM_PREFIX_CACHE_MB",
                                     "TINLLM_PREFIX_CACHE_TTL_S"};
  if (index >= 3) return 0;
  const char *value = getenv(names[index]);
  if (!value) return 0;
  size_t len = strlen(value);
  if (len > dst.len) return 1;
  for (size_t i = 0; i < len; ++i) dst.data[i] = uint8_t(value[i]);
  return len + 1;
}
