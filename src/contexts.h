/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CONTEXTS_H
#define CXDEBUGGER_CONTEXTS_H
#include "symbols.h"
#include <xxdebug/xxdebug.h>

#define CX_CONTEXT_LIMIT 128
typedef struct {
    uint64_t tid, pc, sp;
    int readable;
    char name[64], location[CX_PREVIEW_SIZE];
    cx_location_detail detail;
} cx_thread_record;

typedef struct {
    uint64_t pc, sp;
    char location[CX_PREVIEW_SIZE];
    cx_location_detail detail;
} cx_frame_record;

typedef struct {
    uint64_t native_pid, event_tid;
    int cfi, managed; /* Suspended bytecode PCs are not native return addresses. */
    size_t thread_count, total_threads, depth;
    cx_source_paths paths;
    cx_thread_record threads[CX_CONTEXT_LIMIT];
    cx_frame_record frames[CX_CONTEXT_LIMIT];
    const char *reason; /* static string */
} cx_contexts;

static inline const char *cx_context_source(const cx_contexts *c, const cx_location_detail *d)
{
    if (!d->source_line || !d->source_ref || d->source_ref > c->paths.used) return NULL;
    return c->paths.data + (d->source_ref - 1);
}

/* A filter can hide the event thread. Only offer a return to a readable
 * thread captured in this snapshot, independently of the visible rows. */
static inline uint64_t cx_event_thread_target(const cx_contexts *c, uint64_t selected)
{
    if (!c->event_tid || c->event_tid == selected) return 0;
    for (size_t i = 0; i < c->thread_count; ++i)
        if (c->threads[i].tid == c->event_tid && c->threads[i].readable) return c->event_tid;
    return 0;
}

/* Follow the captured order, skipping exiting or otherwise unreadable rows.
 * A truncated snapshot may omit the selected TID. In that case there is
 * no reliable position from which to cycle. */
static inline const cx_thread_record *cx_adjacent_thread(const cx_contexts *c, uint64_t selected, int backwards)
{
    size_t i = 0, n = c->thread_count;
    while (i < n && c->threads[i].tid != selected) ++i;
    if (i == n) return NULL;
    for (size_t step = 1; step < n; ++step) {
        i = backwards ? (i ? i - 1 : n - 1) : (i + 1) % n;
        const cx_thread_record *t = &c->threads[i];
        if (t->readable && t->tid && t->tid != selected) return t;
    }
    return NULL;
}

void cx_capture_contexts(cx_contexts *out, xxdebug *debugger, const xxwidgets_debugger_session *session,
                         const cxdebugger_snapshot *s, cx_symbols *symbols, int emulate, uint64_t stop_tid, int thread_exiting);
#endif
