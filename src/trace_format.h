/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_TRACE_FORMAT_H
#define CXDEBUGGER_TRACE_FORMAT_H

#include <xxwidgets/xxwidgets_debugger_session.h>

#define CXDEBUGGER_TRACE_LINE_CAPACITY 8192u

/* Options only. Allows example values for typed slots before a CIL method is loaded. */
xxwidgets_status cxdebugger_trace_preview(const char *format, const xxwidgets_debugger_target *example, char *output, size_t capacity);

/* Expand a single record without a trailing newline. The template is a
 * nonempty string of at most 1023 bytes, with no CR or LF. Tokens are ASCII
 * case-insensitive; %% emits a literal percent. Literal UTF-8 is preserved.
 * %INDEX% prints the caller's one-based instruction index in decimal.
 * %PC% is the linear target address, with at least eight hexadecimal digits
 * for 16/32-bit targets and sixteen for 64-bit targets. Register tokens use
 * uppercase, fixed-width hexadecimal without a prefix.
 *
 * x86 IP/EIP/RIP, AX/EAX/RAX, etc. allow narrower aliases in wider modes;
 * %SP% is always the 16-bit x86 register (use ESP/RSP for wider values).
 * ARM SP and other names match the register pane. Optional registers must
 * be present in the snapshot. No backend or widget access is performed.
 *
 * Unknown/unavailable tokens, malformed templates, and insufficient output
 * space fail with an empty output and an optional diagnostic. Input/output
 * buffers must not overlap. error may be NULL; capacity includes the NUL. */
xxwidgets_status cxdebugger_trace_format(const char *format, const xxwidgets_debugger_target *target, uint64_t index, char *output, size_t capacity, char *error,
                                         size_t error_capacity);

#endif
