/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include "follow_key.h"
#include <xxwidgets/xxwidgets_translation.h>
#include "file_chooser_close.h"
#include <string.h>
#include "log_literal.h"
#include <stdlib.h>

enum { NUMBER, SOURCE, MESSAGE, FOLDED, KIND, N_COLUMNS };
typedef struct {
    xxwidgets_app *app;
    cxdebugger_worker *worker;
    GtkWidget *dialog, *query, *kind, *tree, *copy, *save, *clear, *status;
    GtkListStore *rows;
    GtkTreeModel *filtered;
    guint64 first, next, revision;
    gboolean stopped, by_address;
    guint64 address;
    const cxdebugger_snapshot *snapshot;
    GtkWidget *menu;
    cx_module_action action;
    cx_bp_submit submit;
    const cxdebugger_worker_update *update;
    void *user;
} Log;

#define TR(s) xxwidgets_app_gettext(log->app, s)

static gboolean scan_addresses(const char *text, GPtrArray *result, guint64 wanted)
{
    const char *cursor = text, *p;
    uint64_t value;
    while ((p = cx_log_next_literal(text, &cursor, &value))) {
        if (!result) {
            if (value == wanted) return TRUE;
            continue;
        }
        guint i = 0;
        while (i < result->len && g_ascii_strtoull(g_ptr_array_index(result, i), NULL, 16) != value) ++i;
        if (i == result->len) g_ptr_array_add(result, g_strndup(p, cursor - p));
    }
    return FALSE;
}

GPtrArray *cx_log_addresses(const char *text)
{
    GPtrArray *result = g_ptr_array_new_with_free_func(g_free);
    scan_addresses(text, result, 0);
    return result;
}

static gboolean matches(GtkTreeModel *model, GtkTreeIter *iter, gpointer data)
{
    Log *log = data;
    int filter = gtk_combo_box_get_active(GTK_COMBO_BOX(log->kind)), kind;
    gtk_tree_model_get(model, iter, KIND, &kind, -1);
    if (filter > 0 && filter != kind) return FALSE;
    const char *needle = g_object_get_data(G_OBJECT(log->query), "needle");
    if (!log->by_address && (!needle || !*needle)) return TRUE;
    char *text;
    gtk_tree_model_get(model, iter, FOLDED, &text, -1);
    gboolean found = strstr(text, needle) != NULL && (!log->by_address || scan_addresses(text, NULL, log->address));
    g_free(text);
    return found;
}

static void refresh(Log *log)
{
    int count = gtk_tree_model_iter_n_children(log->filtered, NULL);
    int total = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(log->rows), NULL);
    char text[128];
    g_snprintf(text, sizeof(text), "%s  %d / %d", total && !count ? TR("No matches") : TR("Visible rows"), count, total);
    gtk_label_set_text(GTK_LABEL(log->status), text);
    gtk_widget_set_sensitive(log->copy, count > 0);
    gtk_widget_set_sensitive(log->save, count > 0);
    gtk_widget_set_sensitive(log->clear, total > 0);
}

static void refilter(Log *log)
{
    if (log->menu) gtk_widget_destroy(log->menu);
    char *needle = g_utf8_casefold(gtk_entry_get_text(GTK_ENTRY(log->query)), -1);
    /* An initial @hex token restricts the existing substring search.
     * Keep non-numeric @words searchable as ordinary log text. */
    log->by_address = FALSE;
    if (*needle == '@') {
        char *digits = needle + 1;
        if (g_str_has_prefix(digits, "0x")) digits += 2;
        size_t n = strspn(digits, "0123456789abcdef");
        if (n && n <= 16 && (!digits[n] || g_ascii_isspace(digits[n]))) {
            log->address = g_ascii_strtoull(digits, NULL, 16);
            log->by_address = TRUE;
            char *tail = g_strchug(digits + n);
            memmove(needle, tail, strlen(tail) + 1);
        }
    }
    g_object_set_data_full(G_OBJECT(log->query), "needle", needle, g_free);
    gtk_tree_model_filter_refilter(GTK_TREE_MODEL_FILTER(log->filtered));
    refresh(log);
}

