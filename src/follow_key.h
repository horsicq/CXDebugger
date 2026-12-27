/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_FOLLOW_KEY_H
#define CXDEBUGGER_FOLLOW_KEY_H
#include "dialog_key.h"
#include "worker.h"

/* Plain Enter keeps the default action of each table. */
static inline int cx_follow_key(const GdkEventKey *key)
{
    if (!cx_enter_key(key)) return 0;
    switch (key->state & gtk_accelerator_get_default_mod_mask()) {
        case GDK_SHIFT_MASK: return CXDEBUGGER_COMMAND_FOLLOW_HEX;
        case GDK_CONTROL_MASK: return CXDEBUGGER_COMMAND_FOLLOW_DISASM;
        case GDK_CONTROL_MASK | GDK_SHIFT_MASK: return CXDEBUGGER_COMMAND_FOLLOW_STACK;
        default: return 0;
    }
}

static inline gboolean cx_is_follow(int command)
{
    return command == CXDEBUGGER_COMMAND_FOLLOW_HEX || command == CXDEBUGGER_COMMAND_FOLLOW_DISASM ||
           command == CXDEBUGGER_COMMAND_FOLLOW_STACK;
}

static inline void cx_follow_hint(GtkWidget *item, int command)
{
    if (command == CXDEBUGGER_COMMAND_FOLLOW_HEX) cx_shortcut_hint(item, GDK_KEY_Return, GDK_SHIFT_MASK);
    else if (command == CXDEBUGGER_COMMAND_FOLLOW_DISASM) cx_shortcut_hint(item, GDK_KEY_Return, GDK_CONTROL_MASK);
    else if (command == CXDEBUGGER_COMMAND_FOLLOW_STACK) cx_shortcut_hint(item, GDK_KEY_Return, GDK_CONTROL_MASK | GDK_SHIFT_MASK);
}
#endif
