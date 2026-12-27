/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_DIALOG_SIZE_H
#define CXDEBUGGER_DIALOG_SIZE_H
#include <gtk/gtk.h>

/* Use logical pixels on the parent's monitor. Reserve space for decorations
 * without restricting later user resizes or GTK's natural height (-1). */
static inline int cx_dialog_default_size(GtkWindow *dialog, int width, int height)
{
    GtkWidget *owner = GTK_WIDGET(gtk_window_get_transient_for(dialog));
    GdkWindow *window = owner ? gtk_widget_get_window(owner) : NULL;
    GdkRectangle work = {0, 0, 1028, 714};
#if GTK_CHECK_VERSION(3, 22, 0)
    GdkDisplay *display = gtk_widget_get_display(GTK_WIDGET(dialog));
    GdkMonitor *monitor = window ? gdk_display_get_monitor_at_window(display, window) : gdk_display_get_primary_monitor(display);
    if (monitor) gdk_monitor_get_workarea(monitor, &work);
#else
    GdkScreen *screen = gtk_widget_get_screen(GTK_WIDGET(dialog));
    int monitor = window ? gdk_screen_get_monitor_at_window(screen, window) : gdk_screen_get_primary_monitor(screen);
    if (monitor >= 0) gdk_screen_get_monitor_workarea(screen, monitor, &work);
#endif
    width = CLAMP(work.width - 48, 1, width);
    if (height > 0) height = CLAMP(work.height - 64, 1, height);
    gtk_window_set_default_size(dialog, width, height);
    return width;
}

/* Place two related groups on separate rows when the current language,
 * theme or font makes their combined minimum width exceed the dialog. */
static inline void cx_dialog_fit_groups(GtkWidget *groups, int width)
{
    int minimum = 0;
    gtk_widget_show_all(groups);
    gtk_widget_get_preferred_width(groups, &minimum, NULL);
    if (minimum + 24 > width) gtk_orientable_set_orientation(GTK_ORIENTABLE(groups), GTK_ORIENTATION_VERTICAL);
}
#endif