void cx_log_update(GtkWidget *dialog, const cxdebugger_worker_update *u)
{
    Log *log = g_object_get_data(G_OBJECT(dialog), "log");
    gboolean stopped = u->has_target && !u->tracing && !u->ending && u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED;
    if (log->menu && (log->revision != u->snapshot_revision || log->stopped != stopped || u->log_first != log->first))
        gtk_widget_destroy(log->menu);
    log->update = u;
    log->snapshot = &u->snapshot;
    log->revision = u->snapshot_revision;
    log->stopped = stopped;
    if (log->next == u->log_next) return;
    GtkTreeIter it;
    GtkTreeModel *model = GTK_TREE_MODEL(log->rows);
    if (log->next <= u->log_first) gtk_list_store_clear(log->rows);
    else for (guint64 i = log->first; i < u->log_first && gtk_tree_model_get_iter_first(model, &it); ++i)
        gtk_list_store_remove(log->rows, &it);

    const char *p = u->session_log, *end;
    guint64 index = u->log_first;
    while ((end = strchr(p, '\n'))) {
        if (index >= log->next) {
            int kind = *p == '#' ? 1 : 2;
            const char *source = kind == 1 ? TR("Logpoint") : TR("Event");
            char *message = g_utf8_make_valid(p, end - p);
            char *folded = g_utf8_casefold(message, -1);
            gtk_list_store_insert_with_values(log->rows, &it, -1, NUMBER, index, SOURCE, source,
                                              MESSAGE, message, FOLDED, folded, KIND, kind, -1);
            g_free(folded);
            g_free(message);
        }
        ++index;
        p = end + 1;
    }
    log->first = u->log_first;
    log->next = u->log_next;
    refresh(log);
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(log->tree));
    int count = gtk_tree_model_iter_n_children(log->filtered, NULL);
    if (count && !gtk_tree_selection_count_selected_rows(selection)) {
        GtkTreePath *path = gtk_tree_path_new_from_indices(count - 1, -1);
        gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(log->tree), path, NULL, FALSE, 0, 0);
        gtk_tree_path_free(path);
    }
}

static char *export_rows(Log *log, gboolean selection_only)
{
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(log->tree));
    gboolean selected = selection_only && gtk_tree_selection_count_selected_rows(selection);
    GtkTreeIter it;
    GString *text = g_string_new(NULL);
    for (gboolean valid = gtk_tree_model_get_iter_first(log->filtered, &it); valid;
         valid = gtk_tree_model_iter_next(log->filtered, &it)) {
        if (selected && !gtk_tree_selection_iter_is_selected(selection, &it)) continue;
        char *source, *message;
        guint64 number;
        gtk_tree_model_get(log->filtered, &it, NUMBER, &number, SOURCE, &source, MESSAGE, &message, -1);
        g_string_append_printf(text, "%" G_GUINT64_FORMAT "\t%s\t%s\n", number, source, message);
        g_free(source);
        g_free(message);
    }
    return g_string_free(text, FALSE);
}

static void copy_messages(Log *log, gboolean selection_only)
{
    char *text = export_rows(log, selection_only);
    if (*text) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    g_free(text);
}

static void copy_rows(Log *log)
{
    copy_messages(log, TRUE);
}

static void copy_visible(Log *log)
{
    copy_messages(log, FALSE);
}

static void clear_rows(Log *log)
{
    cxdebugger_worker_command cmd = {.kind = CXDEBUGGER_COMMAND_CLEAR_LOG};
    uint64_t id;
    if (cxdebugger_worker_submit(log->worker, &cmd, &id) != XXWIDGETS_OK)
        gtk_label_set_text(GTK_LABEL(log->status), TR("Could not clear log"));
}

