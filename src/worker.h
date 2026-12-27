/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_WORKER_H
#define CXDEBUGGER_WORKER_H

#include "snapshot.h"
#include <xxdebug/xxdebug.h>
#include <xxwidgets/debugger/xxwidgets_debugger_project_dialog.h>
#include <xxwidgets/debugger/xxwidgets_debugger_trace_dialog.h>

typedef struct cxdebugger_worker cxdebugger_worker;

static inline int cx_riscv_snapshot(const cxdebugger_snapshot *s)
{
    return s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 || s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV64;
}

/* The initial scalar rows are in encoding order. SP and hardwired zero are read-only. */
static inline int cx_editable_gpr(const cxdebugger_snapshot *s, uint64_t index)
{
    if (cx_riscv_snapshot(s)) return index > 0 && index < 32 && index != 2;
    return index != 4 && ((s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_64 && index < 16) ||
                          (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 && index < 8));
}

/* Call after validating the row with cx_editable_gpr. */
static inline uint64_t cx_snapshot_gpr(const cxdebugger_snapshot *s, uint64_t index)
{
    return cx_riscv_snapshot(s) ? s->target.cpu.regs.riscv.x[index] : s->target.cpu.regs.x86.gpr[index];
}

static inline int cx_stack_word(const cxdebugger_snapshot *s, uint64_t address, uint64_t *value)
{
    if (!cx_riscv_snapshot(s) && s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_64 && s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_32) return 0;
    size_t width = xxwidgets_debugger_arch_word_size(s->target.cpu.arch);
    uint64_t offset = address - s->stack_address;
    if (s->stack_address != s->target.sp || address < s->stack_address || offset % width ||
        s->stack_size < width || offset > s->stack_size - width) return 0;
    *value = 0;
    for (size_t i = 0; i < width; ++i) *value |= (uint64_t)s->stack[offset + i] << (8 * i);
    return 1;
}

#ifdef CXDEBUGGER_SYMBOLS
#include "symbols.h"
#include "contexts.h"
#include <xxdebug/xxdebug.h>
/* Caller owns the copied array. */
typedef struct {
    xxwidgets_debugger_breakpoint_info info;
    xxwidgets_debugger_breakpoint_policy policy;
    xxwidgets_debugger_software_encoding encoding;
    uint64_t hits;
    int patch_lost;
    char symbol[CX_PREVIEW_SIZE];
    char condition[XXDEBUG_CONDITION_SIZE];
    char log_template[XXDEBUG_LOG_TEMPLATE_SIZE];
} cx_breakpoint_row;

cx_breakpoint_row *cxdebugger_worker_breakpoints(cxdebugger_worker *worker, size_t *count);
cx_symbol_list *cxdebugger_worker_take_symbols(cxdebugger_worker *worker);
int cxdebugger_worker_has_module(cxdebugger_worker *worker, uint64_t address);
cx_module_row *cxdebugger_worker_modules(cxdebugger_worker *worker, size_t *count);
void cxdebugger_worker_symbols(cxdebugger_worker *worker, const cx_symbol_options *options, int manual);
#endif

#ifdef __linux__
#include <signal.h>
enum { CX_SIGNAL_STOP, CX_SIGNAL_PASS, CX_SIGNAL_IGNORE };
enum {
    CX_STOP_THREAD_CREATE = 1u << 0, CX_STOP_THREAD_EXIT = 1u << 1,
    CX_STOP_LOAD = 1u << 2, CX_STOP_UNLOAD = 1u << 3,
    CX_STOP_FORK = 1u << 4, CX_STOP_EXEC = 1u << 5
};
typedef struct { unsigned events; unsigned char action[129]; } cx_stop_rules;
void cxdebugger_worker_stop_rules(cxdebugger_worker *worker, const cx_stop_rules *rules);
void cx_signal_name(unsigned number, char name[32]);
#endif

