/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_MANAGED_FRAME_H
#define CXDEBUGGER_MANAGED_FRAME_H
#include <xxdebug/xxdebug.h>

typedef struct {
    uint32_t pc, sp, base;
    unsigned words, registers;
    size_t arguments, locals, values;
} cx_managed_frame;

static inline xxdebug_status cx_read_managed_frame(xxdebug *debugger, int dalvik, size_t depth, cx_managed_frame *out)
{
    if (dalvik) {
        xxdebug_dex_frame f;
        xxdebug_status status = xxdebug_get_dex_frame(debugger, depth, &f, 0, NULL, 0);
        if (status != XXDEBUG_OK) return status;
        *out = (cx_managed_frame){f.pc, f.sp, f.method_base, f.stack_words, f.register_count, 0, 0, 0};
    } else {
        xxdebug_cil_frame f;
        xxdebug_status status = xxdebug_get_cil_frame(debugger, depth, &f);
        if (status != XXDEBUG_OK) return status;
        *out = (cx_managed_frame){f.pc, f.sp, f.method_base, f.stack_words, 0, f.arguments, f.locals, f.values};
    }
    return XXDEBUG_OK;
}
#endif
