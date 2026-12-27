/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_FONTS_H
#define CXDEBUGGER_FONTS_H
#include <xxwidgets/xxwidgets_debugger.h>

#include <xxwidgets/xxwidgets_translation.h>
#include <gtk/gtk.h>
#include <xxwidgets/xxwidgets_font_options.h>

typedef struct {
    xxwidgets_widget *view;
    xxwidgets_font font;
    GtkWidget *button, *sample, *warning;
    gboolean valid, edited;
} FontRow;

GtkWidget *cxdebugger_font_row(FontRow *row, xxwidgets_debugger *view, xxwidgets_debugger_control_id id);
void cxdebugger_font_reset(FontRow *row);
typedef struct {
    GtkWidget *page, *theme, *language;
    FontRow fonts[XXWIDGETS_FONT_HEX_VIEWS];
    int original_theme, original_language;
} General;

void cxdebugger_general_load(xxwidgets_app *app, xxwidgets_widget *owner);
void cxdebugger_fonts_load(xxwidgets_debugger *view);
void cxdebugger_general_page(General *general, xxwidgets_app *app, xxwidgets_widget *owner);
void cxdebugger_style_options(xxwidgets_app *app, GtkWidget *sidebar, GtkWidget *stack);
void cxdebugger_general_reset(General *general);
gboolean cxdebugger_fonts_apply(FontRow *rows, General *general, xxwidgets_app *app, xxwidgets_widget *owner);
#endif
