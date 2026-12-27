/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_SYMBOL_OPTIONS_H
#define CXDEBUGGER_SYMBOL_OPTIONS_H
#include "symbols.h"
#include <gtk/gtk.h>

typedef struct SymbolPage SymbolPage;
void cx_symbol_options_load(GKeyFile *file, cx_symbol_options *o);
void cx_symbol_options_save(GKeyFile *file, cx_symbol_options *o);
SymbolPage *cx_symbols_page(xxwidgets_app *app, GtkStack *stack, cx_symbol_options *o, gboolean stopped, GtkWidget *status);
void cx_symbols_page_reset(SymbolPage *p);
gboolean cx_symbols_page_read(SymbolPage *p, cx_symbol_options *o);
gboolean cx_symbols_page_take_reload(SymbolPage *p);
#endif
