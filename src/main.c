/* CXDebugger: a C11 console frontend for xxdebug. */
#include <xxdebug/xxdebug.h>
#include <xxdebugscript/xxdebugscript_xxdebug.h>
#include <xxdebugscript/xxdebugscript_xxemul.h>
#include <xxwidgets/xxwidgets_debugger_xxdebug.h>
#include "launch_diagnostic.h"
#ifdef CXDEBUGGER_STORE
#include "breakpoint_store.h"
#endif
#include "event_address.h"
#include "watch_access.h"
#include <xxwidgets/debugger/xxwidgets_debugger_number.h>
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include <xxwidgets/debugger/xxwidgets_debugger_project_dialog.h>
#include <xxfclib/rt/xx_rt.h>
#include <xxfclib/json/xx_json_writer.h>
#include <xxfclib/fs/xx_fs.h>
#include "positive_count.h"
#include "restart_check.h"
#include "preview.h"
#ifdef CXDEBUGGER_SYMBOLS
#include "symbols.h"
#endif
#include "code_address.h"
#include "console_target.h"
#include "console_commands.h"
#ifdef CXDEBUGGER_LIBEDIT
#include "console_line.h"
#endif
#include "trace_writer.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#ifndef CXDEBUGGER_VERSION
#define CXDEBUGGER_VERSION "0.1.0"
#endif

#ifdef __linux__
#include "linux_maps.h"
#include "bookmarks.h"
#include "linux_process.h"
static void print_property(const char *group, const char *key, const char *value, uint64_t address, void *user)
{
    (void)address;
    const char *filter = user;
    if (!filter || strstr(group, filter) || strstr(key, filter) || strstr(value, filter))
        printf("%-8s %-27s %s\n", group, key, value);
}


static void print_region(const cx_linux_region *row, void *user)
{
    const char *filter = user;
    char text[8448];
    snprintf(text, sizeof(text), "0x%016" PRIx64 " 0x%016" PRIx64 " %s 0x%016" PRIx64 " 0x%016" PRIx64 " %s",
             row->start, row->end, row->perms, row->end - row->start, row->offset, row->path);
    cxdebugger_clean_label(text);
    if (!filter || strstr(text, filter) || strstr(cx_region_kind(row), filter) ||
        strstr(cx_region_sharing(row), filter)) puts(text);
}
#endif

static volatile sig_atomic_t interrupted;

typedef struct console_project {
    char program[4096], cwd[4096];
    char **argv;
    int argc, emulate, auto_pages;
    xxdebug_format format;
    xxwidgets_debugger_initial_breakpoint breakpoint;
} console_project;

typedef struct console_state {
    cx_console_labels labels;
#ifdef CXDEBUGGER_STORE
    void *profile;
    size_t pending_watches;
#endif
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbols symbols;
    int refresh_symbols;
    char symbol_text[CX_PREVIEW_SIZE];
#endif
    xxdebug *debugger;
    xxwidgets_debugger_xxdebug *adapter;
    const xxwidgets_debugger_session *session;
    uint64_t tid;
    int attached, emulate, pending_interrupt, quit_requested, end_requested;
    xxwidgets_debugger_trace_settings trace_settings;
    console_project project, last_launch;
#ifdef __linux__
    cx_bookmarks marks;
#endif
    int tracing;
    uint64_t trace_count, trace_limit;
} console_state;

#ifdef CXDEBUGGER_STORE
static void close_profile(console_state *s)
{
    if (!s->profile) return;
    cx_gui_breakpoint_store.save(s->debugger, s->profile);
    cx_gui_breakpoint_store.close(s->profile);
    s->profile = NULL;
    s->pending_watches = 0;
}

static void profile_event(console_state *s, const xxdebug_event *event)
{
    if (s->emulate) return;
    const cx_breakpoint_store *store = &cx_gui_breakpoint_store;
    if (event && event->kind == XXDEBUG_EVENT_PROCESS_CREATED) {
        const char *opt = getenv("CXDEBUGGER_PERSIST");
        if (!opt || strcmp(opt, "1")) return;
        s->profile = store->load(s->debugger, NULL, 0, 0);
        if (!s->profile) fputs("Cannot restore breakpoints. The saved file will be preserved.\n", stderr);
    }
    if (!s->profile) return;
    if (event && event->kind == XXDEBUG_EVENT_MODULE_LOADED && event->u.module.is_exec) {
        close_profile(s);
        return;
    }
    int result = !event ? store->watches(s->debugger, s->profile, 1, &s->pending_watches) : 1;
    if (!event || event->kind == XXDEBUG_EVENT_PROCESS_CREATED ||
        event->kind == XXDEBUG_EVENT_MODULE_LOADED || event->kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
        int modules = store->modules(s->debugger, s->profile, event);
        xxdebug_set_linux_events(s->debugger, 0, modules != 0, 0);
        if (modules < 0) fputs("Cannot synchronize shared library breakpoints.\n", stderr);
    }
    if (event && (event->kind == XXDEBUG_EVENT_PROCESS_EXITED || event->kind == XXDEBUG_EVENT_OUTPUT ||
                  event->kind == XXDEBUG_EVENT_MODULE_LOADED || event->kind == XXDEBUG_EVENT_MODULE_UNLOADED)) return;
    if (event) result = store->watches(s->debugger, s->profile, 0, &s->pending_watches);
    if (!result) fputs("Cannot restore a stack or heap watchpoint.\n", stderr);
    if (result == 2) fputs("No stable reference. Watchpoint is session-only.\n", stderr);
    if (result == 3) fputs("Allocator tracking unavailable. Heap watchpoints update at stops.\n", stderr);
}
#endif

static void console_logpoint(void *user, uint32_t id, const char *message)
{
    (void)user;
    printf("Logpoint #%" PRIu32 "  %s\n", id, message);
    fflush(stdout);
}

static void show_trace_settings(const console_state *state);

static void on_interrupt(int number)
{
    (void)number;
    interrupted = 1;
}

static int install_interrupt_handler(void)
{
#ifdef _WIN32
    return signal(SIGINT, on_interrupt) != SIG_ERR;
#else
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_interrupt;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGINT, &action, NULL) == 0;
#endif
}

static void usage(FILE *out)
{
    fprintf(out,
            "CXDebugger %s\n"
            "Usage: CXDebugger\n"
            "       CXDebugger [--native|--emul] [--auto-pages] [--cwd DIR] [--format FORMAT]\n"
            "                  [--break entry|none|creation] -- PROGRAM [ARG ...]\n"
            "       CXDebugger [--native] --attach PID\n"
            "       CXDebugger --check-script [--json|--json-lines] [--] FILE [FILE ...] (syntax only)\n"
#ifdef __linux__
            "       CXDebugger --script FILE [--xxdebug|--native] [--format FORMAT] [--options TEXT]\n"
#else
            "       CXDebugger --script FILE [--xxdebug] [--format FORMAT] [--options TEXT]\n"
#endif
            "                  [--image-base ADDRESS]\n"
            "                  [--progress] [--guest-limit N] [--guest-timeout-ms N]\n"
            "                  -- PROGRAM [ARG ...]\n"
            "       CXDebugger --help\n"
            "Launch aliases: --stop and --break accept entry, start (creation), or none.\n"
            "\nScripts use the direct emulator by default. For instruction() use --xxdebug (emulated)"
#ifdef __linux__
            " or --native (compatible Linux ELF)"
#endif
            ".\n"
            "Script options for the direct emulator only: --progress, --guest-limit, --guest-timeout-ms, --image-base.\n"
            "\nNative is the default backend. Formats for --emul: auto, com, mz, pe32,\n"
            "pe64, elf32, elf64, macho32, macho64, hunk, lx, ne, dos-exe, prg, cpm-z80, cpm-8080, cbm-prg, s19-6800, s19-6809, dex, apk, cil, macho-i386, macho-arm, macho-x64, macho-arm64, macho-arm64e. Darwin services require ARM64. Standalone i386, x86-64 and ARM32 Mach-O samples support CPU stepping only.\n"
            "Formats for --script: auto, com, mz, pe32, pe64, elf32, elf64, macho32, macho64, hunk, lx, ne, dos-exe, prg, cpm-z80, cpm-8080, cbm-prg, s19-6800, s19-6809, dex, apk, cil, macho-i386, macho-arm, macho-x64, macho-arm64, macho-arm64e.\n"
            "Standalone Linux ELF library: --emul -- LIB.so --export=NAME [ARG...] calls NAME after initialization.\n"
            "For scripts: --script FILE [--xxdebug] -- LIB.so --export=NAME [ARG...]\n"
            "With no arguments, use open or attach at the prompt. Type help for commands.\n"
            "Ctrl-C interrupts execution. Native POSIX targets read stdin from /dev/null;\n"
            "their stdout/stderr are inherited. Windows native targets use a new console.\n",
            CXDEBUGGER_VERSION);
}

static void project_help(void)
{
    puts(
        "Project commands:\n"
        "  probe PATH            Detect file format and compatible backends\n"
        "  project               Show the configured next launch\n"
        "  project program PATH  Set program, preserving arguments\n"
        "  project args [ARG...]  Set arguments; no arguments clears them\n"
        "  project cwd DIR       Set working directory; \"\" inherits debugger cwd\n"
        "  project backend native|emul\n"
#ifdef __linux__
        "  project auto-pages on|off  Use mprotect for the next native ELF launch\n"
#endif
        "  project format auto|com|mz|pe32|pe64|elf32|elf64|macho32|macho64|hunk|lx|ne|dos-exe|prg|cpm-z80|cpm-8080|cbm-prg|s19-6800|s19-6809|dex|apk|cil|macho-i386|macho-arm|macho-x64|macho-arm64|macho-arm64e\n"
        "  project break entry|none|creation\n"
        "  start                 Launch the configured project (requires idle target)\n"
        "  restart               End and relaunch the last launched project\n"
        "Project changes affect start. Restart preserves the last launch's settings\n"
        "and arguments; it is not available for an attached target.");
}

static void breakpoint_help(void)
{
    puts(
        "Breakpoints (addresses default to current PC where optional):\n"
        "  break | b [ADDR] [--type software|hardware|hidden|trace|memory] [--temporary] [--disabled]\n"
        "  tbreak [ADDR] [--type TYPE] [--disabled]  Set a temporary breakpoint\n"
        "  hbreak ADDR [--temporary] [--disabled]\n"
        "  hiddenbreak [ADDR] [--temporary] [--disabled]\n"
        "  watch ADDR SIZE [r|w|rw] [--type hardware|hidden|memory] [--temporary] [--disabled]\n"
        "  bp [ADDR] [--type TYPE] [--access ACCESS] [--size N]  Toggle an exact match\n"
        "  break-support         List supported types, accesses, byte sizes/alignment\n"
        "  sw-opcodes            List supported software breakpoint encodings\n"
        "  breaks                List all breakpoints/watchpoints\n"
        "  condition ID [EXPR]   Set a quoted condition, omit EXPR to clear\n"
        "  logpoint ID [TEXT]    Set a quoted message, omit TEXT to clear\n"
        "  breakinfo ID          Show one breakpoint including flags/hit count\n"
        "  delete ID|all         Remove breakpoints/watchpoints\n"
        "  enable ID|all | disable ID|all\n"
        "  until ADDR [--type TYPE]  Run to an address; clean owned breakpoint on stop\n"
        "break/b/tbreak/hbreak/hiddenbreak accept --access execute|read|write|rw\n"
        "and --size N. Data access requires an explicit address and size. Execute\n"
        "is the default; its size is 1. Native x86 cannot do read-only watchpoints.\n"
        "Creation commands and bp accept --mode always|oneshot|count and --count N.\n"
        "Always is the default. One-shot deletes after one hit; Count deletes\n"
        "after N hits, stopping on each hit. --count N implies Count; N must be\n"
        "positive. tbreak/--temporary mean One-shot and conflict with other modes.\n"
        "Use breaks to find the current ID. A logpoint prints the message and continues.\n"
        "Example for x86-64 with breakpoint 2\n"
        "  condition 2 \"rdi >= 3\"\n"
        "  logpoint 2 \"allocation={rdi}\"\n"
#ifdef CXDEBUGGER_STORE
        "Set CXDEBUGGER_PERSIST=1 before starting the console or TUI to share native\n"
        "Linux profiles with the GUI. A pending watchpoint has no active address.\n"
        "After a heap block moves, run breaks again to check its new ID.\n"
#endif
        "Software creation and bp accept --opcode default|cc|f1|cd03|ud2|hlt.\n"
        "Explicit encodings require native x86 support; default keeps the backend\n"
        "default. Opcode bytes are separate from the Execute size (always 1).\n"
        "TYPE defaults to software. Hidden requires backend capability (currently\n"
        "emulator only): no guest code patch or guest debug-register programming.\n"
        "This does not hide emulation or timing effects.");
}

static void session_help(void)
{
    puts(
        "Session and execution:\n"
        "  open [--native|--emul] [--auto-pages] [--cwd DIR] [--format FORMAT]\n"
        "       [--break entry|none|creation] [--] PROGRAM [ARG...]\n"
        "  attach PID            Attach to a native process\n"
        "  end                   End session and keep this prompt\n"
        "  detach                Detach and leave target running\n"
        "  kill [CODE]           Terminate even an attached target (default code 0)\n"
        "  quit | q              Exit; terminate launched target, detach attached\n"
        "  continue | c | run    Resume; handle the pending exception\n"
        "  pass                  Resume and deliver the pending exception/signal\n"
        "  step | s [N]          Step N instructions (default 1); stop on debug events\n"
        "  pause | stop | trace-stop  Stop execution (or press Ctrl-C)\n"
        "  input TEXT            Send a line to an emulated program");
    puts("  status | capabilities | backends\n"
         "  processes [FILTER]    List native processes by PID, name or path\n"
#ifdef __linux__
         "  process [FILTER]      Show Linux process and ELF properties\n"
         "  maps [FILTER]         Show Linux mappings (end exclusive)\n"
#endif
         "While running, Ctrl-C interrupts. Interactive POSIX terminals also accept\n"
         "status, pause, stop, trace-stop, end, or quit. Piped commands execute sequentially.");
}

static void threads_help(void)
{
    puts("Threads\n"
         "  threads               List threads (* is selected)\n"
         "  thread TID            Select a thread for registers, stepping and PC\n"
         "  status                Compare current and selected TIDs");
}

#ifdef __linux__
static void bookmarks_help(void)
{
    puts(
        "Bookmarks\n"
        "  mark [list]           List Linux file-backed bookmarks\n"
        "  mark add ADDR|pc [LABEL] | mark rename ID LABEL\n"
        "  mark hex|disasm|delete ID");
}
#endif

static void help_topics(FILE *out)
{
    fputs("Usage: help [", out);
    for (size_t i = 0; cx_console_topics[i]; ++i)
        fprintf(out, "%s%s", i ? "|" : "", cx_console_topics[i]);
    fputs("] or ? TOPIC\n", out);
}

static void formats_help(void);

static void command_help(void)
{
    puts("Commands (numbers are decimal or 0x-prefixed hex):");
    session_help();
    puts("  cpu                   Show host CPU and virtualization capabilities");
    formats_help();
    threads_help();
    puts("Tracing:\n"
         "  trace [COUNT] [--file PATH] [--format TEMPLATE]\n"
         "  trace-settings        Show the last successfully started trace settings");
#ifdef __linux__
    bookmarks_help();
#endif
    project_help();
    breakpoint_help();
    cxdebugger_console_register_help();
    cxdebugger_console_memory_help();
    help_topics(stdout);
    puts("Quote paths/arguments containing spaces. No shell expansion is performed.");
}

static int known_command(const char *name)
{
    if (name[0] && !name[1] && strchr("bcdqrsx?", name[0])) return 1;
    for (size_t i = 0; cx_console_commands[i]; ++i)
        if (!strcmp(name, cx_console_commands[i])) return 1;
    return 0;
}

static void trace_help(void)
{
    puts(
        "trace [COUNT] [--file PATH] [--format TEMPLATE]\n"
        "Each invocation defaults to 1000 instructions, no file, and Address: 0x%PC%.\n"
        "--file creates a new file; an existing file is never replaced.\n"
        "One record describes each instruction before execution; no record follows exit.\n"
        "Tokens are case-insensitive: %PC%, %INDEX%, register names, and %% for percent.\n"
        "Example: trace 1000 --file \"trace output.txt\" --format \"EIP=%EIP%: EAX=%EAX%\"\n"
        "Narrow x86 aliases use their low bits; SP is 16-bit, ESP 32-bit, RSP 64-bit.\n"
        "Unknown/unavailable registers, line breaks, and invalid templates are rejected\n"
        "before execution. Pause/Ctrl-C stops tracing and shows the next PC.\n"
        "trace-settings shows the last\n"
        "successfully started settings; it does not change the next invocation's defaults.");
}

static int number(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long parsed;
    if (text == NULL || *text == '\0' || *text == '-' || *text == '+' || isspace((unsigned char)*text)) return 0;
    errno = 0;
    parsed = strtoull(text, &end, text[0] == '0' && (text[1] == 'x' || text[1] == 'X') ? 16 : 10);
    if (errno != 0 || *end != '\0') return 0;
    *value = (uint64_t)parsed;
    return 1;
}

