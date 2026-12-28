/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "fonts.h"
#include "cx_catalog.h"
#include <xxwidgets/xxwidgets_font_options.h>
#include <gtk/gtk.h>
#include <string.h>

static const struct {
    const char *name, *sample;
} panes[] = {
    [XXWIDGETS_DEBUGGER_CONTROL_DISASM] = {"Disasm", "00401000   mov rax, rbx"},
    [XXWIDGETS_DEBUGGER_CONTROL_HEX] = {"Hex", "48 65 6C 6C 6F   Hello"},
    [XXWIDGETS_DEBUGGER_CONTROL_STACK] = {"Stack", "SP+0x08   00007FFF0120"},
    [XXWIDGETS_DEBUGGER_CONTROL_REGISTERS] = {"Registers", "RAX   0000000000401000"}
};
#define COUNT G_N_ELEMENTS(panes)

static char *filename(void)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", "fonts.ini", NULL);
}

static gboolean decode(PangoFontDescription *desc, xxwidgets_font *font)
{
    const char *name = desc ? pango_font_description_get_family(desc) : NULL;
    if (!name || !*name || strlen(name) >= sizeof(font->family) || pango_font_description_get_size_is_absolute(desc)) return FALSE;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        if (*p < 32 || *p == 127) return FALSE;
    int units = pango_font_description_get_size(desc);
    if (units < 4 * PANGO_SCALE || units > 96 * PANGO_SCALE) return FALSE;
    int size = (units + PANGO_SCALE / 2) / PANGO_SCALE;
    g_strlcpy(font->family, name, sizeof(font->family));
    font->point_size = size;
    font->bold = pango_font_description_get_weight(desc) >= PANGO_WEIGHT_BOLD;
    font->italic = pango_font_description_get_style(desc) != PANGO_STYLE_NORMAL;
    return TRUE;
}

static PangoFontDescription *describe(const xxwidgets_font *font)
{
    PangoFontDescription *desc = pango_font_description_new();
    pango_font_description_set_family(desc, font->family);
    pango_font_description_set_size(desc, font->point_size * PANGO_SCALE);
    pango_font_description_set_weight(desc, font->bold ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_style(desc, font->italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
    return desc;
}

static const char *const roles[] = {"Controls", "Tables", "Trees", "Text fields"};
static const char *const themes[] = {"System", "Light", "Dark"};

static int selection(GKeyFile *ini, const char *key, const char *const *names, size_t count)
{
    char *value = g_key_file_get_string(ini, "General", key, NULL);
    size_t i = 0;
    while (i < count && g_strcmp0(value, names[i])) ++i;
    g_free(value);
    return i < count ? (int)i : 0;
}

static void theme_set(GtkWidget *window, int index)
{
    GtkSettings *settings = gtk_widget_get_settings(window);
    if (!g_object_get_data(G_OBJECT(settings), "cx-system-theme")) {
        char *name = NULL;
        gboolean dark = FALSE;
        g_object_get(settings, "gtk-theme-name", &name, "gtk-application-prefer-dark-theme", &dark, NULL);
        g_object_set_data_full(G_OBJECT(settings), "cx-system-theme", name, g_free);
        g_object_set_data(G_OBJECT(settings), "cx-system-dark", GINT_TO_POINTER(dark));
    }
    const char *name = g_object_get_data(G_OBJECT(settings), "cx-system-theme");
    gboolean dark = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(settings), "cx-system-dark"));
    g_object_set(settings, "gtk-theme-name", index ? "Adwaita" : name,
                 "gtk-application-prefer-dark-theme", index ? index == 2 : dark, NULL);
    g_object_set_data(G_OBJECT(window), "cx-theme", GINT_TO_POINTER(index));
}

static gboolean language_set(xxwidgets_app *app, GtkWidget *window, int index)
{
    if (index < 0 || index >= (int)G_N_ELEMENTS(languages)) return FALSE;
    xxwidgets_status status = languages[index].data
                                  ? xxwidgets_app_load_po(app, languages[index].data, languages[index].size, NULL)
                                  : xxwidgets_app_clear_translation(app);
    if (status != XXWIDGETS_OK) return FALSE;
    g_object_set_data(G_OBJECT(window), "cx-language", GINT_TO_POINTER(index));
    return TRUE;
}

