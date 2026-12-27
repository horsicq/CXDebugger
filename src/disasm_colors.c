/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "dialog_size.h"
#include "disasm_colors.h"
#include "fonts.h"
#include "shortcuts.h"
#include <glib/gstdio.h>
#include <xxwidgets/xxwidgets_disasm_options.h>
#include <gtk/gtk.h>
#include <string.h>
#include <math.h>

typedef xxwidgets_disasm_color Color;
#define C(id) XXWIDGETS_DISASM_COLOR_##id
#define LIMIT XXWIDGETS_DISASM_MAX_RULES

typedef struct { char name[32]; Color color; } Rule;
typedef struct {
    int highlight;
    Color colors[C(COUNT)];
    size_t rule_count;
    Rule rules[LIMIT];
} Palette;

typedef struct {
    int id;
    const char *group, *name, *example, *key;
    uint32_t light, dark;
} Row;

typedef struct {
    const char *title, *section, *filename, *rules, *kind, *prompt, *example, *rule_error, *color_error;
    const Row *rows;
    int count, base;
} Spec;

enum { H_ADDRESS, H_BYTE, H_ZERO, H_FF, H_PRINT, H_CONTROL, H_TEXT, H_DOT, H_EXTENDED, H_CHANGED };
enum { S_ADDRESS, S_VALUE, S_ZERO, S_CURRENT, S_CHANGED, S_MARKER, S_OFFSET, S_STRING, S_COMMENT, S_UNREADABLE };
enum { R_GENERAL, R_PC, R_STACK, R_FLAGS, R_SEGMENT, R_DEBUG, R_FLOAT, R_VECTOR, R_VALUE, R_ZERO, R_CHANGED, R_MARKER, R_STRING };

#define STYLE(id, group, name, sample, light, dark) [id] = {id, group, name, sample, #id, light, dark}
static const Row hex_rows[] = {
    STYLE(H_ADDRESS, "Listing", "Address", "0x00401000", 0x325485, 0xabc5e8),
    STYLE(H_BYTE, "Bytes", "High bytes", "8B E5", 0x162d47, 0xd7e1ef),
    STYLE(H_ZERO, "Bytes", "Zero", "00", 0x727882, 0x8995a8),
    STYLE(H_FF, "Bytes", "All bits set", "FF", 0xa04028, 0xffab94),
    STYLE(H_PRINT, "Bytes", "Printable ASCII", "41 62", 0x106641, 0xa1dbb2),
    STYLE(H_CONTROL, "Bytes", "Control bytes", "0A 0D", 0x783c92, 0xd6b0f3),
    STYLE(H_TEXT, "Text", "Printable text", "Abc", 0x106641, 0xa1dbb2),
    STYLE(H_DOT, "Text", "Non-printable", "...", 0x727882, 0x8995a8),
    STYLE(H_EXTENDED, "Text", "Extended text", "Ä Ж", 0x196779, 0x8cdfeb),
    STYLE(H_CHANGED, "Changes", "Changed byte", "41 → 42", 0x762400, 0xffe6bc)
};
static const Row stack_rows[] = {
    STYLE(S_ADDRESS, "Stack", "Address", "0x7fff2020", 0x325485, 0xabc5e8),
    STYLE(S_VALUE, "Stack", "Value", "0x00401000", 0x162d47, 0xd7e1ef),
    STYLE(S_ZERO, "Stack", "Zero value", "0x00000000", 0x727882, 0x8995a8),
    STYLE(S_CURRENT, "Stack", "Stack pointer", "SP", 0x156443, 0x99ecbd),
    STYLE(S_CHANGED, "Changes", "Changed value", "0x00000042", 0xa32d19, 0xff947d),
    STYLE(S_MARKER, "Changes", "Change marker", "*", 0xa32d19, 0xff947d),
    STYLE(S_OFFSET, "Details", "SP offset", "SP+0x18", 0x196779, 0x8cdfeb),
    STYLE(S_STRING, "Details", "String preview", "\"hello\"", 0x106641, 0xa1dbb2),
    STYLE(S_COMMENT, "Details", "Comment", "→ 0x401000", 0x783c92, 0xd6b0f3),
    STYLE(S_UNREADABLE, "Details", "Unreadable", "partial read", 0xa04028, 0xffab94)
};
static const Row register_rows[] = {
    STYLE(R_GENERAL, "Names", "General registers", "RAX  X0", 0x325485, 0xabc5e8),
    STYLE(R_PC, "Names", "Instruction pointer", "RIP  PC", 0x912468, 0xf69dd5),
    STYLE(R_STACK, "Names", "Stack and frame", "RSP  RBP", 0x864407, 0xf7cb84),
    STYLE(R_FLAGS, "Names", "Flags", "RFLAGS  ZF", 0x783c92, 0xd6b0f3),
    STYLE(R_SEGMENT, "Names", "Segments", "CS  FS", 0x196779, 0x8cdfeb),
    STYLE(R_DEBUG, "Names", "Debug and control", "DR0  CR3", 0x795901, 0xe7d492),
    STYLE(R_FLOAT, "Names", "Floating point", "ST0  FCW", 0x50720e, 0xb6df88),
    STYLE(R_VECTOR, "Names", "Vector registers", "XMM0  V1", 0x106641, 0xa1dbb2),
    STYLE(R_VALUE, "Values", "Value", "0x00401000", 0x162d47, 0xd7e1ef),
    STYLE(R_ZERO, "Values", "Zero value", "0x00000000", 0x727882, 0x8995a8),
    STYLE(R_CHANGED, "Changes", "Changed value", "0x00000042", 0xa32d19, 0xff947d),
    STYLE(R_MARKER, "Changes", "Change marker", "*", 0xa32d19, 0xff947d),
    STYLE(R_STRING, "Details", "String preview", "\"hello\"", 0x106641, 0xa1dbb2)
};
#undef STYLE

