/* SPDX-License-Identifier: MIT */
#ifdef __linux__
#include "dialog_size.h"
#include "modules.h"
#include "follow_key.h"
#include "table_csv.h"
#include "table_layout.h"
#include "address_filter.h"
#include "linux_maps.h"
#include "linux_process.h"
#include <xxwidgets/xxwidgets_translation.h>

enum { BASE, LIMIT, LENGTH, ACCESS, OFFSET, PATH, KIND, CHANGE, FOLDED, ADDRESS, END_ADDRESS, WEIGHT, PATH_TOOLTIP, DELTA, FILE_OFFSET, NCOLS };
enum { MAP_ALL, MAP_DIFFERENT, MAP_NEW, MAP_CHANGED, MAP_UNCHANGED };
enum { GROUP = BASE, PROPERTY = LIMIT, VALUE = LENGTH };
enum { COPY_BASE = -1, COPY_PATH = -2, COPY_ROW = -3, COPY_ALL = -4,
       COPY_REGION = -5, COPY_FILE_OFFSET = -6, COPY_RELATIVE = -7 };

typedef struct {
    xxwidgets_app *app;
    GtkWidget *query, *status, *menu, *refresh, *csv;
    GtkComboBox *changes;
    GtkTreeView *tree;
    GtkListStore *store;
    GtkTreeModelFilter *filter;
    /* GtkListStore iterators survive sorting and filtering, but not reload. */
    GtkTreeIter hidden_row;
    gboolean has_hidden_row;
    cx_module_action action;
    cxdebugger_worker *worker;
    void *user;
    cx_address_filter query_filter;
    guint64 pid, revision, pc, main_mapping_id;
    gboolean properties;
    cx_process_context context;
    int total;
    guint64 stop, compared_stop, compared_pid;
    GPtrArray *previous, *latest;
    guint previous_index;
    guint added, changed, removed;
} MapView;
#define TR(s) xxwidgets_app_gettext(v->app, s)

static gboolean match(GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    MapView *v = data;
    if (v->changes && v->previous) {
        int mode = gtk_combo_box_get_active(v->changes);
        if (mode > MAP_ALL) {
            int delta;
            gtk_tree_model_get(model, it, DELTA, &delta, -1);
            if (mode == MAP_DIFFERENT ? delta == MAP_UNCHANGED : delta != mode) return FALSE;
        }
    }
    if (!v->query_filter.words || !*v->query_filter.words) return TRUE;
    guint64 lo, hi;
    char *text;
    gtk_tree_model_get(model, it, FOLDED, &text, ADDRESS, &lo, END_ADDRESS, &hi, -1);
    gboolean ok = cx_filter_span(&v->query_filter, lo, hi > lo ? hi - lo : 0) &&
                  cx_filter_text(&v->query_filter, text);
    g_free(text);
    return ok;
}

/* Each procfs row borrows its path. Keep a single allocation per saved
 * region in procfs address order, independent of UI sorting. */
static void remember_region(const cx_linux_region *r, void *data)
{
    size_t length = strlen(r->path) + 1;
    cx_linux_region *copy = g_malloc(sizeof(*copy) + length);
    *copy = *r;
    copy->path = memcpy(copy + 1, r->path, length);
    g_ptr_array_add(data, copy);
}

static const char *region_change(MapView *v, const cx_linux_region *r, int *delta)
{
    *delta = MAP_UNCHANGED;
    if (!v->previous) return "";
    /* Merge the two ordered lists once. Matches are keyed by start,
     * so a split can resize one row and introduce a new neighbour. */
    const cx_linux_region *old = NULL;
    while (v->previous_index < v->previous->len) {
        old = g_ptr_array_index(v->previous, v->previous_index);
        if (old->start >= r->start) break;
        ++v->previous_index;
    }
    if (!old || old->start != r->start) {
        *delta = MAP_NEW;
        ++v->added;
        return TR("New");
    }
    ++v->previous_index;
    --v->removed;
    gboolean resized = r->end != old->end;
    gboolean access = strcmp(r->perms, old->perms) != 0;
    gboolean backing = r->offset != old->offset || r->inode != old->inode ||
                       r->device_major != old->device_major || r->device_minor != old->device_minor ||
                       strcmp(r->path, old->path) != 0;
    if (!resized && !access && !backing) return "";
    *delta = MAP_CHANGED;
    ++v->changed;
    if (backing) return TR("Remapped");
    if (access && resized) return TR("Access + size");
    return access ? TR("Access") : TR("Resized");
}

