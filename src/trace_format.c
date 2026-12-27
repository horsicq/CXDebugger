/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "trace_format.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define TRACE_FORMAT_CAPACITY 1024u

static unsigned char ascii_upper(unsigned char value)
{
    return value >= 'a' && value <= 'z' ? (unsigned char)(value - 'a' + 'A') : value;
}

static int token_equals(const char *token, const char *name)
{
    while (*token && *name) {
        if (ascii_upper((unsigned char)*token++) != ascii_upper((unsigned char)*name++)) return 0;
    }
    return *token == *name;
}

static void hex_fixed(uint64_t value, unsigned digits, char *output)
{
    static const char hex[] = "0123456789ABCDEF";
    output[digits] = 0;
    while (digits) {
        output[--digits] = hex[value & 15u];
        value >>= 4;
    }
}

static void hex_address(uint64_t value, unsigned minimum, char *output)
{
    uint64_t remainder = value;
    unsigned digits = 1;
    while ((remainder >>= 4) != 0) ++digits;
    hex_fixed(value, digits < minimum ? minimum : digits, output);
}

/* Return 1 for an available alias, -1 for a recognized but unavailable
 * alias, or 0 to let the architecture's register formatter resolve it. */
static int x86_alias(const char *token, const xxwidgets_debugger_target *target, char *value)
{
    static const char *const names[16][3] = {{"AX", "EAX", "RAX"},    {"CX", "ECX", "RCX"},    {"DX", "EDX", "RDX"},    {"BX", "EBX", "RBX"},
                                             {"SP", "ESP", "RSP"},    {"BP", "EBP", "RBP"},    {"SI", "ESI", "RSI"},    {"DI", "EDI", "RDI"},
                                             {"R8W", "R8D", "R8"},    {"R9W", "R9D", "R9"},    {"R10W", "R10D", "R10"}, {"R11W", "R11D", "R11"},
                                             {"R12W", "R12D", "R12"}, {"R13W", "R13D", "R13"}, {"R14W", "R14D", "R14"}, {"R15W", "R15D", "R15"}};
    static const char *const ip_names[] = {"IP", "EIP", "RIP"};
    static const char *const flag_names[] = {"FLAGS", "EFLAGS", "RFLAGS"};
    const xxwidgets_debugger_cpu_snapshot *cpu = &target->cpu;
    size_t word;
    unsigned i, width;
    if (cpu->arch != XXWIDGETS_DEBUGGER_ARCH_X86_16 && cpu->arch != XXWIDGETS_DEBUGGER_ARCH_X86_32 && cpu->arch != XXWIDGETS_DEBUGGER_ARCH_X86_64) return 0;
    word = xxwidgets_debugger_arch_word_size(cpu->arch);
    for (width = 0; width < 3; ++width) {
        unsigned bytes = 2u << width;
        for (i = 0; i < 16; ++i) {
            if (!token_equals(token, names[i][width])) continue;
            if (bytes > word || (i >= 8 && word != 8)) return -1;
            hex_fixed(cpu->regs.x86.gpr[i], bytes * 2, value);
            return 1;
        }
        if (token_equals(token, ip_names[width]) || token_equals(token, flag_names[width])) {
            if (bytes > word) return -1;
            hex_fixed(token_equals(token, ip_names[width]) ? cpu->regs.x86.ip : cpu->regs.x86.flags, bytes * 2, value);
            return 1;
        }
    }
    return 0;
}

static xxwidgets_status fail(char *output, size_t capacity, char *error, size_t error_capacity, xxwidgets_status status, const char *message)
{
    if (output && capacity) output[0] = 0;
    if (error && error_capacity) snprintf(error, error_capacity, "%s", message);
    return status;
}

/* Typed CIL slots belong to a particular method and evaluation depth.
 * Options can preview their width before there is a frame to inspect. */
static unsigned cil_example_digits(const char *token, unsigned native_digits)
{
    if (token_equals(token, "OMITTED")) return 8;
    unsigned char group = ascii_upper((unsigned char)*token);
    if (group != 'A' && group != 'L' && group != 'S') return 0;
    const char *p = token + 1;
    if (*p < '0' || *p > '9' || (*p == '0' && p[1] != '.')) return 0;
    unsigned slot = 0;
    while (*p >= '0' && *p <= '9') {
        slot = 10u * slot + (unsigned)(*p++ - '0');
        if (slot > UINT16_MAX) return 0;
    }
    /* Only the first 128 argument/local rows can fit. Evaluation slots
     * are numbered from the base, but displayed from the top. */
    if (group != 'S' && slot >= 128) return 0;
    if (token_equals(p, ".I4") || token_equals(p, ".OBJ")) return 8;
    if (token_equals(p, ".I8") || token_equals(p, ".F64")) return 16;
    if (token_equals(p, ".NAT")) return native_digits;
    return 0;
}

