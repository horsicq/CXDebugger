/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "trace_options.h"
#include "trace_writer.h"
#include "positive_count.h"
#include <xxwidgets/xxwidgets_translation.h>
#include "file_chooser_close.h"
#include <string.h>

#define TR(s) xxwidgets_app_gettext(p->app, (s))
struct TracePage {
    xxwidgets_app *app;
    GtkStack *stack;
    GtkWidget *grid, *limit, *write, *path, *browse, *preset, *format, *preview, *error;
    gboolean syncing;
};

static const struct { const char *name, *format; } presets[] = {
    {"Address", "Address: 0x%PC%"},
    {"Index and address", "%INDEX%  0x%PC%"},
    {"CSV", "%INDEX%,0x%PC%"},
    {"JSON Lines", "{\"index\":%INDEX%,\"pc\":\"0x%PC%\"}"},
    {"Custom", NULL}
};

/* Use the production formatter with example registers. Real register
 * availability is checked by the writer before creating the file. */
static gboolean example(const char *format, char *line)
{
    size_t count;
    const xxwidgets_debugger_view_profile *profiles = xxwidgets_debugger_view_profiles(&count);
    /* Preserve the original 64-bit preview for generic templates. */
    for (size_t i = 0; i <= count; ++i) {
        xxwidgets_debugger_target t = {0};
        t.cpu.arch = i ? profiles[i - 1].arch : XXWIDGETS_DEBUGGER_ARCH_X86_64;
        if (i && t.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_64) continue;
        t.pc = i && profiles[i - 1].address_size <= 2 ? 0x1000 : 0x401000;
        switch (t.cpu.arch) {
            case XXWIDGETS_DEBUGGER_ARCH_X86_16:
            case XXWIDGETS_DEBUGGER_ARCH_X86_32:
            case XXWIDGETS_DEBUGGER_ARCH_X86_64:
                t.cpu.regs.x86.has_fxsave = 1;
                t.cpu.regs.x86.ip = t.pc;
                break;
            case XXWIDGETS_DEBUGGER_ARCH_ARM64: t.cpu.regs.arm64.has_simd = 1; break;
            case XXWIDGETS_DEBUGGER_ARCH_ARM32:
                t.cpu.regs.arm32.has_vfp = 1;
                t.cpu.regs.arm32.r[15] = (uint32_t)t.pc;
                break;
            case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
            case XXWIDGETS_DEBUGGER_ARCH_SPARC64: t.cpu.regs.sparc.npc = t.pc + 4; break;
            case XXWIDGETS_DEBUGGER_ARCH_IA64:
                t.cpu.regs.ia64.ip = t.pc;
                t.cpu.regs.ia64.sof = 96;
                break;
            case XXWIDGETS_DEBUGGER_ARCH_DALVIK:
                t.cpu.regs.dalvik.method_base = (uint32_t)t.pc;
                t.cpu.regs.dalvik.input_words = 129;
                t.cpu.regs.dalvik.count = 129; /* Include the optional OMITTED row. */
                break;
            case XXWIDGETS_DEBUGGER_ARCH_CIL32:
            case XXWIDGETS_DEBUGGER_ARCH_CIL64:
                t.cpu.regs.cil.method_base = (uint32_t)t.pc;
                t.cpu.regs.cil.token = 0x06000001;
                break;
            default: break; /* The formatter reads %PC% from the target. */
        }
        if (cxdebugger_trace_preview(format, &t, line, CXDEBUGGER_TRACE_LINE_CAPACITY) == XXWIDGETS_OK) return TRUE;
    }
    return FALSE;
}

static gboolean usable_path(const char *path)
{
    if (!path || !path[strspn(path, " \t")] || strpbrk(path, "\n\r") || g_str_has_suffix(path, G_DIR_SEPARATOR_S) || g_file_test(path, G_FILE_TEST_IS_DIR)) return FALSE;
    char *dir = g_path_get_dirname(path);
    gboolean ok = g_file_test(dir, G_FILE_TEST_IS_DIR);
    g_free(dir);
    return ok;
}

void cx_trace_load(GKeyFile *file, xxwidgets_debugger_trace_settings *s)
{
    cxdebugger_trace_defaults(s);
    char *limit = g_key_file_get_string(file, "Trace", "InstructionLimit", NULL);
    char *path = g_key_file_get_string(file, "Trace", "Path", NULL);
    char *format = g_key_file_get_string(file, "Trace", "Format", NULL);
    char line[CXDEBUGGER_TRACE_LINE_CAPACITY];
    gboolean valid = !limit || cx_positive_count(limit, &s->instruction_limit);
    if (path && strlen(path) < sizeof(s->file_path) && usable_path(path)) strcpy(s->file_path, path);
    else valid = FALSE;
    if (format && strlen(format) < sizeof(s->format) && example(format, line)) strcpy(s->format, format);
    else if (format) valid = FALSE;
    s->write_file = valid && g_key_file_get_boolean(file, "Trace", "WriteFile", NULL);
    g_free(limit);
    g_free(path);
    g_free(format);
}