typedef enum cxdebugger_command_kind {
    CXDEBUGGER_COMMAND_LAUNCH = 0,
    CXDEBUGGER_COMMAND_ATTACH,
    CXDEBUGGER_COMMAND_RUN,
    CXDEBUGGER_COMMAND_PASS,
    CXDEBUGGER_COMMAND_STEP,
    CXDEBUGGER_COMMAND_PAUSE,
    CXDEBUGGER_COMMAND_BREAKPOINT,
    CXDEBUGGER_COMMAND_END,
    CXDEBUGGER_COMMAND_QUIT,
    CXDEBUGGER_COMMAND_TRACE,
    CXDEBUGGER_COMMAND_PIN_HEX,
    CXDEBUGGER_COMMAND_FOLLOW_HEX,
    CXDEBUGGER_COMMAND_FOLLOW_DISASM,
#ifdef CXDEBUGGER_SYMBOLS
    CXDEBUGGER_COMMAND_SELECT_THREAD,
    CXDEBUGGER_COMMAND_STEP_OUT,
    CXDEBUGGER_COMMAND_CLEAR_LOG,
    CXDEBUGGER_COMMAND_BP_NEW_CONDITION,
    CXDEBUGGER_COMMAND_BP_NEW_LOG,
    CXDEBUGGER_COMMAND_WATCH_ADD,
    CXDEBUGGER_COMMAND_BP_EDIT,
    CXDEBUGGER_COMMAND_BP_ENABLE,
    CXDEBUGGER_COMMAND_BP_DISABLE,
    CXDEBUGGER_COMMAND_BP_DELETE,
    CXDEBUGGER_COMMAND_REMOVE_EXEC_BP,
    CXDEBUGGER_COMMAND_LIST_SYMBOLS,
    CXDEBUGGER_COMMAND_LOAD_SYMBOLS,
    CXDEBUGGER_COMMAND_UNLOAD_SYMBOLS,
#endif
    CXDEBUGGER_COMMAND_RUN_CURSOR,
    CXDEBUGGER_COMMAND_STEP_OVER,
    CXDEBUGGER_COMMAND_FOLLOW_STACK,
    CXDEBUGGER_COMMAND_EDIT_GPR,
    CXDEBUGGER_COMMAND_EDIT_STACK,
    CXDEBUGGER_COMMAND_RESTART_EMULATED,
    /* Navigation within the GTK front end, never submitted to the worker. */
    CXDEBUGGER_COMMAND_SHOW_MAP,
    CXDEBUGGER_COMMAND_SHOW_MODULE
} cxdebugger_command_kind;

typedef enum {
    CX_STEP_RESET,
    CX_STEP_KEEP_VIEWS,
    CX_STEP_KEEP_ROWS
} cxdebugger_step_view;

typedef struct cxdebugger_worker_command {
    cxdebugger_command_kind kind;
    xxwidgets_debugger_project_settings project;
    xxwidgets_debugger_trace_settings trace;
    uint64_t pid, context_tid, address, module_revision, breakpoint_id;
    uint64_t prior_value, new_value;
#ifdef CXDEBUGGER_SYMBOLS
    char condition[XXDEBUG_CONDITION_SIZE];
    char log_template[XXDEBUG_LOG_TEMPLATE_SIZE];
#endif
    int address_is_pc;
    cxdebugger_step_view keep_step_views;
    int preview_strings;
    xxwidgets_debugger_breakpoint_type breakpoint_type;     /* Zero is Software. */
    xxwidgets_debugger_breakpoint_access breakpoint_access; /* Zero is Execute. */
    uint32_t breakpoint_size;                               /* Zero means one for Execute; data requires a size. */
    xxwidgets_debugger_breakpoint_policy breakpoint_policy; /* Zero is Always. */
    xxwidgets_debugger_software_encoding software_encoding; /* Zero is Default. */
    /* Optional argv override (including argv[0]); submit copies every string.
     * With argc == 0, project.arguments is parsed on the worker instead. */
    int argc;
    const char *const *argv;
} cxdebugger_worker_command;

