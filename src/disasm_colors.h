/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_DISASM_COLORS_H
#define CXDEBUGGER_DISASM_COLORS_H
#include <xxwidgets/xxwidgets_debugger.h>
#include "debugger_options.h"
#include "snapshot.h"

void cxdebugger_colors_load(xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view,
                            const cxdebugger_snapshot *snapshot);
void cxdebugger_options_dialog(xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view, DebuggerDefaults *launch);
#endif
