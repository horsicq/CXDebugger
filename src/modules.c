/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include "table_csv.h"
#include "table_layout.h"
#include "address_filter.h"
#include "follow_key.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

enum { NAME, BASE, SIZE, SYMBOLS, PATH, SIZE_VALUE, PATH_TOOLTIP, MAPPING_ID, FIELDS };
typedef struct {
    xxwidgets_app *app;
    GtkWidget *search, *summary, *copy, *csv;
    GtkTreeView *tree;
    GtkListStore *store;
    cx_module_row *rows;
    size_t count;
    gboolean stopped, running;
    const cxdebugger_snapshot *snapshot;
    uint64_t revision, filter_address, main_mapping_id, hidden_mapping;
    gulong search_changed;
    gboolean by_address, by_offset;
    GtkWidget *menu, *symbols, *browse, *dialog;
    cx_module_action action;
    void *user;
} Modules;
#define TR(s) xxwidgets_app_gettext(m->app, s)

static void dispose(gpointer data)
{
    Modules *m = data;
    if (m->menu) gtk_widget_destroy(m->menu);
    free(m->rows);
    g_free(m);
}

static gchar *selected(Modules *m, int column)
{
    GtkTreeModel *model;
    GtkTreeIter it;
    gchar *value = NULL;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(m->tree), &model, &it))
        gtk_tree_model_get(model, &it, column, &value, -1);
    return value;
}

/* Use the loader's mapped base even when no debug information is available.
 * A relative address is an image offset, not a file offset. */
static gboolean copy_relative(const cx_module_row *module, uint64_t address)
{
    if (!module->path[0] || address < module->base || address - module->base >= module->size) return FALSE;
    char *name = g_filename_display_basename(module->path);
    char *text = g_strdup_printf("%s+0x%" PRIX64, name, address - module->base);
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    g_free(text);
    g_free(name);
    return TRUE;
}

gboolean cx_copy_module_offset(cxdebugger_worker *worker, uint64_t address)
{
    size_t count = 0;
    cx_module_row *rows = cxdebugger_worker_modules(worker, &count);
    gboolean copied = FALSE;
    for (size_t i = 0; i < count && !copied; ++i) copied = copy_relative(&rows[i], address);
    free(rows);
    return copied;
}

/* Modules and Symbols both keep their displayed strings before hidden sort
 * keys. Walk the current model so sorting, filtering and pagination agree. */
static void copy_rows(GtkTreeView *tree, gboolean all)
{
    GtkTreeModel *model = gtk_tree_view_get_model(tree);
    GtkTreeIter it;
    if (all ? !gtk_tree_model_get_iter_first(model, &it)
            : !gtk_tree_selection_get_selected(gtk_tree_view_get_selection(tree), NULL, &it)) return;
    guint columns = gtk_tree_view_get_n_columns(tree);
    GString *text = g_string_new(NULL);
    do {
        if (text->len) g_string_append_c(text, '\n');
        for (guint i = 0; i < columns; ++i) {
            gchar *field = NULL;
            gtk_tree_model_get(model, &it, i, &field, -1);
            if (i) g_string_append_c(text, '\t');
            if (field) g_string_append(text, g_strdelimit(field, "\t\r\n", ' '));
            g_free(field);
        }
    } while (all && gtk_tree_model_iter_next(model, &it));
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
    g_string_free(text, TRUE);
}

enum { COPY_ROW = -FIELDS - 1, COPY_VISIBLE = -FIELDS - 2 };

static void copy_value(Modules *m, int column)
{
    gchar *path = selected(m, column);
    if (path) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), path, -1);
    g_free(path);
}

static void copy_path(Modules *m)
{
    copy_value(m, PATH);
}

static const cx_module_row *current_row(Modules *m)
{
    gchar *text = selected(m, BASE);
    if (!text) return NULL;
    uint64_t base = g_ascii_strtoull(text, NULL, 16);
    g_free(text);
    for (size_t i = 0; i < m->count; ++i)
        if (m->rows[i].base == base) return &m->rows[i];
    return NULL;
}

static void browse(Modules *m)
{
    const cx_module_row *r = current_row(m);
    if (r && m->stopped && (r->loaded || r->can_load))
        m->action(m->user, CXDEBUGGER_COMMAND_LIST_SYMBOLS, r->base, m->revision);
}

static void module_action(Modules *m, int id)
{
    const cx_module_row *row = current_row(m);
    if (!row || (id == CXDEBUGGER_COMMAND_FOLLOW_DISASM && !m->by_address && !row->code)) return;
    uint64_t target = m->by_offset ? row->base + m->filter_address : m->by_address ? m->filter_address : row->base;
    if (id == -FIELDS) copy_relative(row, target);
    else if (id == COPY_ROW || id == COPY_VISIBLE) copy_rows(m->tree, id == COPY_VISIBLE);
    else if (id < 0) copy_value(m, -id);
    else if (m->stopped) {
        uint64_t address = id == CXDEBUGGER_COMMAND_FOLLOW_DISASM ? row->code : row->base;
        if (m->by_address && (id == CXDEBUGGER_COMMAND_SHOW_MAP || cx_is_follow(id)))
            address = target;
        m->action(m->user, id, address, m->revision);
    }
}

static void activate_item(GtkMenuItem *item, Modules *m)
{
    module_action(m, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "module-action")));
}

static void add_item(Modules *m, const char *label, int action, gboolean sensitive)
{
    GtkWidget *item = gtk_menu_item_new_with_label(TR(label));
    cx_follow_hint(item, action);
    if (action == COPY_ROW) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK);
    if (action == COPY_VISIBLE) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    g_object_set_data(G_OBJECT(item), "module-action", GINT_TO_POINTER(action));
    g_signal_connect(item, "activate", G_CALLBACK(activate_item), m);
    gtk_widget_set_sensitive(item, sensitive);
    gtk_menu_shell_append(GTK_MENU_SHELL(m->menu), item);
}

void cx_present_menu(GtkTreeView *tree, GtkWidget *menu, GdkEventButton *event)
{
    gtk_widget_show_all(menu);
    GdkEvent *trigger = gtk_get_current_event();
    if (event && trigger) gtk_menu_popup_at_pointer(GTK_MENU(menu), trigger);
    else if (trigger) {
        GtkTreePath *path = NULL;
        GdkRectangle area;
        gtk_tree_view_get_cursor(tree, &path, NULL);
        gtk_tree_view_get_cell_area(tree, path, gtk_tree_view_get_column(tree, 0), &area);
        if (path) gtk_tree_path_free(path);
        gtk_menu_popup_at_rect(GTK_MENU(menu), gtk_tree_view_get_bin_window(tree), &area,
                               GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST, trigger);
    } else {
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        gtk_menu_popup(GTK_MENU(menu), NULL, NULL, NULL, NULL, 0, gtk_get_current_event_time());
        G_GNUC_END_IGNORE_DEPRECATIONS
    }
    if (trigger) gdk_event_free(trigger);
}

