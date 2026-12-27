/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_TABLE_LAYOUT_H
#define CXDEBUGGER_TABLE_LAYOUT_H
#include <gtk/gtk.h>

/* Call after adding all columns. The group is a static, untranslated ID. */
void cx_table_layout(GtkTreeView *tree, const char *group);
#endif
