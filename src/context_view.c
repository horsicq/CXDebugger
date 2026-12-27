/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include "follow_key.h"
#include "table_layout.h"
#include "table_csv.h"
#include "address_filter.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <string.h>

enum { NUMBER, NAME, STATE, PC, SP, LOCATION, RETURN_PC, ID, READABLE, MODULE, FUNCTION, OFFSET, SOURCE, SOURCE_PATH, SOURCE_LINE, COLUMNS };
enum { COPY_ADDRESS = -1, COPY_LINE = -2, COPY_VISIBLE = -3, COPY_ID = -4, COPY_RELATIVE = -5, COPY_SP = -6,
       FOLLOW_SP_HEX = -7, SHOW_SP_MAP = -8, COPY_LOCATION = -9, COPY_RETURN = -10, FOLLOW_RETURN = -11,
       COPY_SOURCE_PATH = -12, COPY_SOURCE_LINE = -13, OPEN_SOURCE = -14, COPY_THREAD_NAME = -15, COPY_STOP = -16,
       COPY_MODULE = -17, COPY_FUNCTION = -18, COPY_OFFSET = -19 };

typedef struct {
    xxwidgets_app *app;
    cxdebugger_worker *worker;
    GtkWidget *query, *status, *menu, *reason, *csv, *event_thread, *open_source;
    GtkWidget *details[SOURCE - MODULE + 1];
    GtkTreeView *tree;
    GtkListStore *store;
    cx_module_action action;
    void *user;
    guint64 revision, displayed_stop, displayed_tid;
    gboolean threads, stopped, has_target;
    /* Restore a filtered-out row only within the same stop and thread. */
    gboolean has_hidden_row;
    guint64 hidden_id;
    const cxdebugger_worker_update *update;
} ContextView;

#define TR(s) xxwidgets_app_gettext(v->app, s)

static const char *field_title(ContextView *v, int column)
{
    static const char *const fields[COLUMNS] = {
        [NUMBER] = "#", [NAME] = "Name", [STATE] = "State", [PC] = "PC", [SP] = "SP",
        [LOCATION] = "Symbol / source", [RETURN_PC] = "Return address", [MODULE] = "Module",
        [FUNCTION] = "Function", [OFFSET] = "Offset", [SOURCE] = "Source"
    };
    return TR(column == NUMBER && v->threads ? "TID" : fields[column]);
}

/* The model has hidden numeric sort keys. Export only the specified text
 * columns and include the stop context even if the event row is filtered. */
static void export_context(ContextView *v)
{
    GtkTreeIter it;
    GtkTreeModel *model = GTK_TREE_MODEL(v->store);
    if (!v->stopped || !v->update || v->revision != v->update->snapshot_revision ||
        !gtk_tree_model_get_iter_first(model, &it)) return;
    static const int threads[] = {NUMBER, NAME, STATE, PC, SP, LOCATION, MODULE, FUNCTION, OFFSET, SOURCE};
    static const int frames[] = {NUMBER, PC, SP, LOCATION, RETURN_PC, MODULE, FUNCTION, OFFSET, SOURCE};
    const int *columns = v->threads ? threads : frames;
    guint count = v->threads ? G_N_ELEMENTS(threads) : G_N_ELEMENTS(frames);
    const char *fields[COLUMNS + 3];
    guint protect = 0;
    for (guint i = 0; i < count; ++i) {
        fields[i] = field_title(v, columns[i]);
        if (columns[i] == NAME || columns[i] == LOCATION || columns[i] == MODULE ||
            columns[i] == FUNCTION || columns[i] == SOURCE) protect |= 1u << i;
    }
    fields[count] = TR("Selected TID");
    fields[count + 1] = TR("Event TID");
    fields[count + 2] = TR("Stop reason");
    GString *csv = g_string_new(NULL);
    cx_csv_append(csv, fields, count + 3, 0);
    char selected[24], event[24];
    g_snprintf(selected, sizeof(selected), "%" G_GUINT64_FORMAT, (guint64)v->update->snapshot.tid);
    g_snprintf(event, sizeof(event), "%" G_GUINT64_FORMAT, (guint64)v->update->contexts.event_tid);
    fields[count] = selected;
    fields[count + 1] = event;
    fields[count + 2] = v->update->stop_reason;
    do {
        gchar *values[COLUMNS];
        for (guint i = 0; i < count; ++i) {
            gtk_tree_model_get(model, &it, columns[i], &values[i], -1);
            fields[i] = values[i];
        }
        cx_csv_append(csv, fields, count + 3, protect);
        for (guint i = 0; i < count; ++i) g_free(values[i]);
    } while (gtk_tree_model_iter_next(model, &it));
    cx_csv_save(v->app, v->tree, v->threads ? "threads.csv" : "call-stack.csv", csv);
}