void cx_trace_save(GKeyFile *file, const xxwidgets_debugger_trace_settings *s)
{
    g_key_file_set_uint64(file, "Trace", "InstructionLimit", s->instruction_limit);
    g_key_file_set_boolean(file, "Trace", "WriteFile", s->write_file);
    g_key_file_set_string(file, "Trace", "Path", s->file_path);
    g_key_file_set_string(file, "Trace", "Format", s->format);
}

static void refresh(TracePage *p)
{
    gboolean enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->write));
    gtk_widget_set_sensitive(p->path, enabled);
    gtk_widget_set_sensitive(p->browse, enabled);
    gtk_widget_set_sensitive(p->format, enabled);
    gtk_widget_set_sensitive(p->preset, enabled);
    gtk_widget_set_sensitive(p->preview, enabled);
    gtk_label_set_text(GTK_LABEL(p->error), "");
    const char *format = gtk_entry_get_text(GTK_ENTRY(p->format));
    int i = 0;
    while (presets[i].format && strcmp(format, presets[i].format)) ++i;
    p->syncing = TRUE;
    gtk_combo_box_set_active(GTK_COMBO_BOX(p->preset), i);
    p->syncing = FALSE;
    char line[CXDEBUGGER_TRACE_LINE_CAPACITY];
    gtk_label_set_text(GTK_LABEL(p->preview), example(format, line) ? line : TR("Invalid record format"));
}

static void clear_error(TracePage *p)
{
    gtk_label_set_text(GTK_LABEL(p->error), "");
}

static void preset_changed(GtkComboBox *box, gpointer data)
{
    TracePage *p = data;
    int i = gtk_combo_box_get_active(box);
    if (p->syncing || i < 0) return;
    if (presets[i].format) gtk_entry_set_text(GTK_ENTRY(p->format), presets[i].format);
    else {
        gtk_widget_grab_focus(p->format);
        gtk_editable_select_region(GTK_EDITABLE(p->format), 0, -1);
    }
}

static void selected(GtkDialog *dialog, gint response, gpointer data)
{
    TracePage *p = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (path && g_utf8_validate(path, -1, NULL)) gtk_entry_set_text(GTK_ENTRY(p->path), path);
        g_free(path);
    }
    cx_close_file_chooser(dialog, p);
}

static void browse(TracePage *p)
{
    GtkWidget *dialog = gtk_file_chooser_dialog_new(TR("Trace Output File"), GTK_WINDOW(gtk_widget_get_toplevel(p->grid)),
        GTK_FILE_CHOOSER_ACTION_SAVE, TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Select"), GTK_RESPONSE_ACCEPT, NULL);
    const char *path = gtk_entry_get_text(GTK_ENTRY(p->path));
    char *dir = g_path_get_dirname(path), *name = g_path_get_basename(path);
    if (g_path_is_absolute(dir)) gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), dir);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), *path ? name : "trace.txt");
    g_free(dir);
    g_free(name);
    gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(selected), p);
    gtk_widget_show(dialog);
}

static void populate(TracePage *p, const xxwidgets_debugger_trace_settings *s)
{
    char count[32];
    g_snprintf(count, sizeof(count), "%" G_GUINT64_FORMAT, (guint64)s->instruction_limit);
    gtk_entry_set_text(GTK_ENTRY(p->limit), count);
    gtk_entry_set_text(GTK_ENTRY(p->path), s->file_path);
    gtk_entry_set_text(GTK_ENTRY(p->format), s->format);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->write), s->write_file);
    refresh(p);
}

void cx_trace_page_reset(TracePage *p)
{
    xxwidgets_debugger_trace_settings defaults;
    cxdebugger_trace_defaults(&defaults);
    populate(p, &defaults);
}

static gboolean reject(TracePage *p, GtkWidget *field, const char *message)
{
    gtk_stack_set_visible_child(p->stack, p->grid);
    gtk_widget_grab_focus(field);
    gtk_label_set_text(GTK_LABEL(p->error), TR(message));
    return FALSE;
}

