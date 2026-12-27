/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_HEX_FIND_H
#define CXDEBUGGER_HEX_FIND_H
#include <gtk/gtk.h>
#include <xxwidgets/xxwidgets.h>

void cx_hex_find(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_widget *hex, int direction);
void cx_hex_find_update(GtkWidget *dialog, gboolean ready);
#endif