static void formats_help(void)
{
    puts("  formats VALUE [8|16|32|64]   Show the same bits in multiple formats (.formats)\n"
         "      VALUE: decimal, 0x hex, @REGISTER or PC/SP +/- offset without spaces.\n"
         "      Default: @register or flag width, otherwise 64 bits.");
}

static void show_cpu(void)
{
    xxdebug_host_info host;
    xxdebug_get_host_info(&host);
    printf("Host CPU: %s %s\n", host.vendor[0] ? host.vendor : "unknown", host.brand);
    if (host.vendor[0])
        printf("Intel VT-x (VMX): %s\nAMD-V (SVM): %s\n",
               host.vmx ? "advertised" : "not advertised", host.svm ? "advertised" : "not advertised");
#ifdef __linux__
    printf("KVM device: %s\n", !host.kvm_device ? "not visible" : host.kvm_access ? "read/write permission" : "no read/write permission");
#endif
    puts("Host diagnostics only. No hypervisor backend is enabled by this command.");
}

static int format_value(console_state *state, const char *arg, uint64_t *value, xxwidgets_debugger_register_info *metadata)
{
    if (number(arg, value)) return 1;
    if (*arg == '-' && number(arg + 1, value) && *value <= (UINT64_C(1) << 63)) {
        *value = 0 - *value;
        return 1;
    }
    if (!state->debugger || !state->session || xxdebug_has_exited(state->debugger) || xxdebug_is_running(state->debugger)) return 0;
    if (*arg != '@') return cxdebugger_console_address(state->debugger, state->session, state->tid, arg, value);
    ++arg;
    if (!isalpha((unsigned char)*arg)) return 0;
    /* Use the displayed register, including segmented SP and IP in DOS. */
    xxwidgets_debugger_target target;
    xxwidgets_debugger_register_rows rows;
    if (xxwidgets_debugger_session_get_target(state->session, state->tid, &target) != XXWIDGETS_OK ||
        xxwidgets_debugger_format_registers(&target.cpu, &rows) != XXWIDGETS_OK) return 0;
    for (size_t i = 0; i < rows.count; ++i) {
        const char *a = arg, *b = rows.names[i];
        while (*a && toupper((unsigned char)*a) == toupper((unsigned char)*b)) { ++a; ++b; }
        if (*a || *b) continue;
        xxwidgets_debugger_register_info info;
        if (!xxwidgets_debugger_describe_register(target.cpu.arch, &rows.rows[i], &info) ||
            !info.available || !info.bits || info.bits > 64) return 0;
        const char *raw = rows.values[i];
        if (raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) raw += 2;
        if (!*raw || raw[strspn(raw, "0123456789abcdefABCDEF")]) return 0;
        errno = 0;
        *value = strtoull(raw, NULL, 16);
        if (errno) return 0;
        *metadata = info;
        return 1;
    }
    return cxdebugger_console_address(state->debugger, state->session, state->tid, arg, value);
}

static void show_formats(console_state *state, int argc, char **argv)
{
    uint64_t value, bits = 64;
    if (argc < 2 || argc > 3 || (argc == 3 && !number(argv[2], &bits)) ||
        (bits != 8 && bits != 16 && bits != 32 && bits != 64)) {
        formats_help();
        return;
    }
    xxwidgets_debugger_register_info info = {0};
    if (!format_value(state, argv[1], &value, &info)) {
        fputs("Invalid value or unavailable register. Type help formats.\n", stderr);
        return;
    }
    if (argc == 2 && info.kind == XXWIDGETS_REG_FIELD && info.parent && info.bits && info.bits < 8) {
        /* A status field is unsigned, even when its high bit is set. */
        value &= (UINT64_C(1) << info.bits) - 1;
        printf("Field: %s[", info.parent);
        if (info.bits > 1) printf("%u:", info.shift + info.bits - 1);
        printf("%u]\nHex: 0x%" PRIX64 "\nUnsigned: %" PRIu64 "\nBinary: ", info.shift, value, value);
        for (unsigned i = info.bits; i; --i) putchar((value >> (i - 1)) & 1 ? '1' : '0');
        putchar('\n');
        return;
    }
    if (argc == 2 && (info.bits == 8 || info.bits == 16 || info.bits == 32 || info.bits == 64))
        bits = info.bits;
    if (bits < 64) value &= (UINT64_C(1) << bits) - 1;
    char raw[19], buf[XXNUM_TEXT_SIZE], ascii[9] = {0};
    snprintf(raw, sizeof(raw), "0x%0*" PRIX64, (int)bits / 4, value);
    printf("Hex: %s\nUnsigned: %" PRIu64 "\nOctal: %" PRIo64 "\n", raw, value, value);
    printf("Signed: %s\n", xxwidgets_debug_number(raw, XXNUM_SIGNED, buf));
    printf("Binary: %s\n", xxwidgets_debug_number(raw, XXNUM_BINARY, buf));
    for (unsigned i = 0; i < bits / 8; ++i) {
        unsigned byte = (value >> (8 * i)) & 255;
        ascii[i] = byte >= 32 && byte <= 126 ? (char)byte : '.';
    }
    printf("ASCII (low byte first): %s\n", ascii);
    if (bits >= 32 && xxwidgets_debug_float((uint32_t)value, 4, buf, sizeof(buf))) printf("Float32 (low): %s\n", buf);
    if (bits == 64 && xxwidgets_debug_float(value, 8, buf, sizeof(buf))) printf("Float64: %s\n", buf);
}

static const char *mode_name(xxdebug_mode mode)
{
    switch (mode) {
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
        case XXDEBUG_MODE_X86_16: return "x86-16";
        case XXDEBUG_MODE_X86_32: return "x86-32";
        case XXDEBUG_MODE_X86_64: return "x86-64";
        default: return "unknown";
    }
}

static int report(xxdebug *debugger, const char *operation, xxdebug_status status)
{
    if (status == XXDEBUG_OK) return 1;
    fprintf(stderr, "%s: %s (%" PRId32 ")", operation, xxdebug_status_string(status), status);
    if (status == XXDEBUG_E_OS || (status == XXDEBUG_E_ACCESS && xxdebug_os_error(debugger) != 0)) {
        const char *detail = xxdebug_os_error_text(debugger);
        fprintf(stderr, "; OS error %" PRIu32, xxdebug_os_error(debugger));
        if (detail) fprintf(stderr, " (%s)", detail);
    }
    fputc('\n', stderr);
    return 0;
}

static const char *breakpoint_type_name(xxdebug_bp_type type)
{
    switch (type) {
        case XXDEBUG_BP_SOFTWARE: return "software";
        case XXDEBUG_BP_HW_EXECUTE:
        case XXDEBUG_BP_HW_READ:
        case XXDEBUG_BP_HW_WRITE:
        case XXDEBUG_BP_HW_ACCESS: return "hardware";
        case XXDEBUG_BP_HIDDEN:
        case XXDEBUG_BP_HIDDEN_READ:
        case XXDEBUG_BP_HIDDEN_WRITE:
        case XXDEBUG_BP_HIDDEN_ACCESS: return "hidden";
        case XXDEBUG_BP_TRACE: return "trace";
        case XXDEBUG_BP_MEMORY_EXECUTE:
        case XXDEBUG_BP_MEMORY_READ:
        case XXDEBUG_BP_MEMORY_WRITE:
        case XXDEBUG_BP_MEMORY_ACCESS: return "memory";
        default: return "unknown";
    }
}

enum {
    BP_EXECUTE = 0,
    BP_READ,
    BP_WRITE,
    BP_READ_WRITE
};

static const char *breakpoint_access_name(xxdebug_bp_type type)
{
    switch (type) {
        case XXDEBUG_BP_HW_READ:
        case XXDEBUG_BP_MEMORY_READ:
        case XXDEBUG_BP_HIDDEN_READ: return "read";
        case XXDEBUG_BP_HW_WRITE:
        case XXDEBUG_BP_MEMORY_WRITE:
        case XXDEBUG_BP_HIDDEN_WRITE: return "write";
        case XXDEBUG_BP_HW_ACCESS:
        case XXDEBUG_BP_MEMORY_ACCESS:
        case XXDEBUG_BP_HIDDEN_ACCESS: return "rw";
        default: return "execute";
    }
}

static int choose_breakpoint_access(const char *name, int *access)
{
    if (!strcmp(name, "execute") || !strcmp(name, "x")) *access = BP_EXECUTE;
    else if (!strcmp(name, "read") || !strcmp(name, "r")) *access = BP_READ;
    else if (!strcmp(name, "write") || !strcmp(name, "w")) *access = BP_WRITE;
    else if (!strcmp(name, "rw") || !strcmp(name, "read-write")) *access = BP_READ_WRITE;
    else return 0;
    return 1;
}

static xxdebug_bp_type breakpoint_access_type(xxdebug_bp_type mechanism, int access)
{
    if (access == BP_EXECUTE) return mechanism;
    if (mechanism == XXDEBUG_BP_HW_EXECUTE) return access == BP_READ ? XXDEBUG_BP_HW_READ : access == BP_WRITE ? XXDEBUG_BP_HW_WRITE : XXDEBUG_BP_HW_ACCESS;
    if (mechanism == XXDEBUG_BP_MEMORY_EXECUTE)
        return access == BP_READ ? XXDEBUG_BP_MEMORY_READ : access == BP_WRITE ? XXDEBUG_BP_MEMORY_WRITE : XXDEBUG_BP_MEMORY_ACCESS;
    if (mechanism == XXDEBUG_BP_HIDDEN) return access == BP_READ ? XXDEBUG_BP_HIDDEN_READ : access == BP_WRITE ? XXDEBUG_BP_HIDDEN_WRITE : XXDEBUG_BP_HIDDEN_ACCESS;
    return 0; /* Software instruction traps cannot watch data accesses. */
}

static int choose_breakpoint_type(const char *name, xxdebug_bp_type *type)
{
    if (!strcmp(name, "software")) *type = XXDEBUG_BP_SOFTWARE;
    else if (!strcmp(name, "hardware")) *type = XXDEBUG_BP_HW_EXECUTE;
    else if (!strcmp(name, "memory")) *type = XXDEBUG_BP_MEMORY_EXECUTE;
    else if (!strcmp(name, "trace")) *type = XXDEBUG_BP_TRACE;
    else if (!strcmp(name, "hidden")) *type = XXDEBUG_BP_HIDDEN;
    else return 0;
    return 1;
}

static int breakpoint_supported(xxdebug *debugger, uint64_t tid, xxdebug_bp_type type, uint64_t address, uint32_t size)
{
    xxdebug_bp_support support;
    xxdebug_status status = xxdebug_get_breakpoint_support(debugger, tid, type, &support);
    if (status == XXDEBUG_E_UNSUPPORTED) {
        fprintf(stderr, "%s %s breakpoints are unsupported by this backend.\n", breakpoint_type_name(type), breakpoint_access_name(type));
        return 0;
    }
    if (!report(debugger, "breakpoint support", status)) return 0;
    if ((size != 1 && size != 2 && size != 4 && size != 8) || !(support.sizes & size)) {
        fputs("Unsupported breakpoint size; supported byte sizes:", stderr);
        for (unsigned bytes = 1; bytes <= 8; bytes *= 2)
            if (support.sizes & bytes) fprintf(stderr, " %u", bytes);
        fputc('\n', stderr);
        return 0;
    }
    if (address > UINT64_MAX - (size - 1u)) {
        fputs("Invalid breakpoint address range: overflow.\n", stderr);
        return 0;
    }
    if (support.aligned && address % size) {
        fprintf(stderr, "Invalid breakpoint alignment: address must be a multiple of %" PRIu32 " bytes.\n", size);
        return 0;
    }
    return 1;
}

/* until is execution-only; data access and size options are not accepted. */
static int breakpoint_location(int argc, char **words, uint64_t *address, int *has_address, xxdebug_bp_type *type)
{
    int has_type = 0;
    *has_address = 0;
    *type = XXDEBUG_BP_SOFTWARE;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(words[i], "--type")) {
            if (has_type || ++i >= argc || !choose_breakpoint_type(words[i], type)) return 0;
            has_type = 1;
        } else {
            if (*has_address || !number(words[i], address)) return 0;
            *has_address = 1;
        }
    }
    return 1;
}

typedef struct console_breakpoint_options {
    uint64_t address;
    uint32_t size;
    xxdebug_bp_type type;
    xxdebug_bp_flags flags;
    xxdebug_bp_policy policy;
    xxdebug_sw_encoding encoding;
    int has_address;
} console_breakpoint_options;

static const char *software_encoding_name(xxdebug_sw_encoding encoding)
{
    static const char *const names[] = {"default", "cc", "f1", "cd03", "ud2", "hlt"};
    return encoding <= XXDEBUG_SW_HLT ? names[encoding] : "unknown";
}

static int choose_software_encoding(const char *name, xxdebug_sw_encoding *encoding)
{
    char normalized[24];
    static const struct {
        const char *name;
        xxdebug_sw_encoding encoding;
    } choices[] = {{"default", XXDEBUG_SW_DEFAULT},  {"cc", XXDEBUG_SW_INT3},
                   {"0xcc", XXDEBUG_SW_INT3},        {"int3", XXDEBUG_SW_INT3},
                   {"f1", XXDEBUG_SW_ICEBP},         {"0xf1", XXDEBUG_SW_ICEBP},
                   {"icebp", XXDEBUG_SW_ICEBP},      {"cd03", XXDEBUG_SW_INT3_LONG},
                   {"0xcd03", XXDEBUG_SW_INT3_LONG}, {"int3-long", XXDEBUG_SW_INT3_LONG},
                   {"ud2", XXDEBUG_SW_UD2},          {"0f0b", XXDEBUG_SW_UD2},
                   {"0x0f0b", XXDEBUG_SW_UD2},       {"hlt", XXDEBUG_SW_HLT},
                   {"f4", XXDEBUG_SW_HLT},           {"0xf4", XXDEBUG_SW_HLT}};
    size_t length = strlen(name);
    if (length >= sizeof(normalized)) return 0;
    for (size_t i = 0; i <= length; ++i) normalized[i] = (char)tolower((unsigned char)name[i]);
    for (size_t i = 0; i < sizeof(choices) / sizeof(choices[0]); ++i)
        if (!strcmp(normalized, choices[i].name)) {
            *encoding = choices[i].encoding;
            return 1;
        }
    return 0;
}

static int software_encoding_supported(xxdebug *debugger, uint64_t tid, xxdebug_sw_encoding encoding)
{
    uint32_t mask;
    if (encoding == XXDEBUG_SW_DEFAULT) return 1;
    if (!report(debugger, "software encodings", xxdebug_get_software_breakpoint_encodings(debugger, tid, &mask))) return 0;
    if (!(mask & (1u << encoding))) {
        fprintf(stderr, "Software opcode %s is unsupported by this target. Use sw-opcodes to list supported choices.\n", software_encoding_name(encoding));
        return 0;
    }
    return 1;
}

static void show_software_encodings(xxdebug *debugger, uint64_t tid)
{
    static const char *const bytes[] = {"auto", "CC", "F1", "CD03", "0F0B", "F4"};
    uint32_t mask;
    if (!report(debugger, "software encodings", xxdebug_get_software_breakpoint_encodings(debugger, tid, &mask))) return;
    for (xxdebug_sw_encoding i = XXDEBUG_SW_DEFAULT; i <= XXDEBUG_SW_HLT; ++i)
        if (mask & (1u << i)) printf("%s bytes=%s\n", software_encoding_name(i), bytes[i]);
}

static const char *breakpoint_mode_name(xxdebug_bp_hit_mode mode)
{
    switch (mode) {
        case XXDEBUG_BP_HIT_ONESHOT: return "oneshot";
        case XXDEBUG_BP_HIT_COUNT: return "count";
        default: return "always";
    }
}

static void print_breakpoint_policy(const xxdebug_bp_policy *policy, uint64_t hits)
{
    printf(" mode=%s limit=%" PRIu64 " remaining=", breakpoint_mode_name(policy->mode), policy->count);
    if (policy->mode == XXDEBUG_BP_HIT_ALWAYS) fputs("unlimited", stdout);
    else printf("%" PRIu64, hits < policy->count ? policy->count - hits : 0);
}

