/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_TRACE_OPTIONS_H
#define CXDEBUGGER_TRACE_OPTIONS_H
#include <gtk/gtk.h>
#include <xxwidgets/debugger/xxwidgets_debugger_trace_dialog.h>

typedef struct TracePage TracePage;
void cx_trace_load(GKeyFile *file, xxwidgets_debugger_trace_settings *settings);
void cx_trace_save(GKeyFile *file, const xxwidgets_debugger_trace_settings *settings);
TracePage *cx_trace_page(xxwidgets_app *app, GtkStack *stack, const xxwidgets_debugger_trace_settings *settings, GtkWidget *status);
void cx_trace_page_reset(TracePage *page);
gboolean cx_trace_read(TracePage *page, xxwidgets_debugger_trace_settings *settings);
#endif
