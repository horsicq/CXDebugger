/* SPDX-License-Identifier: MIT */
#include "script_dialog.h"
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include "dialog_size.h"
#include "dialog_key.h"
#include <string.h>

typedef struct ScriptWait ScriptWait;

typedef struct {
    xxwidgets_app *app;
    GtkWidget *dialog, *fields, *script, *target, *arguments, *format, *options, *adapter, *status, *output;
    GtkWidget *search, *follow, *search_status;
    gboolean checking;
    GSubprocess *child;
    ScriptWait *wait;
    guint timer;
    gboolean stopped;
    char pending[4];
    gsize pending_size;
    char *dir;
} ScriptDialog;

#define TR(s) xxwidgets_app_gettext(d->app, s)

static void browse(GtkButton *button, gpointer data)
{
    ScriptDialog *d = data;
    GtkWidget *field = g_object_get_data(G_OBJECT(button), "field");
    GtkWidget *picker = gtk_file_chooser_dialog_new(field == d->script ? TR("Script") : TR("Program"),
        GTK_WINDOW(d->dialog), GTK_FILE_CHOOSER_ACTION_OPEN, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Open"), GTK_RESPONSE_ACCEPT, NULL);
    if (field == d->script) {
        GtkFileFilter *filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "*.ds");
        gtk_file_filter_add_pattern(filter, "*.[dD][sS]");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(picker), filter);
    }
    const char *old = gtk_entry_get_text(GTK_ENTRY(field));
    if (*old && g_path_is_absolute(old)) gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(picker), old);
    if (gtk_dialog_run(GTK_DIALOG(picker)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(picker));
        if (path) gtk_entry_set_text(GTK_ENTRY(field), path);
        g_free(path);
    }
    gtk_widget_destroy(picker);
}

static GtkWidget *field(ScriptDialog *d, const char *title, GtkWidget *control, int row, gboolean file)
{
    GtkGrid *grid = GTK_GRID(d->fields);
    GtkWidget *label = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_grid_attach(grid, label, 0, row, 1, 1);
    gtk_widget_set_hexpand(control, TRUE);
    gtk_grid_attach(grid, control, 1, row, file ? 1 : 2, 1);
    if (file) {
        GtkWidget *button = gtk_button_new_with_label(TR("Browse..."));
        gtk_grid_attach(grid, button, 2, row, 1, 1);
        g_object_set_data(G_OBJECT(button), "field", control);
        g_signal_connect(button, "clicked", G_CALLBACK(browse), d);
    }
    return control;
}

static void running(ScriptDialog *d, gboolean active)
{
    gtk_widget_set_sensitive(d->fields, !active);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->dialog), GTK_RESPONSE_APPLY, !active);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->dialog), GTK_RESPONSE_HELP, !active);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->dialog), GTK_RESPONSE_CANCEL, active);
}

/* The async result owns its source object. Its callback may outlive the
   stack-allocated dialog, so destruction must detach the back pointer. */
struct ScriptWait {
    ScriptDialog *dialog;
    GError *read_error;
};

static void child_finished(GObject *source, GAsyncResult *result, gpointer data)
{
    ScriptWait *wait = data;
    ScriptDialog *d = wait->dialog;
    GSubprocess *child = G_SUBPROCESS(source);
    GError *error = NULL;
    gboolean ok = g_subprocess_wait_finish(child, result, &error) && g_subprocess_get_successful(child);
    if (d) {
        d->wait = NULL;
        gtk_label_set_text(GTK_LABEL(d->status), wait->read_error ? wait->read_error->message :
                           error ? error->message : d->stopped ? TR("Stopped") :
                           ok ? (d->checking ? TR("Syntax OK") : TR("Script finished")) : TR("Script failed"));
        g_clear_object(&d->child);
        running(d, FALSE);
    }
    g_clear_error(&error);
    g_clear_error(&wait->read_error);
    g_free(wait);
}

