/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include "follow_key.h"
#include "address_filter.h"
#include "positive_count.h"
#include "table_layout.h"
#include "table_csv.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

enum { STATE, ADDRESS, SYMBOL, TYPE, ACCESS, SIZE, POLICY, HITS, CONDITION, LOG_MESSAGE, ID, PATCH_LOST, COLUMNS };
typedef struct {
    xxwidgets_app *app;
    GtkWidget *menu, *summary, *monitor, *search, *matches, *csv;
    gboolean memory_pages;
    guint64 blocker;
    GtkTreeView *tree;
    GtkListStore *store;
    cx_module_action action;
    cx_bp_submit submit;
    const cxdebugger_worker_update *update;
    cx_breakpoint_row *rows;
    size_t count;
    GtkWidget *editor, *address, *type, *access, *size, *encoding, *policy, *count_entry, *condition, *log_template, *log_view, *log_scroll, *error;
    uint64_t edit_id, pending;
    cxdebugger_command_kind editor_kind;
    gboolean changing;
    void *user;
    uint64_t revision;
    gboolean stopped;
} Breakpoints;
#define TR(s) xxwidgets_app_gettext(b->app, s)

static void dispose(gpointer data)
{
    Breakpoints *b = data;
    if (b->menu) gtk_widget_destroy(b->menu);
    free(b->rows);
    g_free(b);
}

static guint64 selection(Breakpoints *b, gboolean *enabled)
{
    GtkTreeIter it;
    guint64 id = 0;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(b->tree), NULL, &it))
        gtk_tree_model_get(GTK_TREE_MODEL(b->store), &it, ID, &id, STATE, enabled, -1);
    return id;
}

enum { COPY_ADDRESS = -1, COPY_SYMBOL = -2, COPY_ROW = -3, COPY_VISIBLE = -4 };

static void output_breakpoints(Breakpoints *b, int copy);
static const char *types[] = {"Software", "Hardware", "Hidden", "Trace", "Memory"};
static const char *access_names[] = {"Execute", "Read", "Write", "Read-write"};

static const cx_breakpoint_row *find_row(Breakpoints *b, guint64 id)
{
    for (size_t i = 0; i < b->count; ++i)
        if (b->rows[i].info.id == id) return &b->rows[i];
    return NULL;
}

static int choice(GtkWidget *combo)
{
    const char *id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(combo));
    return id ? atoi(id) : -1;
}

static void option(GtkWidget *combo, unsigned value, const char *name)
{
    char id[16];
    g_snprintf(id, sizeof(id), "%u", value);
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(combo), id, name);
}

static void choose(GtkWidget *combo, int value)
{
    char id[16];
    g_snprintf(id, sizeof(id), "%d", value);
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), id)) gtk_combo_box_set_active(GTK_COMBO_BOX(combo), 0);
}

static void update_choices(Breakpoints *b)
{
    if (b->changing) return;
    b->changing = TRUE;
    int type = choice(b->type), access = choice(b->access), size = choice(b->size);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(b->access));
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(b->size));
    if (type >= 0) {
        const xxwidgets_debugger_breakpoint_support *support = b->update->breakpoint_support[type];
        for (int i = 0; i < 4; ++i)
            if (support[i].sizes) option(b->access, i, TR(access_names[i]));
        choose(b->access, access);
        access = choice(b->access);
        if (access >= 0) {
            for (int i = 1; i <= 8; i *= 2) {
                char label[8];
                g_snprintf(label, sizeof(label), "%d", i);
                if (support[access].sizes & i) option(b->size, i, label);
            }
            choose(b->size, size);
        }
    }
    gtk_widget_set_sensitive(b->size, access > 0);
    gtk_widget_set_sensitive(b->encoding, type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE);
    gtk_widget_set_sensitive(b->count_entry, choice(b->policy) == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT);
    b->changing = FALSE;
}

