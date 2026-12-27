/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_SNAPSHOT_H
#define CXDEBUGGER_SNAPSHOT_H

#include "preview.h"
#include <xxwidgets/xxwidgets_debugger_session.h>

#define CXDEBUGGER_SNAPSHOT_INSTRUCTIONS 32u
#define CXDEBUGGER_SNAPSHOT_MEMORY 256u
#define CXDEBUGGER_SNAPSHOT_STACK_WORDS 16u
#define CXDEBUGGER_SNAPSHOT_BREAKPOINTS 4096u
/* PPC rows after R0..R31 are PC, LR and CTR. */
#define CX_PREVIEW_PPC_LR 33u
#define CX_PREVIEW_PPC_CTR 34u
#define CX_PREVIEW_REGISTERS (CX_PREVIEW_PPC_CTR + 1u)
/* Row comments can include long ELF names. Keep the smaller preview
 * budget for string reads, thread lists and the status line. */
#define CX_COMMENT_SIZE 512u

typedef struct cx_operand_reference {
    uint64_t address;
    enum { CX_OPERAND_NONE, CX_OPERAND_CODE, CX_OPERAND_MEMORY } kind;
} cx_operand_reference;

typedef struct cxdebugger_previews {
    cx_operand_reference operands[CXDEBUGGER_SNAPSHOT_INSTRUCTIONS];
    char code[CXDEBUGGER_SNAPSHOT_INSTRUCTIONS][CX_COMMENT_SIZE];
    char registers[CX_PREVIEW_REGISTERS][CX_COMMENT_SIZE];
    char register_strings[CX_PREVIEW_REGISTERS][CX_PREVIEW_SIZE]; /* Before symbol annotations. */
    char stack[CXDEBUGGER_SNAPSHOT_STACK_WORDS][CX_COMMENT_SIZE];
    char stack_strings[CXDEBUGGER_SNAPSHOT_STACK_WORDS][CX_PREVIEW_SIZE];
    char hex[CX_PREVIEW_SIZE];
    char pc_symbol[CX_PREVIEW_SIZE];
} cxdebugger_previews;

typedef struct cxdebugger_snapshot_instruction {
    uint64_t address;
    uint32_t length;
    char text[256];
    unsigned char bytes[16];
    size_t bytes_read;
    xxwidgets_status read_status;
} cxdebugger_snapshot_instruction;

/* Owns every byte; there are no pointers or backend handles. Capture on the
 * debugger owner thread, then publish/copy under the owner's synchronization.
 * A published snapshot can be read concurrently and must not be modified.
 * valid means state/target were captured, even if an individual pane had a
 * partial read. error preserves the first capture diagnostic. */
typedef struct cxdebugger_snapshot {
    int valid;
    uint64_t tid;
    xxwidgets_debugger_session_state state;
    xxwidgets_debugger_target target;
    xxwidgets_debugger_session_error error;
    cxdebugger_snapshot_instruction instructions[CXDEBUGGER_SNAPSHOT_INSTRUCTIONS];
    size_t instruction_count;
    uint64_t decode_end, disassembly_address, memory_address, stack_address;
    uint64_t code_limit, memory_limit, stack_limit;
    xxwidgets_status decode_status;
    unsigned char memory[CXDEBUGGER_SNAPSHOT_MEMORY];
    size_t memory_size;
    int stepped;
    int memory_browsed; /* Preserve an explicitly chosen Hex range across steps. */
    cxdebugger_previews previews;
    unsigned char previous_memory[CXDEBUGGER_SNAPSHOT_MEMORY];
    size_t previous_size, changed_bytes, first_change;
    xxwidgets_status memory_status;
    unsigned char stack[CXDEBUGGER_SNAPSHOT_STACK_WORDS * 8u];
    size_t stack_size, stack_requested;
    xxwidgets_status stack_status;
    xxwidgets_debugger_session_breakpoint breakpoints[CXDEBUGGER_SNAPSHOT_BREAKPOINTS];
    size_t breakpoint_count, breakpoint_total;
    xxwidgets_status breakpoint_status;
} cxdebugger_snapshot;

/* IA-64 IP encodes a slot. The decoder's increment advances logical IP,
 * while all slots in a bundle refer to the same aligned 16 bytes. */
static inline uint64_t cx_instruction_base(const cxdebugger_snapshot *s, uint64_t ip)
{
    return s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_IA64 ? ip & ~UINT64_C(15) : ip;
}

static inline size_t cx_instruction_size(const cxdebugger_snapshot *s, const cxdebugger_snapshot_instruction *ins)
{
    return s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_IA64 ? 16u : ins->length;
}

/* Disabled execution breakpoints still exist. Data watchpoints are separate. */
static inline const xxwidgets_debugger_session_breakpoint *cx_execution_bp(const cxdebugger_snapshot *s, uint64_t address)
{
    for (size_t i = 0; i < s->breakpoint_count; ++i)
        if (s->breakpoints[i].address == address) return &s->breakpoints[i];
    return NULL;
}

int cxdebugger_snapshot_decoded(const cxdebugger_snapshot *snapshot, uint64_t address);
void cxdebugger_mark_code_registers(cxdebugger_snapshot *snapshot);
typedef const char *(*cx_export_lookup)(void *context, uint64_t address);
void cxdebugger_annotate_exports(cxdebugger_snapshot *snapshot, cx_export_lookup lookup, void *context);
void cxdebugger_capture_previews(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot);

/* No widget access. Returns the first error, but a valid snapshot with partial
 * panes can still be rendered. Invalid/running sessions produce valid == 0. */
xxwidgets_status cxdebugger_snapshot_capture(const xxwidgets_debugger_session *session, uint64_t tid, cxdebugger_snapshot *snapshot);
typedef enum { CX_CAPTURE_STOP, CX_CAPTURE_BREAKPOINT, CX_CAPTURE_STEP, CX_CAPTURE_PINNED_HEX,
               CX_CAPTURE_PINNED_THREAD, CX_CAPTURE_PINNED_STEP } cxdebugger_capture_mode;
xxwidgets_status cxdebugger_snapshot_refresh(const xxwidgets_debugger_session *session, uint64_t tid, cxdebugger_snapshot *snapshot, cxdebugger_capture_mode mode);

/* Update one pane on the stopped owner thread. Failure preserves the previous snapshot. */
xxwidgets_status cxdebugger_snapshot_follow(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot, uint64_t address, xxwidgets_debugger_control_id pane);

/* Bind a borrowed, immutable, read-only session to the snapshot. No callbacks
 * access the backend. Keep snapshot alive while using session. Standard
 * refresh options are 32 instructions, 256 memory bytes and 4 stack words.
 * Unsupported reads return UNAVAILABLE; all mutating callbacks are absent. */
void cxdebugger_snapshot_session(const cxdebugger_snapshot *snapshot, xxwidgets_debugger_session *session);

#endif
