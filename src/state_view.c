/* SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "modules.h"
#include <xxwidgets/xxwidgets_debugger.h>
#include <xxwidgets/xxwidgets_debugger_tables.h>
#include <xxwidgets/xxwidgets_translation.h>
#include <inttypes.h>

enum { CODE, REGISTERS, FRAMES, STACK, HEX, CHANGES, SECTION_COUNT };
typedef struct {
    GtkWidget *view, *toggle[SECTION_COUNT], *copy;
    GString *section[SECTION_COUNT], *report;
    char heading[160];
    uint64_t session, revision, base;
    size_t size;
    unsigned char bytes[CXDEBUGGER_SNAPSHOT_MEMORY];
} StateView;

static void dispose(gpointer data)
{
    StateView *v = data;
    for (int i = 0; i < SECTION_COUNT; ++i) g_string_free(v->section[i], TRUE);
    g_string_free(v->report, TRUE);
    g_free(v);
}

/* No backend calls. The dialog owns formatted data from one stop, so the
 * user can compare snapshots across steps or after the target exits. */
static void capture(StateView *v, const xxwidgets_debugger *view, const cxdebugger_worker_update *u)
{
    const cxdebugger_snapshot *s = &u->snapshot;
    snprintf(v->heading, sizeof(v->heading), "CXDebugger  #%" PRIu64 "  TID %" PRIu64 "  PC 0x%" PRIX64 "  SP 0x%" PRIX64,
             u->snapshot_revision, s->tid, s->target.pc, s->target.sp);
    for (int i = 0; i < SECTION_COUNT; ++i) v->section[i] = g_string_new(NULL);
    for (size_t i = 0; i < s->instruction_count; ++i) {
        const cxdebugger_snapshot_instruction *ins = &s->instructions[i];
        GString *out = v->section[CODE];
        g_string_append_printf(out, "%s 0x%" PRIX64 "  ", ins->address == s->target.pc ? ">>" : "  ", ins->address);
        for (size_t j = 0; j < ins->bytes_read; ++j) g_string_append_printf(out, "%02X ", ins->bytes[j]);
        g_string_append_printf(out, " %s\n", ins->text);
    }
    const xxwidgets_widget *regs = xxwidgets_debugger_control(view, XXWIDGETS_DEBUGGER_CONTROL_REGISTERS);
    for (size_t i = 0; i < xxwidgets_debugger_registers_count(regs); ++i) {
        xxwidgets_debugger_register row;
        if (xxwidgets_debugger_registers_get_row(regs, i, &row) == XXWIDGETS_OK)
            g_string_append_printf(v->section[REGISTERS], "%c %-10s %s\n", row.flags & XXWIDGETS_DEBUGGER_CHANGED ? '*' : ' ', row.name, row.value);
    }
    for (size_t i = 0; i < u->contexts.depth; ++i) {
        const cx_frame_record *frame = &u->contexts.frames[i];
        char location[CX_PREVIEW_SIZE];
        g_strlcpy(location, frame->location, sizeof(location));
        cxdebugger_clean_label(location);
        g_string_append_printf(v->section[FRAMES], "#%zu  PC 0x%" PRIX64 "  SP 0x%" PRIX64 "  %s\n", i, frame->pc, frame->sp, location);
    }
    size_t width = xxwidgets_debugger_arch_word_size(s->target.cpu.arch);
    if (width && width <= 8) {
        for (size_t i = 0; i + width <= s->stack_size; i += width) {
            uint64_t value = 0;
            for (size_t j = 0; j < width; ++j) value = (value << 8) | s->stack[i + (s->target.big_endian ? j : width - 1 - j)];
            uint64_t address = s->stack_address + i;
            g_string_append_printf(v->section[STACK], "%s 0x%" PRIX64 "  0x%0*" PRIX64 "\n",
                                   address == s->target.sp ? ">>" : "  ", address, (int)width * 2, value);
        }
    }
    v->revision = u->snapshot_revision;
    v->base = s->memory_address;
    v->size = s->memory_size;
    memcpy(v->bytes, s->memory, v->size);
    const xxwidgets_widget *hex = xxwidgets_debugger_control(view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
    unsigned columns;
    uint64_t base;
    if (xxwidgets_hexview_get_layout(hex, &base, &columns) != XXWIDGETS_OK || !columns) columns = 16;
    for (size_t i = 0; i < s->memory_size; i += columns) {
        g_string_append_printf(v->section[HEX], "0x%" PRIX64 "  ", s->memory_address + i);
        size_t n = MIN(s->memory_size - i, columns);
        for (size_t j = 0; j < n; ++j) g_string_append_printf(v->section[HEX], "%02X ", s->memory[i + j]);
        g_string_append(v->section[HEX], " |");
        for (size_t j = 0; j < n; ++j) {
            unsigned char c = s->memory[i + j];
            g_string_append_c(v->section[HEX], c >= 32 && c < 127 ? c : '.');
        }
        g_string_append(v->section[HEX], "|\n");
    }
}

/* Compare once, while both windows are alive. Never retain a pointer to
 * another report or compare unrelated launches at the same virtual address. */
static void compare_hex(StateView *v, GtkWindow *owner)
{
    GList *windows = gtk_window_list_toplevels();
    const StateView *previous = NULL;
    for (GList *p = windows; p; p = p->next) {
        if (gtk_window_get_transient_for(GTK_WINDOW(p->data)) != owner) continue;
        const StateView *other = g_object_get_data(G_OBJECT(p->data), "cx-state-snapshot");
        if (other && other->session == v->session && (!previous || other->revision > previous->revision))
            previous = other;
    }
    g_list_free(windows);
    if (!previous) return;

    GString *out = v->section[CHANGES];
    size_t compared = 0, changed = 0;
    for (size_t i = 0; i < v->size && i <= UINT64_MAX - v->base; ++i) {
        uint64_t address = v->base + i;
        if (address < previous->base || address - previous->base >= previous->size) continue;
        unsigned char before = previous->bytes[address - previous->base];
        ++compared;
        if (before == v->bytes[i]) continue;
        ++changed;
        g_string_append_printf(out, "0x%" PRIX64 "  %02X → %02X\n", address, before, v->bytes[i]);
    }
    if (compared) {
        char summary[128];
        snprintf(summary, sizeof(summary), "#%" PRIu64 " → #%" PRIu64 "  %zu / %zu bytes changed\n",
                 previous->revision, v->revision, changed, compared);
        g_string_prepend(out, summary);
    }
}

static void refresh(StateView *v)
{
    g_string_assign(v->report, v->heading);
    g_string_append_c(v->report, '\n');
    int selected = 0;
    for (int i = 0; i < SECTION_COUNT; ++i) {
        if (!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(v->toggle[i]))) continue;
        ++selected;
        g_string_append_printf(v->report, "\n[%s]\n%s", gtk_button_get_label(GTK_BUTTON(v->toggle[i])), v->section[i]->str);
    }
    gtk_widget_set_sensitive(v->copy, selected != 0);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(v->view)), v->report->str, -1);
}

