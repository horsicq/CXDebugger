/* SPDX-License-Identifier: MIT */
#ifndef CX_LINUX_MAPS_H
#define CX_LINUX_MAPS_H
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t start, end, offset, device_major, device_minor, inode;
    char perms[5];
    const char *path; /* borrowed until the next read */
} cx_linux_region;

/* Describe the backing reported by procfs, independently of access
 * flags. An unnamed mapping need not be a heap or a thread stack. */
static inline const char *cx_region_kind(const cx_linux_region *row)
{
    const char *p = row->path;
    if (!p || !*p) return "Anonymous";
    if (*p != '[') return "File";
    if (!strcmp(p, "[heap]")) return "Heap";
    if (!strcmp(p, "[stack]") || !strncmp(p, "[stack:", 7)) return "Stack";
    if (!strncmp(p, "[anon:", 6) || !strncmp(p, "[anon_shmem:", 12)) return "Anonymous";
    if (!strcmp(p, "[vdso]")) return "vDSO";
    if (!strcmp(p, "[vvar]") || !strncmp(p, "[vvar_", 6)) return "vvar";
    if (!strcmp(p, "[vsyscall]")) return "vsyscall";
    return "Special";
}

static inline const char *cx_region_sharing(const cx_linux_region *row)
{
    return row->perms[3] == 's' ? "Shared" : row->perms[3] == 'p' ? "Private" : "Unknown";
}

typedef void (*cx_region_fn)(const cx_linux_region *, void *);

static inline int cx_read_maps(uint64_t pid, cx_region_fn visit, void *user)
{
    if (!pid) return 0;
    char file[64], line[8192];
    snprintf(file, sizeof(file), "/proc/%" PRIu64 "/maps", pid);
    FILE *f = fopen(file, "r");
    if (!f) return 0;
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        int n = 0;
        cx_linux_region row = {0};
        if (!strchr(line, '\n') && !feof(f)) {
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {}
            continue; /* A partial path is not a valid mapping identity. */
        }
        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64 " %" SCNx64 ":%" SCNx64 " %" SCNu64 " %n",
                   &row.start, &row.end, row.perms, &row.offset, &row.device_major, &row.device_minor, &row.inode, &n) != 7 ||
            !n || row.end <= row.start || strlen(row.perms) != 4) continue;
        line[strcspn(line, "\n")] = 0;
        row.path = line + n;
        visit(&row, user);
        ++count;
    }
    int ok = !ferror(f);
    fclose(f);
    return ok ? count : 0;
}
#endif
