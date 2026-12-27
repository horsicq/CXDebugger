/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "shortcuts.h"
#include <xxwidgets/xxwidgets_shortcuts_dialog.h>
#include "dialog_key.h"
#include "address_filter.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <glib/gstdio.h>
#include <string.h>

typedef struct {
    const char *group, *name, *id, *initial;
    int action;
} Command;
#define CMD(group, name, id, key) {group, name, #id, key, ACTION_##id}
#define LOCAL(group, name, id, key) {group, name, #id, key, 0}
static const Command commands[] = {
    CMD("File", "Open File...", BROWSE, "Ctrl+O"),
    CMD("File", "New Debug Project...", PROJECT, ""),
    CMD("File", "Launch", LAUNCH, ""),
    CMD("File", "Attach to Process...", ATTACH_DIALOG, "Ctrl+P"),
    CMD("File", "Attach", ATTACH, ""),
    CMD("File", "Emulator", EMULATE, ""),
    CMD("File", "Clear recent files", RECENT_CLEAR, ""),
    CMD("File", "Exit", QUIT, "Ctrl+Q"),
    CMD("Debug", "Run", RUN, "F5"),
    CMD("Debug", "Pass", PASS, ""),
    CMD("Debug", "Step Into", STEP, "F10"),
    CMD("Debug", "Step Over", STEP_OVER, "F8"),
    CMD("Debug", "Run to Cursor", RUN_CURSOR, "F4"),
    CMD("Debug", "Pause", PAUSE, "F6"),
    CMD("Debug", "Breakpoint", BREAKPOINT, "F9"),
    CMD("Debug", "Trace...", TRACE, "Ctrl+T"),
    CMD("Debug", "Restart", RESTART, ""),
    CMD("Debug", "End Session", END, ""),
#ifdef CXDEBUGGER_SYMBOLS
    CMD("Debug", "Step Out", STEP_OUT, "Ctrl+F9"),
    CMD("View", "Threads", THREADS, "Alt+T"),
    CMD("View", "Call Stack", CALL_STACK, "Alt+K"),
    CMD("View", "Modules", MODULES, "Ctrl+M"),
    CMD("View", "Current Module Symbols", PC_SYMBOLS, "Ctrl+Alt+S"),
    CMD("View", "Current Source Line", PC_SOURCE, "Ctrl+Shift+S"),
    CMD("View", "Breakpoints", BREAKPOINTS, "Ctrl+B"),
    CMD("View", "Log", LOG, "Alt+L"),
#ifdef __linux__
    CMD("View", "Memory Map", MEMORY_MAP, "Alt+M"),
    CMD("View", "Process Properties", PROCESS_INFO, "Alt+P"),
    CMD("View", "Bookmarks", BOOKMARKS, "Alt+B"),
    CMD("View", "State Snapshot", STATE_SNAPSHOT, "Ctrl+Shift+D"),
#endif
#endif
    CMD("View", "Code and Registers", LAYOUT_CODE, ""),
    CMD("View", "Memory and Stack", LAYOUT_MEMORY, ""),
    CMD("View", "Reset Layout", LAYOUT_DEFAULT, ""),
    CMD("View", "Pin Hex address", PIN_HEX, "Ctrl+Shift+H"),
    CMD("View", "Hex: 8 bytes per row", HEX_8, ""),
    CMD("View", "Hex: 16 bytes per row", HEX_16, ""),
    CMD("View", "Hex: 24 bytes per row", HEX_24, ""),
    CMD("View", "Hex: 32 bytes per row", HEX_32, ""),
    CMD("View", "Hex: 48 bytes per row", HEX_48, ""),
    CMD("View", "Hex: 64 bytes per row", HEX_64, ""),
    CMD("View", "Disasm", TOGGLE_DISASM, ""),
    CMD("View", "Hex", TOGGLE_HEX, ""),
    CMD("View", "Stack", TOGGLE_STACK, ""),
    CMD("View", "Registers", TOGGLE_REGISTERS, ""),
    CMD("Options", "Preferences...", OPTIONS, ""),
    CMD("Options", "Shortcuts", SHORTCUTS, ""),
    LOCAL("Navigation", "Go to address...", GOTO, "Ctrl+G"),
    LOCAL("Navigation", "Find register...", FIND_REGISTER, "Ctrl+G"),
    LOCAL("Navigation", "Back", BACK, "Alt+Left"),
    LOCAL("Navigation", "Forward", FORWARD, "Alt+Right"),
    LOCAL("Navigation", "Go to PC", GOTO_PC, ""),
    LOCAL("Navigation", "Go to SP", GOTO_SP, ""),
    LOCAL("Navigation", "Go to FP", GOTO_FP, ""),
    LOCAL("Navigation", "Toggle breakpoint", TOGGLE_BP, "F2"),
#ifdef __linux__
    LOCAL("Navigation", "Follow operand", FOLLOW_OPERAND, "Enter"),
    LOCAL("Navigation", "Follow operand in Hex", OPERAND_HEX, ""),
    LOCAL("Navigation", "Follow operand in Disasm", OPERAND_DISASM, ""),
    LOCAL("Values", "Reset display formats", RESET_DISPLAY_FORMATS, ""),
    LOCAL("Values", "Edit value...", EDIT_VALUE, ""),
    LOCAL("Values", "Increment", INCREMENT_VALUE, ""),
    LOCAL("Values", "Decrement", DECREMENT_VALUE, ""),
    LOCAL("Hex", "Find in Hex...", HEX_FIND, "Ctrl+F"),
    LOCAL("Hex", "Next match", HEX_FIND_NEXT, "F3"),
    LOCAL("Hex", "Previous match", HEX_FIND_PREVIOUS, "Shift+F3"),
    LOCAL("Hex", "Next changed byte", HEX_NEXT_CHANGE, "Ctrl+Down"),
    LOCAL("Hex", "Previous changed byte", HEX_PREVIOUS_CHANGE, "Ctrl+Up"),
    LOCAL("Hex", "Copy changes", HEX_COPY_CHANGES, ""),
    LOCAL("Copy", "Copy operand address", COPY_OPERAND_ADDRESS, ""),
#endif
    LOCAL("Navigation", "Follow in Hex", FOLLOW_HEX, ""),
    LOCAL("Navigation", "Follow in Disasm", FOLLOW_DISASM, ""),
    LOCAL("Navigation", "Follow in Stack", FOLLOW_STACK, ""),
    LOCAL("Navigation", "Show stack slot in Hex", SLOT_HEX, ""),
    LOCAL("Hex", "Dump to file", HEX_DUMP, "Ctrl+D"),
    LOCAL("Hex", "Go to beginning", HEX_BEGIN, ""),
    LOCAL("Hex", "Go to end", HEX_END, ""),
    LOCAL("Hex", "Go to selection start", HEX_START, ""),
    LOCAL("Hex", "Go to selection end", HEX_STOP, ""),
    LOCAL("Hex", "Select all", HEX_ALL, "Ctrl+A"),
    LOCAL("Hex", "Select row", HEX_ROW, ""),
    LOCAL("Hex", "Clear selection", HEX_CLEAR, ""),
    LOCAL("Hex", "Copy as hex", HEX_HEX, ""),
    LOCAL("Hex", "Copy as text", HEX_TEXT, ""),
    LOCAL("Hex", "Copy as C array", HEX_ARRAY, ""),
    LOCAL("Hex", "Copy offset", HEX_OFFSET, ""),
    LOCAL("Hex", "Copy address range", HEX_COPY_RANGE, ""),
    LOCAL("Hex", "Copy unsigned (LE)", HEX_UNSIGNED_LE, ""),
    LOCAL("Hex", "Copy signed (LE)", HEX_SIGNED_LE, ""),
    LOCAL("Hex", "Copy unsigned (BE)", HEX_UNSIGNED_BE, ""),
    LOCAL("Hex", "Copy signed (BE)", HEX_SIGNED_BE, ""),
    LOCAL("Hex", "Copy selection size", HEX_COPY_SIZE, ""),
    LOCAL("Hex", "Copy selection", HEX_COPY, "Ctrl+C"),
    LOCAL("Navigation", "Context menu", CONTEXT, "Shift+F10"),
    LOCAL("Copy", "Copy line", COPY_LINE, "Ctrl+C"),
#ifdef CXDEBUGGER_SYMBOLS
    LOCAL("Copy", "Copy module + offset", COPY_MODULE_OFFSET, ""),
#ifdef __linux__
    LOCAL("Navigation", "Add bookmark", ADD_BOOKMARK, "Ctrl+Shift+B"),
#endif
#endif
    LOCAL("Copy", "Copy address", COPY_ADDRESS, ""),
    LOCAL("Copy", "Copy bytes", COPY_BYTES, ""),
    LOCAL("Disasm", "Copy visible listing", CODE_COPY_LISTING, ""),
    LOCAL("Disasm", "Copy visible instructions", CODE_COPY_INSTRUCTIONS, ""),
    LOCAL("Disasm", "Copy visible bytes", CODE_COPY_BYTES, ""),
    LOCAL("Copy", "Copy instruction", COPY_INSTRUCTION, ""),
    LOCAL("Copy", "Copy comment", COPY_COMMENT, ""),
    LOCAL("Copy", "Copy value", COPY_VALUE, ""),
    LOCAL("Copy", "Copy register", COPY_REGISTER, ""),
    LOCAL("Copy", "Copy memory bytes", COPY_MEMORY_BYTES, ""),
    LOCAL("Copy", "Copy SP expression", COPY_SP_EXPRESSION, ""),
    LOCAL("Copy", "Copy frame expression", COPY_FRAME_EXPRESSION, ""),
    LOCAL("Copy", "Copy string", COPY_STRING, ""),
    LOCAL("Copy", "Copy all registers", COPY_ALL, ""),
    LOCAL("Copy", "Copy changed registers", COPY_CHANGED_REGISTERS, ""),
    LOCAL("Copy", "Copy all stack words", COPY_STACK_ALL, ""),
    LOCAL("Copy", "Copy changed stack words", COPY_CHANGED_STACK, ""),
    LOCAL("Copy", "Copy value details", COPY_VALUE_DETAILS, "")
};
#define COUNT G_N_ELEMENTS(commands)
typedef struct { char key[COUNT][64]; } KeyMap;
struct KeyEditor {
    xxwidgets_app *app;
    xxwidgets_widget *owner;
    KeyMap draft, *live;
    GtkStack *stack;
    gulong focus_handler;
    GtkWidget *page, *tree, *search, *capture, *error, *edit[2];
    GtkListStore *model;
    int selected;
    char *backup;
    gsize length;
    gboolean pending;
};
#define TR(s) xxwidgets_app_gettext(e->app, (s))