static void stop_script(ScriptDialog *d)
{
    d->stopped = TRUE;
    g_subprocess_force_exit(d->child);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(d->dialog), GTK_RESPONSE_CANCEL, FALSE);
}

static void dialog_destroyed(GtkWidget *widget, gpointer data)
{
    ScriptDialog *d = data;
    (void)widget;
    d->dialog = NULL;
    if (d->timer) {
        g_source_remove(d->timer);
        d->timer = 0;
    }
    if (d->wait) {
        d->wait->dialog = NULL;
        d->wait = NULL;
    }
    if (d->child) {
        g_subprocess_force_exit(d->child);
        g_clear_object(&d->child);
    }
}

/* Bound both the work per GTK tick and the displayed transcript. */
static gboolean read_output(gpointer data)
{
    ScriptDialog *d = data;
    GInputStream *stream = g_subprocess_get_stdout_pipe(d->child);
    char bytes[32768];
    GError *error = NULL;
    memcpy(bytes, d->pending, d->pending_size);
    gssize n = g_pollable_input_stream_read_nonblocking(G_POLLABLE_INPUT_STREAM(stream), bytes + d->pending_size,
                                                        sizeof(bytes) - d->pending_size, NULL, &error);
    if (n > 0 || (n == 0 && d->pending_size)) {
        gboolean eof = n == 0;
        n += d->pending_size;
        d->pending_size = 0;
        /* A pipe read can split the last UTF-8 character. */
        if (!eof) {
            gssize pos = n - 1;
            while (pos > 0 && n - pos < 4 && (bytes[pos] & 0xc0) == 0x80) --pos;
            if (n - pos < 4 && g_utf8_get_char_validated(bytes + pos, n - pos) == (gunichar)-2) {
                d->pending_size = n - pos;
                memcpy(d->pending, bytes + pos, d->pending_size);
                n = pos;
            }
        }
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(d->output));
        GtkTextIter start, end;
        for (gssize i = 0; i < n; i++) if (!bytes[i]) bytes[i] = ' ';
        char *text = g_utf8_make_valid(bytes, n);
        gtk_text_buffer_get_end_iter(buffer, &end);
        gtk_text_buffer_insert(buffer, &end, text, -1);
        g_free(text);
        int excess = gtk_text_buffer_get_char_count(buffer) - 262144;
        if (excess > 0) {
            gtk_text_buffer_get_start_iter(buffer, &start);
            gtk_text_buffer_get_iter_at_offset(buffer, &end, excess);
            gtk_text_buffer_delete(buffer, &start, &end);
        }
        /* Scroll to a mark so GTK can finish laying out newly appended lines. */
        if (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->follow)))
            gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(d->output), gtk_text_buffer_get_mark(buffer, "tail"), 0, TRUE, 0, 1);
        return G_SOURCE_CONTINUE;
    }
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
        g_error_free(error);
        return G_SOURCE_CONTINUE;
    }
    if (error) g_subprocess_force_exit(d->child);
    /* The transcript is drained, but the child can still be running.
       Leave Stop and Close active until asynchronous completion. */
    d->timer = 0;
    d->wait = g_new0(ScriptWait, 1);
    d->wait->dialog = d;
    d->wait->read_error = error;
    g_subprocess_wait_async(d->child, NULL, child_finished, d->wait);
    return G_SOURCE_REMOVE;
}

