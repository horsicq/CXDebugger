/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_WATCH_ACCESS_H
#define CXDEBUGGER_WATCH_ACCESS_H

#include <xxdebug/xxdebug.h>

/* The configured filter can differ from the actual instruction. A native
 * hardware slot need not reveal which access caused the trap. */
static inline const char *cx_watch_access(const xxdebug_event *event)
{
    if (event->kind != XXDEBUG_EVENT_WATCHPOINT || event->u.breakpoint.type < XXDEBUG_BP_MEMORY_READ ||
        event->u.breakpoint.type > XXDEBUG_BP_MEMORY_ACCESS || !event->u.breakpoint.data_size) return NULL;
    if (event->u.breakpoint.is_read) return event->u.breakpoint.is_write ? "rw" : "read";
    return event->u.breakpoint.is_write ? "write" : NULL;
}

#endif