static void response(GtkDialog *dialog, int id, Breakpoints *b)
{
    if (b->pending) return;
    if (id != GTK_RESPONSE_OK) {
        gtk_widget_destroy(GTK_WIDGET(dialog));
        return;
    }
    const cx_breakpoint_row *row = find_row(b, b->edit_id);
    if (!row || !b->stopped) return;
    const char *text = gtk_entry_get_text(GTK_ENTRY(b->address));
    if (!g_ascii_strncasecmp(text, "0x", 2)) text += 2;
    char *end = NULL;
    errno = 0;
    uint64_t address = g_ascii_strtoull(text, &end, 16);
    if (!g_ascii_isxdigit(*text) || errno || *end) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("Enter a hexadecimal address."));
        return;
    }
    int type = choice(b->type), access = choice(b->access), size = choice(b->size);
    if (type < 0 || access < 0 || size < 1) return;
    if (b->update->breakpoint_support[type][access].aligned && address % size) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("Align the address to the selected size."));
        return;
    }
    cxdebugger_worker_command cmd = {0};
    const char *expression = gtk_entry_get_text(GTK_ENTRY(b->condition));
    size_t offset = 0;
    if (xxdebug_validate_condition(expression, &offset) != XXDEBUG_OK) {
        char error[256];
        g_snprintf(error, sizeof(error), "%s %zu", TR("Invalid condition at position"), offset + 1);
        gtk_label_set_text(GTK_LABEL(b->error), error);
        gtk_widget_grab_focus(b->condition);
        gtk_editable_set_position(GTK_EDITABLE(b->condition), (int)offset);
        return;
    }
    g_strlcpy(cmd.condition, expression, sizeof(cmd.condition));
    g_strstrip(cmd.condition);
    const char *message = gtk_entry_get_text(GTK_ENTRY(b->log_template));
    if (xxdebug_validate_log_template(message, &offset) != XXDEBUG_OK) {
        char error[256];
        while (offset && ((unsigned char)message[offset] & 0xc0) == 0x80) --offset;
        int pos = (int)g_utf8_pointer_to_offset(message, message + offset);
        g_snprintf(error, sizeof(error), "%s %d", TR("Invalid log message at position"), pos + 1);
        gtk_label_set_text(GTK_LABEL(b->error), error);
        gtk_widget_grab_focus(b->log_template);
        gtk_editable_set_position(GTK_EDITABLE(b->log_template), pos);
        return;
    }
    g_strlcpy(cmd.log_template, message, sizeof(cmd.log_template));
    g_strstrip(cmd.log_template);
    if (b->editor_kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION && !cmd.condition[0]) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("Enter a condition."));
        gtk_widget_grab_focus(b->condition);
        return;
    }
    if (b->editor_kind == CXDEBUGGER_COMMAND_BP_NEW_LOG && !cmd.log_template[0]) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("Enter a log message."));
        gtk_widget_grab_focus(b->log_template);
        return;
    }
    if (b->editor_kind != CXDEBUGGER_COMMAND_BP_EDIT && access == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE &&
        cx_execution_bp(&b->update->snapshot, address)) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("A breakpoint already exists at this address."));
        gtk_widget_grab_focus(b->address);
        return;
    }
    cmd.kind = b->editor_kind;
    cmd.module_revision = b->revision;
    cmd.breakpoint_id = b->edit_id;
    cmd.address = address;
    cmd.breakpoint_type = type;
    cmd.breakpoint_access = access;
    cmd.breakpoint_size = size;
    if (!type) cmd.software_encoding = choice(b->encoding);
    cmd.breakpoint_policy.mode = choice(b->policy);
    if (cmd.breakpoint_policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT &&
        (!cx_positive_count(gtk_entry_get_text(GTK_ENTRY(b->count_entry)), &cmd.breakpoint_policy.count) ||
         cmd.breakpoint_policy.count <= row->hits)) {
        gtk_label_set_text(GTK_LABEL(b->error), TR("Count must exceed the current hit count."));
        return;
    }
    b->pending = b->submit(b->user, &cmd);
    if (b->pending) gtk_widget_set_sensitive(b->editor, FALSE);
    else gtk_label_set_text(GTK_LABEL(b->error), TR("Cannot submit breakpoint changes."));
}