static gboolean current(ContextView *v, GtkTreeIter *it)
{
    return gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), NULL, it);
}

static char *source_text(GtkTreeModel *model, GtkTreeIter *it, gboolean include_line)
{
    char *path;
    guint line;
    gtk_tree_model_get(model, it, SOURCE_PATH, &path, SOURCE_LINE, &line, -1);
    if (!path) return NULL;
    char *display = g_filename_display_name(path);
    g_free(path);
    if (!include_line) return display;
    char *text = g_strdup_printf("%s:%u", display, line);
    g_free(display);
    return text;
}

static void show_details(GtkTreeSelection *selection, ContextView *v)
{
    GtkTreeIter it;
    GtkTreeModel *model;
    gboolean selected = gtk_tree_selection_get_selected(selection, &model, &it);
    guint line = 0;
    if (selected) gtk_tree_model_get(model, &it, SOURCE_LINE, &line, -1);
    gtk_widget_set_sensitive(v->open_source, v->stopped && line);
    for (int col = MODULE; col <= SOURCE; ++col) {
        char *value = NULL;
        if (selected) gtk_tree_model_get(model, &it, col, &value, -1);
        GtkWidget *label = v->details[col - MODULE];
        gtk_label_set_text(GTK_LABEL(label), value && *value ? value : "—");
        char *full = selected && col == SOURCE ? source_text(model, &it, TRUE) : NULL;
        gtk_widget_set_tooltip_text(label, full ? full : value && *value ? value : NULL);
        g_free(full);
        g_free(value);
    }
}

static GtkWidget *details_grid(ContextView *v)
{
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    for (int i = 0; i < (int)G_N_ELEMENTS(v->details); ++i) {
        int x = (i / 2) * 2, y = i % 2;
        GtkWidget *title = gtk_label_new(field_title(v, MODULE + i));
        gtk_widget_set_halign(title, GTK_ALIGN_START);
        gtk_style_context_add_class(gtk_widget_get_style_context(title), "dim-label");
        gtk_grid_attach(GTK_GRID(grid), title, x, y, 1, 1);
        GtkWidget *label = v->details[i] = gtk_label_new("—");
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_label_set_selectable(GTK_LABEL(label), TRUE);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_grid_attach(GTK_GRID(grid), label, x + 1, y, 1, 1);
    }
    return grid;
}

static void append_line(ContextView *v, GtkTreeIter *it, GString *text)
{
    for (int col = NUMBER; col <= (v->threads ? LOCATION : RETURN_PC); ++col) {
        if (!v->threads && (col == NAME || col == STATE)) continue;
        char *value;
        gtk_tree_model_get(GTK_TREE_MODEL(v->store), it, col, &value, -1);
        if (col != NUMBER) g_string_append_c(text, '\t');
        g_string_append(text, value ? value : "");
        g_free(value);
    }
}

