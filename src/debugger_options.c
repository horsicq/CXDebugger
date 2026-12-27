/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "debugger_options.h"
#include "address_filter.h"
#include "dialog_key.h"
#include "positive_count.h"
#include "trace_options.h"
#ifdef CXDEBUGGER_SYMBOLS
#include "symbol_options.h"
#endif
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include <xxwidgets/xxwidgets_translation.h>
#include <glib/gstdio.h>
#include <string.h>

#define TR(text) xxwidgets_app_gettext(p->app, (text))
typedef struct { const char *id, *title; } Choice;
static const Choice backends[] = {{"native", "Native debugger"}, {"emulator", "Emulator"}};
static const Choice stops[] = {{"entry", "Program Entry Point"}, {"none", "None (run immediately)"}, {"start", "Process creation (loader)"}};
static const Choice types[] = {{"software", "Software"}, {"hardware", "Hardware"}, {"hidden", "Hidden"}, {"trace", "Trace"}, {"memory", "Memory"}};
static gboolean type_available(int type, gboolean emulate)
{
    if (type <= XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE) return TRUE;
    if (emulate) return type == XXWIDGETS_DEBUGGER_BREAKPOINT_HIDDEN;
#if defined(__linux__) && (defined(__i386__) || defined(__x86_64__))
    return type == XXWIDGETS_DEBUGGER_BREAKPOINT_TRACE || type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY;
#else
    return FALSE;
#endif
}
static const Choice opcodes[] = {{"default", NULL}, {"cc", NULL}, {"f1", NULL}, {"cd03", NULL}, {"0f0b", NULL}, {"f4", NULL}};
static const Choice accesses[] = {{"execute", "Execute"}, {"read", "Read"}, {"write", "Write"}, {"read-write", "Read-write"}};
static const Choice sizes[] = {{"1", "1"}, {"2", "2"}, {"4", "4"}, {"8", "8"}};
static const Choice repeats[] = {{"always", "Always"}, {"once", "One-shot"}, {"count", "Count"}};
static const Choice folders[] = {{"program", "Program folder"}, {"inherit", "Debugger working directory"}, {"custom", "Custom folder"}};
static const Choice profiles[] = {{"auto", "Auto (host CPU)"}, {"intel", "Generic Intel"}, {"amd", "Generic AMD"},
                                  {"generic", "Generic x86"}, {"skylake", "Intel Skylake"}, {"zen4", "AMD Zen 4"}};
static const Choice syntaxes[] = {{"intel", "Intel"}, {"att", "AT&T"}};

#ifdef __linux__
static const struct { const char *key, *title, *group; unsigned flag; } events[] = {
    {"ThreadCreated", "Thread created", "Threads", CX_STOP_THREAD_CREATE},
    {"ThreadExited", "Thread exited", NULL, CX_STOP_THREAD_EXIT},
    {"ModuleLoaded", "Module loaded", "Modules", CX_STOP_LOAD},
    {"ModuleUnloaded", "Module unloaded", NULL, CX_STOP_UNLOAD},
    {"Fork", "Child process created (fork)", "Processes", CX_STOP_FORK},
    {"Exec", "Program image replaced (exec)", NULL, CX_STOP_EXEC}
};
#endif

struct DebuggerPage {
    xxwidgets_app *app;
    DebuggerDefaults *live, draft;
    GtkStack *stack;
    GtkWidget *page, *backend, *stop, *type, *folder, *directory, *browse, *arguments, *profile, *syntax;
    TracePage *trace;
#ifdef CXDEBUGGER_SYMBOLS
    SymbolPage *symbols;
#endif
    GtkWidget *capture, *exitkill, *auto_pages, *error;
    GtkWidget *memory_access, *memory_size;
    GtkWidget *bp_page, *opcode, *access, *size, *repeat, *count;
#ifdef __linux__
    GtkWidget *search, *matches, *choices[sizeof(((cx_stop_rules *)0)->action)];
    int last_signal;
    GtkWidget *event_checks[G_N_ELEMENTS(events)];
#endif
    gboolean pending;
    char *backup;
    gsize length;
};

static char *filename(void)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", "debugger.ini", NULL);
}

static int read_choice(GKeyFile *file, const char *group, const char *name, const Choice *values, size_t count)
{
    char *value = g_key_file_get_string(file, group, name, NULL);
    size_t i = 0;
    while (i < count && g_strcmp0(value, values[i].id)) ++i;
    g_free(value);
    return i < count ? (int)i : 0;
}

#ifdef __linux__
static const Choice actions[] = {{"stop", "Stop"}, {"pass", "Pass to program"}, {"ignore", "Ignore"}};

static void load_signals(GKeyFile *file, cx_stop_rules *rules)
{
    for (int i = 1; i <= SIGRTMAX && i < (int)sizeof(rules->action); ++i) {
        char name[32];
        cx_signal_name(i, name);
        rules->action[i] = i == SIGKILL ? CX_SIGNAL_PASS : read_choice(file, "Signals", name, actions, G_N_ELEMENTS(actions));
    }
}