static gboolean show_menu(Modules *m, GdkEventButton *event)
{
    const cx_module_row *row = current_row(m);
    if (!row) return FALSE;
    if (m->menu) gtk_widget_destroy(m->menu);
    m->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(m->menu), GTK_WIDGET(m->tree), NULL);
    g_signal_connect(m->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &m->menu);
    g_signal_connect(m->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
#ifdef __linux__
    add_item(m, "Show in Memory Map", CXDEBUGGER_COMMAND_SHOW_MAP, m->stopped);
#endif
    add_item(m, "Follow in Hex", CXDEBUGGER_COMMAND_FOLLOW_HEX, m->stopped);
    add_item(m, "Follow in Stack", CXDEBUGGER_COMMAND_FOLLOW_STACK, m->stopped);
    add_item(m, "Follow in Disasm", CXDEBUGGER_COMMAND_FOLLOW_DISASM, m->stopped && (m->by_address || row->code));
    gtk_menu_shell_append(GTK_MENU_SHELL(m->menu), gtk_separator_menu_item_new());
    add_item(m, "Symbols...", CXDEBUGGER_COMMAND_LIST_SYMBOLS, m->stopped && (row->loaded || row->can_load));
    add_item(m, "Load symbols", CXDEBUGGER_COMMAND_LOAD_SYMBOLS, m->stopped && row->can_load);
    add_item(m, "Unload symbols", CXDEBUGGER_COMMAND_UNLOAD_SYMBOLS, m->stopped && row->loaded);
    gtk_menu_shell_append(GTK_MENU_SHELL(m->menu), gtk_separator_menu_item_new());
    add_item(m, "Copy address", -BASE, TRUE);
    add_item(m, "Copy module + offset", -FIELDS, row->size && row->path[0]);
    add_item(m, "Copy path", -PATH, TRUE);
    add_item(m, "Copy row", COPY_ROW, TRUE);
    add_item(m, "Copy visible rows", COPY_VISIBLE, TRUE);
    cx_present_menu(m->tree, m->menu, event);
    return TRUE;
}

static gboolean mouse_menu(GtkWidget *widget, GdkEventButton *event, Modules *m)
{
    if (event->button != 3 || event->type != GDK_BUTTON_PRESS || event->window != gtk_tree_view_get_bin_window(m->tree)) return FALSE;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(m->tree, event->x, event->y, &path, NULL, NULL, NULL)) return TRUE;
    gtk_widget_grab_focus(widget);
    gtk_tree_view_set_cursor(m->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return show_menu(m, event);
}

static gboolean keyboard_menu(GtkWidget *widget, GdkEventKey *event, Modules *m)
{
    (void)widget;
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    int command = cx_follow_key(event);
    if (command) {
        module_action(m, command);
        return TRUE;
    }
    if ((mods == GDK_CONTROL_MASK || mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) && cx_dialog_key(event) == GDK_KEY_c) {
        copy_rows(m->tree, mods != GDK_CONTROL_MASK);
        return TRUE;
    }
    if (cx_context_menu_key(event))
        return show_menu(m, NULL);
    return FALSE;
}

static void selection_changed(GtkTreeSelection *selection, Modules *m)
{
    gtk_widget_set_sensitive(m->copy, gtk_tree_selection_count_selected_rows(selection) != 0);
    const cx_module_row *r = current_row(m);
    gtk_widget_set_sensitive(m->browse, r && m->stopped && (r->loaded || r->can_load));
}

static void focus_matches(GtkTreeView *tree)
{
    GtkTreeModel *model = gtk_tree_view_get_model(tree);
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(tree), NULL, &it) &&
        !gtk_tree_model_get_iter_first(model, &it)) return;
    GtkTreePath *path = gtk_tree_model_get_path(model, &it);
    gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    gtk_widget_grab_focus(GTK_WIDGET(tree));
}

static void export_modules(Modules *m)
{
    cx_csv_export_table(m->app, m->tree, "modules.csv", (1u << NAME) | (1u << PATH));
}

/* Accept the exact module+0x... syntax produced by Copy module + offset.
 * Parse from the right so spaces and '+' in image names are preserved. */
static gchar *relative_query(const char *query, guint64 *offset)
{
    if (!strchr(query, '+')) return NULL;
    gchar *name = g_utf8_casefold(query, -1);
    gchar *plus = strrchr(g_strstrip(name), '+');
    if (!plus || plus == name || !g_str_has_prefix(plus, "+0x") || !plus[3] ||
        strlen(plus + 3) > 16 || plus[3 + strspn(plus + 3, "0123456789abcdef")]) {
        g_free(name);
        return NULL;
    }
    *offset = g_ascii_strtoull(plus + 3, NULL, 16);
    *plus = 0;
    return name;
}

static gboolean matches_relative(const cx_module_row *row, const gchar *name, guint64 offset)
{
    if (!row || offset >= row->size || offset > UINT64_MAX - row->base || !row->path[0]) return FALSE;
    gchar *base = strchr(name, '/') ? g_filename_display_name(row->path) : g_filename_display_basename(row->path);
    gchar *fold = g_utf8_casefold(base, -1);
    gboolean same = !strcmp(name, fold);
    g_free(fold);
    g_free(base);
    return same;
}