/* Display order is independent of the stable settings keys. */
static const Row rows[] = {
    {C(ADDRESS), "Listing", "Address", "0x00401000", NULL, 0, 0},
    {C(BYTES), "Listing", "Instruction bytes", "48 8b 45 10", NULL, 0, 0},
    {C(COMMENT), "Listing", "Comment", "; main", NULL, 0, 0},
    {C(CURRENTIP), "Listing", "Current instruction", "0x0040100a", NULL, 0, 0},
    {C(ARROWS), "Listing", "Position marker", ">", NULL, 0, 0},
    {C(ARROWS_SELECTED), "Listing", "Selected marker", ">", NULL, 0, 0},
    {C(BREAKPOINT), "Listing", "Breakpoint marker", "B", NULL, 0, 0},
    {C(NUMBERS), "Operands", "Immediate value", "0x2a", NULL, 0, 0},
    {C(OFFSET), "Operands", "Memory offset", "+0x18", NULL, 0, 0},
    {C(TARGET), "Operands", "Branch target", "0x00401017", NULL, 0, 0},
    {C(REFS), "Operands", "References", "qword ptr", NULL, 0, 0},
    {C(OPCODE), "Instructions", "Other instructions", "cpuid", NULL, 0, 0},
    {C(TRANSFER), "Instructions", "Data transfer", "mov  lea", NULL, 0, 0},
    {C(ARITHMETIC), "Instructions", "Arithmetic", "add  sub", NULL, 0, 0},
    {C(LOGIC), "Instructions", "Logic and shifts", "xor  shl", NULL, 0, 0},
    {C(COMPARE), "Instructions", "Compare and test", "cmp  test", NULL, 0, 0},
    {C(PREFIX), "Instructions", "Prefixes", "lock  rep", NULL, 0, 0},
    {C(X86_OPCODE_COND_JMP), "x86", "Conditional jumps", "jne  jz", NULL, 0, 0},
    {C(X86_OPCODE_JMP), "x86", "Jump", "jmp", NULL, 0, 0},
    {C(X86_OPCODE_CALL), "x86", "Call", "call", NULL, 0, 0},
    {C(X86_OPCODE_RET), "x86", "Return", "ret", NULL, 0, 0},
    {C(X86_OPCODE_PUSH), "x86", "Push", "push", NULL, 0, 0},
    {C(X86_OPCODE_POP), "x86", "Pop", "pop", NULL, 0, 0},
    {C(X86_OPCODE_NOP), "x86", "No operation", "nop", NULL, 0, 0},
    {C(X86_OPCODE_INT3), "x86", "Breakpoint", "int3", NULL, 0, 0},
    {C(X86_OPCODE_SYSCALL), "x86", "System calls", "syscall", NULL, 0, 0},
    {C(REGS), "Registers", "Other registers", "nzcv", NULL, 0, 0},
    {C(X86_REGS_GENERAL), "Registers", "General", "rax  ecx", NULL, 0, 0},
    {C(X86_REGS_STACK), "Registers", "Stack", "rsp  rbp", NULL, 0, 0},
    {C(X86_REGS_IP), "Registers", "Instruction pointer", "rip", NULL, 0, 0},
    {C(X86_REGS_SEGMENT), "Registers", "Segment", "fs  gs", NULL, 0, 0},
    {C(X86_REGS_DEBUG), "Registers", "Debug and control", "dr0  cr3", NULL, 0, 0},
    {C(X86_REGS_FLAGS), "Registers", "Flags", "rflags", NULL, 0, 0},
    {C(X86_REGS_FPU), "Registers", "FPU", "st0", NULL, 0, 0},
    {C(X86_REGS_XMM), "Registers", "XMM", "xmm0", NULL, 0, 0},
    {C(X86_REGS_YMM), "Registers", "YMM", "ymm1", NULL, 0, 0},
    {C(X86_REGS_ZMM), "Registers", "ZMM", "zmm2", NULL, 0, 0},
    {C(ARM_REGS_GENERAL), "ARM", "General registers", "x0  w2", NULL, 0, 0},
    {C(ARM_REGS_STACK), "ARM", "Stack registers", "sp", NULL, 0, 0},
    {C(ARM_OPCODE_BRANCH), "ARM", "Branch", "b  cbz", NULL, 0, 0},
    {C(ARM_OPCODE_BRANCHLINK), "ARM", "Branch with link", "bl  blr", NULL, 0, 0},
    {C(ARM_OPCODE_RET), "ARM", "Return", "ret", NULL, 0, 0},
    {C(ARM_OPCODE_PUSH), "ARM", "Push", "push", NULL, 0, 0},
    {C(ARM_OPCODE_POP), "ARM", "Pop", "pop", NULL, 0, 0},
    {C(ARM_OPCODE_NOP), "ARM", "No operation", "nop", NULL, 0, 0}
};
G_STATIC_ASSERT(G_N_ELEMENTS(rows) == C(COUNT));

G_STATIC_ASSERT(G_N_ELEMENTS(hex_rows) <= C(COUNT));
G_STATIC_ASSERT(G_N_ELEMENTS(stack_rows) <= C(COUNT));
G_STATIC_ASSERT(G_N_ELEMENTS(register_rows) <= C(COUNT));

static const Spec specs[] = {
    [XXWIDGETS_DEBUGGER_CONTROL_DISASM] = {"Disassembly colors", "Disassembly", "disassembly.ini", "Mnemonics", "Mnemonic",
        "Override a single mnemonic", "mov",
        "Enter a mnemonic such as mov.", "Invalid color in Disassembly.",
        rows, C(COUNT), C(OPCODE)},
    [XXWIDGETS_DEBUGGER_CONTROL_HEX] = {"Hex colors", "Hex", "hex.ini", "Bytes", "Byte",
        "Override a single byte", "CC",
        "Enter a byte such as CC.", "Invalid color in Hex.",
        hex_rows, G_N_ELEMENTS(hex_rows), H_BYTE},
    [XXWIDGETS_DEBUGGER_CONTROL_STACK] = {"Stack colors", "Stack", "stack.ini", "Slots", "Slot",
        "Override an address or SP, BP or FP offset", "SP-0x8, BP+0x10 or 0x7fff2020",
        "Enter a slot such as SP-0x8, BP+0x10 or 0x7fff2020.", "Invalid color in Stack.",
        stack_rows, G_N_ELEMENTS(stack_rows), S_VALUE},
    [XXWIDGETS_DEBUGGER_CONTROL_REGISTERS] = {"Registers colors", "Registers", "registers.ini", "RegistersByName", "Register",
        "Override a single register", "RAX",
        "Enter a register such as RAX.", "Invalid color in Registers.",
        register_rows, G_N_ELEMENTS(register_rows), R_GENERAL}
};

typedef struct {
    const Spec *spec;
    Palette palette;
    const Color *bytes[256];
    const cxdebugger_snapshot *snapshot; /* Published copy owned by the UI. */
} State;

static gboolean normalize(const Spec *spec, const char *input, char out[32])
{
    char *s = g_strdup(input);
    g_strstrip(s);
    for (char *p = s; *p; ++p) *p = spec->rows == rows ? g_ascii_tolower(*p) : g_ascii_toupper(*p);
    gboolean ok = FALSE;
    if (spec->rows == hex_rows || spec->rows == stack_rows) {
        const char *number = s;
        char prefix[4] = "";
        if (spec->rows == stack_rows && (!strncmp(s, "SP", 2) || !strncmp(s, "BP", 2) || !strncmp(s, "FP", 2))) {
            if (!s[2]) {
                strcpy(out, s);
                g_free(s);
                return TRUE;
            }
            if (s[2] == '+' || s[2] == '-') {
                memcpy(prefix, s, 3);
                number += 3;
            }
        }
        if (g_str_has_prefix(number, "0X")) number += 2;
        size_t n = strlen(number);
        if (n && n <= (spec->rows == hex_rows ? 2u : 16u) && strspn(number, "0123456789ABCDEF") == n) {
            guint64 value = g_ascii_strtoull(number, NULL, 16);
            if (spec->rows == hex_rows) g_snprintf(out, 32, "%02X", (unsigned)value);
            else if (*prefix && !value) g_strlcpy(out, prefix, 3);
            else g_snprintf(out, 32, "%s0x%" G_GINT64_MODIFIER "X", prefix, value);
            ok = TRUE;
        }
    } else {
        const char *name = s + (spec->rows == register_rows && *s == '%');
        ok = g_ascii_isalpha(*name) && strlen(name) < 32 && !name[strspn(name, spec->rows == rows ?
            "abcdefghijklmnopqrstuvwxyz0123456789._" : "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._")];
        if (ok) strcpy(out, name);
    }
    g_free(s);
    return ok;
}

static int register_group(const char *name)
{
    char key[64];
    g_snprintf(key, sizeof(key), " %s ", name);
    for (char *p = key; *p; ++p) *p = g_ascii_toupper(*p);
    if (strstr(" RIP EIP IP PC ", key)) return R_PC;
    if (strstr(" RSP ESP SP RBP EBP BP WSP FP X29 ", key)) return R_STACK;
    if (strstr(" RFLAGS EFLAGS FLAGS CF PF AF ZF SF TF IF DF OF IOPL NT RF VM AC VIF VIP ID CPSR SPSR NZCV N Z C V EL T ", key)) return R_FLAGS;
    if (strstr(" CS DS SS ES FS GS FS_BASE GS_BASE ", key)) return R_SEGMENT;
    if (g_str_has_prefix(key + 1, "DR") || g_str_has_prefix(key + 1, "CR")) return R_DEBUG;
    if (g_str_has_prefix(key + 1, "ST") || strstr(" FCW FSW FTW FPCR FPSR MXCSR ", key)) return R_FLOAT;
    if (g_str_has_prefix(key + 1, "XMM") || g_str_has_prefix(key + 1, "YMM") || g_str_has_prefix(key + 1, "ZMM") ||
        (strchr("VQD", key[1]) && g_ascii_isdigit(key[2]))) return R_VECTOR;
    return R_GENERAL;
}

