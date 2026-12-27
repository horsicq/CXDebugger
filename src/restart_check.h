/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_RESTART_CHECK_H
#define CXDEBUGGER_RESTART_CHECK_H

#ifdef __linux__
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <stdlib.h>

/* execvp searches after chdir. Empty PATH components use the child's
 * current directory. Prefer the actual image if an earlier executable
 * was skipped (e.g. a missing interpreter). For scripts /proc names the
 * interpreter, so retain the first executable candidate as a fallback. */
static inline int cx_find_native_program(const char *name, const char *cwd, uint64_t pid, char *out, size_t capacity)
{
    const char *part = getenv("PATH");
    char defaults[256], candidate[8192];
    struct stat image;
    int match_image = 0, found = 0;
    if (!part) {
        size_t size = confstr(_CS_PATH, defaults, sizeof(defaults));
        if (!size || size > sizeof(defaults)) return 0;
        part = defaults;
    }
    if (pid) {
        char exe[64];
        snprintf(exe, sizeof(exe), "/proc/%llu/exe", (unsigned long long)pid);
        match_image = !stat(exe, &image);
    }
    for (;;) {
        const char *end = strchr(part, ':');
        size_t len = end ? (size_t)(end - part) : strlen(part);
        if (len < sizeof(candidate)) {
            const char *base = *part == '/' ? "" : cwd;
            int n = snprintf(candidate, sizeof(candidate), "%s%s%.*s%s%s", base, *base ? "/" : "",
                             (int)len, part, len ? "/" : "", name);
            struct stat file;
            if (n > 0 && (size_t)n < sizeof(candidate) && (size_t)n < capacity &&
                !stat(candidate, &file) && S_ISREG(file.st_mode) && !faccessat(AT_FDCWD, candidate, X_OK, AT_EACCESS)) {
                int match = !match_image || (file.st_dev == image.st_dev && file.st_ino == image.st_ino);
                if (!found || match) memcpy(out, candidate, (size_t)n + 1);
                if (match) return 1;
                found = 1;
            }
        }
        if (!end) break;
        part = end + 1;
    }
    return found;
}
#endif

/* A best-effort check before ending a stopped session. Only the backend
 * can determine whether a later exec or image load actually succeeds. */
static inline const char *cx_restart_problem(const char *program, const char *cwd, int emulate)
{
#ifdef __linux__
    struct stat info;
    char relative[8192];
    if (!emulate) {
        if (*cwd && (stat(cwd, &info) || !S_ISDIR(info.st_mode) || faccessat(AT_FDCWD, cwd, X_OK, AT_EACCESS)))
            return "Restart cancelled: cannot access cwd.";
        if (!strchr(program, '/'))
            return cx_find_native_program(program, cwd, 0, relative, sizeof(relative)) ? NULL
                : "Restart cancelled: not found in PATH.";
    }
    if (stat(program, &info)) {
        /* The Linux backend resolves paths before chdir, but may fall
         * back to a relative path in the child's working directory. */
        if (emulate || *program == '/' || !*cwd)
            return "Restart cancelled: program unavailable.";
        int n = snprintf(relative, sizeof(relative), "%s/%s", cwd, program);
        if (n < 0 || (size_t)n >= sizeof(relative) || stat(relative, &info))
            return "Restart cancelled: program unavailable.";
        program = relative;
    }
    if (!S_ISREG(info.st_mode)) return "Restart cancelled: not a regular file.";
    if (faccessat(AT_FDCWD, program, emulate ? R_OK : X_OK, AT_EACCESS))
        return emulate ? "Restart cancelled: unreadable file." : "Restart cancelled: not executable.";
#else
    (void)program;
    (void)cwd;
    (void)emulate;
#endif
    return NULL;
}

#endif