static void launch(ScriptDialog *d, gboolean check)
{
    const char *script = gtk_entry_get_text(GTK_ENTRY(d->script));
    const char *target = gtk_entry_get_text(GTK_ENTRY(d->target));
    const char *options = gtk_entry_get_text(GTK_ENTRY(d->options));
    GtkWidget *invalid = !g_file_test(script, G_FILE_TEST_IS_REGULAR) ? d->script :
                         !check && !g_file_test(target, G_FILE_TEST_IS_REGULAR) ? d->target : NULL;
    if (invalid) {
        gtk_label_set_text(GTK_LABEL(d->status), TR("Select a script and a program."));
        gtk_widget_grab_focus(invalid);
        return;
    }
    int argc = 0;
    char **argv = NULL;
    char diagnostic[256] = "";
    if (!check && xxwidgets_debugger_arguments_parse(target, gtk_entry_get_text(GTK_ENTRY(d->arguments)),
                                                     &argc, &argv, diagnostic, sizeof(diagnostic)) != XXWIDGETS_OK) {
        gtk_label_set_text(GTK_LABEL(d->status), TR(diagnostic));
        gtk_widget_grab_focus(d->arguments);
        return;
    }
    char *exe = g_build_filename(d->dir, "CXDebugger", NULL);
    const char **args = g_new0(const char *, (gsize)argc + 10);
    args[0] = exe;
    args[1] = check ? "--check-script" : "--script";
    args[2] = check ? "--" : script;
    d->checking = check;
    if (check) args[3] = script;
    else {
        int i = 3;
        const char *engine = gtk_combo_box_get_active_id(GTK_COMBO_BOX(d->adapter));
        if (!strcmp(engine, "native")) args[i++] = "--native";
        else if (!strcmp(engine, "xxdebug")) args[i++] = "--xxdebug";
        args[i++] = "--format";
        args[i++] = gtk_combo_box_get_active_id(GTK_COMBO_BOX(d->format));
        if (*options) {
            args[i++] = "--options";
            args[i++] = options;
        }
        args[i++] = "--";
        for (int j = 0; j < argc; ++j) args[i++] = argv[j];
    }
    GError *error = NULL;
    d->child = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
    xxwidgets_debugger_arguments_free(argc, argv);
    g_free(args);
    g_free(exe);
    if (!d->child) {
        gtk_label_set_text(GTK_LABEL(d->status), error->message);
        g_error_free(error);
        return;
    }
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(d->output)), "", 0);
    gtk_label_set_text(GTK_LABEL(d->status), TR("Running script…"));
    d->pending_size = 0;
    d->stopped = FALSE;
    running(d, TRUE);
    d->timer = g_timeout_add(20, read_output, d);
}

static GtkTextBuffer *transcript(ScriptDialog *d)
{
    return gtk_text_view_get_buffer(GTK_TEXT_VIEW(d->output));
}

static void reset_search_status(GObject *source, gpointer data)
{
    ScriptDialog *d = data;
    (void)source;
    if (*gtk_label_get_text(GTK_LABEL(d->search_status)))
        gtk_label_set_text(GTK_LABEL(d->search_status), "");
}

static void find_text(ScriptDialog *d, gboolean previous)
{
    const char *needle = gtk_entry_get_text(GTK_ENTRY(d->search));
    if (!*needle) {
        gtk_widget_grab_focus(d->search);
        return;
    }
    GtkTextBuffer *buf = transcript(d);
    GtkTextIter start, end, from;
    gtk_text_buffer_get_selection_bounds(buf, &start, &end);
    from = previous ? start : end;
    for (int pass = 0; pass < 2; pass++) {
        gboolean found = previous ?
            gtk_text_iter_backward_search(&from, needle, GTK_TEXT_SEARCH_CASE_INSENSITIVE, &start, &end, NULL) :
            gtk_text_iter_forward_search(&from, needle, GTK_TEXT_SEARCH_CASE_INSENSITIVE, &start, &end, NULL);
        if (found) {
            gtk_label_set_text(GTK_LABEL(d->search_status), pass ? TR("Search wrapped") : "");
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->follow), FALSE);
            gtk_text_buffer_select_range(buf, &start, &end);
            gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(d->output), &start, 0.1, TRUE, 0, 0.5);
            return;
        }
        if (previous) gtk_text_buffer_get_end_iter(buf, &from);
        else gtk_text_buffer_get_start_iter(buf, &from);
    }
    gtk_label_set_text(GTK_LABEL(d->search_status), TR("No matches"));
    gtk_widget_error_bell(d->search);
}

static void next_match(GtkWidget *widget, gpointer data)
{
    (void)widget;
    find_text(data, FALSE);
}

