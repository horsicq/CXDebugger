/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "symbol_options.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <string.h>

#define TR(s) xxwidgets_app_gettext(p->app, (s))
static const struct { const char *key, *title; size_t offset; } controls[] = {
    {"AutoLoad", "Automatically load symbols for native ELF programs", offsetof(cx_symbol_options, automatic)},
    {"ELF", "Read ELF symbol tables (.symtab and .dynsym)", offsetof(cx_symbol_options, elf)},
    {"DWARF", "Read DWARF debug information", offsetof(cx_symbol_options, dwarf)},
    {"Lines", "Show source file and line in Disasm", offsetof(cx_symbol_options, lines)},
    {"Offsets", "Show offsets from symbol addresses", offsetof(cx_symbol_options, offsets)},
    {"Demangle", "Demangle C++ names", offsetof(cx_symbol_options, demangle)}
};

struct SymbolPage {
    xxwidgets_app *app;
    GtkStack *stack;
    GtkWidget *page, *checks[G_N_ELEMENTS(controls)], *paths, *error, *manual;
};

static int *option(cx_symbol_options *o, size_t i)
{
    return (int *)((char *)o + controls[i].offset);
}

static gboolean valid_paths(const char *paths)
{
    if (strlen(paths) >= sizeof(((cx_symbol_options *)0)->paths)) return FALSE;
    unsigned count = 0;
    for (const char *s = paths; s && *s; s = strchr(s, '\n')) {
        if (*s == '\n') ++s;
        if (*s && *s != '\n' && (*s != '/' || ++count > CX_SYMBOL_DIRS)) return FALSE;
    }
    return TRUE;
}

void cx_symbol_options_load(GKeyFile *file, cx_symbol_options *o)
{
    for (size_t i = 0; i < G_N_ELEMENTS(controls); ++i) {
        GError *error = NULL;
        gboolean value = g_key_file_get_boolean(file, "Symbols", controls[i].key, &error);
        *option(o, i) = error ? TRUE : value;
        g_clear_error(&error);
    }
    char *paths = g_key_file_get_string(file, "Symbols", "SearchPaths", NULL);
    if (paths && valid_paths(paths)) strcpy(o->paths, paths);
    g_free(paths);
}

void cx_symbol_options_save(GKeyFile *file, cx_symbol_options *o)
{
    for (size_t i = 0; i < G_N_ELEMENTS(controls); ++i)
        g_key_file_set_boolean(file, "Symbols", controls[i].key, *option(o, i));
    g_key_file_set_string(file, "Symbols", "SearchPaths", o->paths);
}

static GtkTextBuffer *buffer(SymbolPage *p)
{
    return gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->paths));
}

static char *directories(SymbolPage *p)
{
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer(p), &start, &end);
    return gtk_text_buffer_get_text(buffer(p), &start, &end, FALSE);
}

static void selected(GtkDialog *dialog, gint response, gpointer data)
{
    SymbolPage *p = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        char *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (dir && !strchr(dir, '\n') && g_utf8_validate(dir, -1, NULL)) {
            char *old = directories(p);
            char **list = g_strsplit(old, "\n", -1);
            if (!g_strv_contains((const gchar *const *)list, dir)) {
                char *next = g_strconcat(old, *old && !g_str_has_suffix(old, "\n") ? "\n" : "", dir, NULL);
                gtk_text_buffer_set_text(buffer(p), next, -1);
                g_free(next);
            }
            g_strfreev(list);
            g_free(old);
        }
        g_free(dir);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void add_folder(SymbolPage *p)
{
    GtkWidget *dialog = gtk_file_chooser_dialog_new(TR("Debug information folder"), GTK_WINDOW(gtk_widget_get_toplevel(p->page)),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Select"), GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(selected), p);
    gtk_widget_show(dialog);
}

static void clear_paths(SymbolPage *p)
{
    gtk_text_buffer_set_text(buffer(p), "", 0);
}

static void sensitivity(SymbolPage *p)
{
    gtk_widget_set_sensitive(p->checks[3], gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->checks[2])));
}

