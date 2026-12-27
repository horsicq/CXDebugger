/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "code_address.h"
#include "snapshot.h"
#include <cdisasm/cdisasm.h>

#include <string.h>

/* Only the stopped target's owner thread reads memory. Misses are normal
 * for integer registers and never become debugger errors. */
typedef struct preview_cache {
    const xxwidgets_debugger_session *session;
    size_t count;
    uint64_t address[48];
    const char *text[48];
} preview_cache;

/* Extend only unterminated absolute paths. Keep the extra bytes private
 * to the worker so the Hex selection and its visible range stay unchanged. */
static void preview_block(const xxwidgets_debugger_session *session, uint64_t address,
                          const unsigned char *data, size_t got, char *out)
{
    unsigned char path[CX_PATH_PREVIEW_BYTES];
    if (got < sizeof(path) && address <= UINT64_MAX - (sizeof(path) - 1) &&
        cxdebugger_path_prefix(data, got) && !memchr(data, 0, got)) {
        size_t extra = 0;
        memcpy(path, data, got);
        (void)xxwidgets_debugger_session_read_memory(session, address + got, path + got, sizeof(path) - got, &extra);
        if (extra <= sizeof(path) - got) {
            got += extra;
            data = path;
        }
    }
    cxdebugger_string_preview(out, data, got);
}

static void preview_pointer(preview_cache *cache, uint64_t address, char *out)
{
    if (address < 4096 || address > UINT64_MAX - CX_PREVIEW_BYTES) return;
    for (size_t i = 0; i < cache->count; ++i) {
        if (cache->address[i] == address) {
            strcpy(out, cache->text[i]);
            return;
        }
    }
    if (cache->count == sizeof(cache->address) / sizeof(cache->address[0])) return;
    unsigned char data[CX_PREVIEW_BYTES];
    size_t got = 0;
    (void)xxwidgets_debugger_session_read_memory(cache->session, address, data, CX_PREVIEW_BYTES, &got);
    if (got > CX_PREVIEW_BYTES) return;
    preview_block(cache->session, address, data, got, out);
    cache->address[cache->count] = address;
    cache->text[cache->count++] = out;
}

/* cdisasm and the CPU snapshot both use x86 encoding order for GPRs.
 * Infer the effective address width from the decoded registers, including
 * address-size overrides. Vector indexes and non-GPR bases are ambiguous. */
static unsigned gpr_value(const xxwidgets_debugger_x86_state *x86, unsigned id, uint64_t *value)
{
    if (id >= CDISASM_X86_REG_RAX && id <= CDISASM_X86_REG_R15) {
        *value = x86->gpr[id - CDISASM_X86_REG_RAX];
        return 64;
    }
    if (id >= CDISASM_X86_REG_EAX && id <= CDISASM_X86_REG_R15D) {
        *value = (uint32_t)x86->gpr[id - CDISASM_X86_REG_EAX];
        return 32;
    }
    if (id >= CDISASM_X86_REG_AX && id <= CDISASM_X86_REG_DI) {
        *value = (uint16_t)x86->gpr[id - CDISASM_X86_REG_AX];
        return 16;
    }
    return 0;
}

static int current_operand(const xxwidgets_debugger_x86_state *x86, const cdisasm_x86_instruction *ins,
                           const cdisasm_opcode *op, cx_operand_reference *ref)
{
    if (op->type == CDISASM_OPERAND_REGISTER &&
        (ins->name_id == CDISASM_X86_NAME_CALL || ins->name_id == CDISASM_X86_NAME_JMP)) {
        uint64_t dest;
        if (x86->seg_base[1] || !gpr_value(x86, op->reg, &dest)) return 0;
        *ref = (cx_operand_reference){dest, CX_OPERAND_CODE};
        return 1;
    }
    /* POP [SP+...] uses SP after the pop. Do not label that destination
     * with the pre-instruction stack pointer. An indirect branch through
     * memory refers to its pointer slot. No implicit dereference here. */
    if (op->type != CDISASM_OPERAND_MEMORY || ins->name_id == CDISASM_X86_NAME_POP ||
        x86->seg_base[2] || x86->seg_base[3] ||
        (!op->base_reg && !op->index_reg)) return 0;
    uint64_t base = 0, index = 0;
    unsigned bits = 0;
    if (op->base_reg && !(bits = gpr_value(x86, op->base_reg, &base))) return 0;
    if (op->index_reg) {
        unsigned width = gpr_value(x86, op->index_reg, &index);
        if (!width || (bits && width != bits) ||
            (op->scale != 1 && op->scale != 2 && op->scale != 4 && op->scale != 8)) return 0;
        bits = width;
    }
    uint64_t address = base + index * op->scale + op->imm;
    if (bits < 64) address &= (UINT64_C(1) << bits) - 1;
    *ref = (cx_operand_reference){address, CX_OPERAND_MEMORY};
    return 1;
}

