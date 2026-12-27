/* SPDX-License-Identifier: MIT */
#ifndef CX_LOG_LITERAL_H
#define CX_LOG_LITERAL_H
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

static inline int cx_log_identifier(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

/* Only complete hex literals. Decimal PIDs, counters and IDs are not addresses. */
static inline const char *cx_log_next_literal(const char *text, const char **cursor, uint64_t *value)
{
    for (const char *p = *cursor; *p; ++p) {
        if (*p != '0' || (p[1] != 'x' && p[1] != 'X')) continue;
        if (p > text && cx_log_identifier(p[-1])) continue;
        char *end;
        errno = 0;
        unsigned long long parsed = strtoull(p, &end, 16);
        if (!errno && end > p + 2 && !cx_log_identifier(*end)) {
            *cursor = end;
            *value = parsed;
            return p;
        }
        p = end - 1;
    }
    return NULL;
}
#endif
