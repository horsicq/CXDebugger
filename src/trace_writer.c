/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "trace_writer.h"
#include <xxdebug/xxdebug.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static xxwidgets_status report(xxwidgets_status status, const char *message, char *error, size_t capacity)
{
    if (error && capacity) snprintf(error, capacity, "%s", message ? message : "");
    return status;
}

static xxwidgets_status session_error(const xxwidgets_debugger_session *session, xxwidgets_status status, char *error, size_t capacity)
{
    const char *message = session && session->ops && session->ops->error_message ? session->ops->error_message(session->context) : NULL;
    return report(status, message && *message ? message : xxwidgets_status_string(status), error, capacity);
}

void cxdebugger_trace_defaults(xxwidgets_debugger_trace_settings *settings)
{
    memset(settings, 0, sizeof(*settings));
    settings->instruction_limit = 1000;
    strcpy(settings->file_path, "trace.txt");
    strcpy(settings->format, "Address: 0x%PC%");
}

void cxdebugger_trace_writer_init(cxdebugger_trace_writer *writer)
{
    if (writer) memset(writer, 0, sizeof(*writer));
}

xxwidgets_status cxdebugger_trace_writer_prepare(cxdebugger_trace_writer *writer, const xxwidgets_debugger_session *session, uint64_t tid, char *error,
                                                 size_t error_capacity)
{
    xxwidgets_debugger_target target;
    xxwidgets_status status;
    report(XXWIDGETS_OK, "", error, error_capacity);
    if (!writer || !writer->opened) return report(XXWIDGETS_INVALID_ARGUMENT, "Open a trace before preparing a record.", error, error_capacity);
    writer->prepared = 0;
    writer->line[0] = 0;
    if (writer->count >= writer->settings.instruction_limit)
        return report(XXWIDGETS_INVALID_ARGUMENT, "The trace instruction limit has been reached.", error, error_capacity);
    if (writer->settings.write_file) {
        status = xxwidgets_debugger_session_get_target(session, tid, &target);
        if (status != XXWIDGETS_OK) return session_error(session, status, error, error_capacity);
        status = cxdebugger_trace_format(writer->settings.format, &target, writer->count + 1, writer->line, sizeof(writer->line), error, error_capacity);
        if (status != XXWIDGETS_OK) return status;
    }
    writer->prepared = 1;
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_trace_writer_open(cxdebugger_trace_writer *writer, const xxwidgets_debugger_trace_settings *settings,
                                              const xxwidgets_debugger_session *session, uint64_t tid, char *error, size_t error_capacity)
{
    xxwidgets_debugger_session_state state;
    xxwidgets_status status;
    report(XXWIDGETS_OK, "", error, error_capacity);
    if (!writer || !settings || !settings->instruction_limit || (settings->write_file != 0 && settings->write_file != 1) ||
        !memchr(settings->file_path, 0, sizeof(settings->file_path)) || !memchr(settings->format, 0, sizeof(settings->format)) ||
        (settings->write_file && (!settings->file_path[0] || !settings->format[0])))
        return report(XXWIDGETS_INVALID_ARGUMENT, "Invalid trace settings.", error, error_capacity);
    if (writer->opened || writer->file) return report(XXWIDGETS_BUSY, "Close the current trace before opening another.", error, error_capacity);
    status = xxwidgets_debugger_session_get_state(session, &state);
    if (status != XXWIDGETS_OK) return session_error(session, status, error, error_capacity);
    if (state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return report(XXWIDGETS_INVALID_ARGUMENT, "Pause the target before tracing.", error, error_capacity);
    writer->settings = *settings;
    writer->count = 0;
    writer->opened = 1;
    status = cxdebugger_trace_writer_prepare(writer, session, tid, error, error_capacity);
    if (status != XXWIDGETS_OK) {
        writer->opened = 0;
        return status;
    }
    if (settings->write_file) {
        writer->file = xx_io_file_open(settings->file_path, "wbx");
        if (!writer->file) {
            writer->opened = writer->prepared = 0;
            return report(XXWIDGETS_PLATFORM_ERROR, "Cannot create trace file. Choose a new file in a writable directory; existing files are preserved.", error,
                          error_capacity);
        }
    }
    return XXWIDGETS_OK;
}

static int write_all(xx_io_device *file, const char *data, size_t size)
{
    while (size) {
        errno = 0;
        ssize_t count = xx_io_write(file, data, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || (size_t)count > size) return 0;
        data += count;
        size -= (size_t)count;
    }
    return 1;
}

xxwidgets_status cxdebugger_trace_writer_commit(cxdebugger_trace_writer *writer, char *error, size_t error_capacity)
{
    report(XXWIDGETS_OK, "", error, error_capacity);
    if (!writer || !writer->opened || !writer->prepared) return report(XXWIDGETS_INVALID_ARGUMENT, "No prepared trace record to commit.", error, error_capacity);
    writer->prepared = 0;
    ++writer->count;
    if (writer->file && (!write_all(writer->file, writer->line, strlen(writer->line)) || !write_all(writer->file, "\n", 1)))
        return report(XXWIDGETS_PLATFORM_ERROR, "Cannot write the trace file; the last record may be incomplete.", error, error_capacity);
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_trace_writer_close(cxdebugger_trace_writer *writer, char *error, size_t error_capacity)
{
    int result = 0;
    report(XXWIDGETS_OK, "", error, error_capacity);
    if (!writer) return report(XXWIDGETS_INVALID_ARGUMENT, "Invalid trace writer.", error, error_capacity);
    writer->opened = writer->prepared = 0;
    /* The file backend returns fclose/CloseHandle failures. fclose also
     * flushes buffered output, so a late flush error reaches the caller. */
    if (writer->file) result = xx_io_close(writer->file);
    writer->file = NULL;
    if (result != 0) return report(XXWIDGETS_PLATFORM_ERROR, "Cannot finish writing the trace file.", error, error_capacity);
    return XXWIDGETS_OK;
}

int cxdebugger_trace_event_completed(const xxwidgets_debugger_session_event *event)
{
    return event && (event->kind == XXWIDGETS_DEBUGGER_EVENT_EXITED || event->backend_kind == XXDEBUG_EVENT_SINGLE_STEP ||
                     event->backend_kind == XXDEBUG_EVENT_WATCHPOINT || (event->backend_kind == XXDEBUG_EVENT_BREAKPOINT && !event->breakpoint_id));
}
