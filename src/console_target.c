/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "code_address.h"
#include "console_target.h"
#include "console_formats.h"
#include "managed_frame.h"
#include <xxwidgets/debugger/xxwidgets_debugger_number.h>
#include <xxwidgets/xxwidget_systemprocessesviewer.h>
#include <xxfclib/io/xx_io.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PATCH_LIMIT 4096u
#define FILE_LIMIT (16u * 1024u * 1024u)
#define STACK_LIMIT 256u

static int equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (toupper((unsigned char)*a++) != toupper((unsigned char)*b++)) return 0;
    }
    return *a == *b;
}

static int contains(const char *text, const char *filter)
{
    if (!text) return 0;
    for (; *text; ++text) {
        const char *a = text, *b = filter;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            ++a;
            ++b;
        }
        if (!*b) return 1;
    }
    return !*filter;
}

static int number(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long parsed;
    if (!text || !*text || *text == '-' || *text == '+' || isspace((unsigned char)*text)) return 0;
    errno = 0;
    parsed = strtoull(text, &end, text[0] == '0' && (text[1] == 'x' || text[1] == 'X') ? 16 : 10);
    if (errno || end == text || *end) return 0;
    *value = (uint64_t)parsed;
    return 1;
}

static int error(const char *message)
{
    fprintf(stderr, "%s\n", message);
    return 1;
}

static void print_text(const char *text)
{
    if (!text) return;
    while (*text) {
        unsigned char ch = (unsigned char)*text;
        if (ch < 32 || ch == 127) {
            printf("\\x%02X", ch);
            ++text;
        } else if (ch < 128) {
            putchar(ch);
            ++text;
        } else {
            unsigned length = ch >= 0xC2 && ch <= 0xDF ? 2 : ch >= 0xE0 && ch <= 0xEF ? 3 : ch >= 0xF0 && ch <= 0xF4 ? 4 : 0;
            uint32_t codepoint = length ? ch & ((1u << (7 - length)) - 1u) : 0;
            unsigned valid = length;
            for (unsigned i = 1; i < length; ++i) {
                unsigned char next = (unsigned char)text[i];
                if ((next & 0xC0u) != 0x80u) {
                    valid = 0;
                    break;
                }
                codepoint = (codepoint << 6) | (next & 0x3Fu);
            }
            if (!valid || codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF) || (length == 3 && codepoint < 0x800) ||
                (length == 4 && codepoint < 0x10000)) {
                printf("\\x%02X", ch);
                ++text;
            } else {
                /* C1 controls can also be encoded as UTF-8. Never hand an
                 * ANSI CSI/OSC/control byte or codepoint to the terminal. */
                if (codepoint < 0xA0) printf("\\u%04" PRIX32, codepoint);
                else fwrite(text, 1, length, stdout);
                text += length;
            }
        }
    }
}

static int report(xxdebug *debugger, const char *operation, xxdebug_status status)
{
    if (status == XXDEBUG_OK) return 1;
    fprintf(stderr, "%s: %s (%" PRId32 "; OS %" PRIu32 ")\n", operation, xxdebug_status_string(status), status, debugger ? xxdebug_os_error(debugger) : 0);
    return 0;
}

static const char *mode_name(xxdebug_mode mode)
{
    switch (mode) {
        case XXDEBUG_MODE_X86_16: return "x86-16";
        case XXDEBUG_MODE_X86_32: return "x86-32";
        case XXDEBUG_MODE_X86_64: return "x86-64";
        case XXDEBUG_MODE_CIL32: return "CIL32";
        case XXDEBUG_MODE_CIL64: return "CIL64";
        case XXDEBUG_MODE_DALVIK: return "Dalvik";
        case XXDEBUG_MODE_MC6800: return "MC6800";
        case XXDEBUG_MODE_MC6809: return "MC6809";
        case XXDEBUG_MODE_MOS6502: return "MOS 6502";
        case XXDEBUG_MODE_SPU: return "Cell SPU";
        case XXDEBUG_MODE_IA64: return "IA-64";
        case XXDEBUG_MODE_SPARC32: return "sparc32";
        case XXDEBUG_MODE_SPARC64: return "sparc64";
        case XXDEBUG_MODE_RISCV32: return "riscv32";
        case XXDEBUG_MODE_RISCV64: return "riscv64";
        case XXDEBUG_MODE_PPC32_BE: return "ppc32be";
        case XXDEBUG_MODE_PPC32_LE: return "ppc32le";
        case XXDEBUG_MODE_PPC64_BE: return "ppc64be";
        case XXDEBUG_MODE_PPC64_LE: return "ppc64le";
        case XXDEBUG_MODE_Z80: return "Z80";
        case XXDEBUG_MODE_8080: return "8080";
        case XXDEBUG_MODE_M68K: return "m68000";
        case XXDEBUG_MODE_MIPS32: return "mips32le";
        case XXDEBUG_MODE_MIPS32_BE: return "mips32be";
        case XXDEBUG_MODE_MIPS64: return "mips64le";
        case XXDEBUG_MODE_MIPS64_BE: return "mips64be";
        case XXDEBUG_MODE_ARM_A32: return "arm32";
        case XXDEBUG_MODE_ARM_T32: return "thumb";
        case XXDEBUG_MODE_ARM64: return "arm64";
        case XXDEBUG_MODE_ARM64E: return "arm64e";
        default: return "unknown";
    }
}

static void capabilities(const xxdebug_backend *backend)
{
    static const struct {
        uint32_t bit;
        const char *name;
    } names[] = {{XXDEBUG_CAP_ATTACH, "attach"},
                 {XXDEBUG_CAP_THREADS, "threads"},
                 {XXDEBUG_CAP_DEBUG_REGS, "debug-registers"},
                 {XXDEBUG_CAP_OWN_BREAKPOINTS, "backend-breakpoints"},
                 {XXDEBUG_CAP_BREAK_IN, "interrupt"},
                 {XXDEBUG_CAP_INPUT, "input"},
                 {XXDEBUG_CAP_EMULATED, "emulated"},
                 {XXDEBUG_CAP_HIDDEN_BREAKPOINTS, "hidden-breakpoints"},
                 {XXDEBUG_CAP_DATA_BREAKPOINTS, "data-breakpoints"},
                 {XXDEBUG_CAP_READ_BREAKPOINTS, "read-breakpoints"},
                 {XXDEBUG_CAP_HIDDEN_DATA_BREAKPOINTS, "hidden-data-breakpoints"},
                 {XXDEBUG_CAP_HW_EXECUTE_BREAKPOINTS, "hardware-execute-breakpoints"},
                 {XXDEBUG_CAP_SOFTWARE_ENCODINGS, "software-encodings"}};
    printf("%s: capabilities=0x%08" PRIX32, backend->name, backend->caps);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (backend->caps & names[i].bit) printf(" %s", names[i].name);
    putchar('\n');
}

static void processes(const char *filter)
{
    xxwidgets_process_info *items = NULL;
    size_t count = 0, shown = 0;
    xxwidgets_status status = xxwidget_systemprocessesviewer_enumerate(&items, &count);
    if (status != XXWIDGETS_OK) {
        fprintf(stderr, "Processes: %s\n", xxwidgets_status_string(status));
        return;
    }
    puts("PID\tNAME\tPATH");
    for (size_t i = 0; i < count; ++i) {
        char pid[32];
        snprintf(pid, sizeof(pid), "%" PRIu64, items[i].pid);
        if (filter && !contains(pid, filter) && !contains(items[i].name, filter) && !contains(items[i].path, filter)) continue;
        printf("%s\t", pid);
        print_text(items[i].name);
        putchar('\t');
        print_text(items[i].path);
        putchar('\n');
        ++shown;
    }
    printf("%zu process(es).\n", shown);
    xxwidget_systemprocessesviewer_free_processes(items, count);
}

typedef enum register_kind {
    REG_NONE,
    REG_GPR,
    REG_IP,
    REG_FLAGS,
    REG_SEG,
    REG_BASE,
    REG_PC,
    REG_DR,
    REG_MODE,
    REG_M68K_D, REG_M68K_A, REG_M68K_SR, REG_M68K_USP, REG_M68K_SSP,
    REG_DERIVED_SP, REG_STATUS_BIT,
    REG_SPU_V, REG_SPU_STOP,
    REG_IA64_BR, REG_IA64_PR, REG_IA64_PFS, REG_IA64_SOF, REG_IA64_SOL,
    REG_RISCV_F, REG_RISCV_FCSR,
    REG_PPC_LR, REG_PPC_CTR, REG_PPC_XER, REG_PPC_CR,
    REG_MIPS_HI,
    REG_MIPS_LO,
    REG_ARM_R,
    REG_ARM_X,
    REG_ARM_SP,
    REG_ARM_PC,
    REG_ARM_CPSR,
    REG_ARM_FPSR,
    REG_ARM_FPCR,
    REG_XMM,
    REG_ARM_V,
    REG_ZERO
} register_kind;
typedef struct register_ref {
    register_kind kind;
    unsigned index, bits, shift;
    int writable;
} register_ref;

static register_ref ref(register_kind kind, unsigned index, unsigned bits, unsigned shift, int writable)
{
    register_ref result = {kind, index, bits, shift, writable};
    return result;
}

static int numbered(const char *name, char prefix, unsigned maximum, unsigned *index)
{
    uint64_t value;
    if (toupper((unsigned char)*name) != prefix || !isdigit((unsigned char)name[1]) || !number(name + 1, &value) || value > maximum) return 0;
    *index = (unsigned)value;
    return 1;
}

static int cil_slot(const char *name, xxdebug_cil_slot *slot, unsigned *index, const char **suffix)
{
    char base[12];
    size_t length = strcspn(name, ".");
    if (length < 2 || length >= sizeof(base)) return 0;
    for (size_t i = 1; i < length; ++i) if (!isdigit((unsigned char)name[i])) return 0;
    memcpy(base, name, length);
    base[length] = 0;
    *suffix = name + length;
    for (unsigned group = 0; group < 3; ++group) {
        if (numbered(base, "ALS"[group], UINT16_MAX, index)) {
            *slot = (xxdebug_cil_slot)group;
            return 1;
        }
    }
    return 0;
}

static const char *cil_type(xxdebug_cil_kind kind)
{
    static const char *const types[] = {".NA", ".I4", ".I8", ".F64", ".OBJ", ".NAT", ".REF"};
    return (unsigned)kind < sizeof(types) / sizeof(*types) ? types[kind] : ".NA";
}

