/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_POSITIVE_COUNT_H
#define CXDEBUGGER_POSITIVE_COUNT_H

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

static inline int cx_positive_count(const char *text, uint64_t *value)
{
    if (!text || !*text) return 0;
    for (const char *p = text; *p; ++p)
        if (*p < '0' || *p > '9') return 0;
    errno = 0;
    unsigned long long parsed = strtoull(text, NULL, 10);
    if (errno || !parsed) return 0;
    *value = (uint64_t)parsed;
    return 1;
}

#endif