static void edit_breakpoint(Breakpoints *b, const cx_breakpoint_row *row, GtkWindow *parent)
{
    if (b->editor) return;
    b->edit_id = row->info.id;
    gboolean conditional = b->editor_kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION;
    gboolean logging = b->editor_kind == CXDEBUGGER_COMMAND_BP_NEW_LOG;
    const char *title = conditional ? TR("New conditional breakpoint") : logging ? TR("New logpoint") : TR("Edit breakpoint");
    b->editor = gtk_dialog_new_with_buttons(title, parent,
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Save"), GTK_RESPONSE_OK, NULL);
    g_signal_connect(b->editor, "destroy", G_CALLBACK(gtk_widget_destroyed), &b->editor);
    g_signal_connect(b->editor, "response", G_CALLBACK(response), b);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 14);
    gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(b->editor))), grid);
    b->log_template = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(b->log_template), "i={edi} addr={rsi:x} value={dword[rsi]}");
    gtk_entry_set_text(GTK_ENTRY(b->log_template), row->log_template);
    GtkWidget *log_label = gtk_label_new(TR("Log message"));
    gtk_widget_set_halign(log_label, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), log_label, 0, 9, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), b->log_template, 1, 9, 1, 1);
    GtkWidget *hint = gtk_label_new(TR("Enter a message to log and continue without stopping."));
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_grid_attach(GTK_GRID(grid), hint, 0, 10, 2, 1);
    b->condition = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(b->condition), TR("Empty matches every hit"));
    gtk_entry_set_width_chars(GTK_ENTRY(b->condition), 38);
    gtk_entry_set_text(GTK_ENTRY(b->condition), row->condition);
    GtkWidget *condition_label = gtk_label_new(TR("Condition"));
    gtk_widget_set_halign(condition_label, GTK_ALIGN_START);
    gtk_grid_attach(GTK_GRID(grid), condition_label, 0, 7, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), b->condition, 1, 7, 1, 1);
    GtkWidget *help = gtk_label_new(TR("Example: edi == 3 && dword[rsi] == 3\nMemory: byte, word, dword, qword or [address]"));
    gtk_label_set_xalign(GTK_LABEL(help), 0);
    gtk_label_set_selectable(GTK_LABEL(help), TRUE);
    gtk_grid_attach(GTK_GRID(grid), help, 0, 8, 2, 1);
    b->address = gtk_entry_new();
    b->type = gtk_combo_box_text_new();
    b->access = gtk_combo_box_text_new();
    b->size = gtk_combo_box_text_new();
    b->encoding = gtk_combo_box_text_new();
    b->policy = gtk_combo_box_text_new();
    b->count_entry = gtk_entry_new();
    GtkWidget *fields[] = {b->address, b->type, b->access, b->size, b->encoding, b->policy, b->count_entry};
    const char *labels[] = {"Address", "Type", "Access", "Size", "Instruction (x86)", "Hit policy", "Count"};
    for (size_t i = 0; i < G_N_ELEMENTS(fields); ++i) {
        GtkWidget *label = gtk_label_new(TR(labels[i]));
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), label, 0, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), fields[i], 1, i, 1, 1);
        gtk_widget_set_hexpand(fields[i], TRUE);
    }
    char text[48];
    g_snprintf(text, sizeof(text), "0x%016" PRIX64, row->info.spec.address);
    gtk_entry_set_text(GTK_ENTRY(b->address), text);
    gtk_entry_set_width_chars(GTK_ENTRY(b->address), 23);
    g_snprintf(text, sizeof(text), "%" PRIu64, row->policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT ?
               row->policy.count : row->hits + 1);
    gtk_entry_set_text(GTK_ENTRY(b->count_entry), text);
    for (int i = 0; i < XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT; ++i) {
        for (int j = 0; j < 4; ++j)
            if (b->update->breakpoint_support[i][j].sizes) {
                option(b->type, i, TR(types[i]));
                break;
            }
    }
    const char *codes[] = {"Default", "INT3", "ICEBP", "INT 3", "UD2", "HLT"};
    for (unsigned i = 0; i < G_N_ELEMENTS(codes); ++i)
        if (!i || (b->update->software_encodings & (1u << i))) option(b->encoding, i, TR(codes[i]));
    const char *policies[] = {"Always", "One-shot", "Count"};
    for (int i = 0; i < 3; ++i) option(b->policy, i, TR(policies[i]));
    choose(b->type, row->info.spec.type);
    choose(b->encoding, row->encoding);
    choose(b->policy, row->policy.mode);
    update_choices(b);
    choose(b->access, row->info.spec.access);
    update_choices(b);
    choose(b->size, row->info.spec.size);
    g_signal_connect_swapped(b->type, "changed", G_CALLBACK(update_choices), b);
    g_signal_connect_swapped(b->access, "changed", G_CALLBACK(update_choices), b);
    g_signal_connect_swapped(b->policy, "changed", G_CALLBACK(update_choices), b);
    b->error = gtk_label_new(NULL);
    gtk_label_set_line_wrap(GTK_LABEL(b->error), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(b->error), 48);
    gtk_grid_attach(GTK_GRID(grid), b->error, 0, 11, 2, 1);
    gtk_widget_show_all(b->editor);
    if ((conditional || logging) && row->info.spec.access != XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE) {
        /* Keep the combination checked for duplicates in the Log menu. */
        gtk_editable_set_editable(GTK_EDITABLE(b->address), FALSE);
        gtk_widget_set_sensitive(b->type, FALSE);
        gtk_widget_set_sensitive(b->access, FALSE);
        gtk_widget_set_sensitive(b->size, FALSE);
    }
    if (conditional) {
        gtk_widget_hide(log_label);
        gtk_widget_hide(b->log_template);
        gtk_widget_hide(hint);
        gtk_entry_set_placeholder_text(GTK_ENTRY(b->condition), TR("Enter a condition."));
        gtk_widget_grab_focus(b->condition);
    } else if (logging) gtk_widget_grab_focus(b->log_template);
}

static void perform(Breakpoints *b, int kind)
{
    gboolean enabled = FALSE;
    guint64 id = selection(b, &enabled);
    const cx_breakpoint_row *r = find_row(b, id);
    if (!r) return;
    if (kind == COPY_ROW || kind == COPY_VISIBLE) output_breakpoints(b, kind);
    else if (kind == COPY_ADDRESS || kind == COPY_SYMBOL) {
        GtkTreeIter it;
        gchar *text = NULL;
        if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(b->tree), NULL, &it))
            gtk_tree_model_get(GTK_TREE_MODEL(b->store), &it, kind == COPY_ADDRESS ? ADDRESS : SYMBOL, &text, -1);
        if (text && kind == COPY_SYMBOL) {
            char *offset = strrchr(text, '+');
            if (offset && g_str_has_prefix(offset, "+0x") && offset[3] &&
                strspn(offset + 3, "0123456789abcdefABCDEF") == strlen(offset + 3)) *offset = 0;
        }
        if (text) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
        g_free(text);
    } else if (b->stopped) {
        if (kind == CXDEBUGGER_COMMAND_BP_EDIT) edit_breakpoint(b, r, GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(b->tree))));
        else b->action(b->user, kind, cx_is_follow(kind) ?
                       r->info.spec.address : id, b->revision);
    }
}