/* Index previews by visible row. SPARC shows PC, NPC and the effective
 * SP before its G0..I7 register window. O6 retains its raw value. */
enum { SPARC_FIRST_GPR = 3 };
_Static_assert(SPARC_FIRST_GPR + 32 <= CX_PREVIEW_REGISTERS, "SPARC preview capacity");

static size_t general_begin(const xxwidgets_debugger_cpu_snapshot *cpu)
{
    return cpu->arch == XXWIDGETS_DEBUGGER_ARCH_SPARC32 || cpu->arch == XXWIDGETS_DEBUGGER_ARCH_SPARC64 ? SPARC_FIRST_GPR : 0;
}

static size_t general_end(const xxwidgets_debugger_cpu_snapshot *cpu)
{
    switch (cpu->arch) {
        case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC64: return SPARC_FIRST_GPR + 32;
        case XXWIDGETS_DEBUGGER_ARCH_X86_64: return 16;
        case XXWIDGETS_DEBUGGER_ARCH_X86_32: return 8;
        case XXWIDGETS_DEBUGGER_ARCH_RISCV32:
        case XXWIDGETS_DEBUGGER_ARCH_RISCV64:
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS32:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS64: return 32;
        case XXWIDGETS_DEBUGGER_ARCH_ARM64: return 31;
        case XXWIDGETS_DEBUGGER_ARCH_M68K:
        case XXWIDGETS_DEBUGGER_ARCH_ARM32: return 16;
        default: return 0;
    }
}

static uint64_t general_value(const xxwidgets_debugger_cpu_snapshot *cpu, size_t i)
{
    switch (cpu->arch) {
        case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC64: return cpu->regs.sparc.r[i - SPARC_FIRST_GPR];
        case XXWIDGETS_DEBUGGER_ARCH_RISCV32:
        case XXWIDGETS_DEBUGGER_ARCH_RISCV64: return cpu->regs.riscv.x[i];
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64: return cpu->regs.ppc.gpr[i];
        case XXWIDGETS_DEBUGGER_ARCH_MIPS32:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS64: return cpu->regs.mips.gpr[i];
        case XXWIDGETS_DEBUGGER_ARCH_ARM64: return cpu->regs.arm64.x[i];
        case XXWIDGETS_DEBUGGER_ARCH_M68K: return i < 8 ? cpu->regs.m68k.d[i] : cpu->regs.m68k.a[i - 8];
        case XXWIDGETS_DEBUGGER_ARCH_ARM32: return cpu->regs.arm32.r[i];
        case XXWIDGETS_DEBUGGER_ARCH_X86_32: return (uint32_t)cpu->regs.x86.gpr[i];
        default: return cpu->regs.x86.gpr[i];
    }
}

static uint64_t general_code_address(const xxwidgets_debugger_cpu_snapshot *cpu, size_t index)
{
    uint64_t value = general_value(cpu, index);
    if (cpu->arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 && index == 14)
        return cxdebugger_register_code_address(cpu->arch, "LR", value);
    if ((cpu->arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 || cpu->arch == XXWIDGETS_DEBUGGER_ARCH_RISCV64) && index == 1)
        return cxdebugger_register_code_address(cpu->arch, "RA", value);
    return value;
}

/* PowerPC indirect branches ignore the two low bits of LR and CTR.
 * Keep raw values in Registers, and use the actual destination for labels. */
static uint64_t ppc_branch_target(const xxwidgets_debugger_cpu_snapshot *cpu, size_t row)
{
    return row == CX_PREVIEW_PPC_LR ? cxdebugger_register_code_address(cpu->arch, "LR", cpu->regs.ppc.lr)
                                    : cxdebugger_register_code_address(cpu->arch, "CTR", cpu->regs.ppc.ctr);
}

static int ppc_registers(const xxwidgets_debugger_cpu_snapshot *cpu)
{
    return cpu->arch == XXWIDGETS_DEBUGGER_ARCH_PPC32 || cpu->arch == XXWIDGETS_DEBUGGER_ARCH_PPC64;
}

/* Copy before the next provider lookup. Never displace a quoted string
 * or shorten an existing operand comment to make space for the label. */
