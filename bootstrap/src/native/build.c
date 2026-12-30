#include "../check/check.h"
#include <errno.h>
#include <limits.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_NATIVE_PARTS 16u

void native_emit_runtime(const Program *prog, Buf *out);
void native_emit_fn_part(const Program *prog, const uint32_t *fn_ids, uint32_t fn_count, Buf *out);

static uint32_t g_native_jobs = 0;
static const char *g_native_cc = NULL;

bool native_parse_jobs(const char *s, uint32_t *out) {
    if (!s || !s[0] || s[0] == '0') return false;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > (uint64_t)UINT32_MAX) return false;
    }
    if (v == 0) return false;
    if (out) *out = v > MAX_NATIVE_PARTS ? MAX_NATIVE_PARTS : (uint32_t)v;
    return true;
}

void native_set_jobs(uint32_t jobs) {
    g_native_jobs = jobs > MAX_NATIVE_PARTS ? MAX_NATIVE_PARTS : jobs;
}

void native_set_cc(const char *cc) {
    g_native_cc = (cc && cc[0]) ? cc : NULL;
}

static const char *resolve_cc(void) {
    if (g_native_cc && g_native_cc[0]) return g_native_cc;
    const char *env = getenv("CC");
    if (env && env[0]) return env;
    return "cc";
}

bool native_resolve_jobs(uint32_t *out, Diag *diag) {
    uint32_t j = g_native_jobs;
    if (j == 0) {
        const char *env = getenv("TINFOLD_JOBS");
        if (env && env[0]) {
            if (!native_parse_jobs(env, &j)) {
                if (diag) {
                    diag_set(diag, "OUTPUT", (Span){0, 0},
                             "invalid TINFOLD_JOBS value '%s'", env);
                }
                return false;
            }
        }
    }
    if (j == 0) {
        uint64_t cpus = os_cpu_count();
        j = cpus < 1 ? 1u : (cpus > MAX_NATIVE_PARTS ? MAX_NATIVE_PARTS : (uint32_t)cpus);
    }
    *out = j > MAX_NATIVE_PARTS ? MAX_NATIVE_PARTS : j;
    return true;
}

static bool write_file_all(const char *path, const uint8_t *data, size_t len, Diag *diag) {
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        diag_set(diag, "OUTPUT", (Span){0, 0}, "could not create %s: %s", path, strerror(errno));
        return false;
    }
    bool ok = (len == 0 || fwrite(data, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        diag_set(diag, "OUTPUT", (Span){0, 0}, "failed writing %s: %s", path, strerror(errno));
    }
    return ok;
}

static char *alloc_path_fmt(const char *base, const char *suffix, uint32_t num, bool has_num) {
    size_t blen = strlen(base);
    size_t slen = strlen(suffix);
    size_t cap = blen + slen + 32u;
    char *buf = xmalloc(cap);
    int n = has_num ? snprintf(buf, cap, "%s/%u%s", base, num, suffix)
                    : snprintf(buf, cap, "%s%s", base, suffix);
    if (n < 0 || (size_t)n >= cap) {
        free(buf);
        return NULL;
    }
    return buf;
}

