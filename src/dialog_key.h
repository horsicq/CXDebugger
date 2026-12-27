/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_DIALOG_KEY_H
#define CXDEBUGGER_DIALOG_KEY_H
#include <xxwidgets/xxwidgets_gtk_shortcut.h>

static inline guint cx_dialog_key(const GdkEventKey *event)
{
    return xxwidgets_gtk_shortcut_key(event);
}

/* Show table-local keys in menus without binding them to the search entry. */
static inline void cx_shortcut_hint(GtkWidget *item, guint key, GdkModifierType modifiers)
{
    GtkWidget *label = gtk_bin_get_child(GTK_BIN(item));
    if (GTK_IS_ACCEL_LABEL(label)) gtk_accel_label_set_accel(GTK_ACCEL_LABEL(label), key, modifiers);
}

static inline gboolean cx_context_menu_key(const GdkEventKey *key)
{
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    return (!mods && key->keyval == GDK_KEY_Menu) || (mods == GDK_SHIFT_MASK && key->keyval == GDK_KEY_F10);
}

static inline gboolean cx_enter_key(const GdkEventKey *key)
{
    return key->keyval == GDK_KEY_Return || key->keyval == GDK_KEY_KP_Enter;
}

/* Move keyboard focus from a filter to its matching results. */
static inline gboolean cx_filter_result_key(const GdkEventKey *key)
{
    return cx_enter_key(key) || xxwidgets_gtk_navigation_key(key->keyval) == GDK_KEY_Down;
}

/* GtkSearchEntry consumes Escape even when empty. Forward it to the
 * containing dialog after the first Escape has cleared the filter. */
static inline gboolean cx_filter_key(const GdkEventKey *key, GtkWidget *search, GtkWidget *after_clear)
{
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    if (mods == GDK_CONTROL_MASK && cx_dialog_key(key) == GDK_KEY_f) {
        gtk_widget_grab_focus(search);
        gtk_editable_select_region(GTK_EDITABLE(search), 0, -1);
        return TRUE;
    }
    if (!mods && key->keyval == GDK_KEY_Escape) {
        if (*gtk_entry_get_text(GTK_ENTRY(search))) {
            gtk_entry_set_text(GTK_ENTRY(search), "");
            gtk_widget_grab_focus(after_clear);
            return TRUE;
        }
        GtkWidget *dialog = gtk_widget_get_toplevel(search);
        if (gtk_widget_has_focus(search) && GTK_IS_DIALOG(dialog)) {
            gtk_dialog_response(GTK_DIALOG(dialog), GTK_RESPONSE_CLOSE);
            return TRUE;
        }
    }
    return FALSE;
}

static inline gboolean cx_filter_list_key(GtkWidget *dialog, GdkEventKey *key, GtkWidget *search)
{
    if (!(key->state & gtk_accelerator_get_default_mod_mask()) &&
        gtk_window_get_focus(GTK_WINDOW(dialog)) == search &&
        xxwidgets_gtk_navigation_key(key->keyval) == GDK_KEY_Down) {
        /* Reuse Enter so pending queries run before focus moves.
         * With no matches, keep the cursor in the search entry. */
        gtk_widget_activate(search);
        return TRUE;
    }
    return cx_filter_key(key, search, search);
}
#endif
