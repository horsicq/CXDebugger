/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_TABLE_CSV_H
#define CXDEBUGGER_TABLE_CSV_H
#include <gtk/gtk.h>
#include <xxwidgets/xxwidgets_debugger.h>

GtkWidget *cx_csv_button(xxwidgets_app *app, GtkWindow *owner, GCallback clicked, gpointer context);
GString *cx_csv_begin(GtkTreeView *tree);
void cx_csv_append(GString *csv, const char *const *fields, guint count, guint protect_mask);
/* Takes ownership of csv. The chooser keeps its own snapshot until closed. */
void cx_csv_save(xxwidgets_app *app, GtkTreeView *tree, const char *filename, GString *csv);
void cx_csv_export_table(xxwidgets_app *app, GtkTreeView *tree, const char *filename, guint protect_mask);
#endif