static void insert_region(const cx_linux_region *r, void *data)
{
    MapView *v = data;
    char base[24], end[24], size[24], offset[24];
    snprintf(base, sizeof(base), "0x%016" PRIX64, r->start);
    snprintf(end, sizeof(end), "0x%016" PRIX64, r->end);
    snprintf(size, sizeof(size), "0x%016" PRIX64, r->end - r->start);
    snprintf(offset, sizeof(offset), "0x%016" PRIX64, r->offset);
    char *path = g_utf8_make_valid(r->path, -1);
    gchar *tip = g_markup_escape_text(path, -1);
    const char *kind = cx_region_kind(r), *sharing = cx_region_sharing(r);
    gchar *mapping = g_strdup_printf("%s · %s", TR(kind), TR(sharing));
    int delta;
    const char *change = region_change(v, r, &delta);
    char *line = g_strjoin(" ", base, end, size, r->perms, offset, path, kind, sharing, mapping, change, NULL);
    char *folded = g_utf8_casefold(line, -1);
    GtkTreeIter it;
    gtk_list_store_insert_with_values(v->store, &it, -1, BASE, base, LIMIT, end, LENGTH, size,
                                      ACCESS, r->perms, OFFSET, offset, PATH, path, KIND, mapping, CHANGE, change,
                                      WEIGHT, *change ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL, FOLDED, folded,
                                      ADDRESS, (guint64)r->start, END_ADDRESS, (guint64)r->end, PATH_TOOLTIP, tip, DELTA, delta, FILE_OFFSET, (guint64)r->offset, -1);
    g_free(tip);
    g_free(folded);
    g_free(line);
    g_free(mapping);
    g_free(path);
}

static void insert_property(const char *group, const char *key, const char *value, uint64_t address, void *data)
{
    MapView *v = data;
    char *text = g_utf8_make_valid(value, -1);
    char *line = g_strjoin(" ", TR(group), key, text, NULL);
    char *folded = g_utf8_casefold(line, -1);
    GtkTreeIter it;
    gtk_list_store_insert_with_values(v->store, &it, -1, GROUP, TR(group), PROPERTY, key, VALUE, text,
                                      ACCESS, address ? "r" : "", PATH, "", FOLDED, folded,
                                      ADDRESS, (guint64)address, -1);
    ++v->total;
    g_free(folded);
    g_free(line);
    g_free(text);
}

static void export_map(MapView *v)
{
    cx_csv_export_table(v->app, v->tree, v->properties ? "properties.csv" : "memory-map.csv",
                        v->properties ? (1u << PROPERTY) | (1u << VALUE) : 1u << PATH);
}