static gboolean zero_value(const char *s)
{
    if (g_ascii_strncasecmp(s, "0x", 2) == 0) s += 2;
    return *s == '0' && !s[strspn(s, "0:")];
}

static xxwidgets_color_span span(size_t at, size_t length, Color c)
{
    return (xxwidgets_color_span){at, length, c.foreground, c.background};
}

static size_t render(void *context, const xxwidgets_cell_info *cell, xxwidgets_color_span *out, size_t capacity)
{
    const State *state = context;
    const Palette *p = &state->palette;
    if (!p->highlight || !capacity) return 0;
    int col = (int)cell->column;
    const char *text = cell->text;
    size_t length = strlen(text);
    gboolean changed = strchr(cell->marker, '*') != NULL;
    int id;
    if (state->spec->rows == hex_rows) {
        int b = cell->byte;
        if (state->snapshot && state->snapshot->changed_bytes && cell->byte_count &&
                 cell->address >= state->snapshot->memory_address &&
                 cell->address - state->snapshot->memory_address < state->snapshot->previous_size) {
            const cxdebugger_snapshot *s = state->snapshot;
            size_t offset = (size_t)(cell->address - s->memory_address);
            size_t count = MIN(cell->byte_count, s->previous_size - offset);
            if (memcmp(s->memory + offset, s->previous_memory + offset, count)) {
                out[0] = span(0, length, p->colors[H_CHANGED]);
                return 1;
            }
        }
        if (!col) id = H_ADDRESS;
        else if (b >= 0 && state->bytes[b]) {
            out[0] = span(0, length, *state->bytes[b]);
            return 1;
        } else if (col == 2) {
            id = !length || (*text == '.' && b != '.') ? H_DOT : (unsigned char)*text >= 128 ? H_EXTENDED : H_TEXT;
        } else if (b == 0) id = H_ZERO;
        else if (b == 255) id = H_FF;
        else if (b < 0 || b >= 128) id = H_BYTE;
        else id = b >= 32 && b <= 126 ? H_PRINT : H_CONTROL;
    } else if (state->spec->rows == register_rows) {
        if (col == 1 || col == 2) {
            for (size_t i = 0; i < p->rule_count; ++i) {
                if (!g_ascii_strcasecmp(cell->name, p->rules[i].name)) {
                    out[0] = span(0, length, p->rules[i].color);
                    return 1;
                }
            }
        }
        id = !col ? R_MARKER : col == 1 ? register_group(cell->name) : col == 3 ? R_STRING :
             changed ? R_CHANGED : zero_value(text) ? R_ZERO : R_VALUE;
    } else {
        gboolean current = strchr(cell->marker, '>') != NULL;
        if (p->rule_count && (col == 1 || col == 2)) {
            char address[32];
            g_snprintf(address, sizeof(address), "0x%" G_GINT64_MODIFIER "X", g_ascii_strtoull(cell->name, NULL, 16));
            /* SP and optional BP/FP are separated by one space. Two
             * spaces start a preview, which must never match a rule. */
            const char *sp = cell->comment;
            size_t sp_len = strcspn(sp, " ");
            const char *frame = sp[sp_len] == ' ' && sp[sp_len + 1] != ' ' ? sp + sp_len + 1 : "";
            size_t frame_len = strcspn(frame, " ");
            const Color *match = NULL;
            for (size_t i = 0; i < p->rule_count; ++i) {
                const Rule *r = p->rules + i;
                if (!strcmp(address, r->name)) { match = &r->color; break; }
                size_t n = strlen(r->name);
                if (n == sp_len && !strncmp(sp, r->name, n)) match = &r->color;
                else if (!match && n == frame_len && !strncmp(frame, r->name, n)) match = &r->color;
            }
            if (match) {
                out[0] = span(0, length, *match);
                return 1;
            }
        }
        if (!col) id = changed ? S_MARKER : S_CURRENT;
        else if (col == 1) id = current ? S_CURRENT : S_ADDRESS;
        else if (col == 2) id = changed ? S_CHANGED : zero_value(text) ? S_ZERO : S_VALUE;
        else {
            if (!strcmp(text, "unreadable") || !strcmp(text, "partial read")) id = S_UNREADABLE;
            else if (g_str_has_prefix(text, "SP")) {
                id = current ? S_CURRENT : S_OFFSET;
                const char *tail = strstr(text, "  ");
                if (tail && capacity >= 2) {
                    out[0] = span(0, tail - text, p->colors[id]);
                    tail += 2;
                    out[1] = span(tail - text, strlen(tail), p->colors[strchr(tail, '"') ? S_STRING : S_COMMENT]);
                    return 2;
                }
            } else id = strchr(text, '"') ? S_STRING : S_COMMENT;
        }
    }
    out[0] = span(0, length, p->colors[id]);
    return 1;
}

static void defaults(Palette *p, xxwidgets_widget *owner, const Spec *spec)
{
    p->highlight = 1;
    GtkWidget *window = xxwidgets_widget_native_handle(owner);
    GdkRGBA text;
    gtk_style_context_get_color(gtk_widget_get_style_context(window), GTK_STATE_FLAG_NORMAL, &text);
    int theme = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(window), "cx-theme"));
    gboolean light = theme ? theme == 1 : text.red + text.green + text.blue < 1.5;
    if (spec->rows != rows) {
        for (int i = 0; i < spec->count; ++i)
            p->colors[i] = (Color){light ? spec->rows[i].light : spec->rows[i].dark, UINT32_MAX};
        if (spec->rows == hex_rows) p->colors[H_CHANGED].background = light ? 0xffdf96 : 0x6a3711;
        return;
    }
    xxwidgets_disasm_options options;
    xxwidgets_disasm_options_init(&options);
    memcpy(p->colors, options.colors, sizeof(p->colors));
    if (light) return;
    /* DiE's light palette uses deep blue/red ink. Use lighter equivalents on dark GTK themes. */
    static const uint32_t dark[C(COUNT)] = {
        [C(ARROWS)] = 0xffd580, [C(ARROWS_SELECTED)] = 0xffdc91, [C(REGS)] = 0xffad98,
        [C(NUMBERS)] = 0xb5dc8e, [C(OPCODE)] = 0x92beff, [C(REFS)] = 0x91cfda, [C(CURRENTIP)] = 0xe9fff4,
        [C(X86_REGS_STACK)] = 0xf7cb84, [C(X86_REGS_SEGMENT)] = 0x78ded1, [C(X86_REGS_IP)] = 0xf69dd5,
        [C(X86_REGS_FLAGS)] = 0xe3b7ff, [C(X86_REGS_DEBUG)] = 0xd7d28f, [C(X86_REGS_FPU)] = 0xb6df88,
        [C(X86_REGS_XMM)] = 0x8ddca7, [C(X86_REGS_YMM)] = 0x8ddca7, [C(X86_REGS_ZMM)] = 0x8ddca7,
        [C(X86_OPCODE_COND_JMP)] = 0x86dfa1, [C(X86_OPCODE_JMP)] = 0x90abff, [C(X86_OPCODE_CALL)] = 0xd5a2ff,
        [C(X86_OPCODE_RET)] = 0xff9191, [C(X86_OPCODE_NOP)] = 0xadb4be, [C(X86_OPCODE_INT3)] = 0xffad8b,
        [C(X86_OPCODE_SYSCALL)] = 0xeab1ff, [C(ARM_REGS_STACK)] = 0xf7cb84, [C(ARM_OPCODE_BRANCH)] = 0x90abff,
        [C(ARM_OPCODE_BRANCHLINK)] = 0xd5a2ff, [C(ARM_OPCODE_RET)] = 0xff9191, [C(ARM_OPCODE_NOP)] = 0xadb4be,
        [C(ADDRESS)] = 0xabc5e8, [C(BYTES)] = 0xb7c0cd, [C(OFFSET)] = 0x9fe0c6, [C(TARGET)] = 0x83dfef,
        [C(COMMENT)] = 0x99b5ae, [C(BREAKPOINT)] = 0xff8888, [C(LOGIC)] = 0xacafff,
        [C(COMPARE)] = 0xffca8b, [C(PREFIX)] = 0xb7a3ef
    };
    for (int i = 0; i < C(COUNT); ++i) {
        gboolean reg = i == C(X86_REGS_GENERAL) || i == C(ARM_REGS_GENERAL);
        p->colors[i].foreground = dark[i] ? dark[i] : reg ? dark[C(REGS)] : dark[C(OPCODE)];
    }
    p->colors[C(CURRENTIP)].background = 0x245341;
}

