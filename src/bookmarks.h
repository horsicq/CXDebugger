/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_BOOKMARKS_H
#define CXDEBUGGER_BOOKMARKS_H
#include <stddef.h>
#include <stdint.h>

#define CX_BOOKMARK_LIMIT 256
typedef enum { CX_MARK_UNMAPPED, CX_MARK_READY, CX_MARK_AMBIGUOUS } cx_mark_status;
typedef struct cx_bookmark {
    uint64_t id, device_major, device_minor, inode, offset;
    char *path;
    char perms[5], label[256];
    /* Valid only for CX_MARK_READY in the most recently resolved snapshot. */
    uint64_t address;
    cx_mark_status status;
} cx_bookmark;

typedef struct {
    cx_bookmark *items[CX_BOOKMARK_LIMIT];
    size_t count;
    uint64_t last_id;
} cx_bookmarks;

void cx_marks_clear(cx_bookmarks *marks);
cx_bookmark *cx_mark_find(const cx_bookmarks *marks, uint64_t id);
int cx_mark_remove(cx_bookmarks *marks, uint64_t id);
int cx_mark_available(uint64_t pid, uint64_t address);
int cx_mark_rename(cx_bookmark *mark, const char *label);
/* A duplicate returns the original bookmark without changing its label. */
cx_bookmark *cx_mark_add(cx_bookmarks *marks, uint64_t pid, uint64_t address, const char *label, const char **error);
void cx_marks_resolve(cx_bookmarks *marks, uint64_t pid);
#endif