static void populate(Modules *m)
{
    if (m->menu) gtk_widget_destroy(m->menu);
    /* A step can replace a DLL at the same path and address. Preserve a
     * manual selection only while the original mapping remains present. */
    guint64 old_mapping = m->hidden_mapping;
    m->hidden_mapping = 0;
    GtkTreeIter previous;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(m->tree), NULL, &previous))
        gtk_tree_model_get(GTK_TREE_MODEL(m->store), &previous, MAPPING_ID, &old_mapping, -1);
    cx_address_filter filter = {0};
    const char *query = gtk_entry_get_text(GTK_ENTRY(m->search));
    guint64 offset = 0;
    gchar *name = relative_query(query, &offset);
    cx_filter_set(&filter, name ? "" : query, TRUE, FALSE);
    /* A literal filename may start with @ or contain an @-word. */
    if (filter.invalid && !filter.by_address) cx_filter_set(&filter, query, FALSE, FALSE);
    m->by_offset = name != NULL;
    m->by_address = filter.by_address || m->by_offset;
    m->filter_address = name ? offset : filter.address;
    gtk_list_store_clear(m->store);
    size_t visible = 0;
    for (size_t i = 0; i < m->count; ++i) {
        const cx_module_row *r = &m->rows[i];
        if (old_mapping && r->mapping_id == old_mapping) m->hidden_mapping = old_mapping;
        if (name && !matches_relative(r, name, offset)) continue;
        if (!cx_filter_span(&filter, r->base, r->size)) continue;
        gchar *path = g_filename_display_name(r->path);
        char base[24], size[24];
        g_snprintf(base, sizeof(base), "0x%016" PRIX64, r->base);
        g_snprintf(size, sizeof(size), "0x%" PRIX64, r->size);
        gchar *text = g_strdup_printf("%s %s 0x%" PRIX64 " %s %s %s", path, base, r->base, size, TR(r->status), r->status);
        gchar *fold = g_utf8_casefold(text, -1);
        g_free(text);
        if (cx_filter_text(&filter, fold)) {
            ++visible;
            GtkTreeIter it;
            const char *slash = strrchr(path, '/');
            gchar *tip = g_markup_escape_text(path, -1);
            gtk_list_store_insert_with_values(m->store, &it, -1, NAME, slash ? slash + 1 : path,
                                              BASE, base, SIZE, size, SYMBOLS, TR(r->status), PATH, path, SIZE_VALUE, (guint64)r->size,
                                              PATH_TOOLTIP, tip, MAPPING_ID, (guint64)r->mapping_id, -1);
            g_free(tip);
            if (old_mapping && r->mapping_id == old_mapping) {
                GtkTreePath *cursor = gtk_tree_model_get_path(GTK_TREE_MODEL(m->store), &it);
                gtk_tree_view_set_cursor(m->tree, cursor, NULL, FALSE);
                gtk_tree_path_free(cursor);
            }
        }
        g_free(fold);
        g_free(path);
    }
    if (visible) m->hidden_mapping = 0;
    const char *note = m->running ? "Running — showing last stop" :
                       !m->count ? "No modules available" : !visible ? "No matches" : "Image address spans (hex)";
    char summary[256];
    g_snprintf(summary, sizeof(summary), "%s   ·   %zu / %zu", TR(note), visible, m->count);
    gtk_label_set_text(GTK_LABEL(m->summary), summary);
    gtk_widget_set_tooltip_text(m->summary, summary);
    gtk_widget_set_sensitive(m->csv, visible > 0);
    g_free(name);
    if (visible == 1 && m->by_address) {
        GtkTreePath *first = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(m->tree, first, NULL, FALSE);
        gtk_tree_path_free(first);
    }
    g_strfreev(filter.words);
}

void cx_modules_focus(GtkWidget *dialog, uint64_t address)
{
    Modules *m = g_object_get_data(G_OBJECT(dialog), "modules");
    char query[24];
    g_snprintf(query, sizeof(query), "@0x%" PRIX64, address);
    gtk_entry_set_text(GTK_ENTRY(m->search), query);
    gtk_widget_grab_focus(GTK_WIDGET(m->tree));
}

static void update_symbols(Modules *m, cx_symbol_list *list);

void cx_modules_update(GtkWidget *dialog, cxdebugger_worker *worker, const cxdebugger_worker_update *u)
{
    Modules *m = g_object_get_data(G_OBJECT(dialog), "modules");
    int active = u->has_target && u->state != XXWIDGETS_DEBUGGER_SESSION_EXITED;
    m->running = active && (u->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING || u->tracing);
    if (m->menu) gtk_widget_destroy(m->menu);
    m->revision = u->snapshot_revision;
    m->snapshot = &u->snapshot;
    m->stopped = active && !u->tracing && !u->ending && u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED;
    free(m->rows);
    m->count = 0;
    cx_symbol_list *list = cxdebugger_worker_take_symbols(worker);
    gboolean visible = gtk_widget_get_visible(dialog);
    m->rows = active && (visible || m->symbols || list) ? cxdebugger_worker_modules(worker, &m->count) : NULL;
    /* Retain searches across steps and shared library updates. An address
     * from the previous executable can silently select a different image
     * at the very same base, even if the UI missed the intermediate exit. */
    if (active && m->count && u->main_mapping_id) {
        if (m->main_mapping_id && m->main_mapping_id != u->main_mapping_id) {
            m->hidden_mapping = 0;
            gtk_tree_selection_unselect_all(gtk_tree_view_get_selection(m->tree));
            g_signal_handler_block(m->search, m->search_changed);
            gtk_entry_set_text(GTK_ENTRY(m->search), "");
            g_signal_handler_unblock(m->search, m->search_changed);
        }
        m->main_mapping_id = u->main_mapping_id;
    }
    if (visible) populate(m);
    update_symbols(m, list);
}