static gboolean parse(const char *text, uint32_t *value)
{
    if (!text) return FALSE;
    if (*text == '#') ++text;
    if (strlen(text) != 6 || strspn(text, "0123456789abcdefABCDEF") != 6) return FALSE;
    *value = (uint32_t)g_ascii_strtoull(text, NULL, 16);
    return TRUE;
}

static char *config_path(const Spec *spec)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", spec->filename, NULL);
}

static gboolean read_color(GKeyFile *file, const char *section, const char *key, Color *color)
{
    gchar *line = g_key_file_get_string(file, section, key, NULL);
    if (!line) return FALSE;
    gchar **v = g_strsplit(line, "|", -1);
    Color c = {UINT32_MAX, UINT32_MAX};
    gboolean valid = g_strv_length(v) == 2 && (!*v[0] || parse(v[0], &c.foreground)) && (!*v[1] || parse(v[1], &c.background));
    if (valid) *color = c;
    g_strfreev(v);
    g_free(line);
    return valid;
}

static const char *color_key(const Spec *spec, int id)
{
    return spec->rows == rows ? xxwidgets_disasm_color_key(id) : spec->rows[id].key;
}

static void load(State *state, xxwidgets_widget *owner)
{
    const Spec *spec = state->spec;
    Palette *p = &state->palette;
    defaults(p, owner, spec);
    char *path = config_path(spec);
    GKeyFile *file = g_key_file_new();
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL)) {
        GError *error = NULL;
        int enabled = g_key_file_get_boolean(file, spec->section, "Highlight", &error);
        if (!error) p->highlight = enabled;
        g_clear_error(&error);
        for (int i = 0; i < spec->count; ++i) read_color(file, "Colors", color_key(spec, i), &p->colors[i]);
        gchar **names = g_key_file_get_keys(file, spec->rules, NULL, NULL);
        for (size_t i = 0; names && names[i] && p->rule_count < LIMIT; ++i) {
            Rule *rule = p->rules + p->rule_count;
            if (!normalize(spec, names[i], rule->name) || !read_color(file, spec->rules, names[i], &rule->color)) continue;
            size_t j = 0;
            while (j < p->rule_count && strcmp(rule->name, p->rules[j].name)) ++j;
            if (j == p->rule_count) ++p->rule_count;
            else p->rules[j].color = rule->color;
        }
        g_strfreev(names);
    }
    g_key_file_free(file);
    g_free(path);
}

static gboolean apply(xxwidgets_app *app, xxwidgets_widget *widget, State *state, const Palette *p)
{
    if (state->spec->rows == rows) {
        xxwidgets_disasm_options options;
        xxwidgets_app_get_disasm_options(app, &options);
        options.highlight = p->highlight;
        memcpy(options.colors, p->colors, sizeof(options.colors));
        options.rule_count = p->rule_count;
        for (size_t i = 0; i < p->rule_count; ++i) {
            strcpy(options.rules[i].mnemonic, p->rules[i].name);
            options.rules[i].color = p->rules[i].color;
        }
        if (xxwidgets_app_set_disasm_options(app, &options) != XXWIDGETS_OK) return FALSE;
    } else if (xxwidgets_widget_set_cell_colors(widget, render, state) != XXWIDGETS_OK) return FALSE;
    state->palette = *p;
    if (state->spec->rows == hex_rows) {
        memset(state->bytes, 0, sizeof(state->bytes));
        for (size_t i = 0; i < p->rule_count; ++i)
            state->bytes[g_ascii_strtoull(p->rules[i].name, NULL, 16)] = &state->palette.rules[i].color;
    }
    gtk_widget_queue_draw(GTK_WIDGET(xxwidgets_widget_native_handle(widget)));
    return TRUE;
}

void cxdebugger_colors_load(xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view,
                            const cxdebugger_snapshot *snapshot)
{
    for (size_t i = 0; i < G_N_ELEMENTS(specs); ++i) {
        xxwidgets_widget *widget = xxwidgets_debugger_control(view, i);
        State *state = g_new0(State, 1);
        state->spec = &specs[i];
        state->snapshot = snapshot;
        g_object_set_data_full(G_OBJECT(xxwidgets_widget_native_handle(widget)), "cxdebugger-colors", state, g_free);
        load(state, owner);
        if (!apply(app, widget, state, &state->palette)) g_warning("Could not load %s", specs[i].title);
    }
}

static void format_rgb(char text[8], uint32_t rgb)
{
    if (rgb == UINT32_MAX) text[0] = 0;
    else g_snprintf(text, 8, "#%06X", (unsigned)rgb);
}

static gboolean save(const Palette *p, const Spec *spec, const Palette *initial)
{
    GKeyFile *file = g_key_file_new();
    g_key_file_set_boolean(file, spec->section, "Highlight", p->highlight);
    for (size_t i = 0; i < spec->count + p->rule_count; ++i) {
        const Rule *rule = i < (size_t)spec->count ? NULL : &p->rules[i - spec->count];
        Color c = rule ? rule->color : p->colors[i];
        /* Omitted defaults follow the active light or dark palette. */
        if (!rule && c.foreground == initial->colors[i].foreground && c.background == initial->colors[i].background) continue;
        char fg[8], bg[8], pair[16];
        format_rgb(fg, c.foreground);
        format_rgb(bg, c.background);
        g_snprintf(pair, sizeof(pair), "%s|%s", fg, bg);
        g_key_file_set_string(file, rule ? spec->rules : "Colors", rule ? rule->name : color_key(spec, i), pair);
    }
    char *path = config_path(spec), *dir = g_path_get_dirname(path);
    gboolean ok = !g_mkdir_with_parents(dir, 0700) && g_key_file_save_to_file(file, path, NULL);
    g_free(dir);
    g_free(path);
    g_key_file_free(file);
    return ok;
}

typedef struct editor {
    const Spec *spec;
    xxwidgets_app *app;
    Palette draft, initial;
    GtkWidget *dialog, *tree, *highlight, *name, *example, *error, *mnemonic, *remove, *reset;
    GtkWidget *picker[2], *hex[2], *automatic[2];
    GtkListStore *model;
    int index;
    gboolean busy, invalid, edited;
    State *state;
    xxwidgets_widget *widget;
    GtkWidget *page;
} Editor;

