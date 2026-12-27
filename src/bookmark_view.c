/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include "follow_key.h"
#include <inttypes.h>
#include <xxwidgets/xxwidgets_translation.h>

enum { ADDRESS, LABEL, PERMS, OFFSET, PATH, IDENT, NCOLS };
enum { COPY_ADDRESS = -1, COPY_PATH = -2, REMOVE = -3, RENAME = -4, COPY_LABEL = -5, COPY_OFFSET = -6 };

typedef struct {
    xxwidgets_app *app;
    cx_bookmarks *marks;
    const cxdebugger_snapshot *snapshot;
    cx_module_action action;
    void *user;
    uint64_t pid, revision, pc, selected;
    GtkWidget *search, *add, *label, *save, *status, *menu;
    GtkTreeView *tree;
    GtkListStore *store;
    gboolean rebuilding;
} MarkView;
#define TR(s) xxwidgets_app_gettext(v->app, s)

static cx_bookmark *selection(MarkView *v)
{
    GtkTreeIter it;
    guint64 id;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), NULL, &it)) return NULL;
    gtk_tree_model_get(GTK_TREE_MODEL(v->store), &it, IDENT, &id, -1);
    return cx_mark_find(v->marks, id);
}

static void selected(MarkView *v)
{
    if (v->rebuilding) return;
    cx_bookmark *m = selection(v);
    if (m && v->selected == m->id) return; /* Keep unsaved text during a step. */
    v->selected = m ? m->id : 0;
    gtk_widget_set_sensitive(v->save, m != NULL);
    gtk_widget_set_sensitive(v->label, m != NULL);
    gtk_entry_set_text(GTK_ENTRY(v->label), m ? m->label : "");
}

static void summary(MarkView *v)
{
    int count = gtk_tree_model_iter_n_children(GTK_TREE_MODEL(v->store), NULL);
    char info[256];
    const char *message = !count && v->marks->count ? TR("No matches") : "";
    snprintf(info, sizeof(info), "%d / %zu   %s%s%s", count, v->marks->count, message, *message ? "   " : "",
             v->pid ? TR("Bookmarks last until the debugger closes.") : TR("Pause a native Linux process to follow bookmarks."));
    gtk_label_set_text(GTK_LABEL(v->status), info);
}

static void rebuild(MarkView *v)
{
    if (v->menu) gtk_widget_destroy(v->menu);
    v->rebuilding = TRUE;
    gtk_list_store_clear(v->store);
    char *needle = g_utf8_casefold(gtk_entry_get_text(GTK_ENTRY(v->search)), -1);
    int chosen = 0, count = 0;
    for (size_t i = 0; i < v->marks->count; ++i) {
        cx_bookmark *m = v->marks->items[i];
        char address[64], offset[24];
        if (m->status == CX_MARK_READY) snprintf(address, sizeof(address), "0x%" PRIX64, m->address);
        else g_strlcpy(address, m->status == CX_MARK_AMBIGUOUS ? TR("Ambiguous") : TR("Unmapped"), sizeof(address));
        snprintf(offset, sizeof(offset), "0x%" PRIX64, m->offset);
        char *path = g_utf8_make_valid(m->path, -1);
        char *line = g_strjoin(" ", address, m->label, m->perms, offset, path, NULL);
        char *folded = g_utf8_casefold(line, -1);
        if (strstr(folded, needle)) {
            GtkTreeIter it;
            gtk_list_store_insert_with_values(v->store, &it, -1, ADDRESS, address, LABEL, m->label, PERMS, m->perms,
                                              OFFSET, offset, PATH, path, IDENT, (guint64)m->id, -1);
            if (m->id == v->selected) chosen = count;
            ++count;
        }
        g_free(folded);
        g_free(line);
        g_free(path);
    }
    g_free(needle);
    if (count) {
        GtkTreePath *path = gtk_tree_path_new_from_indices(chosen, -1);
        gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
        gtk_tree_path_free(path);
    }
    v->rebuilding = FALSE;
    selected(v);
    gtk_widget_set_sensitive(v->add, v->pid != 0);
    summary(v);
}