static void save_log(GtkWidget *widget, gpointer data)
{
    ScriptDialog *d = data;
    GtkTextIter start, end;
    GtkTextBuffer *buf = transcript(d);
    (void)widget;
    gboolean selection = gtk_text_buffer_get_selection_bounds(buf, &start, &end);
    if (!selection) gtk_text_buffer_get_bounds(buf, &start, &end);
    char *text = gtk_text_buffer_get_text(buf, &start, &end, FALSE);
    GtkWidget *dialog = gtk_file_chooser_dialog_new(selection ? TR("Save selection") : TR("Save output"),
        GTK_WINDOW(d->dialog), GTK_FILE_CHOOSER_ACTION_SAVE, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Save"), GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), selection ? "selection.txt" : "trace.txt");
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        GError *error = NULL;
        if (path && !g_file_set_contents(path, text, -1, &error)) {
            gtk_label_set_text(GTK_LABEL(d->status), error->message);
            g_error_free(error);
        }
        g_free(path);
    }
    gtk_widget_destroy(dialog);
    g_free(text);
}

static void clear_log(GtkWidget *widget, gpointer data)
{
    (void)widget;
    gtk_text_buffer_set_text(transcript(data), "", 0);
}

static gboolean keys(GtkWidget *widget, GdkEventKey *event, gpointer data)
{
    ScriptDialog *d = data;
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    if (mods == GDK_CONTROL_MASK && cx_dialog_key(event) == GDK_KEY_f) gtk_widget_grab_focus(d->search);
    else if (mods == GDK_CONTROL_MASK && cx_dialog_key(event) == GDK_KEY_s) save_log(widget, d);
    else if ((!mods || mods == GDK_SHIFT_MASK) && event->keyval == GDK_KEY_F3) find_text(d, mods != 0);
    else return FALSE;
    return TRUE;
}

static void build_tools(ScriptDialog *d, GtkBox *box)
{
    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(box, tools, FALSE, FALSE, 0);
    d->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->search), TR("Find in output (Ctrl+F)"));
    gtk_box_pack_start(GTK_BOX(tools), d->search, TRUE, TRUE, 0);
    g_signal_connect(d->search, "activate", G_CALLBACK(next_match), d);
    d->follow = gtk_check_button_new_with_label(TR("Auto-scroll"));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->follow), TRUE);
    gtk_box_pack_end(GTK_BOX(tools), d->follow, FALSE, FALSE, 0);
    GtkWidget *next = gtk_button_new_with_label(TR("Next (F3)"));
    GtkWidget *save = gtk_button_new_with_label(TR("Save..."));
    GtkWidget *clear = gtk_button_new_with_label(TR("Clear"));
    gtk_widget_set_tooltip_text(next, TR("Previous match with Shift+F3"));
    gtk_widget_set_tooltip_text(save, TR("Save selection or visible log (Ctrl+S)"));
    gtk_box_pack_start(GTK_BOX(tools), next, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tools), save, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tools), clear, FALSE, FALSE, 0);
    g_signal_connect(next, "clicked", G_CALLBACK(next_match), d);
    g_signal_connect(save, "clicked", G_CALLBACK(save_log), d);
    g_signal_connect(clear, "clicked", G_CALLBACK(clear_log), d);
}

