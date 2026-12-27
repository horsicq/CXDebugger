/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_SHORTCUTS_H
#define CXDEBUGGER_SHORTCUTS_H
#include "actions.h"
#include <gtk/gtk.h>

typedef struct KeyEditor KeyEditor;
xxwidgets_status cx_keys_dialog(xxwidgets_app *app, xxwidgets_widget *owner);
gboolean cx_keys_load(xxwidgets_widget *owner);
gboolean cx_local_key_matches(xxwidgets_widget *owner, const char *name, const GdkEventKey *event);
void cx_keys_connect(xxwidgets_widget *owner, xxwidgets_debugger *view);
const char *cx_key(xxwidgets_widget *owner, int action);
const char *cx_key_caption(xxwidgets_widget *owner, int action, const char *label, char *out, size_t capacity);
KeyEditor *cx_keys_page(xxwidgets_app *app, xxwidgets_widget *owner, GtkStack *stack, GtkWidget *status);
void cx_keys_reset(KeyEditor *editor);
gboolean cx_keys_begin(KeyEditor *editor);
gboolean cx_keys_finish(KeyEditor *editor, gboolean success);
#endif