static void saved(GtkDialog *dialog, gint response, Log *log)
{
    if (response == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        const char *text = g_object_get_data(G_OBJECT(dialog), "contents");
        GError *error = NULL;
        if (!path || !g_file_set_contents(path, text, -1, &error)) {
            gtk_label_set_text(GTK_LABEL(log->status), error ? error->message : TR("Could not save log"));
            g_clear_error(&error);
        } else gtk_label_set_text(GTK_LABEL(log->status), TR("Log saved"));
        g_free(path);
    }
    cx_close_file_chooser(dialog, log);
}

static void save_rows(Log *log)
{
    GtkWidget *file = gtk_file_chooser_dialog_new(TR("Save log"), GTK_WINDOW(log->dialog), GTK_FILE_CHOOSER_ACTION_SAVE,
                                                 TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Save"), GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(file), TRUE);
    gtk_window_set_modal(GTK_WINDOW(file), TRUE);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(file), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(file), "CXDebugger.log");
    g_object_set_data_full(G_OBJECT(file), "contents", export_rows(log, FALSE), g_free);
    g_signal_connect(file, "response", G_CALLBACK(saved), log);
    gtk_widget_show(file);
}

static void activate_item(GtkMenuItem *item, Log *log)
{
    const char *text = g_object_get_data(G_OBJECT(item), "text");
    int command = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "command"));
    if (!command) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    else if (log->stopped) {
        guint64 target = g_ascii_strtoull(text, NULL, 16);
        if (command == CXDEBUGGER_COMMAND_BP_EDIT || command == CXDEBUGGER_COMMAND_BP_ENABLE || command == CXDEBUGGER_COMMAND_BP_DISABLE) {
            const xxwidgets_debugger_session_breakpoint *bp = cx_execution_bp(log->snapshot, target);
            if (!bp || (command == CXDEBUGGER_COMMAND_BP_ENABLE && bp->enabled) ||
                (command == CXDEBUGGER_COMMAND_BP_DISABLE && !bp->enabled)) return;
            target = bp->id;
        }
        log->action(log->user, command, target, log->revision);
    }
}

static GtkWidget *add_item(Log *log, GtkWidget *menu, const char *title, const char *text, int command)
{
    GtkWidget *item = gtk_menu_item_new_with_label(title);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    if (text) {
        g_object_set_data_full(G_OBJECT(item), "text", g_strdup(text), g_free);
        g_object_set_data(G_OBJECT(item), "command", GINT_TO_POINTER(command));
        g_signal_connect(item, "activate", G_CALLBACK(activate_item), log);
    }
    return item;
}

static void address_item(Log *log, const char *title, GPtrArray *values, int command, gboolean force_submenu)
{
    GtkWidget *item = add_item(log, log->menu, TR(title),
                               values->len == 1 && !force_submenu ? g_ptr_array_index(values, 0) : NULL, command);
    cx_follow_hint(item, command);
    gtk_widget_set_sensitive(item, values->len && (!command || log->stopped));
    if (values->len > 1 || (force_submenu && values->len)) {
        GtkWidget *submenu = gtk_menu_new();
        gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), submenu);
        for (guint i = 0; i < values->len; ++i) {
            const char *address = g_ptr_array_index(values, i);
            add_item(log, submenu, address, address, command);
        }
    }
}

