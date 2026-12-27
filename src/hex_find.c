/* SPDX-License-Identifier: MIT */
#include "hex_find.h"
#include "snapshot.h"
#include "shortcuts.h"
#include <inttypes.h>
#include <string.h>
#include <xxwidgets/xxwidgets_translation.h>

typedef struct {
    xxwidgets_app *app;
    xxwidgets_widget *hex, *owner;
    GtkWidget *dialog, *entry, *mode, *status, *next, *prev, *selection, *copy;
    gboolean ready, filling;
} HexFind;
#define TR(s) xxwidgets_app_gettext(v->app, s)

typedef struct {
    guint8 bytes[CXDEBUGGER_SNAPSHOT_MEMORY], mask[CXDEBUGGER_SNAPSHOT_MEMORY];
    size_t size;
} Pattern;

static const char *parse_pattern(Pattern *p, const char *text, int mode)
{
    p->size = 0;
    memset(p->mask, 0xff, sizeof(p->mask));
    if (!*text) return "Enter a search pattern.";
    if (mode == 0) {
        while (*text) {
            if (g_ascii_isspace(*text)) { ++text; continue; }
            if (p->size == sizeof(p->bytes)) return "Pattern exceeds 256 bytes.";
            guint8 value = 0, mask = 0;
            for (int i = 0; i < 2; ++i) {
                int n = g_ascii_xdigit_value(*text);
                if (n < 0 && *text != '?') return "Enter pairs of hex digits or ? wildcards.";
                value = (value << 4) | (n < 0 ? 0 : n);
                mask = (mask << 4) | (n < 0 ? 0 : 15);
                ++text;
            }
            p->bytes[p->size] = value;
            p->mask[p->size++] = mask;
        }
        return p->size ? NULL : "Enter a search pattern.";
    }
    const char *encoding = mode == 1 ? "UTF-8" : mode == 2 ? "UTF-16LE" : "UTF-16BE";
    gsize length = 0;
    char *data = g_convert(text, -1, encoding, "UTF-8", NULL, &length, NULL);
    if (!data || !length) {
        g_free(data);
        return "Cannot encode the search text.";
    }
    if (length <= sizeof(p->bytes)) {
        memcpy(p->bytes, data, length);
        p->size = length;
    }
    g_free(data);
    return p->size ? NULL : "Pattern exceeds 256 bytes.";
}

static gboolean matches(const Pattern *p, const guint8 *data)
{
    for (size_t j = 0; j < p->size; ++j)
        if ((data[j] & p->mask[j]) != p->bytes[j]) return FALSE;
    return TRUE;
}

/* Search only the bytes currently rendered. No worker request or target
   reads. A refresh updates the count but never changes the user's selection. */
typedef enum { UPDATE_COUNT, SELECT_FIRST, SELECT_PREVIOUS, SELECT_NEXT, COPY_ADDRESSES } SearchAction;