static KeyMap *current(xxwidgets_widget *owner)
{
    return g_object_get_data(G_OBJECT(xxwidgets_widget_native_handle(owner)), "cx-shortcuts");
}

static char *filename(void)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", "shortcuts.ini", NULL);
}

static void defaults(KeyMap *map)
{
    for (size_t i = 0; i < COUNT; ++i) g_strlcpy(map->key[i], commands[i].initial, sizeof(map->key[i]));
}

static gboolean parse(size_t row, const char *text, unsigned *key, unsigned *mods)
{
    if (xxwidgets_shortcut_parse(text, key, mods) != XXWIDGETS_OK) return FALSE;
    if (!*key) return !*text;
    if (*key == XXWIDGETS_KEY_ENTER && !*mods && !strcmp(commands[row].id, "FOLLOW_OPERAND")) return TRUE;
    /* Keep typing and tab traversal available in the main window. */
    if (*key == XXWIDGETS_KEY_TAB || *key == XXWIDGETS_KEY_ESCAPE) return FALSE;
    return (*mods & (XXWIDGETS_MOD_CTRL | XXWIDGETS_MOD_ALT | XXWIDGETS_MOD_META)) ||
           (*key >= XXWIDGETS_KEY_F1 && *key < XXWIDGETS_KEY_F1 + 24);
}

