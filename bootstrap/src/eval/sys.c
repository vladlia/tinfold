#include "eval_priv.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

static void store_bool(Eval *ev, uint32_t fi, bool has_dst, Place dst, bool v) {
    if (has_dst) ev->frames[fi].data[dst.offset] = v ? 1u : 0u;
}

static void store_u64(Eval *ev, uint32_t fi, bool has_dst, Place dst, uint64_t v) {
    if (has_dst) ev_write_u64(ev->frames[fi].data + dst.offset, v);
}

static void store_opt(Eval *ev, uint32_t fi, bool has_dst, Place dst, uint32_t payload_offset,
                      bool some, uint64_t val, uint32_t width) {
    if (!has_dst) return;
    uint8_t *p = ev->frames[fi].data + dst.offset;
    memset(p, 0, dst.width);
    if (some) {
        p[0] = 1;
        memcpy(p + payload_offset, &val, width);
    }
}

static void copy_slice_to_buf(Eval *ev, uint32_t fi, Place place, Buf *out) {
    uint64_t sid, off, len;
    ev_read_slice(ev->frames[fi].data + place.offset, &sid, &off, &len);
    buf_clear(out);
    if (len > 0) buf_push_bytes(out, ev_storage(ev, sid, (size_t)off), (size_t)len);
    buf_push_byte(out, 0);
}

static int ev_get_file(const Eval *ev, uint64_t fd) {
    if (fd < EVAL_FIRST_FILE_FD) return -1;
    uint64_t idx = fd - EVAL_FIRST_FILE_FD;
    if (idx >= ev->file_count) return -1;
    return ev->files[idx];
}

static bool write_all_raw_fd(int fd, const uint8_t *data, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool ev_write_fd(Eval *ev, uint64_t fd, const uint8_t *data, size_t len) {
    if (fd == 1 || fd == 2) {
        FILE *fp = (fd == 1) ? ev->out_fp : ev->err_fp;
        if (!fp) return true;
        if (fflush(fp) != 0) return false;
        if (len == 0) return true;
        int raw = fileno(fp);
        if (raw >= 0) return write_all_raw_fd(raw, data, len);
        return fwrite(data, 1, len, fp) == len && fflush(fp) == 0;
    }
    int raw = ev_get_file(ev, fd);
    if (raw < 0) return false;
    return write_all_raw_fd(raw, data, len);
}

static bool ev_open_file(Eval *ev, const uint8_t *path, size_t len, uint8_t mode, uint64_t *out_fd) {
    if (mode > 3 || len == 0) return false;
    if (!os_valid_utf8(path, len, NULL, NULL)) return false;
    if (memchr(path, 0, len) != NULL) return false;
    char *cpath = xmalloc(len + 1);
    memcpy(cpath, path, len);
    cpath[len] = '\0';
    int flags = (mode == 0) ? O_RDONLY
              : (mode == 3) ? (O_RDONLY | O_NONBLOCK | O_NOCTTY)
              : (mode == 2) ? (O_WRONLY | O_CREAT | O_APPEND)
                            : (O_WRONLY | O_CREAT | O_TRUNC);
    int raw = open(cpath, flags | O_CLOEXEC, 0644);
    free(cpath);
    if (raw < 0) return false;
    struct stat st;
    if (mode == 3 && (fstat(raw, &st) != 0 || !S_ISREG(st.st_mode))) {
        close(raw);
        return false;
    }
    if (ev->file_count >= ev->file_cap) {
        ev->file_cap = ev->file_cap ? ev->file_cap * 2u : 16u;
        ev->files = xrealloc(ev->files, (size_t)ev->file_cap * sizeof(int));
    }
    uint32_t idx = ev->file_count++;
    ev->files[idx] = raw;
    *out_fd = (uint64_t)idx + EVAL_FIRST_FILE_FD;
    return true;
}

static bool ev_read_into_buffer(Eval *ev, uint32_t fi, uint64_t fd, Place ptr) {
    uint64_t p_sid, base;
    ev_read_ptr(ev->frames[fi].data + ptr.offset, &p_sid, &base);
    uint64_t heap_id, len, cap;
    ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &cap);
    int raw = ev_get_file(ev, fd);
    if (raw < 0) return false;
    size_t need = (size_t)(cap - len);
    if (need == 0) return true;
    uint8_t *dst = ev_heap_ptr(ev, heap_id) + (size_t)len;
    size_t got = 0;
    while (got < need) {
        ssize_t n = read(raw, dst + got, need - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        got += (size_t)n;
    }
    uint8_t hdr[24];
    ev_write_slice(hdr, heap_id, cap, cap);
    ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
    return true;
}

static void ev_fill_buffer(Eval *ev, uint32_t fi, Place ptr, const uint8_t *data, size_t dlen) {
    uint64_t p_sid, base;
    ev_read_ptr(ev->frames[fi].data + ptr.offset, &p_sid, &base);
    uint64_t heap_id, len, cap;
    ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &len, &cap);
    size_t room = (size_t)(cap - len);
    size_t n = dlen < room ? dlen : room;
    if (n > 0) memcpy(ev_heap_ptr(ev, heap_id) + (size_t)len, data, n);
    uint8_t hdr[24];
    ev_write_slice(hdr, heap_id, len + (uint64_t)n, cap);
    ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
}

