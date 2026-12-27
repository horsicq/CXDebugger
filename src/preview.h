/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_PREVIEW_H
#define CXDEBUGGER_PREVIEW_H
#include <stddef.h>

#define CX_PREVIEW_BYTES 64u
#define CX_PATH_PREVIEW_BYTES 512u
#define CX_PREVIEW_SIZE (2 * CX_PREVIEW_BYTES + 8u)

/* Shorten a symbol in the middle, retaining complete UTF-8 characters. */
void cxdebugger_symbol_label(char *out, size_t capacity, const char *name);
void cxdebugger_clean_label(char *text);
int cxdebugger_path_prefix(const unsigned char *data, size_t size);
/* Returns the UTF-16 byte order label for a wide preview, NULL otherwise.
 * A question mark denotes an inference without a byte order mark. */
const char *cxdebugger_string_preview(char out[CX_PREVIEW_SIZE], const unsigned char *data, size_t size);
#endif