/* Only these pairs have disjoint focus scopes. */
static int can_share(size_t row, size_t other)
{
    const char *a = commands[row].id, *b = commands[other].id;
    return (!strcmp(a, "GOTO") && !strcmp(b, "FIND_REGISTER")) || (!strcmp(b, "GOTO") && !strcmp(a, "FIND_REGISTER")) ||
           (!strcmp(a, "COPY_LINE") && !strcmp(b, "HEX_COPY")) || (!strcmp(b, "COPY_LINE") && !strcmp(a, "HEX_COPY"));
}

static int conflict(const KeyMap *map, size_t row)
{
    unsigned key, mods;
    if (!parse(row, map->key[row], &key, &mods)) return (int)row;
    if (!key) return -1;
    for (size_t j = 0; j < COUNT; ++j) {
        if (j == row) continue;
        if (can_share(row, j)) continue;
        unsigned other, mask;
        if (parse(j, map->key[j], &other, &mask) && other == key && mask == mods) return (int)j;
    }
    return -1;
}

static gboolean install(xxwidgets_widget *owner, const KeyMap *map)
{
    xxwidgets_shortcut list[COUNT];
    size_t n = 0;
    for (size_t i = 0; i < COUNT; ++i)
        if (commands[i].action) list[n++] = (xxwidgets_shortcut){map->key[i], commands[i].action};
    return xxwidgets_window_set_shortcuts(owner, list, n) == XXWIDGETS_OK;
}

