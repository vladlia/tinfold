#include "check/check.h"
#include <errno.h>
#include <limits.h>

static int usage(void) {
    fprintf(stderr,
            "usage: tinfold run [--verbose] [--source-root <dir>] <file.tin> [-- args]\n"
            "       tinfold build [--verbose] [--source-root <dir>] [--jobs <n>] [--cc <cc>] -o <output> <file.tin>\n");
    return 2;
}

static void print_diagnostic(const char *file, const uint8_t *source, size_t len, const Diag *d) {
    size_t start = d->span.start < len ? d->span.start : len;
    size_t line = 1;
    size_t last_nl = (size_t)-1;
    for (size_t i = 0; i < start; i++) {
        if (source[i] == '\n') {
            line++;
            last_nl = i;
        }
    }
    size_t col = (last_nl == (size_t)-1) ? (start + 1) : (start - last_nl);
    fprintf(stderr, "error[%s]: %s\n", d->code ? d->code : "ERROR", d->msg);
    fprintf(stderr, " --> %s:%zu:%zu\n", file, line, col);
}

static bool path_starts_with_dir(const char *file, const char *root) {
    size_t rlen = strlen(root);
    if (rlen == 0) return false;
    if (strncmp(file, root, rlen) != 0) return false;
    if (root[rlen - 1] == '/') return true;
    return file[rlen] == '/' || file[rlen] == '\0';
}

