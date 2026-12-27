/* SPDX-License-Identifier: MIT */
#ifndef CX_LINUX_PROCESS_H
#define CX_LINUX_PROCESS_H
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    uint64_t pid, tid, pc, sp;
    unsigned width;
} cx_process_context;

/* Text is borrowed for this call. Only addresses are navigation targets. */
typedef void (*cx_property_fn)(const char *, const char *, const char *, uint64_t, void *);

static inline void cx_process_number(cx_property_fn visit, void *user, const char *group, const char *key,
                                     uint64_t value, int address)
{
    char text[32];
    snprintf(text, sizeof(text), address ? "0x%" PRIX64 : "%" PRIu64, value);
    visit(group, key, text, address ? value : 0, user);
}

static inline void cx_process_clean(char *s)
{
    for (unsigned char *p = (unsigned char *)s; *p; ++p)
        if (*p < 32 || *p == 127) *p = '?';
}

static inline int cx_read_process(const cx_process_context *ctx, cx_property_fn visit, void *user)
{
    if (!ctx->pid) return 0;
    char path[80], line[8192];
    snprintf(path, sizeof(path), "/proc/%" PRIu64 "/status", ctx->pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    cx_process_number(visit, user, "Process", "PID", ctx->pid, 0);
    cx_process_number(visit, user, "Thread", "TID", ctx->tid, 0);
    cx_process_number(visit, user, "Thread", "PC", ctx->pc, 1);
    cx_process_number(visit, user, "Thread", "SP", ctx->sp, 1);
    while (fgets(line, sizeof(line), f)) {
        static const char *const fields[] = {
            "Name", "State", "PPid", "Threads", "Cpus_allowed_list", "voluntary_ctxt_switches",
            "nonvoluntary_ctxt_switches", "VmSize", "VmPeak", "VmRSS", "VmHWM", "RssAnon",
            "VmData", "VmStk", "VmExe", "VmSwap", NULL
        };
        char *value = strchr(line, ':');
        if (!value) continue;
        *value++ = 0;
        for (unsigned i = 0; fields[i]; ++i) {
            if (strcmp(line, fields[i])) continue;
            value += strspn(value, " \t");
            value[strcspn(value, "\n")] = 0;
            cx_process_clean(value);
            visit(!strncmp(line, "Vm", 2) || !strncmp(line, "Rss", 3) ? "Memory" : "Process", line, value, 0, user);
            break;
        }
    }
    int ok = !ferror(f);
    fclose(f);
    if (!ok) return 0;
    for (int i = 0; i < 2; ++i) {
        const char *key = i ? "cwd" : "exe";
        snprintf(path, sizeof(path), "/proc/%" PRIu64 "/%s", ctx->pid, key);
        ssize_t n = readlink(path, line, sizeof(line));
        if (n <= 0 || (size_t)n == sizeof(line)) continue;
        line[n] = 0;
        cx_process_clean(line);
        visit("Process", key, line, 0, user);
    }
    /* Linux supplies the target ABI's word size, including compat ELF32.
       Only expose documented loader metadata, never arbitrary pointers. */
    unsigned w = ctx->width;
    if (w != 4 && w != 8) return 1;
    snprintf(path, sizeof(path), "/proc/%" PRIu64 "/auxv", ctx->pid);
    f = fopen(path, "rb");
    if (!f) return 1;
    unsigned char pair[16];
    while (fread(pair, w, 2, f) == 2) {
        uint64_t key = 0, value = 0;
        for (unsigned j = 0; j < w; ++j) {
            key |= (uint64_t)pair[j] << (8 * j);
            value |= (uint64_t)pair[j + w] << (8 * j);
        }
        if (!key) break;
        static const struct { unsigned tag; const char *name; int address; } fields[] = {
            {3,"AT_PHDR",1}, {4,"AT_PHENT",0}, {5,"AT_PHNUM",0}, {6,"AT_PAGESZ",0},
            {7,"AT_BASE",1}, {9,"AT_ENTRY",1}, {17,"AT_CLKTCK",0}, {33,"AT_SYSINFO_EHDR",1},
            {51,"AT_MINSIGSTKSZ",0}
        };
        for (size_t i = 0; i < sizeof(fields)/sizeof(fields[0]); ++i)
            if (fields[i].tag == key) cx_process_number(visit, user, "ELF", fields[i].name, value, fields[i].address);
    }
    fclose(f);
    return 1;
}
#endif