gboolean cx_keys_load(xxwidgets_widget *owner)
{
    KeyMap *map = g_new0(KeyMap, 1);
    defaults(map);
    GKeyFile *ini = g_key_file_new();
    char *path = filename();
    if (g_key_file_load_from_file(ini, path, G_KEY_FILE_NONE, NULL)) {
        gboolean valid = TRUE;
        for (size_t i = 0; i < COUNT; ++i) {
            if (!g_key_file_has_key(ini, "Shortcuts", commands[i].id, NULL)) continue;
            char *value = g_key_file_get_string(ini, "Shortcuts", commands[i].id, NULL);
            if (!value || g_strlcpy(map->key[i], value, sizeof(map->key[i])) >= sizeof(map->key[i])) valid = FALSE;
            g_free(value);
        }
        /* A key saved by an older version takes precedence over a newly
         * introduced default. Keep the new command unbound in that case. */
        static const char *const additions[] = {"STEP_OVER", "STEP_OUT", "RUN_CURSOR", "THREADS", "CALL_STACK", "FORWARD", "PIN_HEX", "LOG", "MEMORY_MAP", "PROCESS_INFO", "BOOKMARKS", "ADD_BOOKMARK",
                                                "HEX_NEXT_CHANGE", "HEX_PREVIOUS_CHANGE", "HEX_FIND", "HEX_FIND_NEXT", "HEX_FIND_PREVIOUS", "STATE_SNAPSHOT", "PC_SYMBOLS", "PC_SOURCE"};
        for (size_t i = 0; valid && i < COUNT; ++i) {
            if (g_key_file_has_key(ini, "Shortcuts", commands[i].id, NULL)) continue;
            for (size_t j = 0; j < G_N_ELEMENTS(additions); ++j) {
                if (strcmp(commands[i].id, additions[j])) continue;
                if (conflict(map, i) >= 0) map->key[i][0] = 0;
                break;
            }
        }
        for (size_t i = 0; valid && i < COUNT; ++i) valid = conflict(map, i) < 0;
        if (!valid) defaults(map);
    }
    g_key_file_unref(ini);
    g_free(path);
    g_object_set_data_full(G_OBJECT(xxwidgets_widget_native_handle(owner)), "cx-shortcuts", map, g_free);
    return install(owner, map);
}

static const char *lookup(void *context, const char *name)
{
    KeyMap *map = context;
    for (size_t i = 0; i < COUNT; ++i)
        if ((!commands[i].action || commands[i].action == ACTION_RUN_CURSOR) && !strcmp(commands[i].name, name)) return map->key[i];
    return NULL;
}

void cx_keys_connect(xxwidgets_widget *owner, xxwidgets_debugger *view)
{
    xxwidgets_debugger_set_shortcut_lookup(view, lookup, current(owner));
}

const char *cx_key(xxwidgets_widget *owner, int action)
{
    KeyMap *map = current(owner);
    for (size_t i = 0; i < COUNT; ++i)
        if (commands[i].action == action && action) return map->key[i];
    return "";
}

const char *cx_key_caption(xxwidgets_widget *owner, int action, const char *label, char *out, size_t capacity)
{
    const char *key = cx_key(owner, action);
    const char *suffix = strstr(label, " (F");
    if (!suffix) {
        if (!*key) return label;
        for (size_t i = 0; i < COUNT; ++i)
            if (commands[i].action == action && !strcmp(key, commands[i].initial)) return label;
    }
    g_snprintf(out, capacity, "%.*s%s%s%s", (int)(suffix ? suffix - label : (int)strlen(label)), label, *key ? " (" : "", key, *key ? ")" : "");
    return out;
}

xxwidgets_status cx_keys_dialog(xxwidgets_app *app, xxwidgets_widget *owner)
{
    KeyEditor editor = {.app = app, .owner = owner, .live = current(owner)};
    xxwidgets_shortcut_edit entries[COUNT];
    for (size_t i = 0; i < COUNT; ++i) {
        unsigned key, mods;
        entries[i].name = xxwidgets_app_gettext(app, commands[i].name);
        entries[i].default_key = commands[i].initial;
        if (!parse(i, editor.live->key[i], &key, &mods) ||
            xxwidgets_shortcut_format(key, mods, entries[i].key, sizeof(entries[i].key)) != XXWIDGETS_OK)
            return XXWIDGETS_INVALID_ARGUMENT;
    }
    int accepted = 0;
    xxwidgets_status status = xxwidgets_shortcuts_editor_scoped(owner, entries, COUNT, &accepted, can_share);
    if (status != XXWIDGETS_OK || !accepted) return status;
    for (size_t i = 0; i < COUNT; ++i) {
        /* Leave a user's spelling of an unchanged binding intact. */
        unsigned key, mods, original, mask;
        gboolean same = parse(i, entries[i].key, &key, &mods) &&
                        parse(i, editor.live->key[i], &original, &mask) && key == original && mods == mask;
        g_strlcpy(editor.draft.key[i], same ? editor.live->key[i] : entries[i].key, sizeof(editor.draft.key[i]));
    }
    if (cx_keys_begin(&editor)) cx_keys_finish(&editor, TRUE);
    return status;
}