static void response(GtkDialog *dialog, gint id, StateView *v)
{
    if (id == GTK_RESPONSE_APPLY)
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), v->report->str, -1);
    else gtk_widget_destroy(GTK_WIDGET(dialog));
}

#define TR(s) xxwidgets_app_gettext(app, s)
void cx_state_show(xxwidgets_app *app, xxwidgets_widget *owner, const xxwidgets_debugger *view, const cxdebugger_worker_update *u, uint64_t session)
{
    StateView *v = g_new0(StateView, 1);
    v->session = session;
    capture(v, view, u);
    compare_hex(v, GTK_WINDOW(xxwidgets_widget_native_handle(owner)));
    v->report = g_string_new(NULL);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(TR("State Snapshot"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
        GTK_DIALOG_DESTROY_WITH_PARENT, TR("Copy report"), GTK_RESPONSE_APPLY, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_object_set_data_full(G_OBJECT(dialog), "cx-state-snapshot", v, dispose);
    g_signal_connect(dialog, "response", G_CALLBACK(response), v);
    v->copy = gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog), GTK_RESPONSE_APPLY);
    int dialog_width = cx_dialog_default_size(GTK_WINDOW(dialog), 840, 540);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    GtkWidget *hint = gtk_label_new(TR("Frozen at capture time. Review sensitive values before copying."));
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_label_set_line_wrap(GTK_LABEL(hint), TRUE);
    gtk_box_pack_start(box, hint, FALSE, FALSE, 0);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    GtkWidget *group = NULL;
    const char *names[] = {TR("Disassembly"), TR("Registers"), TR("Call Stack"), TR("Stack"), "Hex", TR("Hex changes")};
    for (int i = 0; i < SECTION_COUNT; ++i) {
        v->toggle[i] = gtk_check_button_new_with_label(names[i]);
        gtk_widget_set_sensitive(v->toggle[i], v->section[i]->len != 0);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(v->toggle[i]), v->section[i]->len && i < STACK);
        if (i == 0 || i == STACK) {
            group = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
            gtk_box_pack_start(GTK_BOX(bar), group, FALSE, FALSE, 0);
        }
        gtk_box_pack_start(GTK_BOX(group), v->toggle[i], FALSE, FALSE, 0);
        g_signal_connect_swapped(v->toggle[i], "toggled", G_CALLBACK(refresh), v);
    }
    cx_dialog_fit_groups(bar, dialog_width);
    gtk_widget_set_tooltip_text(v->toggle[CHANGES], TR("Compare overlapping bytes with the latest open snapshot from this session."));
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    v->view = gtk_text_view_new();
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(v->view), TRUE);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(v->view), FALSE);
    gtk_container_add(GTK_CONTAINER(scroll), v->view);
    gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
    refresh(v);
    gtk_widget_show_all(dialog);
}