static void filter_signals(GtkEditable *entry, gpointer data)
{
    DebuggerPage *p = data;
    cx_address_filter query = {0};
    cx_filter_set(&query, gtk_entry_get_text(GTK_ENTRY(entry)), FALSE, FALSE);
    guint64 number = 0;
    for (char **word = query.words; *word; ++word) {
        if (!**word) continue;
        guint64 exact = 0;
        if (!(*word)[strspn(*word, "0123456789")]) {
            exact = g_ascii_strtoull(*word, NULL, 10);
            if (!exact) exact = G_MAXUINT64;
        } else if (g_str_has_prefix(*word, "sig")) {
            /* SIGRTMIN+1 must not match SIGRTMIN+10 through +19. */
            for (int i = 1; i <= p->last_signal; ++i) {
                if (!g_ascii_strcasecmp(*word, gtk_widget_get_name(p->choices[i]))) {
                    exact = i;
                    break;
                }
            }
        }
        if (exact) {
            number = number && number != exact ? G_MAXUINT64 : exact;
            **word = 0;
        }
    }
    int count = 0;
    for (int i = 1; i <= p->last_signal; ++i) {
        GtkWidget *row = gtk_widget_get_parent(p->choices[i]);
        gboolean visible = (!number || number == (guint64)i) && cx_filter_text(&query, g_object_get_data(G_OBJECT(row), "search"));
        gtk_widget_set_visible(row, visible);
        if (visible) ++count;
    }
    char summary[32];
    g_snprintf(summary, sizeof(summary), "%d / %d", count, p->last_signal);
    gtk_label_set_text(GTK_LABEL(p->matches), count ? summary : TR("No matches"));
    g_strfreev(query.words);
}

static gboolean signal_key(GtkWindow *window, GdkEventKey *event, DebuggerPage *p)
{
    if (g_strcmp0(gtk_stack_get_visible_child_name(p->stack), "Signals")) return FALSE;
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    if (mods == GDK_CONTROL_MASK && cx_dialog_key(event) == GDK_KEY_f) {
        gtk_widget_grab_focus(p->search);
        gtk_editable_select_region(GTK_EDITABLE(p->search), 0, -1);
        return TRUE;
    }
    if (mods) return FALSE;
    if (event->keyval == GDK_KEY_Escape && *gtk_entry_get_text(GTK_ENTRY(p->search))) {
        gtk_entry_set_text(GTK_ENTRY(p->search), "");
        gtk_widget_grab_focus(p->search);
        return TRUE;
    }
    if (gtk_window_get_focus(window) != p->search || !cx_filter_result_key(event)) return FALSE;
    for (int i = 1; i <= p->last_signal; ++i) {
        GtkWidget *choice = p->choices[i];
        if (gtk_widget_get_visible(gtk_widget_get_parent(choice)) && gtk_widget_is_sensitive(choice)) {
            gtk_widget_grab_focus(choice);
            break;
        }
    }
    return TRUE;
}

void cx_signals_reset(DebuggerPage *p)
{
    gtk_entry_set_text(GTK_ENTRY(p->search), "");
    for (int i = 1; i <= p->last_signal; ++i)
        gtk_combo_box_set_active(GTK_COMBO_BOX(p->choices[i]), i == SIGKILL ? CX_SIGNAL_PASS : CX_SIGNAL_STOP);
}

static void signals_page(DebuggerPage *p)
{
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
    gtk_container_set_border_width(GTK_CONTAINER(page), 16);
    gtk_stack_add_titled(p->stack, page, "Signals", TR("Signals"));
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(page), top, FALSE, FALSE, 0);
    p->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(p->search), TR("Filter by signal name, number or description"));
    gtk_widget_set_tooltip_text(p->search, TR("Filter rows (Ctrl+F)"));
    gtk_box_pack_start(GTK_BOX(top), p->search, TRUE, TRUE, 0);
    p->matches = gtk_label_new(NULL);
    gtk_box_pack_start(GTK_BOX(top), p->matches, FALSE, FALSE, 0);
    GtkWidget *reset = gtk_button_new_with_label("Reset signals");
    gtk_box_pack_end(GTK_BOX(top), reset, FALSE, FALSE, 0);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_box_pack_start(GTK_BOX(page), scroll, TRUE, TRUE, 0);
    GtkWidget *rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_container_set_border_width(GTK_CONTAINER(rows), 8);
    gtk_container_add(GTK_CONTAINER(scroll), rows);
    p->last_signal = MIN(SIGRTMAX, (int)G_N_ELEMENTS(p->choices) - 1);
    for (int i = 1; i <= p->last_signal; ++i) {
        char name[32], caption[64];
        cx_signal_name(i, name);
        g_snprintf(caption, sizeof(caption), "%2d   %s", i, name);
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_box_pack_start(GTK_BOX(rows), row, FALSE, FALSE, 0);
        GtkWidget *label = gtk_label_new(caption);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_label_set_width_chars(GTK_LABEL(label), 20);
        gtk_box_pack_start(GTK_BOX(row), label, FALSE, FALSE, 0);
        const char *description = i == SIGKILL ? TR("Cannot be intercepted") :
                                  i >= SIGRTMIN ? TR("Real-time signal") :
                                  i >= 32 ? TR("Reserved by libc") : TR(g_strsignal(i));
        GtkWidget *detail = gtk_label_new(description);
        gtk_label_set_xalign(GTK_LABEL(detail), 0);
        gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
        gtk_style_context_add_class(gtk_widget_get_style_context(detail), "dim-label");
        gtk_box_pack_start(GTK_BOX(row), detail, TRUE, TRUE, 0);
        char *key = g_strconcat(caption, " ", description, NULL);
        g_object_set_data_full(G_OBJECT(row), "search", g_utf8_casefold(key, -1), g_free);
        g_free(key);
        GtkWidget *choice = p->choices[i] = gtk_combo_box_text_new();
        gtk_widget_set_name(choice, name);
        gtk_label_set_mnemonic_widget(GTK_LABEL(label), choice);
        for (size_t j = 0; j < G_N_ELEMENTS(actions); ++j)
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(choice), actions[j].id, TR(actions[j].title));
        gtk_combo_box_set_active(GTK_COMBO_BOX(choice), p->live->rules.action[i]);
        gtk_widget_set_sensitive(choice, i != SIGKILL);
        gtk_box_pack_end(GTK_BOX(row), choice, FALSE, FALSE, 0);
    }
    GtkWidget *note = gtk_label_new("Native Linux execution only. Step and Trace stop on signals.");
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(page), note, FALSE, FALSE, 0);
    g_signal_connect(p->search, "changed", G_CALLBACK(filter_signals), p);
    filter_signals(GTK_EDITABLE(p->search), p);
    g_signal_connect(gtk_widget_get_toplevel(page), "key-press-event", G_CALLBACK(signal_key), p);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_signals_reset), p);
}
#endif