static void perform(ContextView *v, int command)
{
    GtkTreeModel *model = GTK_TREE_MODEL(v->store);
    GtkTreeIter it;
    if (!v->stopped || !v->update || v->revision != v->update->snapshot_revision) return;
    if (command == COPY_STOP) {
        if (!*v->update->stop_reason) return;
        char *text = g_strdup_printf("%s | %s %" G_GUINT64_FORMAT " | %s %" G_GUINT64_FORMAT,
                                     v->update->stop_reason, TR("Event TID"), (guint64)v->update->contexts.event_tid,
                                     TR("Selected TID"), (guint64)v->update->snapshot.tid);
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
        g_free(text);
        return;
    }
    if (command == COPY_VISIBLE) {
        if (!gtk_tree_model_get_iter_first(model, &it)) return;
        GString *text = g_string_new(NULL);
        do {
            append_line(v, &it, text);
            g_string_append_c(text, '\n');
        } while (gtk_tree_model_iter_next(model, &it));
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
        g_string_free(text, TRUE);
        return;
    }
    if (!current(v, &it)) return;
    if ((command == COPY_THREAD_NAME && v->threads) || command == COPY_MODULE || command == COPY_FUNCTION || command == COPY_OFFSET) {
        int col = command == COPY_MODULE ? MODULE : command == COPY_FUNCTION ? FUNCTION : command == COPY_OFFSET ? OFFSET : NAME;
        char *name = NULL;
        gtk_tree_model_get(model, &it, col, &name, -1);
        if (name && *name) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), name, -1);
        g_free(name);
        return;
    }
    if (command == OPEN_SOURCE) {
        char *path;
        guint line;
        gtk_tree_model_get(model, &it, SOURCE_PATH, &path, SOURCE_LINE, &line, -1);
        if (path && line) cx_source_show(v->app, GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(v->tree))), path, line);
        g_free(path);
        return;
    }
    if (command == COPY_SOURCE_PATH || command == COPY_SOURCE_LINE) {
        char *text = source_text(model, &it, command == COPY_SOURCE_LINE);
        if (text) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
        g_free(text);
        return;
    }
    char *pc, *sp, *number;
    guint64 id;
    gboolean readable;
    gtk_tree_model_get(model, &it, PC, &pc, SP, &sp, NUMBER, &number, ID, &id, READABLE, &readable, -1);
    if (command == COPY_RETURN || command == FOLLOW_RETURN) {
        char *ret;
        gtk_tree_model_get(model, &it, RETURN_PC, &ret, -1);
        if (ret && *ret) {
            if (command == COPY_RETURN) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), ret, -1);
            else v->action(v->user, CXDEBUGGER_COMMAND_FOLLOW_DISASM, g_ascii_strtoull(ret, NULL, 16), v->revision);
        }
        g_free(ret);
    } else if (command == COPY_LINE) {
        GString *text = g_string_new(NULL);
        append_line(v, &it, text);
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
        g_string_free(text, TRUE);
    } else if (command == COPY_ID || (readable && (command == COPY_ADDRESS || command == COPY_SP))) {
        const char *text = command == COPY_ID ? number : command == COPY_SP ? sp : pc;
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    } else if (readable && command == COPY_LOCATION) {
        char *location;
        gtk_tree_model_get(model, &it, LOCATION, &location, -1);
        if (location && *location) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), location, -1);
        g_free(location);
    } else if (readable && (command == FOLLOW_SP_HEX || command == SHOW_SP_MAP)) {
        v->action(v->user, command == FOLLOW_SP_HEX ? CXDEBUGGER_COMMAND_FOLLOW_HEX : CXDEBUGGER_COMMAND_SHOW_MAP,
                  g_ascii_strtoull(sp, NULL, 16), v->revision);
    } else if (readable && command == COPY_RELATIVE) {
        if (!cx_copy_module_offset(v->worker, g_ascii_strtoull(pc, NULL, 16)))
            gtk_label_set_text(GTK_LABEL(v->status), TR("No module contains this address."));
    } else if (readable && command >= 0) {
        guint64 value = command == CXDEBUGGER_COMMAND_SELECT_THREAD ? id :
                        g_ascii_strtoull(command == CXDEBUGGER_COMMAND_FOLLOW_STACK ? sp : pc, NULL, 16);
        if (command != CXDEBUGGER_COMMAND_SHOW_MODULE || cxdebugger_worker_has_module(v->worker, value))
            v->action(v->user, command, value, v->revision);
    }
    g_free(pc);
    g_free(sp);
    g_free(number);
}

static void activate(GtkWidget *item, ContextView *v)
{
    perform(v, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "command")));
}

static void add_item(ContextView *v, const char *label, int command, gboolean enabled)
{
    GtkWidget *item = gtk_menu_item_new_with_label(TR(label));
    cx_follow_hint(item, command);
    if (command == COPY_LINE) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK);
    if (command == COPY_VISIBLE) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    gtk_widget_set_sensitive(item, enabled);
    g_object_set_data(G_OBJECT(item), "command", GINT_TO_POINTER(command));
    g_signal_connect(item, "activate", G_CALLBACK(activate), v);
    gtk_menu_shell_append(GTK_MENU_SHELL(v->menu), item);
}