enum { GROUP, NAME, BINDING, INITIAL, INDEX };

static void selected(GtkTreeSelection *selection, gpointer data)
{
    KeyEditor *e = data;
    GtkTreeIter iter;
    e->selected = -1;
    if (gtk_tree_selection_get_selected(selection, NULL, &iter))
        gtk_tree_model_get(GTK_TREE_MODEL(e->model), &iter, INDEX, &e->selected, -1);
    gtk_widget_set_sensitive(e->capture, e->selected >= 0);
    for (int i = 0; i < 2; ++i) gtk_widget_set_sensitive(e->edit[i], e->selected >= 0);
    gtk_label_set_text(GTK_LABEL(e->error), "");
    gtk_entry_set_text(GTK_ENTRY(e->capture), e->selected < 0 ? "" : e->draft.key[e->selected]);
}

/* Keep numeric choices distinct, e.g. "Hex 8" must not also select 48. */
static gboolean shortcut_matches(const cx_address_filter *query, const char *folded)
{
    for (char **word = query->words; word && *word; ++word) {
        if (!**word) continue;
        const char *match = strstr(folded, *word);
        size_t length = strlen(*word);
        if (strspn(*word, "0123456789") == length) {
            while (match && ((match > folded && g_ascii_isdigit(match[-1])) || g_ascii_isdigit(match[length])))
                match = strstr(match + 1, *word);
        }
        if (!match) return FALSE;
    }
    return TRUE;
}

static void refresh(GtkWidget *sender, gpointer data)
{
    (void)sender;
    KeyEditor *e = data;
    int previous = e->selected;
    cx_address_filter query = {0};
    cx_filter_set(&query, gtk_entry_get_text(GTK_ENTRY(e->search)), FALSE, FALSE);
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(e->tree));
    gtk_list_store_clear(e->model);
    for (size_t i = 0; i < COUNT; ++i) {
        const char *group = TR(commands[i].group), *name = TR(commands[i].name);
        char *joined = g_strjoin(" ", group, name, commands[i].group, commands[i].name, commands[i].id,
                                   e->draft.key[i], commands[i].initial, NULL);
        char *folded = g_utf8_casefold(joined, -1);
        if (shortcut_matches(&query, folded)) {
            GtkTreeIter iter;
            gtk_list_store_insert_with_values(e->model, &iter, -1, GROUP, group, NAME, name, BINDING, e->draft.key[i],
                                              INITIAL, commands[i].initial, INDEX, (int)i, -1);
            if ((int)i == previous || !gtk_tree_selection_count_selected_rows(selection)) gtk_tree_selection_select_iter(selection, &iter);
        }
        g_free(joined);
        g_free(folded);
    }
    g_strfreev(query.words);
    selected(selection, e);
}

static void assign(KeyEditor *e, const char *sequence)
{
    if (e->selected < 0) return;
    g_strlcpy(e->draft.key[e->selected], sequence, sizeof(e->draft.key[0]));
    int other = conflict(&e->draft, e->selected);
    char *message = other < 0 ? g_strdup("") : g_strdup_printf("%s %s", TR("Already assigned to"), TR(commands[other].name));
    gtk_label_set_text(GTK_LABEL(e->error), message);
    g_free(message);
    GtkTreeIter iter;
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(e->tree));
    if (gtk_tree_selection_get_selected(selection, NULL, &iter)) gtk_list_store_set(e->model, &iter, BINDING, sequence, -1);
    gtk_entry_set_text(GTK_ENTRY(e->capture), sequence);
}

static void key_text(guint key, guint mods, char *text, size_t capacity)
{
    key = xxwidgets_gtk_navigation_key(key);
    const char *name = gdk_keyval_name(key);
    if (key == GDK_KEY_Page_Up) name = "PageUp";
    if (key == GDK_KEY_Page_Down) name = "PageDown";
    if (key == GDK_KEY_KP_Enter || key == GDK_KEY_Return) name = "Enter";
    g_snprintf(text, capacity, "%s%s%s%s%s", mods & GDK_CONTROL_MASK ? "Ctrl+" : "",
               mods & GDK_MOD1_MASK ? "Alt+" : "", mods & GDK_SHIFT_MASK ? "Shift+" : "",
               mods & (GDK_META_MASK | GDK_SUPER_MASK) ? "Meta+" : "", name ? name : "");
}