static gboolean read_font(GKeyFile *ini, const char *name, xxwidgets_font *font)
{
    char *value = g_key_file_get_string(ini, "Fonts", name, NULL);
    if (!value) return FALSE;
    PangoFontDescription *desc = pango_font_description_from_string(value);
    gboolean ok = decode(desc, font);
    pango_font_description_free(desc);
    g_free(value);
    return ok;
}

static void write_font(GKeyFile *ini, const char *name, const xxwidgets_font *font)
{
    if (!font->point_size) return;
    PangoFontDescription *desc = describe(font);
    char *value = pango_font_description_to_string(desc);
    g_key_file_set_string(ini, "Fonts", name, value);
    g_free(value);
    pango_font_description_free(desc);
}

void cxdebugger_general_load(xxwidgets_app *app, xxwidgets_widget *owner)
{
    GtkWidget *window = xxwidgets_widget_native_handle(owner);
    char *path = filename();
    GKeyFile *ini = g_key_file_new();
    if (g_key_file_load_from_file(ini, path, G_KEY_FILE_NONE, NULL)) {
        int theme = selection(ini, "Theme", themes, G_N_ELEMENTS(themes));
        if (theme) theme_set(window, theme);
        char *code = g_key_file_get_string(ini, "General", "Language", NULL);
        size_t language = 0;
        while (language < G_N_ELEMENTS(languages) && g_strcmp0(code, languages[language].code)) ++language;
        g_free(code);
        language_set(app, window, language < G_N_ELEMENTS(languages) ? (int)language : 0);
        xxwidgets_font_options fonts;
        xxwidgets_app_get_font_options(app, &fonts);
        for (size_t i = 0; i < G_N_ELEMENTS(roles); ++i) read_font(ini, roles[i], &fonts.fonts[i]);
        xxwidgets_app_set_font_options(app, &fonts);
    }
    g_key_file_unref(ini);
    g_free(path);
}

void cxdebugger_fonts_load(xxwidgets_debugger *view)
{
    char *path = filename();
    GKeyFile *ini = g_key_file_new();
    if (g_key_file_load_from_file(ini, path, G_KEY_FILE_NONE, NULL)) {
        for (size_t i = 0; i < COUNT; ++i) {
            xxwidgets_font font = {0};
            if (read_font(ini, panes[i].name, &font)) xxwidgets_listing_set_font(xxwidgets_debugger_control(view, i), &font);
        }
    }
    g_key_file_unref(ini);
    g_free(path);
}