void cx_bookmark_view_update(GtkWidget *dialog, const cxdebugger_worker_update *u)
{
    MarkView *v = g_object_get_data(G_OBJECT(dialog), "bookmarks");
    uint64_t pid = u->has_target && u->snapshot.valid && !u->ending && !u->tracing &&
                   u->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED ? u->contexts.native_pid : 0;
    v->snapshot = &u->snapshot;
    if (v->pid == pid && v->revision == u->snapshot_revision) return;
    v->pid = pid;
    v->revision = u->snapshot_revision;
    v->pc = u->snapshot.target.pc;
    cx_marks_resolve(v->marks, pid);
    rebuild(v);
}

void cx_bookmark_capture(GtkWidget *dialog, uint64_t address)
{
    MarkView *v = g_object_get_data(G_OBJECT(dialog), "bookmarks");
    const char *error;
    cx_bookmark *m = cx_mark_add(v->marks, v->pid, address, "", &error);
    if (!m) {
        gtk_label_set_text(GTK_LABEL(v->status), TR(error));
        return;
    }
    gtk_entry_set_text(GTK_ENTRY(v->search), "");
    /* Capturing the same location twice must not discard the label being edited. */
    if (v->selected != m->id) {
        v->selected = m->id;
        gtk_entry_set_text(GTK_ENTRY(v->label), m->label);
    }
    gtk_widget_set_sensitive(v->label, TRUE);
    gtk_widget_set_sensitive(v->save, TRUE);
    rebuild(v);
    gtk_widget_grab_focus(v->label);
}

static void add_pc(GtkWidget *button, GtkWidget *dialog)
{
    (void)button;
    MarkView *v = g_object_get_data(G_OBJECT(dialog), "bookmarks");
    cx_bookmark_capture(dialog, v->pc);
}

static void save(MarkView *v)
{
    cx_bookmark *m = selection(v);
    if (!m) return;
    if (!cx_mark_rename(m, gtk_entry_get_text(GTK_ENTRY(v->label)))) {
        gtk_label_set_text(GTK_LABEL(v->status), TR("Use a single-line label of up to 255 bytes."));
        return;
    }
    GtkTreeIter it;
    if (!*gtk_entry_get_text(GTK_ENTRY(v->search)) &&
        gtk_tree_selection_get_selected(gtk_tree_view_get_selection(v->tree), NULL, &it)) {
        gtk_list_store_set(v->store, &it, LABEL, m->label, -1);
        summary(v);
    } else rebuild(v);
    gtk_widget_grab_focus(GTK_WIDGET(v->tree));
}

static void dispatch(MarkView *v, int cmd)
{
    cx_bookmark *m = selection(v);
    if (!m) return;
    if (cmd == REMOVE) {
        cx_mark_remove(v->marks, m->id);
        rebuild(v);
    } else if (cmd == RENAME) gtk_widget_grab_focus(v->label);
    else if (cmd == COPY_LABEL) {
        if (*m->label) gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), m->label, -1);
    } else if (cmd == COPY_OFFSET) {
        char text[24];
        snprintf(text, sizeof(text), "0x%" PRIX64, m->offset);
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
    } else if (cmd == COPY_PATH) {
        char *path = g_utf8_make_valid(m->path, -1);
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), path, -1);
        g_free(path);
    } else if (v->pid && m->status == CX_MARK_READY) {
        uint64_t address = m->address;
        cx_marks_resolve(v->marks, v->pid);
        if (m->status != CX_MARK_READY || m->address != address) {
            rebuild(v);
            return;
        }
        if (cmd == COPY_ADDRESS) {
            char text[24];
            snprintf(text, sizeof(text), "0x%" PRIX64, address);
            gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
        } else v->action(v->user, cmd, address, v->revision);
    }
}

static void activate(GtkWidget *item, MarkView *v)
{
    dispatch(v, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(item), "action")));
}