static gboolean show_menu(ContextView *v, GdkEventButton *button)
{
    GtkTreeIter it;
    if (!v->stopped || !current(v, &it)) return FALSE;
    gboolean readable;
    char *location, *ret;
    gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, READABLE, &readable, LOCATION, &location, RETURN_PC, &ret, -1);
    gboolean has_return = ret && *ret;
    g_free(ret);
    gboolean has_location = readable && location && *location;
    g_free(location);
    if (v->menu) gtk_widget_destroy(v->menu);
    v->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(v->menu), GTK_WIDGET(v->tree), NULL);
    g_signal_connect(v->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &v->menu);
    g_signal_connect(v->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    guint source_line;
    gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, SOURCE_LINE, &source_line, -1);
    add_item(v, "Open source", OPEN_SOURCE, readable && source_line);
    if (v->threads) add_item(v, "Select thread", CXDEBUGGER_COMMAND_SELECT_THREAD, readable);
    add_item(v, "Follow in Disasm", CXDEBUGGER_COMMAND_FOLLOW_DISASM, readable);
    if (!v->threads) add_item(v, "Follow return in Disasm", FOLLOW_RETURN, has_return);
    add_item(v, "Follow in Hex", CXDEBUGGER_COMMAND_FOLLOW_HEX, readable);
    add_item(v, "Follow in Stack", CXDEBUGGER_COMMAND_FOLLOW_STACK, readable);
    add_item(v, "Follow SP in Hex", FOLLOW_SP_HEX, readable);
#ifdef __linux__
    char *pc = NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, PC, &pc, -1);
    add_item(v, "Show in Modules", CXDEBUGGER_COMMAND_SHOW_MODULE,
             readable && pc && cxdebugger_worker_has_module(v->worker, g_ascii_strtoull(pc, NULL, 16)));
    g_free(pc);
    add_item(v, "Show PC in Memory Map", CXDEBUGGER_COMMAND_SHOW_MAP, readable);
    add_item(v, "Show SP in Memory Map", SHOW_SP_MAP, readable);
#endif
    gtk_menu_shell_append(GTK_MENU_SHELL(v->menu), gtk_separator_menu_item_new());
    if (v->threads) {
        char *name = NULL;
        gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, NAME, &name, -1);
        add_item(v, "Copy TID", COPY_ID, TRUE);
        add_item(v, "Copy thread name", COPY_THREAD_NAME, name && *name);
        g_free(name);
    }
    add_item(v, "Copy stop reason", COPY_STOP, v->update && *v->update->stop_reason);
    add_item(v, "Copy address", COPY_ADDRESS, readable);
    add_item(v, "Copy SP", COPY_SP, readable);
    if (!v->threads) add_item(v, "Copy return address", COPY_RETURN, has_return);
    add_item(v, "Copy symbol / source", COPY_LOCATION, has_location);
    char *module, *function, *offset;
    gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, MODULE, &module, FUNCTION, &function, OFFSET, &offset, -1);
    add_item(v, "Copy module name", COPY_MODULE, readable && module && *module);
    add_item(v, "Copy function", COPY_FUNCTION, readable && function && *function);
    add_item(v, "Copy offset", COPY_OFFSET, readable && offset && *offset);
    g_free(module);
    g_free(function);
    g_free(offset);
    add_item(v, "Copy source path", COPY_SOURCE_PATH, readable && source_line);
    add_item(v, "Copy source location", COPY_SOURCE_LINE, readable && source_line);
    add_item(v, "Copy module + offset", COPY_RELATIVE, readable && !v->update->contexts.managed);
    add_item(v, "Copy row", COPY_LINE, TRUE);
    add_item(v, "Copy visible rows", COPY_VISIBLE, TRUE);
    cx_present_menu(v->tree, v->menu, button);
    return TRUE;
}

static gboolean click(GtkWidget *tree, GdkEventButton *event, ContextView *v)
{
    (void)tree;
    if (event->button != 3 || event->type != GDK_BUTTON_PRESS) return FALSE;
    GtkTreePath *path;
    if (!gtk_tree_view_get_path_at_pos(v->tree, event->x, event->y, &path, NULL, NULL, NULL)) return FALSE;
    gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return show_menu(v, event);
}

static gboolean popup(GtkWidget *tree, ContextView *v)
{
    (void)tree;
    return show_menu(v, NULL);
}

/* The event thread may be hidden by a filter or absent from the
 * captured thread list. Only use readable records from this stop. */
static guint64 event_target(ContextView *v)
{
    if (!v->stopped || !v->update || v->revision != v->update->snapshot_revision) return 0;
    return cx_event_thread_target(&v->update->contexts, v->update->snapshot.tid);
}

