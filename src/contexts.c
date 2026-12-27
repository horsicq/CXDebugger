/* SPDX-License-Identifier: MIT */
#include "contexts.h"
#include "managed_frame.h"
#include <cdisasm/cdisasm.h>
#include <xxsymbols/xxsym_unwind.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static void thread_name(uint64_t pid, cx_thread_record *row)
{
    char path[112];
    snprintf(path, sizeof(path), "/proc/%" PRIu64 "/task/%" PRIu64 "/comm", pid, row->tid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(row->name, sizeof(row->name), f)) row->name[strcspn(row->name, "\r\n")] = 0;
    fclose(f);
}

/* Never walk across a mapping boundary, even if a corrupted RBP points
 * to another readable area. Require an executable return site. */
static uint64_t mapping_end(FILE *maps, uint64_t address, int code)
{
    char line[1024], access[5];
    uint64_t low, high;
    rewind(maps);
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s", &low, &high, access) == 3 && low <= address && address < high)
            return access[0] == 'r' && (code ? access[2] == 'x' : access[1] == 'w') ? high : 0;
    }
    return 0;
}

static int read_exact(const xxwidgets_debugger_session *session, uint64_t at, void *bytes, size_t count)
{
    size_t done = 0;
    return xxwidgets_debugger_session_read_memory(session, at, bytes, count, &done) == XXWIDGETS_OK && done == count;
}

static int after_call(const xxwidgets_debugger_session *session, uint64_t pc, cdisasm_mode mode)
{
    uint8_t bytes[15];
    /* The first instruction in a mapping can be a short CALL. A 15-byte
     * fetch may then cross an unmapped page. Read the available suffix. */
    size_t available = sizeof(bytes);
    while (available >= 2 && (pc < available || !read_exact(session, pc - available, bytes, available))) --available;
    for (size_t n = 2; n <= available; ++n) {
        const uint8_t *start = bytes + available - n;
        if (*start != 0xe8 && *start != 0xff) continue;
        cdisasm_x86_instruction ins = {0};
        if (cdisasm_x86_decode(CDISASM_CPU_X86, mode, start, n, pc - n, NULL, &ins) == n &&
            (ins.name_id == CDISASM_X86_NAME_CALL || ins.name_id == CDISASM_X86_NAME_CALL_NEAR)) return 1;
    }
    return 0;
}

/* xxsymbols callbacks only see copies. Never modify the stopped CPU or
 * expose memory outside the thread's current stack to a CFI expression. */
typedef struct {
    const xxwidgets_debugger_session *session;
    uint64_t low, high;
} StackReader;

static xxsym_status stack_read(void *user, uint64_t at, void *bytes, size_t count)
{
    const StackReader *stack = user;
    if (at < stack->low || at >= stack->high || count > stack->high - at)
        return XXSYM_E_UNAVAILABLE;
    return read_exact(stack->session, at, bytes, count) ? XXSYM_OK : XXSYM_E_UNAVAILABLE;
}

static uint64_t *reg_slot(xxwidgets_debugger_x86_state *state, xxsym_reg_desc desc)
{
    if (desc.bit_offset || desc.bit_width != 64) return NULL;
    if (desc.reg >= XXSYM_REG_X86_RAX && desc.reg <= XXSYM_REG_X86_RDI)
        return &state->gpr[desc.reg - XXSYM_REG_X86_RAX];
    if (desc.reg >= XXSYM_REG_X86_R8 && desc.reg <= XXSYM_REG_X86_R15)
        return &state->gpr[8 + desc.reg - XXSYM_REG_X86_R8];
    if (desc.reg == XXSYM_REG_X86_RIP) return &state->ip;
    if (desc.reg == XXSYM_REG_X86_RFLAGS) return &state->flags;
    return NULL;
}

static xxsym_status reg_read(void *user, xxsym_reg_desc desc, void *bytes, size_t count)
{
    uint64_t *slot = reg_slot(user, desc);
    if (!slot || count != sizeof(*slot)) return XXSYM_E_UNAVAILABLE;
    memcpy(bytes, slot, count);
    return XXSYM_OK;
}

static xxsym_status reg_write(void *user, xxsym_reg_desc desc, const void *bytes, size_t count)
{
    uint64_t *slot = reg_slot(user, desc);
    if (!slot || count != sizeof(*slot)) return XXSYM_E_UNAVAILABLE;
    memcpy(slot, bytes, count);
    return XXSYM_OK;
}

/* Return false only if no CFI covered the initial PC. A failed unwind
 * must not be followed by a guess based on a possibly unrelated RBP. */