gboolean cx_local_key_matches(xxwidgets_widget *owner, const char *name, const GdkEventKey *event)
{
    KeyMap *map = current(owner);
    const char *binding = map ? lookup(map, name) : NULL;
    if (!binding || !*binding || event->is_modifier) return FALSE;
    char text[64];
    key_text(gdk_keyval_to_upper((event->state & GDK_CONTROL_MASK) ? cx_dialog_key(event) : event->keyval), event->state & gtk_accelerator_get_default_mod_mask(), text, sizeof(text));
    unsigned key, mods, expected, mask;
    return xxwidgets_shortcut_parse(text, &key, &mods) == XXWIDGETS_OK && key &&
           xxwidgets_shortcut_parse(binding, &expected, &mask) == XXWIDGETS_OK && key == expected && mods == mask;
}

static gboolean capture(GtkWidget *field, GdkEventKey *event, gpointer data)
{
    (void)field;
    KeyEditor *e = data;
    guint key = gdk_keyval_to_upper((event->state & GDK_CONTROL_MASK) ? cx_dialog_key(event) : event->keyval);
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    if (key == GDK_KEY_Tab || key == GDK_KEY_ISO_Left_Tab || key == GDK_KEY_Escape) return FALSE;
    if (event->is_modifier) return TRUE;
    if (!mods && (key == GDK_KEY_Delete || key == GDK_KEY_BackSpace)) {
        assign(e, "");
        return TRUE;
    }
    char text[64];
    key_text(key, mods, text, sizeof(text));
    unsigned code, mask;
    if (e->selected < 0 || !parse(e->selected, text, &code, &mask) || !code) {
        gtk_label_set_text(GTK_LABEL(e->error), TR("Use a function key or a combination with Ctrl, Alt or Meta."));
        return TRUE;
    }
    assign(e, text);
    return TRUE;
}

static void edit_button(GtkButton *button, gpointer data)
{
    KeyEditor *e = data;
    if (e->selected >= 0) assign(e, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "reset")) ? commands[e->selected].initial : "");
}

void cx_keys_reset(KeyEditor *e)
{
    defaults(&e->draft);
    gtk_entry_set_text(GTK_ENTRY(e->search), "");
    gtk_label_set_text(GTK_LABEL(e->error), "");
    refresh(NULL, e);
}

static void focus_action(KeyEditor *e, int index)
{
    GtkTreeModel *model = GTK_TREE_MODEL(e->model);
    GtkTreeIter iter;
    for (gboolean valid = gtk_tree_model_get_iter_first(model, &iter); valid; valid = gtk_tree_model_iter_next(model, &iter)) {
        int id;
        gtk_tree_model_get(model, &iter, INDEX, &id, -1);
        if (id != index) continue;
        GtkTreePath *path = gtk_tree_model_get_path(model, &iter);
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(e->tree), path, NULL, FALSE);
        gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(e->tree), path, NULL, FALSE, 0, 0);
        gtk_tree_path_free(path);
        gtk_widget_grab_focus(e->tree);
        break;
    }
}

/* GtkGrid orders its focus chain by allocation. On the first visit a
 * hidden page has no usable coordinates until the next layout pass. */
static void focus_page(GtkWidget *stack, GtkAllocation *allocation, gpointer data)
{
    (void)allocation;
    KeyEditor *e = data;
    g_signal_handler_disconnect(stack, e->focus_handler);
    e->focus_handler = 0;
    GtkWidget *dialog = gtk_widget_get_toplevel(stack);
    if (GTK_IS_WINDOW(dialog) && !gtk_window_get_focus(GTK_WINDOW(dialog))) {
        GtkWidget *page = gtk_stack_get_visible_child(GTK_STACK(stack));
        if (page) gtk_widget_child_focus(page, GTK_DIR_TAB_FORWARD);
    }
}

static gboolean editor_key(GtkWidget *dialog, GdkEventKey *event, gpointer data)
{
    KeyEditor *e = data;
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(dialog));
    /* Navigation keys must remain assignable in the capture field. */
    if (focus == e->capture) return FALSE;
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    GtkWidget *current = gtk_stack_get_visible_child(e->stack);
    guint key = xxwidgets_gtk_navigation_key(event->keyval);
    if (mods == GDK_CONTROL_MASK && (key == GDK_KEY_Page_Up || key == GDK_KEY_Page_Down)) {
        GList *pages = gtk_container_get_children(GTK_CONTAINER(e->stack));
        GList *start = g_list_find(pages, current), *next = start;
        while (next) {
            if (key == GDK_KEY_Page_Down) next = next->next ? next->next : pages;
            else next = next->prev ? next->prev : g_list_last(pages);
            if (next == start) break;
            if (!gtk_widget_get_visible(next->data)) continue;
            gtk_window_set_focus(GTK_WINDOW(dialog), NULL);
            gtk_stack_set_visible_child(e->stack, next->data);
            if (!e->focus_handler)
                e->focus_handler = g_signal_connect_after(e->stack, "size-allocate", G_CALLBACK(focus_page), e);
            gtk_widget_queue_allocate(GTK_WIDGET(e->stack));
            break;
        }
        g_list_free(pages);
        return TRUE;
    }
    if (current != e->page) return FALSE;
    if (mods == GDK_CONTROL_MASK && cx_dialog_key(event) == GDK_KEY_f) {
        gtk_widget_grab_focus(e->search);
        gtk_editable_select_region(GTK_EDITABLE(e->search), 0, -1);
        return TRUE;
    }
    if (mods || focus != e->search) return FALSE;
    if (event->keyval == GDK_KEY_Escape && *gtk_entry_get_text(GTK_ENTRY(e->search))) {
        gtk_entry_set_text(GTK_ENTRY(e->search), "");
        return TRUE;
    }
    if (cx_filter_result_key(event)) {
        if (e->selected >= 0) focus_action(e, e->selected);
        return TRUE;
    }
    return FALSE;
}