static xxwidgets_status format_record(const char *format, const xxwidgets_debugger_target *target, uint64_t index, char *output, size_t capacity, char *error,
                                       size_t error_capacity, int preview)
{
    xxwidgets_debugger_register_rows rows;
    size_t length, position = 0, used = 0, word;
    int rows_ready = 0;
    if (error && error_capacity) error[0] = 0;
    if (output && capacity) output[0] = 0;
    if (!format || !target || !output || !capacity)
        return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, "Trace formatting requires a template, target and output buffer.");
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&target->cpu);
    word = profile ? profile->address_size : 0;
    if (!word) return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, "The target architecture is unavailable for tracing.");
    for (length = 0; length < TRACE_FORMAT_CAPACITY && format[length]; ++length) {
        if (format[length] == '\r' || format[length] == '\n')
            return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, "A trace format must contain a single line (no CR or LF).");
    }
    if (!length || length == TRACE_FORMAT_CAPACITY)
        return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, "The trace format must contain between 1 and 1023 bytes.");
    while (position < length) {
        char token[XXWIDGETS_DEBUGGER_REGISTER_NAME_CAPACITY];
        char value[XXWIDGETS_DEBUGGER_REGISTER_VALUE_CAPACITY];
        const char *text = format + position;
        size_t count = 1;
        if (format[position] != '%') {
            ++position;
        } else if (position + 1 < length && format[position + 1] == '%') {
            position += 2;
        } else {
            size_t begin = ++position;
            int resolved;
            while (position < length && format[position] != '%') ++position;
            if (position == length)
                return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT,
                            "A trace token has an unmatched percent sign; use %% for a literal percent.");
            count = position++ - begin;
            if (count >= sizeof(token)) return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, "Unknown trace token: token name is too long.");
            memcpy(token, format + begin, count);
            token[count] = 0;
            if (token_equals(token, "INDEX")) {
                snprintf(value, sizeof(value), "%" PRIu64, index);
                resolved = 1;
            } else if (token_equals(token, "PC")) {
                hex_address(target->pc, (unsigned)word * 2u, value);
                resolved = 1;
            } else if ((target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 ||
                        target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV64) && token_equals(token, "FFLAGS")) {
                hex_fixed(target->cpu.regs.riscv.fcsr & 31u, 2, value);
                resolved = 1;
            } else {
                resolved = x86_alias(token, target, value);
            }
            if (!resolved) {
                size_t i;
                if (!rows_ready) {
                    xxwidgets_status status = xxwidgets_debugger_format_registers(&target->cpu, &rows);
                    if (status != XXWIDGETS_OK) return fail(output, capacity, error, error_capacity, status, "The target registers are unavailable for tracing.");
                    rows_ready = 1;
                }
                for (i = 0; i < rows.count; ++i) {
                    const char *name = rows.rows[i].name;
                    if (!token_equals(token, name)) {
                        if (*name != 'F' || ascii_upper((unsigned char)*token) != 'F') continue;
                        const char *alias = xxwidgets_debugger_riscv_alias(target->cpu.arch, name);
                        if (!alias || !token_equals(token, alias)) continue;
                    }
                    if (target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_CIL32 || target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_CIL64) {
                        xxwidgets_debugger_register_info info;
                        if (!xxwidgets_debugger_describe_register(target->cpu.arch, &rows.rows[i], &info) || !info.available) break;
                    }
                    memcpy(value, rows.rows[i].value, strlen(rows.rows[i].value) + 1);
                    resolved = 1;
                    break;
                }
            }
            /* Pane rows take priority. Resolve aliases against this sample's
             * architecture, including narrower fields such as AArch64 W0. */
            if (!resolved) {
                xxwidgets_debugger_gpr gpr;
                uint64_t raw;
                if (xxwidgets_debugger_read_gpr(&target->cpu, token, &gpr, &raw)) {
                    hex_fixed(raw, (gpr.bits + 3u) / 4u, value);
                    resolved = 1;
                }
            }
            if (preview && !resolved && (target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_CIL32 ||
                                        target->cpu.arch == XXWIDGETS_DEBUGGER_ARCH_CIL64)) {
                unsigned digits = cil_example_digits(token, (unsigned)word * 2u);
                if (digits) {
                    hex_fixed(0, digits, value);
                    resolved = 1;
                }
            }
            if (resolved != 1) {
                char message[96];
                snprintf(message, sizeof(message), "Unknown or unavailable trace token: %%%s%%.", token);
                return fail(output, capacity, error, error_capacity, XXWIDGETS_INVALID_ARGUMENT, message);
            }
            text = value;
            count = strlen(value);
        }
        if (count >= capacity - used)
            return fail(output, capacity, error, error_capacity, XXWIDGETS_BUFFER_TOO_SMALL, "The expanded trace record exceeds the output buffer capacity.");
        memcpy(output + used, text, count);
        used += count;
        output[used] = 0;
    }
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_trace_format(const char *format, const xxwidgets_debugger_target *target, uint64_t index, char *output, size_t capacity, char *error,
                                         size_t error_capacity)
{
    return format_record(format, target, index, output, capacity, error, error_capacity, 0);
}

xxwidgets_status cxdebugger_trace_preview(const char *format, const xxwidgets_debugger_target *example, char *output, size_t capacity)
{
    return format_record(format, example, 1, output, capacity, NULL, 0, 1);
}
