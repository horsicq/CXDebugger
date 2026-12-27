/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CONSOLE_FORMATS_H
#define CXDEBUGGER_CONSOLE_FORMATS_H
#include <stddef.h>

/* Keep this order in sync with the XXNUM_* display formats. */
static const char *const cx_number_formats[] = {"hex", "signed", "unsigned", "binary", "hex8", "hex16", "hex32", "hex64", "float32", "float64", NULL};
#endif