static void add_export(char *out, size_t capacity, const char *name)
{
    if (!name || !*name || *out == '"' || (out[0] == 'u' && out[1] == '"')) return;
    size_t used = strlen(out);
    size_t reserved = used ? used + 2 : 0;
    if (reserved >= capacity) return;
    char label[CX_COMMENT_SIZE];
    cxdebugger_symbol_label(label, capacity - reserved, name);
    size_t length = strlen(label);
    if (!length) return;
    if (used) {
        memmove(out + length + 2, out, used + 1);
        memcpy(out + length, "  ", 2);
    } else out[length] = 0;
    memcpy(out, label, length);
}

/* A pointer may identify both a string and a named object. Preserve the
 * literal at the start of Details. Copy string uses the original preview. */
static void add_pointer_label(char out[CX_COMMENT_SIZE], const char *name)
{
    if (!name || !*name) return;
    if (*out != '"' && !(out[0] == 'u' && out[1] == '"')) {
        add_export(out, CX_COMMENT_SIZE, name);
        return;
    }
    size_t used = strlen(out);
    if (used + 2 >= CX_COMMENT_SIZE) return;
    cxdebugger_symbol_label(out + used + 2, CX_COMMENT_SIZE - used - 2, name);
    if (out[used + 2]) memcpy(out + used, "  ", 2);
}