static void refilter(MapView *v)
{
    if (v->menu) gtk_widget_destroy(v->menu);
    GtkTreeModel *model = gtk_tree_view_get_model(v->tree);
    GtkTreeIter selected, child;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), NULL, &selected)) {
        gtk_tree_model_sort_convert_iter_to_child_iter(GTK_TREE_MODEL_SORT(model), &child, &selected);
        gtk_tree_model_filter_convert_iter_to_child_iter(v->filter, &v->hidden_row, &child);
        v->has_hidden_row = TRUE;
    }
    cx_filter_set(&v->query_filter, gtk_entry_get_text(GTK_ENTRY(v->query)), !v->properties, TRUE);
    gtk_tree_model_filter_refilter(v->filter);
    int visible = gtk_tree_model_iter_n_children(model, NULL);
    char text[256];
    if (!v->pid) g_strlcpy(text, v->properties ? TR("Pause a native Linux process to inspect its properties.") :
                                     TR("Pause a native Linux process to inspect its mappings."), sizeof(text));
    else if (!v->total) g_strlcpy(text, v->properties ? TR("Cannot read process properties.") : TR("Cannot read process mappings."), sizeof(text));
    else g_snprintf(text, sizeof(text), "%s%sPID %" G_GUINT64_FORMAT "   •   %d / %d   •   PC 0x%" G_GINT64_MODIFIER "X",
                    visible ? "" : TR("No matches"), visible ? "" : "   •   ", v->pid, visible, v->total, v->pc);
    if (v->total && v->previous) {
        size_t used = strlen(text);
        g_snprintf(text + used, sizeof(text) - used, "   •   %s %u   %s %u   %s %u",
                   TR("New"), v->added, TR("Changed"), v->changed, TR("Removed"), v->removed);
    }
    gtk_label_set_text(GTK_LABEL(v->status), text);
    gtk_widget_set_sensitive(v->csv, visible > 0);
    if (v->changes) gtk_widget_set_sensitive(GTK_WIDGET(v->changes), v->total && v->previous);
    if (visible && v->has_hidden_row) {
        v->has_hidden_row = FALSE;
        if (!v->query_filter.by_address &&
            gtk_tree_model_filter_convert_child_iter_to_iter(v->filter, &child, &v->hidden_row) &&
            gtk_tree_model_sort_convert_child_iter_to_iter(GTK_TREE_MODEL_SORT(model), &selected, &child)) {
            GtkTreePath *path = gtk_tree_model_get_path(model, &selected);
            gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
            gtk_tree_path_free(path);
            return;
        }
    }
    GtkTreeIter it;
    guint64 focus = v->query_filter.by_address ? v->query_filter.address : v->pc;
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &it); valid; valid = gtk_tree_model_iter_next(model, &it)) {
        guint64 lo, hi;
        gtk_tree_model_get(model, &it, ADDRESS, &lo, END_ADDRESS, &hi, -1);
        if (visible == 1 || (lo <= focus && focus < hi)) {
            GtkTreePath *path = gtk_tree_model_get_path(model, &it);
            gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
            gtk_tree_view_scroll_to_cell(v->tree, path, NULL, TRUE, .5, 0);
            gtk_tree_path_free(path);
            break;
        }
    }
}

static void reload(MapView *v)
{
    v->has_hidden_row = FALSE;
    gtk_list_store_clear(v->store);
    gtk_widget_set_sensitive(v->refresh, v->pid != 0);
    v->total = 0;
    if (v->properties) {
        if (!cx_read_process(&v->context, insert_property, v)) v->total = 0;
    } else if (v->pid) {
        /* Advance history only on a successful read at a distinct stop.
         * F5 and UI refreshes at the same stop keep the comparison. */
        GPtrArray *next = g_ptr_array_new_with_free_func(g_free);
        v->total = cx_read_maps(v->pid, remember_region, next);
        if (v->total) {
            if (v->stop != v->compared_stop) {
                g_clear_pointer(&v->previous, g_ptr_array_unref);
                v->previous = g_steal_pointer(&v->latest);
            }
            g_clear_pointer(&v->latest, g_ptr_array_unref);
            v->latest = next;
            v->compared_stop = v->stop;
            v->compared_pid = v->pid;
            v->previous_index = v->added = v->changed = 0;
            v->removed = v->previous ? v->previous->len : 0;
            for (guint i = 0; i < next->len; ++i) insert_region(g_ptr_array_index(next, i), v);
        } else g_ptr_array_unref(next);
    }
    if (!v->total) gtk_list_store_clear(v->store);
    refilter(v);
}

/* Only manual refresh preserves a row. A new stop still follows PC.
 * The first two columns identify a region span or a property group/key. */