static gboolean disabled(GKeyFile *file, const char *name)
{
    GError *error = NULL;
    gboolean enabled = g_key_file_get_boolean(file, "Debugger", name, &error);
    gboolean off = !error && !enabled;
    g_clear_error(&error);
    return off;
}

static gboolean valid_arguments(const char *text)
{
    int argc = 0;
    char **argv = NULL;
    char error[192];
    xxwidgets_status status = xxwidgets_debugger_arguments_parse("program", text, &argc, &argv, error, sizeof(error));
    xxwidgets_debugger_arguments_free(argc, argv);
    return status == XXWIDGETS_OK;
}

void cx_debugger_defaults_load(DebuggerDefaults *defaults)
{
    *defaults = (DebuggerDefaults){0};
    defaults->bp.count = 1;
    xxwidgets_debugger_project_settings *s = &defaults->project;
    GKeyFile *file = g_key_file_new();
    char *path = filename();
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL)) {
        s->emulate = read_choice(file, "Debugger", "Backend", backends, G_N_ELEMENTS(backends));
        s->breakpoint = read_choice(file, "Debugger", "InitialStop", stops, G_N_ELEMENTS(stops));
        s->breakpoint_type = read_choice(file, "Debugger", "BreakpointType", types, G_N_ELEMENTS(types));
        if (!type_available(s->breakpoint_type, s->emulate)) s->breakpoint_type = 0;
        BreakpointDefaults *bp = &defaults->bp;
        bp->encoding = read_choice(file, "Breakpoints", "SoftwareOpcode", opcodes, G_N_ELEMENTS(opcodes));
        bp->access = read_choice(file, "Breakpoints", "HardwareAccess", accesses, G_N_ELEMENTS(accesses));
        if (!s->emulate && bp->access == XXWIDGETS_DEBUGGER_BREAKPOINT_READ) bp->access = XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE;
        bp->size_index = read_choice(file, "Breakpoints", "HardwareSize", sizes, G_N_ELEMENTS(sizes));
        bp->memory_access = read_choice(file, "Breakpoints", "MemoryAccess", accesses, G_N_ELEMENTS(accesses));
        bp->memory_size = read_choice(file, "Breakpoints", "MemorySize", sizes, G_N_ELEMENTS(sizes));
        bp->repeat = read_choice(file, "Breakpoints", "Repeat", repeats, G_N_ELEMENTS(repeats));
        char *count = g_key_file_get_string(file, "Breakpoints", "Count", NULL);
        if (!cx_positive_count(count, &bp->count) && bp->repeat == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT)
            bp->repeat = XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS;
        g_free(count);
        s->cpu_profile = read_choice(file, "Debugger", "CPU", profiles, G_N_ELEMENTS(profiles));
        s->att_syntax = read_choice(file, "Debugger", "Syntax", syntaxes, G_N_ELEMENTS(syntaxes));
        s->inherit_stdio = disabled(file, "CaptureOutput");
        s->keep_on_exit = disabled(file, "ExitKill");
        s->auto_pages = g_key_file_get_boolean(file, "Debugger", "AutoPages", NULL);
        defaults->directory = read_choice(file, "Debugger", "DirectoryMode", folders, G_N_ELEMENTS(folders));
        if (defaults->directory == CX_DIR_CUSTOM) {
            char *dir = g_key_file_get_string(file, "Debugger", "Directory", NULL);
            if (dir && g_path_is_absolute(dir) && strlen(dir) < sizeof(s->working_directory) && g_file_test(dir, G_FILE_TEST_IS_DIR))
                strcpy(s->working_directory, dir);
            else defaults->directory = CX_DIR_PROGRAM;
            g_free(dir);
        }
        char *args = g_key_file_get_string(file, "Debugger", "Arguments", NULL);
        if (args && strlen(args) < sizeof(s->arguments) && valid_arguments(args)) strcpy(s->arguments, args);
        g_free(args);
    }