static void open_source(GtkButton *button, ContextView *v)
{
    (void)button;
    perform(v, OPEN_SOURCE);
}

static void select_event(GtkButton *button, ContextView *v)
{
    (void)button;
    guint64 tid = event_target(v);
    if (tid) v->action(v->user, CXDEBUGGER_COMMAND_SELECT_THREAD, tid, v->revision);
}

static gboolean cycle_thread(ContextView *v, GdkEventKey *key)
{
    if ((key->state & gtk_accelerator_get_default_mod_mask()) != GDK_CONTROL_MASK) return FALSE;
    guint navigation = xxwidgets_gtk_navigation_key(key->keyval);
    gboolean prev = navigation == GDK_KEY_Page_Up;
    if (!prev && navigation != GDK_KEY_Page_Down) return FALSE;
    if (v->stopped && v->update && v->revision == v->update->snapshot_revision && v->update->snapshot.valid) {
        const cx_thread_record *t = cx_adjacent_thread(&v->update->contexts, v->update->snapshot.tid, prev);
        if (t) v->action(v->user, CXDEBUGGER_COMMAND_SELECT_THREAD, t->tid, v->revision);
    }
    return TRUE;
}

static gboolean tree_key(GtkWidget *widget, GdkEventKey *key, ContextView *v)
{
    (void)widget;
    if (cycle_thread(v, key)) return TRUE;
    int command = cx_follow_key(key);
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    if ((mods == GDK_CONTROL_MASK || mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) && cx_dialog_key(key) == GDK_KEY_c)
        command = mods == GDK_CONTROL_MASK ? COPY_LINE : COPY_VISIBLE;
    if (!command) return FALSE;
    perform(v, command);
    return TRUE;
}

static gboolean key(GtkWidget *w, GdkEventKey *event, ContextView *v)
{
    if (cycle_thread(v, event)) return TRUE;
    if (cx_filter_key(event, v->query, v->query)) return TRUE;
    if (!(event->state & gtk_accelerator_get_default_mod_mask()) &&
        gtk_window_get_focus(GTK_WINDOW(w)) == v->query) {
        if (cx_filter_result_key(event)) {
            GtkTreeIter it;
            if (current(v, &it) || gtk_tree_model_get_iter_first(GTK_TREE_MODEL(v->store), &it)) {
                GtkTreePath *path = gtk_tree_model_get_path(GTK_TREE_MODEL(v->store), &it);
                gtk_widget_grab_focus(GTK_WIDGET(v->tree));
                gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
                gtk_tree_path_free(path);
            }
            return TRUE;
        }
    }
    if ((event->state & gtk_accelerator_get_default_mod_mask()) != GDK_CONTROL_MASK) return FALSE;
    guint letter = cx_dialog_key(event);
    if (letter == GDK_KEY_e) select_event(NULL, v);
    else if (letter == GDK_KEY_o) perform(v, OPEN_SOURCE);
    else if (letter == GDK_KEY_c && gtk_widget_has_focus(GTK_WIDGET(v->tree))) perform(v, COPY_LINE);
    else return FALSE;
    return TRUE;
}

static void open_row(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, ContextView *v)
{
    (void)column;
    gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    perform(v, v->threads ? CXDEBUGGER_COMMAND_SELECT_THREAD : CXDEBUGGER_COMMAND_FOLLOW_DISASM);
}

