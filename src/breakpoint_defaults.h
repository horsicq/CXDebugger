/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_BREAKPOINT_DEFAULTS_H
#define CXDEBUGGER_BREAKPOINT_DEFAULTS_H

#include <stdint.h>

typedef struct {
    int encoding, access, size_index, repeat, memory_access, memory_size;
    uint64_t count;
} BreakpointDefaults;

static inline const char *cx_encoding_name(int index)
{
    static const char *const names[] = {"Default", "INT3 (CC)", "ICEBP (F1)", "INT 3 (CD03)", "UD2 (0F0B)", "HLT (F4)"};
    return names[index];
}

#endif