#ifdef __linux__
    load_signals(file, &defaults->rules);
    for (size_t i = 0; i < G_N_ELEMENTS(events); ++i)
        if (g_key_file_get_boolean(file, "Events", events[i].key, NULL)) defaults->rules.events |= events[i].flag;
#endif
    cx_trace_load(file, &defaults->trace);
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbol_options_load(file, &defaults->symbols);
#endif
    g_key_file_unref(file);
    g_free(path);
}

static void sync_controls(GtkComboBox *sender, gpointer data)
{
    DebuggerPage *p = data;
    gboolean emulate = gtk_combo_box_get_active(GTK_COMBO_BOX(p->backend)) == 1;
    gboolean custom = gtk_combo_box_get_active(GTK_COMBO_BOX(p->folder)) == CX_DIR_CUSTOM;
    if (GTK_WIDGET(sender) == p->backend) {
        int type = gtk_combo_box_get_active(GTK_COMBO_BOX(p->type));
        gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(p->type));
        for (size_t i = 0; i < G_N_ELEMENTS(types); ++i)
            if (type_available((int)i, emulate)) gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(p->type), types[i].id, TR(types[i].title));
        gtk_combo_box_set_active(GTK_COMBO_BOX(p->type), type >= 0 && type < 2 ? type : 0);
    }
    gtk_widget_set_sensitive(p->directory, custom);
    gtk_widget_set_sensitive(p->browse, custom);
    gtk_widget_set_sensitive(p->capture, !emulate);
    gtk_widget_set_sensitive(p->exitkill, !emulate);
    gtk_widget_set_sensitive(p->auto_pages, !emulate);
}

static void populate(DebuggerPage *p, const DebuggerDefaults *defaults)
{
    const xxwidgets_debugger_project_settings *s = &defaults->project;
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->backend), s->emulate);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->stop), s->breakpoint);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(p->type), types[s->breakpoint_type].id);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->profile), s->cpu_profile);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->syntax), s->att_syntax);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->folder), defaults->directory);
    gtk_entry_set_text(GTK_ENTRY(p->directory), s->working_directory);
    gtk_entry_set_text(GTK_ENTRY(p->arguments), s->arguments);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->capture), !s->inherit_stdio);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->exitkill), !s->keep_on_exit);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->auto_pages), s->auto_pages);
    gtk_label_set_text(GTK_LABEL(p->error), "");
}

#ifdef CXDEBUGGER_SYMBOLS
void cx_symbol_reset(DebuggerPage *p)
{
    cx_symbols_page_reset(p->symbols);
}
#endif

void cx_trace_reset(DebuggerPage *p)
{
    cx_trace_page_reset(p->trace);
}

void cx_debugger_reset(DebuggerPage *p)
{
    populate(p, &(DebuggerDefaults){0});
}

static void folder_response(GtkDialog *dialog, gint response, gpointer data)
{
    DebuggerPage *p = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        char *dir = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (dir && g_utf8_validate(dir, -1, NULL)) gtk_entry_set_text(GTK_ENTRY(p->directory), dir);
        g_free(dir);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void browse(GtkButton *button, gpointer data)
{
    (void)button;
    DebuggerPage *p = data;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(TR("Select Folder"), GTK_WINDOW(gtk_widget_get_toplevel(p->page)),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("_Select"), GTK_RESPONSE_ACCEPT, NULL);
    const char *current = gtk_entry_get_text(GTK_ENTRY(p->directory));
    if (g_path_is_absolute(current)) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), current);
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(folder_response), p);
    gtk_widget_show(dialog);
}

static void field(GtkGrid *grid, int row, const char *name, GtkWidget *control)
{
    GtkWidget *label = gtk_label_new(name);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), control);
    gtk_widget_set_hexpand(control, TRUE);
    gtk_grid_attach(grid, label, 0, row, 1, 1);
    gtk_grid_attach(grid, control, 1, row, 1, 1);
}

static GtkWidget *grid_combo(DebuggerPage *p, GtkGrid *grid, int row, const char *name, const Choice *choices, size_t count)
{
    GtkWidget *box = gtk_combo_box_text_new();
    gtk_widget_set_name(box, name);
    for (size_t i = 0; i < count; ++i)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(box), choices[i].id, TR(choices[i].title ? choices[i].title : cx_encoding_name((int)i)));
    field(grid, row, TR(name), box);
    return box;
}

static void section(GtkGrid *grid, int row, const char *text)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
    gtk_label_set_attributes(GTK_LABEL(label), attrs);
    pango_attr_list_unref(attrs);
    if (row) gtk_widget_set_margin_top(label, 6);
    gtk_grid_attach(grid, label, 0, row, 2, 1);
}