static gboolean search(HexFind *v, SearchAction action)
{
    if (v->filling) return FALSE;
    Pattern pattern;
    guint8 data[CXDEBUGGER_SNAPSHOT_MEMORY];
    size_t size, offset, length = 0;
    uint64_t base;
    unsigned columns;
    const char *error = NULL;
    if (!v->ready || !xxwidgets_widget_is_visible(v->hex) ||
        xxwidgets_hexview_get_layout(v->hex, &base, &columns) != XXWIDGETS_OK ||
        xxwidgets_hexview_get_data(v->hex, data, sizeof(data), &size) != XXWIDGETS_OK || !size ||
        xxwidgets_hexview_get_selection(v->hex, &offset, &length) != XXWIDGETS_OK)
        error = "Show Hex and pause the target to search.";
    gtk_widget_set_sensitive(v->selection, !error && length != 0);
    if (!error) error = parse_pattern(&pattern, gtk_entry_get_text(GTK_ENTRY(v->entry)), gtk_combo_box_get_active(GTK_COMBO_BOX(v->mode)));
    size_t hits[CXDEBUGGER_SNAPSHOT_MEMORY], count = 0;
    if (!error) {
        for (size_t i = 0; i + pattern.size <= size; ++i)
            if (matches(&pattern, data + i)) hits[count++] = i;
        if (!count) error = "No matches in the current Hex view.";
    }
    gtk_widget_set_sensitive(v->copy, count != 0);
    gtk_widget_set_sensitive(v->prev, count != 0);
    gtk_widget_set_sensitive(v->next, count != 0);
    if (error) {
        gtk_label_set_text(GTK_LABEL(v->status), TR(error));
        return FALSE;
    }
    if (action == COPY_ADDRESSES) {
        GString *addresses = g_string_new(NULL);
        for (size_t i = 0; i < count; ++i)
            g_string_append_printf(addresses, "%s0x%" PRIX64, i ? "\n" : "", base + hits[i]);
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), addresses->str, -1);
        g_string_free(addresses, TRUE);
        return TRUE;
    }
    size_t at = 0;
    if (action == SELECT_NEXT && length) {
        while (at < count && hits[at] <= offset) ++at;
        if (at == count) at = 0;
    } else if (action == SELECT_PREVIOUS) {
        at = count;
        while (at && hits[at - 1] >= offset) --at;
        at = at ? at - 1 : count - 1;
    } else if (action == UPDATE_COUNT) {
        while (at < count && hits[at] != offset) ++at;
        if (length != pattern.size) at = count;
    }
    char info[112];
    if (at == count) snprintf(info, sizeof(info), "%zu   •   0x%" PRIX64 " – 0x%" PRIX64, count, base, base + (size - 1));
    else {
        if (action != UPDATE_COUNT) {
            if (xxwidgets_hexview_set_selection(v->hex, hits[at], pattern.size) != XXWIDGETS_OK) return FALSE;
            gtk_widget_set_sensitive(v->selection, TRUE);
        }
        snprintf(info, sizeof(info), "%zu / %zu   •   0x%" PRIX64, at + 1, count, base + hits[at]);
    }
    gtk_label_set_text(GTK_LABEL(v->status), info);
    return TRUE;
}

static void changed(HexFind *v)
{
    search(v, SELECT_FIRST);
}

static void move(GtkWidget *button, HexFind *v)
{
    search(v, button == v->prev ? SELECT_PREVIOUS : SELECT_NEXT);
}

static void copy_addresses(HexFind *v)
{
    search(v, COPY_ADDRESSES);
}

static void use_selection(HexFind *v)
{
    guint8 data[CXDEBUGGER_SNAPSHOT_MEMORY];
    size_t size, offset, length;
    if (!v->ready || xxwidgets_hexview_get_data(v->hex, data, sizeof(data), &size) != XXWIDGETS_OK ||
        xxwidgets_hexview_get_selection(v->hex, &offset, &length) != XXWIDGETS_OK ||
        !length || offset >= size || length > size - offset) return;
    GString *text = g_string_new(NULL);
    for (size_t i = 0; i < length; ++i) g_string_append_printf(text, "%s%02X", i ? " " : "", data[offset + i]);
    v->filling = TRUE;
    gtk_combo_box_set_active(GTK_COMBO_BOX(v->mode), 0);
    gtk_entry_set_text(GTK_ENTRY(v->entry), text->str);
    v->filling = FALSE;
    g_string_free(text, TRUE);
    search(v, UPDATE_COUNT);
    gtk_widget_grab_focus(v->entry);
}

static gboolean key(GtkWidget *w, GdkEventKey *e, HexFind *v)
{
    (void)w;
    if (e->keyval == GDK_KEY_Escape) { gtk_widget_hide(v->dialog); return TRUE; }
    guint mods = e->state & gtk_accelerator_get_default_mod_mask();
    if (cx_local_key_matches(v->owner, "Next match", e)) {
        search(v, SELECT_NEXT);
        return TRUE;
    }
    if (cx_local_key_matches(v->owner, "Previous match", e)) {
        search(v, SELECT_PREVIOUS);
        return TRUE;
    }
    if (gtk_widget_has_focus(v->entry) && (e->keyval == GDK_KEY_Return || e->keyval == GDK_KEY_KP_Enter) &&
        !(mods & ~GDK_SHIFT_MASK)) {
        search(v, mods & GDK_SHIFT_MASK ? SELECT_PREVIOUS : SELECT_NEXT);
        return TRUE;
    }
    return FALSE;
}