static gboolean menu(MarkView *v, GdkEventButton *e)
{
    cx_bookmark *m = selection(v);
    if (!m) return FALSE;
    if (v->menu) gtk_widget_destroy(v->menu);
    v->menu = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(v->menu), GTK_WIDGET(v->tree), NULL);
    g_signal_connect(v->menu, "destroy", G_CALLBACK(gtk_widget_destroyed), &v->menu);
    g_signal_connect(v->menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    static const struct { const char *name; int cmd; } actions[] = {
        {"Follow in Hex", CXDEBUGGER_COMMAND_FOLLOW_HEX}, {"Follow in Disasm", CXDEBUGGER_COMMAND_FOLLOW_DISASM},
        {"Follow in Stack", CXDEBUGGER_COMMAND_FOLLOW_STACK},
        {"Set breakpoint", CXDEBUGGER_COMMAND_BREAKPOINT}, {"Copy address", COPY_ADDRESS}, {"Copy label", COPY_LABEL},
        {"Copy file offset", COPY_OFFSET}, {"Copy path", COPY_PATH},
        {"Edit label", RENAME}, {"Delete", REMOVE}
    };
    for (size_t i = 0; i < G_N_ELEMENTS(actions); ++i) {
        int cmd = actions[i].cmd;
        const char *name = actions[i].name;
        gboolean enabled = cmd == COPY_PATH || cmd == COPY_OFFSET || cmd == RENAME || cmd == REMOVE ||
                           (m->status == CX_MARK_READY && v->pid);
        if (cmd == COPY_LABEL) enabled = *m->label != '\0';
        if (cmd == CXDEBUGGER_COMMAND_BREAKPOINT) {
            if (!enabled || !v->snapshot || v->snapshot->breakpoint_status != XXWIDGETS_OK) enabled = FALSE;
            else if (cx_execution_bp(v->snapshot, m->address)) {
                name = "Remove breakpoint";
                cmd = CXDEBUGGER_COMMAND_REMOVE_EXEC_BP;
            } else if (m->perms[2] != 'x') enabled = FALSE;
        }
        GtkWidget *item = gtk_menu_item_new_with_label(TR(name));
        cx_follow_hint(item, cmd);
        if (cmd == COPY_ADDRESS) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK);
        if (cmd == COPY_LABEL) cx_shortcut_hint(item, GDK_KEY_c, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
        gtk_widget_set_sensitive(item, enabled);
        g_object_set_data(G_OBJECT(item), "action", GINT_TO_POINTER(cmd));
        g_signal_connect(item, "activate", G_CALLBACK(activate), v);
        gtk_menu_shell_append(GTK_MENU_SHELL(v->menu), item);
    }
    cx_present_menu(v->tree, v->menu, e);
    return TRUE;
}

static gboolean click(GtkWidget *w, GdkEventButton *e, MarkView *v)
{
    if (e->button != 3 || e->type != GDK_BUTTON_PRESS || e->window != gtk_tree_view_get_bin_window(v->tree)) return FALSE;
    GtkTreePath *path;
    if (!gtk_tree_view_get_path_at_pos(v->tree, e->x, e->y, &path, NULL, NULL, NULL)) return FALSE;
    gtk_widget_grab_focus(w);
    gtk_tree_view_set_cursor(v->tree, path, NULL, FALSE);
    gtk_tree_path_free(path);
    return menu(v, e);
}

static gboolean popup(GtkWidget *w, MarkView *v)
{
    (void)w;
    return menu(v, NULL);
}

static void open_row(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, MarkView *v)
{
    (void)column;
    gtk_tree_view_set_cursor(tree, path, NULL, FALSE);
    cx_bookmark *m = selection(v);
    if (m) dispatch(v, m->perms[2] == 'x' ? CXDEBUGGER_COMMAND_FOLLOW_DISASM : CXDEBUGGER_COMMAND_FOLLOW_HEX);
}

static gboolean tree_key(GtkWidget *widget, GdkEventKey *key, MarkView *v)
{
    (void)widget;
    int command = cx_follow_key(key);
    if (!command) return FALSE;
    dispatch(v, command);
    return TRUE;
}