gboolean cx_trace_read(TracePage *p, xxwidgets_debugger_trace_settings *s)
{
    cxdebugger_trace_defaults(s);
    if (!cx_positive_count(gtk_entry_get_text(GTK_ENTRY(p->limit)), &s->instruction_limit))
        return reject(p, p->limit, "Enter an instruction limit from 1 to 18446744073709551615.");
    s->write_file = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(p->write));
    const char *path = gtk_entry_get_text(GTK_ENTRY(p->path));
    const char *format = gtk_entry_get_text(GTK_ENTRY(p->format));
    if (strlen(path) < sizeof(s->file_path) && usable_path(path)) strcpy(s->file_path, path);
    else if (s->write_file) return reject(p, p->path, "Choose a file in an existing folder.");
    char line[CXDEBUGGER_TRACE_LINE_CAPACITY];
    if (strlen(format) < sizeof(s->format) && example(format, line)) strcpy(s->format, format);
    else if (s->write_file) return reject(p, p->format, "Check the record format, register names and percent signs.");
    return TRUE;
}

static void row(TracePage *p, int index, const char *title, GtkWidget *control)
{
    GtkWidget *label = gtk_label_new(title);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_label_set_mnemonic_widget(GTK_LABEL(label), control);
    gtk_grid_attach(GTK_GRID(p->grid), label, 0, index, 1, 1);
    gtk_widget_set_hexpand(control, TRUE);
    gtk_grid_attach(GTK_GRID(p->grid), control, 1, index, 1, 1);
}

static GtkWidget *note(TracePage *p, int index, const char *text, const char *style)
{
    GtkWidget *label = gtk_label_new(text);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(label), style);
    gtk_grid_attach(GTK_GRID(p->grid), label, 0, index, 2, 1);
    return label;
}

TracePage *cx_trace_page(xxwidgets_app *app, GtkStack *stack, const xxwidgets_debugger_trace_settings *settings, GtkWidget *status)
{
    TracePage *p = g_new0(TracePage, 1);
    p->app = app;
    p->stack = stack;
    p->grid = gtk_grid_new();
    GtkGrid *grid = GTK_GRID(p->grid);
    g_object_set_data_full(G_OBJECT(stack), "cx-trace-page", p, g_free);
    gtk_stack_add_titled(stack, p->grid, "Trace", TR("Trace"));
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    gtk_grid_set_row_spacing(grid, 10);
    gtk_grid_set_column_spacing(grid, 18);
    GtkWidget *heading = note(p, 0, "Instruction tracing", "heading");
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_weight_new(PANGO_WEIGHT_BOLD));
    gtk_label_set_attributes(GTK_LABEL(heading), attrs);
    pango_attr_list_unref(attrs);
    p->limit = gtk_entry_new();
    gtk_entry_set_input_purpose(GTK_ENTRY(p->limit), GTK_INPUT_PURPOSE_DIGITS);
    row(p, 1, "Instruction limit", p->limit);
    p->write = gtk_check_button_new_with_label("Write to file");
    gtk_grid_attach(grid, p->write, 0, 2, 2, 1);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    p->path = gtk_entry_new();
    p->browse = gtk_button_new_with_label("Browse...");
    gtk_box_pack_start(GTK_BOX(line), p->path, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(line), p->browse, FALSE, FALSE, 0);
    row(p, 3, "Output file", line);
    note(p, 4, "Relative paths use the debugger working directory. Existing files are preserved.", "dim-label");
    p->preset = gtk_combo_box_text_new();
    for (size_t i = 0; i < G_N_ELEMENTS(presets); ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(p->preset), TR(presets[i].name));
    row(p, 5, "Log format", p->preset);
    p->format = gtk_entry_new();
    row(p, 6, "Record template", p->format);
    note(p, 7, "%INDEX%  Instruction number     %PC%  Address     %RAX%  Register     %%  Percent", "dim-label");
    p->preview = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->preview), 0);
    gtk_label_set_ellipsize(GTK_LABEL(p->preview), PANGO_ELLIPSIZE_END);
    gtk_label_set_selectable(GTK_LABEL(p->preview), TRUE);
    row(p, 8, "Sample record", p->preview);
    p->error = status;
    GtkWidget *reset = gtk_button_new_with_label("Reset trace");
    gtk_widget_set_halign(reset, GTK_ALIGN_END);
    gtk_grid_attach(grid, reset, 0, 9, 2, 1);
    populate(p, settings);
    g_signal_connect_swapped(p->path, "changed", G_CALLBACK(clear_error), p);
    g_signal_connect_swapped(p->limit, "changed", G_CALLBACK(clear_error), p);
    g_signal_connect_swapped(reset, "clicked", G_CALLBACK(cx_trace_page_reset), p);
    g_signal_connect_swapped(p->browse, "clicked", G_CALLBACK(browse), p);
    g_signal_connect_swapped(p->write, "toggled", G_CALLBACK(refresh), p);
    g_signal_connect_swapped(p->format, "changed", G_CALLBACK(refresh), p);
    g_signal_connect(p->preset, "changed", G_CALLBACK(preset_changed), p);
    return p;
}
