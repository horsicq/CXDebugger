/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_ADDRESS_FILTER_H
#define CXDEBUGGER_ADDRESS_FILTER_H
#include <glib.h>
#include <string.h>

/* Parse the query once, then match the folded text of each displayed row.
 * @hex is an address within the row's half-open span. In Memory Map a
 * single 0x-prefixed query retains its existing navigation behavior. */
typedef struct {
    gchar **words;
    guint64 address;
    gboolean by_address, invalid;
} cx_address_filter;

static inline void cx_filter_set(cx_address_filter *filter, const char *input, gboolean ranges, gboolean bare_hex)
{
    g_strfreev(filter->words);
    *filter = (cx_address_filter){0};
    gchar *text = g_utf8_casefold(input, -1);
    filter->words = g_strsplit_set(g_strstrip(text), " \t\r\n", -1);
    g_free(text);
    if (!ranges) return;
    for (gchar **p = filter->words; *p; ++p) {
        const char *s = *p;
        if (*s == '@') ++s;
        else if (!bare_hex || p != filter->words || p[1] || !g_str_has_prefix(s, "0x")) continue;
        if (g_str_has_prefix(s, "0x")) s += 2;
        if (filter->by_address || !*s || strlen(s) > 16 || s[strspn(s, "0123456789abcdef")]) {
            filter->invalid = TRUE;
            return;
        }
        filter->address = g_ascii_strtoull(s, NULL, 16);
        filter->by_address = TRUE;
        **p = 0;
    }
}

static inline gboolean cx_filter_span(const cx_address_filter *filter, guint64 base, guint64 size)
{
    return !filter->invalid && (!filter->by_address ||
           (filter->address >= base && filter->address - base < size));
}

static inline gboolean cx_filter_text(const cx_address_filter *filter, const char *folded)
{
    for (gchar **p = filter->words; p && *p; ++p)
        if (**p && !strstr(folded, *p)) return FALSE;
    return TRUE;
}
#endif