static void refresh_rows(MapView *v)
{
    GtkTreeSelection *selection = gtk_tree_view_get_selection(v->tree);
    GtkTreeModel *model = gtk_tree_view_get_model(v->tree);
    GtkTreeIter it;
    char *first = NULL, *second = NULL;
    if (gtk_tree_selection_get_selected(selection, NULL, &it))
        gtk_tree_model_get(model, &it, 0, &first, 1, &second, -1);
    reload(v);
    if (first && gtk_tree_model_get_iter_first(model, &it)) {
        do {
            char *a, *b;
            gtk_tree_model_get(model, &it, 0, &a, 1, &b, -1);
            gboolean same = !g_strcmp0(first, a) && !g_strcmp0(second, b);
            g_free(a);
            g_free(b);
            if (same) {
                GtkTreePath *path = gtk_tree_model_get_path(model, &it);
                gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
                gtk_tree_view_scroll_to_cell(v->tree, path, NULL, FALSE, 0, 0);
                gtk_tree_path_free(path);
                break;
            }
        } while (gtk_tree_model_iter_next(model, &it));
    }
    g_free(first);
    g_free(second);
}

static void focus_result(MapView *v)
{
    GtkTreeModel *model = gtk_tree_view_get_model(v->tree);
    if (!gtk_tree_model_iter_n_children(model, NULL)) return;
    if (!gtk_tree_selection_count_selected_rows(gtk_tree_view_get_selection(v->tree))) {
        GtkTreePath *first = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(v->tree, first, NULL, FALSE);
        gtk_tree_path_free(first);
    }
    gtk_widget_grab_focus(GTK_WIDGET(v->tree));
}

void cx_map_update(GtkWidget *dialog, const cxdebugger_worker_update *u)
{
    MapView *v = g_object_get_data(G_OBJECT(dialog), "linux-map");
    guint64 pid = u->has_target && u->snapshot.valid && !u->ending && !u->tracing &&
                  u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED ? u->contexts.native_pid : 0;
    /* exec can reuse both the PID and every address in the old map.
     * Keep the last stopped image identity while the process runs. */
    gboolean replaced = pid && u->main_mapping_id && v->main_mapping_id && u->main_mapping_id != v->main_mapping_id;
    if (pid && u->main_mapping_id) v->main_mapping_id = u->main_mapping_id;
    if (!u->has_target || u->ending || replaced || (pid && pid != v->compared_pid)) {
        g_clear_pointer(&v->previous, g_ptr_array_unref);
        g_clear_pointer(&v->latest, g_ptr_array_unref);
        if (v->changes) gtk_combo_box_set_active(v->changes, MAP_ALL);
        if (replaced) gtk_entry_set_text(GTK_ENTRY(v->query), "");
    }
    if (!replaced && v->pid == pid && v->revision == u->snapshot_revision && v->stop == u->stop_revision) return;
    v->stop = u->stop_revision;
    v->pid = pid;
    v->pc = u->snapshot.target.pc;
    v->context = (cx_process_context){pid, u->snapshot.tid, v->pc, u->snapshot.target.sp,
                                      xxwidgets_debugger_arch_word_size(u->snapshot.target.cpu.arch)};
    v->revision = u->snapshot_revision;
    reload(v);
}

static void append_row(MapView *v, GtkTreeModel *m, GtkTreeIter *it, GString *s)
{
    for (int i = BASE; i <= (v->properties ? (int)VALUE : CHANGE); ++i) {
        char *value;
        gtk_tree_model_get(m, it, i, &value, -1);
        if (i) g_string_append_c(s, '\t');
        g_string_append(s, value);
        g_free(value);
    }
}

void cx_map_focus(GtkWidget *dialog, uint64_t address)
{
    MapView *v = g_object_get_data(G_OBJECT(dialog), "linux-map");
    char query[24];
    g_snprintf(query, sizeof(query), "@0x%" PRIX64, address);
    if (v->changes) gtk_combo_box_set_active(v->changes, MAP_ALL);
    gtk_entry_set_text(GTK_ENTRY(v->query), query);
    gtk_widget_grab_focus(GTK_WIDGET(v->tree));
}

static uint64_t focus_address(MapView *v, guint64 base, guint64 limit)
{
    uint64_t address = v->query_filter.address;
    return v->query_filter.by_address && base <= address && address < limit ? address : base;
}

/* The file offset in procfs belongs to the first byte of this mapping.
 * A focused address can be inside it, including in a noninitial segment. */