gboolean cxdebugger_fonts_apply(FontRow *rows, General *general, xxwidgets_app *app, xxwidgets_widget *owner)
{
    GtkWidget *window = xxwidgets_widget_native_handle(owner);
    int theme = gtk_combo_box_get_active(GTK_COMBO_BOX(general->theme));
    int language = gtk_combo_box_get_active(GTK_COMBO_BOX(general->language));
    if (theme < 0 || theme >= (int)G_N_ELEMENTS(themes) || language < 0 || language >= (int)G_N_ELEMENTS(languages)) return FALSE;
    gboolean edited = theme != general->original_theme || language != general->original_language;
    for (size_t i = 0; i < G_N_ELEMENTS(roles); ++i) edited |= general->fonts[i].edited;
    for (size_t i = 0; i < COUNT; ++i) edited |= rows[i].edited;
    if (!edited) return TRUE;
    xxwidgets_font previous[COUNT];
    gboolean changed[COUNT] = {FALSE};
    for (size_t i = 0; i < COUNT; ++i)
        if (xxwidgets_listing_get_font(rows[i].view, &previous[i]) != XXWIDGETS_OK) return FALSE;

    GKeyFile *ini = g_key_file_new();
    char *path = filename(), *dir = g_path_get_dirname(path);
    size_t i = 0;
    for (; i < COUNT; ++i) {
        const xxwidgets_font *font = &rows[i].font;
        changed[i] = previous[i].point_size != font->point_size || previous[i].bold != font->bold ||
                     previous[i].italic != font->italic || g_ascii_strcasecmp(previous[i].family, font->family);
        if (changed[i] && xxwidgets_listing_set_font(rows[i].view, font) != XXWIDGETS_OK) break;
        write_font(ini, panes[i].name, font);
    }
    xxwidgets_font_options old, next;
    xxwidgets_app_get_font_options(app, &old);
    next = old;
    for (size_t j = 0; j < G_N_ELEMENTS(roles); ++j) {
        next.fonts[j] = general->fonts[j].font;
        write_font(ini, roles[j], &next.fonts[j]);
    }
    g_key_file_set_string(ini, "General", "Theme", themes[theme]);
    g_key_file_set_string(ini, "General", "Language", languages[language].code);
    gboolean lang_changed = language != general->original_language;
    gboolean ok = i == COUNT && !g_mkdir_with_parents(dir, 0700) &&
                  xxwidgets_app_set_font_options(app, &next) == XXWIDGETS_OK &&
                  (!lang_changed || language_set(app, window, language)) && g_key_file_save_to_file(ini, path, NULL);
    if (ok) {
        if (theme != general->original_theme) theme_set(window, theme);
        general->original_theme = theme;
        general->original_language = language;
        for (size_t j = 0; j < G_N_ELEMENTS(roles); ++j) general->fonts[j].edited = FALSE;
    } else {
        xxwidgets_app_set_font_options(app, &old);
        if (lang_changed) language_set(app, window, general->original_language);
        while (i) {
            --i;
            if (changed[i]) xxwidgets_listing_set_font(rows[i].view, &previous[i]);
        }
    }
    if (ok) for (size_t j = 0; j < COUNT; ++j) rows[j].edited = FALSE;
    g_free(dir);
    g_free(path);
    g_key_file_unref(ini);
    return ok;
}

static void preview(FontRow *row)
{
    PangoFontDescription *desc = row->font.family[0] ? describe(&row->font) :
        pango_font_description_copy(pango_context_get_font_description(gtk_widget_get_pango_context(row->button)));
    if (!row->font.point_size) {
        PangoContext *context = gtk_widget_get_pango_context(row->button);
        int size = pango_font_description_get_size(pango_context_get_font_description(context));
        pango_font_description_set_size(desc, size ? size : 10 * PANGO_SCALE);
    }
    gtk_font_chooser_set_font_desc(GTK_FONT_CHOOSER(row->button), desc);
    PangoAttrList *attrs = pango_attr_list_new();
    pango_attr_list_insert(attrs, pango_attr_font_desc_new(desc));
    gtk_label_set_attributes(GTK_LABEL(row->sample), attrs);
    pango_attr_list_unref(attrs);
    pango_font_description_free(desc);
    row->valid = TRUE;
    gtk_widget_hide(row->warning);
}

static void choose(GtkFontButton *button, gpointer data)
{
    FontRow *row = data;
    PangoFontDescription *desc = gtk_font_chooser_get_font_desc(GTK_FONT_CHOOSER(button));
    row->edited = TRUE;
    row->valid = decode(desc, &row->font);
    if (desc) pango_font_description_free(desc);
    if (row->valid) preview(row);
    else gtk_widget_show(row->warning);
}

static void reset(GtkButton *button, gpointer data)
{
    (void)button;
    FontRow *row = data;
    row->edited = TRUE;
    row->font = row->view ? (xxwidgets_font){"Monospace", 0, 0, 0} : (xxwidgets_font){0};
    preview(row);
}

static gboolean fixed_pitch(const PangoFontFamily *family, const PangoFontFace *face, gpointer data)
{
    (void)face;
    (void)data;
    return pango_font_family_is_monospace((PangoFontFamily *)family);
}

void cxdebugger_font_reset(FontRow *row)
{
    reset(NULL, row);
}