#ifdef __linux__
void cx_events_reset(DebuggerPage *p)
{
    for (size_t i = 0; i < G_N_ELEMENTS(events); ++i)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->event_checks[i]), FALSE);
}

static void events_page(DebuggerPage *p)
{
    GtkWidget *page = gtk_grid_new();
    GtkGrid *grid = GTK_GRID(page);
    gtk_container_set_border_width(GTK_CONTAINER(page), 16);
    gtk_grid_set_row_spacing(grid, 8);
    gtk_stack_add_titled(p->stack, page, "Events", TR("Events"));
    GtkWidget *intro = gtk_label_new("Stop execution on selected Linux events");
    gtk_widget_set_halign(intro, GTK_ALIGN_START);
    gtk_grid_attach(grid, intro, 0, 0, 2, 1);
    int row = 1;
    for (size_t i = 0; i < G_N_ELEMENTS(events); ++i) {
        if (events[i].group) section(grid, row++, events[i].group);
        GtkWidget *check = p->event_checks[i] = gtk_check_button_new_with_label(events[i].title);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(check), (p->live->rules.events & events[i].flag) != 0);
        gtk_grid_attach(grid, check, 0, row++, 2, 1);
    }
    const char *notes[] = {"After fork, the debugger stays with the parent process.",
                           "Module tracking can slow execution. Changes take effect on resume."};
    for (size_t i = 0; i < G_N_ELEMENTS(notes); ++i) {
        GtkWidget *note = gtk_label_new(notes[i]);
        gtk_widget_set_halign(note, GTK_ALIGN_START);
        gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
        gtk_grid_attach(grid, note, 0, row++, 2, 1);
    }
    GtkWidget *reset = gtk_button_new_with_label("Reset events");
    gtk_widget_set_hexpand(reset, TRUE);
    gtk_widget_set_halign(reset, GTK_ALIGN_END);
    gtk_grid_attach(grid, reset, 0, row, 2, 1);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_events_reset), p);
}
#endif

static void bp_sensitivity(GtkComboBox *sender, gpointer data)
{
    DebuggerPage *p = data;
    (void)sender;
    const char *access = gtk_combo_box_get_active_id(GTK_COMBO_BOX(p->access));
    gtk_widget_set_sensitive(p->size, access && strcmp(access, "execute"));
    if (p->memory_access) {
        gboolean native = gtk_combo_box_get_active(GTK_COMBO_BOX(p->backend)) == 0;
        gtk_widget_set_sensitive(p->memory_access, native);
        gtk_widget_set_sensitive(p->memory_size, native && gtk_combo_box_get_active(GTK_COMBO_BOX(p->memory_access)) > 0);
    }
    gtk_widget_set_sensitive(p->count, gtk_combo_box_get_active(GTK_COMBO_BOX(p->repeat)) == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT);
    gtk_label_set_text(GTK_LABEL(p->error), "");
}

static void bp_backend(GtkComboBox *sender, gpointer data)
{
    DebuggerPage *p = data;
    gboolean emulate = gtk_combo_box_get_active(sender) == 1;
    char *id = g_strdup(gtk_combo_box_get_active_id(GTK_COMBO_BOX(p->access)));
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(p->access));
    for (size_t i = 0; i < G_N_ELEMENTS(accesses); ++i) {
        if (!emulate && i == XXWIDGETS_DEBUGGER_BREAKPOINT_READ) continue;
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(p->access), accesses[i].id, TR(accesses[i].title));
    }
    if (!id || !gtk_combo_box_set_active_id(GTK_COMBO_BOX(p->access), id))
        gtk_combo_box_set_active(GTK_COMBO_BOX(p->access), 0);
    g_free(id);
}

static void populate_bp(DebuggerPage *p, const BreakpointDefaults *bp)
{
    char count[32];
    g_snprintf(count, sizeof(count), "%" G_GUINT64_FORMAT, (guint64)bp->count);
    if (p->memory_access) {
        gtk_combo_box_set_active(GTK_COMBO_BOX(p->memory_access), bp->memory_access);
        gtk_combo_box_set_active(GTK_COMBO_BOX(p->memory_size), bp->memory_size);
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->opcode), bp->encoding);
    gtk_combo_box_set_active_id(GTK_COMBO_BOX(p->access), accesses[bp->access].id);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->size), bp->size_index);
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->repeat), bp->repeat);
    gtk_entry_set_text(GTK_ENTRY(p->count), count);
    bp_sensitivity(NULL, p);
}

void cx_breakpoints_reset(DebuggerPage *p)
{
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->type), 0);
    populate_bp(p, &(BreakpointDefaults){.count = 1});
}