static void activate(GtkMenuItem *item, Breakpoints *b)
{
    perform(b, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "action")));
}

static void open_row(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, Breakpoints *b)
{
    (void)column;
    gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    perform(b, CXDEBUGGER_COMMAND_BP_EDIT);
}

static void add_action(Breakpoints *b, const char *label, int kind, gboolean available)
{
    GtkWidget *item = gtk_menu_item_new_with_label(TR(label));
    cx_follow_hint(item, kind);
    if (kind == COPY_ADDRESS) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK);
    if (kind == COPY_VISIBLE) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    gtk_widget_set_sensitive(item, (kind < 0 || b->stopped) && available);
    g_object_set_data(G_OBJECT(item), "action", GINT_TO_POINTER(kind));
    g_signal_connect(item, "activate", G_CALLBACK(activate), b);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), item);
}

static gboolean popup(Breakpoints *b, GdkEventButton *event)
{
    gboolean enabled = FALSE;
    const cx_breakpoint_row *row = find_row(b, selection(b, &enabled));
    if (!row) return FALSE;
    if (b->menu) gtk_widget_destroy(b->menu);
    b->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(b->menu), GTK_WIDGET(b->tree), NULL);
    g_signal_connect(b->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &b->menu);
    g_signal_connect(b->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    add_action(b, "Follow in Hex", CXDEBUGGER_COMMAND_FOLLOW_HEX, TRUE);
    add_action(b, "Follow in Stack", CXDEBUGGER_COMMAND_FOLLOW_STACK, TRUE);
    add_action(b, "Follow in Disasm", CXDEBUGGER_COMMAND_FOLLOW_DISASM, TRUE);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), gtk_separator_menu_item_new());
    add_action(b, "Edit breakpoint...", CXDEBUGGER_COMMAND_BP_EDIT, TRUE);
    add_action(b, "Enable", CXDEBUGGER_COMMAND_BP_ENABLE, !enabled);
    add_action(b, "Disable", CXDEBUGGER_COMMAND_BP_DISABLE, enabled);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), gtk_separator_menu_item_new());
    add_action(b, "Delete", CXDEBUGGER_COMMAND_BP_DELETE, TRUE);
    gtk_menu_shell_append(GTK_MENU_SHELL(b->menu), gtk_separator_menu_item_new());
    add_action(b, "Copy address", COPY_ADDRESS, TRUE);
    add_action(b, "Copy symbol name", COPY_SYMBOL, *row->symbol != 0);
    add_action(b, "Copy row", COPY_ROW, TRUE);
    add_action(b, "Copy visible rows", COPY_VISIBLE, TRUE);
    cx_present_menu(b->tree, b->menu, event);
    return TRUE;
}

static gboolean mouse_menu(GtkWidget *widget, GdkEventButton *event, Breakpoints *b)
{
    if (event->button != 3 || event->type != GDK_BUTTON_PRESS || event->window != gtk_tree_view_get_bin_window(b->tree)) return FALSE;
    GtkTreePath *path = NULL;
    if (!gtk_tree_view_get_path_at_pos(b->tree, event->x, event->y, &path, NULL, NULL, NULL)) return TRUE;
    gtk_widget_grab_focus(widget);
    gtk_tree_view_set_cursor(b->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return popup(b, event);
}

static gboolean key_menu(GtkWidget *widget, GdkEventKey *key, Breakpoints *b)
{
    (void)widget;
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    int command = cx_follow_key(key);
    if (command) {
        perform(b, command);
        return TRUE;
    }
    if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && cx_dialog_key(key) == GDK_KEY_c) {
        output_breakpoints(b, COPY_VISIBLE);
        return TRUE;
    }
    return cx_context_menu_key(key) && popup(b, NULL);
}

static const char *state_label(Breakpoints *b, gboolean enabled, gboolean lost)
{
    return enabled ? TR("Enabled") : lost ? TR("Patch lost") : TR("Disabled");
}

static void render_state(GtkTreeViewColumn *column, GtkCellRenderer *cell, GtkTreeModel *model, GtkTreeIter *it, gpointer data)
{
    (void)column;
    Breakpoints *b = data;
    gboolean enabled, lost;
    gtk_tree_model_get(model, it, STATE, &enabled, PATCH_LOST, &lost, -1);
    g_object_set(cell, "text", state_label(b, enabled, lost), "sensitive", enabled, NULL);
}