void cxdebugger_annotate_exports(cxdebugger_snapshot *s, cx_export_lookup lookup, void *context)
{
    if (!s || !lookup || !s->valid || s->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return;
    const xxwidgets_debugger_cpu_snapshot *cpu = &s->target.cpu;
    size_t word = xxwidgets_debugger_arch_word_size(cpu->arch);
    add_export(s->previews.pc_symbol, CX_PREVIEW_SIZE, lookup(context, s->target.pc));
    for (size_t i = 0; i < s->instruction_count; ++i)
        add_export(s->previews.code[i], CX_COMMENT_SIZE, lookup(context, s->instructions[i].address));
    /* Instruction addresses are linear, but 16-bit registers and stack
     * offsets cannot be resolved without their matching segments. */
    if (word != 4 && word != 8) return;
    for (size_t i = general_begin(cpu); i < general_end(cpu); ++i)
        add_pointer_label(s->previews.registers[i], lookup(context, general_code_address(cpu, i)));
    if (ppc_registers(cpu)) {
        for (size_t i = CX_PREVIEW_PPC_LR; i <= CX_PREVIEW_PPC_CTR; ++i) {
            uint64_t address = ppc_branch_target(cpu, i);
            if (address) add_pointer_label(s->previews.registers[i], lookup(context, address));
        }
    }
    for (size_t i = 0; i < s->stack_size / word && i < CXDEBUGGER_SNAPSHOT_STACK_WORDS; ++i) {
        uint64_t address = 0;
        for (size_t j = 0; j < word; ++j)
            address = (address << 8) | s->stack[i * word + (s->target.big_endian ? j : word - j - 1)];
        add_pointer_label(s->previews.stack[i], lookup(context, cxdebugger_stack_code_address(cpu, address)));
    }
}

/* Append only complete register names, after symbols and operand previews.
 * A quoted literal must stay intact for Copy comment. */
void cxdebugger_mark_code_registers(cxdebugger_snapshot *s)
{
    if (!s->valid || s->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return;
    const xxwidgets_debugger_cpu_snapshot *cpu = &s->target.cpu;
    size_t end = general_end(cpu);
    if (cpu->arch == XXWIDGETS_DEBUGGER_ARCH_ARM32) --end; /* R15 is already the PC marker. */
    size_t limit = ppc_registers(cpu) ? CX_PREVIEW_PPC_CTR + 1u : end;
    xxwidgets_debugger_register_rows names;
    int formatted = 0;
    for (size_t i = 0; i < s->instruction_count; ++i) {
        const cxdebugger_snapshot_instruction *ins = &s->instructions[i];
        if (!ins->address || !ins->length || ins->bytes_read != cx_instruction_size(s, ins) || !*ins->text || !strcmp(ins->text, "(bad)")) continue;
        char *out = s->previews.code[i];
        if (*out == '"' || (out[0] == 'u' && out[1] == '"')) continue;
        const char *separator = *out ? "  ← " : "← ";
        for (size_t j = general_begin(cpu); j < limit; ++j) {
            if (j >= end && j < CX_PREVIEW_PPC_LR) continue; /* PC already has its own marker. */
            uint64_t address = j < end ? general_code_address(cpu, j) : ppc_branch_target(cpu, j);
            if (address != ins->address) continue;
            if (!formatted) {
                if (xxwidgets_debugger_format_registers(cpu, &names) != XXWIDGETS_OK || names.count < limit) return;
                formatted = 1;
            }
            const char *name = names.rows[j].name;
            if (strlen(out) + strlen(separator) + strlen(name) >= CX_COMMENT_SIZE) break;
            strcat(out, separator);
            strcat(out, name);
            separator = ", ";
        }
    }
}

void cxdebugger_capture_previews(const xxwidgets_debugger_session *session, cxdebugger_snapshot *s)
{
    cxdebugger_previews *p = &s->previews;
    memset(p, 0, sizeof(*p));
    if (!s->valid || s->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return;
    preview_cache cache = {.session = session};
    preview_block(session, s->memory_address, s->memory, s->memory_size, p->hex);
    const xxwidgets_debugger_cpu_snapshot *cpu = &s->target.cpu;
    size_t word = xxwidgets_debugger_arch_word_size(cpu->arch);
    if (word != 4 && word != 8) return;
    for (size_t i = general_begin(cpu); i < general_end(cpu); ++i) {
        preview_pointer(&cache, general_value(cpu, i), p->registers[i]);
        memcpy(p->register_strings[i], p->registers[i], sizeof(p->register_strings[i]));
    }
    if (cpu->arch == XXWIDGETS_DEBUGGER_ARCH_X86_64 || cpu->arch == XXWIDGETS_DEBUGGER_ARCH_X86_32) {
        cdisasm_mode mode = word == 8 ? CDISASM_X86_MODE_64 : CDISASM_X86_MODE_32;
        cdisasm_x86_decode_flags flags;
        int available = cdisasm_x86_cpu_decode_flag_mask(CDISASM_CPU_X86, mode, &flags) == CDISASM_STATUS_OK;
        for (size_t i = 0; i < s->instruction_count; ++i) {
            const cxdebugger_snapshot_instruction *ins = &s->instructions[i];
            if (!ins->length || ins->length > 15 || ins->bytes_read != ins->length || !strcmp(ins->text, "(bad)")) continue;
            cdisasm_x86_instruction decoded = {0};
            if (cdisasm_x86_decode(CDISASM_CPU_X86, mode, ins->bytes, ins->length, ins->address,
                                   available ? &flags : NULL, &decoded) != ins->length) continue;
            /* Multi-byte NOPs encode an addressing mode but never access memory. */
            if (decoded.name_id == CDISASM_X86_NAME_NOP) continue;
            /* Only the current instruction has known input registers. */
            for (size_t n = 0; n < decoded.operand_count; ++n) {
                const cdisasm_opcode *op = &decoded.opcode[n];
                if (op->flags & (CDISASM_OPERAND_FLAG_IMPLICIT | CDISASM_OPERAND_FLAG_EXPLICIT_SEGMENT)) continue;
                if (ins->address == s->target.pc && current_operand(&cpu->regs.x86, &decoded, op, &p->operands[i])) {
                    if (decoded.name_id == CDISASM_X86_NAME_LEA)
                        preview_pointer(&cache, p->operands[i].address, p->code[i]);
                    break;
                }
                if (!(op->flags & CDISASM_OPERAND_FLAG_HAS_ADDRESS)) continue;
                if (op->type == CDISASM_OPERAND_IMMEDIATE && (op->flags & CDISASM_OPERAND_FLAG_PC_RELATIVE) &&
                    (decoded.opcode_groups & (CDISASM_GROUP_CALL | CDISASM_GROUP_JUMP | CDISASM_GROUP_RELATIVE_BRANCH))) {
                    p->operands[i] = (cx_operand_reference){op->imm, CX_OPERAND_CODE};
                    break;
                }
                if (op->type == CDISASM_OPERAND_MEMORY && !op->index_reg &&
                    (op->flags & (CDISASM_OPERAND_FLAG_PC_RELATIVE | CDISASM_OPERAND_FLAG_ABSOLUTE))) {
                    p->operands[i] = (cx_operand_reference){op->address, CX_OPERAND_MEMORY};
                    if (decoded.name_id == CDISASM_X86_NAME_LEA) preview_pointer(&cache, op->address, p->code[i]);
                    break;
                }
            }
        }
    }
    for (size_t i = 0; i < s->stack_size / word; ++i) {
        uint64_t value = 0;
        for (size_t j = 0; j < word; ++j)
            value = (value << 8) | s->stack[i * word + (s->target.big_endian ? j : word - j - 1)];
        preview_pointer(&cache, value, p->stack[i]);
        memcpy(p->stack_strings[i], p->stack[i], sizeof(p->stack_strings[i]));
    }
}