static xxwidgets_debugger_arch mips_arch(xxdebug_mode mode)
{
    if (mode == XXDEBUG_MODE_MIPS32 || mode == XXDEBUG_MODE_MIPS32_BE) return XXWIDGETS_DEBUGGER_ARCH_MIPS32;
    if (mode == XXDEBUG_MODE_MIPS64 || mode == XXDEBUG_MODE_MIPS64_BE) return XXWIDGETS_DEBUGGER_ARCH_MIPS64;
    return XXWIDGETS_DEBUGGER_ARCH_UNKNOWN;
}

static xxwidgets_debugger_arch riscv_arch(xxdebug_mode mode)
{
    if (mode == XXDEBUG_MODE_RISCV32) return XXWIDGETS_DEBUGGER_ARCH_RISCV32;
    if (mode == XXDEBUG_MODE_RISCV64) return XXWIDGETS_DEBUGGER_ARCH_RISCV64;
    return XXWIDGETS_DEBUGGER_ARCH_UNKNOWN;
}

static xxwidgets_debugger_arch ppc_arch(xxdebug_mode mode)
{
    if (mode == XXDEBUG_MODE_PPC32_BE || mode == XXDEBUG_MODE_PPC32_LE) return XXWIDGETS_DEBUGGER_ARCH_PPC32;
    if (mode == XXDEBUG_MODE_PPC64_BE || mode == XXDEBUG_MODE_PPC64_LE) return XXWIDGETS_DEBUGGER_ARCH_PPC64;
    return XXWIDGETS_DEBUGGER_ARCH_UNKNOWN;
}

static xxwidgets_debugger_arch cpm_arch(xxdebug_mode mode)
{
    if (mode == XXDEBUG_MODE_Z80) return XXWIDGETS_DEBUGGER_ARCH_Z80;
    if (mode == XXDEBUG_MODE_8080) return XXWIDGETS_DEBUGGER_ARCH_8080;
    return XXWIDGETS_DEBUGGER_ARCH_UNKNOWN;
}