void cx_breakpoints_log(GtkWidget *dialog, const char *log)
{
    Breakpoints *b = g_object_get_data(G_OBJECT(dialog), "breakpoints");
    if (!strcmp(gtk_label_get_text(GTK_LABEL(b->log_view)), log)) return;
    gtk_label_set_text(GTK_LABEL(b->log_view), log);
    gtk_widget_set_visible(b->log_scroll, *log != 0);
}

static void scroll_log(GtkAdjustment *adj, gpointer data)
{
    (void)data;
    gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
}

static void update_editor(Breakpoints *b, const cxdebugger_worker_update *u)
{
    b->update = u;
    b->revision = u->snapshot_revision;
    if (b->editor && b->pending && u->completed_command >= b->pending) {
        b->pending = 0;
        if (!*u->diagnostic) gtk_widget_destroy(b->editor);
        else {
            gtk_widget_set_sensitive(b->editor, TRUE);
            gtk_label_set_text(GTK_LABEL(b->error), u->diagnostic);
        }
    }
}

/* A standalone editor owns its own row snapshot, independent of the list
 * window. Keep the same validation, submission and error handling. */
void cx_bp_editor_show(GtkWidget **editor, GtkWidget *parent, xxwidgets_app *app, cxdebugger_worker *worker,
                       const cxdebugger_worker_update *u, const cxdebugger_worker_command *draft, cx_bp_submit submit, void *user)
{
    if (*editor) {
        gtk_window_present(GTK_WINDOW(*editor));
        return;
    }
    Breakpoints *b = g_new0(Breakpoints, 1);
    b->app = app;
    b->submit = submit;
    b->user = user;
    b->stopped = TRUE;
    b->editor_kind = draft->kind;
    if (draft->kind == CXDEBUGGER_COMMAND_BP_EDIT) {
        b->rows = cxdebugger_worker_breakpoints(worker, &b->count);
    } else {
        b->rows = calloc(1, sizeof(*b->rows));
        if (b->rows) {
            b->count = 1;
            b->rows->info.spec = (xxwidgets_debugger_breakpoint_spec){draft->address, draft->breakpoint_type,
                                                                      draft->breakpoint_access, draft->breakpoint_size};
            b->rows->policy = draft->breakpoint_policy;
            b->rows->encoding = draft->software_encoding;
        }
    }
    const cx_breakpoint_row *row = find_row(b, draft->breakpoint_id);
    if (!row) {
        dispose(b);
        return;
    }
    update_editor(b, u);
    edit_breakpoint(b, row, GTK_WINDOW(parent));
    *editor = b->editor;
    g_object_set_data_full(G_OBJECT(*editor), "bp-editor", b, dispose);
    g_signal_connect(*editor, "destroy", G_CALLBACK(gtk_widget_destroyed), editor);
}

void cx_bp_editor_update(GtkWidget *editor, const cxdebugger_worker_update *u)
{
    Breakpoints *b = g_object_get_data(G_OBJECT(editor), "bp-editor");
    if (!u->has_target || u->ending || u->tracing || u->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
        (!b->pending && u->snapshot_revision != b->revision)) {
        gtk_widget_destroy(editor);
        return;
    }
    update_editor(b, u);
}