static void fill(ContextView *v)
{
    if (v->menu) gtk_widget_destroy(v->menu);
    GtkTreeIter selected, preferred;
    guint64 previous = 0;
    gboolean same_stop = v->update && v->stopped && v->displayed_stop == v->update->stop_revision &&
                         v->displayed_tid == v->update->snapshot.tid;
    gboolean keep = same_stop && !v->has_hidden_row && current(v, &selected);
    if (keep) gtk_tree_model_get(GTK_TREE_MODEL(v->store), &selected, ID, &previous, -1);
    else if (same_stop && v->has_hidden_row) {
        previous = v->hidden_id;
        keep = TRUE;
    }
    v->has_hidden_row = FALSE;
    gtk_list_store_clear(v->store);
    gtk_widget_set_sensitive(v->event_thread, event_target(v) != 0);
    if (!v->update || !v->stopped) {
        gtk_widget_set_sensitive(v->csv, FALSE);
        gtk_label_set_text(GTK_LABEL(v->reason), "");
        gtk_widget_set_tooltip_text(v->status, NULL);
        gtk_label_set_text(GTK_LABEL(v->status), v->has_target ? TR("Pause the target to inspect its context.")
                                                              : TR("No active debug session."));
        return;
    }
    v->displayed_stop = v->update->stop_revision;
    v->displayed_tid = v->update->snapshot.tid;
    gboolean have_preferred = FALSE, active_visible = FALSE;
    const cx_contexts *c = &v->update->contexts;
    char reason[320] = "";
    if (*v->update->stop_reason)
        g_snprintf(reason, sizeof(reason), "%s  %s   •   %s %" G_GUINT64_FORMAT, TR("Stop reason"),
                   v->update->stop_reason, TR("Event TID"), (guint64)c->event_tid);
    gtk_label_set_text(GTK_LABEL(v->reason), reason);
    cx_address_filter filter = {0};
    const char *query = gtk_entry_get_text(GTK_ENTRY(v->query));
    gboolean match_path = strchr(query, '/') != NULL;
    cx_filter_set(&filter, query, FALSE, FALSE);
    size_t count = v->threads ? c->thread_count : c->depth;
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&v->update->snapshot.target.cpu);
    int digits = profile && profile->address_size ? (int)(2 * profile->address_size) : 16;
    for (size_t i = 0; i < count; ++i) {
        const cx_thread_record *t = &c->threads[i];
        const cx_frame_record *f = &c->frames[i];
        guint64 id = v->threads ? t->tid : i;
        gboolean active = v->threads ? id == v->update->snapshot.tid : i == 0;
        gboolean readable = !v->threads || t->readable;
        gboolean event = v->threads && id == c->event_tid;
        char pc[32], sp[32] = "", number[32];
        g_snprintf(number, sizeof(number), "%" G_GUINT64_FORMAT, id);
        if (readable) g_snprintf(pc, sizeof(pc), "0x%0*" G_GINT64_MODIFIER "X", digits, (guint64)(v->threads ? t->pc : f->pc));
        else g_strlcpy(pc, "—", sizeof(pc));
        if (readable) g_snprintf(sp, sizeof(sp), "0x%0*" G_GINT64_MODIFIER "X", digits, (guint64)(v->threads ? t->sp : f->sp));
        else g_strlcpy(sp, "—", sizeof(sp));
        const char *state = event && v->update->stop_kind == XXDEBUG_EVENT_THREAD_EXITED ? TR("Exiting / event") :
                            !readable ? TR("Unavailable") : active && event ? TR("Selected / event") :
                            active ? TR("Selected") : event ? TR("Event thread") : TR("Paused");
        char *name = g_utf8_make_valid(v->threads ? t->name : "", -1);
        char *location = g_utf8_make_valid(v->threads ? t->location : f->location, -1);
        /* Resolve returns in unwind order before the table filters or sorts. */
        char ret[32] = "";
        if (!v->threads && !c->managed && i + 1 < count)
            g_snprintf(ret, sizeof(ret), "0x%0*" G_GINT64_MODIFIER "X", digits, (guint64)c->frames[i + 1].pc);
        const cx_location_detail *d = v->threads ? &t->detail : &f->detail;
        char *module = g_utf8_make_valid(d->module, -1);
        char *function = g_utf8_make_valid(d->function, -1);
        char *source = g_utf8_make_valid(d->source, -1);
        const char *path = cx_context_source(c, d);
        char *full = match_path && path ? g_filename_display_name(path) : NULL;
        char compact[96] = "";
        if (readable) g_snprintf(compact, sizeof(compact), "0x%" G_GINT64_MODIFIER "X 0x%" G_GINT64_MODIFIER "X",
                                 (guint64)(v->threads ? t->pc : f->pc), (guint64)(v->threads ? t->sp : f->sp));
        char tag[40];
        g_snprintf(tag, sizeof(tag), "%s%s", v->threads ? "TID " : "#", number);
        char *line = g_strjoin(" ", tag, name, v->threads ? state : "", pc, sp, compact, location, ret,
                               module, function, source, full ? full : "", d->offset, event ? v->update->stop_reason : "", NULL);
        char *folded = g_utf8_casefold(line, -1);
        if (cx_filter_text(&filter, folded)) {
            if (active) active_visible = TRUE;
            GtkTreeIter it;
            gtk_list_store_insert_with_values(v->store, &it, -1, NUMBER, number, NAME, name, STATE, state, PC, pc,
                                              SP, sp, LOCATION, location, RETURN_PC, ret, ID, id, READABLE, readable,
                                              MODULE, module, FUNCTION, function, OFFSET, d->offset, SOURCE, source,
                                              SOURCE_PATH, path, SOURCE_LINE, path ? d->source_line : 0u, -1);
            /* Restore the keyboard cursor together with the selection. */
            if ((keep && id == previous) || (active && !have_preferred)) {
                preferred = it;
                have_preferred = TRUE;
            }
        }
        g_free(module);
        g_free(function);
        g_free(full);
        g_free(source);
        g_free(folded);
        g_free(line);
        g_free(location);
        g_free(name);
    }
    g_strfreev(filter.words);
    int visible = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(v->store), NULL);
    if (keep && count && !visible) {
        v->hidden_id = previous;
        v->has_hidden_row = TRUE;
    } else if (v->threads && count && !active_visible && visible <= 1 &&
               (!same_stop || (keep && previous == v->displayed_tid))) {
        /* Ctrl+E and thread cycling can select a TID outside the filter.
         * The lone visible result is selected for keyboard access only.
         * Return to the inspected thread when it becomes visible again. */
        v->hidden_id = v->displayed_tid;
        v->has_hidden_row = TRUE;
    }
    gtk_widget_set_sensitive(v->csv, visible > 0);
    if (have_preferred || (visible == 1 && gtk_tree_model_get_iter_first(GTK_TREE_MODEL(v->store), &preferred))) {
        GtkTreePath *path = gtk_tree_model_get_path(GTK_TREE_MODEL(v->store), &preferred);
        gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
    /* Keyboard focus can move to a different row without changing the
     * inspected thread. Resolve the name from the unfiltered snapshot. */
    const cx_thread_record *thread = NULL;
    for (size_t i = 0; i < c->thread_count; ++i) {
        if (c->threads[i].tid == v->displayed_tid) {
            thread = &c->threads[i];
            break;
        }
    }
    GString *summary = g_string_new(NULL);
    if (count && !visible) g_string_append_printf(summary, "%s   •   ", TR("No matches"));
    g_string_append_printf(summary, "%s %" G_GUINT64_FORMAT, TR("Selected TID"), v->displayed_tid);
    if (thread && *thread->name) {
        char *name = g_utf8_make_valid(thread->name, -1);
        g_string_append_printf(summary, "  %s", name);
        g_free(name);
    }
    if (!active_visible && (v->threads ? thread != NULL : count > 0))
        g_string_append_printf(summary, "   •   %s", v->threads ? TR("Thread hidden by filter") : TR("Current frame hidden by filter"));
    g_string_append_printf(summary, "   •   %s  %d / %zu",
                           v->threads ? TR("Threads") : c->managed ? TR("Managed frames") : c->cfi ? "DWARF CFI" : TR("Frame pointers"),
                           visible, v->threads ? c->total_threads : count);
    if (!v->threads && c->reason) g_string_append_printf(summary, "   •   %s", TR(c->reason));
    gtk_label_set_text(GTK_LABEL(v->status), summary->str);
    gtk_widget_set_tooltip_text(v->status, summary->str);
    g_string_free(summary, TRUE);
}

