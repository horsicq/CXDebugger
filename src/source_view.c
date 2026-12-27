/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "dialog_size.h"
#include "modules.h"
#include "dialog_key.h"
#include <xxwidgets/xxwidgets_translation.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#define TR(s) xxwidgets_app_gettext(app, s)
enum { MAX_SOURCE = 2 * 1024 * 1024, MAX_LINE = 16384, MAX_LINES = 100000 };

/* DWARF paths describe a build machine. Never interpret a relative name
 * against the debugger's working directory, or launch a handler for a URI. */
static const char *read_source(const char *path, char **text)
{
    struct stat st;
    if (!g_path_is_absolute(path)) return "Relative source path. Choose a local file.";
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return "Source file unavailable.";
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return "Source file unavailable.";
    const char *error = "Source file unavailable.";
    char *data = NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) goto done;
    if (st.st_size > MAX_SOURCE) {
        error = "Source file exceeds 2 MiB.";
        goto done;
    }
    size_t size = (size_t)st.st_size, used = 0;
    data = g_malloc(size + 1);
    while (used < size) {
        ssize_t n = read(fd, data + used, size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto done;
        used += (size_t)n;
    }
    data[used] = '\0';
    if (!used || !g_utf8_validate(data, used, NULL)) {
        error = "Expected a non-empty UTF-8 text file.";
        goto done;
    }
    size_t width = 0, lines = 1;
    for (size_t i = 0; i < used; ++i) {
        if (data[i] == '\n' || data[i] == '\r') {
            width = 0;
            if (data[i] == '\r' && data[i + 1] == '\n') ++i;
            if (i + 1 < used && ++lines > MAX_LINES) {
                error = "Source file exceeds 100,000 lines.";
                goto done;
            }
        } else if (++width > MAX_LINE) {
            error = "Source line exceeds 16 KiB.";
            goto done;
        }
    }
    *text = data;
    data = NULL;
    error = NULL;
done:
    close(fd);
    g_free(data);
    return error;
}

static void file_selected(GtkDialog *chooser, gint response, xxwidgets_app *app)
{
    GtkWindow *dialog = gtk_window_get_transient_for(GTK_WINDOW(chooser));
    char *file = response == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser)) : NULL;
    if (file && dialog) {
        GtkWindow *owner = gtk_window_get_transient_for(dialog);
        guint line = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(dialog), "source-line"));
        if (owner && line) {
            cx_source_show(app, owner, file, line);
            gtk_widget_destroy(GTK_WIDGET(dialog)); /* also destroys its chooser */
            g_free(file);
            return;
        }
    }
    g_free(file);
    gtk_widget_destroy(GTK_WIDGET(chooser));
}

static void choose_file(GtkButton *button, xxwidgets_app *app)
{
    GtkWindow *owner = GTK_WINDOW(gtk_widget_get_toplevel(GTK_WIDGET(button)));
    GtkWidget *chooser = gtk_file_chooser_dialog_new(TR("Choose local file"), owner, GTK_FILE_CHOOSER_ACTION_OPEN,
                                                     TR("Cancel"), GTK_RESPONSE_CANCEL, TR("Open File"), GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_local_only(GTK_FILE_CHOOSER(chooser), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(chooser), TRUE);
    gtk_window_set_modal(GTK_WINDOW(chooser), TRUE);
    g_signal_connect(chooser, "response", G_CALLBACK(file_selected), app);
    gtk_widget_show(chooser);
}

typedef struct {
    xxwidgets_app *app;
    GtkTextView *view;
    GtkWidget *search, *previous, *next, *number, *status;
    gint count;
    gint match_start, match_end;
    guint recorded;
    gboolean fresh;
} SourceNav;

/* Draw only the visible rows. Keeping numbers outside the buffer preserves
 * exact source text for selection, clipboard operations and search. */
static void size_gutter(GtkWidget *widget, SourceNav *nav)
{
    char digits[24];
    g_snprintf(digits, sizeof(digits), "%d", MAX(10, nav->count));
    memset(digits, '8', strlen(digits));
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, digits);
    gint width, height;
    pango_layout_get_pixel_size(layout, &width, &height);
    g_object_unref(layout);
    gtk_text_view_set_border_window_size(nav->view, GTK_TEXT_WINDOW_LEFT, width + height + 12);
}