static void populate(Breakpoints *b)
{
    /* GtkListStore iterators survive sorting. Keep the existing row for
     * each ID so a refresh does not discard the cursor or the hit area
     * between a toggle and the next GTK layout pass. */
    GtkTreeModel *model = GTK_TREE_MODEL(b->store);
    typedef struct { guint64 id; GtkTreeIter iter; } StoredRow;
    StoredRow *stored = g_new(StoredRow, gtk_tree_model_iter_n_children(model, NULL));
    GHashTable *existing = g_hash_table_new(g_int64_hash, g_int64_equal);
    GtkTreeIter iter;
    if (gtk_tree_model_get_iter_first(model, &iter)) {
        StoredRow *row = stored;
        do {
            gtk_tree_model_get(model, &iter, ID, &row->id, -1);
            row->iter = iter;
            g_hash_table_insert(existing, &row->id, &row->iter);
            ++row;
        } while (gtk_tree_model_iter_next(model, &iter));
    }
    cx_address_filter filter = {0};
    cx_filter_set(&filter, gtk_entry_get_text(GTK_ENTRY(b->search)), TRUE, FALSE);
    if (b->menu) gtk_widget_destroy(b->menu);
    GtkTreeIter previous, *sibling = NULL;
    for (size_t i = 0; i < b->count; ++i) {
        const cx_breakpoint_row *r = &b->rows[i];
        const xxwidgets_debugger_breakpoint_spec *s = &r->info.spec;
        if (!cx_filter_span(&filter, s->address, MAX(s->size, 1))) continue;
        char addr[24], policy[80], type[144];
        const char *label = TR(types[s->type]);
        if (s->type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY || s->type == XXWIDGETS_DEBUGGER_BREAKPOINT_TRACE) {
            const char *mode = !r->info.enabled ? TR("Disabled") :
                               s->type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY && b->memory_pages ? "mprotect" : "single-step";
            gboolean blocker = b->blocker && b->blocker == r->info.id;
            g_snprintf(type, sizeof(type), "%s · %s%s", label, mode, blocker ? " *" : "");
            label = type;
        }
        g_snprintf(addr, sizeof(addr), "0x%016" PRIX64, s->address);
        if (r->policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT)
            g_snprintf(policy, sizeof(policy), "%s %" PRIu64, TR("Count"), r->policy.count);
        else g_strlcpy(policy, r->policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ONESHOT ? TR("One-shot") : TR("Always"), sizeof(policy));
        gchar *name = g_utf8_make_valid(*r->symbol ? r->symbol : "—", -1);
        if (*filter.words) {
            gchar *text = g_strdup_printf("%s %s 0x%" PRIX64 " %s %s %s %u %s %" PRIu64 " %s %s",
                state_label(b, r->info.enabled, r->patch_lost), addr, s->address, name, label,
                TR(access_names[s->access]), (guint)s->size, policy, (uint64_t)r->hits, r->condition, r->log_template);
            gchar *fold = g_utf8_casefold(text, -1);
            gboolean match = cx_filter_text(&filter, fold);
            g_free(text);
            g_free(fold);
            if (!match) {
                g_free(name);
                continue;
            }
        }
        guint64 id = r->info.id;
        GtkTreeIter *current = g_hash_table_lookup(existing, &id);
        GtkTreeIter it;
        if (current) {
            it = *current;
            g_hash_table_remove(existing, &id);
        } else {
            gtk_list_store_insert_after(b->store, &it, sibling);
        }
        previous = it;
        sibling = &previous;
        gtk_list_store_set(b->store, &it, STATE, r->info.enabled, ADDRESS, addr, SYMBOL, name,
            TYPE, label, ACCESS, TR(access_names[s->access]), SIZE, (guint)s->size, POLICY, policy,
            HITS, (guint64)r->hits, CONDITION, r->condition, LOG_MESSAGE, r->log_template, ID, (guint64)r->info.id, PATCH_LOST, r->patch_lost, -1);
        g_free(name);
    }
    GHashTableIter stale;
    gpointer value;
    g_hash_table_iter_init(&stale, existing);
    while (g_hash_table_iter_next(&stale, NULL, &value))
        gtk_list_store_remove(b->store, value);
    g_hash_table_unref(existing);
    g_free(stored);
    g_strfreev(filter.words);
    int visible = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(b->store), NULL);
    char count[64];
    if (!visible && b->count) g_snprintf(count, sizeof(count), "%s   0 / %zu", TR("No matches"), b->count);
    else g_snprintf(count, sizeof(count), "%d / %zu", visible, b->count);
    gtk_label_set_text(GTK_LABEL(b->matches), count);
    gtk_widget_set_sensitive(b->csv, visible != 0);
}

static void output_breakpoints(Breakpoints *b, int copy)
{
    GtkTreeModel *model = GTK_TREE_MODEL(b->store);
    GtkTreeIter it;
    if (copy == COPY_ROW) {
        if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(b->tree), NULL, &it)) return;
    } else if (!gtk_tree_model_get_iter_first(model, &it)) return;
    GString *text = copy ? g_string_new(NULL) : cx_csv_begin(b->tree);
    do {
        gboolean enabled, lost;
        guint size;
        guint64 hits;
        gchar *addr, *symbol, *type, *access, *policy, *condition, *message;
        gtk_tree_model_get(model, &it, STATE, &enabled, ADDRESS, &addr, SYMBOL, &symbol,
                           TYPE, &type, ACCESS, &access, SIZE, &size, POLICY, &policy, HITS, &hits,
                           CONDITION, &condition, LOG_MESSAGE, &message, PATCH_LOST, &lost, -1);
        char bytes[16], count[24];
        g_snprintf(bytes, sizeof(bytes), "%u", size);
        g_snprintf(count, sizeof(count), "%" G_GUINT64_FORMAT, hits);
        const char *fields[] = {state_label(b, enabled, lost), addr, symbol, type, access,
                                bytes, policy, count, condition, message};
        if (copy) {
            if (text->len) g_string_append_c(text, '\n');
            for (guint i = 0; i < G_N_ELEMENTS(fields); ++i) {
                if (i) g_string_append_c(text, '\t');
                for (const char *p = fields[i]; p && *p; ++p)
                    g_string_append_c(text, *p == '\t' || *p == '\r' || *p == '\n' ? ' ' : *p);
            }
        } else cx_csv_append(text, fields, G_N_ELEMENTS(fields), (1u << SYMBOL) | (1u << CONDITION) | (1u << LOG_MESSAGE));
        g_free(addr);
        g_free(symbol);
        g_free(type);
        g_free(access);
        g_free(policy);
        g_free(condition);
        g_free(message);
    } while (copy != COPY_ROW && gtk_tree_model_iter_next(model, &it));
    if (copy) {
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
        g_string_free(text, TRUE);
    } else cx_csv_save(b->app, b->tree, "breakpoints.csv", text);
}