static void breakpoints_page(DebuggerPage *p)
{
    p->bp_page = gtk_grid_new();
    GtkGrid *grid = GTK_GRID(p->bp_page);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    gtk_grid_set_row_spacing(grid, 8);
    gtk_grid_set_column_spacing(grid, 20);
    gtk_stack_add_titled(p->stack, p->bp_page, "Breakpoints", TR("Breakpoints"));
    section(grid, 0, "New breakpoints");
    GtkWidget *type = grid_combo(p, grid, 1, "Default breakpoint type", NULL, 0);
    gtk_combo_box_set_model(GTK_COMBO_BOX(type), gtk_combo_box_get_model(GTK_COMBO_BOX(p->type)));
    g_object_bind_property(p->type, "active", type, "active", G_BINDING_BIDIRECTIONAL | G_BINDING_SYNC_CREATE);
    p->repeat = grid_combo(p, grid, 2, "Hit policy", repeats, G_N_ELEMENTS(repeats));
    p->count = gtk_entry_new();
    gtk_entry_set_input_purpose(GTK_ENTRY(p->count), GTK_INPUT_PURPOSE_DIGITS);
    field(grid, 3, "Hit count", p->count);
    section(grid, 4, "Software breakpoints");
    p->opcode = grid_combo(p, grid, 5, "Instruction (x86)", opcodes, G_N_ELEMENTS(opcodes));
    section(grid, 6, "Hardware breakpoints");
    p->access = grid_combo(p, grid, 7, "Access", NULL, 0);
    p->size = grid_combo(p, grid, 8, "Data size (bytes)", sizes, G_N_ELEMENTS(sizes));
    int row = 9;
#if defined(__linux__) && (defined(__i386__) || defined(__x86_64__))
    section(grid, row++, TR("Native Linux · Trace and Memory"));
    p->memory_access = grid_combo(p, grid, row++, "Memory access", accesses, G_N_ELEMENTS(accesses));
    p->memory_size = grid_combo(p, grid, row++, "Memory size (bytes)", sizes, G_N_ELEMENTS(sizes));
    g_signal_connect(p->memory_access, "changed", G_CALLBACK(bp_sensitivity), p);
    GtkWidget *note = gtk_label_new(TR("Enable the ELF helper in Debugger for one writable data page. Registered pages also support mprotect. Other addresses and Trace use single stepping."));
    gtk_label_set_line_wrap(GTK_LABEL(note), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(note), 55);
#else
    GtkWidget *note = gtk_label_new("Only supported settings are used. Existing breakpoints stay unchanged.");
#endif
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
    gtk_grid_attach(grid, note, 0, row++, 2, 1);
    GtkWidget *reset = gtk_button_new_with_label("Reset breakpoints");
    gtk_widget_set_halign(reset, GTK_ALIGN_END);
    gtk_grid_attach(grid, reset, 0, row, 2, 1);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_breakpoints_reset), p);
    g_signal_connect(p->access, "changed", G_CALLBACK(bp_sensitivity), p);
    g_signal_connect(p->repeat, "changed", G_CALLBACK(bp_sensitivity), p);
    g_signal_connect(p->backend, "changed", G_CALLBACK(bp_backend), p);
    bp_backend(GTK_COMBO_BOX(p->backend), p);
    populate_bp(p, &p->live->bp);
}

DebuggerPage *cx_debugger_page(xxwidgets_app *app, GtkStack *stack, DebuggerDefaults *defaults, GtkWidget *status)
{
    DebuggerPage *p = g_new0(DebuggerPage, 1);
    p->app = app;
    p->live = defaults;
    p->error = status;
    p->stack = stack;
    p->page = gtk_grid_new();
    g_object_set_data_full(G_OBJECT(stack), "cx-debugger-page", p, g_free);
    gtk_stack_add_titled(stack, p->page, "Debugger", TR("Debugger"));
    GtkGrid *grid = GTK_GRID(p->page);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    gtk_grid_set_column_spacing(grid, 20);
    gtk_grid_set_row_spacing(grid, 7);
    section(grid, 0, "New debug projects");
    p->backend = grid_combo(p, grid, 1, "Debugger backend", backends, G_N_ELEMENTS(backends));
    p->folder = grid_combo(p, grid, 2, "Working directory", folders, G_N_ELEMENTS(folders));
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    p->directory = gtk_entry_new();
    p->browse = gtk_button_new_with_label("Folder...");
    gtk_box_pack_start(GTK_BOX(line), p->directory, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(line), p->browse, FALSE, FALSE, 0);
    gtk_grid_attach(grid, line, 1, 3, 1, 1);
    p->arguments = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(p->arguments), TR("Optional arguments for the project dialog"));
    field(grid, 4, "Arguments", p->arguments);
    section(grid, 5, "Execution");
    p->stop = grid_combo(p, grid, 6, "Initial stop", stops, G_N_ELEMENTS(stops));
    p->type = grid_combo(p, grid, 7, "Default breakpoint type", types, 2);
    p->profile = grid_combo(p, grid, 8, "Disassembler (x86 CPU)", profiles, G_N_ELEMENTS(profiles));
    p->syntax = grid_combo(p, grid, 9, "Assembly syntax (x86)", syntaxes, G_N_ELEMENTS(syntaxes));
    section(grid, 10, "Native Linux launches");
    p->capture = gtk_check_button_new_with_label("Capture program output");
    p->exitkill = gtk_check_button_new_with_label("Kill target if tracer exits (PTRACE_O_EXITKILL)");
    gtk_grid_attach(grid, p->capture, 0, 11, 2, 1);
    gtk_grid_attach(grid, p->exitkill, 0, 12, 2, 1);
    p->auto_pages = gtk_check_button_new_with_label(TR("Use mprotect for ELF data, heap and stack"));
    gtk_widget_set_tooltip_text(p->auto_pages, TR("Monitor up to 64 private writable pages in a dynamic Linux ELF. Adds a helper thread."));
    gtk_grid_attach(grid, p->auto_pages, 0, 13, 2, 1);
    GtkWidget *note = gtk_label_new("Always enabled for thread and exec events: PTRACE_O_TRACECLONE, PTRACE_O_TRACEEXEC");
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(note), "dim-label");
    gtk_grid_attach(grid, note, 0, 14, 2, 1);
    GtkWidget *reset = gtk_button_new_with_label("Reset Debugger");
    gtk_widget_set_halign(reset, GTK_ALIGN_END);
    gtk_grid_attach(grid, reset, 0, 15, 2, 1);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_debugger_reset), p);
    g_signal_connect(p->browse, "clicked", G_CALLBACK(browse), p);
    g_signal_connect(p->backend, "changed", G_CALLBACK(sync_controls), p);
    g_signal_connect(p->folder, "changed", G_CALLBACK(sync_controls), p);
    populate(p, defaults);