static char **split_argv_nul(const uint8_t *bytes, size_t len, uint32_t *out_count) {
    uint32_t cap = 16, count = 0;
    char **argv = xmalloc((size_t)cap * sizeof(char *));
    size_t i = 0;
    while (i < len) {
        while (i < len && bytes[i] == 0) i++;
        if (i >= len) break;
        size_t start = i;
        while (i < len && bytes[i] != 0) i++;
        size_t plen = i - start;
        char *part = xmalloc(plen + 1);
        memcpy(part, bytes + start, plen);
        part[plen] = '\0';
        if (count + 2 >= cap) {
            cap *= 2u;
            argv = xrealloc(argv, (size_t)cap * sizeof(char *));
        }
        argv[count++] = part;
    }
    argv[count] = NULL;
    *out_count = count;
    return argv;
}

static void free_argv_nul(char **argv, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) free(argv[i]);
    free(argv);
}

EvalStatus ev_exec_sys(Eval *ev, uint32_t fi, SysOp op, bool has_dst, Place dst,
                       const Place *args, uint32_t arg_count, uint32_t payload_offset) {
    (void)arg_count;
    uint8_t *F = ev->frames[fi].data;
    switch (op) {
        case SYS_WRITE: {
            uint64_t fd = ev_read_u64(F + args[0].offset);
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[1].offset, &s_sid, &s_off, &s_len);
            bool ok = ev_write_fd(ev, fd, ev_storage(ev, s_sid, (size_t)s_off), (size_t)s_len);
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_REPLACE_FILE: {
            Buf path;
            buf_init(&path, 128);
            copy_slice_to_buf(ev, fi, args[0], &path);
            uint64_t c_sid, c_off, c_len;
            ev_read_slice(F + args[1].offset, &c_sid, &c_off, &c_len);
            bool ok = (memchr(path.data, 0, path.len - 1) == NULL) &&
                      os_replace_file((const char *)path.data,
                                      ev_storage(ev, c_sid, (size_t)c_off), (size_t)c_len);
            buf_free(&path);
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_TEMP_DIR: {
            Buf path;
            buf_init(&path, 128);
            copy_slice_to_buf(ev, fi, args[0], &path);
            bool ok = (memchr(path.data, 0, path.len - 1) == NULL) &&
                      os_temp_dir((const char *)path.data);
            buf_free(&path);
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_OPEN: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            uint8_t mode = F[args[1].offset];
            uint64_t fd = 0;
            bool ok = ev_open_file(ev, ev_storage(ev, s_sid, (size_t)s_off), (size_t)s_len, mode, &fd);
            store_opt(ev, fi, has_dst, dst, payload_offset, ok, fd, 8);
            return EVAL_OK;
        }
        case SYS_FILE_SIZE: {
            int raw = ev_get_file(ev, ev_read_u64(F + args[0].offset));
            struct stat st;
            bool ok = (raw >= 0 && fstat(raw, &st) == 0);
            store_opt(ev, fi, has_dst, dst, payload_offset, ok, ok ? (uint64_t)st.st_size : 0, 8);
            return EVAL_OK;
        }
        case SYS_READ: {
            uint64_t fd = ev_read_u64(F + args[0].offset);
            bool ok = ev_read_into_buffer(ev, fi, fd, args[1]);
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_CLOSE:
        case SYS_FILE_CLOSE: {
            uint64_t fd = ev_read_u64(F + args[0].offset);
            bool closed = false;
            if (fd >= EVAL_FIRST_FILE_FD) {
                uint64_t idx = fd - EVAL_FIRST_FILE_FD;
                if (idx < ev->file_count && ev->files[idx] >= 0) {
                    close(ev->files[idx]);
                    ev->files[idx] = -1;
                    closed = true;
                }
            }
            if (op == SYS_FILE_CLOSE) store_bool(ev, fi, has_dst, dst, closed);
            return EVAL_OK;
        }
        case SYS_EXIT: {
            ev->exit_code = F[args[0].offset];
            if (ev->out_fp && fflush(ev->out_fp) != 0) {
                diag_set(ev->diag, "OUTPUT", (Span){0, 0}, "failed to flush stdout");
                return EVAL_IO_ERR;
            }
            return EVAL_EXIT;
        }
        case SYS_ARG_COUNT:
            store_u64(ev, fi, has_dst, dst, (uint64_t)ev->argc);
            return EVAL_OK;
        case SYS_ARG_LEN: {
            uint64_t idx = ev_read_u64(F + args[0].offset);
            uint64_t len = (idx < (uint64_t)ev->argc) ? (uint64_t)strlen(ev->argv[idx]) : 0;
            store_u64(ev, fi, has_dst, dst, len);
            return EVAL_OK;
        }
        case SYS_ARG_COPY: {
            uint64_t idx = ev_read_u64(F + args[0].offset);
            const char *s = (idx < (uint64_t)ev->argc) ? ev->argv[idx] : "";
            ev_fill_buffer(ev, fi, args[1], (const uint8_t *)s, strlen(s));
            return EVAL_OK;
        }
        case SYS_CANONICAL_PATH: {
            Buf input;
            buf_init(&input, 128);
            copy_slice_to_buf(ev, fi, args[0], &input);
            char resolved[PATH_MAX];
            bool ok = false;
            if (input.len == 1) { /* empty */
                char exe[PATH_MAX];
                if (os_exe_path(exe, sizeof(exe)) && os_realpath(exe, resolved, sizeof(resolved))) {
                    ok = true;
                }
            } else if (memchr(input.data, 0, input.len - 1) == NULL) {
                ok = os_realpath((const char *)input.data, resolved, sizeof(resolved));
            }
            buf_free(&input);
            uint64_t p_sid, base;
            ev_read_ptr(F + args[1].offset, &p_sid, &base);
            uint64_t heap_id, cur_len, cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &cur_len, &cap);
            if (ok) {
                size_t rlen = strlen(resolved);
                if (rlen <= cap) {
                    if (rlen > 0) memcpy(ev_heap_ptr(ev, heap_id), resolved, rlen);
                    uint8_t hdr[24];
                    ev_write_slice(hdr, heap_id, (uint64_t)rlen, cap);
                    ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
                } else {
                    ok = false;
                }
            }
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_GETPID:
            store_u64(ev, fi, has_dst, dst, (uint64_t)getpid());
            return EVAL_OK;
        case SYS_CLOCK_MS:
            store_u64(ev, fi, has_dst, dst, os_elapsed_ms());
            return EVAL_OK;
        case SYS_CLOCK_US:
            store_u64(ev, fi, has_dst, dst, os_elapsed_us());
            return EVAL_OK;
        case SYS_UNIX_TIME:
            store_u64(ev, fi, has_dst, dst, os_unix_time());
            return EVAL_OK;
        case SYS_UNIX_TIME_MS:
            store_u64(ev, fi, has_dst, dst, os_unix_time_ms());
            return EVAL_OK;
        case SYS_RANDOM: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            bool ok = true;
            if (s_len > 0) {
                ok = os_random(ev_storage_mut(ev, s_sid, (size_t)s_off), (size_t)s_len);
            }
            store_bool(ev, fi, has_dst, dst, ok);
            return EVAL_OK;
        }
        case SYS_WIPE: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            if (s_len > 0) memset(ev_storage_mut(ev, s_sid, (size_t)s_off), 0, (size_t)s_len);
            return EVAL_OK;
        }
        case SYS_HOST_TARGET:
            store_u64(ev, fi, has_dst, dst, os_host_target());
            return EVAL_OK;
        case SYS_CPU_FEATURES:
            store_u64(ev, fi, has_dst, dst, os_baseline_cpu_features());
            return EVAL_OK;
        case SYS_CPU_COUNT:
            store_u64(ev, fi, has_dst, dst, os_cpu_count());
            return EVAL_OK;
        case SYS_ENV_GET: {
            Buf name;
            buf_init(&name, 64);
            copy_slice_to_buf(ev, fi, args[0], &name);
            size_t nlen = name.len - 1;
            const char *val = NULL;
            if (nlen > 0 && memchr(name.data, 0, nlen) == NULL && memchr(name.data, '=', nlen) == NULL) {
                val = getenv((const char *)name.data);
            }
            buf_free(&name);
            uint64_t p_sid, base;
            ev_read_ptr(F + args[1].offset, &p_sid, &base);
            uint64_t heap_id, cur_len, cap;
            ev_read_slice(ev_storage(ev, p_sid, (size_t)base), &heap_id, &cur_len, &cap);
            if (!val) {
                store_u64(ev, fi, has_dst, dst, 0);
            } else {
                size_t vlen = strlen(val);
                if (vlen > 0 && vlen <= cap) {
                    memcpy(ev_heap_ptr(ev, heap_id), val, vlen);
                    uint8_t hdr[24];
                    ev_write_slice(hdr, heap_id, (uint64_t)vlen, cap);
                    ev_write_storage(ev, p_sid, (size_t)base, hdr, 24);
                }
                store_u64(ev, fi, has_dst, dst, (uint64_t)vlen + 1u);
            }
            return EVAL_OK;
        }
        case SYS_SPAWN: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            if (ev->out_fp) fflush(ev->out_fp);
            uint32_t cnt = 0;
            char **argv = split_argv_nul(ev_storage(ev, s_sid, (size_t)s_off), (size_t)s_len, &cnt);
            int code = -1;
            if (cnt > 0) {
                int pid = os_spawn_start(argv);
                if (pid > 0) code = os_wait(pid);
            }
            free_argv_nul(argv, cnt);
            store_opt(ev, fi, has_dst, dst, payload_offset, code >= 0, (uint64_t)(uint8_t)code, 1);
            return EVAL_OK;
        }
        case SYS_SPAWN_START: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            if (ev->out_fp) fflush(ev->out_fp);
            uint32_t cnt = 0;
            char **argv = split_argv_nul(ev_storage(ev, s_sid, (size_t)s_off), (size_t)s_len, &cnt);
            int pid = (cnt > 0) ? os_spawn_start(argv) : -1;
            free_argv_nul(argv, cnt);
            if (pid > 0) {
                if (ev->child_count >= ev->child_cap) {
                    ev->child_cap = ev->child_cap ? ev->child_cap * 2u : 16u;
                    ev->children = xrealloc(ev->children, (size_t)ev->child_cap * sizeof(int));
                }
                uint32_t idx = ev->child_count++;
                ev->children[idx] = pid;
                store_opt(ev, fi, has_dst, dst, payload_offset, true, (uint64_t)idx, 8);
            } else {
                store_opt(ev, fi, has_dst, dst, payload_offset, false, 0, 8);
            }
            return EVAL_OK;
        }
        case SYS_WAIT: {
            uint64_t idx = ev_read_u64(F + args[0].offset);
            int code = -1;
            if (idx < ev->child_count && ev->children[idx] > 0) {
                int pid = ev->children[idx];
                ev->children[idx] = -1;
                code = os_wait(pid);
            }
            store_opt(ev, fi, has_dst, dst, payload_offset, code >= 0, (uint64_t)(uint8_t)code, 1);
            return EVAL_OK;
        }
        case SYS_EXEC: {
            uint64_t s_sid, s_off, s_len;
            ev_read_slice(F + args[0].offset, &s_sid, &s_off, &s_len);
            if (ev->out_fp && fflush(ev->out_fp) != 0) {
                diag_set(ev->diag, "OUTPUT", (Span){0, 0}, "failed to flush stdout");
                return EVAL_IO_ERR;
            }
            uint32_t cnt = 0;
            char **argv = split_argv_nul(ev_storage(ev, s_sid, (size_t)s_off), (size_t)s_len, &cnt);
            if (cnt > 0) os_exec(argv);
            free_argv_nul(argv, cnt);
            return EVAL_OK;
        }
        case SYS_SIGINT_TRAP:
            os_sigint_trap();
            return EVAL_OK;
        case SYS_SIGINT_RECEIVED:
            store_bool(ev, fi, has_dst, dst, os_sigint_received());
            return EVAL_OK;
        case SYS_SIGINT_RESET:
            os_sigint_reset();
            return EVAL_OK;
    }
    return EVAL_OK;
}
