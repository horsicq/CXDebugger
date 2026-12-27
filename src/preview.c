/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "preview.h"
#include <string.h>

/* Reject binary data and malformed UTF-8 before it reaches any renderer. */
static size_t printable_utf8(const unsigned char *p, size_t left)
{
    if (*p < 0x80) return *p >= 0x20 && *p != 0x7f;
    if (*p < 0xc2 || *p > 0xf4) return 0;
    size_t n = *p < 0xe0 ? 2 : *p < 0xf0 ? 3 : 4;
    if (left < n) return 0;
    for (size_t i = 1; i < n; ++i)
        if ((p[i] & 0xc0) != 0x80) return 0;
    if ((*p == 0xc2 && p[1] < 0xa0) || (*p == 0xe0 && p[1] < 0xa0) ||
        (*p == 0xed && p[1] >= 0xa0) || (*p == 0xf0 && p[1] < 0x90) ||
        (*p == 0xf4 && p[1] > 0x8f)) return 0;
    /* Do not let embedded line separators or bidi overrides reorder the address. */
    if ((*p == 0xd8 && p[1] == 0x9c) ||
        (*p == 0xe2 && p[1] == 0x80 && (p[2] == 0x8e || p[2] == 0x8f))) return 0;
    if (*p == 0xe2 && ((p[1] == 0x80 && p[2] >= 0xa8 && p[2] <= 0xae) ||
                      (p[1] == 0x81 && p[2] >= 0xa6 && p[2] <= 0xa9))) return 0;
    return n;
}

/* Target names and paths can contain controls or incomplete UTF-8. */
void cxdebugger_clean_label(char *text)
{
    for (size_t left = strlen(text); left;) {
        size_t n = printable_utf8((const unsigned char *)text, left);
        if (!n) {
            *text = '?';
            n = 1;
        }
        text += n;
        left -= n;
    }
}

void cxdebugger_symbol_label(char *out, size_t capacity, const char *name)
{
    if (!capacity) return;
    size_t length = name ? strlen(name) : 0;
    *out = 0;
    if (!length) return;
    if (length < capacity) memcpy(out, name, length + 1);
    else {
        if (capacity < 16) return;
        size_t available = capacity - sizeof("...");
        size_t prefix = available - available / 3;
        size_t suffix = length - available / 3;
        while (prefix && ((unsigned char)name[prefix] & 0xc0) == 0x80) --prefix;
        while (suffix < length && ((unsigned char)name[suffix] & 0xc0) == 0x80) ++suffix;
        memcpy(out, name, prefix);
        memcpy(out + prefix, "...", 3);
        memcpy(out + prefix + 3, name + suffix, length - suffix + 1);
    }
    cxdebugger_clean_label(out);
}

static void format_preview(char *out, const unsigned char *data, size_t size, int wide)
{
    /* Escapes use at most two bytes per source byte. Decoded UTF-16
     * needs at most three bytes per two source bytes, including escapes. */
    char text[CX_PREVIEW_SIZE];
    size_t i = 0, pos = 0, printable = 0;
    int identifier = 1;
    out[0] = 0;
    if (wide) text[pos++] = 'u';
    text[pos++] = '"';
    while (i < size && data[i]) {
        unsigned char c = data[i];
        /* Suppress environment assignments often encountered above argv. */
        if (identifier && i && c == '=') return;
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (i && c >= '0' && c <= '9')))
            identifier = 0;
        if (c == '\n' || c == '\t' || c == '\r' || c == '"' || c == '\\') {
            text[pos++] = '\\';
            text[pos++] = c == '\n' ? 'n' : c == '\t' ? 't' : c == '\r' ? 'r' : c;
            ++i;
            continue;
        }
        size_t n = printable_utf8(data + i, size - i);
        if (!n) {
            if (!wide && size == CX_PREVIEW_BYTES && size - i < 4 && c >= 0xc2 && c <= 0xf4) break;
            return;
        }
        if (c != ' ') ++printable;
        memcpy(text + pos, data + i, n);
        pos += n;
        i += n;
    }
    if (printable < 4) return;
    if (i == size || data[i]) {
        memcpy(text + pos, "...", 3);
        pos += 3;
    }
    text[pos++] = '"';
    text[pos] = 0;
    memcpy(out, text, pos + 1);
}

static unsigned utf16_unit(const unsigned char *p, int big_endian)
{
    return big_endian ? ((unsigned)p[0] << 8) | p[1] : p[0] | ((unsigned)p[1] << 8);
}

/* Avoid interpreting arbitrary binary data as a string. Without a BOM,
 * require a low initial high byte and a majority of low-range characters.
 * A surrogate pair consumes two units and produces four UTF-8 bytes. */