static void export_breakpoints(Breakpoints *b)
{
    output_breakpoints(b, 0);
}

static void focus_result(Breakpoints *b)
{
    gboolean enabled = FALSE;
    if (!gtk_tree_model_iter_n_children(GTK_TREE_MODEL(b->store), NULL)) return;
    if (!selection(b, &enabled)) {
        GtkTreePath *path = gtk_tree_path_new_first();
        gtk_tree_view_set_cursor(b->tree, path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
    gtk_widget_grab_focus(GTK_WIDGET(b->tree));
}

static gboolean search_key(GtkWidget *dialog, GdkEventKey *key, Breakpoints *b)
{
    guint mods = key->state & gtk_accelerator_get_default_mod_mask();
    guint letter = (mods & GDK_CONTROL_MASK) ? cx_dialog_key(key) : 0;
    if (!mods && cx_filter_result_key(key) && gtk_window_get_focus(GTK_WINDOW(dialog)) == b->search) {
        focus_result(b);
        return TRUE;
    }
    if (mods == GDK_CONTROL_MASK && letter == GDK_KEY_c && gtk_widget_has_focus(GTK_WIDGET(b->tree))) {
        perform(b, COPY_ADDRESS);
        return TRUE;
    }
    return cx_filter_key(key, b->search, GTK_WIDGET(b->tree));
}

void cx_breakpoints_update(GtkWidget *dialog, cxdebugger_worker *worker, const cxdebugger_worker_update *u)
{
    Breakpoints *b = g_object_get_data(G_OBJECT(dialog), "breakpoints");
    int active = u->has_target && u->state != XXWIDGETS_DEBUGGER_SESSION_EXITED;
    b->stopped = active && !u->tracing && !u->ending && u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED;
    cx_breakpoints_log(dialog, u->breakpoint_log);
    update_editor(b, u);
    size_t count = 0, armed = 0;
    cx_breakpoint_row *rows = active ? cxdebugger_worker_breakpoints(worker, &count) : NULL;
    for (size_t i = 0; i < count; ++i)
        if (rows[i].info.enabled) ++armed;
    b->memory_pages = u->memory_pages != 0;
    b->blocker = u->memory_enabled ? u->page_issue.breakpoint_id : 0;
    free(b->rows);
    b->rows = rows;
    b->count = count;
    populate(b);
    if (b->editor && (!b->stopped || !find_row(b, b->edit_id))) gtk_widget_destroy(b->editor);
    char summary[256];
    if (active && !b->stopped) g_strlcpy(summary, TR("Running — showing last stop"), sizeof(summary));
    else if (!count) g_strlcpy(summary, TR("No breakpoints"), sizeof(summary));
    else g_snprintf(summary, sizeof(summary), "%s %zu   ·   %s %zu   ·   %s %zu", TR("Total"), count,
                    TR("Enabled"), armed, TR("Disabled"), count - armed);
    gtk_label_set_text(GTK_LABEL(b->summary), summary);
    const xxdebug_page_stats *stats = &u->page_stats;
    gboolean show_monitor = b->stopped && (u->memory_enabled || stats->arms);
    if (show_monitor) {
        char mode[160], text[512];
        if (!u->memory_enabled) g_strlcpy(mode, TR("Memory monitoring inactive"), sizeof(mode));
        else if (u->memory_pages)
            g_snprintf(mode, sizeof(mode), "%s (%" PRIu64 " %s)", TR("Memory: mprotect"), u->memory_page_count,
                       TR(u->memory_page_count == 1 ? "page" : "pages"));
        else
            g_snprintf(mode, sizeof(mode), "%s (%s)", TR("Memory: single-step"), TR(u->memory_reason ? u->memory_reason : "Unsupported backend"));
        if (u->memory_enabled && u->page_issue.breakpoint_id) {
            size_t used = strlen(mode);
            g_snprintf(mode + used, sizeof(mode) - used, "  * BP #%" PRIu32, u->page_issue.breakpoint_id);
            if (u->page_issue.page_size) {
                used = strlen(mode);
                g_snprintf(mode + used, sizeof(mode) - used, "  %s 0x%" PRIX64, TR("page"), u->page_issue.page_address);
            }
        }
        g_snprintf(text, sizeof(text), "%s   ·   %s %" PRIu64 "   ·   %s %" PRIu64 "   ·   %s %" PRIu64,
                   mode, TR("Protection batches"), stats->arms, TR("Instruction retries"), stats->retries,
                   TR("Mapping checks"), stats->mapping_checks);
        gtk_label_set_text(GTK_LABEL(b->monitor), text);
    } else gtk_label_set_text(GTK_LABEL(b->monitor), "");
    gtk_widget_set_visible(b->monitor, show_monitor);
}

void cx_breakpoints_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_module_action action, cx_bp_submit submit, void *user)
{
    if (*dialog) {
        gtk_window_present(GTK_WINDOW(*dialog));
        return;
    }
    Breakpoints *b = g_new0(Breakpoints, 1);
    b->app = app;
    b->editor_kind = CXDEBUGGER_COMMAND_BP_EDIT;
    b->action = action;
    b->submit = submit;
    b->user = user;
    GtkWidget *w = gtk_dialog_new_with_buttons(TR("Breakpoints"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                               GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    *dialog = w;
    g_object_set_data_full(G_OBJECT(w), "breakpoints", b, dispose);
    g_signal_connect(w, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(w, "response", G_CALLBACK(gtk_widget_destroy), w);
    cx_dialog_default_size(GTK_WINDOW(w), 1250, 360);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(w)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    GtkWidget *filters = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    b->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(b->search), TR("State, symbol, type, condition, log message or @address"));
    b->matches = gtk_label_new(NULL);
    b->csv = cx_csv_button(app, GTK_WINDOW(w), G_CALLBACK(export_breakpoints), b);
    gtk_box_pack_start(GTK_BOX(filters), b->search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(filters), b->matches, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(filters), b->csv, FALSE, FALSE, 0);
    gtk_box_pack_start(box, filters, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    b->store = gtk_list_store_new(COLUMNS, G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                  G_TYPE_STRING, G_TYPE_UINT, G_TYPE_STRING, G_TYPE_UINT64, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT64, G_TYPE_BOOLEAN);
    b->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(GTK_TREE_MODEL(b->store)));
    g_object_unref(b->store);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(b->tree));
    const char *titles[] = {"State", "Address", "Symbol", "Type", "Access", "Size", "Policy", "Hits", "Condition", "Log message"};
    for (int i = 0; i < ID; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        g_object_set(cell, "xpad", 8u, NULL);
        if (i == ADDRESS) g_object_set(cell, "family", "monospace", NULL);
        if (i == SYMBOL || i == CONDITION || i == LOG_MESSAGE) g_object_set(cell, "ellipsize", PANGO_ELLIPSIZE_END, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new();
        gtk_tree_view_column_set_title(col, TR(titles[i]));
        gtk_tree_view_column_pack_start(col, cell, TRUE);
        if (i == STATE) gtk_tree_view_column_set_cell_data_func(col, cell, render_state, b, NULL);
        else gtk_tree_view_column_add_attribute(col, cell, "text", i);
        if (i == SYMBOL || i == CONDITION || i == LOG_MESSAGE) gtk_tree_view_column_set_min_width(col, 155);
        gtk_tree_view_column_set_expand(col, i == SYMBOL || i == CONDITION || i == LOG_MESSAGE);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_column_set_sort_column_id(col, i);
        gtk_tree_view_append_column(b->tree, col);
    }
    cx_table_layout(b->tree, "Breakpoints");
    gtk_tree_view_set_enable_search(b->tree, FALSE);
    g_signal_connect(w, "key-press-event", G_CALLBACK(search_key), b);
    g_signal_connect_swapped(b->search, "changed", G_CALLBACK(populate), b);
    g_signal_connect_swapped(b->search, "activate", G_CALLBACK(focus_result), b);
    gtk_tree_view_set_tooltip_column(b->tree, CONDITION);
    g_signal_connect(b->tree, "row-activated", G_CALLBACK(open_row), b);
    g_signal_connect(b->tree, "button-press-event", G_CALLBACK(mouse_menu), b);
    g_signal_connect(b->tree, "key-press-event", G_CALLBACK(key_menu), b);
    b->log_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_widget_set_size_request(b->log_scroll, -1, 108);
    gtk_widget_set_no_show_all(b->log_scroll, TRUE);
    b->log_view = gtk_label_new(NULL);
    gtk_label_set_selectable(GTK_LABEL(b->log_view), TRUE);
    gtk_label_set_xalign(GTK_LABEL(b->log_view), 0);
    gtk_label_set_yalign(GTK_LABEL(b->log_view), 0);
    gtk_container_add(GTK_CONTAINER(b->log_scroll), b->log_view);
    gtk_box_pack_start(box, b->log_scroll, FALSE, TRUE, 0);
    gtk_widget_show_all(gtk_bin_get_child(GTK_BIN(b->log_scroll)));
    g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(b->log_scroll)), "changed", G_CALLBACK(scroll_log), NULL);
    b->monitor = gtk_label_new(NULL);
    gtk_widget_set_no_show_all(b->monitor, TRUE);
    gtk_label_set_xalign(GTK_LABEL(b->monitor), 0);
    gtk_label_set_line_wrap(GTK_LABEL(b->monitor), TRUE);
    gtk_label_set_selectable(GTK_LABEL(b->monitor), TRUE);
    gtk_widget_set_tooltip_text(b->monitor, TR("Session totals. Retries include unrelated accesses on watched pages. Restart resets the counters."));
    gtk_box_pack_start(box, b->monitor, FALSE, FALSE, 0);
    b->summary = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(b->summary), 0);
    gtk_box_pack_start(box, b->summary, FALSE, FALSE, 0);
    gtk_widget_show_all(w);
}
