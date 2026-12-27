/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_TRACE_WRITER_H
#define CXDEBUGGER_TRACE_WRITER_H

#include "trace_format.h"
#include <xxwidgets/debugger/xxwidgets_debugger_trace_dialog.h>
#include <xxfclib/io/xx_io.h>

void cxdebugger_trace_defaults(xxwidgets_debugger_trace_settings *settings);

typedef struct cxdebugger_trace_writer {
    xxwidgets_debugger_trace_settings settings;
    xx_io_device *file;
    char line[CXDEBUGGER_TRACE_LINE_CAPACITY];
    uint64_t count;
    int opened, prepared;
} cxdebugger_trace_writer;

/* Initialize once before use; close before reinitializing. All calls belong
 * to the session's owning thread. This helper reads registers and writes
 * records, but never executes, resumes, interrupts, or polls a target. */
void cxdebugger_trace_writer_init(cxdebugger_trace_writer *writer);

/* Require a stopped target. Validate settings/template before exclusive file
 * creation, reset count, and prepare the first record. Existing files are
 * preserved. No-file tracing neither opens a file nor reads CPU registers or
 * validates register tokens. The caller owns settings after this copy. */
xxwidgets_status cxdebugger_trace_writer_open(cxdebugger_trace_writer *writer, const xxwidgets_debugger_trace_settings *settings,
                                              const xxwidgets_debugger_session *session, uint64_t tid, char *error, size_t error_capacity);

/* Capture a record before starting an instruction. Keep this prepared record
 * across informational/deferred events until that instruction completes.
 * Preparing again replaces the pending record without changing count. */
xxwidgets_status cxdebugger_trace_writer_prepare(cxdebugger_trace_writer *writer, const xxwidgets_debugger_session *session, uint64_t tid, char *error,
                                                 size_t error_capacity);

/* Call exactly once after a completed instruction. Count advances even when
 * a file write fails, because the target instruction has already executed;
 * its file record can be incomplete. A second commit without prepare fails. */
xxwidgets_status cxdebugger_trace_writer_commit(cxdebugger_trace_writer *writer, char *error, size_t error_capacity);

/* Close/flush and discard any uncommitted record, retaining count/settings.
 * Idempotent; close after any error and on cancellation/target shutdown. */
xxwidgets_status cxdebugger_trace_writer_close(cxdebugger_trace_writer *writer, char *error, size_t error_capacity);

/* Registered execution breakpoints stop before their instruction; literal
 * INT3, data watchpoints, single steps, and exit complete one instruction.
 * The caller must also have a pending step before committing a record. */
int cxdebugger_trace_event_completed(const xxwidgets_debugger_session_event *event);

#endif