static int parse_breakpoint_options(int argc, char **words, console_breakpoint_options *options)
{
    int watch = !strcmp(words[0], "watch"), toggle = !strcmp(words[0], "bp");
    int fixed_hardware = !strcmp(words[0], "hbreak"), fixed_hidden = !strcmp(words[0], "hiddenbreak");
    int access = watch ? BP_WRITE : BP_EXECUTE, has_type = 0, has_access = 0, has_size = 0, operands_count = 0;
    int has_mode = 0, has_count = 0, has_opcode = 0;
    xxdebug_bp_type mechanism = watch || fixed_hardware ? XXDEBUG_BP_HW_EXECUTE : fixed_hidden ? XXDEBUG_BP_HIDDEN : XXDEBUG_BP_SOFTWARE;
    char *operands[3];
    uint64_t size;
    memset(options, 0, sizeof(*options));
    options->size = 1;
    if (!strcmp(words[0], "tbreak")) options->flags = XXDEBUG_BPF_TEMPORARY;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(words[i], "--type")) {
            if (has_type || fixed_hardware || fixed_hidden || ++i >= argc || !choose_breakpoint_type(words[i], &mechanism)) return 0;
            has_type = 1;
        } else if (!strcmp(words[i], "--access")) {
            if (watch || has_access || ++i >= argc || !choose_breakpoint_access(words[i], &access)) return 0;
            has_access = 1;
        } else if (!strcmp(words[i], "--size")) {
            if (watch || has_size || ++i >= argc || !number(words[i], &size) || size > UINT32_MAX) return 0;
            options->size = (uint32_t)size;
            has_size = 1;
        } else if (!strcmp(words[i], "--mode")) {
            if (has_mode || ++i >= argc) return 0;
            if (!strcmp(words[i], "always")) options->policy.mode = XXDEBUG_BP_HIT_ALWAYS;
            else if (!strcmp(words[i], "oneshot") || !strcmp(words[i], "one-shot")) options->policy.mode = XXDEBUG_BP_HIT_ONESHOT;
            else if (!strcmp(words[i], "count")) options->policy.mode = XXDEBUG_BP_HIT_COUNT;
            else return 0;
            has_mode = 1;
        } else if (!strcmp(words[i], "--count")) {
            if (has_count || ++i >= argc || !number(words[i], &options->policy.count) || !options->policy.count) return 0;
            has_count = 1;
        } else if (!strcmp(words[i], "--opcode")) {
            if (has_opcode || ++i >= argc || !choose_software_encoding(words[i], &options->encoding)) return 0;
            has_opcode = 1;
        } else if (!strcmp(words[i], "--temporary")) {
            if (toggle) return 0;
            options->flags |= XXDEBUG_BPF_TEMPORARY;
        } else if (!strcmp(words[i], "--disabled")) {
            if (toggle) return 0;
            options->flags |= XXDEBUG_BPF_DISABLED;
        } else {
            if (operands_count == 3 || words[i][0] == '-') return 0;
            operands[operands_count++] = words[i];
        }
    }
    if (watch) {
        if (operands_count < 2 || !number(operands[1], &size) || size > UINT32_MAX) return 0;
        options->size = (uint32_t)size;
        has_size = 1;
        if (operands_count == 3 && (!choose_breakpoint_access(operands[2], &access) || access == BP_EXECUTE)) return 0;
    } else if (operands_count > 1) return 0;
    if (operands_count) {
        if (!number(operands[0], &options->address)) return 0;
        options->has_address = 1;
    }
    if (fixed_hardware && !options->has_address) return 0;
    if (access != BP_EXECUTE && (!options->has_address || !has_size)) return 0;
    if (access == BP_EXECUTE && options->size != 1) return 0;
    if (options->flags & XXDEBUG_BPF_TEMPORARY) {
        if (has_count || (has_mode && options->policy.mode != XXDEBUG_BP_HIT_ONESHOT)) return 0;
        options->policy.mode = XXDEBUG_BP_HIT_ONESHOT;
    } else if (has_count && !has_mode) options->policy.mode = XXDEBUG_BP_HIT_COUNT;
    if (options->policy.mode == XXDEBUG_BP_HIT_COUNT) {
        if (!has_count) return 0;
    } else {
        if (has_count) return 0;
        options->policy.count = options->policy.mode == XXDEBUG_BP_HIT_ONESHOT ? 1 : 0;
    }
    if (options->policy.mode == XXDEBUG_BP_HIT_ONESHOT) options->flags |= XXDEBUG_BPF_TEMPORARY;
    options->type = breakpoint_access_type(mechanism, access);
    if (!options->type) return 0;
    if (options->encoding != XXDEBUG_SW_DEFAULT && options->type != XXDEBUG_BP_SOFTWARE) return 0;
    return 1;
}

static void show_breakpoint_support(xxdebug *debugger, uint64_t tid)
{
    const xxdebug_bp_type mechanisms[] = {XXDEBUG_BP_SOFTWARE, XXDEBUG_BP_HW_EXECUTE, XXDEBUG_BP_HIDDEN, XXDEBUG_BP_TRACE, XXDEBUG_BP_MEMORY_EXECUTE};
    for (size_t i = 0; i < sizeof(mechanisms) / sizeof(mechanisms[0]); ++i) {
        for (int access = BP_EXECUTE; access <= BP_READ_WRITE; ++access) {
            xxdebug_bp_type type = breakpoint_access_type(mechanisms[i], access);
            xxdebug_bp_support support;
            xxdebug_status status;
            if (!type) continue;
            status = xxdebug_get_breakpoint_support(debugger, tid, type, &support);
            if (status == XXDEBUG_E_UNSUPPORTED) continue;
            if (!report(debugger, "breakpoint support", status)) return;
            if (access == BP_EXECUTE) support.sizes = 1; /* Console execution size is fixed. */
            printf("%s access=%s sizes=", breakpoint_type_name(type), breakpoint_access_name(type));
            const char *separator = "";
            for (unsigned bytes = 1; bytes <= 8; bytes *= 2)
                if (support.sizes & bytes) {
                    printf("%s%u", separator, bytes);
                    separator = ",";
                }
            printf(" alignment=%s\n", support.aligned ? "size" : "none");
        }
    }
}

static void show_event(const console_state *state, const xxdebug_event *event)
{
    if (event->kind == XXDEBUG_EVENT_OUTPUT) {
        FILE *out = event->u.output.stream == 2 ? stderr : stdout;
        if (event->u.output.text != NULL) fwrite(event->u.output.text, 1, event->u.output.size, out);
        fflush(out);
        return;
    }
    printf("%s pid=%" PRIu64 " tid=%" PRIu64, xxdebug_event_name(event->kind), event->pid, event->tid);
    if (cx_event_has_pc(event, state->emulate)) printf(" at 0x%016" PRIx64, event->address);
    switch (event->kind) {
        case XXDEBUG_EVENT_PROCESS_CREATED:
        case XXDEBUG_EVENT_MODULE_LOADED:
            printf(" %s", mode_name(event->u.module.mode));
            if (event->u.module.path != NULL) printf(" %s", event->u.module.path);
            if (cx_event_has_entry(event, state->emulate)) printf(" entry=0x%" PRIx64, event->u.module.entry);
            break;
        case XXDEBUG_EVENT_PROCESS_EXITED:
        case XXDEBUG_EVENT_THREAD_EXITED: printf(" %s=%" PRId64, event->u.exit.signaled ? "signal" : "exit", event->u.exit.exit_code); break;
        case XXDEBUG_EVENT_BREAKPOINT:
        case XXDEBUG_EVENT_WATCHPOINT:
            printf(" id=%" PRIu32 " type=%s access=%s", event->u.breakpoint.id, breakpoint_type_name(event->u.breakpoint.type),
                   breakpoint_access_name(event->u.breakpoint.type));
            if (event->kind == XXDEBUG_EVENT_WATCHPOINT) {
                const char *operation = cx_watch_access(event);
                printf(" data=0x%" PRIx64, event->u.breakpoint.data_address);
                if (operation) printf(" operation=%s bytes=%" PRIu32, operation, event->u.breakpoint.data_size);
            }
            break;
        case XXDEBUG_EVENT_EXCEPTION: {
            const char *detail = xxdebug_emulator_error(state->debugger);
            printf(" %s (%s code=%" PRIu32 ")", detail ? detail : xxdebug_exception_name(event->u.exception.code),
                   state->emulate ? "emulator" : "native", event->u.exception.os_code);
            break;
        }
        default: break;
    }
    putchar('\n');
}

/* Only a terminal consumes control commands while executing. Piped commands
 * remain serialized, so a script's next command cannot cancel its own trace. */
static void execution_control(console_state *state, int *cancel)
{
    if (interrupted) {
        interrupted = 0;
        *cancel = 1;
    }
#ifndef _WIN32
    if (isatty(STDIN_FILENO)) {
        struct pollfd input = {STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) > 0 && (input.revents & POLLIN)) {
            char line[128], *begin, *end;
            if (!fgets(line, sizeof(line), stdin)) {
                clearerr(stdin);
                return;
            }
            if (!strchr(line, '\n') && !feof(stdin)) {
                int ch;
                while ((ch = getchar()) != '\n' && ch != EOF) {
                }
                fputs("Execution control command is too long.\n", stderr);
                return;
            }
            begin = line;
            while (isspace((unsigned char)*begin)) ++begin;
            end = begin + strlen(begin);
            while (end > begin && isspace((unsigned char)end[-1])) *--end = 0;
            if (!strcmp(begin, ".status") || !strcmp(begin, ".help")) ++begin;
            if (!strcmp(begin, "pause") || !strcmp(begin, "stop") || !strcmp(begin, "trace-stop")) *cancel = 1;
            else if (!strcmp(begin, "quit") || !strcmp(begin, "q")) state->quit_requested = *cancel = 1;
            else if (!strcmp(begin, "end")) state->end_requested = *cancel = 1;
            else if (!strcmp(begin, "help") || !strcmp(begin, "?") || !strcmp(begin, ".hh")) command_help();
            else if (!strcmp(begin, "trace-settings")) show_trace_settings(state);
            else if (!strcmp(begin, "status") && state->tracing) {
                printf("Backend: %s\nPID: %" PRIu64 "\nState: tracing\nSelected TID: %" PRIu64 "\nTrace progress: %" PRIu64 "/%" PRIu64 " instructions\n",
                       xxdebug_get_backend(state->debugger)->name, xxdebug_pid(state->debugger), state->tid, state->trace_count, state->trace_limit);
            } else if (!strcmp(begin, "status") || !strcmp(begin, "capabilities")) {
                char *words[] = {begin};
                (void)cxdebugger_console_target_command_ex(&state->labels, state->debugger, state->session, state->tid, 1, words);
            } else if (*begin) fputs("While executing, use status, help, trace-settings, pause/stop, end, quit, or Ctrl-C.\n", stderr);
            fflush(stdout);
        }
    }
#else
    (void)state;
#endif
}

/* Retain the requested resume mode through OUTPUT and other notifications.
 * In particular emulator OUTPUT may precede a deferred single-step/exit. */
static int wait_for_stop(console_state *state, int step, int startup, int tracing, int *cancel, xxdebug_event *stopped)
{
    xxdebug_event event;
    xxdebug_status status;
    for (;;) {
        execution_control(state, cancel);
        status = xxdebug_wait_event(state->debugger, &event, 20);
        if (status == XXDEBUG_E_TIMEOUT) {
            if (*cancel && !state->pending_interrupt && (!state->emulate || !step)) {
                if (!report(state->debugger, "interrupt", xxdebug_break(state->debugger))) return 0;
                state->pending_interrupt = 1;
            }
            continue;
        }
        if (!report(state->debugger, "wait", status)) return 0;
        if (state->pending_interrupt && event.kind == XXDEBUG_EVENT_BREAK_IN) {
            state->pending_interrupt = 0;
            if (!*cancel) {
                status = step ? xxdebug_step(state->debugger, state->tid) : xxdebug_continue(state->debugger, 0);
                if (!report(state->debugger, "resume after completed interrupt", status)) return 0;
                continue;
            }
        }
#ifdef CXDEBUGGER_STORE
        if (!tracing) profile_event(state, &event);
#endif
        if (!tracing || event.kind == XXDEBUG_EVENT_OUTPUT) show_event(state, &event);
#ifdef CXDEBUGGER_SYMBOLS
        if (!state->emulate) {
            state->refresh_symbols = 1;
            if (event.kind == XXDEBUG_EVENT_PROCESS_CREATED || (event.kind == XXDEBUG_EVENT_MODULE_LOADED && event.u.module.is_exec))
                cx_symbols_image(&state->symbols, event.u.module.path, event.u.module.base);
            else if (event.kind == XXDEBUG_EVENT_MODULE_UNLOADED)
                cx_symbols_remove(&state->symbols, event.u.module.base);
        }
#endif
        if (startup && event.kind == XXDEBUG_EVENT_PROCESS_CREATED && !*cancel) {
            state->tid = event.tid;
            if (!report(state->debugger, "continue to entry", xxdebug_continue(state->debugger, 0))) return 0;
            continue;
        }
        switch (event.kind) {
            case XXDEBUG_EVENT_OUTPUT:
            case XXDEBUG_EVENT_THREAD_CREATED:
            case XXDEBUG_EVENT_THREAD_EXITED:
            case XXDEBUG_EVENT_MODULE_LOADED:
            case XXDEBUG_EVENT_MODULE_UNLOADED:
                /* An exec changed the image after executing its syscall. It
                 * has no deferred SINGLE_STEP; don't silently skip entry. */
                if (tracing && (event.kind == XXDEBUG_EVENT_MODULE_LOADED || event.kind == XXDEBUG_EVENT_MODULE_UNLOADED)) {
                    *stopped = event;
                    return 1;
                }
                status = step ? xxdebug_step(state->debugger, state->tid) : xxdebug_continue(state->debugger, 0);
                if (!report(state->debugger, step ? "step" : "continue", status)) return 0;
                break;
            default:
                if (event.tid) state->tid = event.tid;
                *stopped = event;
                return 1;
        }
    }
}