static int unwind_cfi(cx_contexts *out, const xxwidgets_debugger_session *session, FILE *maps,
                      const xxwidgets_debugger_target *target, cx_symbols *symbols)
{
    StackReader stack = {session, target->sp, mapping_end(maps, target->sp, 0)};
    xxwidgets_debugger_x86_state regs = target->cpu.regs.x86;
    if (!symbols->options.dwarf || !stack.high) return 0;
    while (out->depth < CX_CONTEXT_LIMIT) {
        const cx_frame_record *frame = &out->frames[out->depth - 1];
        uint64_t lookup = frame->pc - (out->depth > 1);
        cx_symbol_image *image = &symbols->main;
        while (image && (lookup < image->base || lookup - image->base >= image->mapped_size))
            image = image->next;
        xxsym_unwind_info info = {0};
        xxsym_status lookup_status = image && image->module
            ? xxsym_module_get_unwind_info(image->module, lookup - image->base, &info) : XXSYM_E_NOT_FOUND;
        if (lookup_status != XXSYM_OK) {
            if (lookup_status != XXSYM_E_NOT_FOUND && lookup_status != XXSYM_E_NOT_IMPLEMENTED) {
                out->reason = "Cannot recover the next frame safely.";
                return 1;
            }
            if (out->depth == 1) return 0;
            out->reason = "No unwind information for the next frame.";
            return 1;
        }
        out->cfi = 1;
        xxwidgets_debugger_x86_state caller = regs;
        xxsym_unwind_context ctx = {
            .struct_size = sizeof(ctx), .pc = frame->pc, .load_base = image->base,
            .pc_is_return_address = out->depth > 1,
            .input = {.machine = XXSYM_MACHINE_X64, .read = reg_read, .user = &regs},
            .output = {.machine = XXSYM_MACHINE_X64, .write = reg_write, .user = &caller},
            .read_memory = stack_read, .memory_user = &stack,
            .max_operations = 4096, .max_stack = 64, .max_memory_reads = 64
        };
        xxsym_unwind_result result = {0};
        xxsym_status status = xxsym_unwind_step(image->module, &ctx, &result);
        if (status != XXSYM_OK || result.signal_frame) {
            out->reason = status == XXSYM_E_END ? "End of call stack." : "Cannot recover the next frame safely.";
            return 1;
        }
        if (result.caller_sp <= frame->sp || result.caller_sp > stack.high ||
            !mapping_end(maps, result.caller_pc, 1) || !after_call(session, result.caller_pc, CDISASM_X86_MODE_64)) {
            out->reason = "Unverified return address.";
            return 1;
        }
        cx_frame_record *next = &out->frames[out->depth++];
        next->sp = result.caller_sp;
        next->pc = result.caller_pc;
        regs = caller;
        regs.gpr[4] = next->sp;
        regs.ip = next->pc;
        cx_symbols_location(symbols, next->pc, 1, next->location, &next->detail, &out->paths);
    }
    out->reason = "Frame limit reached.";
    return 1;
}

static void unwind(cx_contexts *out, const xxwidgets_debugger_session *session, FILE *maps,
                   const xxwidgets_debugger_target *target, cx_symbols *symbols)
{
    int compat = target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_32;
    size_t word = compat ? 4 : 8;
    cdisasm_mode mode = compat ? CDISASM_X86_MODE_32 : CDISASM_X86_MODE_64;
    uint64_t fp = target->cpu.regs.x86.gpr[5], sp = target->sp;
    if (compat) fp = (uint32_t)fp;
    uint64_t end = mapping_end(maps, sp, 0);
    uint8_t opcode[3];
    /* The caller's frame pointer is still live at function entry and after LEAVE. */
    if (!read_exact(session, target->pc, opcode, sizeof(opcode)) || opcode[0] == 0x55 || opcode[0] == 0xc3 ||
        (compat && (!memcmp(opcode, "\x89\xe5", 2) || !memcmp(opcode, "\x8b\xec", 2))) ||
        opcode[0] == 0xc2 || !memcmp(opcode, "\x48\x89\xe5", 3) || !memcmp(opcode, "\x48\x8b\xec", 3) ||
        !memcmp(opcode, "\xf3\x0f\x1e", 3)) {
        out->reason = "No established frame at this instruction.";
        return;
    }
    while (fp && out->depth < CX_CONTEXT_LIMIT) {
        uint8_t pair[16];
        if (fp % word || fp < sp || fp >= end || end - fp < 2 * word ||
            (compat && fp > UINT32_MAX - 2 * word) || !read_exact(session, fp, pair, 2 * word)) {
            out->reason = "Frame pointer outside the readable stack.";
            return;
        }
        /* A leaf without its own frame can inherit a valid caller frame pointer.
         * Reject ambiguity instead of skipping that caller on Step Out. */
        uint64_t top = 0, parent = 0, pc = 0;
        memcpy(&parent, pair, word);
        memcpy(&pc, pair + word, word);
        if (fp - sp >= word && read_exact(session, sp, &top, word) &&
            top && mapping_end(maps, top, 1) && after_call(session, top, mode)) {
            out->reason = "Ambiguous frame pointer.";
            return;
        }
        if (!mapping_end(maps, pc, 1) || !after_call(session, pc, mode)) {
            out->reason = "Unverified return address.";
            return;
        }
        cx_frame_record *frame = &out->frames[out->depth++];
        frame->pc = pc;
        frame->sp = sp = fp + 2 * word;
        cx_symbols_location(symbols, frame->pc, 1, frame->location, &frame->detail, &out->paths);
        fp = parent;
    }
    out->reason = fp ? "Frame limit reached." : "End of frame pointer chain.";
}