static gboolean draw_gutter(GtkWidget *widget, cairo_t *cr, SourceNav *nav)
{
    GtkTextView *view = nav->view;
    GdkWindow *left = gtk_text_view_get_window(view, GTK_TEXT_WINDOW_LEFT);
    if (!left || !gtk_cairo_should_draw_window(cr, left)) return FALSE;
    cairo_save(cr);
    gtk_cairo_transform_to_window(cr, widget, left);
    int width = gdk_window_get_width(left);
    int height = gdk_window_get_height(left);
    cairo_rectangle(cr, 0, 0, width, height);
    cairo_clip(cr);
    GtkStyleContext *style = gtk_widget_get_style_context(widget);
    GdkRGBA color;
    gtk_style_context_get_color(style, gtk_style_context_get_state(style), &color);
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, 0.06);
    cairo_paint(cr);
    GdkRectangle area;
    gtk_text_view_get_visible_rect(view, &area);
    GtkTextIter iter;
    gtk_text_view_get_line_at_y(view, &iter, area.y, NULL);
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, NULL);
    do {
        int y, row_height, top;
        gtk_text_view_get_line_yrange(view, &iter, &y, &row_height);
        gtk_text_view_buffer_to_window_coords(view, GTK_TEXT_WINDOW_LEFT, 0, y, NULL, &top);
        int line = gtk_text_iter_get_line(&iter) + 1;
        if (top >= height || line > nav->count) break;
        gboolean recorded = (guint)line == nav->recorded;
        cairo_set_source_rgba(cr, color.red, color.green, color.blue, recorded ? 1 : 0.65);
        if (recorded) {
            double mid = top + row_height / 2.0;
            double radius = MIN(width / 6.0, row_height / 3.0);
            cairo_move_to(cr, 4, mid - radius);
            cairo_line_to(cr, 4 + radius * 1.5, mid);
            cairo_line_to(cr, 4, mid + radius);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
        char number[24];
        g_snprintf(number, sizeof(number), "%d", line);
        pango_layout_set_text(layout, number, -1);
        int w, h;
        pango_layout_get_pixel_size(layout, &w, &h);
        cairo_move_to(cr, width - w - 5, top + (row_height - h) / 2);
        pango_cairo_show_layout(cr, layout);
    } while (gtk_text_iter_forward_line(&iter));
    g_object_unref(layout);
    cairo_restore(cr);
    return FALSE;
}

static void select_text(SourceNav *nav, GtkTextIter *start, GtkTextIter *end)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(nav->view);
    gtk_text_buffer_select_range(buffer, start, end);
    if (gtk_widget_get_mapped(GTK_WIDGET(nav->view)))
        gtk_text_view_scroll_to_mark(nav->view, gtk_text_buffer_get_insert(buffer), 0, TRUE, 0, 0.4);
    char number[24];
    g_snprintf(number, sizeof(number), "%d", gtk_text_iter_get_line(start) + 1);
    gtk_entry_set_text(GTK_ENTRY(nav->number), number);
    gtk_label_set_text(GTK_LABEL(nav->status), "");
}

static gboolean select_line(SourceNav *nav, guint line)
{
    if (!line || line > (guint)nav->count) return FALSE;
    nav->match_end = 0;
    GtkTextIter start, end;
    gtk_text_buffer_get_iter_at_line(gtk_text_view_get_buffer(nav->view), &start, (gint)line - 1);
    end = start;
    if (!gtk_text_iter_ends_line(&end)) gtk_text_iter_forward_to_line_end(&end);
    select_text(nav, &start, &end);
    nav->fresh = TRUE;
    return TRUE;
}

static void recorded_line(GtkWidget *widget, SourceNav *nav)
{
    (void)widget;
    if (select_line(nav, nav->recorded)) gtk_widget_grab_focus(GTK_WIDGET(nav->view));
}

static void jump_to_line(GtkWidget *widget, SourceNav *nav)
{
    (void)widget;
    const char *input = gtk_entry_get_text(GTK_ENTRY(nav->number));
    guint64 line = g_ascii_strtoull(input, NULL, 10);
    if (input[strspn(input, "0123456789")] || line > (guint)nav->count || !select_line(nav, (guint)line)) {
        gtk_label_set_text(GTK_LABEL(nav->status), xxwidgets_app_gettext(nav->app, "Invalid line number"));
        gtk_entry_grab_focus_without_selecting(GTK_ENTRY(nav->number));
        return;
    }
    gtk_widget_grab_focus(GTK_WIDGET(nav->view));
}

static void query_changed(GtkEntry *entry, SourceNav *nav)
{
    gboolean enabled = *gtk_entry_get_text(entry) != '\0';
    gtk_widget_set_sensitive(nav->previous, enabled);
    gtk_widget_set_sensitive(nav->next, enabled);
    gtk_label_set_text(GTK_LABEL(nav->status), "");
    nav->fresh = TRUE;
}