static Color *current(Editor *e)
{
    return e->index < e->spec->count ? &e->draft.colors[e->spec->rows[e->index].id] : &e->draft.rules[e->index - e->spec->count].color;
}

static char *sample(Color c, const char *text)
{
    char fg[8], bg[8];
    format_rgb(fg, c.foreground);
    format_rgb(bg, c.background);
    char *escaped = g_markup_escape_text(text, -1);
    char *markup = g_strdup_printf("<span font_family=\"monospace\"%s%s%s%s%s%s>%s</span>",
        *fg ? " foreground='" : "", fg, *fg ? "'" : "", *bg ? " background='" : "", bg, *bg ? "'" : "", escaped);
    g_free(escaped);
    return markup;
}

static void set_row(Editor *e, GtkTreeIter *iter, int index)
{
    const Rule *r = index < e->spec->count ? NULL : &e->draft.rules[index - e->spec->count];
    Color c = r ? r->color : e->draft.colors[e->spec->rows[index].id];
    char *markup = sample(c, r ? r->name : e->spec->rows[index].example);
    gtk_list_store_set(e->model, iter, 0, xxwidgets_app_gettext(e->app, r ? e->spec->kind : e->spec->rows[index].group),
                       1, r ? r->name : xxwidgets_app_gettext(e->app, e->spec->rows[index].name), 2, markup, -1);
    if (index == e->index) gtk_label_set_markup(GTK_LABEL(e->example), markup);
    g_free(markup);
}

static void show_rgb(Editor *e, int side, uint32_t rgb)
{
    char text[8];
    format_rgb(text, rgb);
    gtk_entry_set_text(GTK_ENTRY(e->hex[side]), text);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->automatic[side]), !*text);
    gtk_widget_set_sensitive(e->hex[side], *text != 0);
    GdkRGBA color;
    if (*text) gdk_rgba_parse(&color, text);
    else if (!side) gtk_style_context_get_color(gtk_widget_get_style_context(e->tree), GTK_STATE_FLAG_NORMAL, &color);
    else {
        GdkRGBA fg;
        gtk_style_context_get_color(gtk_widget_get_style_context(e->tree), GTK_STATE_FLAG_NORMAL, &fg);
        gdk_rgba_parse(&color, fg.red + fg.green + fg.blue > 1.5 ? "#252830" : "#ffffff");
    }
    gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(e->picker[side]), &color);
}

typedef struct {
    GtkWidget *dialog, *stack, *status, *scroll;
    General general;
    KeyEditor *keys;
    DebuggerPage *debugger;
    xxwidgets_widget *owner;
    Editor editors[G_N_ELEMENTS(specs)];
    FontRow fonts[G_N_ELEMENTS(specs)];
} Options;

static gboolean show_color_status(Options *options)
{
    for (size_t i = 0; i < G_N_ELEMENTS(specs); ++i) {
        if (!options->editors[i].invalid) continue;
        gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(options->editors[i].app, specs[i].color_error));
        return FALSE;
    }
    gtk_label_set_text(GTK_LABEL(options->status), "");
    return TRUE;
}

static double linear_channel(uint32_t channel)
{
    double value = (channel & 255) / 255.0;
    return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
}

static double luminance(uint32_t rgb)
{
    return 0.2126 * linear_channel(rgb >> 16) + 0.7152 * linear_channel(rgb >> 8) + 0.0722 * linear_channel(rgb);
}

/* A theme or transparent background can vary by row and selection. */
static gboolean low_contrast(Color color)
{
    if (color.foreground == UINT32_MAX || color.background == UINT32_MAX) return FALSE;
    double fg = luminance(color.foreground), bg = luminance(color.background);
    return (MAX(fg, bg) + 0.05) < 4.5 * (MIN(fg, bg) + 0.05);
}

static void valid(Editor *e, gboolean ok)
{
    e->invalid = !ok;
    Options *options = g_object_get_data(G_OBJECT(e->dialog), "options");
    const char *message = "";
    if (!ok) message = xxwidgets_app_gettext(e->app, "Use six hex digits, e.g. #82CFFF.");
    else if (low_contrast(*current(e))) message = xxwidgets_app_gettext(e->app, "Low contrast. Text may be hard to read.");
    gtk_label_set_text(GTK_LABEL(e->error), message);
    ok = show_color_status(options);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(e->dialog), GTK_RESPONSE_APPLY, ok);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(e->dialog), GTK_RESPONSE_OK, ok);
}

static void select_row(GtkTreeSelection *selection, gpointer data)
{
    Editor *e = data;
    GtkTreeIter iter;
    if (e->busy || !gtk_tree_selection_get_selected(selection, NULL, &iter)) return;
    GtkTreePath *path = gtk_tree_model_get_path(GTK_TREE_MODEL(e->model), &iter);
    e->index = gtk_tree_path_get_indices(path)[0];
    gtk_tree_path_free(path);
    e->busy = TRUE;
    gboolean custom = e->index >= e->spec->count;
    gtk_widget_set_sensitive(e->remove, custom);
    gtk_widget_set_sensitive(e->reset, !custom);
    gtk_label_set_text(GTK_LABEL(e->name), custom ? e->draft.rules[e->index - e->spec->count].name : xxwidgets_app_gettext(e->app, e->spec->rows[e->index].name));
    Color c = *current(e);
    show_rgb(e, 0, c.foreground);
    show_rgb(e, 1, c.background);
    set_row(e, &iter, e->index);
    valid(e, TRUE);
    e->busy = FALSE;
}

static void rebuild(Editor *e, int index)
{
    e->busy = TRUE;
    gtk_list_store_clear(e->model);
    for (int i = 0; i < e->spec->count + (int)e->draft.rule_count; ++i) {
        GtkTreeIter iter;
        gtk_list_store_append(e->model, &iter);
        set_row(e, &iter, i);
    }
    e->busy = FALSE;
    GtkTreePath *path = gtk_tree_path_new_from_indices(index, -1);
    gtk_tree_view_set_cursor(GTK_TREE_VIEW(e->tree), path, NULL, FALSE);
    gtk_tree_view_scroll_to_cell(GTK_TREE_VIEW(e->tree), path, NULL, FALSE, 0, 0);
    gtk_tree_path_free(path);
}

static void changed(GtkWidget *sender, gpointer data)
{
    Editor *e = data;
    if (e->busy) return;
    e->busy = TRUE;
    uint32_t values[2] = {UINT32_MAX, UINT32_MAX};
    gboolean ok = TRUE;
    for (int i = 0; i < 2; ++i) {
        gboolean automatic = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(e->automatic[i]));
        if (sender == e->picker[i] || (sender == e->automatic[i] && !automatic)) {
            GdkRGBA rgb;
            gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(e->picker[i]), &rgb);
            uint32_t value = ((uint32_t)(rgb.red * 255 + .5) << 16) | ((uint32_t)(rgb.green * 255 + .5) << 8) | (uint32_t)(rgb.blue * 255 + .5);
            show_rgb(e, i, value);
        } else if (automatic) {
            show_rgb(e, i, UINT32_MAX);
            continue;
        }
        if (!parse(gtk_entry_get_text(GTK_ENTRY(e->hex[i])), &values[i])) {
            ok = FALSE;
            continue;
        }
        if (sender == e->hex[i]) {
            char text[8];
            GdkRGBA rgb;
            format_rgb(text, values[i]);
            gdk_rgba_parse(&rgb, text);
            gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(e->picker[i]), &rgb);
        }
    }
    if (ok) {
        e->edited = TRUE;
        *current(e) = (Color){values[0], values[1]};
        GtkTreeIter iter;
        if (gtk_tree_model_iter_nth_child(GTK_TREE_MODEL(e->model), &iter, NULL, e->index)) set_row(e, &iter, e->index);
    }
    valid(e, ok);
    e->busy = FALSE;
}

