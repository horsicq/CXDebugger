/* SPDX-License-Identifier: MIT */
#include "table_csv.h"
#include <xxwidgets/xxwidgets_translation.h>
#include "file_chooser_close.h"
#include <string.h>

#define TR(s) xxwidgets_app_gettext(app, s)

GtkWidget *cx_csv_button(xxwidgets_app *app, GtkWindow *owner, GCallback clicked, gpointer context)
{
    GtkWidget *button = gtk_button_new_with_label(TR("Export CSV..."));
    gtk_widget_set_tooltip_text(button, TR("Save all matching rows in the current order (Ctrl+S)"));
    gtk_widget_set_sensitive(button, FALSE);
    g_signal_connect_swapped(button, "clicked", clicked, context);
    GtkAccelGroup *keys = gtk_accel_group_new();
    gtk_window_add_accel_group(owner, keys);
    gtk_widget_add_accelerator(button, "clicked", keys, GDK_KEY_s, GDK_CONTROL_MASK, GTK_ACCEL_VISIBLE);
    g_object_unref(keys);
    return button;
}

static void field(GString *csv, const char *value, gboolean protect)
{
    if (!value) value = "";
    g_string_append_c(csv, '"');
    /* Quoting alone does not stop spreadsheets from evaluating a symbol
     * or file name as a formula. Preserve ordinary permissions verbatim. */
    if (protect) {
        const char *start = value;
        while (g_ascii_isspace(*start)) ++start;
        if (*start && strchr("=+-@", *start)) g_string_append_c(csv, '\'');
    }
    for (const char *p = value; *p; ++p) {
        if (*p == '"') g_string_append_c(csv, '"');
        g_string_append_c(csv, *p);
    }
    g_string_append_c(csv, '"');
}

GString *cx_csv_begin(GtkTreeView *tree)
{
    GString *csv = g_string_new(NULL);
    for (guint i = 0; i < gtk_tree_view_get_n_columns(tree); ++i) {
        if (i) g_string_append_c(csv, ',');
        field(csv, gtk_tree_view_column_get_title(gtk_tree_view_get_column(tree, i)), FALSE);
    }
    g_string_append(csv, "\r\n");
    return csv;
}

void cx_csv_append(GString *csv, const char *const *fields, guint count, guint protect_mask)
{
    for (guint i = 0; i < count; ++i) {
        if (i) g_string_append_c(csv, ',');
        field(csv, fields[i], i < sizeof(protect_mask) * 8 && (protect_mask & (1u << i)));
    }
    g_string_append(csv, "\r\n");
}

static void response(GtkDialog *dialog, gint id, xxwidgets_app *app)
{
    if (id == GTK_RESPONSE_ACCEPT) {
        gchar *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        const char *contents = g_object_get_data(G_OBJECT(dialog), "csv");
        GError *error = NULL;
        gboolean saved = path && g_file_set_contents(path, contents, -1, &error);
        g_free(path);
        if (!saved) {
            GtkWidget *message = gtk_message_dialog_new(GTK_WINDOW(dialog), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                                        GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", TR("Could not save CSV"));
            if (error) gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(message), "%s", error->message);
            g_clear_error(&error);
            g_signal_connect_swapped(message, "response", G_CALLBACK(gtk_widget_destroy), message);
            gtk_widget_show(message);
            return;
        }
    }
    cx_close_file_chooser(dialog, app);
}

void cx_csv_save(xxwidgets_app *app, GtkTreeView *tree, const char *filename, GString *csv)
{
    GtkWindow *owner = GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(tree)));
    GtkWidget *dialog = gtk_file_chooser_dialog_new(TR("Export CSV"), owner, GTK_FILE_CHOOSER_ACTION_SAVE,
                                                   TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Save"), GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), filename);
    g_object_set_data_full(G_OBJECT(dialog), "csv", g_string_free(csv, FALSE), g_free);
    g_signal_connect(dialog, "response", G_CALLBACK(response), app);
    gtk_widget_show(dialog);
}

/* The model already applies both the active filter and sort keys. Only
 * the leading string columns correspond to fields shown to the user. */
void cx_csv_export_table(xxwidgets_app *app, GtkTreeView *tree, const char *filename, guint protect_mask)
{
    GtkTreeModel *model = gtk_tree_view_get_model(tree);
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter_first(model, &it)) return;
    guint count = gtk_tree_view_get_n_columns(tree);
    const char **fields = g_new(const char *, count);
    GString *csv = cx_csv_begin(tree);
    do {
        for (guint i = 0; i < count; ++i) gtk_tree_model_get(model, &it, i, &fields[i], -1);
        cx_csv_append(csv, fields, count, protect_mask);
        for (guint i = 0; i < count; ++i) g_free((gpointer)fields[i]);
    } while (gtk_tree_model_iter_next(model, &it));
    g_free(fields);
    cx_csv_save(app, tree, filename, csv);
}
