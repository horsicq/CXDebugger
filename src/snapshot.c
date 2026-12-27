/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "snapshot.h"
#include <xxwidgets/xxwidgets_debugger_xxdebug.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void record_error(cxdebugger_snapshot *snapshot, const xxwidgets_debugger_session *session, xxwidgets_status status, size_t received, size_t requested)
{
    const char *message = NULL;
    if (status == XXWIDGETS_OK && received == requested) return;
    if (snapshot->error.status != XXWIDGETS_OK) return;
    if (status == XXWIDGETS_OK) {
        status = XXWIDGETS_UNAVAILABLE;
        session = NULL; /* A short successful read has no provider diagnostic. */
    }
    snapshot->error.status = status;
    if (session && session->ops) {
        if (session->ops->error_code) snapshot->error.backend_code = session->ops->error_code(session->context);
        if (session->ops->error_message) message = session->ops->error_message(session->context);
    }
    if (!message || !*message) message = xxwidgets_status_string(status);
    snprintf(snapshot->error.message, sizeof(snapshot->error.message), "%s", message);
}

static void capture_breakpoints(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot)
{
    size_t count = 0, capacity;
    xxwidgets_status status;
    if (!session->ops->list_breakpoints) return;
    status = xxwidgets_debugger_session_list_breakpoints(session, NULL, 0, &count);
    if (status == XXWIDGETS_OK || status == XXWIDGETS_BUFFER_TOO_SMALL) {
        capacity = count < CXDEBUGGER_SNAPSHOT_BREAKPOINTS ? count : CXDEBUGGER_SNAPSHOT_BREAKPOINTS;
        if (capacity) status = xxwidgets_debugger_session_list_breakpoints(session, snapshot->breakpoints, capacity, &count);
        snapshot->breakpoint_total = count;
        if (status == XXWIDGETS_OK || status == XXWIDGETS_BUFFER_TOO_SMALL) {
            snapshot->breakpoint_count = count < capacity ? count : capacity;
            if (count > capacity) status = XXWIDGETS_BUFFER_TOO_SMALL;
        }
    }
    snapshot->breakpoint_status = status;
    record_error(snapshot, session, status, 0, 0);
}

int cxdebugger_snapshot_decoded(const cxdebugger_snapshot *snapshot, uint64_t address)
{
    if (!snapshot->valid) return 0;
    for (size_t i = 0; i < snapshot->instruction_count; ++i) {
        const cxdebugger_snapshot_instruction *ins = &snapshot->instructions[i];
        if (ins->address != address) continue;
        /* xxdebug consumes a byte for an undecodable row to keep listing
         * subsequent instructions. That byte is not a cursor destination. */
        return ins->length && ins->bytes_read == cx_instruction_size(snapshot, ins) && ins->text[0] && strcmp(ins->text, "(bad)") != 0;
    }
    return 0;
}

static int arm_return_view(const cxdebugger_snapshot *snapshot, uint64_t address)
{
    const xxwidgets_debugger_cpu_snapshot *cpu = &snapshot->target.cpu;
    if (cpu->arch != XXWIDGETS_DEBUGGER_ARCH_ARM32 || address == snapshot->target.pc) return 0;
    /* BLX can leave the caller and callee in opposite instruction sets.
     * The saved link tags the return site. The live PC always uses CPSR. */
    uint32_t lr = cpu->regs.arm32.r[14];
    return lr && address == (lr & ~UINT32_C(1)) && !!(cpu->regs.arm32.cpsr & 0x20u) != (int)(lr & 1u);
}