void cx_hex_find_update(GtkWidget *dialog, gboolean ready)
{
    HexFind *v = g_object_get_data(G_OBJECT(dialog), "hex-find");
    v->ready = ready;
    if (gtk_widget_get_visible(dialog)) search(v, UPDATE_COUNT);
}

void cx_hex_find(GtkWidget **dialog, xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_widget *hex, int direction)
{
    if (!*dialog) {
        HexFind *v = g_new0(HexFind, 1);
        v->app = app;
        v->hex = hex;
        v->owner = owner;
        v->dialog = *dialog = gtk_dialog_new_with_buttons(TR("Find in Hex"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
                                                         GTK_DIALOG_DESTROY_WITH_PARENT, TR("Close"), GTK_RESPONSE_CLOSE, NULL);
        g_object_set_data_full(G_OBJECT(*dialog), "hex-find", v, g_free);
        g_signal_connect(*dialog, "destroy", G_CALLBACK(gtk_widget_destroyed), dialog);
        g_signal_connect_swapped(*dialog, "response", G_CALLBACK(gtk_widget_hide), *dialog);
        g_signal_connect(*dialog, "delete-event", G_CALLBACK(gtk_widget_hide_on_delete), NULL);
        g_signal_connect(*dialog, "key-press-event", G_CALLBACK(key), v);
        GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(*dialog)));
        gtk_container_set_border_width(GTK_CONTAINER(box), 12);
        gtk_box_set_spacing(box, 10);
        GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        v->mode = gtk_combo_box_text_new();
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(v->mode), TR("Hexadecimal"));
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(v->mode), "UTF-8");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(v->mode), "UTF-16LE");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(v->mode), "UTF-16BE");
        gtk_combo_box_set_active(GTK_COMBO_BOX(v->mode), 0);
        v->entry = gtk_entry_new();
        gtk_entry_set_max_length(GTK_ENTRY(v->entry), 1024);
        gtk_entry_set_width_chars(GTK_ENTRY(v->entry), 34);
        gtk_box_pack_start(GTK_BOX(bar), v->mode, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(bar), v->entry, TRUE, TRUE, 0);
        gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
        v->status = gtk_label_new(NULL);
        gtk_label_set_xalign(GTK_LABEL(v->status), 0);
        gtk_box_pack_start(box, v->status, FALSE, FALSE, 0);
        bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        v->selection = gtk_button_new_with_label(TR("Use selection"));
        v->copy = gtk_button_new_with_label(TR("Copy addresses"));
        v->prev = gtk_button_new_with_label(TR("Previous"));
        v->next = gtk_button_new_with_label(TR("Next"));
        gtk_box_pack_start(GTK_BOX(bar), v->selection, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(bar), v->copy, FALSE, FALSE, 0);
        gtk_box_pack_end(GTK_BOX(bar), v->next, FALSE, FALSE, 0);
        gtk_box_pack_end(GTK_BOX(bar), v->prev, FALSE, FALSE, 0);
        gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
        g_signal_connect_swapped(v->entry, "changed", G_CALLBACK(changed), v);
        g_signal_connect_swapped(v->mode, "changed", G_CALLBACK(changed), v);
        g_signal_connect_swapped(v->selection, "clicked", G_CALLBACK(use_selection), v);
        g_signal_connect_swapped(v->copy, "clicked", G_CALLBACK(copy_addresses), v);
        g_signal_connect(v->next, "clicked", G_CALLBACK(move), v);
        g_signal_connect(v->prev, "clicked", G_CALLBACK(move), v);
    }
    HexFind *v = g_object_get_data(G_OBJECT(*dialog), "hex-find");
    v->ready = TRUE;
    if (direction && search(v, direction < 0 ? SELECT_PREVIOUS : SELECT_NEXT)) return;
    gtk_widget_show_all(*dialog);
    gtk_window_present(GTK_WINDOW(*dialog));
    gtk_widget_grab_focus(v->entry);
    gtk_editable_select_region(GTK_EDITABLE(v->entry), 0, -1);
    search(v, UPDATE_COUNT);
}