static void ensure_modules(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action, void *user)
{
    if (*dialog) return;
    Modules *m = g_new0(Modules, 1);
    m->app = app;
    m->action = action;
    m->user = user;
    GtkWidget *w = gtk_dialog_new_with_buttons(TR("Modules"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                               GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    *dialog = m->dialog = w;
    g_object_set_data_full(G_OBJECT(w), "modules", m, dispose);
    g_signal_connect(w, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(w, "response", G_CALLBACK(gtk_widget_destroy), w);
    cx_dialog_default_size(GTK_WINDOW(w), 1140, 410);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(w)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    m->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(m->search), TR("Name, path, status, size, @address or module+0xoffset"));
    GtkWidget *filters = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    m->csv = cx_csv_button(app, GTK_WINDOW(w), G_CALLBACK(export_modules), m);
    gtk_box_pack_start(GTK_BOX(filters), m->search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(filters), m->csv, FALSE, FALSE, 0);
    gtk_box_pack_start(box, filters, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    m->store = gtk_list_store_new(FIELDS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT64, G_TYPE_STRING, G_TYPE_UINT64);
    m->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(GTK_TREE_MODEL(m->store)));
    g_object_unref(m->store);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(m->tree));
    const char *labels[] = {"Module", "Base address", "Size", "Symbols", "Path"};
    for (int i = 0; i < SIZE_VALUE; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        if (i == BASE || i == SIZE) g_object_set(cell, "family", "monospace", NULL);
        if (i == PATH) g_object_set(cell, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
        g_object_set(cell, "xpad", 6u, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(TR(labels[i]), cell, "text", i, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_column_set_sort_column_id(col, i == SIZE ? SIZE_VALUE : i);
        gtk_tree_view_append_column(m->tree, col);
    }
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(m->store), BASE, GTK_SORT_ASCENDING);
    cx_table_layout(m->tree, "Modules");
    gtk_tree_view_set_tooltip_column(m->tree, PATH_TOOLTIP);
    g_signal_connect(m->tree, "button-press-event", G_CALLBACK(mouse_menu), m);
    g_signal_connect(m->tree, "key-press-event", G_CALLBACK(keyboard_menu), m);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    m->summary = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(m->summary), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_pack_start(GTK_BOX(bar), m->summary, FALSE, FALSE, 0);
    m->browse = gtk_button_new_with_label(TR("Symbols..."));
    gtk_widget_set_sensitive(m->browse, FALSE);
    gtk_box_pack_end(GTK_BOX(bar), m->browse, FALSE, FALSE, 0);
    g_signal_connect_swapped(m->browse, "clicked", G_CALLBACK(browse), m);
    g_signal_connect_swapped(m->tree, "row-activated", G_CALLBACK(browse), m);
    m->copy = gtk_button_new_with_label(TR("Copy path"));
    gtk_widget_set_sensitive(m->copy, FALSE);
    gtk_box_pack_end(GTK_BOX(bar), m->copy, FALSE, FALSE, 0);
    g_signal_connect(gtk_tree_view_get_selection(m->tree), "changed", G_CALLBACK(selection_changed), m);
    g_signal_connect_swapped(m->copy, "clicked", G_CALLBACK(copy_path), m);
    g_signal_connect(w, "key-press-event", G_CALLBACK(cx_filter_list_key), m->search);
    g_signal_connect_swapped(m->search, "activate", G_CALLBACK(focus_matches), m->tree);
    m->search_changed = g_signal_connect_swapped(m->search, "changed", G_CALLBACK(populate), m);
}

void cx_modules_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action, void *user)
{
    ensure_modules(dialog, app, owner, action, user);
    gtk_widget_show_all(*dialog);
    gtk_window_present(GTK_WINDOW(*dialog));
}

enum { SYM_NAME, SYM_ADDRESS, SYM_SIZE, SYM_TYPE, SYM_INDEX, SYM_TOOLTIP, PAGE_ROWS = 500 };
typedef struct {
    Modules *owner;
    cx_symbol_list *list;
    GtkListStore *store;
    GtkTreeView *tree;
    GtkWidget *search, *previous, *next, *summary, *hex, *disasm, *menu, *csv;
    GArray *matches;
    gchar *matched_query;
    /* Points into this browser's immutable list, never across module reloads. */
    const cx_symbol_entry *hidden_selection;
    guint start;
    int sort_column;
    gboolean descending;
} Browser;

/* Use the same symbol browser without changing an open module filter or
 * raising the Modules window. The worker validates the revision on submit. */
void cx_current_symbols_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action,
                             void *user, const cxdebugger_worker_update *update)
{
    if (!update->pc_module_symbols || !update->snapshot.valid) return;
    ensure_modules(dialog, app, owner, action, user);
    Modules *m = g_object_get_data(G_OBJECT(*dialog), "modules");
    Browser *b = m->symbols ? g_object_get_data(G_OBJECT(m->symbols), "browser") : NULL;
    if (b && b->list->base == update->pc_module_base && m->revision == update->snapshot_revision) {
        gtk_window_present(GTK_WINDOW(m->symbols));
        gtk_widget_grab_focus(b->search);
        gtk_editable_select_region(GTK_EDITABLE(b->search), 0, -1);
        return;
    }
    action(user, CXDEBUGGER_COMMAND_LIST_SYMBOLS, update->pc_module_base, update->snapshot_revision);
}

static void browser_free(gpointer data)
{
    Browser *b = data;
    if (b->menu) gtk_widget_destroy(b->menu);
    cx_symbol_list_free(b->list);
    g_array_free(b->matches, TRUE);
    g_free(b->matched_query);
    g_free(b);
}

static gboolean current_query(Browser *b)
{
    return !g_strcmp0(b->matched_query, gtk_entry_get_text(GTK_ENTRY(b->search)));
}

static const cx_symbol_entry *displayed_symbol(Browser *b)
{
    GtkTreeIter it;
    guint index;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(b->tree), NULL, &it)) return NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(b->store), &it, SYM_INDEX, &index, -1);
    return &b->list->entries[index];
}

static const cx_symbol_entry *selected_symbol(Browser *b)
{
    return current_query(b) ? displayed_symbol(b) : NULL;
}

static const cx_symbol_entry *chosen(Browser *b)
{
    const cx_symbol_entry *entry = selected_symbol(b);
    return b->owner->stopped && entry && entry->addressable ? entry : NULL;
}

static const xxwidgets_debugger_session_breakpoint *symbol_bp(Browser *b, const cx_symbol_entry *entry)
{
    return entry->addressable ? cx_execution_bp(b->owner->snapshot, entry->address) : NULL;
}

static void breakpoint_marker(GtkTreeViewColumn *column, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)column;
    Browser *b = data;
    guint index;
    gtk_tree_model_get(model, it, SYM_INDEX, &index, -1);
    const xxwidgets_debugger_session_breakpoint *bp = symbol_bp(b, &b->list->entries[index]);
    g_object_set(cell, "text", !bp ? "" : bp->enabled ? "●" : "○", NULL);
}

static void sensitivity(Browser *b)
{
    gboolean enabled = chosen(b) != NULL;
    gtk_widget_set_sensitive(b->hex, enabled);
    gtk_widget_set_sensitive(b->disasm, enabled);
}

static void activate_symbol(Browser *b)
{
    const cx_symbol_entry *entry = chosen(b);
    if (entry) gtk_button_clicked(GTK_BUTTON(entry->executable ? b->disasm : b->hex));
}

static void follow(GtkWidget *widget, Browser *b)
{
    const cx_symbol_entry *entry = chosen(b);
    Modules *m = b->owner;
    if (entry) m->action(m->user, widget == b->hex ? CXDEBUGGER_COMMAND_FOLLOW_HEX : CXDEBUGGER_COMMAND_FOLLOW_DISASM,
                         entry->address, m->revision);
}

static gchar *symbol_fields(const cx_symbol_entry *e, char address[24], char size[24])
{
    if (e->addressable) g_snprintf(address, 24, "0x%016" PRIX64, e->address);
    else g_strlcpy(address, "—", 24);
    g_snprintf(size, 24, "0x%" PRIX64, e->size);
    return g_utf8_make_valid(e->name, -1);
}

/* GtkSearchEntry delays search-changed. Do not export the previous
 * query's matches while the new filter is still pending. */
static gboolean can_export_symbols(Browser *b)
{
    return b->matches->len && current_query(b);
}

static void update_symbol_controls(Browser *b)
{
    gboolean ready = current_query(b);
    if (!ready && b->menu) gtk_widget_destroy(b->menu);
    gtk_widget_set_sensitive(GTK_WIDGET(b->tree), ready);
    gtk_widget_set_sensitive(b->previous, ready && b->start > 0);
    gtk_widget_set_sensitive(b->next, ready && b->start + PAGE_ROWS < b->matches->len);
    sensitivity(b);
    gtk_widget_set_sensitive(b->csv, can_export_symbols(b));
}