static const char *wide_preview(char *out, const unsigned char *data, size_t size)
{
    if (size < 8) return NULL;
    /* Text byte order can differ from the CPU's. Honor either BOM, then
     * use the first high byte as a hint, preferring LE when ambiguous. */
    int big_endian = (data[0] == 0xfe && data[1] == 0xff) || (data[0] <= 4 && data[1] > 4);
    int bom = utf16_unit(data, big_endian) == 0xfeff;
    if (!bom && data[big_endian ? 0 : 1] > 4) return NULL;
    unsigned char utf8[3 * (CX_PREVIEW_BYTES / 2) + 1];
    size_t pos = 0, letters = 0, count = 0;
    for (size_t i = bom ? 2 : 0; i + 1 < size; i += 2) {
        unsigned c = utf16_unit(data + i, big_endian);
        if (!c) {
            utf8[pos++] = 0;
            break;
        }
        if (c >= 0xd800 && c <= 0xdbff) {
            if (i + 3 >= size) {
                if (size == CX_PREVIEW_BYTES) break;
                return NULL;
            }
            unsigned low = utf16_unit(data + i + 2, big_endian);
            if (low < 0xdc00 || low > 0xdfff) return NULL;
            c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
            i += 2;
        } else if ((c >= 0xdc00 && c <= 0xdfff) || c == 0xfffe || c == 0xffff || c == 0xfeff) return NULL;
        if (c >= 0x21 && c <= 0x4ff) ++letters;
        ++count;
        if (c < 0x80) utf8[pos++] = (unsigned char)c;
        else {
            if (c >= 0x10000) {
                utf8[pos++] = (unsigned char)(0xf0 | (c >> 18));
                utf8[pos++] = (unsigned char)(0x80 | ((c >> 12) & 63));
            } else if (c >= 0x800) utf8[pos++] = (unsigned char)(0xe0 | (c >> 12));
            if (c >= 0x800) utf8[pos++] = (unsigned char)(0x80 | ((c >> 6) & 63));
            else utf8[pos++] = (unsigned char)(0xc0 | (c >> 6));
            utf8[pos++] = (unsigned char)(0x80 | (c & 63));
        }
    }
    if (bom || (letters >= 4 && letters * 2 >= count)) format_preview(out, utf8, pos, 1);
    if (!out[0]) return NULL;
    if (bom) return big_endian ? "UTF-16BE (BOM)" : "UTF-16LE (BOM)";
    return big_endian ? "UTF-16BE?" : "UTF-16LE?";
}

/* Only extend absolute path previews. A short read or missing terminator
 * must never make a path look as if we found its final component. */
int cxdebugger_path_prefix(const unsigned char *data, size_t size)
{
    if (size < CX_PREVIEW_BYTES || memchr(data, 0, CX_PREVIEW_BYTES)) return 0;
    return data[0] == '/' || (data[0] == '\\' && data[1] == '\\') ||
           (((data[0] >= 'A' && data[0] <= 'Z') || (data[0] >= 'a' && data[0] <= 'z')) &&
            data[1] == ':' && (data[2] == '\\' || data[2] == '/'));
}

static int path_preview(char *out, const unsigned char *data, size_t size)
{
    if (size > CX_PATH_PREVIEW_BYTES) size = CX_PATH_PREVIEW_BYTES;
    const unsigned char *end = memchr(data, 0, size);
    if (!end) return 0;
    size_t length = (size_t)(end - data);
    for (size_t i = 0; i < length;) {
        size_t n = printable_utf8(data + i, length - i);
        if (!n) return 0;
        i += n;
    }
    if (length <= CX_PREVIEW_BYTES) {
        format_preview(out, data, length + 1, 0);
        return 1;
    }
    /* Clip before escaping so neither UTF-8 nor escape sequences are split. */
    unsigned char clipped[CX_PREVIEW_BYTES + 1];
    size_t prefix = 20, suffix = length - (CX_PREVIEW_BYTES - prefix - 3);
    while (prefix && (data[prefix] & 0xc0) == 0x80) --prefix;
    while (suffix < length && (data[suffix] & 0xc0) == 0x80) ++suffix;
    memcpy(clipped, data, prefix);
    memcpy(clipped + prefix, "...", 3);
    memcpy(clipped + prefix + 3, data + suffix, length - suffix + 1);
    format_preview(out, clipped, prefix + 3 + length - suffix + 1, 0);
    return 1;
}

const char *cxdebugger_string_preview(char out[CX_PREVIEW_SIZE], const unsigned char *data, size_t size)
{
    if (size > CX_PREVIEW_BYTES && cxdebugger_path_prefix(data, size) && path_preview(out, data, size)) return NULL;
    if (size > CX_PREVIEW_BYTES) size = CX_PREVIEW_BYTES;
    format_preview(out, data, size, 0);
    return out[0] ? NULL : wide_preview(out, data, size);
}