static register_ref resolve_register(xxdebug *debugger, xxdebug_mode mode, const char *name)
{
    unsigned index;
    if (equal(name, "MODE")) return ref(REG_MODE, 0, 32, 0, 0);
    if (mode == XXDEBUG_MODE_DALVIK) {
        if (equal(name, "PC")) return ref(REG_PC, 0, 32, 0, 0);
        if (equal(name, "SP")) return ref(REG_DERIVED_SP, 0, 32, 0, 0);
        if (numbered(name, 'P', UINT16_MAX - 1, &index)) {
            xxdebug_dex_frame frame;
            uint16_t inputs;
            if (xxdebug_get_dex_frame_ex(debugger, 0, &frame, 0, NULL, 0, &inputs) == XXDEBUG_OK &&
                inputs <= frame.register_count && index < inputs)
                return ref(REG_GPR, frame.register_count - inputs + index, 32, 0, 1);
        }
        if (numbered(name, 'V', UINT16_MAX - 1, &index)) return ref(REG_GPR, index, 32, 0, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809) {
        xxwidgets_debugger_gpr reg;
        int extended = mode == XXDEBUG_MODE_MC6809;
        if (equal(name, "PC")) return ref(REG_PC, 0, 16, 0, 1);
        if (equal(name, "SP")) return ref(REG_DERIVED_SP, 0, 16, 0, 0);
        if (equal(name, "CC")) return ref(REG_FLAGS, 0, 8, 0, 1);
        if (xxwidgets_debugger_describe_gpr(extended ? XXWIDGETS_DEBUGGER_ARCH_MC6809 : XXWIDGETS_DEBUGGER_ARCH_MC6800, name, &reg))
            return ref(REG_GPR, reg.index, reg.bits, 0, 1);
        const char *flags[] = {"C","V","Z","N","I","H","F","E"};
        for (unsigned j = 0; j < (extended ? 8u : 6u); ++j)
            if (equal(name, flags[j])) return ref(REG_STATUS_BIT, 0, 1, j, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode == XXDEBUG_MODE_MOS6502) {
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC")) return ref(REG_PC, 0, 16, 0, 1);
        if (equal(name, "SP")) return ref(REG_DERIVED_SP, 0, 16, 0, 0);
        if (equal(name, "P")) return ref(REG_FLAGS, 0, 8, 0, 1);
        if (xxwidgets_debugger_describe_gpr(XXWIDGETS_DEBUGGER_ARCH_MOS6502, name, &reg))
            return ref(REG_GPR, reg.index, 8, 0, 1);
        const char *flags[] = {"C","Z","I","D",NULL,NULL,"V","N"};
        for (unsigned j = 0; j < 8; ++j)
            if (flags[j] && equal(name, flags[j])) return ref(REG_STATUS_BIT, 0, 1, j, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode == XXDEBUG_MODE_SPU) {
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC")) return ref(REG_PC, 0, 32, 0, 1);
        if (equal(name, "STOP")) return ref(REG_SPU_STOP, 0, 14, 0, 0);
        if (numbered(name, 'V', 127, &index)) return ref(REG_SPU_V, index, 128, 0, 1);
        if (xxwidgets_debugger_describe_gpr(XXWIDGETS_DEBUGGER_ARCH_SPU, name, &reg))
            return ref(REG_GPR, reg.index, 32, 0, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode == XXDEBUG_MODE_IA64) {
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC") || equal(name, "IP")) return ref(REG_PC, 0, 64, 0, 1);
        if (equal(name, "PR")) return ref(REG_IA64_PR, 0, 64, 0, 1);
        if (equal(name, "PFS")) return ref(REG_IA64_PFS, 0, 64, 0, 1);
        if (equal(name, "SOF")) return ref(REG_IA64_SOF, 0, 8, 0, 0);
        if (equal(name, "SOL")) return ref(REG_IA64_SOL, 0, 8, 0, 0);
        if (numbered(name, 'B', 7, &index)) return ref(REG_IA64_BR, index, 64, 0, 1);
        if (xxwidgets_debugger_describe_gpr(XXWIDGETS_DEBUGGER_ARCH_IA64, name, &reg))
            return ref(REG_GPR, reg.index, 64, 0, reg.index != 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (riscv_arch(mode)) {
        unsigned bits = mode == XXDEBUG_MODE_RISCV64 ? 64 : 32;
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC")) return ref(REG_PC, 0, bits, 0, 1);
        if (equal(name, "FCSR")) return ref(REG_RISCV_FCSR, 0, 8, 0, 1);
        if (equal(name, "FRM")) return ref(REG_RISCV_FCSR, 0, 3, 5, 1);
        if (equal(name, "FFLAGS")) return ref(REG_RISCV_FCSR, 0, 5, 0, 1);
        static const char *const flags[] = {"NX", "UF", "OF", "DZ", "NV"};
        for (unsigned i = 0; i < sizeof(flags) / sizeof(*flags); ++i)
            if (equal(name, flags[i])) return ref(REG_RISCV_FCSR, 0, 1, i, 1);
        if (numbered(name, 'F', 31, &index)) return ref(REG_RISCV_F, index, 64, 0, 1);
        if (toupper((unsigned char)name[0]) == 'F') {
            if (numbered(name + 1, 'A', 7, &index)) return ref(REG_RISCV_F, 10 + index, 64, 0, 1);
            if (numbered(name + 1, 'T', 11, &index)) return ref(REG_RISCV_F, index < 8 ? index : index + 20, 64, 0, 1);
            if (numbered(name + 1, 'S', 11, &index)) return ref(REG_RISCV_F, index < 2 ? index + 8 : index + 16, 64, 0, 1);
        }
        if (xxwidgets_debugger_describe_gpr(riscv_arch(mode), name, &reg)) return ref(REG_GPR, reg.index, bits, 0, reg.index != 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (ppc_arch(mode)) {
        unsigned bits = ppc_arch(mode) == XXWIDGETS_DEBUGGER_ARCH_PPC64 ? 64 : 32;
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC")) return ref(REG_PC, 0, bits, 0, 1);
        if (equal(name, "LR")) return ref(REG_PPC_LR, 0, bits, 0, 1);
        if (equal(name, "CTR")) return ref(REG_PPC_CTR, 0, bits, 0, 1);
        if (equal(name, "XER")) return ref(REG_PPC_XER, 0, 32, 0, 1);
        if (equal(name, "CR")) return ref(REG_PPC_CR, 0, 32, 0, 1);
        if (xxwidgets_debugger_describe_gpr(ppc_arch(mode), name, &reg)) return ref(REG_GPR, reg.index, bits, 0, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (cpm_arch(mode)) {
        xxwidgets_debugger_gpr reg;
        if (equal(name, "PC")) return ref(REG_PC, 0, 16, 0, 1);
        if (xxwidgets_debugger_describe_gpr(cpm_arch(mode), name, &reg))
            return ref(REG_GPR, reg.index, reg.bits, reg.shift, 1);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode == XXDEBUG_MODE_M68K) {
        if (numbered(name, 'D', 7, &index)) return ref(REG_M68K_D, index, 32, 0, 1);
        if (numbered(name, 'A', 7, &index)) return ref(REG_M68K_A, index, 32, 0, 1);
        if (equal(name, "SP")) return ref(REG_M68K_A, 7, 32, 0, 1);
        if (equal(name, "PC")) return ref(REG_PC, 0, 32, 0, 1);
        if (equal(name, "SR")) return ref(REG_M68K_SR, 0, 16, 0, 0);
        if (equal(name, "USP")) return ref(REG_M68K_USP, 0, 32, 0, 0);
        if (equal(name, "SSP")) return ref(REG_M68K_SSP, 0, 32, 0, 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    } else if (mips_arch(mode)) {
        unsigned bits = mips_arch(mode) == XXWIDGETS_DEBUGGER_ARCH_MIPS64 ? 64 : 32;
        if (*name == '$') {
            uint64_t n;
            ++name;
            if (number(name, &n) && n <= 31) return ref(REG_GPR, (unsigned)n, bits, 0, n != 0);
        }
        if (equal(name, "PC")) return ref(REG_PC, 0, bits, 0, 1);
        if (equal(name, "HI")) return ref(REG_MIPS_HI, 0, bits, 0, 1);
        if (equal(name, "LO")) return ref(REG_MIPS_LO, 0, bits, 0, 1);
        if (equal(name, "S8")) return ref(REG_GPR, 30, bits, 0, 1);
        if (numbered(name, 'R', 31, &index)) return ref(REG_GPR, index, bits, 0, index != 0);
        for (unsigned i = 0; i < 32; ++i)
            if (equal(name, xxwidgets_debugger_mips_gpr_name(mips_arch(mode), i))) return ref(REG_GPR, i, bits, 0, i != 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        if (numbered(name, 'R', 15, &index)) return ref(REG_ARM_R, index, 32, 0, 1);
        if (equal(name, "SP")) return ref(REG_ARM_R, 13, 32, 0, 1);
        if (equal(name, "LR")) return ref(REG_ARM_R, 14, 32, 0, 1);
        if (equal(name, "PC")) return ref(REG_ARM_R, 15, 32, 0, 1);
        if (equal(name, "CPSR")) return ref(REG_ARM_CPSR, 0, 32, 0, 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        if (numbered(name, 'X', 30, &index)) return ref(REG_ARM_X, index, 64, 0, 1);
        if (numbered(name, 'W', 30, &index)) return ref(REG_ARM_X, index, 32, 0, 1);
        if (numbered(name, 'V', 31, &index)) return ref(REG_ARM_V, index, 128, 0, 1);
        if (equal(name, "FP")) return ref(REG_ARM_X, 29, 64, 0, 1);
        if (equal(name, "LR")) return ref(REG_ARM_X, 30, 64, 0, 1);
        if (equal(name, "SP")) return ref(REG_ARM_SP, 0, 64, 0, 1);
        if (equal(name, "WSP")) return ref(REG_ARM_SP, 0, 32, 0, 1);
        if (equal(name, "PC")) return ref(REG_ARM_PC, 0, 64, 0, 1);
        if (equal(name, "CPSR")) return ref(REG_ARM_CPSR, 0, 32, 0, 1);
        if (equal(name, "FPSR")) return ref(REG_ARM_FPSR, 0, 32, 0, 1);
        if (equal(name, "FPCR")) return ref(REG_ARM_FPCR, 0, 32, 0, 1);
        if (equal(name, "XZR")) return ref(REG_ZERO, 0, 64, 0, 0);
        if (equal(name, "WZR")) return ref(REG_ZERO, 0, 32, 0, 0);
        return ref(REG_NONE, 0, 0, 0, 0);
    }
    if (mode != 16 && mode != 32 && mode != 64) return ref(REG_NONE, 0, 0, 0, 0);
    if ((mode == 32 || mode == 64) && toupper((unsigned char)name[0]) == 'X' && toupper((unsigned char)name[1]) == 'M' &&
        numbered(name + 2, 'M', mode == 64 ? 15 : 7, &index))
        return ref(REG_XMM, index, 128, 0, 0);
    xxwidgets_debugger_arch arch = mode == 16 ? XXWIDGETS_DEBUGGER_ARCH_X86_16 :
                                    mode == 32 ? XXWIDGETS_DEBUGGER_ARCH_X86_32 : XXWIDGETS_DEBUGGER_ARCH_X86_64;
    xxwidgets_debugger_gpr gpr;
    if (xxwidgets_debugger_describe_gpr(arch, name, &gpr)) return ref(REG_GPR, gpr.index, gpr.bits, gpr.shift, 1);
    static const char *const ip[] = {"IP", "EIP", "RIP"}, *const flags[] = {"FLAGS", "EFLAGS", "RFLAGS"};
    static const char *const seg[] = {"ES", "CS", "SS", "DS", "FS", "GS"};
    for (unsigned i = 0; i < 3; ++i) {
        if ((16u << i) <= mode && equal(name, ip[i])) return ref(REG_IP, 0, 16u << i, 0, 1);
        if ((16u << i) <= mode && equal(name, flags[i])) return ref(REG_FLAGS, 0, 16u << i, 0, 1);
    }
    for (unsigned i = 0; i < 6; ++i) {
        char base[16];
        if (equal(name, seg[i])) return ref(REG_SEG, i, 16, 0, 1);
        snprintf(base, sizeof(base), "%s_BASE", seg[i]);
        if (equal(name, base)) return ref(REG_BASE, i, 64, 0, 0);
    }
    if (equal(name, "PC")) return ref(REG_PC, 0, 64, 0, 0);
    if (toupper((unsigned char)name[0]) == 'D' && toupper((unsigned char)name[1]) == 'R' && name[2] >= '0' && name[2] <= '7' && !name[3] && name[2] != '4' &&
        name[2] != '5')
        return ref(REG_DR, (unsigned)(name[2] - '0'), mode == 64 ? 64 : 32, 0, 1);
    return ref(REG_NONE, 0, 0, 0, 0);
}

static uint64_t mask(unsigned bits)
{
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}
static uint64_t x86_value(const xxdebug_x86_regs *regs, register_ref r)
{
    uint64_t value = r.kind == REG_GPR     ? regs->gpr[r.index]
                     : r.kind == REG_IP    ? regs->ip
                     : r.kind == REG_FLAGS ? regs->flags
                     : r.kind == REG_SEG   ? regs->seg[r.index]
                     : r.kind == REG_BASE  ? regs->seg_base[r.index]
                     : r.kind == REG_DR    ? regs->dr[r.index]
                     : r.kind == REG_MODE  ? regs->mode
                                           : regs->pc;
    return (value >> r.shift) & mask(r.bits);
}
static uint64_t arm_value(const xxdebug_arm64_regs *regs, register_ref r)
{
    uint64_t value = r.kind == REG_ARM_X      ? regs->x[r.index]
                     : r.kind == REG_ARM_SP   ? regs->sp
                     : r.kind == REG_ARM_PC   ? regs->pc
                     : r.kind == REG_ARM_CPSR ? regs->cpsr
                     : r.kind == REG_ARM_FPSR ? regs->fpsr
                     : r.kind == REG_ARM_FPCR ? regs->fpcr
                     : r.kind == REG_MODE     ? regs->mode
                                              : 0;
    return value & mask(r.bits);
}
/* Read-only navigation accepts a register and at most one unsigned displacement.
 * Keep write, breakpoint, and file commands on their numeric-only paths. */
int cxdebugger_console_address(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, const char *text, uint64_t *address)
{
    if (number(text, address)) return 1;
    char name[16];
    size_t len = strcspn(text, "+-");
    if (!len || len >= sizeof(name) || !isalpha((unsigned char)text[0])) return 0;
    for (size_t i = 1; i < len; ++i) if (!isalnum((unsigned char)text[i]) && text[i] != '.') return 0;
    memcpy(name, text, len);
    name[len] = 0;
    uint64_t offset = 0;
    if (text[len] && !number(text + len + 1, &offset)) return 0;

    xxwidgets_debugger_target target;
    if (xxwidgets_debugger_session_get_target(session, tid, &target) != XXWIDGETS_OK) return 0;
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&target.cpu);
    if (!profile) return 0;
    if (strchr(name, '.') && target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_CIL32 && target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_CIL64) return 0;
    unsigned width = (unsigned)profile->address_size;
    uint64_t base;
    if (equal(name, "PC")) base = target.pc;
    else if (equal(name, "SP")) base = target.sp;
    else {
        xxdebug_mode mode;
        if (xxdebug_get_mode(debugger, tid, &mode) != XXDEBUG_OK) return 0;
        register_ref r = resolve_register(debugger, mode, name);
        if (mode == XXDEBUG_MODE_IA64 && r.kind == REG_PC) base = target.pc;
        else if (mode == XXDEBUG_MODE_IA64 && r.kind == REG_IA64_BR) base = target.cpu.regs.ia64.br[r.index];
        else if (ppc_arch(mode) && r.kind == REG_PPC_LR) base = target.cpu.regs.ppc.lr;
        else if (ppc_arch(mode) && r.kind == REG_PPC_CTR) base = target.cpu.regs.ppc.ctr;
        else if (mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64) {
            xxdebug_cil_slot slot;
            xxdebug_cil_value value;
            unsigned index;
            const char *suffix;
            if (equal(name, "METHOD")) base = target.cpu.regs.cil.method_base;
            else {
                if (!cil_slot(name, &slot, &index, &suffix) || xxdebug_read_cil_value(debugger, 0, slot, index, &value) != XXDEBUG_OK ||
                    (*suffix && !equal(suffix, cil_type(value.kind))) ||
                    (value.kind != XXDEBUG_CIL_I4 && value.kind != XXDEBUG_CIL_I8 && value.kind != XXDEBUG_CIL_NATIVE)) return 0;
                base = value.bits;
            }
        }
        else if (mode == XXDEBUG_MODE_DALVIK) {
            xxdebug_dex_frame frame;
            uint32_t word;
            if (r.kind != REG_GPR || xxdebug_get_dex_frame(debugger, 0, &frame, r.index, &word, 1) != XXDEBUG_OK || r.index >= frame.register_count) return 0;
            base = word;
        }
        else if (mode == XXDEBUG_MODE_SPARC32 || mode == XXDEBUG_MODE_SPARC64) {
            if (equal(name, "NPC")) base = target.cpu.regs.sparc.npc;
            else if (!xxwidgets_debugger_read_gpr(&target.cpu, name, NULL, &base)) return 0;
        }
        else if (cpm_arch(mode) || riscv_arch(mode) || ppc_arch(mode) || mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809 ||
                 mode == XXDEBUG_MODE_MOS6502 || mode == XXDEBUG_MODE_SPU || mode == XXDEBUG_MODE_IA64) {
            if (!xxwidgets_debugger_read_gpr(&target.cpu, name, NULL, &base)) return 0;
        } else if (mode == XXDEBUG_MODE_M68K && target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_M68K) {
            if (r.kind == REG_M68K_A) base = target.cpu.regs.m68k.a[r.index];
            else if (r.kind == REG_M68K_D) base = target.cpu.regs.m68k.d[r.index];
            else if (r.kind == REG_M68K_USP) base = target.cpu.regs.m68k.usp;
            else if (r.kind == REG_M68K_SSP) base = target.cpu.regs.m68k.ssp;
            else return 0;
        } else if (mips_arch(mode)) {
            if (r.kind != REG_GPR || target.cpu.arch != mips_arch(mode)) return 0;
            base = target.cpu.regs.mips.gpr[r.index];
        } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
            if (r.kind != REG_ARM_R || target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_ARM32) return 0;
            base = target.cpu.regs.arm32.r[r.index];
        } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
            xxdebug_arm64_regs regs;
            if (r.kind != REG_ARM_X || r.bits != 64 || xxdebug_get_arm64_regs(debugger, tid, &regs) != XXDEBUG_OK) return 0;
            base = arm_value(&regs, r);
        } else {
            xxdebug_x86_regs regs;
            if ((mode != 32 && mode != 64) || (r.kind != REG_GPR && r.kind != REG_IP) || r.bits != (unsigned)mode ||
                xxdebug_get_regs(debugger, tid, &regs) != XXDEBUG_OK) return 0;
            base = x86_value(&regs, r);
        }
    }
    /* Real-mode PC/SP are already linearized and can exceed 16 bits. */
    uint64_t limit = width == 4 ? UINT32_MAX : width == 2 && target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_16 ? UINT16_MAX : UINT64_MAX;
    if (base > limit || (text[len] == '-' ? offset > base : offset > limit - base)) return 0;
    *address = text[len] == '-' ? base - offset : base + offset;
    return 1;
}

static unsigned number_format(const char *text)
{
    _Static_assert(sizeof(cx_number_formats) / sizeof(*cx_number_formats) == XXNUM_COUNT + 1, "Missing console format");
    for (unsigned i = 0; i < XXNUM_COUNT; ++i)
        if (equal(text, cx_number_formats[i])) return i;
    return XXNUM_COUNT;
}

static void print_scalar(const char *name, uint64_t value, unsigned bits, unsigned format)
{
    char raw[19], display[XXNUM_TEXT_SIZE];
    if (!bits || bits > 64) return;
    snprintf(raw, sizeof(raw), "0x%0*" PRIX64, (int)((bits + 3) / 4), value);
    printf("%s = %s\n", name, xxwidgets_debug_number_bits(raw, format, bits, display));
}

static int nibble(unsigned char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}
static int vector_value(const char *text, unsigned char value[16])
{
    size_t length;
    if (text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return 0;
    text += 2;
    length = strlen(text);
    if (!length || length > 32) return 0;
    memset(value, 0, 16);
    for (size_t i = 0; i < length; ++i) {
        int digit = nibble((unsigned char)text[length - i - 1]);
        if (digit < 0) return 0;
        value[i / 2] |= (unsigned char)(digit << (4 * (i % 2)));
    }
    return 1;
}

static void print_vector(const char *name, const uint8_t bytes[16], unsigned format)
{
    char raw[35] = "0x", display[XXNUM_TEXT_SIZE];
    for (unsigned i = 0; i < 16; ++i) snprintf(raw + 2 + i * 2, 3, "%02X", (unsigned)bytes[15 - i]);
    printf("%s = %s\n", name, xxwidgets_debug_number(raw, format, display));
}

static void cil_register(xxdebug *debugger, size_t depth, const xxdebug_cil_frame *frame, const char *name, const char *input, unsigned format)
{
    if (depth && input) {
        error("Suspended frames are read-only.");
        return;
    }
    xxdebug_cil_slot slot;
    unsigned index, bits = frame->pointer_size * 8;
    const char *suffix;
    xxdebug_cil_value value;
    if (!cil_slot(name, &slot, &index, &suffix)) {
        const char *fields[] = {"PC", "SP", "METHOD", "TOKEN", "ARGS", "LOCALS", "DEPTH"};
        uint64_t values[] = {frame->pc, frame->sp, frame->method_base, frame->token, frame->arguments, frame->locals, frame->values};
        for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
            if (!equal(name, fields[i])) continue;
            if (input) error("This register is read-only.");
            else print_scalar(name, values[i], i < 3 ? bits : 32, format);
            return;
        }
        error("Use A0 for an argument, L0 for a local or S0 for an evaluation stack value.");
        return;
    }
    if (!report(debugger, "read CIL slot", xxdebug_read_cil_value(debugger, depth, slot, index, &value))) return;
    if (*suffix && !equal(suffix, cil_type(value.kind))) {
        error("The type suffix does not match the current CIL slot.");
        return;
    }
    if (value.kind != XXDEBUG_CIL_NATIVE) bits = value.kind == XXDEBUG_CIL_I8 || value.kind == XXDEBUG_CIL_F ? 64 : 32;
    if (input) {
        if (value.kind != XXDEBUG_CIL_I4 && value.kind != XXDEBUG_CIL_I8 && value.kind != XXDEBUG_CIL_NATIVE && value.kind != XXDEBUG_CIL_F) {
            error("Only initialized numeric CIL slots can be changed.");
            return;
        }
        if (!number(input, &value.bits) || value.bits > mask(bits)) {
            error("Invalid value for this CIL slot width.");
            return;
        }
        if (!report(debugger, "write CIL slot", xxdebug_write_cil_value(debugger, slot, index, value)) ||
            !report(debugger, "read CIL slot", xxdebug_read_cil_value(debugger, depth, slot, index, &value))) return;
    }
    char label[24];
    snprintf(label, sizeof(label), "%c%u%s", "ALS"[slot], index, cil_type(value.kind));
    if (value.kind == XXDEBUG_CIL_BYREF || value.kind == XXDEBUG_CIL_VOID)
        printf("%s = %s\n", label, value.kind == XXDEBUG_CIL_BYREF ? "<managed reference>" : "<uninitialized>");
    else print_scalar(label, value.bits, bits, format);
}

/* The pane also exposes named status fields without a standalone backend
 * register. Keep the CPU's native register names and aliases authoritative. */
static int print_status_field(const xxwidgets_debugger_session *session, uint64_t tid, const char *name, unsigned format)
{
    xxwidgets_debugger_target target;
    xxwidgets_debugger_register_rows rows;
    if (!session || xxwidgets_debugger_session_get_target(session, tid, &target) != XXWIDGETS_OK ||
        xxwidgets_debugger_format_registers(&target.cpu, &rows) != XXWIDGETS_OK) return 0;
    for (size_t i = 0; i < rows.count; ++i) {
        xxwidgets_debugger_register_info info;
        if (!equal(rows.names[i], name)) continue;
        if (!xxwidgets_debugger_describe_register(target.cpu.arch, &rows.rows[i], &info) ||
            info.kind != XXWIDGETS_REG_FIELD || !info.available) return 0;
        print_scalar(name, strtoull(rows.values[i], NULL, 16), info.bits, format);
        return 1;
    }
    return 0;
}

/* SPARC registers are exposed as a read-only snapshot. Keep the same
 * register order and raw floating-point word widths as the panes. */
static void sparc_registers(const xxwidgets_debugger_session *session, uint64_t tid, const char *name, unsigned format)
{
    xxwidgets_debugger_target target;
    xxwidgets_debugger_register_rows rows;
    xxwidgets_debugger_gpr gpr;
    if (!session || xxwidgets_debugger_session_get_target(session, tid, &target) != XXWIDGETS_OK ||
        xxwidgets_debugger_format_registers(&target.cpu, &rows) != XXWIDGETS_OK) {
        error("Cannot read SPARC registers.");
        return;
    }
    const char *key = name && xxwidgets_debugger_describe_gpr(target.cpu.arch, name, &gpr) ? gpr.row_name : name;
    for (size_t i = 0; i < rows.count; ++i) {
        if (key && !equal(key, rows.names[i])) continue;
        unsigned bits = (unsigned)strlen(rows.values[i]) * 4;
        xxwidgets_debugger_register_info info;
        if (xxwidgets_debugger_describe_register(target.cpu.arch, &rows.rows[i], &info) && info.kind == XXWIDGETS_REG_FIELD)
            bits = info.bits;
        print_scalar(name ? name : rows.names[i], strtoull(rows.values[i], NULL, 16), bits, format);
        if (key) return;
    }
    if (key) error("Unknown or unavailable register for the current target mode.");
}

static void session_register_command(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid,
                                     const char *name, const char *input, unsigned format)
{
    xxdebug_mode mode;
    uint64_t value = 0;
    if (!report(debugger, "register mode", xxdebug_get_mode(debugger, tid, &mode))) return;
    if (mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64) {
        xxdebug_cil_frame frame;
        if (report(debugger, "read frame", xxdebug_get_cil_frame(debugger, 0, &frame))) cil_register(debugger, 0, &frame, name, input, format);
        return;
    }
    if (mode == XXDEBUG_MODE_SPARC32 || mode == XXDEBUG_MODE_SPARC64) {
        if (input) error("This register is read-only.");
        else sparc_registers(session, tid, name, format);
        return;
    }
    register_ref r = resolve_register(debugger, mode, name);
    if (r.kind == REG_NONE) {
        if (!input && print_status_field(session, tid, name, format)) return;
        error("Unknown or unavailable register for the current target mode.");
        return;
    }
    if (input && !r.writable) {
        error("This register is read-only.");
        return;
    }
    if (r.kind == REG_XMM) {
        uint8_t fx[512];
        if (report(debugger, "read XMM registers", xxdebug_get_x86_fxsave(debugger, tid, fx)))
            print_vector(name, fx + 160 + 16 * r.index, format);
        return;
    }
    if (input && r.kind != REG_SPU_V && r.kind != REG_ARM_V && (!number(input, &value) || value > mask(r.bits))) {
        error("Invalid register value or value exceeds the register width.");
        return;
    }
    if (mode == XXDEBUG_MODE_DALVIK) {
        xxdebug_dex_frame frame;
        uint32_t word = 0;
        if (input && !report(debugger, "write register", xxdebug_set_dex_register(debugger, r.index, (uint32_t)value))) return;
        if (!report(debugger, "read register", xxdebug_get_dex_frame(debugger, 0, &frame, r.index, &word, 1))) return;
        if (r.kind == REG_GPR && r.index >= frame.register_count) {
            error("Register outside the current Dalvik frame.");
            return;
        }
        print_scalar(name, r.kind == REG_PC ? frame.pc : r.kind == REG_DERIVED_SP ? frame.sp : r.kind == REG_MODE ? mode : word, 32, format);
        return;
    }
    if (mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809) {
        xxdebug_m680x_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_m680x_regs(debugger, tid, &regs))) return;
        if (input) {
            if (r.kind == REG_PC) regs.pc = (uint16_t)value;
            else if (r.kind == REG_FLAGS) regs.cc = (uint8_t)value;
            else if (r.kind == REG_STATUS_BIT) regs.cc = (uint8_t)((regs.cc & ~(1u << r.shift)) | (value << r.shift));
            else switch (r.index) {
                case 0: regs.x = (uint16_t)value; break;
                case 1: regs.s = (uint16_t)value; break;
                case 2: regs.a = (uint8_t)value; break;
                case 3: regs.b = (uint8_t)value; break;
                case 4: regs.y = (uint16_t)value; break;
                case 5: regs.u = (uint16_t)value; break;
                case 6: regs.a = (uint8_t)(value >> 8); regs.b = (uint8_t)value; break;
                case 7: regs.dp = (uint8_t)value; break;
                default: return;
            }
            if (!report(debugger, "write register", xxdebug_set_m680x_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_m680x_regs(debugger, tid, &regs))) return;
        }
        uint16_t fields[] = {regs.x, regs.s, regs.a, regs.b, regs.y, regs.u, (uint16_t)(regs.a << 8 | regs.b), regs.dp};
        uint64_t current = r.kind == REG_MODE ? mode : r.kind == REG_PC ? regs.pc :
                           r.kind == REG_DERIVED_SP ? (uint16_t)(regs.s + (mode == XXDEBUG_MODE_MC6800)) :
                           r.kind == REG_FLAGS ? regs.cc : r.kind == REG_STATUS_BIT ? (regs.cc >> r.shift) & 1u : fields[r.index];
        print_scalar(name, current, r.bits, format);
        return;
    }
    if (mode == XXDEBUG_MODE_MOS6502) {
        xxdebug_mos6502_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_mos6502_regs(debugger, tid, &regs))) return;
        uint8_t *fields[] = {&regs.a, &regs.x, &regs.y, &regs.s};
        if (input) {
            if (r.kind == REG_PC) regs.pc = (uint16_t)value;
            else if (r.kind == REG_FLAGS) regs.p = (uint8_t)value;
            else if (r.kind == REG_STATUS_BIT) regs.p = (uint8_t)((regs.p & ~(1u << r.shift)) | (value << r.shift));
            else *fields[r.index] = (uint8_t)value;
            if (!report(debugger, "write register", xxdebug_set_mos6502_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_mos6502_regs(debugger, tid, &regs))) return;
        }
        uint64_t current = r.kind == REG_MODE ? mode : r.kind == REG_PC ? regs.pc :
                           r.kind == REG_DERIVED_SP ? 0x100u | (uint8_t)(regs.s + 1u) :
                           r.kind == REG_FLAGS ? regs.p : r.kind == REG_STATUS_BIT ? (regs.p >> r.shift) & 1u : *fields[r.index];
        print_scalar(name, current, r.bits, format);
        return;
    }
    if (mode == XXDEBUG_MODE_SPU) {
        xxdebug_spu_regs regs;
        uint8_t bytes[16];
        if (!report(debugger, "read registers", xxdebug_get_spu_regs(debugger, tid, &regs))) return;
        uint8_t *v = regs.gpr[r.index];
        if (input) {
            if (r.kind == REG_SPU_V) {
                if (!vector_value(input, bytes)) {
                    error("Expected a hexadecimal vector of up to 128 bits.");
                    return;
                }
                for (unsigned j = 0; j < 16; ++j) v[j] = bytes[15 - j];
            } else if (r.kind == REG_PC) regs.pc = (uint32_t)value;
            else for (unsigned j = 0; j < 4; ++j) v[j] = (uint8_t)(value >> (24 - j * 8));
            if (!report(debugger, "write register", xxdebug_set_spu_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_spu_regs(debugger, tid, &regs))) return;
        }
        if (r.kind == REG_SPU_V) {
            for (unsigned j = 0; j < 16; ++j) bytes[j] = v[15 - j];
            print_vector(name, bytes, format);
        } else {
            uint32_t word = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
            print_scalar(name, r.kind == REG_MODE ? mode : r.kind == REG_PC ? regs.pc :
                         r.kind == REG_SPU_STOP ? regs.stop_code : word, r.bits, format);
        }
        return;
    }
    if (mode == XXDEBUG_MODE_IA64) {
        xxdebug_ia64_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_ia64_regs(debugger, tid, &regs))) return;
        if (r.kind == REG_MODE || r.kind == REG_IA64_SOF || r.kind == REG_IA64_SOL) {
            print_scalar(name, r.kind == REG_MODE ? mode : r.kind == REG_IA64_SOF ? regs.sof : regs.sol, r.bits, format);
            return;
        }
        if (r.kind == REG_GPR && r.index >= 32u + regs.sof) {
            error("Register is outside the current IA-64 stack frame.");
            return;
        }
        uint64_t *field = r.kind == REG_PC ? &regs.ip : r.kind == REG_IA64_PR ? &regs.predicates :
                          r.kind == REG_IA64_PFS ? &regs.pfs : r.kind == REG_IA64_BR ? &regs.br[r.index] : &regs.gr[r.index];
        if (input) {
            *field = value;
            if (!report(debugger, "write register", xxdebug_set_ia64_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_ia64_regs(debugger, tid, &regs))) return;
            if (*field != value) error("Register write did not persist.");
        }
        print_scalar(name, *field, 64, format);
        return;
    }
    if (riscv_arch(mode)) {
        xxdebug_riscv_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_riscv_regs(debugger, tid, &regs))) return;
        if (r.kind == REG_MODE) { print_scalar(name, mode, r.bits, format); return; }
        uint64_t *field = r.kind == REG_PC ? &regs.pc : r.kind == REG_RISCV_F ? &regs.f[r.index] : &regs.x[r.index];
        if (input) {
            if (r.kind == REG_RISCV_FCSR) {
                uint32_t field_mask = (uint32_t)mask(r.bits) << r.shift;
                regs.fcsr = (regs.fcsr & ~field_mask) | ((uint32_t)value << r.shift);
            } else *field = value;
            if (!report(debugger, "write register", xxdebug_set_riscv_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_riscv_regs(debugger, tid, &regs))) return;
        }
        uint64_t actual = r.kind == REG_RISCV_FCSR ? (regs.fcsr >> r.shift) & mask(r.bits) : *field;
        if (input && actual != value) error("Register write did not persist.");
        print_scalar(name, actual, r.bits, format);
        return;
    }
    if (ppc_arch(mode)) {
        xxdebug_ppc_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_ppc_regs(debugger, tid, &regs))) return;
        if (r.kind == REG_MODE) { print_scalar(name, mode, r.bits, format); return; }
        uint64_t *field = r.kind == REG_PC ? &regs.pc : r.kind == REG_PPC_LR ? &regs.lr :
                          r.kind == REG_PPC_CTR ? &regs.ctr : &regs.gpr[r.index];
        if (input) {
            if (r.kind == REG_PPC_CR) regs.cr = (uint32_t)value;
            else if (r.kind == REG_PPC_XER) regs.xer = (uint32_t)value;
            else *field = value;
            if (!report(debugger, "write register", xxdebug_set_ppc_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_ppc_regs(debugger, tid, &regs))) return;
        }
        uint64_t actual = r.kind == REG_PPC_CR ? regs.cr : r.kind == REG_PPC_XER ? regs.xer : *field;
        if (input && actual != value) error("Register write did not persist.");
        print_scalar(name, actual, r.bits, format);
        return;
    }
    if (cpm_arch(mode)) {
        xxdebug_z80_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_z80_regs(debugger, tid, &regs))) return;
        if (r.kind == REG_MODE) { print_scalar(name, mode, r.bits, format); return; }
        uint16_t af = (uint16_t)((regs.a << 8) | regs.f);
        uint16_t *pairs[] = {&af, &regs.bc, &regs.de, &regs.hl, &regs.sp, &regs.ix, &regs.iy};
        uint16_t *field = r.kind == REG_PC ? &regs.pc : pairs[r.index];
        if (input) {
            *field = (uint16_t)((*field & ~(mask(r.bits) << r.shift)) | (value << r.shift));
            regs.a = (uint8_t)(af >> 8);
            regs.f = (uint8_t)af;
            if (!report(debugger, "write register", xxdebug_set_z80_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_z80_regs(debugger, tid, &regs))) return;
            af = (uint16_t)((regs.a << 8) | regs.f);
            if (((*field >> r.shift) & mask(r.bits)) != value) error("Register write did not persist.");
        }
        print_scalar(name, (*field >> r.shift) & mask(r.bits), r.bits, format);
        return;
    }
    if (mode == XXDEBUG_MODE_M68K) {
        xxdebug_m68k_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_m68k_regs(debugger, tid, &regs))) return;
        uint32_t *field = r.kind == REG_M68K_A ? &regs.a[r.index] : r.kind == REG_M68K_D ? &regs.d[r.index] : &regs.pc;
        if (input) {
            if (r.kind == REG_PC && (value & 1u)) { error("MC68000 PC must be even."); return; }
            *field = (uint32_t)value;
            if (!report(debugger, "write register", xxdebug_set_m68k_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_m68k_regs(debugger, tid, &regs))) return;
            if (*field != value) error("Register write did not persist.");
        }
        print_scalar(name, r.kind == REG_MODE ? mode : r.kind == REG_M68K_SR ? regs.sr : r.kind == REG_M68K_USP ? regs.usp :
                             r.kind == REG_M68K_SSP ? regs.ssp : *field, r.bits, format);
    } else if (mips_arch(mode) == XXWIDGETS_DEBUGGER_ARCH_MIPS32) {
        xxdebug_mips_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_mips_regs(debugger, tid, &regs))) return;
        uint32_t *field = r.kind == REG_PC ? &regs.pc : r.kind == REG_MIPS_HI ? &regs.hi : r.kind == REG_MIPS_LO ? &regs.lo : &regs.gpr[r.index];
        if (input) {
            if (r.kind == REG_PC && (value & 3u)) { error("MIPS PC must be four-byte aligned."); return; }
            *field = (uint32_t)value;
            if (!report(debugger, "write register", xxdebug_set_mips_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_mips_regs(debugger, tid, &regs))) return;
            if (*field != value) error("Register write did not persist.");
        }
        print_scalar(name, r.kind == REG_MODE ? mode : *field, r.bits, format);
    } else if (mips_arch(mode) == XXWIDGETS_DEBUGGER_ARCH_MIPS64) {
        xxdebug_mips64_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_mips64_regs(debugger, tid, &regs))) return;
        uint64_t *field = r.kind == REG_PC ? &regs.pc : r.kind == REG_MIPS_HI ? &regs.hi : r.kind == REG_MIPS_LO ? &regs.lo : &regs.gpr[r.index];
        if (input) {
            if (r.kind == REG_PC && (value & 3u)) { error("MIPS PC must be four-byte aligned."); return; }
            *field = (uint64_t)value;
            if (!report(debugger, "write register", xxdebug_set_mips64_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_mips64_regs(debugger, tid, &regs))) return;
            if (*field != value) error("Register write did not persist.");
        }
        print_scalar(name, r.kind == REG_MODE ? mode : *field, r.bits, format);
    } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        xxdebug_arm32_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_arm32_regs(debugger, tid, &regs))) return;
        if (input) {
            regs.r[r.index] = (uint32_t)value;
            if (!report(debugger, "write register", xxdebug_set_arm32_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_arm32_regs(debugger, tid, &regs))) return;
            if (regs.r[r.index] != value) error("Backend did not retain the requested register value; actual value follows.");
        }
        print_scalar(name, r.kind == REG_MODE ? regs.mode : r.kind == REG_ARM_CPSR ? regs.cpsr : regs.r[r.index], 32, format);
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        xxdebug_arm64_regs regs;
        unsigned char vector[16];
        if (input && r.kind == REG_ARM_V && !vector_value(input, vector)) {
            error("A vector value must be 0x followed by 1 to 32 hexadecimal digits.");
            return;
        }
        if (input && r.kind == REG_ARM_PC && (value & 3)) {
            error("ARM64 PC must be four-byte aligned.");
            return;
        }
        if (!report(debugger, "read registers", xxdebug_get_arm64_regs(debugger, tid, &regs))) return;
        if (input) {
            switch (r.kind) {
                case REG_ARM_X: regs.x[r.index] = value; break;
                case REG_ARM_SP: regs.sp = value; break;
                case REG_ARM_PC: regs.pc = value; break;
                case REG_ARM_CPSR: regs.cpsr = (uint32_t)value; break;
                case REG_ARM_FPSR: regs.fpsr = (uint32_t)value; break;
                case REG_ARM_FPCR: regs.fpcr = (uint32_t)value; break;
                case REG_ARM_V: memcpy(regs.v[r.index], vector, 16); break;
                default: return;
            }
            if (!report(debugger, "set register", xxdebug_set_arm64_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_arm64_regs(debugger, tid, &regs)))
                return;
            if ((r.kind == REG_ARM_V && memcmp(regs.v[r.index], vector, 16)) || (r.kind != REG_ARM_V && arm_value(&regs, r) != value))
                error("Backend did not retain the requested register value; actual value follows.");
        }
        if (r.kind == REG_ARM_V) print_vector(name, regs.v[r.index], format);
        else print_scalar(name, arm_value(&regs, r), r.bits, format);
    } else {
        const xxdebug_backend *backend = xxdebug_get_backend(debugger);
        xxdebug_x86_regs regs;
        if (r.kind == REG_DR && !(backend->caps & XXDEBUG_CAP_DEBUG_REGS)) {
            error("Debug-register access is unsupported by this backend.");
            return;
        }
        if (input && r.kind == REG_SEG && !(backend == xxdebug_backend_emul() && mode == 16)) {
            error("Segment writes are unsupported by this backend/mode (available for real-mode emulation).");
            return;
        }
        if (!report(debugger, "read registers", xxdebug_get_regs(debugger, tid, &regs))) return;
        if (input) {
            if (r.kind == REG_SEG) regs.seg[r.index] = (uint16_t)value;
            else {
                uint64_t *destination = r.kind == REG_GPR ? &regs.gpr[r.index] : r.kind == REG_IP ? &regs.ip : r.kind == REG_FLAGS ? &regs.flags : &regs.dr[r.index];
                uint64_t field_mask = mask(r.bits) << r.shift;
                /* x86-64 32-bit GPR/IP writes zero the upper half; byte/word
                 * aliases preserve other bits. Flag aliases preserve them. */
                if (r.bits == 32 && mode == 64 && (r.kind == REG_GPR || r.kind == REG_IP)) *destination = value;
                else *destination = (*destination & ~field_mask) | (value << r.shift);
            }
            if (!report(debugger, "set register", xxdebug_set_regs(debugger, tid, &regs)) ||
                !report(debugger, "read back register", xxdebug_get_regs(debugger, tid, &regs)))
                return;
            if (x86_value(&regs, r) != value) error("Backend did not retain the requested register value; actual value follows.");
        }
        print_scalar(name, x86_value(&regs, r), r.bits, format);
    }
}