#ifdef __linux__
    signals_page(p);
    events_page(p);
#endif
    breakpoints_page(p);
    p->trace = cx_trace_page(app, stack, &defaults->trace, status);
#ifdef CXDEBUGGER_SYMBOLS
    p->symbols = cx_symbols_page(app, stack, &defaults->symbols, defaults->symbol_stopped, status);
#endif
    return p;
}

static gboolean reject(DebuggerPage *p, GtkWidget *widget, const char *reason)
{
    gtk_stack_set_visible_child(p->stack, p->page);
    gtk_widget_grab_focus(widget);
    gtk_label_set_text(GTK_LABEL(p->error), TR(reason));
    return FALSE;
}

static int active(GtkWidget *combo)
{
    int index = gtk_combo_box_get_active(GTK_COMBO_BOX(combo));
    return index < 0 ? 0 : index;
}

gboolean cx_debugger_begin(DebuggerPage *p)
{
    gtk_label_set_text(GTK_LABEL(p->error), "");
    p->draft = (DebuggerDefaults){0};
    xxwidgets_debugger_project_settings *s = &p->draft.project;
    s->emulate = active(p->backend);
    s->breakpoint = active(p->stop);
    const char *selected_type = gtk_combo_box_get_active_id(GTK_COMBO_BOX(p->type));
    for (size_t i = 0; i < G_N_ELEMENTS(types); ++i)
        if (!g_strcmp0(selected_type, types[i].id) && type_available((int)i, s->emulate)) s->breakpoint_type = (int)i;
    s->cpu_profile = active(p->profile);
    s->att_syntax = active(p->syntax);
    s->inherit_stdio = !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->capture));
    s->keep_on_exit = !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->exitkill));
    s->auto_pages = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->auto_pages));
    p->draft.directory = active(p->folder);
    if (p->draft.directory == CX_DIR_CUSTOM) {
        const char *dir = gtk_entry_get_text(GTK_ENTRY(p->directory));
        if (!g_path_is_absolute(dir) || strlen(dir) >= sizeof(s->working_directory) || !g_file_test(dir, G_FILE_TEST_IS_DIR))
            return reject(p, p->directory, "Choose an existing absolute folder.");
        strcpy(s->working_directory, dir);
    }
    const char *args = gtk_entry_get_text(GTK_ENTRY(p->arguments));
    if (strlen(args) >= sizeof(s->arguments) || !valid_arguments(args))
        return reject(p, p->arguments, "Check argument length and quoting.");
    strcpy(s->arguments, args);
    gboolean changed = p->draft.directory != p->live->directory || memcmp(s, &p->live->project, sizeof(*s));
    p->draft.revision = p->live->revision + changed;
    BreakpointDefaults *bp = &p->draft.bp;
    if (p->memory_access) {
        bp->memory_access = active(p->memory_access);
        bp->memory_size = active(p->memory_size);
    }
    bp->encoding = active(p->opcode);
    bp->size_index = active(p->size);
    bp->repeat = active(p->repeat);
    const char *access = gtk_combo_box_get_active_id(GTK_COMBO_BOX(p->access));
    for (size_t i = 0; i < G_N_ELEMENTS(accesses); ++i)
        if (!g_strcmp0(accesses[i].id, access)) bp->access = (int)i;
    if (!cx_positive_count(gtk_entry_get_text(GTK_ENTRY(p->count)), &bp->count)) {
        if (bp->repeat == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT) {
            gtk_stack_set_visible_child(p->stack, p->bp_page);
            gtk_widget_grab_focus(p->count);
            gtk_label_set_text(GTK_LABEL(p->error), TR("Breakpoint count must be a positive decimal number."));
            return FALSE;
        }
        bp->count = 1;
    }
    gboolean bp_changed = s->breakpoint_type != p->live->project.breakpoint_type || memcmp(bp, &p->live->bp, sizeof(*bp));
    p->draft.bp_revision = p->live->bp_revision + bp_changed;
    changed |= bp_changed;
    if (!cx_trace_read(p->trace, &p->draft.trace)) return FALSE;
    gboolean trace_changed = memcmp(&p->draft.trace, &p->live->trace, sizeof(p->draft.trace)) != 0;
    p->draft.trace_revision = p->live->trace_revision + trace_changed;
    changed |= trace_changed;