static void capture_code(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot, uint64_t address)
{
    xxwidgets_status status;
    const xxwidgets_debugger_cpu_snapshot *cpu = &snapshot->target.cpu;
    int caller = arm_return_view(snapshot, address);
    int thumb = caller && (cpu->regs.arm32.r[14] & 1u);
    snapshot->disassembly_address = address;
    snapshot->code_limit = xxwidgets_debugger_session_range_end(session, address, 1);
    snapshot->instruction_count = 0;
    snapshot->decode_status = XXWIDGETS_UNAVAILABLE;
    for (size_t i = 0; i < CXDEBUGGER_SNAPSHOT_INSTRUCTIONS; ++i) {
        if (snapshot->code_limit && address >= snapshot->code_limit) break;
        cxdebugger_snapshot_instruction *instruction = &snapshot->instructions[i];
        instruction->address = address;
        snapshot->decode_end = address;
        if (address == snapshot->target.pc) caller = 0;
        if (caller)
            status = xxwidgets_debugger_xxdebug_disassemble_arm32(session, address, thumb, instruction->text, sizeof(instruction->text), &instruction->length);
        if (!caller || status == XXWIDGETS_UNAVAILABLE)
            status = xxwidgets_debugger_session_disassemble(session, snapshot->tid, address, instruction->text, sizeof(instruction->text), &instruction->length);
        if (status != XXWIDGETS_OK) {
            snapshot->decode_status = status;
            record_error(snapshot, session, status, 0, 0);
            break;
        }
        uint64_t base = cx_instruction_base(snapshot, address);
        size_t bytes = cx_instruction_size(snapshot, instruction);
        if (i && cpu->arch == XXWIDGETS_DEBUGGER_ARCH_IA64 && base == cx_instruction_base(snapshot, snapshot->instructions[i - 1].address)) {
            const cxdebugger_snapshot_instruction *prior = &snapshot->instructions[i - 1];
            instruction->read_status = prior->read_status;
            instruction->bytes_read = prior->bytes_read;
            memcpy(instruction->bytes, prior->bytes, prior->bytes_read);
        } else {
            instruction->read_status = xxwidgets_debugger_session_read_memory(session, base, instruction->bytes, bytes, &instruction->bytes_read);
            if (instruction->bytes_read > bytes) instruction->bytes_read = bytes;
            record_error(snapshot, session, instruction->read_status, instruction->bytes_read, bytes);
        }
        ++snapshot->instruction_count;
        if (instruction->length > UINT64_MAX - address) break;
        address += instruction->length;
        snapshot->decode_end = address;
    }
}

static void capture_memory(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot, uint64_t address)
{
    snapshot->memory_address = address;
    snapshot->memory_size = 0;
    size_t requested = sizeof(snapshot->memory);
    snapshot->memory_limit = xxwidgets_debugger_session_range_end(session, address, 0);
    if (snapshot->memory_limit && snapshot->memory_limit - address < requested) requested = (size_t)(snapshot->memory_limit - address);
    snapshot->memory_status = xxwidgets_debugger_session_read_memory(session, address, snapshot->memory, requested, &snapshot->memory_size);
    if (snapshot->memory_size > requested) snapshot->memory_size = requested;
    record_error(snapshot, session, snapshot->memory_status, snapshot->memory_size, requested);
}

static void compare_memory(cxdebugger_snapshot *snapshot, const unsigned char *previous, size_t previous_size)
{
    snapshot->changed_bytes = snapshot->first_change = 0;
    snapshot->previous_size = previous_size < snapshot->memory_size ? previous_size : snapshot->memory_size;
    if (snapshot->previous_size) memcpy(snapshot->previous_memory, previous, snapshot->previous_size);
    for (size_t i = 0; i < snapshot->previous_size; ++i) {
        if (previous[i] != snapshot->memory[i]) {
            if (!snapshot->changed_bytes) snapshot->first_change = i;
            ++snapshot->changed_bytes;
        }
    }
}

static void capture_stack(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot, uint64_t address)
{
    snapshot->stack_address = address;
    snapshot->stack_size = 0;
    size_t words = xxwidgets_debugger_stack_window(&snapshot->target.cpu, address, CXDEBUGGER_SNAPSHOT_STACK_WORDS);
    size_t width = xxwidgets_debugger_arch_word_size(snapshot->target.cpu.arch);
    snapshot->stack_limit = xxwidgets_debugger_session_range_end(session, address, 0);
    if (snapshot->stack_limit && width && (snapshot->stack_limit - address) / width < words)
        words = (size_t)((snapshot->stack_limit - address) / width);
    snapshot->stack_requested = words * width;
    if (!words) {
        snapshot->stack_status = XXWIDGETS_OK;
        snapshot->stack_size = 0;
        return;
    }
    snapshot->stack_status = xxwidgets_debugger_session_read_memory(session, address, snapshot->stack, snapshot->stack_requested, &snapshot->stack_size);
    if (snapshot->stack_size > snapshot->stack_requested) snapshot->stack_size = snapshot->stack_requested;
    record_error(snapshot, session, snapshot->stack_status, snapshot->stack_size, snapshot->stack_requested);
}