static void breakpoint_items(Log *log, GPtrArray *values)
{
    const cxdebugger_snapshot *s = log->snapshot;
    gboolean ready = log->stopped && s->valid && s->breakpoint_status == XXWIDGETS_OK;
    GPtrArray *set = g_ptr_array_new(), *existing = g_ptr_array_new();
    GPtrArray *enable = g_ptr_array_new(), *disable = g_ptr_array_new();
    for (guint i = 0; ready && i < values->len; ++i) {
        char *text = g_ptr_array_index(values, i);
        guint64 address = g_ascii_strtoull(text, NULL, 16);
        const xxwidgets_debugger_session_breakpoint *bp = cx_execution_bp(s, address);
        if (bp) {
            g_ptr_array_add(existing, text);
            g_ptr_array_add(bp->enabled ? disable : enable, text);
        } else g_ptr_array_add(set, text);
    }
    gboolean multi = values->len > 1;
    if (set->len || !existing->len)
        address_item(log, "Set breakpoint", set, CXDEBUGGER_COMMAND_BREAKPOINT, multi);
    if (set->len) {
        address_item(log, "Set conditional breakpoint...", set, CXDEBUGGER_COMMAND_BP_NEW_CONDITION, multi);
        address_item(log, "Set logpoint...", set, CXDEBUGGER_COMMAND_BP_NEW_LOG, multi);
    }
    if (existing->len) {
        address_item(log, "Edit breakpoint...", existing, CXDEBUGGER_COMMAND_BP_EDIT, multi);
        address_item(log, "Enable breakpoint", enable, CXDEBUGGER_COMMAND_BP_ENABLE, multi);
        address_item(log, "Disable breakpoint", disable, CXDEBUGGER_COMMAND_BP_DISABLE, multi);
        address_item(log, "Remove breakpoint", existing, CXDEBUGGER_COMMAND_REMOVE_EXEC_BP, multi);
    }
    g_ptr_array_free(set, TRUE);
    g_ptr_array_free(existing, TRUE);
    g_ptr_array_free(enable, TRUE);
    g_ptr_array_free(disable, TRUE);
}

typedef struct {
    guint64 address, id, revision;
    unsigned access, size;
    cxdebugger_command_kind kind;
} WatchAction;

static void change_watch(GtkMenuItem *item, Log *log)
{
    const WatchAction *a = g_object_get_data(G_OBJECT(item), "watch");
    if (!log->stopped || a->revision != log->revision) return;
    if (a->id) {
        /* Several watchpoints can share an address, including with a code breakpoint. */
        log->action(log->user, a->kind, a->id, a->revision);
        return;
    }
    cxdebugger_worker_command cmd = {0};
    cmd.kind = a->kind;
    cmd.module_revision = a->revision;
    cmd.address = a->address;
    cmd.breakpoint_type = XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE;
    cmd.breakpoint_access = a->access;
    cmd.breakpoint_size = a->size;
    if (!log->submit(log->user, &cmd)) gtk_label_set_text(GTK_LABEL(log->status), TR("Cannot submit breakpoint changes."));
}

static GtkWidget *watch_item(Log *log, GtkWidget *menu, const char *label, WatchAction action)
{
    GtkWidget *item = add_item(log, menu, label, NULL, 0);
    WatchAction *copy = g_new(WatchAction, 1);
    *copy = action;
    g_object_set_data_full(G_OBJECT(item), "watch", copy, g_free);
    g_signal_connect(item, "activate", G_CALLBACK(change_watch), log);
    return item;
}

static GtkWidget *submenu(Log *log, GtkWidget *menu, const char *label)
{
    GtkWidget *item = add_item(log, menu, label, NULL, 0);
    GtkWidget *sub = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), sub);
    return sub;
}