static GtkWidget *font_row(FontRow *row, const char *title, const char *text, gboolean fixed)
{
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    GtkWidget *label = gtk_label_new(row->view ? "Font" : title), *clear = gtk_button_new_with_label("Reset font");
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    if (!row->view) gtk_widget_set_size_request(label, 122, -1);
    row->button = gtk_font_button_new();
    if (!row->view) gtk_widget_set_size_request(row->button, 220, -1);
    gtk_font_button_set_title(GTK_FONT_BUTTON(row->button), title);
    gtk_font_chooser_set_preview_text(GTK_FONT_CHOOSER(row->button), text);
    if (fixed)
        gtk_font_chooser_set_filter_func(GTK_FONT_CHOOSER(row->button), fixed_pitch, NULL, NULL);
    row->sample = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(row->sample), 0);
    gtk_label_set_ellipsize(GTK_LABEL(row->sample), PANGO_ELLIPSIZE_END);
    gtk_widget_set_size_request(row->sample, 260, -1);
    gtk_widget_set_hexpand(row->sample, TRUE);
    gtk_grid_attach(GTK_GRID(grid), label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), row->button, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), row->sample, 2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), clear, 3, 0, 1, 1);
    row->warning = gtk_label_new("Choose a font between 4 and 96 points.");
    gtk_widget_set_no_show_all(row->warning, TRUE);
    gtk_label_set_xalign(GTK_LABEL(row->warning), 0);
    gtk_label_set_line_wrap(GTK_LABEL(row->warning), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(row->warning), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(row->warning), 24);
    gtk_widget_set_halign(row->warning, GTK_ALIGN_START);
    gtk_style_context_add_class(gtk_widget_get_style_context(row->warning), "error");
    gtk_grid_attach(GTK_GRID(grid), row->warning, 1, 1, 3, 1);
    preview(row);
    g_signal_connect(row->button, "font-set", G_CALLBACK(choose), row);
    g_signal_connect(clear, "clicked", G_CALLBACK(reset), row);
    return grid;
}

GtkWidget *cxdebugger_font_row(FontRow *row, xxwidgets_debugger *view, xxwidgets_debugger_control_id i)
{
    row->view = xxwidgets_debugger_control(view, i);
    xxwidgets_listing_get_font(row->view, &row->font);
    return font_row(row, panes[i].name, panes[i].sample, i == XXWIDGETS_DEBUGGER_CONTROL_HEX);
}

void cxdebugger_general_reset(General *general)
{
    gtk_combo_box_set_active(GTK_COMBO_BOX(general->theme), 0);
    gtk_combo_box_set_active(GTK_COMBO_BOX(general->language), 0);
    for (size_t i = 0; i < G_N_ELEMENTS(roles); ++i) cxdebugger_font_reset(&general->fonts[i]);
}

static void heading(GtkWidget *box, const char *title)
{
    GtkWidget *label = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(label), "title");
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
}