static void export_symbols(Browser *b)
{
    Modules *m = b->owner;
    if (!can_export_symbols(b)) return;
    GString *csv = cx_csv_begin(b->tree);
    for (guint i = 0; i < b->matches->len; ++i) {
        const cx_symbol_entry *e = &b->list->entries[g_array_index(b->matches, guint, i)];
        char address[24], size[24];
        gchar *name = symbol_fields(e, address, size);
        const char *fields[] = {name, address, size, TR(e->type)};
        cx_csv_append(csv, fields, G_N_ELEMENTS(fields), 1u << SYM_NAME);
        g_free(name);
    }
    cx_csv_save(m->app, b->tree, "symbols.csv", csv);
}

static void render_page(Browser *b, guint row)
{
    Modules *m = b->owner;
    gtk_list_store_clear(b->store);
    guint end = MIN(b->start + PAGE_ROWS, b->matches->len);
    for (guint i = b->start; i < end; ++i) {
        guint index = g_array_index(b->matches, guint, i);
        const cx_symbol_entry *e = &b->list->entries[index];
        char address[24], size[24];
        gchar *name = symbol_fields(e, address, size);
        /* GtkTreeView interprets the tooltip column as Pango markup.
         * Escape template arguments and operator names in both spellings. */
        gchar *raw = e->raw_name ? g_utf8_make_valid(e->raw_name, -1) : NULL;
        gchar *tooltip = raw ? g_markup_printf_escaped("%s\n%s", name, raw) : g_markup_escape_text(name, -1);
        gtk_list_store_insert_with_values(b->store, NULL, -1, SYM_NAME, name, SYM_ADDRESS, address,
                                          SYM_SIZE, size, SYM_TYPE, TR(e->type), SYM_INDEX, index, SYM_TOOLTIP, tooltip, -1);
        g_free(tooltip);
        g_free(raw);
        g_free(name);
    }
    char text[256];
    const char *suffix = b->list->incomplete ? TR(" (incomplete)") : "";
    if (!b->matches->len && b->list->count)
        g_snprintf(text, sizeof(text), "%s   ·   %s %zu%s", TR("No matches"), TR("Total"), b->list->count, suffix);
    else
        g_snprintf(text, sizeof(text), "%u–%u / %u   ·   %s %zu%s", end ? b->start + 1 : 0, end, b->matches->len,
                   TR("Total"), b->list->count, suffix);
    gtk_label_set_text(GTK_LABEL(b->summary), text);
    gtk_widget_set_tooltip_text(b->summary, text);
    if (end > b->start) {
        GtkTreePath *path = gtk_tree_path_new_from_indices((int)row, -1);
        gtk_tree_view_set_cursor(b->tree, path, NULL, FALSE);
        gtk_tree_view_scroll_to_cell(b->tree, path, NULL, FALSE, 0, 0);
        gtk_tree_path_free(path);
    }
    update_symbol_controls(b);
}

/* GtkListStore contains one page. Sort the complete index array instead,
 * leaving the worker's address-ordered symbol list untouched. */
static gint compare_symbols(gconstpointer a, gconstpointer b, gpointer data)
{
    const Browser *browser = data;
    guint i = *(const guint *)a, j = *(const guint *)b;
    const cx_symbol_entry *x = &browser->list->entries[i], *y = &browser->list->entries[j];
    gint cmp;
    switch (browser->sort_column) {
        case SYM_NAME: cmp = strcmp(x->name, y->name); break;
        case SYM_TYPE: cmp = strcmp(x->type, y->type); break;
        case SYM_SIZE: cmp = (x->size > y->size) - (x->size < y->size); break;
        default:
            if (x->addressable != y->addressable) return x->addressable ? -1 : 1;
            cmp = (x->address > y->address) - (x->address < y->address);
            break;
    }
    if (!cmp) return (i > j) - (i < j);
    return (cmp > 0) == browser->descending ? -1 : 1;
}

static void render_sorted_symbols(Browser *b, const cx_symbol_entry *selected)
{
    g_array_sort_with_data(b->matches, compare_symbols, b);
    guint position = 0;
    if (selected) {
        for (guint i = 0; i < b->matches->len; ++i) {
            if (&b->list->entries[g_array_index(b->matches, guint, i)] == selected) {
                position = i;
                break;
            }
        }
    }
    b->start = position - position % PAGE_ROWS;
    render_page(b, position - b->start);
}

static void sort_symbols(GtkTreeViewColumn *column, Browser *b)
{
    if (b->menu) gtk_widget_destroy(b->menu);
    const cx_symbol_entry *selected = selected_symbol(b);
    int id = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(column), "symbol-column"));
    b->descending = id == b->sort_column && !b->descending;
    b->sort_column = id;
    for (int i = 0; i < SYM_INDEX; ++i)
        gtk_tree_view_column_set_sort_indicator(gtk_tree_view_get_column(b->tree, i), i == id);
    gtk_tree_view_column_set_sort_order(column, b->descending ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
    render_sorted_symbols(b, selected);
}

static const cx_module_row *symbol_module(Browser *b)
{
    for (size_t i = 0; i < b->owner->count; ++i) {
        const cx_module_row *row = &b->owner->rows[i];
        if (row->base == b->list->base && row->generation == b->list->generation) return row;
    }
    return NULL;
}

/* Strip an exact image qualifier before splitting the filter into words.
 * Paths and basenames can contain spaces, @, + and even !. Preserve the
 * optional address prefix from Copy line for exact address matching. */