#ifndef SEED_TEST_MAIN
int main(int argc, char **argv) {
    /* Copy argv[1..] so we can remove flags matching main.rs exactly */
    int nargs = argc > 1 ? argc - 1 : 0;
    const char **args = nargs > 0 ? xmalloc((size_t)nargs * sizeof(const char *)) : NULL;
    for (int i = 0; i < nargs; i++) args[i] = argv[i + 1];

    const char *supplied_root = NULL;
    const char *output = NULL;
    bool has_build_only_flag = false;
    size_t jobs_plen = strlen(NAME_JOBS_PREFIX);
    size_t cc_plen = strlen(NAME_CC_PREFIX);
    for (;;) {
        if (nargs <= 1) break;
        const char *flag = args[1];
        if (strcmp(flag, NAME_VERBOSE_FLAG) == 0) {
            seed_set_verbose(true);
            memmove(&args[1], &args[2], (size_t)(nargs - 2) * sizeof(const char *));
            nargs--;
        } else if (strcmp(flag, NAME_SOURCE_ROOT_FLAG) == 0 && !supplied_root && nargs > 2) {
            supplied_root = args[2];
            memmove(&args[1], &args[3], (size_t)(nargs - 3) * sizeof(const char *));
            nargs -= 2;
        } else if (strcmp(flag, NAME_OUTPUT_FLAG) == 0 && !output && nargs > 2) {
            output = args[2];
            memmove(&args[1], &args[3], (size_t)(nargs - 3) * sizeof(const char *));
            nargs -= 2;
        } else if (strcmp(flag, NAME_JOBS_FLAG) == 0 && nargs > 2) {
            uint32_t jobs = 0;
            if (!native_parse_jobs(args[2], &jobs)) { free(args); return usage(); }
            native_set_jobs(jobs);
            has_build_only_flag = true;
            memmove(&args[1], &args[3], (size_t)(nargs - 3) * sizeof(const char *));
            nargs -= 2;
        } else if (strncmp(flag, NAME_JOBS_PREFIX, jobs_plen) == 0) {
            uint32_t jobs = 0;
            if (!native_parse_jobs(flag + jobs_plen, &jobs)) { free(args); return usage(); }
            native_set_jobs(jobs);
            has_build_only_flag = true;
            memmove(&args[1], &args[2], (size_t)(nargs - 2) * sizeof(const char *));
            nargs--;
        } else if (strcmp(flag, NAME_CC_FLAG) == 0 && nargs > 2) {
            if (!args[2][0]) { free(args); return usage(); }
            native_set_cc(args[2]);
            has_build_only_flag = true;
            memmove(&args[1], &args[3], (size_t)(nargs - 3) * sizeof(const char *));
            nargs -= 2;
        } else if (strncmp(flag, NAME_CC_PREFIX, cc_plen) == 0) {
            if (!flag[cc_plen]) { free(args); return usage(); }
            native_set_cc(flag + cc_plen);
            has_build_only_flag = true;
            memmove(&args[1], &args[2], (size_t)(nargs - 2) * sizeof(const char *));
            nargs--;
        } else {
            break;
        }
    }

    const char *command = output ? NAME_BUILD_CMD : NAME_RUN_CMD;
    if (nargs < 2 || strcmp(args[0], command) != 0 || (output && nargs > 2) || (has_build_only_flag && !output)) {
        free(args);
        return usage();
    }
    const char *file = args[1];
    int prog_argc = 0;
    const char *const *prog_argv = NULL;
    if (nargs > 2) {
        if (strcmp(args[2], "--") != 0) {
            free(args);
            return usage();
        }
        prog_argc = nargs - 3;
        prog_argv = args + 3;
    }

    Arena file_arena;
    arena_init(&file_arena, 65536);
    Str src_str;
    char io_err[256] = {0};
    if (!os_read_file(&file_arena, file, &src_str, io_err, sizeof(io_err))) {
        fprintf(stderr, "error[READ_SOURCE]: could not read %s: %s\n", file, io_err);
        arena_free(&file_arena);
        free(args);
        return 2;
    }

    char canonical[PATH_MAX];
    bool has_canonical = os_realpath(file, canonical, sizeof(canonical));
    char base_dir_buf[PATH_MAX];
    const char *base_dir = NULL;
    if (has_canonical) {
        const char *slash = strrchr(canonical, '/');
        if (slash) {
            size_t len = (slash == canonical) ? 1u : (size_t)(slash - canonical);
            memcpy(base_dir_buf, canonical, len);
            base_dir_buf[len] = '\0';
            base_dir = base_dir_buf;
        }
    } else {
        const char *slash = strrchr(file, '/');
        if (slash && slash > file) {
            size_t len = (size_t)(slash - file);
            if (len < sizeof(base_dir_buf)) {
                memcpy(base_dir_buf, file, len);
                base_dir_buf[len] = '\0';
                base_dir = base_dir_buf;
            }
        }
    }

    char checked_root[PATH_MAX];
    if (supplied_root) {
        if (!os_realpath(supplied_root, checked_root, sizeof(checked_root)) ||
            !os_is_dir(checked_root) ||
            !has_canonical ||
            !path_starts_with_dir(canonical, checked_root)) {
            arena_free(&file_arena);
            free(args);
            return usage();
        }
        base_dir = checked_root;
    }

    Diag diag;
    memset(&diag, 0, sizeof(diag));

    size_t err_start = 0, err_end = 0;
    if (!os_valid_utf8((const uint8_t *)src_str.ptr, src_str.len, &err_start, &err_end)) {
        diag_set(&diag, "INVALID_UTF8", (Span){(uint32_t)err_start, (uint32_t)err_end},
                 "source file is not valid UTF-8");
        print_diagnostic(file, (const uint8_t *)src_str.ptr, src_str.len, &diag);
        arena_free(&file_arena);
        free(args);
        return 1;
    }

    Program prog;
    memset(&prog, 0, sizeof(prog));
    if (!check_compile(src_str, base_dir, has_canonical ? canonical : NULL, &prog, &diag)) {
        print_diagnostic(file, (const uint8_t *)src_str.ptr, src_str.len, &diag);
        arena_free(&file_arena);
        free(args);
        return 1;
    }

    int exit_code = 0;
    if (output) {
        if (!native_build(&prog, output, &diag)) {
            fprintf(stderr, "error[OUTPUT]: %s\n", diag.msg);
            exit_code = 2;
        }
    } else {
        uint8_t prog_exit = 0;
        EvalStatus st = eval_run_program(&prog, prog_argc, prog_argv, stdout, stderr, &prog_exit, &diag);
        switch (st) {
            case EVAL_OK: exit_code = 0; break;
            case EVAL_EXIT: exit_code = (int)prog_exit; break;
            case EVAL_TRAP:
                print_diagnostic(file, (const uint8_t *)src_str.ptr, src_str.len, &diag);
                exit_code = 3;
                break;
            case EVAL_IO_ERR:
                fprintf(stderr, "error[OUTPUT]: %s\n", diag.msg);
                exit_code = 2;
                break;
        }
    }

    program_free(&prog);
    arena_free(&file_arena);
    free(args);
    return exit_code;
}
#endif