static gboolean key(GtkWidget *w, GdkEventKey *e, MarkView *v)
{
    (void)w;
    GdkModifierType mods = e->state & gtk_accelerator_get_default_mod_mask();
    guint letter = (mods & GDK_CONTROL_MASK) ? cx_dialog_key(e) : 0;
    if (cx_filter_key(e, v->search, v->search)) return TRUE;
    if (!mods && cx_filter_result_key(e) && gtk_widget_has_focus(v->search)) {
        if (gtk_tree_model_iter_n_children(GTK_TREE_MODEL(v->store), NULL))
            gtk_widget_grab_focus(GTK_WIDGET(v->tree));
        return TRUE;
    }
    if (!gtk_widget_has_focus(GTK_WIDGET(v->tree))) return FALSE;
    else if (mods == GDK_CONTROL_MASK && letter == GDK_KEY_c) dispatch(v, COPY_ADDRESS);
    else if (mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK) && letter == GDK_KEY_c)
        dispatch(v, COPY_LABEL);
    else if (!mods && e->keyval == GDK_KEY_Delete) dispatch(v, REMOVE);
    else if (!mods && e->keyval == GDK_KEY_F2) dispatch(v, RENAME);
    else return FALSE;
    return TRUE;
}

void cx_bookmark_view_show(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, cx_bookmarks *marks,
                           cx_module_action action, void *user)
{
    if (*dialog) { gtk_window_present(GTK_WINDOW(*dialog)); return; }
    MarkView *v = g_new0(MarkView, 1);
    v->app = app;
    v->marks = marks;
    v->action = action;
    v->user = user;
    *dialog = gtk_dialog_new_with_buttons(TR("Bookmarks"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                          GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_object_set_data_full(G_OBJECT(*dialog), "bookmarks", v, g_free);
    g_signal_connect(*dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
    g_signal_connect_swapped(*dialog, "response", G_CALLBACK(gtk_widget_destroy), *dialog);
    g_signal_connect(*dialog, "key-press-event", G_CALLBACK(key), v);
    cx_dialog_default_size(GTK_WINDOW(*dialog), 920, 420);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(*dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    v->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(v->search), TR("Filter by label, path or address"));
    v->add = gtk_button_new_with_label(TR("Bookmark PC"));
    gtk_box_pack_start(GTK_BOX(bar), v->search, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bar), v->add, FALSE, FALSE, 0);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    v->store = gtk_list_store_new(NCOLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_UINT64);
    v->tree = GTK_TREE_VIEW(gtk_tree_view_new_with_model(GTK_TREE_MODEL(v->store)));
    g_object_unref(v->store);
    gtk_tree_view_set_enable_search(v->tree, FALSE);
    gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(v->tree));
    const char *labels[] = {"Address", "Label", "Permissions", "File offset", "Path"};
    for (int i = ADDRESS; i <= PATH; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        if (i != LABEL && i != PATH) g_object_set(cell, "family", "monospace", NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(TR(labels[i]), cell, "text", i, NULL);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(v->tree, col);
    }
    bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    v->label = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(v->label), TR("Label"));
    v->save = gtk_button_new_with_label(TR("Save label"));
    gtk_box_pack_start(GTK_BOX(bar), v->label, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bar), v->save, FALSE, FALSE, 0);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    v->status = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(v->status), 0);
    gtk_label_set_line_wrap(GTK_LABEL(v->status), TRUE);
    gtk_box_pack_start(box, v->status, FALSE, FALSE, 0);
    g_signal_connect_swapped(gtk_tree_view_get_selection(v->tree), "changed", G_CALLBACK(selected), v);
    g_signal_connect_swapped(v->search, "changed", G_CALLBACK(rebuild), v);
    g_signal_connect_swapped(v->label, "activate", G_CALLBACK(save), v);
    g_signal_connect_swapped(v->save, "clicked", G_CALLBACK(save), v);
    g_signal_connect(v->add, "clicked", G_CALLBACK(add_pc), *dialog);
    g_signal_connect(v->tree, "key-press-event", G_CALLBACK(tree_key), v);
    g_signal_connect(v->tree, "row-activated", G_CALLBACK(open_row), v);
    g_signal_connect(v->tree, "button-press-event", G_CALLBACK(click), v);
    g_signal_connect(v->tree, "popup-menu", G_CALLBACK(popup), v);
    cx_marks_resolve(marks, 0);
    rebuild(v);
    gtk_widget_show_all(*dialog);
}