void cxdebugger_general_page(General *general, xxwidgets_app *app, xxwidgets_widget *owner)
{
    GtkWidget *window = xxwidgets_widget_native_handle(owner);
    general->original_theme = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(window), "cx-theme"));
    general->original_language = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(window), "cx-language"));
    GtkWidget *box = general->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(box), 22);
    heading(box, "Interface");
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 18);
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);
    general->theme = gtk_combo_box_text_new();
    general->language = gtk_combo_box_text_new();
    gtk_widget_set_name(general->theme, "cx-theme");
    gtk_widget_set_name(general->language, "cx-language");
    for (size_t i = 0; i < G_N_ELEMENTS(themes); ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(general->theme), xxwidgets_app_gettext(app, themes[i]));
    for (size_t i = 0; i < G_N_ELEMENTS(languages); ++i)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(general->language), languages[i].label);
    gtk_combo_box_set_active(GTK_COMBO_BOX(general->theme), general->original_theme);
    gtk_combo_box_set_active(GTK_COMBO_BOX(general->language), general->original_language);
    for (int i = 0; i < 2; ++i) {
        GtkWidget *label = gtk_label_new(i ? "Language" : "Theme");
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_widget_set_size_request(label, 120, -1);
        GtkWidget *combo = i ? general->language : general->theme;
        gtk_widget_set_size_request(combo, 220, -1);
        gtk_grid_attach(GTK_GRID(grid), label, 0, i, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), combo, 1, i, 1, 1);
    }
    gtk_box_pack_start(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 6);
    heading(box, "Interface fonts");
    xxwidgets_font_options fonts;
    xxwidgets_app_get_font_options(app, &fonts);
    GtkSizeGroup *groups[] = {gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL), gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL)};
    for (size_t i = 0; i < G_N_ELEMENTS(roles); ++i) {
        general->fonts[i].font = fonts.fonts[i];
        GtkWidget *line = font_row(&general->fonts[i], roles[i], "Aa Bb  012345  Жж", FALSE);
        for (int j = 0; j < 2; ++j)
            gtk_size_group_add_widget(groups[j], gtk_grid_get_child_at(GTK_GRID(line), j, 0));
        gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    }
    for (int j = 0; j < 2; ++j) g_object_unref(groups[j]);
    GtkWidget *hint = gtk_label_new("Disasm, Hex, Stack and Registers have their own font settings.");
    gtk_label_set_xalign(GTK_LABEL(hint), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(hint), "dim-label");
    gtk_box_pack_start(GTK_BOX(box), hint, FALSE, FALSE, 0);
    GtkWidget *reset_page = gtk_button_new_with_label("Reset General");
    gtk_widget_set_halign(reset_page, GTK_ALIGN_END);
    gtk_box_pack_end(GTK_BOX(box), reset_page, FALSE, FALSE, 0);
    g_signal_connect_swapped(reset_page, "clicked", G_CALLBACK(cxdebugger_general_reset), general);
}

/* The sidebar and palette tables are native GTK children, outside the
 * xxwidgets control tree. Use the same roles as their xxwidgets peers. */
static void style_navigation(GtkWidget *widget, gpointer data)
{
    if (GTK_IS_LABEL(widget)) gtk_label_set_attributes(GTK_LABEL(widget), data);
    else if (GTK_IS_CONTAINER(widget)) gtk_container_foreach(GTK_CONTAINER(widget), style_navigation, data);
}

static void style_tables(GtkWidget *widget, gpointer data)
{
    if (GTK_IS_TREE_VIEW(widget)) {
        GtkTreeView *tree = GTK_TREE_VIEW(widget);
        for (guint i = 0; i < gtk_tree_view_get_n_columns(tree); ++i) {
            GtkTreeViewColumn *column = gtk_tree_view_get_column(tree, i);
            GList *cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(column));
            for (GList *cell = cells; cell; cell = cell->next) g_object_set(cell->data, "font-desc", data, NULL);
            g_list_free(cells);
            gtk_tree_view_column_queue_resize(column);
        }
    } else if (GTK_IS_CONTAINER(widget)) gtk_container_foreach(GTK_CONTAINER(widget), style_tables, data);
}

void cxdebugger_style_options(xxwidgets_app *app, GtkWidget *sidebar, GtkWidget *stack)
{
    xxwidgets_font_options fonts;
    xxwidgets_app_get_font_options(app, &fonts);
    const xxwidgets_font *tree = &fonts.fonts[XXWIDGETS_FONT_TREE_VIEWS];
    const xxwidgets_font *table = &fonts.fonts[XXWIDGETS_FONT_TABLE_VIEWS];
    PangoAttrList *attrs = pango_attr_list_new();
    if (tree->point_size) {
        PangoFontDescription *desc = describe(tree);
        pango_attr_list_insert(attrs, pango_attr_font_desc_new(desc));
        pango_font_description_free(desc);
    }
    style_navigation(sidebar, attrs);
    pango_attr_list_unref(attrs);
    PangoFontDescription *desc = table->point_size ? describe(table) : NULL;
    style_tables(stack, desc);
    if (desc) pango_font_description_free(desc);
}