bool native_build(const Program *prog, const char *output_path, Diag *diag) {
    uint32_t max_jobs = 1;
    if (!native_resolve_jobs(&max_jobs, diag)) return false;

    char work_suffix[48];
    snprintf(work_suffix, sizeof(work_suffix), ".seed-%d-XXXXXX", (int)getpid());
    char *work_dir = alloc_path_fmt(output_path, work_suffix, 0, false);
    if (!work_dir || strlen(work_dir) >= PATH_MAX) {
        free(work_dir);
        diag_set(diag, "OUTPUT", (Span){0, 0}, "output path is too long");
        return false;
    }
    if (!mkdtemp(work_dir)) {
        diag_set(diag, "OUTPUT", (Span){0, 0}, "could not create %s: %s", work_dir, strerror(errno));
        free(work_dir);
        return false;
    }

    /* Count real functions and compute total instruction weight */
    uint32_t real_cnt = 0;
    uint64_t total_insts = 0;
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (!prog->functions[i].is_placeholder) {
            real_cnt++;
            total_insts += prog->functions[i].inst_count;
        }
    }

    /* Small programs (bootstrap evals) compile fastest in 1 part + rt; large ones use up to 16 LPT parts */
    uint32_t fn_parts = 1;
    if (total_insts > 4000u) {
        fn_parts = (uint32_t)(total_insts / 20000u);
        if (fn_parts < 2) fn_parts = 2;
        if (fn_parts > MAX_NATIVE_PARTS) fn_parts = MAX_NATIVE_PARTS;
    }
    if (real_cnt == 0) fn_parts = 0;
    else if (fn_parts > real_cnt) fn_parts = real_cnt;

    /* Contiguous weight-balanced partitioning preserves intra-module caller/callee locality
       so Clang -O1 can inline hot module helpers while keeping per-part RSS low.
       Isolate giant functions (> 4000 MIR instructions) into dedicated units so no single
       cc process combines a giant function with hundreds of others. */
    uint32_t *bins[MAX_NATIVE_PARTS] = {0};
    uint32_t bin_len[MAX_NATIVE_PARTS] = {0};
    uint32_t bin_cap[MAX_NATIVE_PARTS] = {0};
    uint32_t giant_bins = 0;
    uint64_t normal_weight = 0;
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (prog->functions[i].is_placeholder) continue;
        if (prog->functions[i].inst_count > 4000u && giant_bins + 2u < fn_parts) {
            bins[giant_bins] = xmalloc(sizeof(uint32_t));
            bins[giant_bins][0] = i;
            bin_len[giant_bins] = 1;
            bin_cap[giant_bins] = 1;
            giant_bins++;
        } else {
            normal_weight += 1u + (uint64_t)prog->functions[i].inst_count;
        }
    }
    uint32_t normal_parts = fn_parts > giant_bins ? (fn_parts - giant_bins) : 0;
    if (normal_weight == 0) normal_weight = 1;
    uint64_t before = 0;
    for (uint32_t i = 0; i < prog->fn_count; i++) {
        if (prog->functions[i].is_placeholder) continue;
        bool is_giant = false;
        for (uint32_t g = 0; g < giant_bins; g++) {
            if (bins[g][0] == i) { is_giant = true; break; }
        }
        if (is_giant) continue;
        uint32_t p = normal_parts > 0 ? (giant_bins + (uint32_t)((before * normal_parts) / normal_weight)) : 0;
        if (p >= fn_parts) p = fn_parts - 1u;
        if (bin_len[p] >= bin_cap[p]) {
            bin_cap[p] = bin_cap[p] ? bin_cap[p] * 2u : 64u;
            bins[p] = xrealloc(bins[p], (size_t)bin_cap[p] * sizeof(uint32_t));
        }
        bins[p][bin_len[p]++] = i;
        before += 1u + (uint64_t)prog->functions[i].inst_count;
    }

    uint32_t total_units = 1u + fn_parts; /* rt.c + fn_parts */
    char *sources[MAX_NATIVE_PARTS + 1] = {0};
    char *objects[MAX_NATIVE_PARTS + 1] = {0};
    const char *cc = resolve_cc();

    Buf cbuf;
    buf_init(&cbuf, 1u << 18);
    bool ok = true;

    /* Emit rt.c first */
    sources[0] = alloc_path_fmt(work_dir, "/rt.c", 0, false);
    objects[0] = alloc_path_fmt(work_dir, "/rt.o", 0, false);
    if (!sources[0] || !objects[0] || strlen(sources[0]) >= PATH_MAX || strlen(objects[0]) >= PATH_MAX) {
        diag_set(diag, "OUTPUT", (Span){0, 0}, "output path is too long");
        ok = false;
    } else {
        native_emit_runtime(prog, &cbuf);
        if (!write_file_all(sources[0], cbuf.data, cbuf.len, diag)) ok = false;
    }

    for (uint32_t p = 0; p < fn_parts && ok; p++) {
        uint32_t u = p + 1u;
        sources[u] = alloc_path_fmt(work_dir, ".c", p, true);
        objects[u] = alloc_path_fmt(work_dir, ".o", p, true);
        if (!sources[u] || !objects[u] || strlen(sources[u]) >= PATH_MAX || strlen(objects[u]) >= PATH_MAX) {
            diag_set(diag, "OUTPUT", (Span){0, 0}, "output path is too long");
            ok = false;
            break;
        }
        native_emit_fn_part(prog, bins[p], bin_len[p], &cbuf);
        if (!write_file_all(sources[u], cbuf.data, cbuf.len, diag)) ok = false;
    }
    buf_free(&cbuf);
    for (uint32_t p = 0; p < fn_parts; p++) free(bins[p]);

    /* Compile units with bounded parallelism (respects --jobs / TINFOLD_JOBS / host CPU count) */
    uint32_t active = 0;
    uint32_t next_unit = 0;
    while (ok && (next_unit < total_units || active > 0)) {
        while (ok && next_unit < total_units && active < max_jobs) {
            uint32_t u = next_unit++;
            char *argv[] = {
                (char *)cc, "-O1", "-w", "-fno-strict-aliasing", "-c",
                "-o", objects[u], sources[u], NULL
            };
            int pid = os_spawn_start(argv);
            if (pid <= 0) {
                diag_set(diag, "OUTPUT", (Span){0, 0}, "failed to spawn %s", cc);
                ok = false;
                break;
            }
            active++;
        }
        if (active > 0) {
            int status = 0;
            pid_t done;
            do {
                done = waitpid(-1, &status, 0);
            } while (done < 0 && errno == EINTR);
            if (done > 0) {
                active--;
                int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                if (code != 0 && ok) {
                    diag_set(diag, "OUTPUT", (Span){0, 0}, "%s failed with exit code %d", cc, code);
                    ok = false;
                }
            } else {
                break;
            }
        }
    }
    /* Reap any remaining children on error before removing work_dir */
    while (active > 0) {
        int status = 0;
        pid_t done = waitpid(-1, &status, 0);
        if (done > 0) active--;
        else if (done < 0 && errno != EINTR) break;
    }

    if (ok) {
        char *link_argv[MAX_NATIVE_PARTS + 7];
        uint32_t li = 0;
        link_argv[li++] = (char *)cc;
        link_argv[li++] = "-o";
        link_argv[li++] = (char *)output_path;
        for (uint32_t u = 0; u < total_units; u++) {
            link_argv[li++] = objects[u];
        }
        link_argv[li++] = "-lpthread";
        link_argv[li] = NULL;
        int pid = os_spawn_start(link_argv);
        if (pid <= 0) {
            diag_set(diag, "OUTPUT", (Span){0, 0}, "failed to spawn linker");
            ok = false;
        } else {
            int code = os_wait(pid);
            if (code != 0) {
                diag_set(diag, "OUTPUT", (Span){0, 0}, "%s link failed with exit code %d", cc, code);
                ok = false;
            }
        }
    }

    for (uint32_t u = 0; u < total_units; u++) {
        free(sources[u]);
        free(objects[u]);
    }
    os_remove_dir_all(work_dir);
    free(work_dir);
    return ok;
}