static gboolean mapped_offset(GtkTreeModel *model, GtkTreeIter *it, guint64 displacement, guint64 *result)
{
    char *path;
    guint64 offset;
    gtk_tree_model_get(model, it, PATH, &path, FILE_OFFSET, &offset, -1);
    gboolean ok = path && path[0] == '/' && displacement <= G_MAXUINT64 - offset;
    g_free(path);
    if (ok) *result = offset + displacement;
    return ok;
}

static void dispatch(MapView *v, int command)
{
    if (!v->pid) return;
    GtkTreeModel *m = gtk_tree_view_get_model(v->tree);
    GtkTreeIter it;
    if (command == COPY_ALL) {
        if (!gtk_tree_model_get_iter_first(m, &it)) return;
    } else if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), NULL, &it)) return;
    char *access;
    guint64 base, limit;
    gtk_tree_model_get(m, &it, ADDRESS, &base, END_ADDRESS, &limit, ACCESS, &access, -1);
    gboolean readable = access[0] == 'r';
    g_free(access);
    guint64 address = focus_address(v, base, limit);
    if (command == COPY_RELATIVE) {
        cx_copy_module_offset(v->worker, address);
        return;
    }
    if (command >= 0) {
        if (command == CXDEBUGGER_COMMAND_SHOW_MODULE ? cxdebugger_worker_has_module(v->worker, address) : readable)
            v->action(v->user, command, address, v->revision);
        return;
    }
    guint64 offset = 0;
    if (command == COPY_FILE_OFFSET && !mapped_offset(m, &it, address - base, &offset)) return;
    GString *text = g_string_new(NULL);
    if (command == COPY_FILE_OFFSET) g_string_append_printf(text, "0x%" PRIX64, offset);
    else if (!v->properties && command == COPY_BASE) g_string_append_printf(text, "0x%016" PRIX64, address);
    else if (command == COPY_ALL) {
        do {
            append_row(v, m, &it, text);
            g_string_append_c(text, '\n');
        } while (gtk_tree_model_iter_next(m, &it));
    } else if (command == COPY_ROW) append_row(v, m, &it, text);
    else {
        char *value;
        gtk_tree_model_get(m, &it, v->properties ? (int)VALUE : command == COPY_PATH ? PATH : BASE, &value, -1);
        g_string_append(text, value);
        g_free(value);
    }
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
    g_string_free(text, TRUE);
}

static void activate(GtkWidget *item, MapView *v)
{
    dispatch(v, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "map-command")));
}

static gboolean menu(MapView *v, GdkEventButton *button)
{
    GtkTreeIter it;
    GtkTreeModel *m;
    if (!v->pid || !gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), &m, &it)) return FALSE;
    char *access, *path;
    guint64 base, limit;
    gtk_tree_model_get(m, &it, ACCESS, &access, PATH, &path, ADDRESS, &base, END_ADDRESS, &limit, -1);
    if (v->menu) gtk_widget_destroy(v->menu);
    v->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(v->menu), GTK_WIDGET(v->tree), NULL);
    g_signal_connect(v->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &v->menu);
    g_signal_connect(v->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    static const struct { const char *name; int cmd; } actions[] = {
        {"Follow in Hex", CXDEBUGGER_COMMAND_FOLLOW_HEX}, {"Follow in Disasm", CXDEBUGGER_COMMAND_FOLLOW_DISASM},
        {"Follow in Stack", CXDEBUGGER_COMMAND_FOLLOW_STACK},
        {"Show in Modules", CXDEBUGGER_COMMAND_SHOW_MODULE},
        {"Copy address", COPY_BASE}, {"Copy region base", COPY_REGION},
        {"Copy module + offset", COPY_RELATIVE}, {"Copy file offset", COPY_FILE_OFFSET},
        {"Copy path", COPY_PATH}, {"Copy row", COPY_ROW}, {"Copy visible rows", COPY_ALL}
    };
    guint64 address = focus_address(v, base, limit), offset;
    gboolean module = !v->properties && cxdebugger_worker_has_module(v->worker, address);
    for (size_t i = 0; i < G_N_ELEMENTS(actions); ++i) {
        int cmd = actions[i].cmd;
        if (v->properties && !cx_is_follow(cmd) && cmd != COPY_BASE && cmd != COPY_ROW && cmd != COPY_ALL) continue;
        if (cmd == COPY_REGION && address == base) continue;
        GtkWidget *item = gtk_menu_item_new_with_label(v->properties && cmd == COPY_BASE ? TR("Copy value") : TR(actions[i].name));
        gboolean enabled = cmd >= 0 ? access[0] == 'r' : cmd != COPY_PATH || *path;
        if (cmd == CXDEBUGGER_COMMAND_SHOW_MODULE || cmd == COPY_RELATIVE) enabled = module;
        if (cmd == COPY_FILE_OFFSET) enabled = mapped_offset(m, &it, address - base, &offset);
        cx_follow_hint(item, cmd);
        if (cmd == COPY_ROW) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK);
        if (cmd == COPY_ALL) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
        gtk_widget_set_sensitive(item, enabled);
        g_object_set_data(G_OBJECT(item), "map-command", GINT_TO_POINTER(cmd));
        g_signal_connect(item, "activate", G_CALLBACK(activate), v);
        gtk_menu_shell_append(GTK_MENU_SHELL(v->menu), item);
    }
    g_free(path);
    g_free(access);
    cx_present_menu(v->tree, v->menu, button);
    return TRUE;
}