static void watch_items(Log *log, GPtrArray *values)
{
    const char *modes[] = {NULL, TR("Read"), TR("Write"), TR("Read-write")};
    const char *widths[] = {TR("1 byte"), TR("2 bytes"), TR("4 bytes"), TR("8 bytes")};
    const char *labels[] = {TR("Set hardware watchpoint"), TR("Set conditional hardware watchpoint..."),
                            TR("Set hardware logpoint...")};
    const cxdebugger_command_kind kinds[] = {CXDEBUGGER_COMMAND_WATCH_ADD, CXDEBUGGER_COMMAND_BP_NEW_CONDITION,
                                             CXDEBUGGER_COMMAND_BP_NEW_LOG};
    GtkWidget *choices[G_N_ELEMENTS(kinds)];
    size_t count = 0;
    gboolean ready = log->stopped && values->len && log->snapshot->valid;
    cx_breakpoint_row *rows = ready ? cxdebugger_worker_breakpoints(log->worker, &count) : NULL;
    ready = ready && count == log->update->breakpoint_count;
    for (guint j = 0; j < G_N_ELEMENTS(kinds); ++j) {
        GtkWidget *set = add_item(log, log->menu, labels[j], NULL, 0);
        gtk_widget_set_sensitive(set, ready);
        if (ready) {
            choices[j] = gtk_menu_new();
            gtk_menu_item_set_submenu(GTK_MENU_ITEM(set), choices[j]);
        }
    }
    if (!ready) {
        free(rows);
        return;
    }
    const char *titles[] = {TR("Edit hardware watchpoint..."), TR("Enable hardware watchpoint"),
                            TR("Disable hardware watchpoint"), TR("Remove hardware watchpoint")};
    const cxdebugger_command_kind actions[] = {CXDEBUGGER_COMMAND_BP_EDIT, CXDEBUGGER_COMMAND_BP_ENABLE,
                                               CXDEBUGGER_COMMAND_BP_DISABLE, CXDEBUGGER_COMMAND_BP_DELETE};
    GtkWidget *parents[G_N_ELEMENTS(actions)] = {0}, *menus[G_N_ELEMENTS(actions)] = {0};
    for (guint i = 0; i < values->len; ++i) {
        const char *text = g_ptr_array_index(values, i);
        guint64 address = g_ascii_strtoull(text, NULL, 16);
        unsigned existing[4] = {0};
        for (size_t j = 0; j < count; ++j) {
            const xxwidgets_debugger_breakpoint_info *info = &rows[j].info;
            const xxwidgets_debugger_breakpoint_spec *s = &info->spec;
            if (s->address != address || s->type != XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE ||
                s->access < XXWIDGETS_DEBUGGER_BREAKPOINT_READ || s->access > XXWIDGETS_DEBUGGER_BREAKPOINT_READ_WRITE) continue;
            existing[s->access] |= s->size;
            char *label = g_strdup_printf("%s  ·  %s  ·  %u B  ·  #%" G_GUINT64_FORMAT "%s%s", text, modes[s->access],
                                          s->size, (guint64)info->id, info->enabled ? "" : "  ·  ", info->enabled ? "" : TR("Disabled"));
            for (guint k = 0; k < G_N_ELEMENTS(actions); ++k) {
                if (!parents[k]) {
                    parents[k] = add_item(log, log->menu, titles[k], NULL, 0);
                    gtk_widget_set_sensitive(parents[k], FALSE);
                }
                if ((actions[k] == CXDEBUGGER_COMMAND_BP_ENABLE && info->enabled) ||
                    (actions[k] == CXDEBUGGER_COMMAND_BP_DISABLE && !info->enabled)) continue;
                if (!menus[k]) {
                    menus[k] = gtk_menu_new();
                    gtk_menu_item_set_submenu(GTK_MENU_ITEM(parents[k]), menus[k]);
                    gtk_widget_set_sensitive(parents[k], TRUE);
                }
                watch_item(log, menus[k], label, (WatchAction){.id = info->id, .revision = log->revision, .kind = actions[k]});
            }
            g_free(label);
        }
        for (guint j = 0; j < G_N_ELEMENTS(kinds); ++j) {
            GtkWidget *target = values->len == 1 ? choices[j] : submenu(log, choices[j], text);
            for (unsigned mode = 1; mode <= 3; ++mode) {
                const xxwidgets_debugger_breakpoint_support *support =
                    &log->update->breakpoint_support[XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE][mode];
                GtkWidget *access = add_item(log, target, modes[mode], NULL, 0);
                if (!support->sizes) {
                    gtk_widget_set_sensitive(access, FALSE);
                    gtk_widget_set_tooltip_text(access, TR("This target does not support this access mode."));
                    continue;
                }
                GtkWidget *sizes = gtk_menu_new();
                gtk_menu_item_set_submenu(GTK_MENU_ITEM(access), sizes);
                for (unsigned k = 0; k < G_N_ELEMENTS(widths); ++k) {
                    unsigned size = 1u << k;
                    if (!(support->sizes & size)) continue;
                    GtkWidget *width = watch_item(log, sizes, widths[k], (WatchAction){.address = address, .revision = log->revision,
                        .access = mode, .size = size, .kind = kinds[j]});
                    gtk_widget_set_sensitive(width, !(existing[mode] & size) && (!support->aligned || address % size == 0) &&
                                             address <= UINT64_MAX - (size - 1));
                }
            }
        }
    }
    free(rows);
}