static gchar *symbol_query(const cx_module_row *module, const gchar *query, gboolean *exact, guint64 *address)
{
    if (!module || !strchr(query, '!')) return g_strdup(query);
    gchar *text = g_utf8_casefold(query, -1);
    gchar *start = g_strstrip(text);
    if (g_str_has_prefix(start, "0x")) {
        size_t digits = strspn(start + 2, "0123456789abcdef");
        if (digits && digits <= 16 && start[digits + 2] == ':') {
            *address = g_ascii_strtoull(start + 2, NULL, 16);
            *exact = TRUE;
            start += digits + 3;
            while (g_ascii_isspace(*start)) ++start;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        gchar *name = i ? g_filename_display_basename(module->path) : g_filename_display_name(module->path);
        gchar *fold = g_utf8_casefold(name, -1);
        size_t n = strlen(fold);
        gboolean matched = n && g_str_has_prefix(start, fold) && start[n] == '!';
        g_free(fold);
        g_free(name);
        if (matched) {
            start += n + 1;
            break;
        }
    }
    if (start != text) memmove(text, start, strlen(start) + 1);
    return text;
}

static void search_symbols(Browser *b)
{
    /* Enter can apply the pending search before search-changed arrives. */
    if (current_query(b)) return;
    /* A pending search disables actions, but the old cursor still identifies
     * the row to restore if the search produces no matches. */
    const cx_symbol_entry *previous = b->matches->len ? displayed_symbol(b) : b->hidden_selection;
    Modules *m = b->owner;
    if (b->menu) gtk_widget_destroy(b->menu);
    cx_address_filter filter = {0};
    g_free(b->matched_query);
    b->matched_query = g_strdup(gtk_entry_get_text(GTK_ENTRY(b->search)));
    const cx_module_row *module = symbol_module(b);
    guint64 offset = 0;
    gchar *relative = relative_query(b->matched_query, &offset);
    gboolean exact = FALSE;
    guint64 address = 0;
    gchar *query = relative ? NULL : symbol_query(module, b->matched_query, &exact, &address);
    cx_filter_set(&filter, query ? query : "", !strchr(b->matched_query, '!'), FALSE);
    g_free(query);
    if (relative) {
        if (matches_relative(module, relative, offset)) {
            filter.by_address = TRUE;
            filter.address = module->base + offset;
        } else filter.invalid = TRUE;
        g_free(relative);
    }
    g_array_set_size(b->matches, 0);
    for (guint i = 0; i < b->list->count; ++i) {
        const cx_symbol_entry *e = &b->list->entries[i];
        /* A zero-size label only matches its exact address. */
        if (exact && (!e->addressable || address != e->address)) continue;
        if (filter.by_address && !e->addressable) continue;
        if (!cx_filter_span(&filter, e->address, e->size ? e->size : 1)) continue;
        if (*filter.words) {
            gchar *name = g_utf8_make_valid(e->name, -1);
            char addr[48] = "";
            if (e->addressable) g_snprintf(addr, sizeof(addr), "0x%016" PRIx64 ": 0x%" PRIx64, e->address, e->address);
            gchar *raw = e->raw_name ? g_utf8_make_valid(e->raw_name, -1) : NULL;
            gchar *text = g_strdup_printf("%s %s %s 0x%" PRIx64 " %s %s", name, TR(e->type), e->type, e->size, addr, raw ? raw : "");
            g_free(raw);
            gchar *key = g_utf8_casefold(text, -1);
            gboolean match = cx_filter_text(&filter, key);
            g_free(key);
            g_free(text);
            g_free(name);
            if (!match) continue;
        }
        g_array_append_val(b->matches, i);
    }
    g_strfreev(filter.words);
    const cx_symbol_entry *restore = b->hidden_selection;
    b->hidden_selection = b->matches->len ? NULL : previous;
    render_sorted_symbols(b, restore);
}

static void focus_symbols(Browser *b)
{
    search_symbols(b);
    focus_matches(b->tree);
}

static void change_page(GtkWidget *button, Browser *b)
{
    if (button == b->previous && b->start >= PAGE_ROWS) b->start -= PAGE_ROWS;
    else if (button == b->next && b->start + PAGE_ROWS < b->matches->len) b->start += PAGE_ROWS;
    render_page(b, 0);
}

static void symbol_breakpoint(GtkMenuItem *item, Browser *b)
{
    const cx_symbol_entry *entry = chosen(b);
    if (!entry) return;
    gboolean remove = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "remove"));
    if (remove != (symbol_bp(b, entry) != NULL) || (!remove && !entry->executable)) return;
    Modules *m = b->owner;
    m->action(m->user, remove ? CXDEBUGGER_COMMAND_REMOVE_EXEC_BP : CXDEBUGGER_COMMAND_BREAKPOINT,
              entry->address, m->revision);
}

#ifdef __linux__
static void map_symbol(Browser *b)
{
    Modules *m = b->owner;
    const cx_symbol_entry *entry = chosen(b);
    if (entry) m->action(m->user, CXDEBUGGER_COMMAND_SHOW_MAP, entry->address, m->revision);
}
#endif

static void copy_raw_name(Browser *b)
{
    const cx_symbol_entry *entry = selected_symbol(b);
    if (!entry || !entry->raw_name) return;
    gchar *text = g_utf8_make_valid(entry->raw_name, -1);
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    g_free(text);
}

static void copy_symbol_offset(Browser *b)
{
    const cx_symbol_entry *entry = chosen(b);
    const cx_module_row *row = symbol_module(b);
    if (entry && row) copy_relative(row, entry->address);
}

static void copy_symbol_text(Browser *b, gboolean include_address)
{
    const cx_symbol_entry *entry = selected_symbol(b);
    const cx_module_row *row = symbol_module(b);
    if (!entry || !row) return;
    gchar *module = g_filename_display_basename(row->path);
    gchar *name = g_utf8_make_valid(entry->name, -1);
    gchar *text = include_address && entry->addressable ? g_strdup_printf("0x%016" PRIX64 ": %s!%s", entry->address, module, name)
                                     : g_strdup_printf("%s!%s", module, name);
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    g_free(text);
    g_free(name);
    g_free(module);
}

static void copy_symbol_page(Browser *b)
{
    if (current_query(b)) copy_rows(b->tree, TRUE);
}

static void copy_symbol_line(Browser *b)
{
    copy_symbol_text(b, TRUE);
}

static void copy_qualified_name(Browser *b)
{
    copy_symbol_text(b, FALSE);
}

static void follow_symbol_stack(Browser *b)
{
    Modules *m = b->owner;
    const cx_symbol_entry *entry = chosen(b);
    if (entry) m->action(m->user, CXDEBUGGER_COMMAND_FOLLOW_STACK, entry->address, m->revision);
}

static void copy_symbol(GtkMenuItem *item, Browser *b)
{
    if (!current_query(b)) return;
    GtkTreeIter it;
    gchar *text = NULL;
    int column = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "column"));
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(b->tree), NULL, &it)) return;
    gtk_tree_model_get(GTK_TREE_MODEL(b->store), &it, column, &text, -1);
    if (text) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    g_free(text);
}

static gboolean symbol_menu(Browser *b, GdkEventButton *event)
{
    Modules *m = b->owner;
    const cx_symbol_entry *entry = selected_symbol(b);
    if (!entry) return FALSE;
    if (b->menu) gtk_widget_destroy(b->menu);
    b->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(b->menu), GTK_WIDGET(b->tree), NULL);
    g_signal_connect(b->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &b->menu);
    g_signal_connect(b->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
#ifdef __linux__
    GtkWidget *map = gtk_menu_item_new_with_label(TR("Show in Memory Map"));
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), map);
    gtk_widget_set_sensitive(map, chosen(b) != NULL);
    g_signal_connect_swapped(map, "activate", G_CALLBACK(map_symbol), b);
