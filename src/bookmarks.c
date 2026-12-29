/* SPDX-License-Identifier: MIT */
#include "bookmarks.h"
#include "linux_maps.h"
#include <stdlib.h>

cx_bookmark *cx_mark_find(const cx_bookmarks *marks, uint64_t id)
{
    for (size_t i = 0; i < marks->count; ++i)
        if (marks->items[i]->id == id) return marks->items[i];
    return NULL;
}

int cx_mark_remove(cx_bookmarks *marks, uint64_t id)
{
    for (size_t i = 0; i < marks->count; ++i) {
        cx_bookmark *m = marks->items[i];
        if (m->id != id) continue;
        free(m->path);
        free(m);
        --marks->count;
        memmove(marks->items + i, marks->items + i + 1, (marks->count - i) * sizeof(m));
        marks->items[marks->count] = NULL;
        return 1;
    }
    return 0;
}

void cx_marks_clear(cx_bookmarks *marks)
{
    while (marks->count) cx_mark_remove(marks, marks->items[marks->count - 1]->id);
}

static int printable(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
        if (*p < 32 || *p == 127) return 0;
    return 1;
}

int cx_mark_rename(cx_bookmark *mark, const char *label)
{
    if (!label || strlen(label) >= sizeof(mark->label) || !printable(label)) return 0;
    memmove(mark->label, label, strlen(label) + 1);
    return 1;
}

static int same_mapping(const cx_bookmark *mark, const cx_linux_region *r)
{
    return mark->inode == r->inode && mark->device_major == r->device_major &&
           mark->device_minor == r->device_minor && !strcmp(mark->perms, r->perms) && !strcmp(mark->path, r->path);
}

/* Resolve all entries with one maps read. Never choose between duplicate
   aliases of the same file byte or carry a virtual address across stops. */
static void resolve_region(const cx_linux_region *r, void *data)
{
    cx_bookmarks *marks = data;
    if (!r->inode || r->perms[0] != 'r') return;
    for (size_t i = 0; i < marks->count; ++i) {
        cx_bookmark *mark = marks->items[i];
        if (mark->offset < r->offset || mark->offset - r->offset >= r->end - r->start || !same_mapping(mark, r)) continue;
        if (mark->status == CX_MARK_UNMAPPED) {
            mark->address = r->start + (mark->offset - r->offset);
            mark->status = CX_MARK_READY;
        } else {
            mark->status = CX_MARK_AMBIGUOUS;
            mark->address = 0;
        }
    }
}

static void invalidate(cx_bookmarks *marks)
{
    for (size_t i = 0; i < marks->count; ++i) {
        marks->items[i]->address = 0;
        marks->items[i]->status = CX_MARK_UNMAPPED;
    }
}

void cx_marks_resolve(cx_bookmarks *marks, uint64_t pid)
{
    invalidate(marks);
    if (marks->count && pid && !cx_read_maps(pid, resolve_region, marks)) invalidate(marks);
}

typedef struct {
    cx_bookmarks *marks;
    uint64_t address;
    cx_bookmark *result;
    const char *error;
} add_request;

static int can_mark(const cx_linux_region *r, uint64_t address)
{
    return address >= r->start && address < r->end && r->inode && r->perms[0] == 'r' &&
           r->path[0] == '/' && printable(r->path) && address - r->start <= UINT64_MAX - r->offset;
}

typedef struct {
    uint64_t address;
    int found;
} mark_check;

static void check_region(const cx_linux_region *r, void *data)
{
    mark_check *check = data;
    if (can_mark(r, check->address)) check->found = 1;
}

int cx_mark_available(uint64_t pid, uint64_t address)
{
    mark_check check = {address, 0};
    return pid && cx_read_maps(pid, check_region, &check) && check.found;
}

static void add_region(const cx_linux_region *r, void *data)
{
    add_request *req = data;
    /* Keep the first match until cx_mark_add commits or frees any new
       allocation, even if the reader delivers the same row again. */
    if (req->result || !can_mark(r, req->address)) return;
    uint64_t offset = r->offset + (req->address - r->start);
    cx_bookmarks *marks = req->marks;
    for (size_t i = 0; i < marks->count; ++i) {
        cx_bookmark *mark = marks->items[i];
        if (mark->offset == offset && same_mapping(mark, r)) {
            req->result = mark;
            return;
        }
    }
    if (marks->count >= CX_BOOKMARK_LIMIT || marks->last_id == UINT64_MAX) {
        req->error = "Bookmark limit reached.";
        return;
    }
    cx_bookmark *mark = calloc(1, sizeof(*mark));
    if (!mark || !(mark->path = strdup(r->path))) {
        free(mark);
        req->error = "Cannot allocate bookmark.";
        return;
    }
    mark->offset = offset;
    mark->inode = r->inode;
    mark->device_major = r->device_major;
    mark->device_minor = r->device_minor;
    memcpy(mark->perms, r->perms, sizeof(mark->perms));
    req->result = mark;
}

cx_bookmark *cx_mark_add(cx_bookmarks *marks, uint64_t pid, uint64_t address, const char *label, const char **error)
{
    add_request req = {marks, address, NULL, "Choose a readable file-backed address."};
    int ok = pid && cx_read_maps(pid, add_region, &req);
    cx_bookmark *mark = req.result;
    if (error) *error = NULL;
    if (ok && mark && mark->id) {
        cx_marks_resolve(marks, pid);
        return mark;
    }
    if (ok && mark && cx_mark_rename(mark, label)) {
        mark->id = ++marks->last_id;
        marks->items[marks->count++] = mark;
        cx_marks_resolve(marks, pid);
        return mark;
    }
    if (mark && !mark->id) {
        free(mark->path);
        free(mark);
        req.error = "Use a single-line label of up to 255 bytes.";
    }
    if (error) *error = ok ? req.error : "Cannot read process mappings.";
    return NULL;
}
