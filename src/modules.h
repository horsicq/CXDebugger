/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_MODULES_H
#define CXDEBUGGER_MODULES_H
#include "worker.h"
#include "bookmarks.h"
#include <gtk/gtk.h>
#include <xxwidgets/xxwidgets_debugger.h>
void cx_state_show(xxwidgets_app *app, xxwidgets_widget *owner, const xxwidgets_debugger *view, const cxdebugger_worker_update *u, uint64_t session);
typedef void (*cx_module_action)(void *user, cxdebugger_command_kind kind, uint64_t address, uint64_t revision);
void cx_present_menu(GtkTreeView *tree, GtkWidget *menu, GdkEventButton *event);
typedef uint64_t (*cx_bp_submit)(void *user, const cxdebugger_worker_command *command);
gboolean cx_copy_module_offset(cxdebugger_worker *worker, uint64_t address);
void cx_bookmark_view_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_bookmarks *marks, cx_module_action action, void *user);
void cx_bookmark_view_update(GtkWidget *dialog, const cxdebugger_worker_update *u);
void cx_bookmark_capture(GtkWidget *dialog, uint64_t address);
void cx_modules_focus(GtkWidget *dialog, uint64_t address);
void cx_map_focus(GtkWidget *dialog, uint64_t address);
void cx_map_show(GtkWidget **dialog, gboolean properties, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, cx_module_action action, void *user);
void cx_map_update(GtkWidget *dialog, const cxdebugger_worker_update *u);
void cx_source_show(xxwidgets_app *app, GtkWindow *owner, const char *path, guint line);
void cx_context_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, int threads, cx_module_action action, void *user);
void cx_context_update(GtkWidget *dialog, const cxdebugger_worker_update *u);
GPtrArray *cx_log_addresses(const char *text);
void cx_log_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, cx_module_action action, cx_bp_submit submit, void *user);
void cx_log_update(GtkWidget *dialog, const cxdebugger_worker_update *update);
void cx_bp_editor_show(GtkWidget **editor, GtkWidget *parent, xxwidgets_app *app, cxdebugger_worker *worker,
                       const cxdebugger_worker_update *update, const cxdebugger_worker_command *draft, cx_bp_submit submit, void *user);
void cx_bp_editor_update(GtkWidget *editor, const cxdebugger_worker_update *update);
void cx_breakpoints_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action, cx_bp_submit submit, void *user);
void cx_breakpoints_log(GtkWidget *dialog, const char *log);
void cx_breakpoints_update(GtkWidget *dialog, cxdebugger_worker *worker, const cxdebugger_worker_update *update);
void cx_current_symbols_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action,
                             void *user, const cxdebugger_worker_update *update);
void cx_modules_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action, void *user);
void cx_modules_update(GtkWidget *dialog, cxdebugger_worker *worker, const cxdebugger_worker_update *update);
#endif
