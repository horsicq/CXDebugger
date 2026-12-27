/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CODE_ADDRESS_H
#define CXDEBUGGER_CODE_ADDRESS_H

#include <xxwidgets/xxwidgets_debugger_arch.h>
#include <string.h>

/* Only normalize architectural branch registers for disassembly.
 * Hex, Stack and clipboard operations keep the exact register bits. */
static inline uint64_t cxdebugger_register_code_address(xxwidgets_debugger_arch arch, const char *name, uint64_t value)
{
    if ((arch == XXWIDGETS_DEBUGGER_ARCH_PPC32 || arch == XXWIDGETS_DEBUGGER_ARCH_PPC64) &&
        (!strcmp(name, "LR") || !strcmp(name, "CTR"))) return value & ~UINT64_C(3);
    if (arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 && !strcmp(name, "LR")) return value & ~UINT64_C(1);
    if ((arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 || arch == XXWIDGETS_DEBUGGER_ARCH_RISCV64) &&
        !strcmp(name, "RA")) return value & ~UINT64_C(1);
    return value;
}

/* A stack word can also be an odd data pointer. Only interpret tag bits
 * when the complete raw word matches the current return register. */
static inline uint64_t cxdebugger_stack_code_address(const xxwidgets_debugger_cpu_snapshot *cpu, uint64_t value)
{
    switch (cpu->arch) {
        case XXWIDGETS_DEBUGGER_ARCH_ARM32:
            if (value == cpu->regs.arm32.r[14]) return cxdebugger_register_code_address(cpu->arch, "LR", value);
            break;
        case XXWIDGETS_DEBUGGER_ARCH_RISCV32:
        case XXWIDGETS_DEBUGGER_ARCH_RISCV64:
            if (value == cpu->regs.riscv.x[1]) return cxdebugger_register_code_address(cpu->arch, "RA", value);
            break;
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64:
            if (value == cpu->regs.ppc.lr) return cxdebugger_register_code_address(cpu->arch, "LR", value);
            break;
        default: break;
    }
    return value;
}

#endif