void cx_context_update(GtkWidget *dialog, const cxdebugger_worker_update *u)
{
    ContextView *v = g_object_get_data(G_OBJECT(dialog), "context-view");
    gboolean stopped = u->has_target && u->snapshot.valid && !u->ending && !u->tracing && u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED;
    gboolean has_target = !!u->has_target;
    if (v->update && stopped == v->stopped && v->has_target == has_target && v->revision == u->snapshot_revision) return;
    gboolean ended = v->has_target && !has_target;
    v->has_target = has_target;
    v->update = u;
    v->stopped = stopped;
    v->revision = u->snapshot_revision;
    /* A filter for the previous session can hide every new thread or frame.
     * Keep it across steps and resumes within the same session. */
    if (ended && *gtk_entry_get_text(GTK_ENTRY(v->query))) {
        gtk_entry_set_text(GTK_ENTRY(v->query), ""); /* changed calls fill */
        return;
    }
    fill(v);
}

void cx_context_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, int threads, cx_module_action action, void *user)
{
    if (*dialog) { gtk_window_present(GTK_WINDOW(*dialog)); return; }
    ContextView *v = g_new0(ContextView, 1);
    v->threads = threads;
    v->worker = worker;
    v->app = app;
    v->action = action;
    v->user = user;
    *dialog = gtk_dialog_new_with_buttons(TR(threads ? "Threads" : "Call Stack"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                          GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_object_set_data_full(G_OBJECT(*dialog), "context-view", v, g_free);
    g_signal_connect(*dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(*dialog, "response", G_CALLBACK(gtk_widget_destroy), *dialog);
    g_signal_connect(*dialog, "key-press-event", G_CALLBACK(key), v);
    int dialog_width = cx_dialog_default_size(GTK_WINDOW(*dialog), 1060, 480);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(*dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    v->query = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(v->query), TR("Filter rows (Ctrl+F)"));
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    v->csv = cx_csv_button(app, GTK_WINDOW(*dialog), G_CALLBACK(export_context), v);
    gtk_box_pack_start(GTK_BOX(bar), v->query, TRUE, TRUE, 0);
    GtkBox *actions = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8));
    gtk_box_pack_start(GTK_BOX(bar), GTK_WIDGET(actions), FALSE, FALSE, 0);
    v->open_source = gtk_button_new_with_label(TR("Open source"));
    gtk_widget_set_sensitive(v->open_source, FALSE);
    gtk_widget_set_tooltip_text(v->open_source, TR("Open source for the selected row (Ctrl+O)"));
    g_signal_connect(v->open_source, "clicked", G_CALLBACK(open_source), v);
    gtk_box_pack_start(actions, v->open_source, FALSE, FALSE, 0);
    v->event_thread = gtk_button_new_with_label(TR("Event thread"));
    gtk_widget_set_tooltip_text(v->event_thread, TR("Return to the thread that caused the stop (Ctrl+E). Cycle threads with Ctrl+Page Up or Ctrl+Page Down."));
    g_signal_connect(v->event_thread, "clicked", G_CALLBACK(select_event), v);
    gtk_box_pack_start(actions, v->event_thread, FALSE, FALSE, 0);
    gtk_box_pack_start(actions, v->csv, FALSE, FALSE, 0);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    cx_dialog_fit_groups(bar, dialog_width);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    v->store = gtk_list_store_new(COLUMNS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT64, G_TYPE_BOOLEAN,
                                  G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT);
    v->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(GTK_TREE_MODEL(v->store)));
    g_object_unref(v->store);
    gtk_tree_view_set_enable_search(v->tree, FALSE);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(v->tree));
    for (int col = NUMBER; col <= (v->threads ? LOCATION : RETURN_PC); ++col) {
        if (!threads && (col == NAME || col == STATE)) continue;
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        if (col == PC || col == SP || col == RETURN_PC) g_object_set(cell, "family", "monospace", NULL);
        GtkTreeViewColumn *column = gtk_tree_view_column_new_with_attributes(field_title(v, col), cell, "text", col, NULL);
        gtk_tree_view_column_set_resizable(column, TRUE);
        gtk_tree_view_column_set_sort_column_id(column, col == NUMBER ? ID : col);
        gtk_tree_view_append_column(v->tree, column);
    }
    cx_table_layout(v->tree, threads ? "Threads" : "CallStack");
    gtk_box_pack_start(box, details_grid(v), FALSE, FALSE, 0);
    g_signal_connect(gtk_tree_view_get_selection(v->tree), "changed", G_CALLBACK(show_details), v);
    v->reason = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(v->reason), 0);
    gtk_label_set_selectable(GTK_LABEL(v->reason), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(v->reason), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(box, v->reason, FALSE, FALSE, 0);
    v->status = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(v->status), 0);
    gtk_label_set_ellipsize(GTK_LABEL(v->status), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(box, v->status, FALSE, FALSE, 0);
    g_signal_connect_swapped(v->query, "changed", G_CALLBACK(fill), v);
    g_signal_connect(v->tree, "key-press-event", G_CALLBACK(tree_key), v);
    g_signal_connect(v->tree, "row-activated", G_CALLBACK(open_row), v);
    g_signal_connect(v->tree, "button-press-event", G_CALLBACK(click), v);
    g_signal_connect(v->tree, "popup-menu", G_CALLBACK(popup), v);
    gtk_widget_show_all(*dialog);
}