static void managed_frames(cx_contexts *out, xxdebug *debugger, int dalvik)
{
    size_t total = 1;
    out->managed = 1;
    for (size_t i = 0; i < total && i < CX_CONTEXT_LIMIT; ++i) {
        cx_managed_frame f;
        if (cx_read_managed_frame(debugger, dalvik, i, &f) != XXDEBUG_OK) break;
        if (!i) total = f.words;
        cx_frame_record *frame = &out->frames[i];
        frame->pc = f.pc;
        frame->sp = f.sp;
        const char *name = xxdebug_symbol_qualified_name(debugger, f.base);
        cxdebugger_symbol_label(frame->detail.function, sizeof(frame->detail.function), name);
        snprintf(frame->detail.offset, sizeof(frame->detail.offset), "+0x%" PRIX32, f.pc - f.base);
        char method[CX_PREVIEW_SIZE - 16];
        cxdebugger_symbol_label(method, sizeof(method), name && *name ? name : dalvik ? "Dalvik" : "CIL");
        snprintf(frame->location, sizeof(frame->location), "%s+0x%" PRIX32, method, f.pc - f.base);
        out->depth = i + 1;
    }
    if (out->depth < total) out->reason = "Only part of the managed stack is available.";
}

void cx_capture_contexts(cx_contexts *out, xxdebug *debugger, const xxwidgets_debugger_session *session,
                         const cxdebugger_snapshot *s, cx_symbols *symbols, int emulate, uint64_t stop_tid, int thread_exiting)
{
    memset(out, 0, sizeof(*out));
    if (!s->valid) return;
    out->event_tid = stop_tid ? stop_tid : xxdebug_current_thread(debugger);
    uint64_t tids[CX_CONTEXT_LIMIT], pid = xxdebug_pid(debugger);
    out->native_pid = emulate ? 0 : pid;
    size_t n = 0;
    if (xxdebug_list_threads(debugger, tids, CX_CONTEXT_LIMIT, &n) == XXDEBUG_OK) {
        out->total_threads = n;
        out->thread_count = n > CX_CONTEXT_LIMIT ? CX_CONTEXT_LIMIT : n;
        for (size_t i = 0; i < out->thread_count; ++i) {
            cx_thread_record *row = &out->threads[i];
            row->tid = tids[i];
            if (!emulate) thread_name(pid, row);
            /* At PTRACE_EVENT_EXIT the thread can still be enumerated,
             * but it cannot be selected as a new execution context. */
            if (thread_exiting && row->tid == out->event_tid) continue;
            xxwidgets_debugger_target target;
            if (row->tid == s->tid) target = s->target;
            else if (xxwidgets_debugger_session_get_target(session, row->tid, &target) != XXWIDGETS_OK) continue;
            row->pc = target.pc;
            row->sp = target.sp;
            row->readable = 1;
            if (!emulate) cx_symbols_location(symbols, row->pc, 0, row->location, &row->detail, &out->paths);
        }
    }
    out->depth = 1;
    out->frames[0].pc = s->target.pc;
    out->frames[0].sp = s->target.sp;
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    if (emulate && (arch == XXWIDGETS_DEBUGGER_ARCH_DALVIK || arch == XXWIDGETS_DEBUGGER_ARCH_CIL32 || arch == XXWIDGETS_DEBUGGER_ARCH_CIL64)) {
        managed_frames(out, debugger, arch == XXWIDGETS_DEBUGGER_ARCH_DALVIK);
        return;
    }
    if (!emulate) cx_symbols_location(symbols, s->target.pc, 0, out->frames[0].location, &out->frames[0].detail, &out->paths);
    if (emulate || (s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_64 && s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_32)) {
        out->reason = "Frame walking requires native Linux x86 or x86-64.";
        return;
    }
    char path[80];
    snprintf(path, sizeof(path), "/proc/%" PRIu64 "/maps", pid);
    FILE *maps = fopen(path, "r");
    if (!maps) {
        out->reason = "Cannot read the process memory map.";
        return;
    }
    if (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 || !unwind_cfi(out, session, maps, &s->target, symbols))
        unwind(out, session, maps, &s->target, symbols);
    fclose(maps);
}