static void add_rule(GtkWidget *sender, gpointer data)
{
    Editor *e = data;
    (void)sender;
    char name[32];
    if (!normalize(e->spec, gtk_entry_get_text(GTK_ENTRY(e->mnemonic)), name)) {
        gtk_label_set_text(GTK_LABEL(e->error), xxwidgets_app_gettext(e->app, e->spec->rule_error));
        return;
    }
    size_t i = 0;
    while (i < e->draft.rule_count && strcmp(name, e->draft.rules[i].name)) ++i;
    if (i == LIMIT) {
        gtk_label_set_text(GTK_LABEL(e->error), xxwidgets_app_gettext(e->app, "The rule list is full."));
        return;
    }
    if (i == e->draft.rule_count) {
        strcpy(e->draft.rules[i].name, name);
        e->draft.rules[i].color = e->draft.colors[e->spec->base];
        e->edited = TRUE;
        ++e->draft.rule_count;
    }
    gtk_entry_set_text(GTK_ENTRY(e->mnemonic), "");
    rebuild(e, e->spec->count + (int)i);
}

static void remove_rule(GtkWidget *sender, gpointer data)
{
    Editor *e = data;
    (void)sender;
    if (e->index < e->spec->count) return;
    size_t i = e->index - e->spec->count;
    e->edited = TRUE;
    --e->draft.rule_count;
    memmove(e->draft.rules + i, e->draft.rules + i + 1, (e->draft.rule_count - i) * sizeof(*e->draft.rules));
    rebuild(e, e->draft.rule_count ? MIN(e->index, e->spec->count + (int)e->draft.rule_count - 1) : 0);
}

static void reset(GtkWidget *sender, gpointer data)
{
    Editor *e = data;
    e->edited = TRUE;
    if (sender == e->reset) {
        if (e->index >= e->spec->count) return;
        *current(e) = e->initial.colors[e->spec->rows[e->index].id];
        rebuild(e, e->index);
    } else {
        memcpy(e->draft.colors, e->initial.colors, sizeof(e->draft.colors));
        e->draft.rule_count = 0;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->highlight), TRUE);
        rebuild(e, 0);
    }
}

static GtkWidget *pack(GtkWidget *box, GtkWidget *child, gboolean expand)
{
    gtk_box_pack_start(GTK_BOX(box), child, expand, expand, 0);
    return child;
}

static GtkWidget *action(GtkWidget *box, const char *label, GCallback fn, Editor *e)
{
    GtkWidget *button = pack(box, gtk_button_new_with_label(label), FALSE);
    g_signal_connect(button, "clicked", fn, e);
    return button;
}

static GtkWidget *caption(GtkWidget *box, const char *text)
{
    GtkWidget *label = pack(box, gtk_label_new(text), FALSE);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    return label;
}

static void build_page(Options *options, xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view, xxwidgets_debugger_control_id id)
{
    Editor *e = &options->editors[id];
    e->app = app;
    e->widget = xxwidgets_debugger_control(view, id);
    e->state = g_object_get_data(G_OBJECT(xxwidgets_widget_native_handle(e->widget)), "cxdebugger-colors");
    e->dialog = options->dialog;
    e->spec = e->state->spec;
    e->draft = e->state->palette;
    defaults(&e->initial, owner, e->spec);
    GtkWidget *body = e->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(body), 14);
    const char *title = id == XXWIDGETS_DEBUGGER_CONTROL_DISASM ? "Disasm" : e->spec->section;
    gtk_stack_add_titled(GTK_STACK(options->stack), body, title, xxwidgets_app_gettext(app, title));
    pack(body, cxdebugger_font_row(&options->fonts[id], view, id), FALSE);
    pack(body, gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE);
    char highlight[64];
    g_snprintf(highlight, sizeof(highlight), "Highlight %s", e->spec->rows == rows ? "disassembly" : e->spec->section);
    e->highlight = pack(body, gtk_check_button_new_with_label(highlight), FALSE);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(e->highlight), e->draft.highlight);
    GtkWidget *columns = pack(body, gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 18), TRUE);
    GtkWidget *scroll = pack(columns, gtk_scrolled_window_new(NULL, NULL), TRUE);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(scroll), GTK_SHADOW_IN);
    gtk_widget_set_size_request(scroll, 455, 320);
    e->model = gtk_list_store_new(3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    e->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(e->model));
    g_object_unref(e->model);
    gtk_container_add(GTK_CONTAINER(scroll), e->tree);
    gtk_tree_view_set_search_column(GTK_TREE_VIEW(e->tree), 1);
    const char *titles[] = {"Group", "Element", "Preview"};
    for (int i = 0; i < 3; ++i) {
        GtkCellRenderer *renderer = gtk_cell_renderer_text_new();
        g_object_set(renderer, "xpad", 7, "ypad", 5, NULL);
        GtkTreeViewColumn *column = gtk_tree_view_column_new_with_attributes(xxwidgets_app_gettext(app, titles[i]), renderer, i == 2 ? "markup" : "text", i, NULL);
        gtk_tree_view_column_set_expand(column, i == 1);
        gtk_tree_view_append_column(GTK_TREE_VIEW(e->tree), column);
    }
    GtkTreeSelection *selection = gtk_tree_view_get_selection(GTK_TREE_VIEW(e->tree));
    gtk_tree_selection_set_mode(selection, GTK_SELECTION_BROWSE);
    g_signal_connect(selection, "changed", G_CALLBACK(select_row), e);
    GtkWidget *panel = pack(columns, gtk_box_new(GTK_ORIENTATION_VERTICAL, 7), FALSE);
    gtk_widget_set_size_request(panel, 292, -1);
    e->name = caption(panel, "");
    gtk_label_set_ellipsize(GTK_LABEL(e->name), PANGO_ELLIPSIZE_END);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->name), "title");
    GtkWidget *frame = pack(panel, gtk_frame_new(NULL), FALSE);
    e->example = gtk_label_new(NULL);
    gtk_widget_set_size_request(e->example, -1, 44);
    gtk_label_set_ellipsize(GTK_LABEL(e->example), PANGO_ELLIPSIZE_END);
    gtk_container_add(GTK_CONTAINER(frame), e->example);
    for (int i = 0; i < 2; ++i) {
        const char *label = i ? "Background" : "Foreground";
        caption(panel, label);
        GtkWidget *line = pack(panel, gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), FALSE);
        e->picker[i] = pack(line, gtk_color_button_new(), FALSE);
        gtk_color_button_set_title(GTK_COLOR_BUTTON(e->picker[i]), label);
        e->hex[i] = pack(line, gtk_entry_new(), TRUE);
        gtk_entry_set_width_chars(GTK_ENTRY(e->hex[i]), 8);
        gtk_entry_set_placeholder_text(GTK_ENTRY(e->hex[i]), "#RRGGBB");
        e->automatic[i] = pack(line, gtk_check_button_new_with_label(i ? "Transparent" : "Theme"), FALSE);
        g_signal_connect(e->picker[i], "color-set", G_CALLBACK(changed), e);
        g_signal_connect(e->hex[i], "changed", G_CALLBACK(changed), e);
        g_signal_connect(e->automatic[i], "toggled", G_CALLBACK(changed), e);
    }
    GtkWidget *buttons = pack(panel, gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), FALSE);
    e->reset = action(buttons, "Reset color", G_CALLBACK(reset), e);
    e->remove = action(buttons, "Remove rule", G_CALLBACK(remove_rule), e);
    pack(panel, gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE);
    caption(panel, e->spec->prompt);
    GtkWidget *line = pack(panel, gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), FALSE);
    e->mnemonic = pack(line, gtk_entry_new(), TRUE);
    char hint[64];
    g_snprintf(hint, sizeof(hint), "%s %s", xxwidgets_app_gettext(app, "e.g."), xxwidgets_app_gettext(app, e->spec->example));
    gtk_entry_set_placeholder_text(GTK_ENTRY(e->mnemonic), hint);
    g_signal_connect(e->mnemonic, "activate", G_CALLBACK(add_rule), e);
    action(line, "Add", G_CALLBACK(add_rule), e);
    e->error = caption(panel, "");
    gtk_label_set_line_wrap(GTK_LABEL(e->error), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(e->error), 32);
    gtk_style_context_add_class(gtk_widget_get_style_context(e->error), "error");
    pack(panel, gtk_label_new(NULL), TRUE);
    action(panel, "Reset colors", G_CALLBACK(reset), e);
    rebuild(e, 0);
}