#endif
    GtkWidget *buttons[] = {b->hex, b->disasm};
    for (size_t i = 0; i < G_N_ELEMENTS(buttons); ++i) {
        GtkWidget *item = gtk_menu_item_new_with_label(gtk_button_get_label(GTK_BUTTON(buttons[i])));
        gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), item);
        cx_shortcut_hint(item, GDK_KEY_Return, buttons[i] == b->hex ? GDK_SHIFT_MASK : GDK_CONTROL_MASK);
        gtk_widget_set_sensitive(item, chosen(b) != NULL);
        g_signal_connect_swapped(item, "activate", G_CALLBACK(gtk_button_clicked), buttons[i]);
    }
    GtkWidget *stack = gtk_menu_item_new_with_label(TR("Follow in Stack"));
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), stack);
    cx_follow_hint(stack, CXDEBUGGER_COMMAND_FOLLOW_STACK);
    gtk_widget_set_sensitive(stack, chosen(b) != NULL);
    g_signal_connect_swapped(stack, "activate", G_CALLBACK(follow_symbol_stack), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), gtk_separator_menu_item_new());
    gboolean remove = symbol_bp(b, entry) != NULL;
    GtkWidget *bp = gtk_menu_item_new_with_label(remove ? TR("Remove breakpoint") : TR("Set breakpoint"));
    gtk_widget_set_sensitive(bp, chosen(b) && (remove || entry->executable) && m->snapshot->breakpoint_status == XXWIDGETS_OK);
    g_object_set_data(G_OBJECT(bp), "remove", GINT_TO_POINTER(remove));
    g_signal_connect(bp, "activate", G_CALLBACK(symbol_breakpoint), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), bp);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), gtk_separator_menu_item_new());
    GtkWidget *line = gtk_menu_item_new_with_label(TR("Copy line"));
    cx_shortcut_hint(line, GDK_KEY_c, GDK_CONTROL_MASK);
    g_signal_connect_swapped(line, "activate", G_CALLBACK(copy_symbol_line), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), line);
    GtkWidget *page = gtk_menu_item_new_with_label(TR("Copy current page"));
    cx_shortcut_hint(page, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    g_signal_connect_swapped(page, "activate", G_CALLBACK(copy_symbol_page), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), page);
    GtkWidget *qualified = gtk_menu_item_new_with_label(TR("Copy qualified name"));
    g_signal_connect_swapped(qualified, "activate", G_CALLBACK(copy_qualified_name), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), qualified);
    for (int col = SYM_NAME; col <= SYM_ADDRESS; ++col) {
        GtkWidget *copy = gtk_menu_item_new_with_label(col == SYM_NAME ? TR("Copy name") : TR("Copy address"));
        gtk_widget_set_sensitive(copy, col == SYM_NAME || entry->addressable);
        g_object_set_data(G_OBJECT(copy), "column", GINT_TO_POINTER(col));
        g_signal_connect(copy, "activate", G_CALLBACK(copy_symbol), b);
        gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), copy);
        if (col == SYM_NAME && entry->raw_name) {
            GtkWidget *raw = gtk_menu_item_new_with_label(TR("Copy raw name"));
            g_signal_connect_swapped(raw, "activate", G_CALLBACK(copy_raw_name), b);
            gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), raw);
        }
    }
    GtkWidget *relative = gtk_menu_item_new_with_label(TR("Copy module + offset"));
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), relative);
    gtk_widget_set_sensitive(relative, chosen(b) != NULL);
    g_signal_connect_swapped(relative, "activate", G_CALLBACK(copy_symbol_offset), b);
    cx_present_menu(b->tree, b->menu, event);
    return TRUE;
}

static gboolean symbol_click(GtkWidget *widget, GdkEventButton *event, Browser *b)
{
    if (event->button != 3 || event->type != GDK_BUTTON_PRESS || event->window != gtk_tree_view_get_bin_window(b->tree)) return FALSE;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(b->tree, event->x, event->y, &path, NULL, NULL, NULL)) return TRUE;
    gtk_widget_grab_focus(widget);
    gtk_tree_view_set_cursor(b->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return symbol_menu(b, event);
}

/* GTK only sees the current page. Treat the sorted, filtered index as one
 * continuous list when navigating over an edge or using Ctrl+Home/End. */
static gboolean symbol_page_key(Browser *b, guint key, guint mods)
{
    if (!current_query(b) || !b->matches->len || (mods && mods != GDK_CONTROL_MASK)) return FALSE;
    guint last = b->matches->len - 1, position;
    if (mods && key == GDK_KEY_Home) position = 0;
    else if (mods && key == GDK_KEY_End) position = last;
    else {
        gboolean up = !mods && key == GDK_KEY_Up, down = !mods && key == GDK_KEY_Down;
        if (!up && !down && !(mods && (key == GDK_KEY_Page_Up || key == GDK_KEY_Page_Down))) return FALSE;
        GtkTreePath *path = NULL;
        gtk_tree_view_get_cursor(b->tree, &path, NULL);
        if (!path) return FALSE;
        guint row = gtk_tree_path_get_indices(path)[0];
        gtk_tree_path_free(path);
        position = b->start + row;
        if (up && !row && position) --position;
        else if (down && row == PAGE_ROWS - 1 && position < last) ++position;
        else if (up || down) return FALSE;
        else if (key == GDK_KEY_Page_Up) position = b->start ? position - PAGE_ROWS : 0;
        else position += MIN(last - position, (guint)PAGE_ROWS);
    }
    guint start = position - position % PAGE_ROWS;
    if (start != b->start) {
        b->start = start;
        render_page(b, position - start);
    } else {
        GtkTreePath *path = gtk_tree_path_new_from_indices((int)(position - start), -1);
        gtk_tree_view_set_cursor(b->tree, path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
    return TRUE;
}

static gboolean symbol_key(GtkWidget *widget, GdkEventKey *key, Browser *b)
{
    (void)widget;
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    if (symbol_page_key(b, xxwidgets_gtk_navigation_key(key->keyval), mods)) return TRUE;
    if (cx_enter_key(key)) {
        if (!mods) activate_symbol(b);
        else if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) follow_symbol_stack(b);
        else if (mods == GDK_CONTROL_MASK) follow(b->disasm, b);
        else if (mods == GDK_SHIFT_MASK) follow(b->hex, b);
        else return FALSE;
        return TRUE;
    }
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && cx_dialog_key(key) == GDK_KEY_c) {
        copy_symbol_page(b);
        return TRUE;
    }
    if (mods == GDK_CONTROL_MASK && cx_dialog_key(key) == GDK_KEY_c) {
        copy_symbol_line(b);
        return TRUE;
    }
    return cx_context_menu_key(key) && symbol_menu(b, NULL);
}

