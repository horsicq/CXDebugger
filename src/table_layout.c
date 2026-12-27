/* SPDX-License-Identifier: MIT */
#include "table_layout.h"

static gchar *layout_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", "columns.ini", NULL);
}

static gboolean load_layout(GKeyFile *file, const char *path)
{
    GError *error = NULL;
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_KEEP_COMMENTS, &error)) return TRUE;
    gboolean missing = g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
    g_clear_error(&error);
    return missing;
}

/* GTK changes fixed-width when a separator is dragged. Allocated widths
 * also change as rows arrive or the window expands, so never save those. */
static void save_layout(GtkTreeView *tree, const char *group)
{
    GKeyFile *file = NULL;
    gchar *path = NULL;
    for (guint i = 0; i < gtk_tree_view_get_n_columns(tree); ++i) {
        GtkTreeViewColumn *col = gtk_tree_view_get_column(tree, i);
        gint width = gtk_tree_view_column_get_fixed_width(col);
        if (width == GPOINTER_TO_INT(g_object_get_data(G_OBJECT(col), "cx-initial-width"))) continue;
        if (!file) {
            path = layout_path();
            file = g_key_file_new();
            if (!load_layout(file, path)) goto done;
        }
        char key[24];
        g_snprintf(key, sizeof(key), "column%u", i);
        if (width > 0) g_key_file_set_integer(file, group, key, CLAMP(width, 24, 8192));
        else g_key_file_remove_key(file, group, key, NULL);
        g_object_set_data(G_OBJECT(col), "cx-initial-width", GINT_TO_POINTER(width));
    }
    if (file) {
        gchar *dir = g_path_get_dirname(path);
        if (!g_mkdir_with_parents(dir, 0700)) g_key_file_save_to_file(file, path, NULL);
        g_free(dir);
    }
done:
    if (file) g_key_file_unref(file);
    g_free(path);
}

static gboolean reset_columns(GtkAccelGroup *keys, GObject *owner, guint key, GdkModifierType state, GtkTreeView *tree)
{
    (void)keys;
    (void)owner;
    (void)key;
    (void)state;
    for (guint i = 0; i < gtk_tree_view_get_n_columns(tree); ++i)
        gtk_tree_view_column_set_fixed_width(gtk_tree_view_get_column(tree, i), -1);
    gtk_tree_view_columns_autosize(tree);
    return TRUE;
}

/* Let a manually narrowed Name column yield space to the final column. */
static void expand_if_auto(GtkTreeViewColumn *col, GParamSpec *spec, gpointer data)
{
    (void)spec;
    (void)data;
    gtk_tree_view_column_set_expand(col, gtk_tree_view_column_get_fixed_width(col) < 0);
}

void cx_table_layout(GtkTreeView *tree, const char *group)
{
    gchar *path = layout_path();
    GKeyFile *file = g_key_file_new();
    load_layout(file, path);
    for (guint i = 0; i < gtk_tree_view_get_n_columns(tree); ++i) {
        GtkTreeViewColumn *col = gtk_tree_view_get_column(tree, i);
        char key[24];
        g_snprintf(key, sizeof(key), "column%u", i);
        gint width = g_key_file_get_integer(file, group, key, NULL);
        if (gtk_tree_view_column_get_expand(col))
            g_signal_connect(col, "notify::fixed-width", G_CALLBACK(expand_if_auto), NULL);
        if (width >= 24 && width <= 8192) gtk_tree_view_column_set_fixed_width(col, width);
        g_object_set_data(G_OBJECT(col), "cx-initial-width", GINT_TO_POINTER(gtk_tree_view_column_get_fixed_width(col)));
    }
    g_key_file_unref(file);
    g_free(path);
    g_signal_connect(tree, "unmap", G_CALLBACK(save_layout), (gpointer)group);
    GtkAccelGroup *keys = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(tree))), keys);
    gtk_accel_group_connect(keys, GDK_KEY_0, GDK_CONTROL_MASK, GTK_ACCEL_VISIBLE,
                            g_cclosure_new_object(G_CALLBACK(reset_columns), G_OBJECT(tree)));
    g_object_unref(keys);
}