/* Keep the last applied palettes and their original files until the fonts
 * and every edited page have been saved successfully. */
typedef struct {
    Palette palette;
    char *path, *contents;
    gsize length;
    gboolean applied, saved;
} Backup;

static gboolean commit(Options *options, xxwidgets_app *app)
{
    for (size_t i = 0; i < G_N_ELEMENTS(options->general.fonts); ++i) {
        if (options->general.fonts[i].valid) continue;
        gtk_stack_set_visible_child(GTK_STACK(options->stack), options->general.page);
        gtk_widget_grab_focus(options->general.fonts[i].button);
        return FALSE;
    }
    const size_t count = G_N_ELEMENTS(specs);
    for (size_t i = 0; i < count; ++i) {
        Editor *e = &options->editors[i];
        if (e->invalid || !options->fonts[i].valid) {
            gtk_stack_set_visible_child(GTK_STACK(options->stack), e->page);
            if (!options->fonts[i].valid) gtk_widget_grab_focus(options->fonts[i].button);
            return FALSE;
        }
    }

    if (!cx_keys_begin(options->keys)) return FALSE;
    if (!cx_debugger_begin(options->debugger)) {
        if (!cx_keys_finish(options->keys, FALSE))
            gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Could not restore the previous shortcuts."));
        return FALSE;
    }
    Backup *backup = g_new0(Backup, count);
    gboolean ok = TRUE;
    for (size_t i = 0; i < count; ++i) {
        Editor *e = &options->editors[i];
        e->draft.highlight = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(e->highlight));
        if (!e->edited && e->draft.highlight == e->state->palette.highlight) continue;
        Backup *b = &backup[i];
        b->palette = e->state->palette;
        b->path = config_path(e->spec);
        if (!g_file_test(b->path, G_FILE_TEST_EXISTS) || g_file_get_contents(b->path, &b->contents, &b->length, NULL)) {
            b->applied = apply(app, e->widget, e->state, &e->draft);
            b->saved = b->applied && save(&e->draft, e->spec, &e->initial);
        }
        if (!b->saved) {
            gtk_stack_set_visible_child(GTK_STACK(options->stack), e->page);
            gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Could not apply or save colors. Check the configuration directory."));
            ok = FALSE;
            break;
        }
    }
    int old_theme = options->general.original_theme;
    if (ok && !cxdebugger_fonts_apply(options->fonts, &options->general, app, options->owner)) {
        gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Could not apply or save fonts. Check the configuration directory."));
        ok = FALSE;
    }
    for (size_t i = 0; i < count; ++i) {
        Editor *e = &options->editors[i];
        Backup *b = &backup[i];
        if (ok) {
            e->edited = FALSE;
            if (old_theme != options->general.original_theme) {
                Palette previous = e->initial;
                defaults(&e->initial, options->owner, e->spec);
                for (int j = 0; j < e->spec->count; ++j) {
                    Color *c = &e->draft.colors[j];
                    if (c->foreground == previous.colors[j].foreground && c->background == previous.colors[j].background)
                        *c = e->initial.colors[j];
                }
                apply(app, e->widget, e->state, &e->draft);
                rebuild(e, e->index);
            }
        } else if (b->applied) {
            gboolean restored = apply(app, e->widget, e->state, &b->palette);
            if (b->saved) restored &= b->contents ? g_file_set_contents(b->path, b->contents, b->length, NULL) : !g_remove(b->path);
            if (!restored) gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Save failed and some settings could not be restored."));
        }
        g_free(b->path);
        g_free(b->contents);
    }
    g_free(backup);
    if (!cx_debugger_finish(options->debugger, ok))
        gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Could not restore the previous debugger settings."));
    if (!cx_keys_finish(options->keys, ok))
        gtk_label_set_text(GTK_LABEL(options->status), xxwidgets_app_gettext(app, "Could not restore the previous shortcuts."));
    if (ok) gtk_label_set_text(GTK_LABEL(options->status), "");
    return ok;
}

static void restore_all(GtkButton *button, gpointer data)
{
    (void)button;
    Options *options = data;
    cxdebugger_general_reset(&options->general);
    cx_keys_reset(options->keys);
    cx_debugger_reset(options->debugger);
    cx_breakpoints_reset(options->debugger);
    cx_trace_reset(options->debugger);
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbol_reset(options->debugger);
#endif
#ifdef __linux__
    cx_signals_reset(options->debugger);
    cx_events_reset(options->debugger);
#endif
    for (size_t i = 0; i < G_N_ELEMENTS(specs); ++i) {
        reset(NULL, &options->editors[i]);
        cxdebugger_font_reset(&options->fonts[i]);
    }
}

/* Translate only static captions. Editable fields, samples and user rules
 * are never used as message IDs. */
static void translate_caption(GtkWidget *widget, gpointer data)
{
    xxwidgets_app *app = data;
    if (GTK_IS_FONT_BUTTON(widget) || GTK_IS_COLOR_BUTTON(widget) || GTK_IS_COMBO_BOX(widget)) return;
    if (GTK_IS_LABEL(widget)) {
        const char *text = gtk_label_get_text(GTK_LABEL(widget));
        const char *translated = xxwidgets_app_gettext(app, text);
        if (translated != text) gtk_label_set_text(GTK_LABEL(widget), translated);
    } else if (GTK_IS_BUTTON(widget)) {
        const char *text = gtk_button_get_label(GTK_BUTTON(widget));
        if (text) {
            const char *translated = xxwidgets_app_gettext(app, text);
            if (translated != text) gtk_button_set_label(GTK_BUTTON(widget), translated);
        }
    } else if (GTK_IS_CONTAINER(widget)) gtk_container_foreach(GTK_CONTAINER(widget), translate_caption, data);
}

static void size_options(GtkWindow *dialog, GtkWidget *body, GtkWidget *navigation, GtkWidget *stack)
{
    /* Measure all pages once. Avoid scrollbars when there is room for the
     * widest and tallest pages, then let each page shrink independently. */
    GtkRequisition content, row, pages, sidebar;
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_widget_show_all(area);
    gtk_widget_get_preferred_size(area, &content, NULL);
    gtk_widget_get_preferred_size(body, &row, NULL);
    gtk_widget_get_preferred_size(navigation, &sidebar, NULL);
    gtk_widget_get_preferred_size(stack, &pages, NULL);
    int width = MAX(980, sidebar.width + pages.width + 8);
    int height = MAX(650, content.height - row.height + pages.height + 8);
    cx_dialog_default_size(dialog, width, height);
    gtk_stack_set_homogeneous(GTK_STACK(stack), FALSE);
}

/* Large fonts can make the entry itself wider than the Options viewport.
   GtkEntry scrolls its text internally, so follow the rendered caret. */
