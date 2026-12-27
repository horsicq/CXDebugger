/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CONSOLE_TARGET_H
#define CXDEBUGGER_CONSOLE_TARGET_H
#include <xxdebug/xxdebug.h>
#include <xxwidgets/xxwidgets_debugger_session.h>

typedef struct {
    const char *(*resolve)(void *context, uint64_t address, int qualified);
    void *context;
} cx_console_labels;

/* Returns 1 for a recognized command, including an error; 0 if unhandled.
 * Call on the debugger/session owner thread. Discovery accepts NULL target. */
int cxdebugger_console_target_command(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, int argc, char **argv);
int cxdebugger_console_target_command_ex(cx_console_labels *labels, xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, int argc, char **argv);
int cxdebugger_console_address(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, const char *text, uint64_t *address);
void cxdebugger_console_append_symbol(cx_console_labels *labels, xxdebug *debugger, uint64_t address);
void cxdebugger_console_target_help(void);
void cxdebugger_console_register_help(void);
void cxdebugger_console_memory_help(void);
#endif