typedef struct cxdebugger_worker_update {
    uint64_t sequence, completed_command, worker_thread_id, snapshot_revision;
    /* Process stop. Stable across thread selection, navigation and metadata refreshes. */
    uint64_t stop_revision;
    uint64_t native_pid; /* Zero for emulated or closed sessions. */
    uint64_t editable_stack_end; /* Exclusive end of private writable data mapping containing SP. */
    int has_target, attached, ending, finished, exit_code, hex_pinned;
    uint32_t backend_caps;
    uint32_t software_encodings; /* Supported encoding bits, queried on the worker. */
    xxwidgets_debugger_breakpoint_support breakpoint_support[XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT][4];
    size_t breakpoint_count; /* All execution and data breakpoints. */
    int memory_enabled, memory_pages;
    uint64_t memory_page_count;
    xxdebug_page_stats page_stats;
    xxdebug_page_issue page_issue;
    const char *memory_reason; /* Static message supplied by xxdebug. */
    int tracing;
    uint64_t trace_count, trace_limit;
    char trace_status[160], trace_reason[64];
    xxwidgets_debugger_session_state state;
    int64_t last_backend_kind; /* Includes informational events and process exit. */
    /* The event that stopped execution survives view refreshes and TID selection. */
    int64_t stop_kind;
    uint64_t stop_tid;
    uint64_t stop_breakpoint_id; /* ID reported for this stop, independent of the current list. */
    unsigned stop_signal; /* Native Linux signal for the current stop, or zero. */
    char stop_reason[192];
    char watch_detail[128];
    char diagnostic[320], output_text[512];
    char breakpoint_log[8192];
#ifdef CXDEBUGGER_SYMBOLS
    cx_contexts contexts;
    uint64_t main_mapping_id; /* Changes on launch or replacement of the main image. */
    uint64_t pc_module_base; /* Zero can be a valid ELF base. */
    int pc_module_symbols, has_modules;
    char session_log[32768];
    uint64_t log_first, log_next;
#endif
    cxdebugger_snapshot snapshot;
    size_t pending_watches;
} cxdebugger_worker_update;

/* Use create/submit/poll/destroy from one frontend thread. In particular,
 * destroy must never overlap submission or polling. One dedicated owner
 * thread handles each backend for the worker's lifetime.
 * Submission copies inputs; polling copies published state without waiting
 * for backend operations. No worker function accesses widgets.
 * On macOS only, native launch/attach performs the backend's required
 * main-thread bootstrap inside submit before handing ownership to the worker.
 * Emulator launch and all subsequent execution/control remain asynchronous. */
/* Optional GUI storage. Callbacks run on the worker, never on GTK's thread.
 * The store must outlive the worker. load returns an owned session handle. */
typedef struct {
    void *(*load)(xxdebug *debugger, const char *program, int engine, int format);
    int (*save)(xxdebug *debugger, void *handle);
    void (*close)(void *handle);
    /* Refresh native library bindings. Return nonzero while module events
     * are needed, or a negative value on failure. */
    int (*modules)(xxdebug *debugger, void *handle, const xxdebug_event *event);
    /* 0 on error, 1 on success, 2 if a dynamic watch is session-only. */
    int (*watches)(xxdebug *debugger, void *handle, int capture, size_t *pending);
} cx_breakpoint_store;

xxwidgets_status cxdebugger_worker_create_with_store(cxdebugger_worker **out, const cx_breakpoint_store *store);
xxwidgets_status cxdebugger_worker_create(cxdebugger_worker **out);
xxwidgets_status cxdebugger_worker_submit(cxdebugger_worker *, const cxdebugger_worker_command *, uint64_t *id);
xxwidgets_status cxdebugger_worker_poll(cxdebugger_worker *, cxdebugger_worker_update *, int *changed);
/* Normal shutdown: submit QUIT, keep servicing the GUI until finished, then
 * destroy. The fallback destroy path requests worker-side cleanup and joins. */
void cxdebugger_worker_destroy(cxdebugger_worker *);

#endif