static void start_capture(GtkTreeView *tree, GtkTreePath *path, GtkTreeViewColumn *column, gpointer data)
{
    (void)tree;
    (void)path;
    (void)column;
    gtk_widget_grab_focus(((KeyEditor *)data)->capture);
}

KeyEditor *cx_keys_page(xxwidgets_app *app, xxwidgets_widget *owner, GtkStack *stack, GtkWidget *status)
{
    KeyEditor *e = g_new0(KeyEditor, 1);
    e->app = app;
    e->owner = owner;
    e->stack = stack;
    e->live = current(owner);
    e->draft = *e->live;
    e->selected = -1;
    GtkWidget *page = e->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    g_object_set_data_full(G_OBJECT(stack), "cx-keys-editor", e, g_free);
    gtk_container_set_border_width(GTK_CONTAINER(page), 16);
    gtk_stack_add_titled(stack, page, "Shortcuts", TR("Shortcuts"));
    e->search = gtk_search_entry_new();
    gtk_widget_set_name(e->search, "shortcut-search");
    gtk_entry_set_placeholder_text(GTK_ENTRY(e->search), TR("Search actions or shortcuts"));
    gtk_box_pack_start(GTK_BOX(page), e->search, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_box_pack_start(GTK_BOX(page), scroll, TRUE, TRUE, 0);
    e->model = gtk_list_store_new(5, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT);
    e->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(e->model));
    g_object_unref(e->model);
    gtk_container_add(GTK_CONTAINER(scroll), e->tree);
    const char *titles[] = {"Group", "Action", "Shortcut", "Default"};
    for (int i = 0; i < INDEX; ++i) {
        GtkCellRenderer *cell = gtk_cell_renderer_text_new();
        g_object_set(cell, "xpad", 10, "ypad", 5, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(TR(titles[i]), cell, "text", i, NULL);
        gtk_tree_view_column_set_expand(col, i == NAME);
        gtk_tree_view_column_set_min_width(col, i == NAME ? 220 : 140);
        gtk_tree_view_column_set_resizable(col, TRUE);
        gtk_tree_view_append_column(GTK_TREE_VIEW(e->tree), col);
    }
    gtk_tree_view_set_search_column(GTK_TREE_VIEW(e->tree), NAME);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(page), line, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), gtk_label_new(TR("Shortcut")), FALSE, FALSE, 0);
    e->capture = gtk_entry_new();
    gtk_widget_set_name(e->capture, "shortcut-capture");
    gtk_editable_set_editable(GTK_EDITABLE(e->capture), FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(e->capture), TR("Press a key combination"));
    gtk_box_pack_start(GTK_BOX(line), e->capture, TRUE, TRUE, 0);
    g_signal_connect(e->capture, "key-press-event", G_CALLBACK(capture), e);
    for (int i = 0; i < 2; ++i) {
        GtkWidget *button = e->edit[i] = gtk_button_new_with_label(i ? TR("Reset shortcut") : TR("Clear"));
        g_object_set_data(G_OBJECT(button), "reset", GINT_TO_POINTER(i));
        g_signal_connect(button, "clicked", G_CALLBACK(edit_button), e);
        gtk_box_pack_start(GTK_BOX(line), button, FALSE, FALSE, 0);
    }
    GtkWidget *reset = gtk_button_new_with_label(TR("Reset shortcuts"));
    gtk_box_pack_start(GTK_BOX(line), reset, FALSE, FALSE, 0);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_keys_reset), e);
    e->error = status;
    GtkWidget *hint = gtk_label_new(TR("Ctrl+F to search. Press Enter on an action to edit its shortcut. Delete clears it."));
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "dim-label");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_box_pack_start(GTK_BOX(page), hint, FALSE, FALSE, 0);
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(e->tree));
    gtk_tree_selection_set_mode(selection, GTK_SELECTION_BROWSE);
    g_signal_connect(selection, "changed", G_CALLBACK(selected), e);
    g_signal_connect(e->tree, "row-activated", G_CALLBACK(start_capture), e);
    g_signal_connect(e->search, "changed", G_CALLBACK(refresh), e);
    g_signal_connect(gtk_widget_get_toplevel(page), "key-press-event", G_CALLBACK(editor_key), e);
    refresh(NULL, e);
    return e;
}