void cx_script_dialog(xxwidgets_app *app, GtkWindow *owner, const char *program)
{
    ScriptDialog state = {0}, *d = &state;
    d->app = app;
    char *self = g_file_read_link("/proc/self/exe", NULL);
    if (!self) return;
    d->dir = g_path_get_dirname(self);
    g_free(self);
    d->dialog = gtk_dialog_new_with_buttons(TR("Run Script"), owner, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        TR("Check syntax"), GTK_RESPONSE_HELP, TR("Stop"), GTK_RESPONSE_CANCEL, TR("Close"), GTK_RESPONSE_CLOSE, TR("Run Script"), GTK_RESPONSE_APPLY, NULL);
    cx_dialog_default_size(GTK_WINDOW(d->dialog), 760, 560);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(d->dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(box, 8);
    d->fields = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(d->fields), 6);
    gtk_grid_set_column_spacing(GTK_GRID(d->fields), 8);
    gtk_box_pack_start(box, d->fields, FALSE, FALSE, 0);
    d->script = field(d, TR("Script"), gtk_entry_new(), 0, TRUE);
    d->target = field(d, TR("Program"), gtk_entry_new(), 1, TRUE);
    char *example = g_build_filename(d->dir, "scripts", "TraceOpcodes.ds", NULL);
    if (g_file_test(example, G_FILE_TEST_IS_REGULAR)) gtk_entry_set_text(GTK_ENTRY(d->script), example);
    g_free(example);
    gtk_entry_set_text(GTK_ENTRY(d->target), program);
    d->arguments = field(d, TR("Arguments"), gtk_entry_new(), 2, FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->arguments), TR("Program arguments, e.g. --export=NAME for an ELF library"));
    gtk_widget_set_tooltip_text(d->arguments, TR("Quote arguments containing spaces. No shell expansion."));
    d->format = field(d, TR("Format"), gtk_combo_box_text_new(), 3, FALSE);
    const char *formats[] = {"auto", "com", "mz", "pe32", "pe64", "elf32", "elf64", "macho32", "macho64",
        "hunk", "lx", "ne", "dos-exe", "prg", "cpm-z80", "cpm-8080", "cbm-prg", "s19-6800", "s19-6809",
        "dex", "apk", "cil", "macho-i386", "macho-arm", "macho-x64", "macho-arm64", "macho-arm64e"};
    for (size_t i = 0; i < G_N_ELEMENTS(formats); i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->format), formats[i], formats[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(d->format), 0);
    d->options = field(d, TR("Options"), gtk_entry_new(), 4, FALSE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->options), "LIMIT=10000;LINES=true;");
    d->adapter = field(d, TR("Backend"), gtk_combo_box_text_new(), 5, FALSE);
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->adapter), "xxdebug", TR("Emulator (xxdebug)"));
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->adapter), "direct", TR("Emulator (direct)"));
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(d->adapter), "native", TR("Native (Linux)"));
    gtk_combo_box_set_active(GTK_COMBO_BOX(d->adapter), 0);
    build_tools(d, box);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    d->output = gtk_text_view_new();
    GtkTextIter tail;
    gtk_text_buffer_get_end_iter(transcript(d), &tail);
    gtk_text_buffer_create_mark(transcript(d), "tail", &tail, FALSE);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(d->output), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(d->output), TRUE);
    gtk_container_add(GTK_CONTAINER(scroll), d->output);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    d->status = gtk_label_new(TR("Separate session. Output shows the last 262144 characters."));
    gtk_label_set_ellipsize(GTK_LABEL(d->status), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(d->status), 0);
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    d->search_status = gtk_label_new("");
    gtk_box_pack_start(GTK_BOX(footer), d->status, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(footer), d->search_status, FALSE, FALSE, 0);
    gtk_box_pack_start(box, footer, FALSE, FALSE, 0);
    g_signal_connect(d->search, "changed", G_CALLBACK(reset_search_status), d);
    g_signal_connect(transcript(d), "changed", G_CALLBACK(reset_search_status), d);
    running(d, FALSE);
    g_signal_connect(d->dialog, "destroy", G_CALLBACK(dialog_destroyed), d);
    g_signal_connect(d->dialog, "key-press-event", G_CALLBACK(keys), d);
    gtk_widget_show_all(d->dialog);
    for (;;) {
        int response = gtk_dialog_run(GTK_DIALOG(d->dialog));
        if (!d->dialog) break;
        if ((response == GTK_RESPONSE_APPLY || response == GTK_RESPONSE_HELP) && !d->child) launch(d, response == GTK_RESPONSE_HELP);
        else if (response == GTK_RESPONSE_CANCEL && d->child) stop_script(d);
        else break;
    }
    if (d->dialog) gtk_widget_destroy(d->dialog);
    g_free(d->dir);
}