void cx_symbols_page_reset(SymbolPage *p)
{
    for (size_t i = 0; i < G_N_ELEMENTS(controls); ++i) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->checks[i]), TRUE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->manual), FALSE);
    gtk_label_set_text(GTK_LABEL(p->error), "");
    clear_paths(p);
}

gboolean cx_symbols_page_read(SymbolPage *p, cx_symbol_options *o)
{
    for (size_t i = 0; i < G_N_ELEMENTS(controls); ++i)
        *option(o, i) = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->checks[i]));
    char *paths = directories(p);
    gboolean ok = valid_paths(paths);
    if (ok) strcpy(o->paths, paths);
    g_free(paths);
    if (!ok) {
        gtk_stack_set_visible_child(p->stack, p->page);
        gtk_widget_grab_focus(p->paths);
        gtk_label_set_text(GTK_LABEL(p->error), TR("Use up to 64 absolute paths, one per line (8191 bytes total)."));
    } else gtk_label_set_text(GTK_LABEL(p->error), "");
    return ok;
}

gboolean cx_symbols_page_take_reload(SymbolPage *p)
{
    gboolean reload = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->manual));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->manual), FALSE);
    return reload;
}

static GtkWidget *label(SymbolPage *p, const char *text, const char *style)
{
    GtkWidget *w = gtk_label_new(text);
    gtk_widget_set_halign(w, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    gtk_box_pack_start(GTK_BOX(p->page), w, FALSE, FALSE, 0);
    return w;
}

SymbolPage *cx_symbols_page(xxwidgets_app *app, GtkStack *stack, cx_symbol_options *o, gboolean stopped, GtkWidget *status)
{
    SymbolPage *p = g_new0(SymbolPage, 1);
    p->app = app;
    p->stack = stack;
    p->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 7);
    g_object_set_data_full(G_OBJECT(stack), "cx-symbols", p, g_free);
    gtk_stack_add_titled(stack, p->page, "Symbols", TR("Symbols"));
    gtk_container_set_border_width(GTK_CONTAINER(p->page), 16);
    for (size_t i = 0; i < G_N_ELEMENTS(controls); ++i) {
        GtkWidget *w = p->checks[i] = gtk_check_button_new_with_label(controls[i].title);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), *option(o, i));
        gtk_box_pack_start(GTK_BOX(p->page), w, FALSE, FALSE, 0);
    }
    g_signal_connect_swapped(p->checks[2], "toggled", G_CALLBACK(sensitivity), p);
    sensitivity(p);
    GtkWidget *title = label(p, "Debug information search paths", "heading");
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
    gtk_label_set_attributes(GTK_LABEL(title), attrs);
    pango_attr_list_unref(attrs);
    label(p, "One folder per line. Files named by .gnu_debuglink are also searched beside the ELF and in .debug.", "dim-label");
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_widget_set_size_request(scroll, -1, 84);
    p->paths = gtk_text_view_new();
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(p->paths), FALSE);
    gtk_text_buffer_set_text(buffer(p), o->paths, -1);
    gtk_container_add(GTK_CONTAINER(scroll), p->paths);
    gtk_box_pack_start(GTK_BOX(p->page), scroll, TRUE, TRUE, 0);
    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(p->page), buttons, FALSE, FALSE, 0);
    GtkWidget *add = gtk_button_new_with_label("Add folder...");
    GtkWidget *clear = gtk_button_new_with_label("Clear paths");
    GtkWidget *reset = gtk_button_new_with_label("Reset symbols");
    gtk_box_pack_start(GTK_BOX(buttons), add, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(buttons), clear, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(buttons), reset, FALSE, FALSE, 0);
    g_signal_connect_swapped(add, "clicked", G_CALLBACK(add_folder), p);
    g_signal_connect_swapped(clear, "clicked", G_CALLBACK(clear_paths), p);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_symbols_page_reset), p);
    p->manual = gtk_check_button_new_with_label("Reload symbols for the stopped program on Apply or OK");
    gtk_widget_set_sensitive(p->manual, stopped);
    gtk_box_pack_start(GTK_BOX(p->page), p->manual, FALSE, FALSE, 0);
    p->error = status;
    return p;
}