static gboolean show_menu(Log *log, GdkEventButton *event)
{
    GtkTreeView *tree = GTK_TREE_VIEW(log->tree);
    GtkTreePath *path = NULL;
    if (event) {
        if (!gtk_tree_view_get_path_at_pos(tree, event->x, event->y, &path, NULL, NULL, NULL)) return TRUE;
        gtk_widget_grab_focus(log->tree);
        /* Moving the cursor collapses a multi-selection. Row-specific
         * commands still use the clicked path, not the keyboard cursor. */
        GtkTreeSelection *selection = gtk_tree_view_get_selection(tree);
        if (!gtk_tree_selection_path_is_selected(selection, path) ||
            gtk_tree_selection_count_selected_rows(selection) == 1)
            gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    } else gtk_tree_view_get_cursor(tree, &path, NULL);
    if (!path) return FALSE;
    GtkTreeIter it;
    gboolean valid = gtk_tree_model_get_iter(log->filtered, &it, path);
    gtk_tree_path_free(path);
    if (!valid) return FALSE;
    char *message;
    gtk_tree_model_get(log->filtered, &it, MESSAGE, &message, -1);
    GPtrArray *values = cx_log_addresses(message);
    if (log->menu) gtk_widget_destroy(log->menu);
    log->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(log->menu), log->tree, NULL);
    g_signal_connect(log->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &log->menu);
    g_signal_connect(log->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    address_item(log, "Follow in Hex", values, CXDEBUGGER_COMMAND_FOLLOW_HEX, FALSE);
    address_item(log, "Follow in Stack", values, CXDEBUGGER_COMMAND_FOLLOW_STACK, FALSE);
    address_item(log, "Follow in Disasm", values, CXDEBUGGER_COMMAND_FOLLOW_DISASM, FALSE);
    gtk_menu_shell_append(GTK_MENU_SHELL(log->menu), gtk_separator_menu_item_new());
    breakpoint_items(log, values);
    watch_items(log, values);
    gtk_menu_shell_append(GTK_MENU_SHELL(log->menu), gtk_separator_menu_item_new());
    address_item(log, "Copy address", values, 0, FALSE);
    add_item(log, log->menu, TR("Copy message"), message, 0);
    if (gtk_tree_selection_count_selected_rows(gtk_tree_view_get_selection(tree)) > 1) {
        char *rows = export_rows(log, TRUE);
        GtkWidget *selected = add_item(log, log->menu, TR("Copy selected rows"), rows, 0);
        cx_shortcut_hint(selected, GDK_KEY_c, GDK_CONTROL_MASK);
        g_free(rows);
    }
    GtkWidget *all = add_item(log, log->menu, TR("Copy visible rows"), NULL, 0);
    cx_shortcut_hint(all, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    g_signal_connect_swapped(all, "activate", G_CALLBACK(copy_visible), log);
    g_ptr_array_free(values, TRUE);
    g_free(message);
    cx_present_menu(tree, log->menu, event);
    return TRUE;
}

static gboolean mouse_menu(GtkWidget *widget, GdkEventButton *event, Log *log)
{
    return event->button == 3 && event->type == GDK_BUTTON_PRESS &&
           event->window == gtk_tree_view_get_bin_window(GTK_TREE_VIEW(widget)) && show_menu(log, event);
}

/* Enter in the search field moves to the results without discarding a
 * multi-row selection made for copying. */
static void focus_log_rows(Log *log)
{
    GtkTreeView *tree = GTK_TREE_VIEW(log->tree);
    GtkTreeIter iter;
    if (!gtk_tree_model_get_iter_first(log->filtered, &iter)) return;
    if (!gtk_tree_selection_count_selected_rows(gtk_tree_view_get_selection(tree))) {
        GtkTreePath *path = gtk_tree_model_get_path(log->filtered, &iter);
        gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
    gtk_widget_grab_focus(log->tree);
}

static void follow_log_row(Log *log, GtkTreePath *path, cxdebugger_command_kind command)
{
    GtkTreeIter iter;
    if (!log->stopped || !path || !gtk_tree_model_get_iter(log->filtered, &iter, path)) return;
    char *message;
    gtk_tree_model_get(log->filtered, &iter, MESSAGE, &message, -1);
    /* Preserve all choices in the context menu. A filter disambiguates
     * only the direct keyboard and double-click actions. */
    if (log->by_address) {
        if (scan_addresses(message, NULL, log->address))
            log->action(log->user, command, log->address, log->revision);
    } else {
        GPtrArray *values = cx_log_addresses(message);
        if (values->len == 1) {
            guint64 address = g_ascii_strtoull(g_ptr_array_index(values, 0), NULL, 16);
            log->action(log->user, command, address, log->revision);
        } else if (values->len > 1) {
            gtk_tree_view_set_cursor(GTK_TREE_VIEW(log->tree), path, NULL, FALSE);
            show_menu(log, NULL);
        }
        g_ptr_array_free(values, TRUE);
    }
    g_free(message);
}

static void activate_row(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, Log *log)
{
    (void)tree;
    (void)column;
    follow_log_row(log, path, CXDEBUGGER_COMMAND_FOLLOW_HEX);
}

static gboolean keyboard_menu(GtkWidget *widget, GdkEventKey *key, Log *log)
{
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && cx_dialog_key(key) == GDK_KEY_c) {
        copy_visible(log);
        return TRUE;
    }
    int command = cx_follow_key(key);
    if (command || (!mods && cx_enter_key(key))) {
        GtkTreePath *path = NULL;
        gtk_tree_view_get_cursor(GTK_TREE_VIEW(widget), &path, NULL);
        if (path) {
            follow_log_row(log, path, command ? command : CXDEBUGGER_COMMAND_FOLLOW_HEX);
            gtk_tree_path_free(path);
        }
        return TRUE;
    }
    return cx_context_menu_key(key) &&
           show_menu(log, NULL);
}

static void close_menu(Log *log)
{
    if (log->menu) gtk_widget_destroy(log->menu);
}

static gboolean keys(GtkWidget *widget, GdkEventKey *key, Log *log)
{
    if (cx_filter_list_key(widget, key, log->query)) return TRUE;
    if ((key->state & gtk_accelerator_get_default_mod_mask()) != GDK_CONTROL_MASK) return FALSE;
    switch (cx_dialog_key(key)) {
        case GDK_KEY_c:
            if (gtk_window_get_focus(GTK_WINDOW(widget)) != log->tree) return FALSE;
            copy_rows(log);
            return TRUE;
        case GDK_KEY_s:
            if (gtk_widget_get_sensitive(log->save)) save_rows(log);
            return TRUE;
        default: return FALSE;
    }
}

void cx_log_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cxdebugger_worker *worker, cx_module_action action, cx_bp_submit submit, void *user)
{
    if (*dialog) { gtk_window_present(GTK_WINDOW(*dialog)); return; }
    Log *log = g_new0(Log, 1);
    log->worker = worker;
    log->action = action;
    log->submit = submit;
    log->user = user;
    log->app = app;
    *dialog = log->dialog = gtk_dialog_new_with_buttons(TR("Log"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
        GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_object_set_data_full(G_OBJECT(*dialog), "log", log, g_free);
    g_signal_connect(*dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(*dialog, "response", G_CALLBACK(gtk_widget_destroy), *dialog);
    g_signal_connect(*dialog, "key-press-event", G_CALLBACK(keys), log);
    int dialog_width = cx_dialog_default_size(GTK_WINDOW(*dialog), 930, 430);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(*dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    log->query = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(log->query), TR("Search messages or @address (Ctrl+F)"));
    gtk_box_pack_start(GTK_BOX(bar), log->query, TRUE, TRUE, 0);
    log->kind = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(log->kind), TR("All sources"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(log->kind), TR("Logpoints"));
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(log->kind), TR("Events"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(log->kind), 0);
    log->copy = gtk_button_new_with_label(TR("Copy"));
    log->save = gtk_button_new_with_label(TR("Save..."));
    log->clear = gtk_button_new_with_label(TR("Clear"));
    gtk_widget_set_tooltip_text(log->copy, TR("Copy selected rows or all visible rows"));
    gtk_widget_set_tooltip_text(log->save, TR("Save visible rows (Ctrl+S)"));
    GtkWidget *items[] = {log->kind, log->copy, log->save, log->clear};
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(bar), actions, FALSE, FALSE, 0);
    for (unsigned i = 0; i < G_N_ELEMENTS(items); ++i) gtk_box_pack_start(GTK_BOX(actions), items[i], FALSE, FALSE, 0);
    cx_dialog_fit_groups(bar, dialog_width);
    log->rows = gtk_list_store_new(N_COLUMNS, G_TYPE_UINT64, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT);
    log->filtered = gtk_tree_model_filter_new(GTK_TREE_MODEL(log->rows), NULL);
    gtk_tree_model_filter_set_visible_func(GTK_TREE_MODEL_FILTER(log->filtered), matches, log, NULL);
    log->tree = gtk_tree_view_new_with_model(log->filtered);
    g_object_unref(log->filtered);
    g_object_unref(log->rows);
    g_signal_connect_swapped(*dialog, "destroy", G_CALLBACK(close_menu), log);
    g_signal_connect_swapped(log->query, "activate", G_CALLBACK(focus_log_rows), log);
    g_signal_connect(log->tree, "row-activated", G_CALLBACK(activate_row), log);
    gtk_widget_set_tooltip_text(log->tree, TR("Enter or double-click to follow in Hex. Ctrl+Enter follows in Disasm."));
    g_signal_connect(log->tree, "button-press-event", G_CALLBACK(mouse_menu), log);
    g_signal_connect(log->tree, "key-press-event", G_CALLBACK(keyboard_menu), log);
    gtk_tree_view_set_enable_search(GTK_TREE_VIEW(log->tree), FALSE);
    gtk_tree_selection_set_mode(gtk_tree_view_get_selection(GTK_TREE_VIEW(log->tree)), GTK_SELECTION_MULTIPLE);
    const char *names[] = {"#", TR("Source"), TR("Message")};
    for (int i = 0; i < 3; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        g_object_set(cell, "xpad", 8u, "ypad", 4u, NULL);
        if (i == MESSAGE) g_object_set(cell, "family", "monospace", NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(names[i], cell, "text", i, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(log->tree), col);
    }
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), log->tree);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    log->status = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(log->status), 0);
    gtk_box_pack_start(box, log->status, FALSE, FALSE, 0);
    g_signal_connect_swapped(log->query, "changed", G_CALLBACK(refilter), log);
    g_signal_connect_swapped(log->kind, "changed", G_CALLBACK(refilter), log);
    g_signal_connect_swapped(log->copy, "clicked", G_CALLBACK(copy_rows), log);
    g_signal_connect_swapped(log->save, "clicked", G_CALLBACK(save_rows), log);
    g_signal_connect_swapped(log->clear, "clicked", G_CALLBACK(clear_rows), log);
    refresh(log);
    gtk_widget_show_all(*dialog);
    gtk_widget_grab_focus(log->query);
}