static void find_text(GtkWidget *widget, SourceNav *nav)
{
    const char *text = gtk_entry_get_text(GTK_ENTRY(nav->search));
    if (!*text) {
        gtk_widget_grab_focus(nav->search);
        return;
    }
    gboolean backwards = widget == nav->previous;
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(nav->view);
    GtkTextIter start, end, from;
    gtk_text_buffer_get_selection_bounds(buffer, &start, &end);
    /* Include the current selection on the first search for a new phrase. */
    from = backwards ? (nav->fresh ? end : start) : (nav->fresh ? start : end);
    for (int pass = 0; pass < 2; ++pass) {
        gboolean found = backwards ?
            gtk_text_iter_backward_search(&from, text, GTK_TEXT_SEARCH_CASE_INSENSITIVE, &start, &end, NULL) :
            gtk_text_iter_forward_search(&from, text, GTK_TEXT_SEARCH_CASE_INSENSITIVE, &start, &end, NULL);
        if (found) {
            select_text(nav, &start, &end);
            nav->match_start = gtk_text_iter_get_offset(&start);
            nav->match_end = gtk_text_iter_get_offset(&end);
            nav->fresh = FALSE;
            if (pass) gtk_label_set_text(GTK_LABEL(nav->status), xxwidgets_app_gettext(nav->app, "Search wrapped"));
            return;
        }
        if (backwards) gtk_text_buffer_get_end_iter(buffer, &from);
        else gtk_text_buffer_get_start_iter(buffer, &from);
    }
    gtk_label_set_text(GTK_LABEL(nav->status), xxwidgets_app_gettext(nav->app, "No matches"));
}

static gboolean source_key(GtkWindow *window, GdkEventKey *event, SourceNav *nav)
{
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    gboolean clearing = !mods && event->keyval == GDK_KEY_Escape && *gtk_entry_get_text(GTK_ENTRY(nav->search));
    if (cx_filter_key(event, nav->search, GTK_WIDGET(nav->view))) {
        /* Selecting text in a GTK entry can take the X11 primary selection.
         * Restore the match only if the user hasn't moved the source cursor. */
        if (clearing && nav->match_end) {
            GtkTextBuffer *buffer = gtk_text_view_get_buffer(nav->view);
            GtkTextIter start, end;
            if (!gtk_text_buffer_get_selection_bounds(buffer, &start, &end) && gtk_text_iter_get_offset(&start) == nav->match_start) {
                gtk_text_buffer_get_iter_at_offset(buffer, &end, nav->match_end);
                gtk_text_buffer_select_range(buffer, &start, &end);
            }
        }
        return TRUE;
    }
    if (mods == GDK_CONTROL_MASK) {
        guint key = cx_dialog_key(event);
        if (key == GDK_KEY_l) {
            recorded_line(NULL, nav);
            return TRUE;
        }
        if (key != GDK_KEY_g) return FALSE;
        gtk_widget_grab_focus(nav->number);
        gtk_editable_select_region(GTK_EDITABLE(nav->number), 0, -1);
        return TRUE;
    }
    if ((mods == 0 || mods == GDK_SHIFT_MASK) &&
        (event->keyval == GDK_KEY_F3 || (gtk_window_get_focus(window) == nav->search &&
         (event->keyval == GDK_KEY_Return || event->keyval == GDK_KEY_KP_Enter)))) {
        find_text(mods ? nav->previous : nav->next, nav);
        return TRUE;
    }
    return FALSE;
}

static GtkWidget *nav_button(GtkBox *bar, const char *label, const char *hint, GCallback action, SourceNav *nav)
{
    GtkWidget *button = gtk_button_new_with_label(label);
    gtk_widget_set_tooltip_text(button, hint);
    gtk_box_pack_start(bar, button, FALSE, FALSE, 0);
    g_signal_connect(button, "clicked", action, nav);
    return button;
}