static void reveal_entry_cursor(GtkWidget *field, GParamSpec *property, gpointer user)
{
    (void)property;
    (void)user;
    if (!gtk_widget_is_focus(field) || !gtk_widget_get_mapped(field)) return;
    GtkWidget *view = gtk_widget_get_ancestor(field, GTK_TYPE_VIEWPORT);
    if (!view || gtk_widget_get_allocated_width(field) <= gtk_widget_get_allocated_width(view)) return;

    GtkEntry *entry = GTK_ENTRY(field);
    const char *text = gtk_entry_get_text(entry);
    gint index = (gint)(g_utf8_offset_to_pointer(text, gtk_editable_get_position(GTK_EDITABLE(entry))) - text);
    PangoRectangle cursor;
    pango_layout_get_cursor_pos(gtk_entry_get_layout(entry), gtk_entry_text_index_to_layout_index(entry, index), &cursor, NULL);
    gint offset, x, y;
    gtk_entry_get_layout_offsets(entry, &offset, NULL);
    if (!gtk_widget_translate_coordinates(field, view, offset + PANGO_PIXELS(cursor.x), 0, &x, &y)) return;
    GtkAdjustment *adjustment = gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(view));
    gdouble at = gtk_adjustment_get_value(adjustment) + x;
    gtk_adjustment_clamp_page(adjustment, at - 10, at + 10);
}

static void track_entry_cursor(GtkWidget *child, gpointer user)
{
    if (GTK_IS_ENTRY(child)) {
        g_signal_connect(child, "notify::cursor-position", G_CALLBACK(reveal_entry_cursor), NULL);
        g_signal_connect(child, "notify::scroll-offset", G_CALLBACK(reveal_entry_cursor), NULL);
        g_signal_connect(child, "notify::is-focus", G_CALLBACK(reveal_entry_cursor), NULL);
    } else if (GTK_IS_CONTAINER(child)) {
        gtk_container_foreach(GTK_CONTAINER(child), track_entry_cursor, user);
    }
}

static void reset_page_scroll(GObject *stack, GParamSpec *property, gpointer user)
{
    (void)property;
    Options *options = user;
    /* Discard messages from the old page, but keep the reason Apply is disabled. */
    show_color_status(options);
    GtkScrolledWindow *scroll = GTK_SCROLLED_WINDOW(options->scroll);
    GtkAdjustment *horizontal = gtk_scrolled_window_get_hadjustment(scroll);
    /* GtkViewport preserves the distance from the leading edge on resize. */
    gboolean rtl = gtk_widget_get_direction(GTK_WIDGET(stack)) == GTK_TEXT_DIR_RTL;
    gtk_adjustment_set_value(horizontal, rtl ? gtk_adjustment_get_upper(horizontal) : gtk_adjustment_get_lower(horizontal));
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(scroll), 0);
}

static char *run_options(xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view, DebuggerDefaults *launch,
                         const char *page)
{
    char *reopen = NULL;
    Options *options = g_new0(Options, 1);
    options->owner = owner;
    GtkWidget *dialog = options->dialog = gtk_dialog_new_with_buttons(xxwidgets_app_gettext(app, "Options"), GTK_WINDOW(xxwidgets_widget_native_handle(owner)),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, "Cancel", GTK_RESPONSE_CANCEL, "Apply", GTK_RESPONSE_APPLY, "OK", GTK_RESPONSE_OK, NULL);
    g_object_set_data(G_OBJECT(dialog), "options", options);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    GtkWidget *body = pack(area, gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0), TRUE);
    GtkWidget *navigation = pack(body, gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), FALSE);
    GtkWidget *sidebar = pack(navigation, gtk_stack_sidebar_new(), TRUE);
    gtk_widget_set_size_request(sidebar, 135, -1);
    /* Keep navigation and dialog buttons reachable even if a page needs
     * more space than the monitor provides at the current font size. */
    options->scroll = pack(body, gtk_scrolled_window_new(NULL, NULL), TRUE);
    options->stack = gtk_stack_new();
    gtk_container_add(GTK_CONTAINER(options->scroll), options->stack);
    gtk_stack_sidebar_set_stack(GTK_STACK_SIDEBAR(sidebar), GTK_STACK(options->stack));
    GtkWidget *reset_all = pack(navigation, gtk_button_new_with_label("Restore defaults"), FALSE);
    gtk_widget_set_margin_top(reset_all, 8);
    gtk_widget_set_margin_bottom(reset_all, 14);
    gtk_widget_set_tooltip_text(reset_all, xxwidgets_app_gettext(app, "Reset settings on all pages"));
    g_signal_connect(reset_all, "clicked", G_CALLBACK(restore_all), options);
    options->status = pack(area, gtk_label_new(""), FALSE);
    gtk_label_set_line_wrap(GTK_LABEL(options->status), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(options->status), PANGO_WRAP_WORD_CHAR);
    gtk_style_context_add_class(gtk_widget_get_style_context(options->status), "error");
    g_signal_connect(options->stack, "notify::visible-child", G_CALLBACK(reset_page_scroll), options);
    cxdebugger_general_page(&options->general, app, owner);
    gtk_stack_add_titled(GTK_STACK(options->stack), options->general.page, "General", xxwidgets_app_gettext(app, "General"));
    options->keys = cx_keys_page(app, owner, GTK_STACK(options->stack), options->status);
    options->debugger = cx_debugger_page(app, GTK_STACK(options->stack), launch, options->status);
    const xxwidgets_debugger_control_id order[] = {XXWIDGETS_DEBUGGER_CONTROL_DISASM, XXWIDGETS_DEBUGGER_CONTROL_HEX,
                                                 XXWIDGETS_DEBUGGER_CONTROL_STACK, XXWIDGETS_DEBUGGER_CONTROL_REGISTERS};
    for (size_t i = 0; i < G_N_ELEMENTS(order); ++i) build_page(options, app, owner, view, order[i]);
    track_entry_cursor(options->stack, NULL);
    translate_caption(dialog, app);
    cxdebugger_style_options(app, sidebar, options->stack);
    size_options(GTK_WINDOW(dialog), body, navigation, options->stack);
    if (page) {
        /* Stack names are stable across translations. Restore the page
         * before mapping the new window so General does not flash first. */
        gtk_widget_show_all(area);
        if (gtk_stack_get_child_by_name(GTK_STACK(options->stack), page))
            gtk_stack_set_visible_child_name(GTK_STACK(options->stack), page);
        gtk_widget_grab_focus(gtk_dialog_get_widget_for_response(GTK_DIALOG(dialog), GTK_RESPONSE_APPLY));
    }
    gtk_widget_show_all(dialog);
    for (;;) {
        int response = gtk_dialog_run(GTK_DIALOG(dialog));
        if (response != GTK_RESPONSE_OK && response != GTK_RESPONSE_APPLY) break;
        int language = options->general.original_language;
        if (!commit(options, app)) continue;
        if (response == GTK_RESPONSE_OK) break;
        if (language != options->general.original_language) {
            reopen = g_strdup(gtk_stack_get_visible_child_name(GTK_STACK(options->stack)));
            break;
        }
        cxdebugger_style_options(app, sidebar, options->stack);
    }
    gtk_widget_destroy(dialog);
    g_free(options);
    return reopen;
}

void cxdebugger_options_dialog(xxwidgets_app *app, xxwidgets_widget *owner, xxwidgets_debugger *view, DebuggerDefaults *launch)
{
    /* Recreate copied GTK captions when Apply changes the catalog. */
    char *page = NULL;
    do {
        char *next = run_options(app, owner, view, launch, page);
        g_free(page);
        page = next;
    } while (page);
}