static gboolean click(GtkWidget *w, GdkEventButton *e, MapView *v)
{
    if (e->button != 3 || e->type != GDK_BUTTON_PRESS || e->window != gtk_tree_view_get_bin_window(v->tree)) return FALSE;
    GtkTreePath *path;
    if (!gtk_tree_view_get_path_at_pos(v->tree, e->x, e->y, &path, NULL, NULL, NULL)) return FALSE;
    gtk_widget_grab_focus(w);
    gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return menu(v, e);
}

static gboolean popup(GtkWidget *w, MapView *v)
{
    (void)w;
    return menu(v, NULL);
}

static gboolean tree_key(GtkWidget *w, GdkEventKey *e, MapView *v)
{
    (void)w;
    guint mods = e->state & gtk_accelerator_get_default_mod_mask();
    int command = cx_follow_key(e);
    if (command) dispatch(v, command);
    else if ((mods == GDK_CONTROL_MASK || mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) && cx_dialog_key(e) == GDK_KEY_c)
        dispatch(v, mods == GDK_CONTROL_MASK ? COPY_ROW : COPY_ALL);
    else return FALSE;
    return TRUE;
}

static gboolean key(GtkWidget *w, GdkEventKey *e, MapView *v)
{
    GdkModifierType mods = e->state & gtk_accelerator_get_default_mod_mask();
    if (cx_filter_list_key(w, e, v->query)) return TRUE;
    else if (!mods && e->keyval == GDK_KEY_F5) refresh_rows(v);
    else return FALSE;
    return TRUE;
}

static void open_row(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, MapView *v)
{
    (void)column;
    gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    dispatch(v, CXDEBUGGER_COMMAND_FOLLOW_HEX);
}

static void release(gpointer data)
{
    MapView *v = data;
    g_strfreev(v->query_filter.words);
    g_clear_pointer(&v->previous, g_ptr_array_unref);
    g_clear_pointer(&v->latest, g_ptr_array_unref);
    g_free(v);
}