static void update_symbols(Modules *m, cx_symbol_list *list)
{
    Browser *old = m->symbols ? g_object_get_data(G_OBJECT(m->symbols), "browser") : NULL;
    if (!old && !list) return;
    cx_symbol_list *active = list ? list : old->list;
    const cx_module_row *row = NULL;
    for (size_t i = 0; i < m->count; ++i)
        if (m->rows[i].base == active->base && m->rows[i].generation == active->generation) row = &m->rows[i];
    if (old && (list || !row)) gtk_widget_destroy(m->symbols);
    if (!row) {
        cx_symbol_list_free(list);
        return;
    }
    if (!list) {
        if (old->menu) gtk_widget_destroy(old->menu);
        sensitivity(old);
        gtk_widget_queue_draw(GTK_WIDGET(old->tree));
        return;
    }
    Browser *b = g_new0(Browser, 1);
    b->owner = m;
    b->sort_column = SYM_ADDRESS;
    b->list = list;
    b->matches = g_array_new(FALSE, FALSE, sizeof(guint));
    GtkWidget *w = gtk_dialog_new_with_buttons(TR("Symbols"), GTK_WINDOW(m->dialog), GTK_DIALOG_DESTROY_WITH_PARENT,
                                               TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    m->symbols = w;
    if (!gtk_widget_get_visible(m->dialog)) {
        /* A direct launch must be transient for a mapped window. Keep
         * browser lifetime tied to its Modules controller as well. */
        gtk_window_set_transient_for(GTK_WINDOW(w), gtk_window_get_transient_for(GTK_WINDOW(m->dialog)));
        g_signal_connect_object(m->dialog, "destroy", G_CALLBACK(gtk_widget_destroy), w, G_CONNECT_SWAPPED);
    }
    g_object_set_data_full(G_OBJECT(w), "browser", b, browser_free);
    g_signal_connect(w, "destroy", G_CALLBACK(gtk_widget_destroyed), &m->symbols);
    g_signal_connect_swapped(w, "response", G_CALLBACK(gtk_widget_destroy), w);
    cx_dialog_default_size(GTK_WINDOW(w), 930, 480);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(w)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    gchar *path = g_filename_display_name(row->path);
    GtkWidget *heading = gtk_label_new(path);
    gtk_label_set_ellipsize(GTK_LABEL(heading), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign(GTK_LABEL(heading), 0);
    gtk_widget_set_tooltip_text(heading, path);
    g_free(path);
    gtk_box_pack_start(box, heading, FALSE, FALSE, 0);
    b->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(b->search), TR("Name, type, size, address, @address, module!name or module+0xoffset"));
    GtkWidget *filters = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    b->csv = cx_csv_button(m->app, GTK_WINDOW(w), G_CALLBACK(export_symbols), b);
    gtk_box_pack_start(GTK_BOX(filters), b->search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(filters), b->csv, FALSE, FALSE, 0);
    gtk_box_pack_start(box, filters, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    b->store = gtk_list_store_new(SYM_TOOLTIP + 1, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING);
    b->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(GTK_TREE_MODEL(b->store)));
    g_object_unref(b->store);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(b->tree));
    const char *labels[] = {"Name", "Address", "Size", "Type"};
    for (int i = 0; i < SYM_INDEX; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        if (i == SYM_NAME) g_object_set(cell, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
        if (i == SYM_ADDRESS || i == SYM_SIZE) g_object_set(cell, "family", "monospace", NULL);
        g_object_set(cell, "xpad", 8u, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(TR(labels[i]), cell, "text", i, NULL);
        if (i == SYM_NAME) {
            GtkCellRenderer *dot = gtk_cell_renderer_text_new();
            g_object_set(dot, "foreground", "#e34848", "width", 18, "xalign", 0.5f, NULL);
            gtk_tree_view_column_pack_start(col, dot, FALSE);
            gtk_cell_layout_reorder(GTK_CELL_LAYOUT(col), dot, 0);
            gtk_tree_view_column_set_cell_data_func(col, dot, breakpoint_marker, b, NULL);
        }
        g_object_set_data(G_OBJECT(col), "symbol-column", GINT_TO_POINTER(i));
        gtk_tree_view_column_set_clickable(col, TRUE);
        gtk_tree_view_column_set_sort_indicator(col, i == b->sort_column);
        g_signal_connect(col, "clicked", G_CALLBACK(sort_symbols), b);
        gtk_tree_view_column_set_expand(col, i == SYM_NAME);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(b->tree, col);
    }
    cx_table_layout(b->tree, "Symbols");
    gtk_tree_view_set_tooltip_column(b->tree, SYM_TOOLTIP);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    b->summary = gtk_label_new(NULL);
    gtk_label_set_ellipsize(GTK_LABEL(b->summary), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_pack_start(GTK_BOX(bar), b->summary, FALSE, FALSE, 0);
    b->previous = gtk_button_new_with_label(TR("Previous"));
    b->next = gtk_button_new_with_label(TR("Next"));
    gtk_widget_set_tooltip_text(b->previous, TR("Previous results page (Ctrl+Page Up in the table)"));
    gtk_widget_set_tooltip_text(b->next, TR("Next results page (Ctrl+Page Down in the table)"));
    b->hex = gtk_button_new_with_label(TR("Follow in Hex"));
    b->disasm = gtk_button_new_with_label(TR("Follow in Disasm"));
    gtk_box_pack_start(GTK_BOX(bar), b->previous, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bar), b->next, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), b->disasm, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(bar), b->hex, FALSE, FALSE, 0);
    g_signal_connect(w, "key-press-event", G_CALLBACK(cx_filter_list_key), b->search);
    g_signal_connect_swapped(b->search, "activate", G_CALLBACK(focus_symbols), b);
    g_signal_connect_swapped(b->search, "changed", G_CALLBACK(update_symbol_controls), b);
    g_signal_connect_swapped(b->search, "search-changed", G_CALLBACK(search_symbols), b);
    g_signal_connect(b->previous, "clicked", G_CALLBACK(change_page), b);
    g_signal_connect(b->next, "clicked", G_CALLBACK(change_page), b);
    g_signal_connect(b->hex, "clicked", G_CALLBACK(follow), b);
    g_signal_connect(b->disasm, "clicked", G_CALLBACK(follow), b);
    g_signal_connect_swapped(b->tree, "row-activated", G_CALLBACK(activate_symbol), b);
    g_signal_connect(b->tree, "button-press-event", G_CALLBACK(symbol_click), b);
    g_signal_connect(b->tree, "key-press-event", G_CALLBACK(symbol_key), b);
    g_signal_connect_swapped(gtk_tree_view_get_selection(b->tree), "changed", G_CALLBACK(sensitivity), b);
    search_symbols(b);
    gtk_widget_show_all(w);
}