/* The Options dialog may still have to roll back the other pages. */
gboolean cx_keys_begin(KeyEditor *e)
{
    gboolean changed = FALSE;
    for (size_t i = 0; i < COUNT; ++i) {
        int j = conflict(&e->draft, i);
        if (j >= 0) {
            if (!e->stack) {
                char *message = g_strdup_printf("%s — %s: %s", TR(commands[i].name), e->draft.key[i],
                    j == (int)i ? TR("Use a function key or a combination with Ctrl, Alt or Meta.") : TR(commands[j].name));
                xxwidgets_text_dialog(e->owner, TR("Shortcuts"), message);
                g_free(message);
                return FALSE;
            }
            gtk_stack_set_visible_child(e->stack, e->page);
            gtk_entry_set_text(GTK_ENTRY(e->search), "");
            /* Prefer the changed command when the other one still uses
             * its original shortcut, even if the filter hid that row. */
            int target = strcmp(e->draft.key[i], e->live->key[i]) ? (int)i : j;
            focus_action(e, target);
            char *message = g_strdup_printf("%s — %s / %s", e->draft.key[i], TR(commands[i].name), TR(commands[j].name));
            gtk_label_set_text(GTK_LABEL(e->error), message);
            g_free(message);
            return FALSE;
        }
        if (strcmp(e->draft.key[i], e->live->key[i])) changed = TRUE;
    }
    if (!changed) return TRUE;
    GKeyFile *ini = g_key_file_new();
    char *path = filename(), *dir = g_path_get_dirname(path);
    gboolean ok = !g_mkdir_with_parents(dir, 0700);
    gboolean malformed = FALSE;
    /* Preserve commands from other builds, including those with symbol support. */
    if (ok && g_file_test(path, G_FILE_TEST_EXISTS)) {
        ok = g_file_get_contents(path, &e->backup, &e->length, NULL);
        if (ok) {
            malformed = memchr(e->backup, 0, e->length) ||
                        !g_key_file_load_from_data(ini, e->backup, e->length,
                                                   G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS, NULL);
            ok = !malformed;
        }
    }
    if (ok) {
        for (size_t i = 0; i < COUNT; ++i) {
            if (strcmp(e->draft.key[i], commands[i].initial))
                g_key_file_set_string(ini, "Shortcuts", commands[i].id, e->draft.key[i]);
            else if (g_key_file_remove_key(ini, "Shortcuts", commands[i].id, NULL)) {
                /* GLib removes only the last occurrence. Avoid reactivating
                 * a shadowed binding when the profile is next loaded. */
                char **remaining = g_key_file_get_keys(ini, "Shortcuts", NULL, NULL);
                if (remaining && g_strv_contains((const gchar *const *)remaining, commands[i].id))
                    g_key_file_set_string(ini, "Shortcuts", commands[i].id, commands[i].initial);
                g_strfreev(remaining);
            }
        }
        ok = install(e->owner, &e->draft) && g_key_file_save_to_file(ini, path, NULL);
    }
    if (!ok) {
        install(e->owner, e->live);
        g_clear_pointer(&e->backup, g_free);
        const char *message = malformed ? TR("Fix the syntax in shortcuts.ini before saving.") : TR("Could not save shortcuts.");
        if (e->stack) {
            gtk_stack_set_visible_child(e->stack, e->page);
            gtk_label_set_text(GTK_LABEL(e->error), message);
        } else xxwidgets_text_dialog(e->owner, TR("Shortcuts"), message);
    }
    e->pending = ok;
    g_free(path);
    g_free(dir);
    g_key_file_unref(ini);
    return ok;
}

gboolean cx_keys_finish(KeyEditor *e, gboolean success)
{
    if (!e->pending) return TRUE;
    gboolean ok = TRUE;
    if (success) *e->live = e->draft;
    else {
        char *path = filename();
        ok = install(e->owner, e->live);
        ok &= e->backup ? g_file_set_contents(path, e->backup, e->length, NULL) : !g_remove(path);
        g_free(path);
    }
    g_clear_pointer(&e->backup, g_free);
    e->pending = FALSE;
    return ok;
}
