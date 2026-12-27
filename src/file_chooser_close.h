/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_FILE_CHOOSER_CLOSE_H
#define CXDEBUGGER_FILE_CHOOSER_CLOSE_H

#include <gtk/gtk.h>

static gboolean cx_destroy_chooser(gpointer data)
{
    gtk_widget_destroy(GTK_WIDGET(data));
    return G_SOURCE_REMOVE;
}

/* GTK can still have selection callbacks queued on a just-mapped chooser.
 * Stop accepting responses immediately, then release its child views after
 * the pending GTK events have run. */
static void cx_close_file_chooser(GtkDialog *dialog, gpointer user_data)
{
    g_signal_handlers_disconnect_by_data(dialog, user_data);
    gtk_widget_hide(GTK_WIDGET(dialog));
    g_idle_add_full(G_PRIORITY_LOW, cx_destroy_chooser, g_object_ref(dialog), g_object_unref);
}

#endif