static SourceNav *navigation(xxwidgets_app *app, GtkWidget *dialog, GtkBox *box, GtkTextView *view, gint count, guint line, int dialog_width)
{
    SourceNav *nav = g_new0(SourceNav, 1);
    nav->app = app;
    nav->view = view;
    nav->count = count;
    nav->recorded = line;
    g_object_set_data_full(G_OBJECT(dialog), "source-nav", nav, g_free);
    size_gutter(GTK_WIDGET(view), nav);
    g_signal_connect(view, "style-updated", G_CALLBACK(size_gutter), nav);
    g_signal_connect_after(view, "draw", G_CALLBACK(draw_gutter), nav);
    GtkWidget *groups = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(box, groups, FALSE, FALSE, 0);
    GtkBox *bar = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    gtk_box_pack_start(GTK_BOX(groups), GTK_WIDGET(bar), TRUE, TRUE, 0);
    nav->search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(nav->search), TR("Find in source (Ctrl+F)"));
    gtk_box_pack_start(bar, nav->search, TRUE, TRUE, 0);
    nav->previous = nav_button(bar, TR("Previous"), "Shift+F3", G_CALLBACK(find_text), nav);
    nav->next = nav_button(bar, TR("Next"), "F3", G_CALLBACK(find_text), nav);
    bar = GTK_BOX(gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6));
    gtk_box_pack_start(GTK_BOX(groups), GTK_WIDGET(bar), FALSE, FALSE, 0);
    nav->number = gtk_entry_new();
    gtk_entry_set_width_chars(GTK_ENTRY(nav->number), 7);
    gtk_entry_set_input_purpose(GTK_ENTRY(nav->number), GTK_INPUT_PURPOSE_DIGITS);
    gtk_widget_set_tooltip_text(nav->number, TR("Line number (Ctrl+G)"));
    gtk_box_pack_start(bar, nav->number, FALSE, FALSE, 0);
    char *total = g_strdup_printf("/ %d", count);
    gtk_box_pack_start(bar, gtk_label_new(total), FALSE, FALSE, 0);
    g_free(total);
    nav_button(bar, TR("Go"), "Ctrl+G", G_CALLBACK(jump_to_line), nav);
    GtkWidget *reset = nav_button(bar, TR("Recorded line"), "Ctrl+L", G_CALLBACK(recorded_line), nav);
    gtk_widget_set_sensitive(reset, line && line <= (guint)count);
    cx_dialog_fit_groups(groups, dialog_width);
    nav->status = gtk_label_new("");
    gtk_box_pack_start(box, nav->status, FALSE, FALSE, 0);
    g_signal_connect(nav->number, "activate", G_CALLBACK(jump_to_line), nav);
    g_signal_connect(nav->search, "changed", G_CALLBACK(query_changed), nav);
    g_signal_connect(nav->search, "activate", G_CALLBACK(find_text), nav);
    g_signal_connect(dialog, "key-press-event", G_CALLBACK(source_key), nav);
    query_changed(GTK_ENTRY(nav->search), nav);
    return nav;
}

/* A newly mapped text view has only laid out its first screen. Defer the
 * jump until GTK has updated the vertical adjustment for the document. */
static gboolean reveal_location(gpointer data)
{
    GtkTextView *view = GTK_TEXT_VIEW(data);
    if (gtk_widget_get_mapped(GTK_WIDGET(view))) {
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
        gtk_text_view_scroll_to_mark(view, gtk_text_buffer_get_insert(buffer), 0, TRUE, 0, 0.4);
    }
    return G_SOURCE_REMOVE;
}

void cx_source_show(xxwidgets_app *app, GtkWindow *owner, const char *path, guint line)
{
    GtkWidget *dialog = gtk_dialog_new_with_buttons(TR("Source code"), owner, GTK_DIALOG_DESTROY_WITH_PARENT,
                                                   TR("Close"), GTK_RESPONSE_CLOSE, NULL);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    g_object_set_data(G_OBJECT(dialog), "source-line", GUINT_TO_POINTER(line));
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 10);
    gtk_box_set_spacing(box, 8);
    char *display = g_filename_display_name(path);
    char *location = g_strdup_printf("%s:%u", display, line);
    GtkWidget *label = gtk_label_new(location);
    gtk_label_set_selectable(GTK_LABEL(label), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_tooltip_text(label, location);
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *choose = gtk_button_new_with_label(TR("Choose local file"));
    g_signal_connect(choose, "clicked", G_CALLBACK(choose_file), app);
    gtk_box_pack_start(GTK_BOX(bar), label, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(bar), choose, FALSE, FALSE, 0);
    gtk_box_pack_start(box, bar, FALSE, FALSE, 0);
    g_free(display);
    g_free(location);

    char *text = NULL;
    const char *error = read_source(path, &text);
    int dialog_width = cx_dialog_default_size(GTK_WINDOW(dialog), text ? 860 : 520, text ? 540 : -1);
    GtkTextView *view = NULL;
    gboolean selected = FALSE;
    if (text) {
        view = GTK_TEXT_VIEW(gtk_text_view_new());
        gtk_text_view_set_editable(view, FALSE);
        gtk_text_view_set_monospace(view, TRUE);
        gtk_text_view_set_left_margin(view, 8);
        GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
        gtk_text_buffer_set_text(buffer, text, -1);
        size_t size = strlen(text);
        gint count = gtk_text_buffer_get_line_count(buffer);
        if (size && (text[size - 1] == '\n' || text[size - 1] == '\r')) --count;
        g_free(text);
        SourceNav *nav = navigation(app, dialog, box, view, count, line, dialog_width);
        GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
        gtk_container_add(GTK_CONTAINER(scroll), GTK_WIDGET(view));
        gtk_box_pack_start(box, scroll, TRUE, TRUE, 0);
        selected = select_line(nav, line);
        if (!selected) error = "The recorded line is outside the local file.";
    }
    if (error) gtk_box_pack_start(box, gtk_label_new(TR(error)), FALSE, FALSE, 0);
    gtk_widget_show_all(dialog);
    if (view) gtk_widget_grab_focus(GTK_WIDGET(view));
    if (selected) g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, reveal_location, g_object_ref(view), g_object_unref);
}