#ifdef CXDEBUGGER_SYMBOLS
    p->draft.symbol_stopped = p->live->symbol_stopped;
    if (!cx_symbols_page_read(p->symbols, &p->draft.symbols)) return FALSE;
    changed |= memcmp(&p->draft.symbols, &p->live->symbols, sizeof(cx_symbol_options)) != 0;
#endif
#ifdef __linux__
    p->draft.worker = p->live->worker;
    for (int i = 1; i <= p->last_signal; ++i)
        p->draft.rules.action[i] = active(p->choices[i]);
    for (size_t i = 0; i < G_N_ELEMENTS(events); ++i)
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->event_checks[i]))) p->draft.rules.events |= events[i].flag;
    changed |= memcmp(&p->draft.rules, &p->live->rules, sizeof(cx_stop_rules)) != 0;
#endif
    if (!changed) return TRUE;

    GKeyFile *file = g_key_file_new();
    cx_trace_save(file, &p->draft.trace);
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbol_options_save(file, &p->draft.symbols);
#endif
    g_key_file_set_string(file, "Debugger", "Backend", backends[s->emulate].id);
    g_key_file_set_string(file, "Debugger", "DirectoryMode", folders[p->draft.directory].id);
    g_key_file_set_string(file, "Debugger", "Directory", s->working_directory);
    g_key_file_set_string(file, "Debugger", "Arguments", s->arguments);
    g_key_file_set_string(file, "Debugger", "InitialStop", stops[s->breakpoint].id);
    g_key_file_set_string(file, "Debugger", "BreakpointType", types[s->breakpoint_type].id);
    g_key_file_set_string(file, "Breakpoints", "SoftwareOpcode", opcodes[bp->encoding].id);
    g_key_file_set_string(file, "Breakpoints", "HardwareAccess", accesses[bp->access].id);
    g_key_file_set_string(file, "Breakpoints", "MemoryAccess", accesses[bp->memory_access].id);
    g_key_file_set_string(file, "Breakpoints", "MemorySize", sizes[bp->memory_size].id);
    g_key_file_set_string(file, "Breakpoints", "HardwareSize", sizes[bp->size_index].id);
    g_key_file_set_string(file, "Breakpoints", "Repeat", repeats[bp->repeat].id);
    g_key_file_set_uint64(file, "Breakpoints", "Count", bp->count);
    g_key_file_set_string(file, "Debugger", "CPU", profiles[s->cpu_profile].id);
    g_key_file_set_string(file, "Debugger", "Syntax", syntaxes[s->att_syntax].id);
    g_key_file_set_boolean(file, "Debugger", "CaptureOutput", !s->inherit_stdio);
    g_key_file_set_boolean(file, "Debugger", "ExitKill", !s->keep_on_exit);
    g_key_file_set_boolean(file, "Debugger", "AutoPages", s->auto_pages);

#ifdef __linux__
    for (size_t i = 0; i < G_N_ELEMENTS(events); ++i)
        if (p->draft.rules.events & events[i].flag) g_key_file_set_boolean(file, "Events", events[i].key, TRUE);
    for (int i = 1; i <= p->last_signal; ++i) {
        char name[32];
        cx_signal_name(i, name);
        if (i != SIGKILL && p->draft.rules.action[i] != CX_SIGNAL_STOP)
            g_key_file_set_string(file, "Signals", name, actions[p->draft.rules.action[i]].id);
    }
#endif
    char *path = filename(), *dir = g_path_get_dirname(path);
    p->pending = !g_mkdir_with_parents(dir, 0700) && (!g_file_test(path, G_FILE_TEST_EXISTS) ||
                  g_file_get_contents(path, &p->backup, &p->length, NULL)) && g_key_file_save_to_file(file, path, NULL);
    g_free(dir);
    g_free(path);
    g_key_file_unref(file);
    if (!p->pending) {
        g_clear_pointer(&p->backup, g_free);
        return reject(p, p->backend, "Could not save debugger defaults.");
    }
    return TRUE;
}

gboolean cx_debugger_finish(DebuggerPage *p, gboolean success)
{
#ifdef CXDEBUGGER_SYMBOLS
    if (success) {
        gboolean manual = cx_symbols_page_take_reload(p->symbols);
        if (manual || memcmp(&p->draft.symbols, &p->live->symbols, sizeof(cx_symbol_options)))
            cxdebugger_worker_symbols(p->live->worker, &p->draft.symbols, manual);
    }
#endif
    if (!p->pending) return TRUE;
    gboolean ok = TRUE;
    if (success) {
        *p->live = p->draft;
#ifdef __linux__
        cxdebugger_worker_stop_rules(p->live->worker, &p->live->rules);
#endif
    } else {
        char *path = filename();
        ok = p->backup ? g_file_set_contents(path, p->backup, p->length, NULL) : !g_remove(path);
        g_free(path);
    }
    g_clear_pointer(&p->backup, g_free);
    p->pending = FALSE;
    return ok;
}
