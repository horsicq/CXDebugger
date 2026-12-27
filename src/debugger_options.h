/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_DEBUGGER_OPTIONS_H
#define CXDEBUGGER_DEBUGGER_OPTIONS_H
#include <xxwidgets/debugger/xxwidgets_debugger_project_dialog.h>
#include <gtk/gtk.h>
#include "worker.h"
#include "breakpoint_defaults.h"

typedef enum { CX_DIR_PROGRAM, CX_DIR_INHERIT, CX_DIR_CUSTOM } CxDirectoryMode;
typedef struct {
    xxwidgets_debugger_project_settings project;
    CxDirectoryMode directory;
    unsigned revision;
    BreakpointDefaults bp;
    unsigned bp_revision;
    xxwidgets_debugger_trace_settings trace;
    unsigned trace_revision;
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbol_options symbols;
    int symbol_stopped;
#endif
#ifdef __linux__
    cx_stop_rules rules;
    cxdebugger_worker *worker;
#endif
} DebuggerDefaults;

typedef struct DebuggerPage DebuggerPage;
void cx_debugger_defaults_load(DebuggerDefaults *defaults);
DebuggerPage *cx_debugger_page(xxwidgets_app *app, GtkStack *stack, DebuggerDefaults *defaults, GtkWidget *status);
#ifdef __linux__
void cx_events_reset(DebuggerPage *page);
void cx_signals_reset(DebuggerPage *page);
#endif
#ifdef CXDEBUGGER_SYMBOLS
void cx_symbol_reset(DebuggerPage *page);
#endif
void cx_trace_reset(DebuggerPage *page);
void cx_breakpoints_reset(DebuggerPage *page);
void cx_debugger_reset(DebuggerPage *page);
gboolean cx_debugger_begin(DebuggerPage *page);
gboolean cx_debugger_finish(DebuggerPage *page, gboolean success);
#endif