void cx_map_show(GtkWidget **dialog, gboolean properties, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, cx_module_action action, void *user)
{
    if (*dialog) { gtk_window_present(GTK_WINDOW(*dialog)); return; }
    MapView *v = g_new0(MapView, 1);
    v->properties = properties;
    v->worker = worker;
    v->app = app;
    v->action = action;
    v->user = user;
    *dialog = gtk_dialog_new_with_buttons(properties ? TR("Process Properties") : TR("Memory Map"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                          GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_object_set_data_full(G_OBJECT(*dialog), "linux-map", v, release);
    g_signal_connect(*dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(*dialog, "response", G_CALLBACK(gtk_widget_destroy), *dialog);
    g_signal_connect(*dialog, "key-press-event", G_CALLBACK(key), v);
    cx_dialog_default_size(GTK_WINDOW(*dialog), properties ? 830 : 1160, 480);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(*dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    v->query = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(v->query), properties ? TR("Filter by property or value") :
                                   TR("Path, mapping, permissions, @address or 0x…"));
    v->refresh = gtk_button_new_with_label(TR("Refresh"));
    gtk_box_pack_start(GTK_BOX(bar), v->query, TRUE, TRUE, 0);
    if (!properties) {
        const char *choices[] = {"All regions", "New or changed", "New", "Changed", "Unchanged"};
        v->changes = GTK_COMBO_BOX(gtk_combo_box_text_new());
        for (size_t i = 0; i < G_N_ELEMENTS(choices); ++i)
            gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(v->changes), TR(choices[i]));
        gtk_combo_box_set_active(v->changes, MAP_ALL);
        gtk_widget_set_tooltip_text(GTK_WIDGET(v->changes), TR("Compare current regions with the previous stop. Removed regions are counted below."));
        gtk_box_pack_start(GTK_BOX(bar), GTK_WIDGET(v->changes), FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(bar), v->refresh, FALSE, FALSE, 0);
    v->csv = cx_csv_button(app, GTK_WINDOW(*dialog), G_CALLBACK(export_map), v);
    gtk_box_pack_start(GTK_BOX(bar), v->csv, FALSE, FALSE, 0);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    v->store = gtk_list_store_new(NCOLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT64, G_TYPE_UINT64, G_TYPE_INT, G_TYPE_STRING, G_TYPE_INT, G_TYPE_UINT64);
    v->filter = GTK_TREE_MODEL_FILTER(gtk_tree_model_filter_new(GTK_TREE_MODEL(v->store), NULL));
    gtk_tree_model_filter_set_visible_func(v->filter, match, v, NULL);
    GtkTreeModel *sorted = gtk_tree_model_sort_new_with_model(GTK_TREE_MODEL(v->filter));
    v->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(sorted));
    g_object_unref(sorted);
    g_object_unref(v->filter);
    g_object_unref(v->store);
    gtk_tree_view_set_enable_search(v->tree, FALSE);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(v->tree));
    const char *fields[] = {"Group", "Property", "Value"};
    const char *labels[] = {"Base", "End (exclusive)", "Size", "Permissions", "File offset", "Path", "Mapping", "Change"};
    for (int i = BASE; i <= (v->properties ? (int)VALUE : CHANGE); ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        if (i < PATH) g_object_set(cell, "family", "monospace", NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(TR(properties ? fields[i] : labels[i]), cell, "text", i, NULL);
        if (!properties && (i == BASE || i == ACCESS || i == CHANGE))
            gtk_tree_view_column_add_attribute(col, cell, "weight", WEIGHT);
        if (i == PATH) {
            g_object_set(cell, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
            gtk_tree_view_column_set_expand(col, TRUE);
        }
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_column_set_sort_column_id(col, i);
        gtk_tree_view_append_column(v->tree, col);
    }
    if (!properties) gtk_tree_view_set_tooltip_column(v->tree, PATH_TOOLTIP);
    cx_table_layout(v->tree, properties ? "Properties" : "MemoryMap");
    v->status = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(v->status), 0);
    gtk_label_set_line_wrap(GTK_LABEL(v->status), TRUE);
    gtk_box_pack_start(box, v->status, FALSE, FALSE, 0);
    if (v->changes) g_signal_connect_swapped(v->changes, "changed", G_CALLBACK(refilter), v);
    g_signal_connect_swapped(v->refresh, "clicked", G_CALLBACK(refresh_rows), v);
    g_signal_connect_swapped(v->query, "activate", G_CALLBACK(focus_result), v);
    g_signal_connect_swapped(v->query, "changed", G_CALLBACK(refilter), v);
    g_signal_connect(v->tree, "key-press-event", G_CALLBACK(tree_key), v);
    g_signal_connect(v->tree, "row-activated", G_CALLBACK(open_row), v);
    g_signal_connect(v->tree, "button-press-event", G_CALLBACK(click), v);
    g_signal_connect(v->tree, "popup-menu", G_CALLBACK(popup), v);
    reload(v);
    gtk_widget_show_all(*dialog);
}
#endif