static int current_pc(xxdebug *debugger, uint64_t tid, uint64_t *pc)
{
    xxdebug_mode mode;
    if (!report(debugger, "mode", xxdebug_get_mode(debugger, tid, &mode))) return 0;
    if (mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64) {
        xxdebug_cil_frame frame;
        if (!report(debugger, "registers", xxdebug_get_cil_frame(debugger, 0, &frame))) return 0;
        *pc = frame.pc;
    } else if (mode == XXDEBUG_MODE_DALVIK) {
        xxdebug_dex_frame frame;
        if (!report(debugger, "registers", xxdebug_get_dex_frame(debugger, 0, &frame, 0, NULL, 0))) return 0;
        *pc = frame.pc;
    } else if (mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809) {
        xxdebug_m680x_regs regs;
        if (!report(debugger, "registers", xxdebug_get_m680x_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_MOS6502) {
        xxdebug_mos6502_regs regs;
        if (!report(debugger, "registers", xxdebug_get_mos6502_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_SPU) {
        xxdebug_spu_regs regs;
        if (!report(debugger, "registers", xxdebug_get_spu_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_IA64) {
        xxdebug_ia64_regs regs;
        if (!report(debugger, "registers", xxdebug_get_ia64_regs(debugger, tid, &regs))) return 0;
        *pc = regs.ip;
    } else if (mode == XXDEBUG_MODE_SPARC32 || mode == XXDEBUG_MODE_SPARC64) {
        xxdebug_sparc_regs regs;
        if (!report(debugger, "registers", xxdebug_get_sparc_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_RISCV32 || mode == XXDEBUG_MODE_RISCV64) {
        xxdebug_riscv_regs regs;
        if (!report(debugger, "registers", xxdebug_get_riscv_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_PPC32_BE || mode == XXDEBUG_MODE_PPC32_LE || mode == XXDEBUG_MODE_PPC64_BE || mode == XXDEBUG_MODE_PPC64_LE) {
        xxdebug_ppc_regs regs;
        if (!report(debugger, "registers", xxdebug_get_ppc_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_Z80 || mode == XXDEBUG_MODE_8080) {
        xxdebug_z80_regs regs;
        if (!report(debugger, "registers", xxdebug_get_z80_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_M68K) {
        xxdebug_m68k_regs regs;
        if (!report(debugger, "registers", xxdebug_get_m68k_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_MIPS32 || mode == XXDEBUG_MODE_MIPS32_BE) {
        xxdebug_mips_regs regs;
        if (!report(debugger, "registers", xxdebug_get_mips_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_MIPS64 || mode == XXDEBUG_MODE_MIPS64_BE) {
        xxdebug_mips64_regs regs;
        if (!report(debugger, "registers", xxdebug_get_mips64_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        xxdebug_arm32_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm32_regs(debugger, tid, &regs))) return 0;
        *pc = regs.r[15];
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        xxdebug_arm64_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm64_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    } else {
        xxdebug_x86_regs regs;
        if (!report(debugger, "registers", xxdebug_get_regs(debugger, tid, &regs))) return 0;
        *pc = regs.pc;
    }
    return 1;
}

#ifdef __linux__
static void show_process(xxdebug *debugger, uint64_t tid, char *filter)
{
    xxdebug_mode mode;
    if (!report(debugger, "mode", xxdebug_get_mode(debugger, tid, &mode))) return;
    cx_process_context ctx = {xxdebug_pid(debugger), tid, 0, 0, 8};
    if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        xxdebug_arm32_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm32_regs(debugger, tid, &regs))) return;
        ctx.pc = regs.r[15];
        ctx.sp = regs.r[13];
        ctx.width = 4;
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        xxdebug_arm64_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm64_regs(debugger, tid, &regs))) return;
        ctx.pc = regs.pc;
        ctx.sp = regs.sp;
    } else {
        xxdebug_x86_regs regs;
        if (!report(debugger, "registers", xxdebug_get_regs(debugger, tid, &regs))) return;
        ctx.pc = regs.pc;
        ctx.sp = regs.gpr[XXDEBUG_X86_RSP];
        ctx.width = mode == XXDEBUG_MODE_X86_32 ? 4 : 8;
    }
    if (!cx_read_process(&ctx, print_property, filter)) puts("Cannot read process properties.");
}
#endif

static int register_matches(const char *text, const char *filter)
{
    if (!filter || !*filter) return 1;
    for (; *text; ++text) {
        size_t i = 0;
        while (filter[i] && text[i] && tolower((unsigned char)text[i]) == tolower((unsigned char)filter[i])) ++i;
        if (!filter[i]) return 1;
    }
    return 0;
}

static void show_regs(xxdebug *debugger, uint64_t tid, const xxwidgets_debugger_session *session, int view, const char *filter)
{
    static const char *const names[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    xxdebug_mode mode;
    unsigned i;
    if (!report(debugger, "mode", xxdebug_get_mode(debugger, tid, &mode))) return;
    printf("%s thread=%" PRIu64 "\n", mode_name(mode), tid);
    if (view || mode == XXDEBUG_MODE_SPARC32 || mode == XXDEBUG_MODE_SPARC64 || mode == XXDEBUG_MODE_RISCV32 || mode == XXDEBUG_MODE_RISCV64 || mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64 || mode == XXDEBUG_MODE_DALVIK || mode == XXDEBUG_MODE_MC6800 || mode == XXDEBUG_MODE_MC6809 || mode == XXDEBUG_MODE_MOS6502 || mode == XXDEBUG_MODE_SPU || mode == XXDEBUG_MODE_IA64 || mode == XXDEBUG_MODE_PPC32_BE || mode == XXDEBUG_MODE_PPC32_LE || mode == XXDEBUG_MODE_PPC64_BE ||
        mode == XXDEBUG_MODE_PPC64_LE || mode == XXDEBUG_MODE_Z80 || mode == XXDEBUG_MODE_8080 || mode == XXDEBUG_MODE_M68K || mode == XXDEBUG_MODE_MIPS32 ||
        mode == XXDEBUG_MODE_MIPS32_BE || mode == XXDEBUG_MODE_MIPS64 || mode == XXDEBUG_MODE_MIPS64_BE) {
        xxwidgets_debugger_target target;
        xxwidgets_debugger_register_rows rows;
        if (xxwidgets_debugger_session_get_target(session, tid, &target) != XXWIDGETS_OK ||
            xxwidgets_debugger_format_registers(&target.cpu, &rows) != XXWIDGETS_OK) {
            fputs("Cannot read registers.\n", stderr);
            return;
        }
        if (view == 2) {
            unsigned matches = 0;
            for (i = 0; i < rows.count; ++i) {
                char summary[192] = {0};
                (void)xxwidgets_debugger_snapshot_summary(&target.cpu, &rows.rows[i], summary, sizeof(summary));
                for (char *p = summary; *p; ++p) if (*p == '\n') *p = ' ';
                if (!register_matches(rows.names[i], filter) && !register_matches(rows.values[i], filter) &&
                    !register_matches(summary, filter)) continue;
                printf("%-8s %-16s %s\n", rows.names[i], rows.values[i], summary);
                ++matches;
            }
            if (filter && !matches) puts("No matching registers.");
            return;
        }
        for (i = 0; i < rows.count; ++i)
            printf("%-4s %s%c", rows.names[i], rows.values[i], i % 4 == 3 || i + 1 == rows.count ? '\n' : ' ');
    } else if (mode == XXDEBUG_MODE_ARM_A32 || mode == XXDEBUG_MODE_ARM_T32) {
        xxdebug_arm32_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm32_regs(debugger, tid, &regs))) return;
        for (i = 0; i < 13; ++i) printf("r%-2u %08" PRIx32 "%c", i, regs.r[i], i % 4 == 3 || i == 12 ? '\n' : ' ');
        printf("sp  %08" PRIx32 " lr  %08" PRIx32 " pc  %08" PRIx32 " cpsr %08" PRIx32 "\n",
               regs.r[13], regs.r[14], regs.r[15], regs.cpsr);
    } else if (mode == XXDEBUG_MODE_ARM64 || mode == XXDEBUG_MODE_ARM64E) {
        xxdebug_arm64_regs regs;
        if (!report(debugger, "registers", xxdebug_get_arm64_regs(debugger, tid, &regs))) return;
        for (i = 0; i < 31; ++i) printf("x%-2u %016" PRIx64 "%c", i, regs.x[i], i % 3 == 2 || i == 30 ? '\n' : ' ');
        printf("sp  %016" PRIx64 " pc  %016" PRIx64 " cpsr %08" PRIx32 "\n", regs.sp, regs.pc, regs.cpsr);
        printf("fpsr %08" PRIx32 " fpcr %08" PRIx32 "\n", regs.fpsr, regs.fpcr);
    } else {
        xxdebug_x86_regs regs;
        if (!report(debugger, "registers", xxdebug_get_regs(debugger, tid, &regs))) return;
        for (i = 0; i < XXDEBUG_X86_GPR_COUNT; ++i) printf("%-3s %016" PRIx64 "%c", names[i], regs.gpr[i], i % 3 == 2 || i == 15 ? '\n' : ' ');
        printf("ip  %016" PRIx64 " pc  %016" PRIx64 " flags %016" PRIx64 "\n", regs.ip, regs.pc, regs.flags);
    }
}

#ifdef __linux__
typedef struct {
    uint64_t address, remaining;
    const char *label;
    int readable;
} inspect_region;

static void inspect_mapping(const cx_linux_region *row, void *user)
{
    inspect_region *r = user;
    if (r->address < row->start || r->address >= row->end) return;
    r->remaining = row->end - r->address;
    r->readable = row->perms[0] == 'r';
    printf("%s 0x%" PRIx64 "  %s  ", r->label, r->address, row->perms);
    char path[8192];
    snprintf(path, sizeof(path), "%s", *row->path ? row->path : "[anonymous]");
    cxdebugger_clean_label(path);
    fputs(path, stdout);
    uint64_t delta = r->address - row->start;
    if (row->inode && delta <= UINT64_MAX - row->offset) printf("  file+0x%" PRIx64, row->offset + delta);
    else printf("  region+0x%" PRIx64, delta);
    putchar('\n');
}
#endif

static void inspect_integer(const unsigned char *data, size_t width, int big_endian)
{
    char raw[XXNUM_RAW_SIZE], u[XXNUM_TEXT_SIZE], d[XXNUM_TEXT_SIZE];
    if (!xxwidgets_debug_memory_number(data, width, big_endian, raw)) return;
    printf("%zu bit %s  %s  unsigned=%s  signed=%s\n", width * 8, big_endian ? "BE" : "LE", raw,
           xxwidgets_debug_number(raw, XXNUM_UNSIGNED, u), xxwidgets_debug_number(raw, XXNUM_SIGNED, d));
}

static void inspect_memory(console_state *state, const char *arg, size_t requested, int symbols)
{
    xxwidgets_debugger_target target;
    xxwidgets_status result = xxwidgets_debugger_session_get_target(state->session, state->tid, &target);
    if (result != XXWIDGETS_OK) {
        fprintf(stderr, "Inspect: %s\n", xxwidgets_status_string(result));
        return;
    }
    uint64_t address;
    if (!cxdebugger_console_address(state->debugger, state->session, state->tid, arg, &address)) {
        fputs("Usage: inspect [--symbols] ADDR|pc|sp|REGISTER[+/-OFFSET] [N:1..16]\n", stderr);
        return;
    }
    unsigned char data[CX_PATH_PREVIEW_BYTES];
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&target.cpu);
    size_t width = profile ? profile->address_size : 0;
    uint64_t limit = width == 2 ? UINT16_MAX : width == 4 ? UINT32_MAX : UINT64_MAX;
    if (address > limit) {
        fputs("Address exceeds target width.\n", stderr);
        return;
    }
    size_t size = limit - address < sizeof(data) - 1 ? (size_t)(limit - address + 1) : sizeof(data);
#ifdef __linux__
    if (!state->emulate) {
        inspect_region region = {address, 0, "Mapping", 0};
        if (!cx_read_maps(xxdebug_pid(state->debugger), inspect_mapping, &region)) {
            fputs("Cannot read process mappings.\n", stderr);
            return;
        }
        if (!region.readable) {
            fputs(region.remaining ? "Mapping has no read permission.\n" : "Address is unmapped.\n", stderr);
            return;
        }
        if (region.remaining < size) size = (size_t)region.remaining;
    }
#endif
    size_t available = size;
    if (size > CX_PREVIEW_BYTES) size = CX_PREVIEW_BYTES;
    if (requested > size) {
        fputs("Requested integer crosses the address or mapping boundary.\n", stderr);
        return;
    }
    if (requested) size = requested;
    size_t done = 0;
    xxdebug_status status = xxdebug_read_memory(state->debugger, address, data, size, &done);
    if (!report(state->debugger, "inspect", status) && !done) return;
    if (!done || done > size) {
        fputs("No readable bytes.\n", stderr);
        return;
    }
    printf("Address 0x%" PRIx64 "  %zu %s  %s", address, done, done == 1 ? "byte" : "bytes", target.big_endian ? "BE" : "LE");
    if (symbols) cxdebugger_console_append_symbol(&state->labels, state->debugger, address);
    putchar('\n');
    if (requested) {
        if (done != requested) {
            fprintf(stderr, "Incomplete integer: expected %zu bytes, read %zu.\n", requested, done);
            return;
        }
        inspect_integer(data, requested, target.big_endian);
        if (requested > 1) inspect_integer(data, requested, !target.big_endian);
        return;
    }
    for (size_t n = 1; n <= 8 && n <= done; n *= 2) {
        uint64_t value = 0;
        for (size_t i = 0; i < n; ++i)
            value = (value << 8) | data[target.big_endian ? i : n - 1 - i];
        uint64_t sign = UINT64_C(1) << (8 * n - 1);
        /* Print the magnitude explicitly, including INT64_MIN. */
        int negative = (value & sign) != 0;
        uint64_t magnitude = negative ? ((~value & (sign - 1)) + 1) : value;
        printf("%2u bit  0x%0*" PRIX64 "  unsigned=%" PRIu64 "  signed=%s%" PRIu64,
               (unsigned)(n * 8), (int)(n * 2), value, value, negative ? "-" : "", magnitude);
        if (symbols && n == width && n >= 4)
            cxdebugger_console_append_symbol(&state->labels, state->debugger, cxdebugger_stack_code_address(&target.cpu, value));
        putchar('\n');
#ifdef __linux__
        if (!state->emulate && n == width && value) {
            inspect_region pointer = {value, 0, "Possible pointer", 0};
            (void)cx_read_maps(xxdebug_pid(state->debugger), inspect_mapping, &pointer);
        }
#endif
    }
    /* Read beyond the numeric sample only to find the end of a path,
     * respecting both the target address width and the current mapping. */
    if (available > done && cxdebugger_path_prefix(data, done)) {
        size_t extra = 0;
        (void)xxdebug_read_memory(state->debugger, address + done, data + done, available - done, &extra);
        if (extra <= available - done) done += extra;
    }
    char preview[CX_PREVIEW_SIZE];
    const char *encoding = cxdebugger_string_preview(preview, data, done);
    if (encoding) printf("Encoding %s\n", encoding);
    if (*preview) printf("Text %s\n", preview);
}

static void show_memory(xxdebug *debugger, uint64_t address, size_t size)
{
    unsigned char bytes[4096];
    size_t done = 0, row, i;
    xxdebug_status status = xxdebug_read_memory(debugger, address, bytes, size, &done);
    for (row = 0; row < done; row += 16) {
        printf("%016" PRIx64 "  ", address + row);
        for (i = 0; i < 16; ++i) {
            if (row + i < done) printf("%02x ", bytes[row + i]);
            else fputs("   ", stdout);
        }
        fputs(" |", stdout);
        for (i = row; i < row + 16 && i < done; ++i) putchar(bytes[i] >= 32 && bytes[i] < 127 ? bytes[i] : '.');
        puts("|");
    }
    report(debugger, "read memory", status);
    if (status == XXDEBUG_OK && done != size) fprintf(stderr, "Read %zu of %zu requested bytes.\n", done, size);
}

#ifdef CXDEBUGGER_SYMBOLS
static const char *native_label(void *context, uint64_t address, int qualified)
{
    console_state *state = context;
    if (state->emulate || !state->debugger) return NULL;
    if (state->refresh_symbols) {
        cx_symbols_sync_native(&state->symbols, state->debugger);
        state->refresh_symbols = 0;
    }
    cx_symbols_console_name(&state->symbols, address, qualified, state->symbol_text);
    return state->symbol_text;
}
#endif

static void show_disasm(cx_console_labels *labels, xxdebug *debugger, uint64_t tid, uint64_t address, uint64_t count, int symbols)
{
    uint64_t i;
    xxdebug_mode mode;
    if (!report(debugger, "mode", xxdebug_get_mode(debugger, tid, &mode))) return;
    uint64_t end = mode == XXDEBUG_MODE_DALVIK ? xxdebug_dex_range_end(debugger, address, 1) :
                   mode == XXDEBUG_MODE_CIL32 || mode == XXDEBUG_MODE_CIL64 ? xxdebug_cil_range_end(debugger, address, 1) :
                   xxdebug_emulated_range_end(debugger, address, 1);
    for (i = 0; i < count && (!end || address < end); ++i) {
        char text[256];
        uint32_t length = 0;
        if (!report(debugger, "disassemble", xxdebug_disassemble(debugger, address, mode, text, sizeof(text), &length))) return;
        printf("%016" PRIx64 "  %s", address, text);
        if (symbols) cxdebugger_console_append_symbol(labels, debugger, address);
        putchar('\n');
        if (length == 0 || address > UINT64_MAX - length) break;
        address += length;
    }
}

static void show_threads(xxdebug *debugger, uint64_t selected)
{
    uint64_t *tids;
    size_t count = 0, actual = 0, i;
    if (!report(debugger, "threads", xxdebug_list_threads(debugger, NULL, 0, &count))) return;
    if (count == 0) {
        puts("No threads.");
        return;
    }
    if (count > SIZE_MAX / sizeof(*tids)) {
        fputs("Thread count is too large.\n", stderr);
        return;
    }
    tids = (uint64_t *)malloc(count * sizeof(*tids));
    if (tids == NULL) {
        fputs("Out of memory.\n", stderr);
        return;
    }
    if (report(debugger, "threads", xxdebug_list_threads(debugger, tids, count, &actual))) {
        for (i = 0; i < actual && i < count; ++i) printf("%c %" PRIu64 "\n", tids[i] == selected ? '*' : ' ', tids[i]);
    }
    free(tids);
}

static void show_breakpoints(xxdebug *debugger)
{
    xxdebug_breakpoint *items;
    size_t count = 0, actual = 0, i;
    if (!report(debugger, "breakpoints", xxdebug_list_breakpoints(debugger, NULL, 0, &count))) return;
    xxdebug_page_stats stats = xxdebug_get_page_stats(debugger);
    if (stats.arms)
        printf("Memory session: arms=%" PRIu64 " retries=%" PRIu64 " mapping-checks=%" PRIu64 "\n",
               stats.arms, stats.retries, stats.mapping_checks);
    if (count == 0) {
        puts("No breakpoints.");
        return;
    }
    if (count > SIZE_MAX / sizeof(*items)) {
        fputs("Breakpoint count is too large.\n", stderr);
        return;
    }
    items = (xxdebug_breakpoint *)malloc(count * sizeof(*items));
    if (items == NULL) {
        fputs("Out of memory.\n", stderr);
        return;
    }
    if (report(debugger, "breakpoints", xxdebug_list_breakpoints(debugger, items, count, &actual))) {
        xxdebug_page_info info = {0};
        xxdebug_page_issue issue = {0};
        int pages = 0;
        for (i = 0; i < actual && i < count; ++i) {
            if (items[i].enabled && items[i].type >= XXDEBUG_BP_MEMORY_READ && items[i].type <= XXDEBUG_BP_MEMORY_ACCESS) {
                pages = xxdebug_get_page_info_ex(debugger, &info, &issue);
                break;
            }
        }
        for (i = 0; i < actual && i < count; ++i) {
            const xxdebug_breakpoint *bp = &items[i];
            xxdebug_bp_policy policy;
            xxdebug_sw_encoding encoding;
            if (!report(debugger, "breakpoint policy", xxdebug_get_breakpoint_policy(debugger, bp->id, &policy))) break;
            if (!report(debugger, "breakpoint encoding", xxdebug_get_breakpoint_encoding(debugger, bp->id, &encoding))) break;
            printf("%" PRIu32 " %-8s %016" PRIx64 " size=%" PRIu32 " %s hits=%" PRIu64 " access=%s", bp->id, breakpoint_type_name(bp->type), bp->address, bp->size,
                   bp->enabled ? "enabled" : "disabled", bp->hit_count, breakpoint_access_name(bp->type));
            if (bp->enabled && bp->type >= XXDEBUG_BP_MEMORY_READ && bp->type <= XXDEBUG_BP_MEMORY_ACCESS && !xxdebug_has_exited(debugger)) {
                if (pages) printf(" monitor=mprotect pages=%" PRIu64, info.page_count);
                else printf(" monitor=single-step reason=\"%s\"", info.reason);
            }
            if (issue.breakpoint_id && issue.breakpoint_id == bp->id) {
                fputs(" blocks-mprotect", stdout);
                if (issue.page_size) printf(" page=0x%" PRIx64, issue.page_address);
            }
            print_breakpoint_policy(&policy, bp->hit_count);
            if (bp->type == XXDEBUG_BP_SOFTWARE) printf(" opcode=%s", software_encoding_name(encoding));
            putchar('\n');
        }
    }
    free(items);
}

static int choose_format(const char *name, xxdebug_format *format)
{
    static const struct {
        const char *name;
        xxdebug_format value;
    } formats[] = {{"auto", XXDEBUG_FORMAT_AUTO}, {"com", XXDEBUG_FORMAT_COM},     {"mz", XXDEBUG_FORMAT_MZ},      {"pe32", XXDEBUG_FORMAT_PE32},
                   {"pe64", XXDEBUG_FORMAT_PE64}, {"elf32", XXDEBUG_FORMAT_ELF32}, {"elf64", XXDEBUG_FORMAT_ELF64},
               {"macho32", XXDEBUG_FORMAT_MACHO32}, {"macho64", XXDEBUG_FORMAT_MACHO64}, {"hunk", XXDEBUG_FORMAT_AMIGA_HUNK},
               {"lx", XXDEBUG_FORMAT_OS2_LX}, {"ne", XXDEBUG_FORMAT_WINDOWS_NE}, {"dos-exe", XXDEBUG_FORMAT_DOS_EXE}, {"prg", XXDEBUG_FORMAT_ATARI_PRG},
               {"cpm-z80", XXDEBUG_FORMAT_CPM_Z80}, {"cpm-8080", XXDEBUG_FORMAT_CPM_8080}, {"cbm-prg", XXDEBUG_FORMAT_CBM_PRG},
               {"s19-6800", XXDEBUG_FORMAT_S19_6800}, {"s19-6809", XXDEBUG_FORMAT_S19_6809},
               {"dex", XXDEBUG_FORMAT_DEX}, {"apk", XXDEBUG_FORMAT_APK}, {"cil", XXDEBUG_FORMAT_CIL},
               {"macho-i386", XXDEBUG_FORMAT_MACHO_I386}, {"macho-arm", XXDEBUG_FORMAT_MACHO_ARM}, {"macho-x64", XXDEBUG_FORMAT_MACHO_X64}, {"macho-arm64", XXDEBUG_FORMAT_MACHO_ARM64}, {"macho-arm64e", XXDEBUG_FORMAT_MACHO_ARM64E}};
    size_t i;
    for (i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
        if (strcmp(name, formats[i].name) == 0) {
            *format = formats[i].value;
            return 1;
        }
    }
    return 0;
}

static const char *format_name(xxdebug_format format)
{
    static const char *const names[] = {"auto", "com", "mz", "pe32", "pe64", "elf32", "elf64", "macho32", "macho64", "hunk", "lx", "ne", "dos-exe", "prg", "cpm-z80", "cpm-8080", "cbm-prg", "s19-6800", "s19-6809", "dex", "apk", "cil", "macho-i386", "macho-arm", "macho-x64", "macho-arm64", "macho-arm64e"};
    return (unsigned)format < sizeof(names) / sizeof(names[0]) ? names[format] : "unknown";
}

static const char *initial_break_name(xxwidgets_debugger_initial_breakpoint breakpoint)
{
    return breakpoint == XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT ? "entry" : breakpoint == XXWIDGETS_DEBUGGER_BREAK_NONE ? "none" : "creation";
}

static int choose_initial_break(const char *text, xxwidgets_debugger_initial_breakpoint *breakpoint)
{
    if (!strcmp(text, "entry")) *breakpoint = XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT;
    else if (!strcmp(text, "none")) *breakpoint = XXWIDGETS_DEBUGGER_BREAK_NONE;
    else if (!strcmp(text, "creation") || !strcmp(text, "start")) *breakpoint = XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION;
    else return 0;
    return 1;
}

static void project_clear(console_project *project)
{
    for (int i = 0; i < project->argc; ++i) free(project->argv[i]);
    free(project->argv);
    memset(project, 0, sizeof(*project));
}

/* Allocate the complete replacement before freeing any previous strings. */
static int project_arguments(console_project *project, const char *program, int argc, char *const *arguments)
{
    char **argv;
    size_t length = strlen(program);
    if (length >= sizeof(project->program) || argc < 0 || argc > 65534) {
        fputs("Program path or argument list is too long.\n", stderr);
        return 0;
    }
    argv = calloc((size_t)argc + 2, sizeof(*argv));
    if (!argv) {
        fputs("Out of memory.\n", stderr);
        return 0;
    }
    for (int i = 0; i <= argc; ++i) {
        const char *source = i ? arguments[i - 1] : program;
        argv[i] = malloc(strlen(source) + 1);
        if (!argv[i]) {
            for (int j = 0; j < i; ++j) free(argv[j]);
            free(argv);
            fputs("Out of memory.\n", stderr);
            return 0;
        }
        strcpy(argv[i], source);
    }
    /* program can alias project->program or project->argv[0]. */
    memmove(project->program, argv[0], length + 1);
    for (int i = 0; i < project->argc; ++i) free(project->argv[i]);
    free(project->argv);
    project->argv = argv;
    project->argc = argc + 1;
    return 1;
}

static int project_copy(console_project *destination, const console_project *source)
{
    console_project copy = *source;
    copy.argv = NULL;
    copy.argc = 0;
    if (!project_arguments(&copy, source->program, source->argc > 0 ? source->argc - 1 : 0, source->argc > 0 ? source->argv + 1 : NULL)) return 0;
    project_clear(destination);
    *destination = copy;
    return 1;
}

static void quoted_argument(const char *text)
{
    putchar('"');
    for (; *text; ++text) {
        if (*text == '"' || *text == '\\') putchar('\\');
        if (*text == '\n') fputs("\\n", stdout);
        else if (*text == '\r') fputs("\\r", stdout);
        else if (*text == '\t') fputs("\\t", stdout);
        else putchar((unsigned char)*text);
    }
    putchar('"');
}

static void show_project(const console_project *project)
{
    printf("Project:\nProgram: %s\nArguments (%d):", project->program[0] ? project->program : "(unset)", project->argc > 0 ? project->argc - 1 : 0);
    for (int i = 1; i < project->argc; ++i) {
        putchar(' ');
        quoted_argument(project->argv[i]);
    }
    printf("\nWorking directory: %s\nBackend: %s\nFormat: %s\nInitial break: %s\n", project->cwd[0] ? project->cwd : "(inherit)", project->emulate ? "emul" : "native",
           format_name(project->format), initial_break_name(project->breakpoint));
#ifdef __linux__
    printf("Auto-pages: %s\n", project->auto_pages ? "on" : "off");
#endif
}

static void probe_project(const char *path)
{
    xxwidgets_debugger_project_info info;
    xxwidgets_status status = xxwidgets_debugger_xxdebug_probe_project(path, &info, NULL);
    if (status != XXWIDGETS_OK) {
        fprintf(stderr, "Probe: %s\n", xxwidgets_status_string(status));
        return;
    }
    printf("Target: %s\nFormat: %s\nAvailable backends:%s%s%s\n", info.target[0] ? info.target : "unknown", format_name((xxdebug_format)info.format),
           info.backends & XXWIDGETS_DEBUGGER_PROJECT_NATIVE ? " native" : "", info.backends & XXWIDGETS_DEBUGGER_PROJECT_EMULATOR ? " emul" : "",
           info.backends & (XXWIDGETS_DEBUGGER_PROJECT_NATIVE | XXWIDGETS_DEBUGGER_PROJECT_EMULATOR) ? "" :
           info.backends & XXWIDGETS_DEBUGGER_PROJECT_CBM_ALTERNATE ? " emul (cbm-prg only)" : " none");
    if (info.message[0]) puts(info.message);
    if (info.backends & XXWIDGETS_DEBUGGER_PROJECT_CBM_ALTERNATE)
        puts("Alternate emulator format: cbm-prg (MOS 6502 at 0x1A60)");
    if (info.dos_exe_available) puts("Alternate emulator format: dos-exe (real-mode DOS entry)");
}

static void project_command(console_state *state, int argc, char **words)
{
    console_project *project = &state->project;
    if (argc == 1) {
        show_project(project);
        return;
    }
    if (!strcmp(words[1], "args")) {
        if (!project_arguments(project, project->program, argc - 2, words + 2)) return;
    } else if (argc != 3) goto syntax;
    else if (!strcmp(words[1], "program")) {
        if (!*words[2]) {
            fputs("Project program must not be empty.\n", stderr);
            return;
        }
        if (!project_arguments(project, words[2], project->argc > 0 ? project->argc - 1 : 0, project->argc > 0 ? project->argv + 1 : NULL)) return;
    } else if (!strcmp(words[1], "cwd")) {
        if (strlen(words[2]) >= sizeof(project->cwd)) goto syntax;
        strcpy(project->cwd, words[2]);
    } else if (!strcmp(words[1], "backend")) {
        if (!strcmp(words[2], "native")) project->emulate = 0;
        else if (!strcmp(words[2], "emul")) {
            project->emulate = 1;
            project->auto_pages = 0;
        } else goto syntax;
#ifdef __linux__
    } else if (!strcmp(words[1], "auto-pages")) {
        if (!strcmp(words[2], "off")) project->auto_pages = 0;
        else if (!strcmp(words[2], "on")) {
            if (project->emulate) {
                fputs("Auto-pages requires a native Linux project.\n", stderr);
                return;
            }
            project->auto_pages = 1;
        } else goto syntax;
#endif
    } else if (!strcmp(words[1], "format")) {
        if (!choose_format(words[2], &project->format)) goto syntax;
    } else if (!strcmp(words[1], "break")) {
        if (!choose_initial_break(words[2], &project->breakpoint)) goto syntax;
    } else goto syntax;
    puts("Project updated. Changes apply to the next start.");
    return;
syntax:
    project_help();
}

static int close_target(console_state *state, int detach)
{
    if (!state->debugger) return 1;
    if (!xxdebug_has_exited(state->debugger) && (state->attached || detach)) {
        /* A pause may have won a race with an already completed native step.
         * Consume its eventual interrupt before detach, or the untraced
         * process could receive our delayed SIGSTOP and remain suspended. */
        if (xxdebug_is_running(state->debugger) && !state->pending_interrupt) {
            if (!report(state->debugger, "interrupt before detach", xxdebug_break(state->debugger))) return 0;
            state->pending_interrupt = 1;
        }
        for (unsigned attempts = 0; state->pending_interrupt && attempts < 250; ++attempts) {
            xxdebug_event event;
            xxdebug_status status;
            if (!xxdebug_is_running(state->debugger) && !report(state->debugger, "acknowledge interrupt", xxdebug_step(state->debugger, state->tid))) return 0;
            status = xxdebug_wait_event(state->debugger, &event, 20);
            if (status == XXDEBUG_E_TIMEOUT) continue;
            if (!report(state->debugger, "acknowledge interrupt", status)) return 0;
            if (event.kind == XXDEBUG_EVENT_OUTPUT) show_event(state, &event);
            if (event.kind == XXDEBUG_EVENT_BREAK_IN || event.kind == XXDEBUG_EVENT_PROCESS_EXITED) state->pending_interrupt = 0;
        }
        if (state->pending_interrupt) {
            fputs("The target remains attached: cannot acknowledge the interrupt before detaching. Retry end.\n", stderr);
            return 0;
        }
#ifdef CXDEBUGGER_STORE
        if (state->profile) cx_gui_breakpoint_store.save(state->debugger, state->profile);
#endif
        if (!xxdebug_has_exited(state->debugger) && !report(state->debugger, "detach", xxdebug_detach(state->debugger))) return 0;
#ifdef CXDEBUGGER_STORE
        if (state->profile) cx_gui_breakpoint_store.close(state->profile);
        state->profile = NULL;
        state->pending_watches = 0;
#endif
    } else if (!xxdebug_has_exited(state->debugger)) {
        puts("Ending the launched target.");
        if (!report(state->debugger, "terminate", xxdebug_terminate(state->debugger, 0))) return 0;
    }
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbols_image(&state->symbols, NULL, 0);
#endif
#ifdef CXDEBUGGER_STORE
    close_profile(state);
#endif
    xxwidgets_debugger_xxdebug_destroy(state->adapter);
    xxdebug_destroy(state->debugger);
    state->debugger = NULL;
    state->adapter = NULL;
    state->session = NULL;
    state->tid = 0;
    state->attached = state->emulate = state->pending_interrupt = 0;
    return 1;
}

static int start_target(console_state *state, xxdebug_launch_options *options, int emulate, uint64_t pid, xxwidgets_debugger_initial_breakpoint breakpoint)
{
    const xxdebug_backend *backend;
    xxdebug_status status;
    xxwidgets_status widget_status;
    xxdebug_event event;
    int cancel = 0;
    if (state->debugger && !xxdebug_has_exited(state->debugger)) {
        fputs("End the current session before opening or attaching another target.\n", stderr);
        return 0;
    }
    if (!close_target(state, 0)) return 0;
    backend = emulate ? xxdebug_backend_emul() : xxdebug_backend_native();
    if (!backend) {
        fputs("The requested debugger backend is unavailable on this host/build.\n", stderr);
        return 0;
    }
    if (!report(NULL, "create debugger", xxdebug_create(backend, NULL, &state->debugger))) return 0;
    state->emulate = emulate;
    state->attached = pid != 0;
    if (pid) status = xxdebug_attach(state->debugger, pid);
    else {
        options->flags |= breakpoint == XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT ? XXDEBUG_LAUNCH_BREAK_ON_ENTRY : 0;
        options->instruction_slice = 1000;
        if (emulate) {
            options->flags |= XXDEBUG_LAUNCH_CAPTURE_OUTPUT;
            status = xxdebug_launch(state->debugger, options);
        } else {
#ifdef _WIN32
            options->flags |= XXDEBUG_LAUNCH_NEW_CONSOLE;
            status = xxdebug_launch(state->debugger, options);
#else
            int input = open("/dev/null", O_RDONLY);
            if (input < 0) {
                perror("open /dev/null");
                status = XXDEBUG_E_OS;
            } else {
                options->flags |= XXDEBUG_LAUNCH_REDIRECT_STDIO;
                options->stdin_fd = input;
                options->stdout_fd = STDOUT_FILENO;
                options->stderr_fd = STDERR_FILENO;
                status = xxdebug_launch(state->debugger, options);
                close(input);
            }
#endif
        }
    }
    if (!report(state->debugger, pid ? "attach" : "launch", status)) {
        if (emulate && !pid) {
            char hint[384] = {0};
            cx_emulator_launch_hint(options, status, hint, sizeof(hint));
            if (*hint) fprintf(stderr, "%s\n", hint);
        }
#ifdef __APPLE__
        if (!emulate) fputs("macOS native debugging requires a debuggable target and debugger signing/Developer Tools authorization.\n", stderr);
#endif
        xxdebug_destroy(state->debugger);
        state->debugger = NULL;
        state->attached = state->emulate = 0;
        return 0;
    }
    widget_status = xxwidgets_debugger_xxdebug_create(state->debugger, &state->adapter);
    if (widget_status != XXWIDGETS_OK) {
        fprintf(stderr, "Create debugger adapter: %s\n", xxwidgets_status_string(widget_status));
        (void)close_target(state, 0);
        return 0;
    }
    state->session = xxwidgets_debugger_xxdebug_session(state->adapter);
    xxdebug_set_log_sink(state->debugger, console_logpoint, NULL);
    printf("Backend: %s\n", backend->name);
    interrupted = 0;
    if (!wait_for_stop(state, 0, !pid && breakpoint != XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION, 0, &cancel, &event)) {
        (void)close_target(state, 0);
        return 0;
    }
    return 1;
}

static int launch_project(console_state *state, const console_project *project)
{
    console_project saved = {0};
    xxdebug_launch_options options = {0};
    if (!project->program[0]) {
        fputs("Set project program before start.\n", stderr);
        return 0;
    }
    if (!project->emulate && project->format != XXDEBUG_FORMAT_AUTO) {
        fputs("Native projects require format auto.\n", stderr);
        return 0;
    }
    if (!project_copy(&saved, project)) return 0;
    options.path = saved.program;
    options.argc = saved.argc;
    options.argv = (const char *const *)saved.argv;
    options.working_directory = saved.cwd[0] ? saved.cwd : NULL;
    options.format = saved.format;
    if (saved.auto_pages) options.flags |= XXDEBUG_LAUNCH_AUTO_PAGES;
    if (!start_target(state, &options, saved.emulate, 0, saved.breakpoint)) {
        project_clear(&saved);
        return 0;
    }
    project_clear(&state->last_launch);
    state->last_launch = saved;
    return 1;
}

static int open_command(console_state *state, int argc, char **words, int allow_attach)
{
    console_project project = {0};
    uint64_t pid = 0;
    int program = -1, break_set = 0, backend_set = 0, result;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(words[i], "--native") || !strcmp(words[i], "--emul")) {
            if (backend_set) goto syntax;
            backend_set = 1;
            project.emulate = !strcmp(words[i], "--emul");
        }
#ifdef __linux__
        else if (!strcmp(words[i], "--auto-pages")) project.auto_pages = 1;
#endif
        else if (!strcmp(words[i], "--cwd")) {
            if (++i >= argc || strlen(words[i]) >= sizeof(project.cwd)) goto syntax;
            strcpy(project.cwd, words[i]);
        } else if (!strcmp(words[i], "--format")) {
            if (++i >= argc || !choose_format(words[i], &project.format)) goto syntax;
        } else if (!strcmp(words[i], "--break") || !strcmp(words[i], "--stop")) {
            if (break_set || ++i >= argc || !choose_initial_break(words[i], &project.breakpoint)) goto syntax;
            break_set = 1;
        } else if (allow_attach && !strcmp(words[i], "--attach")) {
            if (pid || ++i >= argc || !number(words[i], &pid) || !pid) goto syntax;
        } else if (!strcmp(words[i], "--")) {
            program = i + 1;
            break;
        } else if (words[i][0] == '-') goto syntax;
        else {
            program = i;
            break;
        }
    }
    if ((project.auto_pages && (pid || project.emulate)) || (pid && (program >= 0 || project.emulate || project.cwd[0] || project.format || break_set)) || (!pid && (program < 0 || program >= argc)) ||
        (!project.emulate && project.format))
        goto syntax;
    if (pid) {
        xxdebug_launch_options options = {0};
        return start_target(state, &options, 0, pid, XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION);
    }
    if (!project_arguments(&project, words[program], argc - program - 1, words + program + 1)) return 0;
    result = launch_project(state, &project);
    if (result) {
        project_clear(&state->project);
        state->project = project;
    } else project_clear(&project);
    return result;
syntax:
    fputs("Usage: open [--native|--emul] [--auto-pages] [--cwd DIR] [--format FORMAT] [--break entry|none|creation] [--] PROGRAM [ARG...]\n", stderr);
    return 0;
}

static void show_trace_settings(const console_state *state)
{
    printf("Trace settings: count=%" PRIu64 ", write_file=%s\nFile: %s\nFormat: %s\n", state->trace_settings.instruction_limit,
           state->trace_settings.write_file ? "yes" : "no", state->trace_settings.file_path, state->trace_settings.format);
}

/* Report the actual next instruction without stepping out of interrupt
 * handlers or adding a record to the completed trace. */
static void show_trace_pause(const console_state *state)
{
    xxdebug_mode mode;
    uint64_t pc;
    if (xxdebug_get_mode(state->debugger, state->tid, &mode) != XXDEBUG_OK) return;
    if (mode == XXDEBUG_MODE_X86_16) {
        xxdebug_x86_regs regs;
        if (xxdebug_get_regs(state->debugger, state->tid, &regs) != XXDEBUG_OK) return;
        printf("Next: thread=%" PRIu64 " %s PC=0x%" PRIx64 " CS:IP=%04x:%04" PRIx64 "\n",
               state->tid, mode_name(mode), regs.pc, (unsigned)regs.seg[XXDEBUG_X86_CS], regs.ip);
        const char *label = xxdebug_symbol_qualified_name(state->debugger, regs.pc);
        if (label && !strncmp(label, "BIOS!INT", 8)) printf("Timer handler: %s\n", label);
        return;
    }
    if (!current_pc(state->debugger, state->tid, &pc)) return;
    printf("Next: thread=%" PRIu64 " %s PC=0x%" PRIx64 "\n", state->tid, mode_name(mode), pc);
#ifdef __linux__
    if (!state->emulate) {
        inspect_region region = {pc, 0, "Mapping", 0};
        (void)cx_read_maps(xxdebug_pid(state->debugger), inspect_mapping, &region);
    }
#endif
}

static void trace_command(console_state *state, int argc, char **words)
{
    xxwidgets_debugger_trace_settings settings;
    cxdebugger_trace_writer writer;
    char error[320];
    const char *reason = "Trace complete";
    int have_count = 0, cancel = 0, failed = 0, paused = 0;
    cxdebugger_trace_defaults(&settings);
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(words[i], "--file")) {
            if (++i >= argc || !*words[i] || strlen(words[i]) >= sizeof(settings.file_path)) goto syntax;
            strcpy(settings.file_path, words[i]);
            settings.write_file = 1;
        } else if (!strcmp(words[i], "--format")) {
            if (++i >= argc || !*words[i] || strlen(words[i]) >= sizeof(settings.format)) goto syntax;
            strcpy(settings.format, words[i]);
        } else if (have_count || !number(words[i], &settings.instruction_limit) || !settings.instruction_limit) goto syntax;
        else have_count = 1;
    }
    cxdebugger_trace_writer_init(&writer);
    if (cxdebugger_trace_writer_open(&writer, &settings, state->session, state->tid, error, sizeof(error)) != XXWIDGETS_OK) {
        fprintf(stderr, "Trace did not start: %s\n", error);
        return;
    }
    state->trace_settings = settings;
    state->tracing = 1;
    state->trace_count = 0;
    state->trace_limit = settings.instruction_limit;
    interrupted = 0;
    printf("Tracing %" PRIu64 " instructions. Ctrl-C stops tracing.\n", settings.instruction_limit);
    fflush(stdout);
    while (writer.count < settings.instruction_limit) {
        xxdebug_event event;
        xxwidgets_debugger_session_event completed = {0};
        execution_control(state, &cancel);
        if (cancel) {
            paused = 1;
            reason = "Trace paused";
            break;
        }
        if (cxdebugger_trace_writer_prepare(&writer, state->session, state->tid, error, sizeof(error)) != XXWIDGETS_OK) {
            fprintf(stderr, "%s\n", error);
            reason = "Trace stopped: register/format error";
            failed = 1;
            break;
        }
        if (!report(state->debugger, "trace step", xxdebug_step(state->debugger, state->tid)) || !wait_for_stop(state, 1, 0, 1, &cancel, &event)) {
            reason = "Trace stopped: debugger error";
            failed = 1;
            break;
        }
        completed.kind = event.kind == XXDEBUG_EVENT_PROCESS_EXITED ? XXWIDGETS_DEBUGGER_EVENT_EXITED : XXWIDGETS_DEBUGGER_EVENT_STOPPED;
        completed.backend_kind = event.kind;
        if (event.kind == XXDEBUG_EVENT_BREAKPOINT || event.kind == XXDEBUG_EVENT_WATCHPOINT) completed.breakpoint_id = event.u.breakpoint.id;
        if (cxdebugger_trace_event_completed(&completed) && cxdebugger_trace_writer_commit(&writer, error, sizeof(error)) != XXWIDGETS_OK) {
            fprintf(stderr, "%s\n", error);
            reason = "Trace stopped: file write failed";
            failed = 1;
            break;
        }
        state->trace_count = writer.count;
        if (event.kind == XXDEBUG_EVENT_PROCESS_EXITED) {
            show_event(state, &event);
            reason = "Program exited";
            break;
        }
        if (cancel) {
            paused = 1;
            reason = "Trace paused";
            break;
        }
        if (writer.count >= settings.instruction_limit) break;
        if (event.kind == XXDEBUG_EVENT_SINGLE_STEP || event.kind == XXDEBUG_EVENT_BREAKPOINT) continue;
        show_event(state, &event);
        if (event.kind == XXDEBUG_EVENT_EXCEPTION) reason = "Trace stopped: target exception";
        else if (event.kind == XXDEBUG_EVENT_INPUT_REQUIRED) reason = "Trace stopped: input required";
        else if (event.kind == XXDEBUG_EVENT_WATCHPOINT) reason = "Trace stopped: watchpoint";
        else if (event.kind == XXDEBUG_EVENT_BREAK_IN) reason = "Trace interrupted";
        else if (event.kind == XXDEBUG_EVENT_MODULE_LOADED || event.kind == XXDEBUG_EVENT_MODULE_UNLOADED) reason = "Trace stopped: target image changed";
        else reason = "Trace stopped: debugger event";
        break;
    }
    if (cxdebugger_trace_writer_close(&writer, error, sizeof(error)) != XXWIDGETS_OK) {
        fprintf(stderr, "%s\n", error);
        reason = "Trace file close/flush failed";
        failed = 1;
    }
    printf("%s (%" PRIu64 "/%" PRIu64 " instructions)\n", reason, writer.count, settings.instruction_limit);
    state->trace_count = writer.count;
    state->tracing = 0;
    if (paused && !state->end_requested && !state->quit_requested) show_trace_pause(state);
    if (failed) fflush(stderr);
    return;
syntax:
    fputs("Usage: trace [positive COUNT] [--file PATH] [--format TEMPLATE]\n", stderr);
}

static int collect_breakpoints(xxdebug *debugger, xxdebug_breakpoint **items, size_t *count)
{
    size_t capacity = 0;
    *items = NULL;
    *count = 0;
    if (!report(debugger, "breakpoints", xxdebug_list_breakpoints(debugger, NULL, 0, &capacity))) return 0;
    if (!capacity) return 1;
    if (capacity > SIZE_MAX / sizeof(**items)) {
        fputs("Too many breakpoints.\n", stderr);
        return 0;
    }
    *items = malloc(capacity * sizeof(**items));
    if (!*items) {
        fputs("Out of memory.\n", stderr);
        return 0;
    }
    if (!report(debugger, "breakpoints", xxdebug_list_breakpoints(debugger, *items, capacity, count)) || *count > capacity) {
        free(*items);
        *items = NULL;
        *count = 0;
        return 0;
    }
    return 1;
}

static void breakpoint_info(xxdebug *debugger, const xxdebug_breakpoint *bp)
{
    xxdebug_bp_policy policy;
    xxdebug_sw_encoding encoding;
    if (!report(debugger, "breakpoint policy", xxdebug_get_breakpoint_policy(debugger, bp->id, &policy))) return;
    if (!report(debugger, "breakpoint encoding", xxdebug_get_breakpoint_encoding(debugger, bp->id, &encoding))) return;
    printf("Breakpoint %" PRIu32 " at 0x%" PRIx64 ": type=%s access=%s size=%" PRIu32 " %s temporary=%s hits=%" PRIu64, bp->id, bp->address,
           breakpoint_type_name(bp->type), breakpoint_access_name(bp->type), bp->size, bp->enabled ? "enabled" : "disabled",
           bp->flags & XXDEBUG_BPF_TEMPORARY ? "yes" : "no", bp->hit_count);
    print_breakpoint_policy(&policy, bp->hit_count);
    if (bp->type == XXDEBUG_BP_SOFTWARE) printf(" opcode=%s", software_encoding_name(encoding));
    const char *condition = xxdebug_get_breakpoint_condition(debugger, bp->id);
    const char *log = xxdebug_get_breakpoint_log(debugger, bp->id);
    if (condition && *condition) printf(" condition=%s", condition);
    if (log && *log) printf(" log=%s", log);
    putchar('\n');
}

static void breakpoint_all(xxdebug *debugger, const char *operation)
{
    xxdebug_breakpoint *items;
    size_t count, changed = 0;
    if (!collect_breakpoints(debugger, &items, &count)) return;
    for (size_t i = 0; i < count; ++i) {
        xxdebug_status status = !strcmp(operation, "delete") ? xxdebug_remove_breakpoint(debugger, items[i].id)
                                                             : xxdebug_enable_breakpoint(debugger, items[i].id, !strcmp(operation, "enable"));
        if (report(debugger, operation, status)) ++changed;
    }
    free(items);
    printf("%s: %zu/%zu breakpoints updated.\n", operation, changed, count);
}

static void toggle_breakpoint(xxdebug *debugger, uint64_t tid, uint64_t address, xxdebug_bp_type type, uint32_t size, const xxdebug_bp_policy *policy,
                              xxdebug_sw_encoding encoding)
{
    xxdebug_breakpoint *items;
    size_t count;
    uint32_t id = 0;
    if (!breakpoint_supported(debugger, tid, type, address, size) || !software_encoding_supported(debugger, tid, encoding) ||
        !collect_breakpoints(debugger, &items, &count))
        return;
    for (size_t i = 0; i < count; ++i)
        if (items[i].address == address && items[i].type == type && items[i].size == size) {
            xxdebug_bp_policy existing;
            xxdebug_sw_encoding existing_encoding;
            if (!report(debugger, "breakpoint policy", xxdebug_get_breakpoint_policy(debugger, items[i].id, &existing))) {
                free(items);
                return;
            }
            if (!report(debugger, "breakpoint encoding", xxdebug_get_breakpoint_encoding(debugger, items[i].id, &existing_encoding))) {
                free(items);
                return;
            }
            if (existing.mode == policy->mode && existing.count == policy->count && existing_encoding == encoding) {
                id = items[i].id;
                break;
            }
        }
    free(items);
    if (id) {
        if (report(debugger, "remove breakpoint", xxdebug_remove_breakpoint(debugger, id))) printf("Removed breakpoint %" PRIu32 " at 0x%" PRIx64 "\n", id, address);
    } else if (report(debugger, "set breakpoint", xxdebug_set_breakpoint_ex(debugger, type, address, size, 0, policy, encoding, &id))) {
        printf("Breakpoint %" PRIu32 " at 0x%" PRIx64 " type=%s access=%s size=%" PRIu32, id, address, breakpoint_type_name(type), breakpoint_access_name(type), size);
        print_breakpoint_policy(policy, 0);
        if (type == XXDEBUG_BP_SOFTWARE) printf(" opcode=%s", software_encoding_name(encoding));
        putchar('\n');
    }
}

static void until_address(console_state *state, uint64_t address, xxdebug_bp_type type)
{
    xxdebug_breakpoint existing;
    xxdebug_breakpoint *items;
    xxdebug_event event;
    uint64_t pc;
    uint32_t id = 0;
    size_t count;
    int cancel = 0, owned = 0;
    if (!breakpoint_supported(state->debugger, state->tid, type, address, 1) || !current_pc(state->debugger, state->tid, &pc)) return;
    if (pc == address) {
        printf("Already at 0x%" PRIx64 ".\n", address);
        return;
    }
    if (!collect_breakpoints(state->debugger, &items, &count)) return;
    for (size_t i = 0; i < count; ++i)
        if (items[i].type == type && items[i].address == address && items[i].enabled) {
            id = items[i].id;
            break;
        }
    free(items);
    /* Own-breakpoint backends can reject duplicate armed addresses. Borrow
     * an enabled user breakpoint; a disabled one stays disabled while a
     * separate temporary entry supplies this command's execution stop. */
    if (!id) {
        if (!report(state->debugger, "until breakpoint", xxdebug_set_breakpoint(state->debugger, type, address, 1, XXDEBUG_BPF_TEMPORARY, &id))) return;
        owned = 1;
    }
    printf("Until 0x%" PRIx64 " (%s breakpoint %" PRIu32 ")\n", address, owned ? "temporary" : "existing", id);
    interrupted = 0;
    if (report(state->debugger, "until resume", xxdebug_continue(state->debugger, 0))) (void)wait_for_stop(state, 0, 0, 0, &cancel, &event);
    if (xxdebug_is_running(state->debugger)) {
        cancel = 1;
        (void)wait_for_stop(state, 0, 0, 0, &cancel, &event);
    }
    /* Only remove the temporary entry we own; pre-existing breakpoints at
     * this address survive both success and an unrelated stop/interrupt. */
    if (owned && xxdebug_get_breakpoint(state->debugger, id, &existing) == XXDEBUG_OK)
        report(state->debugger, "remove until breakpoint", xxdebug_remove_breakpoint(state->debugger, id));
}

static int target_usage(const char *syntax)
{
    fprintf(stderr, "Usage: %s\n", syntax);
    return 1;
}

static int target_command(console_state *state, int argc, char **words)
{
    xxdebug *debugger = state->debugger;
    uint64_t *tid = &state->tid;
    uint64_t address, count, value;
    xxdebug_status status;
    if (strcmp(words[0], "continue") == 0 || strcmp(words[0], "c") == 0 || strcmp(words[0], "run") == 0 || strcmp(words[0], "pass") == 0 ||
        strcmp(words[0], "step") == 0 || strcmp(words[0], "s") == 0) {
        int step = !strcmp(words[0], "step") || !strcmp(words[0], "s");
        int cancel = 0;
        uint64_t executed = 0;
        count = 1;
        if (argc != 1 && (!step || argc != 2 || !number(words[1], &count) || !count)) return target_usage(step ? "step [N] (N must be positive)" : words[0]);
        interrupted = 0;
        for (uint64_t i = 0; i < count; ++i) {
            xxdebug_event event;
            execution_control(state, &cancel);
            if (cancel) break;
            status = step ? xxdebug_step(debugger, *tid) : xxdebug_continue(debugger, !strcmp(words[0], "pass"));
            if (!report(debugger, "resume", status) || !wait_for_stop(state, step, 0, 0, &cancel, &event)) break;
            if (event.kind == XXDEBUG_EVENT_SINGLE_STEP || event.kind == XXDEBUG_EVENT_WATCHPOINT || event.kind == XXDEBUG_EVENT_PROCESS_EXITED ||
                (event.kind == XXDEBUG_EVENT_BREAKPOINT && !event.u.breakpoint.id))
                ++executed;
            if (!step || cancel || event.kind != XXDEBUG_EVENT_SINGLE_STEP) break;
        }
        if (step && count > 1) printf("Stepped %" PRIu64 "/%" PRIu64 " instructions.\n", executed, count);
    } else if (strcmp(words[0], "regs") == 0 || strcmp(words[0], "r") == 0) {
        int details = (argc == 2 || argc == 3) && !strcmp(words[1], "details");
        if (argc != 1 && !details && (argc != 2 || strcmp(words[1], "view"))) return target_usage("regs | regs view | regs details [FILTER] | regs all [FORMAT] | regs frame INDEX [FORMAT]");
        show_regs(debugger, *tid, state->session, details ? 2 : argc == 2, argc == 3 ? words[2] : NULL);
#ifdef __linux__
    } else if (!strcmp(words[0], "process")) {
        if (argc > 2) return target_usage("process [FILTER]");
        if (state->emulate) puts("Properties require a native Linux process.");
        else show_process(debugger, *tid, argc == 2 ? words[1] : NULL);
    } else if (!strcmp(words[0], "maps")) {
        if (argc > 2) return target_usage("maps [FILTER]");
        if (state->emulate) puts("Maps require a native Linux process.");
        else {
            puts("Start              End (exclusive)    Perm Size               File offset        Path");
            if (!cx_read_maps(xxdebug_pid(debugger), print_region, argc == 2 ? words[1] : NULL))
                puts("Cannot read process mappings.");
        }
#endif
    } else if (strcmp(words[0], "threads") == 0) {
        if (argc != 1) return target_usage("threads");
        show_threads(debugger, *tid);
    } else if (strcmp(words[0], "thread") == 0) {
        xxdebug_mode mode;
        if (argc != 2 || !number(words[1], &value) || value == 0) return target_usage("thread TID (use threads to list IDs)");
        if (report(debugger, "select thread", xxdebug_get_mode(debugger, value, &mode))) *tid = value;
    } else if (!strcmp(words[0], "inspect")) {
        int symbols = argc > 1 && !strcmp(words[1], "--symbols");
        int arg = symbols ? 2 : 1;
        count = 0;
        if ((argc != arg + 1 && argc != arg + 2) ||
            (argc == arg + 2 && (!number(words[arg + 1], &count) || !count || count > XXNUM_MAX_BYTES)))
            return target_usage("inspect [--symbols] ADDR [N:1..16]");
        inspect_memory(state, words[arg], (size_t)count, symbols);
    } else if (strcmp(words[0], "memory") == 0 || strcmp(words[0], "x") == 0) {
        count = 64;
        if ((argc != 2 && argc != 3) || !cxdebugger_console_address(debugger, state->session, *tid, words[1], &address) ||
            (argc == 3 && !number(words[2], &count)) || !count || count > 4096 || address > UINT64_MAX - (count - 1))
            return target_usage("memory ADDR [N:1..4096]");
        show_memory(debugger, address, (size_t)count);
    } else if (strcmp(words[0], "disasm") == 0 || strcmp(words[0], "d") == 0) {
        int symbols = argc > 1 && !strcmp(words[1], "--symbols");
        int arg = symbols ? 2 : 1;
        count = 8;
        if (argc > arg + 2 || (argc > arg && !cxdebugger_console_address(debugger, state->session, *tid, words[arg], &address)) ||
            (argc == arg + 2 && !number(words[arg + 1], &count)) || !count || count > 64)
            return target_usage("disasm [--symbols] [ADDR] [N:1..64]");
        if (argc == arg && !current_pc(debugger, *tid, &address)) return 1;
        show_disasm(&state->labels, debugger, *tid, address, count, symbols);
    } else if (strcmp(words[0], "breaks") == 0) {
        if (argc != 1) goto syntax;
        show_breakpoints(debugger);
#ifdef CXDEBUGGER_STORE
        if (state->pending_watches) printf("Pending watchpoints: %zu\n", state->pending_watches);
#endif
    } else if (!strcmp(words[0], "condition") || !strcmp(words[0], "logpoint")) {
        if (argc < 2 || argc > 3 || !number(words[1], &value) || !value || value > UINT32_MAX) goto syntax;
        const char *text = argc == 3 ? words[2] : "";
        status = !strcmp(words[0], "condition") ? xxdebug_set_breakpoint_condition(debugger, (uint32_t)value, text) :
                                                  xxdebug_set_breakpoint_log(debugger, (uint32_t)value, text);
        if (report(debugger, words[0], status)) printf("%s %s\n", words[0], *text ? "set" : "cleared");
    } else if (!strcmp(words[0], "break-support")) {
        if (argc != 1) goto syntax;
        show_breakpoint_support(debugger, *tid);
    } else if (!strcmp(words[0], "sw-opcodes")) {
        if (argc != 1) goto syntax;
        show_software_encodings(debugger, *tid);
    } else if (!strcmp(words[0], "until")) {
        int has_address;
        xxdebug_bp_type type;
        if (!breakpoint_location(argc, words, &address, &has_address, &type) || !has_address) goto syntax;
        until_address(state, address, type);
    } else if (!strcmp(words[0], "breakinfo")) {
        xxdebug_breakpoint bp;
        if (argc != 2 || !number(words[1], &value) || !value || value > UINT32_MAX) goto syntax;
        if (report(debugger, "breakpoint info", xxdebug_get_breakpoint(debugger, (uint32_t)value, &bp))) breakpoint_info(debugger, &bp);
    } else if (!strcmp(words[0], "bp") || !strcmp(words[0], "break") || !strcmp(words[0], "b") || !strcmp(words[0], "tbreak") || !strcmp(words[0], "hbreak") ||
               !strcmp(words[0], "hiddenbreak") || !strcmp(words[0], "watch")) {
        uint32_t id;
        console_breakpoint_options options;
        if (!parse_breakpoint_options(argc, words, &options)) goto syntax;
        if (!options.type) {
            fputs("Unsupported software data breakpoint: Software supports execute access only.\n", stderr);
            return 1;
        }
        if (!options.has_address && !current_pc(debugger, *tid, &options.address)) return 1;
        if (!strcmp(words[0], "bp")) {
            toggle_breakpoint(debugger, *tid, options.address, options.type, options.size, &options.policy, options.encoding);
            return 1;
        }
        if (!breakpoint_supported(debugger, *tid, options.type, options.address, options.size)) return 1;
        if (!software_encoding_supported(debugger, *tid, options.encoding)) return 1;
        if (report(debugger, "set breakpoint",
                   xxdebug_set_breakpoint_ex(debugger, options.type, options.address, options.size, options.flags, &options.policy, options.encoding, &id))) {
            printf("Breakpoint %" PRIu32 " at 0x%" PRIx64 " type=%s access=%s size=%" PRIu32 "%s%s", id, options.address, breakpoint_type_name(options.type),
                   breakpoint_access_name(options.type), options.size, options.flags & XXDEBUG_BPF_TEMPORARY ? " temporary" : "",
                   options.flags & XXDEBUG_BPF_DISABLED ? " disabled" : "");
            print_breakpoint_policy(&options.policy, 0);
            if (options.type == XXDEBUG_BP_SOFTWARE) printf(" opcode=%s", software_encoding_name(options.encoding));
            putchar('\n');
        }
    } else if (!strcmp(words[0], "delete") || !strcmp(words[0], "enable") || !strcmp(words[0], "disable")) {
        if (argc != 2) goto syntax;
        if (!strcmp(words[1], "all")) breakpoint_all(debugger, words[0]);
        else {
            if (!number(words[1], &value) || !value || value > UINT32_MAX) goto syntax;
            status = !strcmp(words[0], "delete") ? xxdebug_remove_breakpoint(debugger, (uint32_t)value)
                                                 : xxdebug_enable_breakpoint(debugger, (uint32_t)value, !strcmp(words[0], "enable"));
            report(debugger, words[0], status);
        }
    } else goto syntax;
    return 1;
syntax:
    fputs("Invalid command or arguments. Type help for commands.\n", stderr);
    return 1;
}

#ifdef __linux__
static void print_mark(const cx_bookmark *mark)
{
    printf("Bookmark %" PRIu64 " ", mark->id);
    if (mark->status == CX_MARK_READY) printf("0x%" PRIx64, mark->address);
    else fputs(mark->status == CX_MARK_AMBIGUOUS ? "ambiguous" : "unmapped", stdout);
    printf(" %s file+0x%" PRIx64 " %s  %s\n", mark->perms, mark->offset, mark->path, mark->label);
}

static void mark_command(console_state *state, int argc, char **words)
{
    cx_bookmarks *marks = &state->marks;
    xxdebug *d = state->debugger;
    uint64_t pid = d && !state->emulate && !xxdebug_has_exited(d) && !xxdebug_is_running(d) ? xxdebug_pid(d) : 0;
    uint64_t address, id;
    if (argc == 1 || (argc == 2 && !strcmp(words[1], "list"))) {
        cx_marks_resolve(marks, pid);
        if (!marks->count) puts("No bookmarks.");
        for (size_t i = 0; i < marks->count; ++i) print_mark(marks->items[i]);
        return;
    }
    if ((argc == 3 || argc == 4) && !strcmp(words[1], "add")) {
        if (!pid) {
            puts("Pause a native Linux process before adding a bookmark.");
            return;
        }
        if (!strcmp(words[2], "pc")) {
            if (!current_pc(d, state->tid, &address)) return;
        } else if (!number(words[2], &address)) goto usage;
        const char *error;
        cx_bookmark *mark = cx_mark_add(marks, pid, address, argc == 4 ? words[3] : "", &error);
        if (mark) print_mark(mark);
        else fprintf(stderr, "%s\n", error);
        return;
    }
    if (argc < 3 || !number(words[2], &id) || !id) goto usage;
    cx_bookmark *mark = cx_mark_find(marks, id);
    if (!mark) {
        fputs("Unknown bookmark ID.\n", stderr);
        return;
    }
    if (argc == 3 && !strcmp(words[1], "delete")) {
        cx_mark_remove(marks, id);
        printf("Deleted bookmark %" PRIu64 ".\n", id);
    } else if (argc == 4 && !strcmp(words[1], "rename")) {
        if (cx_mark_rename(mark, words[3])) printf("Renamed bookmark %" PRIu64 ".\n", id);
        else fputs("Use a single-line label of up to 255 bytes.\n", stderr);
    } else if (argc == 3 && (!strcmp(words[1], "hex") || !strcmp(words[1], "disasm"))) {
        cx_marks_resolve(marks, pid);
        if (mark->status != CX_MARK_READY) print_mark(mark);
        else if (!strcmp(words[1], "hex")) show_memory(d, mark->address, 64);
        else show_disasm(&state->labels, d, state->tid, mark->address, 8, 0);
    } else goto usage;
    return;
usage:
    fputs("Use mark [list], mark add ADDR|pc [LABEL], mark rename ID LABEL, or mark hex|disasm|delete ID.\n", stderr);
}
#endif

static int command(console_state *state, char *line)
{
    char **parsed = NULL, **words, error[256];
    int parsed_count = 0, argc, result = 1;
    char *cursor = line;
    uint64_t pid;
    xxwidgets_status status;
    while (isspace((unsigned char)*cursor)) ++cursor;
    /* Preserve the established raw-input command, including its final LF. */
    if (!strncmp(cursor, "input", 5) && isspace((unsigned char)cursor[5])) {
        if (!state->debugger || xxdebug_has_exited(state->debugger)) fputs("Open or attach a target first.\n", stderr);
        else report(state->debugger, "input", xxdebug_send_input(state->debugger, cursor + 6, strlen(cursor + 6)));
        return 1;
    }
    status = xxwidgets_debugger_arguments_parse("cxdbg", line, &parsed_count, &parsed, error, sizeof(error));
    if (status != XXWIDGETS_OK) {
        fprintf(stderr, "Invalid command: %s\n", error);
        return 1;
    }
    argc = parsed_count - 1;
    words = parsed + 1;
    if (!argc) goto done;
    if (!strcmp(words[0], ".status")) memmove(words[0], words[0] + 1, sizeof("status"));
    if (!strcmp(words[0], "cpu")) {
        if (argc != 1) goto syntax;
        show_cpu();
    } else if (!strcmp(words[0], "formats") || !strcmp(words[0], ".formats")) {
        show_formats(state, argc, words);
    } else if (!strcmp(words[0], "help") || !strcmp(words[0], "?") || !strcmp(words[0], ".help") || !strcmp(words[0], ".hh")) {
        if (argc == 1 || (argc == 2 && !strcmp(words[1], "all"))) command_help();
        else if (argc == 2 && (!strcmp(words[1], "formats") || !strcmp(words[1], ".formats"))) formats_help();
        else if (argc == 2 && !strcmp(words[1], "cpu")) puts("cpu: Report host CPU flags and Linux KVM permissions without opening a device.");
        else if (argc == 2 && !strcmp(words[1], "trace")) trace_help();
        else if (argc == 2 && !strcmp(words[1], "project")) project_help();
        else if (argc == 2 && !strcmp(words[1], "breakpoints")) breakpoint_help();
        else if (argc == 2 && !strcmp(words[1], "registers")) cxdebugger_console_register_help();
        else if (argc == 2 && !strcmp(words[1], "memory")) cxdebugger_console_memory_help();
        else if (argc == 2 && !strcmp(words[1], "session")) session_help();
        else if (argc == 2 && !strcmp(words[1], "threads")) threads_help();
#ifdef __linux__
        else if (argc == 2 && !strcmp(words[1], "bookmarks")) bookmarks_help();
#endif
        else help_topics(stderr);
    } else if (!strcmp(words[0], "quit") || !strcmp(words[0], "q")) {
        if (argc != 1) goto syntax;
        if (close_target(state, 0)) result = 0;
    } else if (!strcmp(words[0], "end") || !strcmp(words[0], "detach")) {
        if (argc != 1) goto syntax;
        if (close_target(state, !strcmp(words[0], "detach"))) puts("Session ended.");
    } else if (!strcmp(words[0], "open")) {
        (void)open_command(state, argc - 1, words + 1, 0);
    } else if (!strcmp(words[0], "probe")) {
        if (argc != 2) goto syntax;
        probe_project(words[1]);
    } else if (!strcmp(words[0], "project")) {
        project_command(state, argc, words);
    } else if (!strcmp(words[0], "start")) {
        if (argc != 1) goto syntax;
        (void)launch_project(state, &state->project);
    } else if (!strcmp(words[0], "restart")) {
        if (argc != 1) goto syntax;
        if (state->attached) fputs("Restart is unavailable for an attached target. End it and start a project instead.\n", stderr);
        else if (!state->last_launch.program[0]) fputs("There is no saved launched project to restart.\n", stderr);
        else {
            const console_project *saved = &state->last_launch;
            const char *problem = state->debugger && !xxdebug_has_exited(state->debugger)
                ? cx_restart_problem(saved->program, saved->cwd, saved->emulate) : NULL;
            if (problem) fprintf(stderr, "%s Current session kept.\n", problem);
            else if (close_target(state, 0)) (void)launch_project(state, saved);
        }
    } else if (!strcmp(words[0], "attach")) {
        xxdebug_launch_options options = {0};
        if (argc != 2 || !number(words[1], &pid) || !pid) goto syntax;
        (void)start_target(state, &options, 0, pid, XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION);
#ifdef __linux__
    } else if (!strcmp(words[0], "mark")) {
        mark_command(state, argc, words);
#endif
    } else if (!strcmp(words[0], "trace-settings")) {
        if (argc != 1) goto syntax;
        show_trace_settings(state);
    } else if (!strcmp(words[0], "pause") || !strcmp(words[0], "stop") || !strcmp(words[0], "trace-stop")) {
        if (argc != 1) goto syntax;
        if (state->debugger && xxdebug_is_running(state->debugger)) {
            int cancel = 1;
            xxdebug_event event;
            (void)wait_for_stop(state, 0, 0, 0, &cancel, &event);
        } else puts("The target is not executing.");
    } else if (cxdebugger_console_target_command_ex(&state->labels, state->debugger, state->session, state->tid, argc, words)) {
        /* Architecture-specific commands also provide no-target discovery. */
    } else if (!known_command(words[0])) {
        fputs("Unknown command. Type help for commands.\n", stderr);
    } else if (!state->debugger || xxdebug_has_exited(state->debugger)) {
        fputs("Open or attach a target first.\n", stderr);
    } else if (!strcmp(words[0], "kill")) {
        uint64_t code = 0;
        xxdebug_event event;
        int cancel = 0;
        if (argc > 2 || (argc == 2 && (!number(words[1], &code) || code > INT_MAX))) goto syntax;
        interrupted = 0;
        if (report(state->debugger, "kill", xxdebug_terminate(state->debugger, (int)code))) (void)wait_for_stop(state, 0, 0, 0, &cancel, &event);
    } else if (!strcmp(words[0], "trace")) trace_command(state, argc, words);
    else {
        result = target_command(state, argc, words);
#ifdef CXDEBUGGER_STORE
        if (state->profile && (!strcmp(words[0], "bp") || !strcmp(words[0], "watch") || !strcmp(words[0], "break") ||
            !strcmp(words[0], "b") || !strcmp(words[0], "hbreak") || !strcmp(words[0], "delete"))) profile_event(state, NULL);
#endif
    }
    goto done;
syntax:
    fputs("Invalid command or arguments. Type help for commands.\n", stderr);
done:
    xxwidgets_debugger_arguments_free(parsed_count, parsed);
    return result;
}

typedef struct {
    uint64_t started, timeout_ms;
    int progress, expired;
} script_monitor;

static int poll_script(void *user, uint64_t instructions)
{
    script_monitor *monitor = user;
    uint64_t elapsed = (uint64_t)xx_rt_clock_ms() - monitor->started;
    if (monitor->progress)
        fprintf(stderr, "Guest progress: %" PRIu64 " instructions, %" PRIu64 " ms\n", instructions, elapsed);
    monitor->expired = monitor->timeout_ms && elapsed >= monitor->timeout_ms;
    return monitor->expired;
}

static int script_json_string(const char *text)
{
    size_t length = strlen(text);
    size_t needed = xx_json_escape(NULL, 0, text, length);
    char *escaped = needed < SIZE_MAX ? malloc(needed + 1) : NULL;
    if (!escaped) return 0;
    xx_json_escape(escaped, needed + 1, text, length);
    /* Unicode-aware line readers also split on NEL, LS and PS. Escape
     * those separators without changing the decoded filename or error. */
    int ok = putchar('"') != EOF;
    const char *start = escaped;
    for (const char *p = escaped; ok && *p; ++p) {
        const char *escape;
        if (!strncmp(p, "\xc2\x85", 2)) escape = "\\u0085";
        else if (!strncmp(p, "\xe2\x80\xa8", 3)) escape = "\\u2028";
        else if (!strncmp(p, "\xe2\x80\xa9", 3)) escape = "\\u2029";
        else continue;
        size_t bytes = (size_t)(p - start);
        ok = fwrite(start, 1, bytes, stdout) == bytes && fputs(escape, stdout) >= 0;
        p += *p == '\xc2' ? 1 : 2;
        start = p + 1;
    }
    ok = ok && fputs(start, stdout) >= 0 && putchar('"') != EOF;
    free(escaped);
    return ok;
}

/* The script loader needs a known size and random access. In particular,
 * do not wait for a FIFO writer when a batch includes a non-file path. */
static const char *script_input_error(const char *path)
{
    if (!*path) return "missing script path";
    if (xx_fs_is_file(path)) return NULL;
    return xx_fs_is_dir(path) ? "cannot open script: path is a directory" : "cannot open script: missing or not a regular file";
}

static int check_scripts(int argc, char **argv)
{
    int first = 2;
    int json = first < argc && !strcmp(argv[first], "--json");
    int lines = first < argc && !strcmp(argv[first], "--json-lines");
    if (json || lines) ++first;
    if (first < argc && !strcmp(argv[first], "--")) ++first;
    if (first >= argc) {
        usage(stderr);
        return EXIT_FAILURE;
    }
    int failed = 0;
    if (json) fputs("{\"files\":[", stdout);
    for (int i = first; i < argc; ++i) {
        char error[1024] = "";
        const char *problem = script_input_error(argv[i]);
        int ok = 0;
        if (problem) snprintf(error, sizeof(error), "%s", problem);
        else ok = xxdebug_script_check_file(argv[i], error, sizeof(error));
        if (!ok) ++failed;
        if (json || lines) {
            if (json && i != first) putchar(',');
            fputs("{\"path\":", stdout);
            if (!script_json_string(argv[i])) goto output_error;
            if (ok) fputs(",\"ok\":true,\"error\":null}", stdout);
            else {
                fputs(",\"ok\":false,\"error\":", stdout);
                if (!script_json_string(error)) goto output_error;
                putchar('}');
            }
            if (lines && (putchar('\n') == EOF || fflush(stdout) || ferror(stdout))) goto output_error;
        } else {
            FILE *out = ok ? stdout : stderr;
            cxdebugger_clean_label(error);
            cxdebugger_clean_label(argv[i]);
            /* Keep argument order when the two streams share a log. */
            if (fprintf(out, "%s: %s\n", argv[i], ok ? "Syntax OK" : error) < 0 || fflush(out)) goto output_error;
        }
    }
    if (json) {
        int total = argc - first;
        printf("],\"total\":%d,\"passed\":%d,\"failed\":%d}\n", total, total - failed, failed);
        if (fflush(stdout) || ferror(stdout)) goto output_error;
    }
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
output_error:
    fputs("Cannot write script check results.\n", stderr);
    return EXIT_FAILURE;
}

static int choose_script_format(const char *name, xxdebugscript_format *format)
{
    xxdebug_format value;
    if (!choose_format(name, &value)) return 0;
    switch (value) {
        case XXDEBUG_FORMAT_AUTO: *format = XXDEBUGSCRIPT_FORMAT_AUTO; return 1;
        case XXDEBUG_FORMAT_COM: *format = XXDEBUGSCRIPT_FORMAT_COM; return 1;
        case XXDEBUG_FORMAT_MZ: *format = XXDEBUGSCRIPT_FORMAT_MZ; return 1;
        case XXDEBUG_FORMAT_PE32: *format = XXDEBUGSCRIPT_FORMAT_PE32; return 1;
        case XXDEBUG_FORMAT_PE64: *format = XXDEBUGSCRIPT_FORMAT_PE64; return 1;
        case XXDEBUG_FORMAT_ELF32: *format = XXDEBUGSCRIPT_FORMAT_ELF32; return 1;
        case XXDEBUG_FORMAT_ELF64: *format = XXDEBUGSCRIPT_FORMAT_ELF64; return 1;
        case XXDEBUG_FORMAT_MACHO32: *format = XXDEBUGSCRIPT_FORMAT_MACHO32; return 1;
        case XXDEBUG_FORMAT_MACHO64: *format = XXDEBUGSCRIPT_FORMAT_MACHO64; return 1;
        case XXDEBUG_FORMAT_MACHO_I386: *format = XXDEBUGSCRIPT_FORMAT_MACHO_I386; return 1;
        case XXDEBUG_FORMAT_MACHO_ARM: *format = XXDEBUGSCRIPT_FORMAT_MACHO_ARM; return 1;
        case XXDEBUG_FORMAT_MACHO_X64: *format = XXDEBUGSCRIPT_FORMAT_MACHO_X64; return 1;
        case XXDEBUG_FORMAT_MACHO_ARM64: *format = XXDEBUGSCRIPT_FORMAT_MACHO_ARM64; return 1;
        case XXDEBUG_FORMAT_MACHO_ARM64E: *format = XXDEBUGSCRIPT_FORMAT_MACHO_ARM64E; return 1;
        case XXDEBUG_FORMAT_AMIGA_HUNK: *format = XXDEBUGSCRIPT_FORMAT_AMIGA_HUNK; return 1;
        case XXDEBUG_FORMAT_OS2_LX: *format = XXDEBUGSCRIPT_FORMAT_LX; return 1;
        case XXDEBUG_FORMAT_WINDOWS_NE: *format = XXDEBUGSCRIPT_FORMAT_WINDOWS_NE; return 1;
        case XXDEBUG_FORMAT_DOS_EXE: *format = XXDEBUGSCRIPT_FORMAT_DOS_EXE; return 1;
        case XXDEBUG_FORMAT_DEX: *format = XXDEBUGSCRIPT_FORMAT_DEX; return 1;
        case XXDEBUG_FORMAT_APK: *format = XXDEBUGSCRIPT_FORMAT_APK; return 1;
        case XXDEBUG_FORMAT_CIL: *format = XXDEBUGSCRIPT_FORMAT_CIL; return 1;
        case XXDEBUG_FORMAT_CPM_Z80: *format = XXDEBUGSCRIPT_FORMAT_CPM_Z80; return 1;
        case XXDEBUG_FORMAT_CPM_8080: *format = XXDEBUGSCRIPT_FORMAT_CPM_8080; return 1;
        case XXDEBUG_FORMAT_CBM_PRG: *format = XXDEBUGSCRIPT_FORMAT_CBM_PRG; return 1;
        case XXDEBUG_FORMAT_S19_6800: *format = XXDEBUGSCRIPT_FORMAT_S19_6800; return 1;
        case XXDEBUG_FORMAT_S19_6809: *format = XXDEBUGSCRIPT_FORMAT_S19_6809; return 1;
        case XXDEBUG_FORMAT_ATARI_PRG: *format = XXDEBUGSCRIPT_FORMAT_ATARI_PRG; return 1;
        default: return 0;
    }
}

static int run_script(int argc, char **argv)
{
    const char *options = NULL, *error = NULL;
    uint64_t base = 0, instruction_limit = 0;
    script_monitor monitor = {0};
    xxdebugscript_format format = XXDEBUGSCRIPT_FORMAT_AUTO;
    int i = 3, have_base = 0, have_format = 0, use_debugger = 0, native = 0;
    if (argc < 5 || !*argv[2]) goto invalid;
    while (i < argc && strcmp(argv[i], "--")) {
        const char *arg = argv[i++];
        if (!strcmp(arg, "--native") || !strcmp(arg, "--xxdebug")) {
            if (use_debugger) {
                fputs("Specify only one script backend, once.\n", stderr);
                return EXIT_FAILURE;
            }
            native = !strcmp(arg, "--native");
#ifndef __linux__
            if (native) {
                fputs("--native script mode requires Linux.\n", stderr);
                return EXIT_FAILURE;
            }
#endif
            use_debugger = 1;
            continue;
        }
        if (!strcmp(arg, "--progress") && !monitor.progress) {
            monitor.progress = 1;
            continue;
        }
        if (i >= argc || !strcmp(argv[i], "--")) goto invalid;
        if (!strcmp(arg, "--options") && !options) options = argv[i];
        else if (!strcmp(arg, "--format") && !have_format) {
            if (!choose_script_format(argv[i], &format)) goto invalid;
            have_format = 1;
        } else if (!strcmp(arg, "--image-base") && !have_base) {
            if (!isdigit((unsigned char)argv[i][0]) || !number(argv[i], &base)) goto invalid;
            have_base = 1;
        } else if (!strcmp(arg, "--guest-limit") && !instruction_limit) {
            if (!cx_positive_count(argv[i], &instruction_limit)) goto invalid;
        } else if (!strcmp(arg, "--guest-timeout-ms") && !monitor.timeout_ms) {
            if (!cx_positive_count(argv[i], &monitor.timeout_ms)) goto invalid;
        } else goto invalid;
        ++i;
    }
    if (i + 1 >= argc || strcmp(argv[i], "--") || !*argv[i + 1]) goto invalid;
    ++i;
    const char *problem = script_input_error(argv[2]);
    if (problem) {
        cxdebugger_clean_label(argv[2]);
        fprintf(stderr, "%s: %s\n", argv[2], problem);
        return EXIT_FAILURE;
    }
    if (native && format != XXDEBUGSCRIPT_FORMAT_AUTO && format != XXDEBUGSCRIPT_FORMAT_ELF32 && format != XXDEBUGSCRIPT_FORMAT_ELF64) {
        fputs("Native script mode accepts Linux ELF targets only.\n", stderr);
        return EXIT_FAILURE;
    }
    if (native) {
        xxwidgets_debugger_project_info info;
        if (xxwidgets_debugger_xxdebug_probe_project(argv[i], &info, NULL) != XXWIDGETS_OK ||
            !(info.backends & XXWIDGETS_DEBUGGER_PROJECT_NATIVE) ||
            (info.format != XXDEBUG_FORMAT_ELF32 && info.format != XXDEBUG_FORMAT_ELF64)) {
            fputs("Select a compatible Linux ELF executable for native script mode.\n", stderr);
            return EXIT_FAILURE;
        }
        if ((format == XXDEBUGSCRIPT_FORMAT_ELF32 && info.format != XXDEBUG_FORMAT_ELF32) ||
            (format == XXDEBUGSCRIPT_FORMAT_ELF64 && info.format != XXDEBUG_FORMAT_ELF64)) {
            fputs("--format does not match the native ELF executable.\n", stderr);
            return EXIT_FAILURE;
        }
    }
    xxdebug *managed = NULL;
    xxdebug_script *script = NULL;
    if (use_debugger || xxdebugscript_format_is_managed(format)) {
#ifdef CXDEBUGGER_MANAGED_SCRIPTS
        if (instruction_limit || monitor.progress || monitor.timeout_ms || have_base) {
            fputs(native ? "--native does not support guest limits, progress, timeouts or image rebasing.\n" :
                  use_debugger ? "--xxdebug does not support guest limits, progress, timeouts or image rebasing.\n" :
                                 "Managed scripts do not support guest limits, progress, timeouts or image rebasing.\n", stderr);
            return EXIT_FAILURE;
        }
        if (xxdebug_create(native ? xxdebug_backend_native() : xxdebug_backend_emul(), NULL, &managed) == XXDEBUG_OK)
            script = xxdebug_script_new(managed, argv[i]);
#else
        fputs(native ? "--native requires the xxdebug script adapter.\n" :
              use_debugger ? "--xxdebug requires the xxdebug script adapter.\n" :
                             "Managed scripts require the xxdebug script adapter.\n", stderr);
        return EXIT_FAILURE;
#endif
    } else script = xxdebug_script_new_emul_limited(argv[i], instruction_limit);
    if (!script) {
        if (managed) xxdebug_destroy(managed);
        fputs("Cannot initialize the script engine.\n", stderr);
        return EXIT_FAILURE;
    }
    xxdebug_script_set_launch(script, format, 0, argc - i, (const char *const *)(argv + i), NULL);
    xxdebug_script_set_image_base(script, base);
    int ok = !options || xxdebug_script_set_options(script, options, &error);
    if (ok && (monitor.progress || monitor.timeout_ms)) {
        monitor.started = (uint64_t)xx_rt_clock_ms();
        ok = xxdebug_script_set_poll(script, poll_script, &monitor);
        if (!ok) error = "guest progress monitoring is unavailable";
    }
    if (ok) ok = xxdebug_script_run_file(script, argv[2], &error);
    if (monitor.expired || !ok) cxdebugger_clean_label(argv[2]);
    if (monitor.expired)
        fprintf(stderr, "%s: guest timeout after %" PRIu64 " ms (limit %" PRIu64 " ms)\n", argv[2],
                (uint64_t)xx_rt_clock_ms() - monitor.started, monitor.timeout_ms);
    else if (!ok) {
        char detail[1024];
        snprintf(detail, sizeof(detail), "%s", error ? error : "script failed");
        cxdebugger_clean_label(detail);
        fprintf(stderr, "%s: %s\n", argv[2], detail);
    } else if (xxdebug_script_stopped(script)) puts("Script complete. Target stopped by script.");
    else if (xxdebug_script_exit_code(script) == -1) puts("Script complete. No guest exit code.");
    else printf("Script complete. Target exit code %d\n", xxdebug_script_exit_code(script));
    xxdebug_script_free(script);
    if (managed) xxdebug_destroy(managed);
    return monitor.expired ? 124 : ok ? EXIT_SUCCESS : EXIT_FAILURE;
invalid:
    usage(stderr);
    return EXIT_FAILURE;
}

int main(int argc, char **argv)
{
    console_state state = {0};
#ifdef CXDEBUGGER_SYMBOLS
    state.symbols.options.automatic = state.symbols.options.elf = state.symbols.options.dwarf = 1;
    state.symbols.options.offsets = state.symbols.options.demangle = 1;
    state.labels.resolve = native_label;
    state.labels.context = &state;
#endif
    /* Fit a full 4096-byte patch even when every byte is written as "0xNN ". */
    char line[32768];
    int result = EXIT_SUCCESS;
    if (argc > 1 && !strcmp(argv[1], "--check-script")) return check_scripts(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--script")) return run_script(argc, argv);
    cxdebugger_trace_defaults(&state.trace_settings);
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("CXDebugger " CXDEBUGGER_VERSION);
        return EXIT_SUCCESS;
    }
    if (!install_interrupt_handler()) {
        perror("SIGINT handler");
        return EXIT_FAILURE;
    }
    /* Avoid stdio read-ahead hiding terminal control lines from poll(). */
    (void)setvbuf(stdin, NULL, _IONBF, 0);
    printf("CXDebugger %s — console\n", CXDEBUGGER_VERSION);
    puts("Type help for commands. Ctrl-C interrupts execution.");
    if (argc > 1 && !open_command(&state, argc - 1, argv + 1, 1)) {
        (void)close_target(&state, 0);
        project_clear(&state.project);
        project_clear(&state.last_launch);
        return EXIT_FAILURE;
    }
    for (;;) {
        if (state.quit_requested || state.end_requested) {
            int quit = state.quit_requested;
            state.quit_requested = state.end_requested = 0;
            if (close_target(&state, 0)) {
                if (quit) break;
                puts("Session ended.");
            }
        }
        char prompt[64];
        snprintf(prompt, sizeof(prompt), "cxdbg[thread=%" PRIu64 "]> ", state.tid);
        char *input;
#ifdef CXDEBUGGER_LIBEDIT
        if (cx_console_interactive()) {
            input = cx_console_line(prompt, line, sizeof(line), &interrupted);
            if (!input && errno == E2BIG) {
                fputs("Command is too long.\n", stderr);
                continue;
            }
        } else
#endif
        {
            fputs(prompt, stdout);
            fflush(stdout);
            errno = 0;
            input = fgets(line, sizeof(line), stdin);
        }
        if (!input) {
            if (interrupted || errno == EINTR) {
                interrupted = 0;
                clearerr(stdin);
                putchar('\n');
                continue;
            }
            putchar('\n');
            if (!close_target(&state, 0)) result = EXIT_FAILURE;
            break;
        }
        if (!strchr(line, '\n') && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {
            }
            fputs("Command is too long.\n", stderr);
            continue;
        }
        if (!command(&state, line)) break;
    }
    project_clear(&state.project);
    project_clear(&state.last_launch);
#ifdef __linux__
    cx_marks_clear(&state.marks);
#endif
    return result;
}
