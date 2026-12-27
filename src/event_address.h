/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_EVENT_ADDRESS_H
#define CXDEBUGGER_EVENT_ADDRESS_H

#include <xxdebug/xxdebug.h>

/* Zero is a valid guest PC. Keep address-less lifecycle messages distinct
 * from stops at the beginning of guest memory. */
static inline int cx_event_has_pc(const xxdebug_event *event, int emulate)
{
    if (event->address) return 1;
    if (!emulate) return 0;
    switch (event->kind) {
        case XXDEBUG_EVENT_PROCESS_CREATED:
        case XXDEBUG_EVENT_ENTRY_POINT:
        case XXDEBUG_EVENT_BREAKPOINT:
        case XXDEBUG_EVENT_SINGLE_STEP:
        case XXDEBUG_EVENT_WATCHPOINT:
        case XXDEBUG_EVENT_EXCEPTION:
        case XXDEBUG_EVENT_BREAK_IN: return 1;
        default: return 0;
    }
}

static inline int cx_event_has_entry(const xxdebug_event *event, int emulate)
{
    if (event->u.module.entry) return 1;
    if (!emulate || event->kind != XXDEBUG_EVENT_PROCESS_CREATED) return 0;
    xxdebug_mode mode = event->u.module.mode;
    return mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809 || mode == XXDEBUG_MODE_MOS6502 || mode == XXDEBUG_MODE_SPU;
}

#endif