static void register_command(xxdebug *debugger, uint64_t tid, const char *name, const char *input, unsigned format)
{
    session_register_command(debugger, NULL, tid, name, input, format);
}

static void all_registers(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, unsigned format, size_t depth, int frame_only)
{
    xxdebug_mode mode;
    if (!report(debugger, "register mode", xxdebug_get_mode(debugger, tid, &mode))) return;
    if (mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64) {
        xxdebug_cil_frame frame;
        if (!report(debugger, "read frame", xxdebug_get_cil_frame(debugger, depth, &frame))) return;
        const char *fields[] = {"PC", "SP", "METHOD", "TOKEN", "ARGS", "LOCALS", "DEPTH"};
        size_t counts[] = {frame.arguments, frame.locals, frame.values};
        for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) cil_register(debugger, depth, &frame, fields[i], NULL, format);
        for (unsigned g = 0; g < 3; ++g) {
            for (size_t index = 0; index < counts[g]; ++index) {
                char name[24];
                snprintf(name, sizeof(name), "%c%zu", "ALS"[g], index);
                cil_register(debugger, depth, &frame, name, NULL, format);
            }
        }
        return;
    }
    if (mode == XXDEBUG_MODE_DALVIK) {
        xxdebug_dex_frame frame;
        uint32_t words[128];
        if (!report(debugger, "read frame", xxdebug_get_dex_frame(debugger, depth, &frame, 0, NULL, 0))) return;
        print_scalar("PC", frame.pc, 32, format);
        print_scalar("SP", frame.sp, 32, format);
        for (unsigned first = 0; first < frame.register_count; first += 128) {
            if (!report(debugger, "read registers", xxdebug_get_dex_frame(debugger, depth, &frame, first, words, 128))) return;
            for (unsigned i = 0; i < 128 && first + i < frame.register_count; ++i) {
                char name[12];
                snprintf(name, sizeof(name), "V%u", first + i);
                print_scalar(name, words[i], 32, format);
            }
        }
        return;
    }
    if (frame_only) {
        error("regs frame requires Dalvik or CIL. Use regs all for the current thread.");
        return;
    }
    if (mode == XXDEBUG_MODE_SPARC32 || mode == XXDEBUG_MODE_SPARC64) {
        sparc_registers(session, tid, NULL, format);
        return;
    }
    if (mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809) {
        const char *names[] = {"PC","SP","S","A","B","X","CC","H","I","N","Z","V","C","MODE","D","Y","U","DP","E","F"};
        for (size_t i = 0; i < (mode == XXDEBUG_MODE_MC6800 ? 14u : sizeof(names) / sizeof(*names)); ++i)
            register_command(debugger, tid, names[i], NULL, format);
        return;
    }
    if (mode == XXDEBUG_MODE_MOS6502) {
        const char *names[] = {"PC","SP","S","A","X","Y","P","N","V","D","I","Z","C","MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) register_command(debugger, tid, names[i], NULL, format);
        return;
    }
    if (mode == XXDEBUG_MODE_SPU) {
        xxdebug_spu_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_spu_regs(debugger, tid, &regs))) return;
        const char *names[] = {"PC", "SP", "LR", "STOP", "MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) register_command(debugger, tid, names[i], NULL, format);
        for (unsigned i = 0; i < 128; ++i) {
            char name[8];
            uint8_t bytes[16];
            snprintf(name, sizeof(name), "V%u", i);
            for (unsigned j = 0; j < 16; ++j) bytes[j] = regs.gpr[i][15 - j];
            print_vector(name, bytes, format);
        }
        return;
    }
    if (mode == XXDEBUG_MODE_IA64) {
        xxdebug_ia64_regs regs;
        if (!report(debugger, "read registers", xxdebug_get_ia64_regs(debugger, tid, &regs))) return;
        const char *names[] = {"IP", "PR", "PFS", "SOF", "SOL", "MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) register_command(debugger, tid, names[i], NULL, format);
        for (unsigned i = 0; i < 8; ++i) {
            char name[] = {'B', (char)('0' + i), 0};
            print_scalar(name, regs.br[i], 64, format);
        }
        for (unsigned i = 0; i < 32u + regs.sof && i < 128u; ++i) {
            char name[8];
            snprintf(name, sizeof(name), "R%u", i);
            print_scalar(name, regs.gr[i], 64, format);
        }
        return;
    }
    if (riscv_arch(mode)) {
        for (unsigned i = 0; i < 32; ++i) {
            char name[4];
            snprintf(name, sizeof(name), "X%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
        register_command(debugger, tid, "PC", NULL, format);
        register_command(debugger, tid, "FCSR", NULL, format);
        for (unsigned i = 0; i < 32; ++i) {
            char name[4];
            snprintf(name, sizeof(name), "F%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
        return;
    }
    if (ppc_arch(mode)) {
        for (unsigned i = 0; i < 32; ++i) {
            char name[4];
            snprintf(name, sizeof(name), "R%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
        const char *names[] = {"PC", "LR", "CTR", "CR", "XER", "MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) register_command(debugger, tid, names[i], NULL, format);
        return;
    }
    if (cpm_arch(mode)) {
        const char *names[] = {"PC","SP","AF","A","F","BC","B","C","DE","D","E","HL","H","L","MODE","IX","IY"};
        size_t count = sizeof(names) / sizeof(*names) - (mode == XXDEBUG_MODE_Z80 ? 0u : 2u);
        for (size_t i = 0; i < count; ++i) register_command(debugger, tid, names[i], NULL, format);
        return;
    }
    if (mode == XXDEBUG_MODE_M68K) {
        const char *names[] = {"D0","D1","D2","D3","D4","D5","D6","D7","A0","A1","A2","A3","A4","A5","A6","A7","PC","SR","USP","SSP","MODE"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) register_command(debugger, tid, names[i], NULL, format);
    } else if (mips_arch(mode)) {
        for (unsigned i = 0; i < 32; ++i) register_command(debugger, tid, xxwidgets_debugger_mips_gpr_name(mips_arch(mode), i), NULL, format);
        const char *names[] = {"PC", "HI", "LO", "MODE"};
        for (unsigned i = 0; i < 4; ++i) register_command(debugger, tid, names[i], NULL, format);
    } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        for (unsigned i = 0; i < 13; ++i) {
            char name[8];
            snprintf(name, sizeof(name), "R%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
        const char *names[] = {"SP", "LR", "PC", "CPSR", "MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) register_command(debugger, tid, names[i], NULL, format);
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        for (unsigned i = 0; i < 31; ++i) {
            char name[12];
            snprintf(name, sizeof(name), "X%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
        const char *names[] = {"SP", "PC", "CPSR", "FPSR", "FPCR", "MODE"};
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) register_command(debugger, tid, names[i], NULL, format);
        for (unsigned i = 0; i < 32; ++i) {
            char name[12];
            snprintf(name, sizeof(name), "V%u", i);
            register_command(debugger, tid, name, NULL, format);
        }
    } else {
        static const char *const names[3][16] = {{"AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI"},
                                                 {"EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"},
                                                 {"RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI", "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"}};
        unsigned row = mode == 64 ? 2 : mode == 32 ? 1 : 0;
        for (unsigned i = 0; i < (mode == 64 ? 16u : 8u); ++i) register_command(debugger, tid, names[row][i], NULL, format);
        register_command(debugger, tid, mode == 64 ? "RIP" : mode == 32 ? "EIP" : "IP", NULL, format);
        register_command(debugger, tid, mode == 64 ? "RFLAGS" : mode == 32 ? "EFLAGS" : "FLAGS", NULL, format);
        const char *extra[] = {"PC", "ES", "CS", "SS", "DS", "FS", "GS", "ES_BASE", "CS_BASE", "SS_BASE", "DS_BASE", "FS_BASE", "GS_BASE", "MODE"};
        for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) register_command(debugger, tid, extra[i], NULL, format);
        if (xxdebug_get_backend(debugger)->caps & XXDEBUG_CAP_DEBUG_REGS) {
            for (unsigned i = 0; i < 8; ++i)
                if (i != 4 && i != 5) {
                    char name[8];
                    snprintf(name, sizeof(name), "DR%u", i);
                    register_command(debugger, tid, name, NULL, format);
                }
        } else puts("Debug registers: unavailable on this backend.");
        uint8_t fx[512];
        if ((mode == 32 || mode == 64) && xxdebug_get_x86_fxsave(debugger, tid, fx) == XXDEBUG_OK) {
            for (unsigned i = 0; i < (mode == 64 ? 16u : 8u); ++i) {
                char name[16];
                snprintf(name, sizeof(name), "XMM%u", i);
                print_vector(name, fx + 160 + 16 * i, format);
            }
        }
    }
}

static int range(uint64_t address, uint64_t size, uint64_t maximum)
{
    return size && size <= maximum && address <= UINT64_MAX - (size - 1);
}

static int parse_bytes(int argc, char **argv, unsigned char *bytes, size_t *size)
{
    *size = 0;
    for (int i = 0; i < argc; ++i) {
        const char *text = argv[i];
        size_t before = *size;
        while (*text) {
            while (isspace((unsigned char)*text)) ++text;
            if (!*text) break;
            if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
            if (!*text || isspace((unsigned char)*text)) return 0;
            while (*text && !isspace((unsigned char)*text)) {
                int high = nibble((unsigned char)text[0]);
                if (high < 0 || !text[1]) return 0;
                int low = nibble((unsigned char)text[1]);
                if (low < 0 || *size == PATCH_LIMIT) return 0;
                bytes[(*size)++] = (unsigned char)((high << 4) | low);
                text += 2;
            }
        }
        if (*size == before) return 0;
    }
    return *size != 0;
}

static int read_memory(xxdebug *debugger, uint64_t address, void *data, size_t size)
{
    size_t done = 0;
    xxdebug_status status = xxdebug_read_memory(debugger, address, data, size, &done);
    if (status != XXDEBUG_OK || done != size) {
        fprintf(stderr, "Read %zu of %zu bytes at 0x%" PRIX64 ".\n", done, size, address);
        report(debugger, "read memory", status);
        return 0;
    }
    return 1;
}

static void write_memory(xxdebug *debugger, uint64_t address, const void *data, size_t size)
{
    size_t done = 0;
    xxdebug_status status = xxdebug_write_memory(debugger, address, data, size, &done);
    printf("Wrote %zu of %zu bytes at 0x%" PRIX64 ".\n", done, size, address);
    if (done != size) error("The memory patch is incomplete; bytes already written remain changed.");
    report(debugger, "write memory", status);
}

static int file_write(xx_io_device *file, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    while (size) {
        errno = 0;
        ssize_t result = xx_io_write(file, bytes, size);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0 || (size_t)result > size) return 0;
        bytes += result;
        size -= (size_t)result;
    }
    return 1;
}

static void dump_memory(xxdebug *debugger, uint64_t address, size_t size, const char *filename)
{
    unsigned char *data = malloc(size);
    if (!data) {
        error("Out of memory.");
        return;
    }
    if (!read_memory(debugger, address, data, size)) {
        free(data);
        return;
    }
    xx_io_device *file = xx_io_file_open(filename, "wbx");
    if (!file) {
        free(data);
        error("Cannot create dump file; existing files are preserved.");
        return;
    }
    int written = file_write(file, data, size), closed = xx_io_close(file);
    free(data);
    if (!written || closed) error("Dump write/close failed; the new file may be incomplete.");
    else {
        printf("Dumped %zu bytes to ", size);
        print_text(filename);
        puts(".");
    }
}

static void load_memory(xxdebug *debugger, uint64_t address, const char *filename)
{
    xx_io_device *file = xx_io_file_open(filename, "rb");
    if (!file) {
        error("Cannot open patch file.");
        return;
    }
    int64_t length = xx_io_total_size(file);
    if (length <= 0 || !range(address, (uint64_t)length, FILE_LIMIT)) {
        xx_io_close(file);
        error("Patch file must contain 1 to 16777216 bytes and fit the address range.");
        return;
    }
    unsigned char *data = malloc((size_t)length);
    if (!data) {
        xx_io_close(file);
        error("Out of memory.");
        return;
    }
    size_t done = 0;
    int failed = 0;
    while (done < (size_t)length) {
        errno = 0;
        ssize_t count = xx_io_read(file, data + done, (size_t)length - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || (size_t)count > (size_t)length - done) {
            failed = 1;
            break;
        }
        done += (size_t)count;
    }
    unsigned char extra;
    if (!failed && xx_io_read(file, &extra, 1) != 0) failed = 1;
    if (xx_io_close(file)) failed = 1;
    if (failed) error("Patch file read/close failed or the file changed; target memory is unchanged.");
    else write_memory(debugger, address, data, (size_t)length);
    free(data);
}

static int managed_frames(xxdebug *debugger, uint64_t tid, int argc, char **argv)
{
    const char *usage = "Usage: frames [N:1..128] [--filter TEXT]";
    const char *filter = NULL;
    uint64_t limit = 16;
    int arg = 1;
    if (arg < argc && number(argv[arg], &limit)) ++arg;
    if (!limit || limit > 128) return error(usage);
    if (arg < argc) {
        if (argc != arg + 2 || !equal(argv[arg], "--filter") || !*argv[arg + 1]) return error(usage);
        filter = argv[arg + 1];
    }
    xxdebug_mode mode;
    if (!report(debugger, "frames", xxdebug_get_mode(debugger, tid, &mode))) return 1;
    int dalvik = mode == XXDEBUG_MODE_DALVIK;
    if (!dalvik && mode != XXDEBUG_MODE_CIL32 && mode != XXDEBUG_MODE_CIL64)
        return error("frames requires Dalvik or CIL. Use stack for raw stack words.");
    size_t total = 1, shown = 0, matches = 0;
    for (size_t i = 0; i < total; ++i) {
        cx_managed_frame f;
        if (!report(debugger, "frames", cx_read_managed_frame(debugger, dalvik, i, &f))) return 1;
        if (!i) {
            total = f.words;
            printf("%s TID %" PRIu64 "  frames=%zu\n", mode_name(mode), tid, total);
        }
        const char *name = xxdebug_symbol_qualified_name(debugger, f.base);
        if (filter && !contains(name, filter)) continue;
        ++matches;
        if (shown >= limit) continue;
        printf("#%zu  PC=0x%08" PRIX32 "  SP=0x%08" PRIX32 "  ", i, f.pc, f.sp);
        print_text(name && *name ? name : "?");
        printf("+0x%" PRIX32, f.pc - f.base);
        if (dalvik) printf("  registers=%u\n", f.registers);
        else printf("  args=%zu locals=%zu values=%zu\n", f.arguments, f.locals, f.values);
        ++shown;
    }
    if (!matches) puts("No matching frames.");
    else if (shown < matches) printf("Showing %zu of %zu matching frames.\n", shown, matches);
    return 1;
}

static const char *console_label(cx_console_labels *labels, xxdebug *debugger, uint64_t address, int qualified)
{
    if (labels && labels->resolve) {
        const char *name = labels->resolve(labels->context, address, qualified);
        if (name && *name) return name;
    }
    return qualified ? xxdebug_symbol_qualified_name(debugger, address) : xxdebug_symbol_name(debugger, address);
}

void cxdebugger_console_append_symbol(cx_console_labels *labels, xxdebug *debugger, uint64_t address)
{
    const char *name = console_label(labels, debugger, address, 1);
    if (name && *name) {
        fputs("  ", stdout);
        print_text(name);
    }
}

static void stack_memory(cx_console_labels *labels, xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, uint64_t count, int explicit_address,
                         uint64_t address, unsigned format, int symbols)
{
    xxwidgets_debugger_target target;
    xxwidgets_status status = xxwidgets_debugger_session_get_target(session, tid, &target);
    if (status != XXWIDGETS_OK) {
        fprintf(stderr, "Stack registers: %s\n", xxwidgets_status_string(status));
        return;
    }
    size_t width = xxwidgets_debugger_arch_word_size(target.cpu.arch);
    if (!width || width > 8) {
        error("Stack width is unavailable for this architecture.");
        return;
    }
    if (!explicit_address) address = target.sp;
    /* An explicit linear address requests memory, even if it equals SS:SP. */
    int segmented = target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_16;
    size_t slots = explicit_address && segmented ? (size_t)count : xxwidgets_debugger_stack_window(&target.cpu, address, (size_t)count);
    size_t segment_slots = slots;
    /* Match the pane at the top of a known guest mapping. A short stack
     * is still useful, but never render a fraction of the last word. */
    uint64_t limit = xxwidgets_debugger_session_range_end(session, address, 0);
    if (limit > address && (limit - address) / width < slots) slots = (size_t)((limit - address) / width);
    if (slots < count) {
        if (width == 1 && !slots && !explicit_address) printf("Stack empty (SP=0x%04" PRIX64 ").\n", address);
        else if (width == 1) printf("Stack preview ends after %zu byte%s.\n", slots, slots == 1 ? "" : "s");
        else printf("Stack preview ends at the memory boundary%s after %zu word%s.\n",
                    segmented && slots == segment_slots ? " (SS:FFFF)" : "", slots, slots == 1 ? "" : "s");
        count = slots;
        if (!count) return;
    }
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&target.cpu);
    if (!range(address, count * width, STACK_LIMIT * 8) ||
        (profile && profile->address_size == 2 && address > UINT16_MAX - (count * width - 1)) || (width == 4 && address > UINT32_MAX - (count * width - 1))) {
        error("Stack address range overflows.");
        return;
    }
    unsigned char data[STACK_LIMIT * 8];
    if (!read_memory(debugger, address, data, (size_t)count * width)) return;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t value = 0;
        for (size_t j = 0; j < width; ++j) {
            size_t byte = target.big_endian ? j : width - j - 1;
            value = (value << 8) | data[(size_t)i * width + byte];
        }
        char raw[19], display[XXNUM_TEXT_SIZE];
        snprintf(raw, sizeof(raw), "0x%0*" PRIX64, (int)(width * 2), value);
        printf("0x%016" PRIX64 ": %s", address + i * width, xxwidgets_debug_number(raw, format, display));
        if (symbols) cxdebugger_console_append_symbol(labels, debugger, cxdebugger_stack_code_address(&target.cpu, value));
        putchar('\n');
    }
}

static void format_help(void)
{
    puts(
        "  FORMAT                hex (default), signed, unsigned, binary, hex8, hex16, hex32, hex64\n"
        "                        float32, float64 (low lane first)");
}

void cxdebugger_console_register_help(void)
{
    puts(
        "Registers for the selected thread\n"
        "  regs | r              Show general-purpose registers\n"
        "  reg NAME [FORMAT] | setreg NAME VALUE | regs view | regs details [FILTER] | regs all [FORMAT]\n"
        "                        Filter detailed rows by name, displayed value or description (case-insensitive).\n"
        "                        Use regs details to discover names and bit widths on the active CPU.\n"
        "  regs frame INDEX [FORMAT]  Inspect a Dalvik or CIL frame from frames (0 = current)\n"
        "                        MC68000 D0-D7, A0-A7, SP, PC and read-only SR, USP, SSP\n"
        "                        MIPS R0-R31, ABI names, PC, HI and LO. R0 is read-only.\n"
        "                        ARM32: R0-R15, SP, LR, PC and read-only CPSR\n"
        "                        Values: decimal/0x; ARM Vn: 0x plus up to 32 hex digits\n"
        "                        XMM registers are read-only when available on x86.");
    format_help();
    puts("  Examples: regs all hex16, reg rax unsigned, reg xmm0 float32");
}

void cxdebugger_console_memory_help(void)
{
    puts(
        "Memory and disassembly\n"
        "  inspect [--symbols] ADDR [N]  Show integers, text and Linux mapping details, or exactly 1..16 bytes as an integer\n"
        "  memory | x ADDR [N]   Read bytes (default 64, maximum 4096)\n"
        "  disasm | d [--symbols] [ADDR] [N]  Disassemble with optional qualified names (default PC, 8, max 64)\n"
        "  frames [N] [--filter TEXT]  Dalvik or CIL frames by method (default 16, max 128)\n"
        "  stack [--symbols] [N] [ADDR] [FORMAT]  N words at linear SP/address (default 4, max 256)\n"
        "                        --symbols appends the qualified name of each resolved pointer\n"
        "  write ADDR HEXBYTES... | fill ADDR SIZE BYTE  (max 4096 bytes)\n"
        "  inputhex HEXBYTES...  Send raw emulator input (max 4096 bytes)\n"
        "  dump ADDR SIZE FILE   Exclusive raw dump, max 16 MiB\n"
        "  load ADDR FILE        Raw memory patch, max 16 MiB\n"
        "  find START SIZE \"HEX ?? PATTERN\"  First match, max 16 MiB scan\n"
        "  symbol [--qualified] [ADDR]  Resolve PC or address, optionally including the module");
    format_help();
    puts("  inspect, x, d, symbol and stack accept PC, SP or a full-width register plus an optional offset.\n"
         "  Examples: x sp 16, d pc 4, inspect pc+4, stack 4 sp hex16");
}

void cxdebugger_console_target_help(void)
{
    puts("  status | capabilities | backends\n"
         "  processes [FILTER]    List native processes by PID, name or path");
    cxdebugger_console_register_help();
    cxdebugger_console_memory_help();
}

int cxdebugger_console_target_command(xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, int argc, char **argv)
{
    return cxdebugger_console_target_command_ex(NULL, debugger, session, tid, argc, argv);
}

int cxdebugger_console_target_command_ex(cx_console_labels *labels, xxdebug *debugger, const xxwidgets_debugger_session *session, uint64_t tid, int argc, char **argv)
{
    if (!argc || !argv) return 0;
    const char *command = argv[0];
    if (equal(command, "backends")) {
        if (argc != 1) return error("Usage: backends");
        const xxdebug_backend *backends[] = {xxdebug_backend_windows(), xxdebug_backend_linux(), xxdebug_backend_macos(), xxdebug_backend_emul()};
        for (size_t i = 0; i < sizeof(backends) / sizeof(backends[0]); ++i)
            if (backends[i]) capabilities(backends[i]);
        return 1;
    }
    if (equal(command, "processes")) {
        if (argc > 2) return error("Usage: processes [FILTER]");
        processes(argc == 2 ? argv[1] : NULL);
        return 1;
    }
    int regs_all = equal(command, "regs") && argc > 1 && equal(argv[1], "all");
    int regs_frame = equal(command, "regs") && argc > 1 && equal(argv[1], "frame");
    if (!regs_frame && !regs_all && !equal(command, "status") && !equal(command, "capabilities") && !equal(command, "reg") && !equal(command, "setreg") && !equal(command, "stack") &&
        !equal(command, "write") && !equal(command, "fill") && !equal(command, "dump") && !equal(command, "load") && !equal(command, "find") &&
        !equal(command, "frames") && !equal(command, "symbol") && !equal(command, "inputhex"))
        return 0;
    if (equal(command, "status")) {
        if (argc != 1) return error("Usage: status");
        if (!debugger) return error("No target session.");
        xxdebug_mode mode = XXDEBUG_MODE_UNKNOWN;
        if (!xxdebug_has_exited(debugger) && !xxdebug_is_running(debugger)) (void)xxdebug_get_mode(debugger, tid, &mode);
        printf("Backend: %s\nPID: %" PRIu64 "\nState: %s\nMode: %s\nCurrent TID: %" PRIu64 "\nSelected TID: %" PRIu64 "\n", xxdebug_get_backend(debugger)->name,
               xxdebug_pid(debugger),
               xxdebug_has_exited(debugger)   ? "exited"
               : xxdebug_is_running(debugger) ? "running"
                                              : "stopped",
               mode_name(mode), xxdebug_current_thread(debugger), tid);
        return 1;
    }
    if (!debugger) return error("Open or attach a target first.");
    if (equal(command, "capabilities")) {
        if (argc != 1) return error("Usage: capabilities");
        capabilities(xxdebug_get_backend(debugger));
        return 1;
    }
    if (xxdebug_has_exited(debugger) || xxdebug_is_running(debugger)) return error("This command requires a stopped target.");
    if (equal(command, "frames")) return managed_frames(debugger, tid, argc, argv);
    unsigned format = XXNUM_HEX;
    if ((argc == 3 && (regs_all || equal(command, "reg"))) || (argc > 1 && equal(command, "stack"))) {
        unsigned selected = number_format(argv[argc - 1]);
        if (selected < XXNUM_COUNT) {
            format = selected;
            --argc;
        }
    }
    if (equal(command, "reg") || equal(command, "setreg")) {
        int write = equal(command, "setreg");
        if (argc != (write ? 3 : 2)) return error(write ? "Usage: setreg NAME VALUE" : "Usage: reg NAME [FORMAT]");
        session_register_command(debugger, session, tid, argv[1], write ? argv[2] : NULL, format);
        return 1;
    }
    if (regs_frame) {
        uint64_t depth;
        if ((argc != 3 && argc != 4) || !number(argv[2], &depth) || depth >= 128 ||
            (argc == 4 && (format = number_format(argv[3])) >= XXNUM_COUNT))
            return error("Usage: regs frame INDEX [FORMAT] (INDEX: 0..127)");
        all_registers(debugger, session, tid, format, (size_t)depth, 1);
        return 1;
    }
    if (regs_all) {
        if (argc != 2) return error("Usage: regs all [FORMAT]");
        all_registers(debugger, session, tid, format, 0, 0);
        return 1;
    }
    uint64_t address = 0, size = 0, value;
    if (equal(command, "stack")) {
        int symbols = argc > 1 && equal(argv[1], "--symbols");
        if (symbols) {
            ++argv;
            --argc;
        }
        size = 4;
        if (argc > 3 || (argc > 1 && !number(argv[1], &size)) || !size || size > STACK_LIMIT ||
            (argc == 3 && !cxdebugger_console_address(debugger, session, tid, argv[2], &address)))
            return error("Usage: stack [--symbols] [N:1..256] [ADDR] [FORMAT]");
        stack_memory(labels, debugger, session, tid, size, argc == 3, address, format, symbols);
        return 1;
    }
    if (equal(command, "symbol")) {
        int qualified = argc > 1 && equal(argv[1], "--qualified");
        int arg = qualified ? 2 : 1;
        if (argc > arg + 1 || (argc > arg && !cxdebugger_console_address(debugger, session, tid, argv[arg], &address)))
            return error("Usage: symbol [--qualified] [ADDR]");
        if (argc == arg) {
            xxwidgets_debugger_target target;
            xxwidgets_status status = xxwidgets_debugger_session_get_target(session, tid, &target);
            if (status != XXWIDGETS_OK) return error("Cannot read the current instruction address.");
            address = target.pc;
        }
        const char *name = console_label(labels, debugger, address, qualified);
        if (name && *name) {
            printf("0x%016" PRIX64 ": ", address);
            print_text(name);
            putchar('\n');
        } else printf("No symbol at 0x%016" PRIX64 " (unavailable or not found).\n", address);
        return 1;
    }
    if (equal(command, "inputhex")) {
        unsigned char bytes[PATCH_LIMIT];
        size_t count;
        if (argc < 2 || !parse_bytes(argc - 1, argv + 1, bytes, &count)) return error("Usage: inputhex HEXBYTES... (1..4096 whole bytes)");
        if (report(debugger, "input", xxdebug_send_input(debugger, bytes, count))) printf("Sent %zu input bytes.\n", count);
        return 1;
    }
    if (argc < 3 || !number(argv[1], &address)) return error("Invalid memory command/address. Type help for syntax.");
    if (equal(command, "write")) {
        unsigned char bytes[PATCH_LIMIT];
        size_t count;
        if (!parse_bytes(argc - 2, argv + 2, bytes, &count) || !range(address, count, PATCH_LIMIT))
            return error("Usage: write ADDR HEXBYTES... (1..4096 whole bytes, valid range)");
        write_memory(debugger, address, bytes, count);
        return 1;
    }
    if (equal(command, "load")) {
        if (argc != 3 || !*argv[2]) return error("Usage: load ADDR FILE");
        load_memory(debugger, address, argv[2]);
        return 1;
    }
    if (!number(argv[2], &size) || !range(address, size, equal(command, "fill") ? PATCH_LIMIT : FILE_LIMIT))
        return error("Invalid size/address range (fill max4096 bytes; dump/find max16777216 bytes).");
    if (equal(command, "fill")) {
        unsigned char bytes[PATCH_LIMIT];
        if (argc != 4 || !number(argv[3], &value) || value > 255) return error("Usage: fill ADDR SIZE BYTE (BYTE decimal or 0x00..0xFF)");
        memset(bytes, (int)value, (size_t)size);
        write_memory(debugger, address, bytes, (size_t)size);
        return 1;
    }
    if (equal(command, "dump")) {
        if (argc != 4 || !*argv[3]) return error("Usage: dump ADDR SIZE FILE");
        dump_memory(debugger, address, (size_t)size, argv[3]);
        return 1;
    }
    if (equal(command, "find")) {
        uint64_t found;
        if (argc != 4 || !*argv[3]) return error("Usage: find START SIZE \"HEX ?? PATTERN\"");
        if (report(debugger, "find", xxdebug_find_signature(debugger, address, size, argv[3], &found))) printf("Found at 0x%016" PRIX64 ".\n", found);
        return 1;
    }
    return 0;
}