xxwidgets_status cxdebugger_snapshot_follow(const xxwidgets_debugger_session *session, cxdebugger_snapshot *snapshot, uint64_t address, xxwidgets_debugger_control_id pane)
{
    if (!session || !snapshot || !snapshot->valid) return XXWIDGETS_INVALID_ARGUMENT;
    xxwidgets_debugger_session_state state;
    xxwidgets_status status = xxwidgets_debugger_session_get_state(session, &state);
    if (status != XXWIDGETS_OK) return status;
    if (state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return XXWIDGETS_BUSY;
    cxdebugger_snapshot *next = malloc(sizeof(*next));
    if (!next) return XXWIDGETS_OUT_OF_MEMORY;
    *next = *snapshot;
    next->stepped = 0;
    memset(&next->error, 0, sizeof(next->error));
    size_t available;
    switch (pane) {
        case XXWIDGETS_DEBUGGER_CONTROL_DISASM:
            capture_code(session, next, address);
            available = next->instruction_count;
            break;
        case XXWIDGETS_DEBUGGER_CONTROL_HEX:
            capture_memory(session, next, address);
            next->memory_browsed = address != cx_instruction_base(next, next->target.pc);
            compare_memory(next, snapshot->previous_memory, address == snapshot->memory_address ? snapshot->previous_size : 0);
            available = next->memory_size;
            break;
        case XXWIDGETS_DEBUGGER_CONTROL_STACK:
            capture_stack(session, next, address);
            available = next->stack_size;
            break;
        default:
            free(next);
            return XXWIDGETS_INVALID_ARGUMENT;
    }
    if (available) *snapshot = *next;
    else status = next->error.status == XXWIDGETS_OK ? XXWIDGETS_UNAVAILABLE : next->error.status;
    free(next);
    return status;
}

xxwidgets_status cxdebugger_snapshot_capture(const xxwidgets_debugger_session *session, uint64_t tid, cxdebugger_snapshot *snapshot)
{
    return cxdebugger_snapshot_refresh(session, tid, snapshot, CX_CAPTURE_STOP);
}

xxwidgets_status cxdebugger_snapshot_refresh(const xxwidgets_debugger_session *session, uint64_t tid, cxdebugger_snapshot *snapshot, cxdebugger_capture_mode mode)
{
    xxwidgets_status status;
    if (!snapshot) return XXWIDGETS_INVALID_ARGUMENT;
    int stepping = mode == CX_CAPTURE_STEP || mode == CX_CAPTURE_PINNED_STEP;
    int keep_addresses = (mode == CX_CAPTURE_BREAKPOINT || stepping) &&
                         snapshot->valid && snapshot->tid == tid;
    int pinned = (mode == CX_CAPTURE_PINNED_HEX || mode == CX_CAPTURE_PINNED_THREAD || mode == CX_CAPTURE_PINNED_STEP) && snapshot->valid;
    int step = keep_addresses && stepping;
    int browsed = (keep_addresses || pinned) && snapshot->memory_browsed;
    int was_thumb = step && snapshot->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 && (snapshot->target.cpu.regs.arm32.cpsr & 0x20u);
    /* A caller view need not have the same instruction boundaries as the
     * executing function. Recenter it on the next step. */
    uint64_t end = step && !arm_return_view(snapshot, snapshot->disassembly_address) ? snapshot->decode_end : 0;
    unsigned char previous[CXDEBUGGER_SNAPSHOT_MEMORY];
    /* Inspecting another thread at this stop changes PC and SP, but the
     * pinned process memory still uses the previous stop as its baseline. */
    int same_stop = (keep_addresses && mode == CX_CAPTURE_BREAKPOINT) || (pinned && mode == CX_CAPTURE_PINNED_THREAD);
    size_t previous_size = same_stop ? snapshot->previous_size : (step || pinned ? snapshot->memory_size : 0);
    if (previous_size) memcpy(previous, same_stop ? snapshot->previous_memory : snapshot->memory, previous_size);
    uint64_t code = keep_addresses ? snapshot->disassembly_address : 0;
    uint64_t memory = keep_addresses || pinned ? snapshot->memory_address : 0;
    uint64_t stack = keep_addresses ? snapshot->stack_address : 0;
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->tid = tid;
    status = xxwidgets_debugger_session_get_state(session, &snapshot->state);
    if (status != XXWIDGETS_OK) {
        record_error(snapshot, session, status, 0, 0);
        return status;
    }
    if (snapshot->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED && snapshot->state != XXWIDGETS_DEBUGGER_SESSION_HALTED) {
        record_error(snapshot, NULL, XXWIDGETS_BUSY, 0, 0);
        return XXWIDGETS_BUSY;
    }
    status = xxwidgets_debugger_session_get_target(session, tid, &snapshot->target);
    if (status != XXWIDGETS_OK) {
        record_error(snapshot, session, status, 0, 0);
        return status;
    }
    snapshot->valid = 1;
    capture_breakpoints(session, snapshot);
    snapshot->stepped = step;
    uint64_t pc = snapshot->target.pc;
    if (!keep_addresses || (step && (pc < code || pc >= end))) code = pc;
    if (step && snapshot->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 &&
        was_thumb != !!(snapshot->target.cpu.regs.arm32.cpsr & 0x20u)) code = pc;
    xxwidgets_debugger_session_error before_decode = snapshot->error;
    capture_code(session, snapshot, code);
    if (step && code != pc) {
        /* A jump into an instruction or changed code can invalidate old boundaries. */
        size_t i = 0;
        while (i < snapshot->instruction_count && snapshot->instructions[i].address != pc) ++i;
        if (i == snapshot->instruction_count) {
            snapshot->error = before_decode;
            capture_code(session, snapshot, pc);
        }
    }
    /* Keep an inspected data range stable. For automatic code tracking,
     * a branch or a split instruction may leave the captured Hex window. */
    snapshot->memory_browsed = browsed;
    uint64_t base = cx_instruction_base(snapshot, pc);
    if (!keep_addresses && !pinned) memory = base;
    if (step && !pinned && !browsed) {
        size_t bytes = 1;
        for (size_t i = 0; i < snapshot->instruction_count; ++i) {
            if (snapshot->instructions[i].address != pc) continue;
            bytes = cx_instruction_size(snapshot, &snapshot->instructions[i]);
            break;
        }
        if (base < memory || base - memory >= previous_size || bytes > previous_size - (size_t)(base - memory)) {
            memory = base;
            previous_size = 0;
        }
    }
    capture_memory(session, snapshot, memory);
    compare_memory(snapshot, previous, previous_size);
    capture_stack(session, snapshot, keep_addresses && !step ? stack : snapshot->target.sp);
    return snapshot->error.status;
}

static xxwidgets_status cached_state(void *context, xxwidgets_debugger_session_state *state)
{
    const cxdebugger_snapshot *snapshot = context;
    if (!snapshot || !state) return XXWIDGETS_INVALID_ARGUMENT;
    if (!snapshot->valid) return snapshot->error.status ? snapshot->error.status : XXWIDGETS_UNAVAILABLE;
    *state = snapshot->state;
    return XXWIDGETS_OK;
}

static xxwidgets_status cached_target(void *context, uint64_t tid, xxwidgets_debugger_target *target)
{
    const cxdebugger_snapshot *snapshot = context;
    if (!snapshot || !snapshot->valid || !target) return XXWIDGETS_INVALID_ARGUMENT;
    if (tid && snapshot->tid && tid != snapshot->tid) return XXWIDGETS_UNAVAILABLE;
    *target = snapshot->target;
    return XXWIDGETS_OK;
}

static int in_span(uint64_t address, size_t size, uint64_t base, size_t capacity)
{
    return address >= base && address - base <= capacity && size <= capacity - (size_t)(address - base);
}

static xxwidgets_status copy_span(uint64_t address, void *buffer, size_t size, size_t *done, uint64_t base, const unsigned char *bytes, size_t available,
                                  size_t requested, xxwidgets_status status)
{
    size_t offset = (size_t)(address - base);
    *done = offset < available ? available - offset : 0;
    if (*done > size) *done = size;
    if (*done) memcpy(buffer, bytes + offset, *done);
    if (offset == 0 && size == requested) return status;
    return *done == size ? XXWIDGETS_OK : status;
}

static xxwidgets_status cached_read(void *context, uint64_t address, void *buffer, size_t size, size_t *done)
{
    const cxdebugger_snapshot *snapshot = context;
    if (done) *done = 0;
    if (!snapshot || !snapshot->valid || !done || (!buffer && size)) return XXWIDGETS_INVALID_ARGUMENT;
    if (!size) return XXWIDGETS_OK;
    if (address == snapshot->memory_address && size == sizeof(snapshot->memory))
        return copy_span(address, buffer, size, done, address, snapshot->memory, snapshot->memory_size, sizeof(snapshot->memory), snapshot->memory_status);
    if (address == snapshot->stack_address && size == snapshot->stack_requested)
        return copy_span(address, buffer, size, done, address, snapshot->stack, snapshot->stack_size, snapshot->stack_requested, snapshot->stack_status);
    for (size_t i = 0; i < snapshot->instruction_count; ++i) {
        const cxdebugger_snapshot_instruction *instruction = &snapshot->instructions[i];
        uint64_t base = cx_instruction_base(snapshot, instruction->address);
        size_t bytes = cx_instruction_size(snapshot, instruction);
        if (in_span(address, size, base, bytes))
            return copy_span(address, buffer, size, done, base, instruction->bytes, instruction->bytes_read, bytes,
                             instruction->read_status);
    }
    if (in_span(address, size, snapshot->memory_address, sizeof(snapshot->memory)))
        return copy_span(address, buffer, size, done, snapshot->memory_address, snapshot->memory, snapshot->memory_size, sizeof(snapshot->memory), snapshot->memory_status);
    if (in_span(address, size, snapshot->stack_address, snapshot->stack_requested))
        return copy_span(address, buffer, size, done, snapshot->stack_address, snapshot->stack, snapshot->stack_size, snapshot->stack_requested, snapshot->stack_status);
    return XXWIDGETS_UNAVAILABLE;
}

static xxwidgets_status cached_disassemble(void *context, uint64_t tid, uint64_t address, char *text, size_t capacity, uint32_t *length)
{
    const cxdebugger_snapshot *snapshot = context;
    if (!snapshot || !snapshot->valid || !text || !capacity || !length) return XXWIDGETS_INVALID_ARGUMENT;
    if (tid && snapshot->tid && tid != snapshot->tid) return XXWIDGETS_UNAVAILABLE;
    for (size_t i = 0; i < snapshot->instruction_count; ++i) {
        const cxdebugger_snapshot_instruction *instruction = &snapshot->instructions[i];
        if (instruction->address == address) {
            size_t needed = strlen(instruction->text) + 1;
            if (needed > capacity) return XXWIDGETS_BUFFER_TOO_SMALL;
            memcpy(text, instruction->text, needed);
            *length = instruction->length;
            return XXWIDGETS_OK;
        }
    }
    return address == snapshot->decode_end ? snapshot->decode_status : XXWIDGETS_UNAVAILABLE;
}

static xxwidgets_status cached_breakpoints(void *context, xxwidgets_debugger_session_breakpoint *breakpoints, size_t capacity, size_t *count)
{
    const cxdebugger_snapshot *snapshot = context;
    size_t copied;
    if (!snapshot || !snapshot->valid || !count || (!breakpoints && capacity)) return XXWIDGETS_INVALID_ARGUMENT;
    *count = snapshot->breakpoint_total;
    if (snapshot->breakpoint_status != XXWIDGETS_OK && snapshot->breakpoint_status != XXWIDGETS_BUFFER_TOO_SMALL) return snapshot->breakpoint_status;
    if (!capacity) return XXWIDGETS_OK;
    copied = capacity < snapshot->breakpoint_count ? capacity : snapshot->breakpoint_count;
    if (copied) memcpy(breakpoints, snapshot->breakpoints, copied * sizeof(*breakpoints));
    return snapshot->breakpoint_total > copied ? XXWIDGETS_BUFFER_TOO_SMALL : snapshot->breakpoint_status;
}

static int64_t cached_error_code(void *context)
{
    const cxdebugger_snapshot *snapshot = context;
    return snapshot ? snapshot->error.backend_code : 0;
}

static const char *cached_error_message(void *context)
{
    const cxdebugger_snapshot *snapshot = context;
    return snapshot ? snapshot->error.message : "";
}

static uint64_t cached_range_end(void *context, uint64_t address, int code)
{
    const cxdebugger_snapshot *snapshot = context;
    if (!snapshot || !snapshot->valid) return 0;
    if (code) return address >= snapshot->disassembly_address ? snapshot->code_limit : 0;
    if (address == snapshot->stack_address && snapshot->stack_limit) return snapshot->stack_limit;
    return address >= snapshot->memory_address ? snapshot->memory_limit : 0;
}

static const xxwidgets_debugger_session_ops cached_ops = {XXWIDGETS_DEBUGGER_SESSION_ABI,
                                                          cached_state,
                                                          cached_target,
                                                          cached_read,
                                                          NULL,
                                                          cached_disassemble,
                                                          cached_breakpoints,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          cached_error_code,
                                                          cached_error_message,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          NULL,
                                                          cached_range_end};

void cxdebugger_snapshot_session(const cxdebugger_snapshot *snapshot, xxwidgets_debugger_session *session)
{
    if (!session) return;
    session->ops = &cached_ops;
    session->context = (void *)snapshot;
}
