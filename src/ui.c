/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include "code_address.h"
#include "ui.h"
#ifdef __linux__
#include "linux_maps.h"
#include "linux_process.h"
#endif
#include "breakpoint_defaults.h"
#include "positive_count.h"
#include "restart_check.h"
#include "trace_writer.h"
#include "actions.h"
#include <xxwidgets/xxwidgets_translation.h>
#include "worker.h"
#ifdef CXDEBUGGER_STORE
#include "breakpoint_store.h"
#endif
#include <xxfclib/threads/xx_threads.h>
#ifdef CXDEBUGGER_GTK_COLORS
#include "disasm_colors.h"
#include "breakpoint_store.h"
#include "fonts.h"
#ifdef __linux__
#include "hex_find.h"
#include "script_dialog.h"
#endif
#include "shortcuts.h"
#ifdef CXDEBUGGER_SYMBOLS
#include "modules.h"
#endif
#endif
#include <xxwidgets/xxwidgets_forms.h>
#include <xxwidgets/xxwidgets_recent_files.h>
#include <xxwidgets/xxwidgets_stack.h>
#include <xxwidgets/xxwidgets_registers.h>
#include <xxwidgets/xxwidgets_debugger_xxdebug.h>
#include <xxwidgets/xxwidgets_combobox.h>
#include <xxwidgets/debugger/xxwidgets_debugger_project_dialog.h>
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include <errno.h>
#include <xxwidgets/debugger/xxwidgets_debugger_number.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/ioctl.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

#ifdef CXDEBUGGER_GTK_COLORS
#define KEY(action, fallback) (ui->has_menu ? cx_key(ui->window, action) : fallback)
#else
#define KEY(action, fallback) fallback
#endif

#ifndef CXDEBUGGER_VERSION
#define CXDEBUGGER_VERSION "0.1.0"
#endif

typedef struct {
    uint64_t address;
    xxwidgets_hex_position hex;
    int row;
    double x, y;
} navigation_position;

typedef struct {
    navigation_position positions[32];
    size_t count;
} navigation_stack;

typedef struct {
    navigation_stack back, forward;
} navigation_history;

enum { NAV_NEW, NAV_BACK, NAV_FORWARD, NAV_INSTRUCTION };

typedef struct debugger_ui {
    xxwidgets_app *app;
    xxwidgets_widget *window, *path, *browse, *launch, *pid, *attach, *emulate, *format;
    xxwidgets_widget *run, *pass, *step, *trace, *pause, *end, *bp_address, *bp_type, *bp_access, *bp_size, *bp_repeat, *bp_count, *bp_opcode, *breakpoint, *panes[4],
        *status, *output;
    xxwidgets_debugger *view;
    cxdebugger_worker *worker;
#ifdef CXDEBUGGER_SYMBOLS
    uint64_t symbol_request, symbol_base, symbol_change;
    int symbol_code, symbol_loading;
#endif
    cxdebugger_worker_update update;
    xxwidgets_debugger_session cached_session;
    const xxwidgets_debugger_session *session;
    const char *working_directory;
    const char *const *initial_argv;
    int initial_argc;
    /* argv, when supplied by main(), lives for the full UI session. */
    const char *const *restart_argv;
    int restart_argc;
    uint64_t restart_after_end;
    xxwidgets_debugger_project_settings restart_project;
    xxwidgets_debugger_project_settings project;
#ifdef CXDEBUGGER_GTK_COLORS
    GtkWidget *modules, *breakpoints, *log, *log_editor, *threads, *call_stack, *memory_map, *process_info, *hex_find;
#if defined(CXDEBUGGER_SYMBOLS) && defined(__linux__)
    GtkWidget *bookmark_view;
    uint64_t snapshot_session;
    cx_bookmarks marks;
#endif
    DebuggerDefaults launch_defaults;
    unsigned applied_revision;
#endif
    xxwidgets_debugger_trace_settings trace_settings;
#ifdef __linux__
    cx_stop_rules tui_rules;
#endif
    int has_menu, menu_state;
    unsigned char menu_disabled[ACTION_RECENT_FIRST];
    struct { xxwidgets_widget *widget; const char *source; } labels[32];
    size_t label_count;
    xxwidgets_recent_files *recent;
    char recent_path[4096], launched_path[4096];
    uint64_t launch_command;
    uint64_t pending_command, rendered_snapshot, rendered_stop, rendered_tid, follow_command;
    xxwidgets_debugger_control_id follow_pane;
    size_t follow_bytes;
    size_t linked_hex_offset, linked_hex_length;
    uint64_t toggle_command, toggle_address;
    navigation_position previous_position, restore_position;
    int direction;
    navigation_history history[4];
#ifdef CXDEBUGGER_GTK_COLORS
    double scroll[4][2];
    int restore_scroll;
#endif
    int action, actions[32], action_head, action_count;
    int running, failed, refresh, ending, has_state;
    int exit_code, small_window, terminal_width, terminal_height;
    size_t tui_control_count;
    xxwidgets_widget *resize_focus;
    int bp_choices_dirty, apply_bp_defaults, bp_type_changed, bp_access_changed, shown_data_access;
    xxwidgets_debugger_breakpoint_support shown_support[XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT][4];
    uint32_t shown_encodings;
    xxwidgets_debugger_session_state state;
    char diagnostic[320];
} debugger_ui;

static int minimum_rows(const debugger_ui *ui)
{
    /* Nine rows of controls plus the compact native debugger view. */
    return ui->has_menu ? 18 : 22;
}

static xxwidgets_status set_panes(debugger_ui *ui, unsigned mask)
{
    for (int i = 0; i < 4; ++i) {
        int visible = (mask >> i) & 1;
        xxwidgets_status status = xxwidgets_widget_set_value(ui->panes[i], visible);
        if (status == XXWIDGETS_OK) status = xxwidgets_debugger_set_panel_visible(ui->view, (xxwidgets_debugger_control_id)i, visible);
        if (status != XXWIDGETS_OK) return status;
    }
    return XXWIDGETS_OK;
}

#ifdef CXDEBUGGER_GTK_COLORS
typedef struct {
    unsigned mask, left, top;
} pane_layout;

static char *pane_layout_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "CXDebugger", "layout.ini", NULL);
}

static xxwidgets_status load_panes(debugger_ui *ui, pane_layout *initial)
{
    char *path = pane_layout_path();
    GKeyFile *file = g_key_file_new();
    xxwidgets_status status = XXWIDGETS_OK;
    *initial = (pane_layout){15, 65, 60};
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL)) {
        int mask = g_key_file_get_integer(file, "Panes", "Visible", NULL);
        int left = g_key_file_get_integer(file, "Panes", "Left", NULL);
        int top = g_key_file_get_integer(file, "Panes", "Top", NULL);
        if (mask > 0 && mask <= 15 && left > 0 && left < 100 && top > 0 && top < 100) {
            *initial = (pane_layout){mask, left, top};
            status = xxwidgets_debugger_set_split(ui->view, left, top);
            if (status == XXWIDGETS_OK) status = set_panes(ui, mask);
        }
    }
    g_key_file_unref(file);
    g_free(path);
    return status;
}

static void save_panes(debugger_ui *ui, pane_layout initial)
{
    pane_layout current = {0};
    if (xxwidgets_debugger_get_split(ui->view, &current.left, &current.top) != XXWIDGETS_OK) return;
    for (int i = 0; i < 4; ++i) {
        int visible;
        if (xxwidgets_debugger_get_panel_visible(ui->view, (xxwidgets_debugger_control_id)i, &visible) != XXWIDGETS_OK) return;
        if (visible) current.mask |= 1u << i;
    }
    /* Always reopen with a usable workspace. Leave other instances' changes
     * alone when this window's layout has not changed. */
    if (!current.mask) current.mask = 15;
    if (current.mask == initial.mask && current.left == initial.left && current.top == initial.top) return;
    GKeyFile *file = g_key_file_new();
    g_key_file_set_integer(file, "Panes", "Visible", current.mask);
    g_key_file_set_integer(file, "Panes", "Left", current.left);
    g_key_file_set_integer(file, "Panes", "Top", current.top);
    char *path = pane_layout_path();
    char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) || !g_key_file_save_to_file(file, path, NULL))
        g_warning("Could not save debugger pane layout to %s", path);
    g_free(dir);
    g_free(path);
    g_key_file_unref(file);
}
#endif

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

static int parse_number(const char *text, uint64_t *value)
{
    char *end;
    unsigned long long parsed;
    if (!text || !*text || *text == '-' || *text == '+') return 0;
    errno = 0;
    parsed = strtoull(text, &end, text[0] == '0' && (text[1] == 'x' || text[1] == 'X') ? 16 : 10);
    if (errno || *end) return 0;
    *value = (uint64_t)parsed;
    return 1;
}

static int parse_format(const char *name, xxdebug_format *format)
{
    size_t i;
    for (i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (!strcmp(name, formats[i].name)) {
            *format = formats[i].value;
            return 1;
        }
    return 0;
}

static xxwidgets_status set_text(xxwidgets_widget *widget, const char *text)
{
    char current[768];
    if (xxwidgets_widget_get_text(widget, current, sizeof(current), NULL) == XXWIDGETS_OK && !strcmp(current, text)) return XXWIDGETS_OK;
    return xxwidgets_widget_set_text(widget, text);
}

static void diagnostic(debugger_ui *ui, const char *message)
{
    /* Diagnostics are displayed in a label, never sent to the terminal. */
    size_t i, j = 0;
    for (i = 0; message && message[i] && j + 1 < sizeof(ui->diagnostic); ++i) {
        unsigned char ch = (unsigned char)message[i];
        if (ch >= 32 && ch < 127) ui->diagnostic[j++] = (char)ch;
        else if (ch == '\n' || ch == '\r' || ch == '\t') ui->diagnostic[j++] = ' ';
        else if (j + 4 < sizeof(ui->diagnostic)) {
            snprintf(ui->diagnostic + j, 5, "\\x%02X", (unsigned)ch);
            j += 4;
        }
    }
    ui->diagnostic[j] = 0;
}

static int combo_choice(xxwidgets_widget *widget)
{
    xx_var value = {0};
    return xxwidgets_combobox_get_current(widget, &value) == XXWIDGETS_OK && value.type == XX_VAR_TYPE_UINT64 && value.val.u64 <= 8 ? (int)value.val.u64 : -1;
}

static xxwidgets_status combo_choices(xxwidgets_app *app, xxwidgets_widget *widget, const char *const *names, const int *values, size_t count, int selected)
{
    xx_meta_string records[6] = {0};
    xx_str_w_s labels[6] = {0};
    if (count > 6) return XXWIDGETS_INVALID_ARGUMENT;
    wchar_t text[6][64];
    int index = -1;
    for (size_t i = 0; i < count; ++i) {
        const char *name = xxwidgets_app_gettext(app, names[i]);
#ifdef CXDEBUGGER_GTK_COLORS
        size_t length = 0;
        while (*name && length < 63) {
            text[i][length++] = (wchar_t)g_utf8_get_char(name);
            name = g_utf8_next_char(name);
        }
        text[i][length] = 0;
#else
        if (mbstowcs(text[i], name, 64) >= 64) return XXWIDGETS_INVALID_ARGUMENT;
#endif
        labels[i].data = text[i];
        labels[i].length = wcslen(text[i]);
        labels[i].capacity = labels[i].length + 1;
        labels[i].is_view = true;
        records[i].meta_string = &labels[i];
        records[i].var.type = XX_VAR_TYPE_UINT64;
        records[i].var.val.u64 = (uint64_t)values[i];
        if (values[i] == selected) index = (int)i;
    }
    xxwidgets_status status = xxwidgets_combobox_set_records(widget, records, count);
    return status == XXWIDGETS_OK ? xxwidgets_widget_set_value(widget, index) : status;
}

static xxwidgets_status repeat_choices(debugger_ui *ui, int selected)
{
    const char *names[] = {"Always", "One-shot", "Count"};
    const int values[] = {XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS, XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ONESHOT, XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT};
    return combo_choices(ui->app, ui->bp_repeat, names, values, 3, selected);
}

static xxwidgets_status encoding_choices(debugger_ui *ui, int initialize, int reset)
{
    const char *names[6];
    int values[6], selected = initialize || reset ? XXWIDGETS_DEBUGGER_SW_DEFAULT : combo_choice(ui->bp_opcode);
    uint32_t mask = initialize ? 1u : ui->update.software_encodings;
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui->has_menu && (reset || ui->bp_type_changed) && combo_choice(ui->bp_type) == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE) {
        selected = ui->launch_defaults.bp.encoding;
        if (!(mask & (1u << selected))) {
            selected = XXWIDGETS_DEBUGGER_SW_DEFAULT;
            diagnostic(ui, "Requested software instruction unavailable. Using default.");
        }
    }
#endif
    if (combo_choice(ui->bp_type) != XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE) {
        mask = 1u;
        selected = XXWIDGETS_DEBUGGER_SW_DEFAULT;
    }
    size_t count = 0;
    for (int i = XXWIDGETS_DEBUGGER_SW_DEFAULT; i <= XXWIDGETS_DEBUGGER_SW_HLT; ++i)
        if (mask & (1u << i)) {
            names[count] = cx_encoding_name(i);
            values[count++] = i;
        }
    xxwidgets_status status = combo_choices(ui->app, ui->bp_opcode, names, values, count, selected);
    if (status == XXWIDGETS_OK && selected >= 0 && combo_choice(ui->bp_opcode) < 0)
        diagnostic(ui, "The selected software opcode is unavailable. Choose a supported opcode.");
    ui->shown_encodings = ui->update.software_encodings;
    return status;
}

static const char *const type_names[] = {"Software", "Hardware", "Hidden", "Trace", "Memory"};
static const char *const access_names[] = {"Execute", "Read", "Write", "Read-write"};

static xxwidgets_status breakpoint_choices(debugger_ui *ui, int initialize)
{
    static const char *size_names[] = {"1", "2", "4", "8"};
    if (!initialize && !ui->update.has_target) {
        memcpy(ui->shown_support, ui->update.breakpoint_support, sizeof(ui->shown_support));
        ui->shown_encodings = ui->update.software_encodings;
        ui->bp_choices_dirty = 0;
        return XXWIDGETS_OK;
    }
    const char *names[XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT];
    int values[XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT], type = initialize ? 0 : combo_choice(ui->bp_type);
    int access = initialize ? 0 : combo_choice(ui->bp_access);
    int size = initialize ? 1 : combo_choice(ui->bp_size);
    int reset = !initialize && ui->apply_bp_defaults && ui->update.snapshot.valid;
    if (reset) {
        ui->apply_bp_defaults = 0;
        type = ui->project.breakpoint_type;
        if (!ui->update.breakpoint_support[type][0].sizes) {
            diagnostic(ui, "Requested execute breakpoint unavailable. Using software.");
            type = 0;
        }
        access = 0;
        size = 1;
    }
#ifdef CXDEBUGGER_GTK_COLORS
    if (!initialize && ui->has_menu) {
        const BreakpointDefaults *bp = &ui->launch_defaults.bp;
        if (reset) {
            char text[32];
            snprintf(text, sizeof(text), "%" PRIu64, bp->count);
            xxwidgets_status status = repeat_choices(ui, bp->repeat);
            if (status == XXWIDGETS_OK) status = set_text(ui->bp_count, text);
            if (status != XXWIDGETS_OK) return status;
        }
        if (reset || ui->bp_type_changed) {
            access = type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY ? bp->memory_access :
                     type == XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE ? bp->access : XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE;
            if (type >= 0 && !ui->update.breakpoint_support[type][access].sizes) {
                access = XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE;
                diagnostic(ui, "Requested breakpoint access unavailable. Using execute.");
            }
        }
        if ((type == XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE || type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY) && access > 0 && (reset || ui->bp_type_changed || ui->bp_access_changed)) {
            uint32_t mask = ui->update.breakpoint_support[type][access].sizes;
            /* A change between data access modes should keep an explicit
             * size if supported. Apply defaults on entry from Execute. */
            if (reset || ui->bp_type_changed || !ui->shown_data_access || !(mask & size))
                size = 1 << (type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY ? bp->memory_size : bp->size_index);
            if (mask && !(mask & size)) {
                size = (int)(mask & (0u - mask));
                diagnostic(ui, "Requested data size unavailable. Using the smallest supported size.");
            }
        }
    }
#endif
    size_t count = 0;
    for (int i = 0; i < XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT; ++i) {
        int supported = initialize && i == 0;
        for (int j = 0; j < 4; ++j) supported |= ui->update.breakpoint_support[i][j].sizes != 0;
        if (supported) {
            names[count] = type_names[i];
            values[count++] = i;
        }
    }
    xxwidgets_status status = combo_choices(ui->app, ui->bp_type, names, values, count, type);
    if (status != XXWIDGETS_OK) return status;
    int valid_type = combo_choice(ui->bp_type);
    count = 0;
    for (int i = 0; i < 4; ++i)
        if ((initialize && i == 0) || (valid_type >= 0 && ui->update.breakpoint_support[valid_type][i].sizes)) {
            names[count] = access_names[i];
            values[count++] = i;
        }
    status = combo_choices(ui->app, ui->bp_access, names, values, count, access);
    if (status != XXWIDGETS_OK) return status;
    int valid_access = combo_choice(ui->bp_access);
    uint32_t sizes = valid_type >= 0 && valid_access >= 0 ? ui->update.breakpoint_support[valid_type][valid_access].sizes : 0;
    if (initialize || valid_access == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE) {
        sizes = 1;
        size = 1;
    }
    count = 0;
    for (int i = 0; i < 4; ++i)
        if (sizes & (1u << i)) {
            names[count] = size_names[i];
            values[count++] = 1 << i;
        }
    status = combo_choices(ui->app, ui->bp_size, names, values, count, size);
    if (!initialize && ui->update.has_target && ((type >= 0 && valid_type < 0) || (access >= 0 && valid_access < 0) || (size >= 0 && combo_choice(ui->bp_size) < 0)))
        diagnostic(ui, "The selected breakpoint settings are unavailable. Choose a supported type, access and size.");
    memcpy(ui->shown_support, ui->update.breakpoint_support, sizeof(ui->shown_support));
    ui->bp_choices_dirty = 0;
    if (status == XXWIDGETS_OK) status = encoding_choices(ui, initialize, reset);
    ui->shown_data_access = valid_access > 0;
    ui->bp_type_changed = ui->bp_access_changed = 0;
    return status;
}

static void session_error(debugger_ui *ui, xxwidgets_status status)
{
    const char *message = ui->session && ui->session->ops->error_message ? ui->session->ops->error_message(ui->session->context) : NULL;
    diagnostic(ui, message && *message ? message : xxwidgets_status_string(status));
}

static int submit_command(debugger_ui *ui, const cxdebugger_worker_command *command)
{
    uint64_t id;
    xxwidgets_status status = cxdebugger_worker_submit(ui->worker, command, &id);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return 0;
    }
    ui->pending_command = id;
    ui->has_state = 0;
    return 1;
}

static void save_launch_path(debugger_ui *ui, const xxwidgets_debugger_project_settings *project)
{
    const char *path = project->program;
    strcpy(ui->launched_path, path);
#ifndef _WIN32
    if (*path == '/') return;
    char relative[sizeof(ui->launched_path)];
    char *absolute = NULL;
#ifdef __linux__
    /* execvp resolves bare commands after chdir. Wait for the worker's
     * PID so we can match the launched file against PATH candidates. */
    if (!project->emulate && !strchr(path, '/')) {
        ui->launched_path[0] = 0;
        return;
    }
    /* xxdebug_linux resolves explicit paths before chdir. */
    absolute = realpath(path, NULL);
#endif
    if (!absolute && !project->emulate && project->working_directory[0]) {
        int n = snprintf(relative, sizeof(relative), "%s/%s", project->working_directory, path);
        if (n > 0 && (size_t)n < sizeof(relative)) path = relative;
    }
    if (!absolute) absolute = realpath(path, NULL);
    if (absolute && strlen(absolute) < sizeof(ui->launched_path)) strcpy(ui->launched_path, absolute);
    free(absolute);
#endif
}

static void start_target(debugger_ui *ui, int attach, int restart)
{
    cxdebugger_worker_command command = {0};
    char pid_text[32], format_text[32];
    xxdebug_format format;
    if (ui->pending_command || (!restart && ui->update.has_target && ui->state != XXWIDGETS_DEBUGGER_SESSION_EXITED && ui->state != XXWIDGETS_DEBUGGER_SESSION_EMPTY)) {
        diagnostic(ui, "End the current session before opening another target.");
        return;
    }
    command.kind = restart ? CXDEBUGGER_COMMAND_RESTART_EMULATED :
                   attach ? CXDEBUGGER_COMMAND_ATTACH : CXDEBUGGER_COMMAND_LAUNCH;
    command.preview_strings = 1; /* Also captures caller frames for Step Out in the TUI. */
    command.project = ui->project;
    if (!command.project.cpu_profile) command.project.cpu_profile = xxwidgets_debugger_host_profile();
    if (xxwidgets_widget_get_value(ui->emulate, &command.project.emulate) != XXWIDGETS_OK ||
        xxwidgets_widget_get_text(ui->path, command.project.program, sizeof(command.project.program), NULL) != XXWIDGETS_OK ||
        xxwidgets_widget_get_text(ui->pid, pid_text, sizeof(pid_text), NULL) != XXWIDGETS_OK ||
        xxwidgets_widget_get_text(ui->format, format_text, sizeof(format_text), NULL) != XXWIDGETS_OK) {
        diagnostic(ui, "The path or target options are too long.");
        return;
    }
    if (attach) {
        if (command.project.emulate || !parse_number(pid_text, &command.pid) || !command.pid) {
            diagnostic(ui, "Attach needs a native backend and a valid PID.");
            return;
        }
    } else {
        if (!command.project.program[0]) {
            diagnostic(ui, "Choose a program to debug.");
            return;
        }
        if (!parse_format(format_text, &format) || (!command.project.emulate && format != XXDEBUG_FORMAT_AUTO)) {
            diagnostic(ui, "Format must be auto for native; emulator: auto, com, mz, pe32, pe64, elf32, elf64, macho32, macho64, hunk, lx, ne, dos-exe, prg, cpm-z80, cpm-8080, cbm-prg, s19-6800, s19-6809, dex, apk, cil.");
            return;
        }
        if (command.project.emulate && ui->project.emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM)
            command.project.emulate = XXWIDGETS_DEBUGGER_ENGINE_KVM;
        command.project.format = (xxwidgets_debugger_project_format)format;
        command.argc = ui->initial_argc;
        command.argv = ui->initial_argv;
    }
    if (!submit_command(ui, &command)) return;
    ui->rendered_stop = 0;
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS) && defined(__linux__)
    ui->snapshot_session = ui->pending_command;
#endif
    if (!attach) {
        ui->restart_project = command.project;
        ui->restart_argc = command.argc;
        ui->restart_argv = command.argv;
    }
    if (ui->recent && !attach) {
        save_launch_path(ui, &command.project);
        ui->launch_command = ui->pending_command;
    }
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui->has_menu) ui->trace_settings = ui->launch_defaults.trace;
#endif
    ui->apply_bp_defaults = 1;
    ui->initial_argc = 0;
    ui->initial_argv = NULL;
    ui->refresh = 0;
    if (xxwidgets_debugger_clear(ui->view) != XXWIDGETS_OK) diagnostic(ui, "Could not clear the previous view.");
}

static void request_end(debugger_ui *ui, int quit)
{
    cxdebugger_worker_command command = {0};
    ui->restart_after_end = 0;
    command.kind = quit ? CXDEBUGGER_COMMAND_QUIT : CXDEBUGGER_COMMAND_END;
    (void)submit_command(ui, &command);
}

static int can_restart(const debugger_ui *ui)
{
    return ui->update.has_target && !ui->update.attached && !ui->update.tracing && !ui->ending &&
           !ui->pending_command && !ui->restart_after_end && ui->restart_project.program[0] &&
           (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED || ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED);
}

static void restart_launch(debugger_ui *ui)
{
    /* The project controls may already contain defaults for the next launch.
     * Always restore the settings belonging to the session being restarted. */
    const xxwidgets_debugger_project_settings *saved = &ui->restart_project;
    xxwidgets_status status = xxwidgets_widget_set_text(ui->path, saved->program);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_value(ui->emulate, !!saved->emulate);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_text(ui->format, formats[saved->format].name);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    ui->project = *saved;
    ui->initial_argc = ui->restart_argc;
    ui->initial_argv = ui->restart_argv;
    start_target(ui, 0, !!saved->emulate);
    ui->initial_argc = 0;
    ui->initial_argv = NULL;
}

static int target_is_idle(const debugger_ui *ui)
{
    return !ui->pending_command && !ui->ending &&
           (!ui->update.has_target || ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED || ui->state == XXWIDGETS_DEBUGGER_SESSION_EMPTY);
}

static void change_recent(debugger_ui *ui, const char *path)
{
    /* Merge launches from other windows before updating the per-user list. */
    if (path) {
        if (ui->recent_path[0] && xxwidgets_recent_files_load(ui->recent, ui->recent_path) != XXWIDGETS_OK) {
            diagnostic(ui, "Cannot read Recent Files. History was left unchanged.");
            return;
        }
        if (xxwidgets_recent_files_add(ui->recent, path) != XXWIDGETS_OK) {
            diagnostic(ui, "Cannot add this path to Recent Files.");
            ui->menu_state = 0;
            return;
        }
    } else xxwidgets_recent_files_clear(ui->recent);
    ui->menu_state = 0;
    if (ui->recent_path[0] && xxwidgets_recent_files_save(ui->recent, ui->recent_path) != XXWIDGETS_OK)
        diagnostic(ui, "Could not save Recent Files.");
}

static void remember_launch(debugger_ui *ui)
{
#ifdef __linux__
    if (!ui->launched_path[0]) {
        const xxwidgets_debugger_project_settings *saved = &ui->restart_project;
        char candidate[8192];
        if (!cx_find_native_program(saved->program, saved->working_directory, ui->update.native_pid, candidate, sizeof(candidate))) return;
        char *absolute = realpath(candidate, NULL);
        if (absolute && strlen(absolute) < sizeof(ui->launched_path)) strcpy(ui->launched_path, absolute);
        free(absolute);
    }
#endif
    if (ui->launched_path[0]) change_recent(ui, ui->launched_path);
}

static void open_project(debugger_ui *ui, int choose_file, const char *recent)
{
    xxwidgets_debugger_project_settings settings = ui->project;
    xxwidgets_debugger_project_settings fresh = {0};
    int use_program_folder = 1;
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui->has_menu) {
        fresh = ui->launch_defaults.project;
        use_program_folder = ui->launch_defaults.directory == CX_DIR_PROGRAM;
    }
#endif
    char format[32];
    char *selected = NULL;
    int accepted = 0;
    size_t i;
    xxwidgets_status status;
    if (!target_is_idle(ui)) {
        diagnostic(ui, "End the current session before opening another target.");
        return;
    }
    status = xxwidgets_widget_get_text(ui->path, settings.program, sizeof(settings.program), NULL);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_get_value(ui->emulate, &settings.emulate);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_get_text(ui->format, format, sizeof(format), NULL);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, "The program path or format is too long.");
        return;
    }
    if (settings.emulate && ui->project.emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM && !strcmp(settings.program, ui->project.program))
        settings.emulate = XXWIDGETS_DEBUGGER_ENGINE_KVM;
    settings.format = XXWIDGETS_DEBUGGER_FORMAT_AUTO;
    if (settings.emulate)
        for (i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
            if (!strcmp(format, formats[i].name)) settings.format = (xxwidgets_debugger_project_format)i;
    if (recent) {
        if (strlen(recent) >= sizeof(settings.program)) {
            diagnostic(ui, "The recent program path is too long.");
            return;
        }
        if (strcmp(recent, settings.program)) settings = fresh;
        strcpy(settings.program, recent);
    } else if (choose_file && xxwidgets_file_dialog_available(ui->app)) {
        status = xxwidgets_file_dialog(ui->window, XXWIDGETS_FILE_DIALOG_OPEN, "Open File", settings.program, &selected, &accepted);
        if (status != XXWIDGETS_OK || !accepted) {
            free(selected);
            if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
            return;
        }
        if (strlen(selected) >= sizeof(settings.program)) {
            free(selected);
            diagnostic(ui, "The selected program path is too long.");
            return;
        }
        if (strcmp(selected, settings.program)) settings = fresh;
        strcpy(settings.program, selected);
        free(selected);
    }
    if (ui->project.program[0] && strcmp(settings.program, ui->project.program)) {
        strcpy(fresh.program, settings.program);
        settings = fresh;
    }
    /* Do not duplicate a relative program prefix by also changing into it. */
    int absolute_program = settings.program[0] == '/';
#ifdef _WIN32
    absolute_program = absolute_program || settings.program[0] == '\\' ||
                       (settings.program[0] && settings.program[1] == ':' && (settings.program[2] == '/' || settings.program[2] == '\\'));
#endif
    if (use_program_folder && !settings.working_directory[0] && absolute_program) {
        const char *slash = strrchr(settings.program, '/');
#ifdef _WIN32
        const char *backslash = strrchr(settings.program, '\\');
        if (backslash && (!slash || backslash > slash)) slash = backslash;
#endif
        if (slash) {
            size_t length = (size_t)(slash - settings.program) + 1;
            memcpy(settings.working_directory, settings.program, length);
            settings.working_directory[length] = 0;
        }
    }
    status = xxwidgets_debugger_project_dialog_exports(ui->window, &settings, xxwidgets_debugger_xxdebug_probe_exports, &accepted);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (!accepted) return;
    ui->project = settings;
    ui->initial_argc = 0;
    ui->initial_argv = NULL;
    status = xxwidgets_widget_set_text(ui->path, settings.program);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_value(ui->emulate, !!settings.emulate);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_text(ui->format, formats[settings.format].name);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    ui->has_state = 0;
    start_target(ui, 0, 0);
}

static void attach_process(debugger_ui *ui)
{
    uint64_t pid = 0;
    char text[32];
    int accepted = 0;
    xxwidgets_status status;
    if (!target_is_idle(ui)) {
        diagnostic(ui, "End the current session before attaching another target.");
        return;
    }
    if (xxwidgets_widget_get_text(ui->pid, text, sizeof(text), NULL) == XXWIDGETS_OK) (void)parse_number(text, &pid);
    status = xxwidgets_debugger_attach_dialog(ui->window, &pid, &accepted);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (!accepted) return;
    snprintf(text, sizeof(text), "%" PRIu64, pid);
    status = xxwidgets_widget_set_text(ui->pid, text);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_value(ui->emulate, 0);
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_text(ui->format, "auto");
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    ui->has_state = 0;
    start_target(ui, 1, 0);
}

/* Both panes use the same immutable stop snapshot. Never read a running
 * target or relabel bytes beyond the captured memory range. */
static xxwidgets_status follow_instruction(debugger_ui *ui, int row)
{
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
    if (ui->update.hex_pinned || !ui->session || !s->valid || row < 0 || (size_t)row >= s->instruction_count || ui->pending_command) return XXWIDGETS_OK;
    uint64_t base;
    unsigned int columns;
    if (xxwidgets_hexview_get_layout(hex, &base, &columns) != XXWIDGETS_OK || base != s->memory_address) return XXWIDGETS_OK;
    const cxdebugger_snapshot_instruction *ins = &s->instructions[row];
    uint64_t offset = cx_instruction_base(s, ins->address) - base;
    size_t bytes = cx_instruction_size(s, ins);
    if (offset >= s->memory_size || bytes > s->memory_size - offset || xxwidgets_hexview_size(hex) != s->memory_size)
        return XXWIDGETS_OK;
    return xxwidgets_hexview_set_selection(hex, (size_t)offset, bytes);
}

static uint64_t pane_address(const cxdebugger_snapshot *s, xxwidgets_debugger_control_id pane)
{
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM) return s->disassembly_address;
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_HEX) return s->memory_address;
    return s->stack_address;
}

static int cursor_instruction(debugger_ui *ui, uint64_t *address)
{
    xxwidgets_widget *code = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM);
    xxwidgets_debugger_instruction row;
    int index = -1;
    if (xxwidgets_widget_get_value(code, &index) != XXWIDGETS_OK || index < 0 ||
        xxwidgets_debugger_disasm_get_row(code, index, &row) != XXWIDGETS_OK ||
        !cxdebugger_snapshot_decoded(&ui->update.snapshot, row.address)) return 0;
    if (address) *address = row.address;
    return 1;
}

static int navigation_ready(debugger_ui *ui)
{
    if (ui->session && !ui->ending && !ui->pending_command && !ui->update.tracing && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) return 1;
    diagnostic(ui, "Pause the target before navigating.");
    return 0;
}

static navigation_position capture_position(debugger_ui *ui, xxwidgets_debugger_control_id pane)
{
    xxwidgets_widget *widget = xxwidgets_debugger_control(ui->view, pane);
    navigation_position pos = {.address = pane_address(&ui->update.snapshot, pane), .row = -1};
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_HEX)
        (void)xxwidgets_hexview_get_position(widget, &pos.hex);
    else
        (void)xxwidgets_widget_get_value(widget, &pos.row);
#ifdef CXDEBUGGER_GTK_COLORS
    GtkWidget *view = xxwidgets_widget_native_handle(widget);
    if (ui->has_menu && GTK_IS_SCROLLABLE(view)) {
        pos.x = gtk_adjustment_get_value(gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(view)));
        pos.y = gtk_adjustment_get_value(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view)));
    }
#endif
    return pos;
}

static void restore_position(debugger_ui *ui, xxwidgets_widget *widget)
{
    const navigation_position *p = &ui->restore_position;
    if (ui->follow_pane == XXWIDGETS_DEBUGGER_CONTROL_HEX) {
        (void)xxwidgets_hexview_set_position(widget, &p->hex);
    } else if (p->row >= 0) {
        (void)xxwidgets_widget_set_value(widget, p->row);
    }
#ifdef CXDEBUGGER_GTK_COLORS
    GtkWidget *view = xxwidgets_widget_native_handle(widget);
    if (ui->has_menu && GTK_IS_SCROLLABLE(view)) {
        gtk_adjustment_set_value(gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(view)), p->x);
        gtk_adjustment_set_value(gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view)), p->y);
    }
#endif
}

static void navigate(debugger_ui *ui, xxwidgets_debugger_control_id pane, uint64_t address, int direction)
{
    cxdebugger_worker_command command = {0};
    command.kind = pane == XXWIDGETS_DEBUGGER_CONTROL_HEX ? CXDEBUGGER_COMMAND_FOLLOW_HEX :
                   pane == XXWIDGETS_DEBUGGER_CONTROL_STACK ? CXDEBUGGER_COMMAND_FOLLOW_STACK : CXDEBUGGER_COMMAND_FOLLOW_DISASM;
    command.address = address;
    if (submit_command(ui, &command)) {
        ui->follow_command = ui->pending_command;
        ui->follow_pane = pane;
        ui->previous_position = capture_position(ui, pane);
        ui->follow_bytes = 0;
        ui->linked_hex_length = 0;
        const cxdebugger_snapshot *snapshot = &ui->update.snapshot;
        int row = ui->previous_position.row;
        if (pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM && !ui->update.hex_pinned && !snapshot->memory_browsed &&
            row >= 0 && (size_t)row < snapshot->instruction_count) {
            const cxdebugger_snapshot_instruction *ins = &snapshot->instructions[row];
            uint64_t offset = cx_instruction_base(snapshot, ins->address) - snapshot->memory_address;
            if (offset < snapshot->memory_size) {
                ui->linked_hex_offset = (size_t)offset;
                ui->linked_hex_length = cx_instruction_size(snapshot, ins);
            }
        }
        if (direction == NAV_INSTRUCTION) {
            const cxdebugger_snapshot *s = &ui->update.snapshot;
            for (size_t i = 0; i < s->instruction_count; ++i) {
                if (cx_instruction_base(s, s->instructions[i].address) != address) continue;
                ui->follow_bytes = cx_instruction_size(s, &s->instructions[i]);
                break;
            }
            direction = NAV_NEW;
        }
        ui->direction = direction;
    }
}

static int breakpoint_policy(debugger_ui *ui, cxdebugger_worker_command *command);

static int execution_settings(debugger_ui *ui, cxdebugger_worker_command *command)
{
    int type = combo_choice(ui->bp_type);
    if (type >= 0 && type < XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT && ui->update.breakpoint_support[type][0].sizes)
        command->breakpoint_type = (xxwidgets_debugger_breakpoint_type)type;
    command->breakpoint_size = 1;
    int encoding = combo_choice(ui->bp_opcode);
    if (command->breakpoint_type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE && encoding >= 0)
        command->software_encoding = (xxwidgets_debugger_software_encoding)encoding;
    return breakpoint_policy(ui, command);
}

static void execution_breakpoint(debugger_ui *ui, uint64_t address, uint64_t revision)
{
    cxdebugger_worker_command command = {.kind = CXDEBUGGER_COMMAND_BREAKPOINT, .address = address, .module_revision = revision};
    if (!execution_settings(ui, &command)) return;
    if (submit_command(ui, &command)) {
        ui->toggle_command = ui->pending_command;
        ui->toggle_address = address;
    }
}

#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
static uint64_t submit_bp_edit(void *user, const cxdebugger_worker_command *command)
{
    debugger_ui *ui = user;
    if (!navigation_ready(ui) || command->module_revision != ui->update.snapshot_revision) return 0;
    return submit_command(ui, command) ? ui->pending_command : 0;
}

static uint64_t log_watch_action(void *user, const cxdebugger_worker_command *draft)
{
    debugger_ui *ui = user;
    if (draft->kind == CXDEBUGGER_COMMAND_WATCH_ADD) return submit_bp_edit(user, draft);
    if (!ui->log || !navigation_ready(ui) || draft->module_revision != ui->update.snapshot_revision) return 0;
    cx_bp_editor_show(&ui->log_editor, ui->log, ui->app, ui->worker, &ui->update, draft, submit_bp_edit, ui);
    return ui->log_editor != NULL;
}

static void module_action(void *user, cxdebugger_command_kind kind, uint64_t address, uint64_t revision)
{
    debugger_ui *ui = user;
    if (!navigation_ready(ui) || revision != ui->update.snapshot_revision) return;
#ifdef __linux__
    if (kind == CXDEBUGGER_COMMAND_SHOW_MAP) {
        cx_map_show(&ui->memory_map, FALSE, ui->app, ui->window, ui->worker, module_action, ui);
        cx_map_update(ui->memory_map, &ui->update);
        cx_map_focus(ui->memory_map, address);
        return;
    }
    if (kind == CXDEBUGGER_COMMAND_SHOW_MODULE) {
        cx_modules_show(&ui->modules, ui->app, ui->window, module_action, ui);
        cx_modules_update(ui->modules, ui->worker, &ui->update);
        cx_modules_focus(ui->modules, address);
        return;
    }
#endif
    if (kind == CXDEBUGGER_COMMAND_BP_EDIT || kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION || kind == CXDEBUGGER_COMMAND_BP_NEW_LOG) {
        if (!ui->log) return;
        cxdebugger_worker_command draft = {.kind = kind};
        if (kind == CXDEBUGGER_COMMAND_BP_EDIT) draft.breakpoint_id = address;
        else {
            draft.address = address;
            if (!execution_settings(ui, &draft)) return;
        }
        cx_bp_editor_show(&ui->log_editor, ui->log, ui->app, ui->worker, &ui->update, &draft, submit_bp_edit, ui);
    } else if (kind == CXDEBUGGER_COMMAND_BREAKPOINT) {
        execution_breakpoint(ui, address, revision);
    } else if (kind == CXDEBUGGER_COMMAND_FOLLOW_HEX || kind == CXDEBUGGER_COMMAND_FOLLOW_DISASM || kind == CXDEBUGGER_COMMAND_FOLLOW_STACK) {
        navigate(ui, kind == CXDEBUGGER_COMMAND_FOLLOW_HEX ? XXWIDGETS_DEBUGGER_CONTROL_HEX :
                     kind == CXDEBUGGER_COMMAND_FOLLOW_STACK ? XXWIDGETS_DEBUGGER_CONTROL_STACK : XXWIDGETS_DEBUGGER_CONTROL_DISASM, address, 0);
        gtk_window_present(GTK_WINDOW(xxwidgets_widget_native_handle(ui->window)));
    } else {
        cxdebugger_worker_command command = {.kind = kind, .address = address, .module_revision = revision};
        if (kind == CXDEBUGGER_COMMAND_BP_ENABLE || kind == CXDEBUGGER_COMMAND_BP_DISABLE || kind == CXDEBUGGER_COMMAND_BP_DELETE)
            command.breakpoint_id = address;
        submit_command(ui, &command);
    }
}
#endif

/* Only commit a move after the worker published the requested range. */
static void remember_navigation(debugger_ui *ui)
{
    navigation_history *history = &ui->history[ui->follow_pane];
    navigation_stack *dest = &history->back;
    if (ui->direction == NAV_NEW) {
        if (ui->previous_position.address == pane_address(&ui->update.snapshot, ui->follow_pane)) {
            navigation_position current = capture_position(ui, ui->follow_pane);
            if (ui->follow_pane != XXWIDGETS_DEBUGGER_CONTROL_HEX) {
                if (current.row == ui->previous_position.row) return;
            } else {
                const xxwidgets_hex_position *a = &ui->previous_position.hex, *b = &current.hex;
                if (a->cursor == b->cursor && a->anchor == b->anchor && a->anchor_bytes == b->anchor_bytes &&
                    a->selection == b->selection && a->length == b->length && a->nibble == b->nibble) return;
            }
        }
        history->forward.count = 0;
    } else {
        navigation_stack *source = ui->direction == NAV_BACK ? &history->back : &history->forward;
        if (!source->count) {
            ui->direction = NAV_NEW;
            return;
        }
        ui->restore_position = source->positions[--source->count];
        if (ui->direction == NAV_BACK) dest = &history->forward;
    }
    if (dest->count == sizeof(dest->positions) / sizeof(dest->positions[0])) {
        --dest->count;
        memmove(dest->positions, dest->positions + 1, dest->count * sizeof(dest->positions[0]));
    }
    dest->positions[dest->count++] = ui->previous_position;
}

static int hex_address(const char *text, uint64_t *address)
{
    if (!text) return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
    if (!*text || strlen(text) > 16 || strspn(text, "0123456789abcdefABCDEF") != strlen(text)) return 0;
    *address = strtoull(text, NULL, 16);
    return 1;
}

/* The input has already been folded to ASCII uppercase. Table names
 * retain their architecture-specific spelling (e.g. ARM64 SPSel). */
static int register_matches(const char *name, const char *input, int prefix)
{
    while (*name && *input) {
        char c = *name++;
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c != *input++) return 0;
    }
    return !*input && (prefix || !*name);
}

/* CIL rows carry a dynamic type suffix. A slot keeps its index when
 * the value changes type, while an explicit typed search stays exact. */
static size_t cil_slot_length(xxwidgets_debugger_arch arch, const char *name)
{
    if ((arch != XXWIDGETS_DEBUGGER_ARCH_CIL32 && arch != XXWIDGETS_DEBUGGER_ARCH_CIL64) ||
        !name || !*name || !strchr("ALS", name[0])) return 0;
    size_t digits = strspn(name + 1, "0123456789");
    return digits && name[digits + 1] == '.' ? digits + 1 : 0;
}

static int select_register_name(xxwidgets_widget *table, const xxwidgets_debugger_cpu_snapshot *cpu, char *input)
{
    xxwidgets_debugger_arch arch = cpu->arch;
    size_t count = xxwidgets_debugger_registers_count(table);
    size_t length = strlen(input), start = 0;
    int prefix = length > 1 && input[length - 1] == '*';
    if (prefix) {
        input[length - 1] = 0;
        int selected;
        if (xxwidgets_widget_get_value(table, &selected) == XXWIDGETS_OK && selected >= 0 && (size_t)selected < count)
            start = (size_t)selected + 1;
    }
    for (size_t step = 0; step < count; ++step) {
        size_t i = (start + step) % count;
        xxwidgets_debugger_register row;
        if (xxwidgets_debugger_registers_get_row(table, i, &row) != XXWIDGETS_OK) return 0;
        const char *alias = xxwidgets_debugger_riscv_alias(arch, row.name);
        char numeric[12];
        unsigned parameter;
        if (xxwidgets_debugger_dalvik_parameter(cpu, row.name, &parameter)) {
            snprintf(numeric, sizeof(numeric), "P%u", parameter);
            alias = numeric;
        } else if (arch == XXWIDGETS_DEBUGGER_ARCH_SPARC32 || arch == XXWIDGETS_DEBUGGER_ARCH_SPARC64) {
            xxwidgets_debugger_gpr gpr;
            if (xxwidgets_debugger_describe_gpr(arch, row.name, &gpr) && gpr.index < 32) {
                snprintf(numeric, sizeof(numeric), "R%u", gpr.index);
                alias = gpr.index == 30 && register_matches("FP", input, prefix) ? "FP" : numeric;
            }
        }
        if ((!prefix && length && cil_slot_length(arch, row.name) == length && !strncmp(row.name, input, length)) ||
            (row.name && register_matches(row.name, input, prefix)) || (alias && register_matches(alias, input, prefix)))
            return xxwidgets_widget_set_value(table, (int)i) == XXWIDGETS_OK;
    }
    return 0;
}

/* A hexadecimal address or register, optionally followed by one signed hex offset. */
static int resolve_address(const cxdebugger_snapshot *s, char *text, uint64_t *address)
{
    char *op = strpbrk(text, "+-");
    uint64_t offset = 0;
    int subtract = op && *op == '-';
    if (op) {
        *op++ = 0;
        if (!hex_address(op, &offset)) return 0;
    }
    /* A0 and D0 are also valid hex. Prefer register names on CPUs which
     * expose them, and allow explicit hexadecimal literals such as 0xD0. */
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&s->target.cpu);
    if (!profile) return 0;
    if (!strcmp(text, "PC") || !strcmp(text, profile->pc)) *address = s->target.pc;
    else if (!strcmp(text, "SP") || !strcmp(text, profile->sp)) *address = s->target.sp;
    else if (profile->frame_alias && !strcmp(text, profile->frame_alias)) {
        if (!xxwidgets_debugger_frame_pointer(&s->target.cpu, address)) return 0;
    } else if (!xxwidgets_debugger_read_gpr(&s->target.cpu, text, NULL, address) && !hex_address(text, address)) {
        xxwidgets_debugger_register_rows regs;
        if (xxwidgets_debugger_format_registers(&s->target.cpu, &regs) != XXWIDGETS_OK) return 0;
        size_t i = 0;
        while (i < regs.count && !register_matches(regs.rows[i].name, text, 0)) ++i;
        if (i == regs.count || !hex_address(regs.rows[i].value, address)) return 0;
    }
    if (subtract ? *address < offset : UINT64_MAX - *address < offset) return 0;
    *address = subtract ? *address - offset : *address + offset;
    return 1;
}

static void focus_table(debugger_ui *ui, xxwidgets_debugger_control_id pane, xxwidgets_widget *table)
{
    int visible = 0;
    xxwidgets_status status = xxwidgets_debugger_get_panel_visible(ui->view, pane, &visible);
    if (status == XXWIDGETS_OK && !visible) {
        status = xxwidgets_widget_set_value(ui->panes[pane], 1);
        if (status == XXWIDGETS_OK) status = xxwidgets_debugger_set_panel_visible(ui->view, pane, 1);
    }
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_focus(table);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
}

static void prompt_address(debugger_ui *ui, xxwidgets_debugger_control_id pane)
{
    if (!navigation_ready(ui)) return;
    char text[96] = {0};
    int accepted = 0, reg = pane == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS;
    xxwidgets_form_field field = {reg ? "Register, alias or prefix*" : "Hex, PC+10 or SP-8", text, sizeof(text), 0, 0};
    xxwidgets_status status = xxwidgets_form_dialog(ui->window, reg ? "Find register" : "Go to address", &field, 1, &accepted);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (!accepted) return;
    size_t start = strspn(text, " \t");
    if (start) memmove(text, text + start, strlen(text + start) + 1);
    size_t end = strlen(text);
    while (end && (text[end - 1] == ' ' || text[end - 1] == '\t')) text[--end] = 0;
    for (char *p = text; *p; ++p)
        if (*p >= 'a' && *p <= 'z') *p -= 'a' - 'A';
    if (reg) {
        xxwidgets_widget *table = xxwidgets_debugger_control(ui->view, pane);
        xxwidgets_debugger_gpr gpr;
        uint64_t value;
        const xxwidgets_debugger_cpu_snapshot *cpu = &ui->update.snapshot.target.cpu;
        if ((cpu->arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 || cpu->arch == XXWIDGETS_DEBUGGER_ARCH_RISCV64) &&
            !strcmp(text, "FFLAGS")) {
            if (xxwidgets_registers_select(table, "FCSR") != XXWIDGETS_OK) {
                diagnostic(ui, "Register not found.");
                return;
            }
            char message[64];
            snprintf(message, sizeof(message), "FFLAGS = 0x%02X (FCSR, bits 0..4)", (unsigned)(cpu->regs.riscv.fcsr & 31));
            diagnostic(ui, message);
        } else if (xxwidgets_debugger_read_gpr(cpu, text, &gpr, &value) && strcmp(text, gpr.row_name)) {
            if (xxwidgets_registers_select(table, gpr.row_name) != XXWIDGETS_OK) {
                diagnostic(ui, "Register not found.");
                return;
            }
            char message[128];
            snprintf(message, sizeof(message), "%s = 0x%0*" PRIX64 " (%s, bits %u..%u)", text, (int)(gpr.bits / 4), value,
                     gpr.row_name, gpr.shift, gpr.shift + gpr.bits - 1);
            diagnostic(ui, message);
        } else if (!select_register_name(table, cpu, text)) {
            diagnostic(ui, "Register not found.");
            return;
        }
        focus_table(ui, pane, table);
    } else {
        uint64_t address;
        if (resolve_address(&ui->update.snapshot, text, &address)) navigate(ui, pane, address, 0);
        else diagnostic(ui, "Invalid address. Enter a hex address or register with an optional hex offset.");
    }
}

static int breakpoint_policy(debugger_ui *ui, cxdebugger_worker_command *command)
{
    int repeat = combo_choice(ui->bp_repeat);
    if (repeat < XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS || repeat > XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT) {
        diagnostic(ui, "Choose a breakpoint repeat mode.");
        return 0;
    }
    command->breakpoint_policy.mode = (xxwidgets_debugger_breakpoint_hit_mode)repeat;
    if (repeat == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT) {
        char count_text[32];
        if (xxwidgets_widget_get_text(ui->bp_count, count_text, sizeof(count_text), NULL) != XXWIDGETS_OK ||
            !cx_positive_count(count_text, &command->breakpoint_policy.count)) {
            diagnostic(ui, "Breakpoint count must be a positive decimal number.");
            return 0;
        }
    }
    return 1;
}

#ifdef __linux__
enum { TUI_MAP_LIMIT = 4096 };
typedef struct {
    cx_linux_region region;
    char *path;
    char label[384];
} tui_region;

typedef struct {
    tui_region *rows;
    xxwidgets_command_item *items;
    size_t count;
    int failed;
} tui_regions;

static void tui_region_add(const cx_linux_region *src, void *user)
{
    tui_regions *list = user;
    if (list->failed || list->count == TUI_MAP_LIMIT) return;
    tui_region *row = &list->rows[list->count];
    const char *path = src->path;
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : *path ? path : "[anonymous]";
    size_t length = strlen(path) + 1;
    char *copy = malloc(length);
    if (!copy) {
        list->failed = 1;
        return;
    }
    memcpy(copy, path, length);
    cxdebugger_clean_label(copy);
    row->region = *src;
    row->region.path = row->path = copy;
    snprintf(row->label, sizeof(row->label), "%s  @0x%" PRIX64 "  %s · %s  %s  end 0x%" PRIX64 "  size 0x%" PRIX64 "  offset 0x%" PRIX64,
             src->perms, src->start, cx_region_kind(src), cx_region_sharing(src), name,
             src->end, src->end - src->start, src->offset);
    cxdebugger_clean_label(row->label);
    list->items[list->count] = (xxwidgets_command_item){row->label, copy, NULL, (int)list->count};
    ++list->count;
}

typedef struct {
    const cx_linux_region *selected;
    int found;
} tui_region_check;

static void tui_region_verify(const cx_linux_region *r, void *user)
{
    tui_region_check *check = user;
    const cx_linux_region *s = check->selected;
    if (r->start == s->start && r->end == s->end && r->offset == s->offset &&
        r->device_major == s->device_major && r->device_minor == s->device_minor &&
        r->inode == s->inode && !strcmp(r->perms, s->perms)) check->found = 1;
}

typedef struct {
    xxwidgets_command_item items[64];
    uint64_t addresses[64];
    size_t count;
    int failed;
} tui_properties;

static void tui_property_add(const char *group, const char *key, const char *value, uint64_t address, void *user)
{
    tui_properties *list = user;
    if (list->failed) return;
    if (list->count == sizeof(list->items) / sizeof(*list->items)) {
        list->failed = 1;
        return;
    }
    size_t length = strlen(group) + strlen(key) + strlen(value) + 5;
    char *label = malloc(length);
    if (!label) {
        list->failed = 1;
        return;
    }
    snprintf(label, length, "%s  %s  %s", group, key, value);
    cxdebugger_clean_label(label);
    size_t i = list->count++;
    list->items[i] = (xxwidgets_command_item){label, NULL, NULL, (int)i};
    list->addresses[i] = address;
}

static void tui_process_properties(debugger_ui *ui)
{
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    if (!ui->update.native_pid || !navigation_ready(ui) || !s->valid) return;
    uint64_t revision = ui->update.snapshot_revision;
    cx_process_context ctx = {ui->update.native_pid, s->tid, s->target.pc, s->target.sp,
                              xxwidgets_debugger_arch_word_size(s->target.cpu.arch)};
    tui_properties list = {0};
    if (!cx_read_process(&ctx, tui_property_add, &list) || list.failed) {
        diagnostic(ui, "Cannot read process properties.");
        goto done;
    }
    int selected = -1, accepted = 0;
    xxwidgets_status status = xxwidgets_searchable_list(ui->window, "Process Properties", list.items, list.count, &selected, &accepted);
    if (status == XXWIDGETS_OK && accepted && selected >= 0 && (size_t)selected < list.count) {
        uint64_t address = list.addresses[selected];
        int pane = -1;
        if (address) {
            const xxwidgets_command_item actions[] = {
                {"Follow in Hex", "memory", NULL, XXWIDGETS_DEBUGGER_CONTROL_HEX},
                {"Follow in Disasm", "code", NULL, XXWIDGETS_DEBUGGER_CONTROL_DISASM},
                {"Follow in Stack", "sp", NULL, XXWIDGETS_DEBUGGER_CONTROL_STACK},
                {"Details", "text", NULL, -1}
            };
            status = xxwidgets_searchable_list(ui->window, list.items[selected].label, actions,
                                                sizeof(actions) / sizeof(*actions), &pane, &accepted);
        }
        if (status == XXWIDGETS_OK && accepted) {
            if (pane < 0) status = xxwidgets_text_dialog(ui->window, "Property details", list.items[selected].label);
            else if (navigation_ready(ui) && ctx.pid == ui->update.native_pid && revision == ui->update.snapshot_revision)
                navigate(ui, pane, address, NAV_NEW);
        }
    }
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
done:
    for (size_t i = 0; i < list.count; ++i) free((void *)list.items[i].label);
}

static void tui_memory_map(debugger_ui *ui, int code)
{
    uint64_t pid = ui->update.native_pid;
    if (!pid || !navigation_ready(ui) || !ui->update.snapshot.valid) return;
    tui_regions list = {0};
    list.rows = calloc(TUI_MAP_LIMIT, sizeof(*list.rows));
    list.items = calloc(TUI_MAP_LIMIT, sizeof(*list.items));
    int total = list.rows && list.items ? cx_read_maps(pid, tui_region_add, &list) : 0;
    if (!list.rows || !list.items || list.failed) diagnostic(ui, "Cannot allocate the memory map.");
    else if (!total) diagnostic(ui, "Cannot read process mappings.");
    else {
        int selected = -1, accepted = 0;
        char title[64];
        snprintf(title, sizeof(title), "Memory Map to %s%s", code ? "Disasm" : "Hex", total > TUI_MAP_LIMIT ? " (first 4096)" : "");
        xxwidgets_status status = xxwidgets_searchable_list(ui->window, title, list.items, list.count, &selected, &accepted);
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        else if (accepted && selected >= 0 && (size_t)selected < list.count && navigation_ready(ui)) {
            const cx_linux_region *region = &list.rows[selected].region;
            tui_region_check check = {region, 0};
            if (region->perms[0] != 'r') diagnostic(ui, "Mapping has no read permission.");
            else if (!cx_read_maps(pid, tui_region_verify, &check) || !check.found)
                diagnostic(ui, "Mapping changed. Open the memory map again.");
            else navigate(ui, code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, region->start, NAV_NEW);
        }
    }
    for (size_t i = 0; i < list.count; ++i) free(list.rows[i].path);
    free(list.rows);
    free(list.items);
}
#endif

#ifdef CXDEBUGGER_SYMBOLS
static void tui_context(debugger_ui *ui, int action)
{
    if (!navigation_ready(ui) || !ui->update.snapshot.valid) return;
    const cx_contexts *ctx = &ui->update.contexts;
    uint64_t revision = ui->update.snapshot_revision;
    if (action == ACTION_TUI_EVENT_THREAD || action == ACTION_TUI_NEXT_THREAD || action == ACTION_TUI_PREV_THREAD) {
        uint64_t selected = ui->update.snapshot.tid;
        uint64_t tid;
        if (action == ACTION_TUI_EVENT_THREAD) tid = cx_event_thread_target(ctx, selected);
        else {
            const cx_thread_record *t = cx_adjacent_thread(ctx, selected, action == ACTION_TUI_PREV_THREAD);
            tid = t ? t->tid : 0;
        }
        if (tid) {
            cxdebugger_worker_command cmd = {.kind = CXDEBUGGER_COMMAND_SELECT_THREAD, .address = tid,
                                             .module_revision = ui->update.snapshot_revision};
            submit_command(ui, &cmd);
        }
        return;
    }
    int thread_sp = action == ACTION_TUI_THREAD_SP || action == ACTION_TUI_THREAD_SP_HEX;
    int thread_pc = action == ACTION_TUI_THREAD_PC_DISASM || action == ACTION_TUI_THREAD_PC_HEX;
    int threads = action == ACTION_THREADS || thread_sp || thread_pc;
    int stack = action == ACTION_TUI_FRAME_SP;
    int returns = action == ACTION_TUI_FRAME_RETURN;
    size_t count = threads ? ctx->thread_count : ctx->depth;
    if (returns) {
        if (count < 2) {
            diagnostic(ui, "No caller recovered for this thread.");
            return;
        }
        --count; /* The last frame has no recovered return address. */
    }
    if (!count) {
        diagnostic(ui, threads ? "No threads in the stopped snapshot." : "No frames in the stopped snapshot.");
        return;
    }
    xxwidgets_command_item items[CX_CONTEXT_LIMIT];
    /* Keep the trailing source location searchable even for an event
     * thread with a long stop reason or a pair of caller annotations. */
    enum {
        thread_label = 112 + sizeof(ctx->threads[0].name) + sizeof(ui->update.stop_reason) + CX_PREVIEW_SIZE,
        return_label = 64 + 2 * CX_PREVIEW_SIZE
    };
    char labels[CX_CONTEXT_LIMIT][thread_label > return_label ? thread_label : return_label];
    xxwidgets_search_state search = {0};
    for (size_t i = 0; i < count; ++i) {
        const char *detail = NULL;
        if (threads) {
            const cx_thread_record *t = &ctx->threads[i];
            int selected = t->tid == ui->update.snapshot.tid;
            int event = t->tid == ctx->event_tid;
            if (selected) search.index = i;
            detail = selected ? (event ? "selected event" : "selected") :
                     event ? (ui->update.stop_kind == XXDEBUG_EVENT_THREAD_EXITED ? "exiting event" : "event") :
                     t->readable ? "paused" : "unavailable";
            char addresses[64] = "unavailable";
            if (t->readable)
                snprintf(addresses, sizeof(addresses), "%s 0x%" PRIX64 "  %s 0x%" PRIX64,
                         thread_sp ? "SP" : "PC", thread_sp ? t->sp : t->pc,
                         thread_sp ? "PC" : "SP", thread_sp ? t->pc : t->sp);
            snprintf(labels[i], sizeof(labels[i]), "%c%c TID %" PRIu64 "  %s  %s  %s  %s",
                     selected ? '*' : ' ', event ? '!' : ' ', t->tid, t->name, addresses, event ? ui->update.stop_reason : "", t->location);
        } else if (returns) {
            const cx_frame_record *caller = &ctx->frames[i + 1];
            snprintf(labels[i], sizeof(labels[i]), "#%zu  Return 0x%" PRIX64 "  %s  ->  %s",
                     i, caller->pc, ctx->frames[i].location, caller->location);
        } else {
            const cx_frame_record *f = &ctx->frames[i];
            snprintf(labels[i], sizeof(labels[i]), "#%zu  %s 0x%" PRIX64 "  %s  %s 0x%" PRIX64,
                     i, stack ? "SP" : "PC", stack ? f->sp : f->pc, f->location,
                     stack ? "PC" : "SP", stack ? f->pc : f->sp);
        }
        cxdebugger_clean_label(labels[i]);
        items[i] = (xxwidgets_command_item){labels[i], detail, NULL, (int)i};
    }
    int index = -1, accepted = 0;
    const char *title = action == ACTION_TUI_THREAD_PC_DISASM ? "Thread PC in Disasm" :
                        action == ACTION_TUI_THREAD_PC_HEX ? "Thread PC in Hex" :
                        action == ACTION_TUI_THREAD_SP_HEX ? "Thread SP in Hex" :
                        thread_sp ? "Thread stack pointers" : threads ? "Threads (* selected, ! event)" :
                        returns ? "Frame return addresses" : stack ? "Frame stack pointers" : "Call Stack";
    char heading[256];
    snprintf(heading, sizeof(heading), "%s%s%s", title, *ui->update.stop_reason ? "  —  " : "", ui->update.stop_reason);
    xxwidgets_status status = xxwidgets_searchable_list_ex(ui->window, heading, items, count, &index, &accepted, &search);
    if (status != XXWIDGETS_OK) {
        diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (!accepted || index < 0 || (size_t)index >= count || !navigation_ready(ui) ||
        ui->update.snapshot_revision != revision) return;
    if (threads) {
        const cx_thread_record *t = &ctx->threads[index];
        if (!t->readable) {
            diagnostic(ui, "Cannot read registers for this thread.");
            return;
        }
        if (thread_sp || thread_pc) {
            xxwidgets_debugger_control_id pane = action == ACTION_TUI_THREAD_SP ? XXWIDGETS_DEBUGGER_CONTROL_STACK :
                                                 action == ACTION_TUI_THREAD_PC_DISASM ? XXWIDGETS_DEBUGGER_CONTROL_DISASM :
                                                 XXWIDGETS_DEBUGGER_CONTROL_HEX;
            navigate(ui, pane, thread_sp ? t->sp : t->pc, NAV_NEW);
            return;
        }
        if (t->tid == ui->update.snapshot.tid) return;
        cxdebugger_worker_command cmd = {.kind = CXDEBUGGER_COMMAND_SELECT_THREAD, .address = t->tid,
                                         .module_revision = ui->update.snapshot_revision};
        submit_command(ui, &cmd);
    } else {
        const cx_frame_record *f = &ctx->frames[index + (returns ? 1 : 0)];
        navigate(ui, stack ? XXWIDGETS_DEBUGGER_CONTROL_STACK : XXWIDGETS_DEBUGGER_CONTROL_DISASM, stack ? f->sp : f->pc, NAV_NEW);
    }
}
#endif

static int row_address(xxwidgets_debugger_control_id source, xxwidgets_widget *widget, int index, int stack_slot, uint64_t *address)
{
    if (index < 0) return 0;
    if (source == XXWIDGETS_DEBUGGER_CONTROL_DISASM) {
        xxwidgets_debugger_instruction row;
        if (xxwidgets_debugger_disasm_get_row(widget, index, &row) != XXWIDGETS_OK) return 0;
        *address = row.address;
    } else if (source == XXWIDGETS_DEBUGGER_CONTROL_HEX) {
        size_t offset, length;
        uint64_t base;
        unsigned columns;
        if (xxwidgets_hexview_get_layout(widget, &base, &columns) != XXWIDGETS_OK ||
            xxwidgets_hexview_get_selection(widget, &offset, &length) != XXWIDGETS_OK || !length ||
            offset != (size_t)index || offset > UINT64_MAX - base) return 0;
        *address = base + offset;
    } else if (source == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) {
        xxwidgets_debugger_register row;
        if (xxwidgets_debugger_registers_get_row(widget, index, &row) != XXWIDGETS_OK || !hex_address(row.value, address)) return 0;
    } else if (source == XXWIDGETS_DEBUGGER_CONTROL_STACK) {
        xxwidgets_debugger_stack_entry row;
        if (xxwidgets_debugger_stack_get_row(widget, index, &row) != XXWIDGETS_OK) return 0;
        if (stack_slot) *address = row.address;
        else if (!hex_address(row.value, address)) return 0;
    } else return 0;
    return 1;
}

/* Each palette invocation owns its targets. Negative actions are local
 * indexes and never enter the global command queue. */
enum { TUI_LINK_LIMIT = 24 };
typedef struct {
    xxwidgets_debugger_control_id pane;
    uint64_t address;
    int direction, details;
    char label[112];
} tui_link;

typedef struct {
    xxwidgets_command_item *items;
    tui_link links[TUI_LINK_LIMIT];
    size_t count;
} tui_links;

static void tui_add_link(tui_links *list, const char *action, xxwidgets_debugger_control_id pane, uint64_t address, int direction)
{
    if (list->count == TUI_LINK_LIMIT) return;
    tui_link *link = &list->links[list->count];
    link->pane = pane;
    link->address = address;
    link->direction = direction;
    const char *dest = pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM ? "Disasm" : pane == XXWIDGETS_DEBUGGER_CONTROL_HEX ? "Hex" : "Stack";
    snprintf(link->label, sizeof(link->label), "%s %s  0x%" PRIX64, action, dest, address);
    list->items[list->count] = (xxwidgets_command_item){link->label, NULL, NULL, -(int)list->count - 1};
    ++list->count;
}

static void tui_add_details(tui_links *list, xxwidgets_debugger_control_id pane, const char *title)
{
    if (list->count == TUI_LINK_LIMIT) return;
    tui_link *link = &list->links[list->count];
    link->pane = pane;
    link->details = 1;
    snprintf(link->label, sizeof(link->label), "%s", title);
    list->items[list->count] = (xxwidgets_command_item){link->label, "inspect selected row", NULL, -(int)list->count - 1};
    ++list->count;
}

static int tui_hex_range(xxwidgets_widget *widget, const cxdebugger_snapshot *s, size_t *offset, size_t *length)
{
    unsigned columns, nibble;
    uint64_t base;
    if (xxwidgets_hexview_get_layout(widget, &base, &columns) != XXWIDGETS_OK || base != s->memory_address ||
        xxwidgets_hexview_get_selection(widget, offset, length) != XXWIDGETS_OK ||
        (!*length && xxwidgets_hexview_get_cursor(widget, offset, &nibble) != XXWIDGETS_OK)) return 0;
    return *offset < s->memory_size && *offset <= UINT64_MAX - base && *length <= s->memory_size - *offset;
}

static const char *hex_preview(const cxdebugger_snapshot *s, size_t offset, char preview[CX_PREVIEW_SIZE])
{
    /* The worker may have captured the end of a long path at the base. */
    if (!offset && cxdebugger_path_prefix(s->memory, s->memory_size)) {
        memcpy(preview, s->previews.hex, CX_PREVIEW_SIZE);
        return NULL;
    }
    return cxdebugger_string_preview(preview, s->memory + offset, s->memory_size - offset);
}

static void tui_details(debugger_ui *ui, const tui_link *link)
{
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    xxwidgets_widget *widget = xxwidgets_debugger_control(ui->view, link->pane);
    char text[2048], raw[XXNUM_RAW_SIZE], preview[CX_PREVIEW_SIZE];
    unsigned register_bits = 0;
    const char *value = NULL;
    int index;
    if (link->pane == XXWIDGETS_DEBUGGER_CONTROL_HEX) {
        size_t offset, length;
        if (!tui_hex_range(widget, s, &offset, &length)) return;
        const unsigned char *p = s->memory + offset;
        size_t available = length ? length : s->memory_size - offset;
        size_t width = length && length <= XXNUM_MAX_BYTES ? length :
                       available >= 8 ? 8 : available >= 4 ? 4 : available >= 2 ? 2 : 1;
        if (!xxwidgets_debug_memory_number(p, width, s->target.big_endian, raw)) return;
        value = raw;
        /* Numeric interpretation follows the selection. As in the GTK
         * tooltip, preview the string starting at that address even when
         * Go to address selected only the first byte. */
        const char *encoding = hex_preview(s, offset, preview);
        snprintf(text, sizeof(text), "Address   0x%" PRIX64 "\nSelection %zu byte%s\n%zu-bit %s  %s\n%s",
                 s->memory_address + offset, length, length == 1 ? "" : "s", 8 * width, s->target.big_endian ? "BE" : "LE", raw, preview);
        if (encoding) {
            size_t used = strlen(text);
            snprintf(text + used, sizeof(text) - used, "\n%s", encoding);
        }
        if (width > 1) {
            char reversed[XXNUM_RAW_SIZE], u[XXNUM_TEXT_SIZE], d[XXNUM_TEXT_SIZE];
            if (xxwidgets_debug_memory_number(p, width, !s->target.big_endian, reversed)) {
                size_t used = strlen(text);
                snprintf(text + used, sizeof(text) - used, "\n%s signed   %s\n%s unsigned %s",
                         s->target.big_endian ? "LE" : "BE", xxwidgets_debug_number(reversed, XXNUM_SIGNED, d),
                         s->target.big_endian ? "LE" : "BE", xxwidgets_debug_number(reversed, XXNUM_UNSIGNED, u));
            }
        }
    } else if (xxwidgets_widget_get_value(widget, &index) != XXWIDGETS_OK || index < 0) return;
    else if (link->pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM) {
        xxwidgets_debugger_instruction row;
        if ((size_t)index >= s->instruction_count || xxwidgets_debugger_disasm_get_row(widget, index, &row) != XXWIDGETS_OK) return;
        char heading[128];
        if (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_IA64)
            snprintf(heading, sizeof(heading), "IP 0x%" PRIX64 "    Slot %u\nBundle 0x%" PRIX64 "    16 bytes",
                     row.address, (unsigned)(row.address & 15), cx_instruction_base(s, row.address));
        else {
            size_t bytes = cx_instruction_size(s, &s->instructions[index]);
            snprintf(heading, sizeof(heading), "Address   0x%" PRIX64 "    %zu %s", row.address, bytes, bytes == 1 ? "byte" : "bytes");
        }
        snprintf(text, sizeof(text), "%s\nBytes     %s\n%s\n%s", heading, row.bytes, row.instruction, row.comment ? row.comment : "");
        const cx_operand_reference *ref = &s->previews.operands[index];
        size_t used = strlen(text);
        if (ref->kind) snprintf(text + used, sizeof(text) - used, "\nOperand   0x%" PRIX64, ref->address);
    } else if (link->pane == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) {
        xxwidgets_debugger_register reg;
        if (xxwidgets_debugger_registers_get_row(widget, index, &reg) != XXWIDGETS_OK) return;
        value = reg.value;
        xxwidgets_debugger_register_info info;
        const char *detail = (size_t)index < CX_PREVIEW_REGISTERS ? s->previews.registers[index] : "";
        if (xxwidgets_debugger_describe_register(s->target.cpu.arch, &reg, &info)) {
            register_bits = info.bits;
            if (info.kind == XXWIDGETS_REG_PC && s->previews.pc_symbol[0]) detail = s->previews.pc_symbol;
        }
        char summary[192] = {0};
        (void)xxwidgets_debugger_snapshot_summary(&s->target.cpu, &reg, summary, sizeof(summary));
        snprintf(text, sizeof(text), "%s  %s\n%s\n%s", reg.name, value, summary, detail);
    } else {
        xxwidgets_debugger_stack_entry slot;
        if (xxwidgets_debugger_stack_get_row(widget, index, &slot) != XXWIDGETS_OK) return;
        value = slot.value;
        snprintf(text, sizeof(text), "Address   0x%" PRIX64 "\nValue     %s\n%s",
                 slot.address, value, slot.comment ? slot.comment : "");
        char bytes[24];
        int big = s->target.big_endian;
        if (xxwidgets_debug_memory_bytes(value, xxwidgets_debugger_arch_word_size(s->target.cpu.arch), big, bytes)) {
            size_t used = strlen(text);
            snprintf(text + used, sizeof(text) - used, "\nMemory bytes (%s)  %s", big ? "BE" : "LE", bytes);
        }
    }
    if (value) {
        static const struct { unsigned format; const char *label; } formats[] = {
            {XXNUM_HEX8, "Bytes"}, {XXNUM_SIGNED, "Signed"}, {XXNUM_UNSIGNED, "Unsigned"},
            {XXNUM_FLOAT32, "Float32"}, {XXNUM_FLOAT64, "Float64"}, {XXNUM_BINARY, "Binary"}
        };
        for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); ++i) {
            char buffer[XXNUM_TEXT_SIZE];
            const char *formatted = xxwidgets_debug_number_bits(value, formats[i].format, register_bits, buffer);
            size_t used = strlen(text);
            if (formatted != value) snprintf(text + used, sizeof(text) - used, "\n%-9s %s", formats[i].label, formatted);
        }
    }
    xxwidgets_status status = xxwidgets_text_dialog(ui->window, link->label, text);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
}

static void tui_navigation(debugger_ui *ui, tui_links *list)
{
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    if (!s->valid || ui->rendered_snapshot != ui->update.snapshot_revision) return;
    for (int i = XXWIDGETS_DEBUGGER_CONTROL_DISASM; i <= XXWIDGETS_DEBUGGER_CONTROL_STACK; ++i) {
        const navigation_history *h = &ui->history[i];
        if (h->back.count) tui_add_link(list, "Back in", i, h->back.positions[h->back.count - 1].address, NAV_BACK);
        if (h->forward.count) tui_add_link(list, "Forward in", i, h->forward.positions[h->forward.count - 1].address, NAV_FORWARD);
        xxwidgets_widget *widget = xxwidgets_debugger_control(ui->view, i);
        if (!xxwidgets_widget_is_visible(widget)) continue;
        int index = -1;
        uint64_t address;
        if (i == XXWIDGETS_DEBUGGER_CONTROL_HEX) {
            size_t offset, length;
            if (!tui_hex_range(widget, s, &offset, &length)) continue;
            tui_add_details(list, i, "Hex details");
            tui_add_link(list, "Follow Hex in", XXWIDGETS_DEBUGGER_CONTROL_DISASM, s->memory_address + offset, NAV_NEW);
            continue;
        }
        if (xxwidgets_widget_get_value(widget, &index) != XXWIDGETS_OK || index < 0) continue;
        if (i == XXWIDGETS_DEBUGGER_CONTROL_DISASM) {
            if ((size_t)index >= s->instruction_count || !cursor_instruction(ui, &address) || s->instructions[index].address != address) continue;
            const cx_operand_reference *ref = &s->previews.operands[index];
            if (ref->kind) {
                int code = ref->kind == CX_OPERAND_CODE;
                tui_add_link(list, "Follow operand in", code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, ref->address, NAV_NEW);
                tui_add_link(list, "Follow operand in", code ? XXWIDGETS_DEBUGGER_CONTROL_HEX : XXWIDGETS_DEBUGGER_CONTROL_DISASM, ref->address, NAV_NEW);
            }
            tui_add_link(list, "Follow instruction in", XXWIDGETS_DEBUGGER_CONTROL_HEX, cx_instruction_base(s, address), NAV_INSTRUCTION);
            tui_add_details(list, i, "Disasm details");
        } else {
            tui_add_details(list, i, i == XXWIDGETS_DEBUGGER_CONTROL_STACK ? "Stack details" : "Register details");
            if (i == XXWIDGETS_DEBUGGER_CONTROL_STACK && row_address(i, widget, index, 1, &address))
                tui_add_link(list, "Show stack slot in", XXWIDGETS_DEBUGGER_CONTROL_HEX, address, NAV_NEW);
            if (!row_address(i, widget, index, 0, &address)) continue;
            uint64_t code_address = address;
            char name[64] = "Follow stack value in";
            if (i == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) {
                xxwidgets_debugger_register reg;
                if (xxwidgets_debugger_registers_get_row(widget, index, &reg) != XXWIDGETS_OK) continue;
                snprintf(name, sizeof(name), "Follow register %s in", reg.name);
                code_address = cxdebugger_register_code_address(s->target.cpu.arch, reg.name, address);
            } else if (i == XXWIDGETS_DEBUGGER_CONTROL_STACK) {
                code_address = cxdebugger_stack_code_address(&s->target.cpu, address);
            }
            tui_add_link(list, name, XXWIDGETS_DEBUGGER_CONTROL_HEX, address, NAV_NEW);
            tui_add_link(list, name, XXWIDGETS_DEBUGGER_CONTROL_DISASM, code_address, NAV_NEW);
        }
    }
}

#ifdef CXDEBUGGER_SYMBOLS
#include "log_literal.h"
enum { TUI_MODULE_LIMIT = 4096 };

/* Return to the same filtered snapshot unless navigation changed panes. */
static int tui_log_entry(debugger_ui *ui, const char *line, uint64_t revision)
{
    const char *cursor = line, *start;
    uint64_t value;
    size_t capacity = 0, n = 0;
    while (cx_log_next_literal(line, &cursor, &value)) ++capacity;
    struct literal { uint64_t value; char *text; };
    struct literal *values = capacity ? calloc(capacity, sizeof(*values)) : NULL;
    char *copy = capacity ? strdup(line) : NULL;
    if (capacity && (!values || !copy)) {
        free(values);
        free(copy);
        diagnostic(ui, "Cannot allocate log addresses.");
        return 0;
    }
    cursor = line;
    while ((start = cx_log_next_literal(line, &cursor, &value))) {
        size_t i = 0;
        while (i < n && values[i].value != value) ++i;
        if (i != n) continue;
        copy[cursor - line] = 0;
        values[n++] = (struct literal){value, copy + (start - line)};
    }
    int follow = navigation_ready(ui) && ui->update.snapshot.valid && revision == ui->update.snapshot_revision;
    size_t count = 2 + n * (follow ? 3 : 1);
    xxwidgets_command_item *items = calloc(count, sizeof(*items));
    if (!items) {
        diagnostic(ui, "Cannot allocate log actions.");
        free(values);
        free(copy);
        return 0;
    }
    items[0] = (xxwidgets_command_item){"Message details", "text", NULL, 0};
    items[1] = (xxwidgets_command_item){"Copy message", "text", NULL, 1};
    size_t used = 2;
    for (size_t i = 0; i < n; ++i) {
        const char *address = values[i].text;
        int base = 2 + 3 * (int)i;
        items[used++] = (xxwidgets_command_item){"Copy address", address, address, base};
        if (follow) {
            items[used++] = (xxwidgets_command_item){"Follow in Hex", address, address, base + 1};
            items[used++] = (xxwidgets_command_item){"Follow in Disasm", address, address, base + 2};
        }
    }
    int selected = 0, accepted = 0, reopen = 1;
    xxwidgets_status status = xxwidgets_searchable_list(ui->window, "Log entry", items, used, &selected, &accepted);
    if (status == XXWIDGETS_OK && accepted) {
        if (!selected) status = xxwidgets_text_dialog(ui->window, "Log message", line);
        else if (selected == 1) status = xxwidgets_clipboard_set_text(ui->window, line);
        else if (selected >= 2 && (size_t)(selected - 2) / 3 < n) {
            const char *text = values[(selected - 2) / 3].text;
            int action = (selected - 2) % 3;
            if (!action) status = xxwidgets_clipboard_set_text(ui->window, text);
            else if (follow && navigation_ready(ui) && revision == ui->update.snapshot_revision) {
                navigate(ui, action == 1 ? XXWIDGETS_DEBUGGER_CONTROL_HEX : XXWIDGETS_DEBUGGER_CONTROL_DISASM, values[(selected - 2) / 3].value, NAV_NEW);
                reopen = 0;
            }
        }
    }
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    free(items);
    free(values);
    free(copy);
    return reopen && ui->action != ACTION_QUIT && status == XXWIDGETS_OK;
}

static void tui_log(debugger_ui *ui)
{
    const char *log = ui->update.session_log;
    if (!*log) {
        diagnostic(ui, "No log messages.");
        return;
    }
    uint64_t revision = ui->update.snapshot_revision;
    size_t count = 0;
    for (const char *p = log; *p; ++p) if (*p == '\n') ++count;
    if (log[strlen(log) - 1] != '\n') ++count;
    size_t n = count > 4096 ? 4096 : count;
    char *copy = malloc(strlen(log) + 1);
    xxwidgets_command_item *items = calloc(n, sizeof(*items));
    if (!copy || !items) {
        diagnostic(ui, "Cannot allocate the log.");
        goto done;
    }
    /* The worker keeps complete lines, oldest first. Show recent events first. */
    strcpy(copy, log);
    for (char *line = copy; line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (--count < n) {
            cxdebugger_clean_label(line);
            items[count] = (xxwidgets_command_item){line, NULL, NULL, (int)count};
        }
        line = next && *next ? next : NULL;
    }
    xxwidgets_search_state search = {0};
    for (;;) {
        int selected = -1, accepted = 0;
        xxwidgets_status status = xxwidgets_searchable_list_ex(ui->window, "Session Log", items, n, &selected, &accepted, &search);
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        if (status != XXWIDGETS_OK || !accepted || selected < 0 || (size_t)selected >= n) break;
        if (!tui_log_entry(ui, items[selected].label, revision)) break;
    }
done:
    free(items);
    free(copy);
}

static void tui_breakpoint_action(debugger_ui *ui, const cx_breakpoint_row *row, uint64_t revision)
{
    const xxwidgets_debugger_breakpoint_spec *spec = &row->info.spec;
    enum { DETAILS, CODE, HEX, TOGGLE, DELETE_BP };
    const xxwidgets_command_item actions[] = {
        {"Details", "hits condition message opcode", NULL, DETAILS},
        {"Follow in Disasm", "code", NULL, CODE},
        {"Follow in Hex", "memory", NULL, HEX},
        {row->info.enabled ? "Disable" : "Enable", "toggle", NULL, TOGGLE},
        {"Delete...", "remove", NULL, DELETE_BP}
    };
    char title[80];
    snprintf(title, sizeof(title), "Breakpoint #%" PRIu64 " at 0x%" PRIX64, row->info.id, spec->address);
    int choice = -1, accepted = 0;
    xxwidgets_status status = xxwidgets_searchable_list(ui->window, title, actions, sizeof(actions) / sizeof(*actions), &choice, &accepted);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    if (status != XXWIDGETS_OK || !accepted || !navigation_ready(ui) || revision != ui->update.snapshot_revision) return;
    if (choice == DETAILS) {
        char text[1024], policy[64];
        if (row->policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT)
            snprintf(policy, sizeof(policy), "Count %" PRIu64, row->policy.count);
        else snprintf(policy, sizeof(policy), "%s", row->policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ONESHOT ? "One-shot" : "Always");
        const char *encoding = spec->type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE ? cx_encoding_name(row->encoding) : "-";
        snprintf(text, sizeof(text), "%s%s\n%s  %s  Size %u\nOpcode: %s\nRepeat: %s    Hits: %" PRIu64
                 "\nSymbol: %s\nCondition: %s\nLog: %s",
                 row->info.enabled ? "Enabled" : "Disabled", row->patch_lost ? " (Patch lost)" : "",
                 type_names[spec->type], access_names[spec->access], spec->size, encoding, policy, row->hits,
                 row->symbol[0] ? row->symbol : "-", row->condition[0] ? row->condition : "-", row->log_template[0] ? row->log_template : "-");
        status = xxwidgets_text_dialog(ui->window, title, text);
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (choice == CODE || choice == HEX) {
        navigate(ui, choice == CODE ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, spec->address, NAV_NEW);
        return;
    }
    if (choice != TOGGLE && choice != DELETE_BP) return;
    if (choice == DELETE_BP || (row->patch_lost && !row->info.enabled)) {
        const char *question = choice == DELETE_BP ? "Delete this breakpoint?" : "Patch lost. Check the current mapping before re-enabling.";
        accepted = 0;
        status = xxwidgets_question_dialog(ui->window, title, question, choice == DELETE_BP ? "Delete" : "Enable", "Cancel", &accepted);
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        if (status != XXWIDGETS_OK || !accepted) return;
    }
    cxdebugger_worker_command cmd = {.breakpoint_id = row->info.id, .module_revision = revision};
    cmd.kind = choice == DELETE_BP ? CXDEBUGGER_COMMAND_BP_DELETE :
               row->info.enabled ? CXDEBUGGER_COMMAND_BP_DISABLE : CXDEBUGGER_COMMAND_BP_ENABLE;
    submit_command(ui, &cmd);
}

static void tui_breakpoints(debugger_ui *ui)
{
    if (!navigation_ready(ui) || !ui->update.snapshot.valid) return;
    uint64_t revision = ui->update.snapshot_revision;
    size_t count = 0;
    cx_breakpoint_row *rows = cxdebugger_worker_breakpoints(ui->worker, &count);
    if (!count) {
        diagnostic(ui, ui->update.breakpoint_count ? "Cannot read the breakpoint list." : "No breakpoints. Use F9 to add one.");
        return;
    }
    size_t n = count > CXDEBUGGER_SNAPSHOT_BREAKPOINTS ? CXDEBUGGER_SNAPSHOT_BREAKPOINTS : count;
    xxwidgets_command_item *items = calloc(n, sizeof(*items));
    char (*labels)[320] = calloc(n, sizeof(*labels));
    if (!items || !labels) {
        diagnostic(ui, "Cannot allocate the breakpoint list.");
        goto done;
    }
    for (size_t i = 0; i < n; ++i) {
        cx_breakpoint_row *row = &rows[i];
        const xxwidgets_debugger_breakpoint_spec *spec = &row->info.spec;
        cxdebugger_clean_label(row->symbol);
        cxdebugger_clean_label(row->condition);
        cxdebugger_clean_label(row->log_template);
        snprintf(labels[i], sizeof(labels[i]), "#%" PRIu64 "  0x%" PRIX64 "  %s  %s %s  Hits %" PRIu64 "  %s%s%s",
                 row->info.id, spec->address, row->patch_lost ? "Patch lost" : row->info.enabled ? "Enabled" : "Disabled",
                 type_names[spec->type], access_names[spec->access], row->hits,
                 row->condition[0] ? "Conditional  " : "", row->log_template[0] ? "Log  " : "", row->symbol);
        items[i] = (xxwidgets_command_item){labels[i], row->condition, NULL, (int)i};
    }
    int selected = -1, accepted = 0;
    xxwidgets_status status = xxwidgets_searchable_list(ui->window, n == count ? "Breakpoints" : "Breakpoints (first 4096)",
                                                        items, n, &selected, &accepted);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    else if (accepted && selected >= 0 && (size_t)selected < n) tui_breakpoint_action(ui, &rows[selected], revision);
done:
    free(items);
    free(labels);
    free(rows);
}

/* Use the same ASCII folding as the terminal word matcher. */
static int tui_module_prefix(const char *text, const char *name, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        unsigned char a = name[i], b = text[i];
        if (!b) return 0;
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (b >= 'A' && b <= 'Z') b += 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

/* Return 0 for ordinary words, -1 for an invalid/out-of-image query,
 * and 1 for an exact destination in the current mapping. */
static int tui_module_address(const cx_module_row *m, const char *filter, uint64_t *address)
{
    const char *plus = strrchr(filter, '+');
    int relative = plus && plus > filter && plus[1] == '0' && (plus[2] == 'x' || plus[2] == 'X');
    if (!relative && *filter != '@') return 0;
    const char *digits = relative ? plus + 3 : filter + 1;
    if (!relative && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) digits += 2;
    size_t n = strspn(digits, "0123456789ABCDEFabcdef");
    if (!relative && digits[n]) return 0; /* @-prefixed file or decorated name */
    if (!n || n > 16 || digits[n]) return -1;
    uint64_t value = strtoull(digits, NULL, 16);
    if (relative) {
        size_t length = (size_t)(plus - filter);
        const char *file = strrchr(m->path, '/');
        const char *name = file && !memchr(filter, '/', length) ? file + 1 : m->path;
        if (length != strlen(name) || value > UINT64_MAX - m->base) return -1;
        if (!tui_module_prefix(filter, name, length)) return -1;
        value += m->base;
    }
    if (value < m->base || value - m->base >= m->size) return -1;
    *address = value;
    return 1;
}

static int tui_module_matches(const xxwidgets_command_item *item, const char *filter, void *user)
{
    const cx_module_row *rows = user;
    uint64_t address;
    int match = tui_module_address(&rows[item->action], filter, &address);
    return match ? match > 0 : xxwidgets_command_matches(item, filter);
}

static void tui_modules(debugger_ui *ui, int action)
{
    if (!navigation_ready(ui) || !ui->update.snapshot.valid) return;
    size_t count = 0;
    cx_module_row *rows = cxdebugger_worker_modules(ui->worker, &count);
    if (!count) {
        diagnostic(ui, "No modules available.");
        return;
    }
    int symbols = action == ACTION_TUI_SYMBOL_HEX || action == ACTION_TUI_SYMBOL_CODE;
    int code = action == ACTION_TUI_MODULE_CODE || action == ACTION_TUI_SYMBOL_CODE;
    int load = action == ACTION_TUI_LOAD_SYMBOLS, unload = action == ACTION_TUI_UNLOAD_SYMBOLS;
    /* Filter before applying the list limit. Compact only the private copy
     * so selection indexes always refer to the displayed module. */
    size_t eligible = 0;
    for (size_t i = 0; i < count; ++i) {
        if ((load && !rows[i].can_load) || (unload && !rows[i].loaded)) continue;
        if (eligible < TUI_MODULE_LIMIT && eligible != i) rows[eligible] = rows[i];
        ++eligible;
    }
    if (!eligible) {
        diagnostic(ui, unload ? "No loaded module symbols." : "No modules available for symbol loading.");
        free(rows);
        return;
    }
    size_t n = eligible > TUI_MODULE_LIMIT ? TUI_MODULE_LIMIT : eligible;
    xxwidgets_command_item *items = calloc(n, sizeof(*items));
    char (*labels)[416] = calloc(n, sizeof(*labels));
    if (!items || !labels) {
        diagnostic(ui, "Cannot allocate the module list.");
        goto done;
    }
    for (size_t i = 0; i < n; ++i) {
        cx_module_row *m = &rows[i];
        cxdebugger_clean_label(m->path);
        const char *name = strrchr(m->path, '/');
        snprintf(labels[i], sizeof(labels[i]), "%.256s  0x%" PRIX64 "  %s  size 0x%" PRIX64,
                 name ? name + 1 : m->path, m->base, m->status, m->size);
        cxdebugger_clean_label(labels[i]);
        items[i] = (xxwidgets_command_item){labels[i], m->path, NULL, (int)i};
    }
    char title[80];
    const char *limit = n < eligible ? " (first 4096)" : "";
    if (load || unload) snprintf(title, sizeof(title), "%s symbols for module%s", load ? "Load" : "Unload", limit);
    else snprintf(title, sizeof(title), "%s to %s%s", symbols ? "Select module for symbols" : "Modules",
                  code ? "Disasm" : "Hex", limit);
    int selected = -1, accepted = 0;
    xxwidgets_search_state search = {0};
    xxwidgets_status status = xxwidgets_searchable_list_filtered(ui->window, title, items, n, &selected, &accepted, &search,
                                                                 tui_module_matches, rows);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    else if (accepted && selected >= 0 && (size_t)selected < n && navigation_ready(ui)) {
        const cx_module_row *m = &rows[selected];
        uint64_t address = 0;
        if (load || unload) {
            cxdebugger_worker_command cmd = {.kind = load ? CXDEBUGGER_COMMAND_LOAD_SYMBOLS : CXDEBUGGER_COMMAND_UNLOAD_SYMBOLS,
                                             .address = m->base, .module_revision = ui->update.snapshot_revision};
            if (submit_command(ui, &cmd)) {
                ui->symbol_change = ui->pending_command;
                ui->symbol_loading = load;
            }
        } else if (symbols) {
            cxdebugger_worker_command cmd = {.kind = CXDEBUGGER_COMMAND_LIST_SYMBOLS, .address = m->base,
                                             .module_revision = ui->update.snapshot_revision};
            if (submit_command(ui, &cmd)) {
                ui->symbol_request = ui->pending_command;
                ui->symbol_base = m->base;
                ui->symbol_code = code;
            }
        } else if (tui_module_address(m, search.filter, &address) > 0)
            navigate(ui, code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, address, NAV_NEW);
        else if (code && !m->code) diagnostic(ui, "No executable mapping for this module.");
        else navigate(ui, code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, code ? m->code : m->base, NAV_NEW);
    }
done:
    free(items);
    free(labels);
    free(rows);
}

typedef struct {
    cx_module_row image;
    const cx_symbol_list *list;
} tui_symbol_filter;

static int tui_symbol_matches(const xxwidgets_command_item *item, const char *filter, void *user)
{
    const tui_symbol_filter *context = user;
    const cx_symbol_entry *e = &context->list->entries[item->action];
    uint64_t address = 0;
    int match = tui_module_address(&context->image, filter, &address);
    if (match) return match > 0 && e->addressable && address >= e->address && address - e->address < (e->size ? e->size : 1);
    xxwidgets_command_item plain = {e->name, item->detail, e->raw_name, 0};
    if (!strchr(filter, '!')) return xxwidgets_command_matches(&plain, filter);
    const char *text = filter;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        size_t digits = strspn(text + 2, "0123456789abcdefABCDEF");
        if (digits && digits <= 16 && text[digits + 2] == ':') {
            if (!e->addressable || strtoull(text + 2, NULL, 16) != e->address) return 0;
            text += digits + 3;
            text += strspn(text, " \t");
        }
    }
    const char *path = context->image.path;
    const char *file = strrchr(path, '/');
    for (const char *name = path; name; name = name == path && file ? file + 1 : NULL) {
        size_t n = strlen(name);
        if (n && tui_module_prefix(text, name, n) && text[n] == '!') {
            return xxwidgets_command_matches(&plain, text + n + 1);
        }
    }
    return xxwidgets_command_matches(&plain, filter);
}

/* The worker owns the symbol provider. Consume its copied list only after
 * the corresponding command completes, and verify the image generation. */
static void tui_symbols(debugger_ui *ui)
{
    if (!ui->symbol_request || ui->update.completed_command < ui->symbol_request) return;
    uint64_t request = ui->symbol_request;
    ui->symbol_request = 0;
    cx_symbol_list *list = cxdebugger_worker_take_symbols(ui->worker);
    if (!list) return;
    xxwidgets_command_item *items = NULL;
    struct symbol_row {
        char label[480];
        char metadata[192];
    } *labels = NULL;
    size_t capacity = 0;
    tui_symbol_filter context = {.list = list};
    char module[sizeof(((cx_module_row *)0)->path)] = "";
    if (request != ui->update.completed_command || !navigation_ready(ui) || !ui->update.snapshot.valid) goto done;
    size_t modules = 0;
    cx_module_row *rows = cxdebugger_worker_modules(ui->worker, &modules);
    int current = 0;
    for (size_t i = 0; i < modules; ++i)
        if (rows[i].base == ui->symbol_base && list->base == rows[i].base && list->generation == rows[i].generation) {
            context.image = rows[i];
            cxdebugger_clean_label(context.image.path);
            const char *file = strrchr(rows[i].path, '/');
            snprintf(module, sizeof(module), "%s", file ? file + 1 : rows[i].path);
            cxdebugger_clean_label(module);
            current = 1;
            break;
        }
    free(rows);
    if (!current || !list->count) {
        diagnostic(ui, current ? "No symbols for this module." : "Module changed. Select it again.");
        goto done;
    }
    capacity = list->count > TUI_MODULE_LIMIT ? TUI_MODULE_LIMIT : list->count;
    items = calloc(capacity, sizeof(*items));
    labels = calloc(capacity, sizeof(*labels));
    if (!items || !labels) {
        diagnostic(ui, "Cannot allocate the symbol list.");
        goto done;
    }
    for (size_t i = 0; i < list->count; ++i) {
        cxdebugger_clean_label(list->entries[i].name);
        if (list->entries[i].raw_name) cxdebugger_clean_label(list->entries[i].raw_name);
    }
    char filter[1024] = "";
    size_t count = 0;
    for (;;) {
        int accepted = 0;
        if (list->count > TUI_MODULE_LIMIT) {
            xxwidgets_form_field field = {"Name or type", filter, sizeof(filter), 0, 0};
            const char *title = !count ? "Filter symbols" : "More than 4096 matches. Refine filter";
            xxwidgets_status status = xxwidgets_form_dialog(ui->window, title, &field, 1, &accepted);
            if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
            if (status != XXWIDGETS_OK || !accepted) goto done;
        }
        count = 0;
        for (size_t i = 0; i < list->count; ++i) {
            cx_symbol_entry *e = &list->entries[i];
            char addr[32] = "no address", key[96] = "";
            if (e->addressable) {
                snprintf(addr, sizeof(addr), "0x%" PRIX64, e->address);
                snprintf(key, sizeof(key), "0x%016" PRIX64 ": %s ", e->address, addr);
            }
            /* Keep image names out of ordinary token matching. Only a
             * complete qualifier may select a module. Filter the original
             * symbol before copying anything into the bounded view. */
            char metadata[192];
            snprintf(metadata, sizeof(metadata), "%s%s size 0x%" PRIX64, key, e->type, e->size);
            xxwidgets_command_item item = {e->name, metadata, e->raw_name, (int)i};
            if (!tui_symbol_matches(&item, filter, &context)) continue;
            if (count == capacity) {
                ++count;
                break;
            }
            snprintf(labels[count].metadata, sizeof(labels[count].metadata), "%s", metadata);
            snprintf(labels[count].label, sizeof(labels[count].label), "%s  %s  %.374s  size 0x%" PRIX64, addr, e->type, e->name, e->size);
            cxdebugger_clean_label(labels[count].label);
            items[count] = (xxwidgets_command_item){labels[count].label, labels[count].metadata, e->raw_name, (int)i};
            ++count;
        }
        if (count <= capacity) break;
    }
    if (!count) {
        diagnostic(ui, "No matching symbols.");
        goto done;
    }
    char title[128], short_module[80];
    cxdebugger_symbol_label(short_module, sizeof(short_module), module);
    snprintf(title, sizeof(title), "Symbols to %s%s  %s", ui->symbol_code ? "Disasm" : "Hex", list->incomplete ? " (partial)" : "", short_module);
    int index = -1, accepted = 0;
    xxwidgets_status status = xxwidgets_searchable_list_filtered(ui->window, title, items, count, &index, &accepted, NULL,
                                                                 tui_symbol_matches, &context);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    else if (accepted && index >= 0 && (size_t)index < list->count && navigation_ready(ui)) {
        const cx_symbol_entry *e = &list->entries[index];
        if (!e->addressable) diagnostic(ui, "This symbol has no fixed address.");
        else navigate(ui, ui->symbol_code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, e->address, NAV_NEW);
    }
done:
    free(items);
    free(labels);
    cx_symbol_list_free(list);
}
#endif

static char *tui_hex_row(const cxdebugger_snapshot *s, size_t offset, unsigned columns)
{
    size_t bytes = s->memory_size - offset;
    if (bytes > columns) bytes = columns;
    char *label = malloc(32 + bytes * 4);
    if (!label) return NULL;
    static const char digits[] = "0123456789ABCDEF";
    snprintf(label, 32, "0x%" PRIX64 "  ", s->memory_address + offset);
    char *out = label + strlen(label);
    for (size_t j = 0; j < bytes; ++j) {
        unsigned char c = s->memory[offset + j];
        *out++ = digits[c >> 4];
        *out++ = digits[c & 15];
        *out++ = ' ';
    }
    *out++ = ' ';
    for (size_t j = 0; j < bytes; ++j) {
        unsigned char c = s->memory[offset + j];
        *out++ = c >= 32 && c <= 126 ? (char)c : '.';
    }
    *out = 0;
    return label;
}

static void tui_value_list(debugger_ui *ui, xxwidgets_debugger_control_id pane, int changes)
{
    if (!navigation_ready(ui) || !ui->update.snapshot.valid || ui->rendered_snapshot != ui->update.snapshot_revision) return;
    uint64_t revision = ui->update.snapshot_revision;
    int stack = pane == XXWIDGETS_DEBUGGER_CONTROL_STACK;
    int code = pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM;
    int hex = pane == XXWIDGETS_DEBUGGER_CONTROL_HEX;
    const char *title = changes ? "Hex changes" : hex ? "Hex list" : code ? "Disasm list" : stack ? "Stack list" : "Register list";
    xxwidgets_widget *table = xxwidgets_debugger_control(ui->view, pane);
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    unsigned columns = 0;
    uint64_t base;
    size_t offset = 0, length = 0;
    if (hex && (!tui_hex_range(table, s, &offset, &length) ||
                xxwidgets_hexview_get_layout(table, &base, &columns) != XXWIDGETS_OK || !columns ||
                xxwidgets_hexview_size(table) != s->memory_size || s->memory_size - 1 > UINT64_MAX - base)) {
        diagnostic(ui, "No Hex data available.");
        return;
    }
    size_t count = hex ? 1 + (s->memory_size - 1) / columns :
                   code ? xxwidgets_debugger_disasm_count(table) :
                   stack ? xxwidgets_debugger_stack_count(table) : xxwidgets_debugger_registers_count(table);
    size_t offsets[CXDEBUGGER_SNAPSHOT_MEMORY];
    if (changes) {
        count = 0;
        for (size_t i = 0; i < s->previous_size; ++i) {
            if (s->memory[i] != s->previous_memory[i]) offsets[count++] = i;
        }
        if (!count) {
            diagnostic(ui, s->previous_size ? "No bytes changed in Hex." : "No previous Hex data for this address.");
            return;
        }
    }
    if (!count) {
        diagnostic(ui, code ? "No instructions available." : stack ? "No stack entries available." : "No registers available.");
        return;
    }
    xxwidgets_command_item *items = calloc(count, sizeof(*items));
    if (!items) {
        diagnostic(ui, xxwidgets_status_string(XXWIDGETS_OUT_OF_MEMORY));
        return;
    }
    xxwidgets_status status = XXWIDGETS_OK;
    for (size_t i = 0; i < count; ++i) {
        char *label = NULL;
        if (changes) {
            size_t at = offsets[i];
            label = malloc(64);
            if (label) snprintf(label, 64, "0x%" PRIX64 "  %02X → %02X  +0x%zX", base + at,
                                (unsigned)s->previous_memory[at], (unsigned)s->memory[at], at);
        } else if (hex) {
            label = tui_hex_row(s, i * columns, columns);
        } else if (code) {
            xxwidgets_debugger_instruction row;
            status = xxwidgets_debugger_disasm_get_row(table, i, &row);
            if (status != XXWIDGETS_OK) break;
            const char *bytes = row.bytes ? row.bytes : "";
            const char *instruction = row.instruction ? row.instruction : "";
            const char *comment = row.comment ? row.comment : "";
            char slot[24] = {0};
            if (ui->update.snapshot.target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_IA64)
                snprintf(slot, sizeof(slot), "  Slot %u", (unsigned)(row.address & 15));
            size_t size = strlen(instruction) + strlen(bytes) + strlen(comment) + sizeof(slot) + 32;
            label = malloc(size);
            if (label) snprintf(label, size, "0x%" PRIX64 "%s  %s  %s  %s", row.address, slot, instruction, bytes, comment);
        } else if (stack) {
            xxwidgets_debugger_stack_entry row;
            status = xxwidgets_debugger_stack_get_row(table, i, &row);
            if (status != XXWIDGETS_OK) break;
            char sp[64] = {0};
            const char *comment = row.comment ? row.comment : "";
            /* Preserve full symbol names and supply an offset for partial reads. */
            if (xxwidgets_stack_expression(table, i, 0, sp) && !strncmp(comment, sp, strlen(sp))) sp[0] = 0;
            size_t size = strlen(comment) + strlen(row.value) + sizeof(sp) + 32;
            label = malloc(size);
            if (label) snprintf(label, size, "0x%" PRIX64 "  %s  %s%s%s", row.address, row.value, sp, *sp ? "  " : "", comment);
        } else {
            xxwidgets_debugger_register row;
            status = xxwidgets_debugger_registers_get_row(table, i, &row);
            if (status != XXWIDGETS_OK) break;
            char summary[192] = {0};
            (void)xxwidgets_debugger_snapshot_summary(&ui->update.snapshot.target.cpu, &row, summary, sizeof(summary));
            label = malloc(256);
            if (label) snprintf(label, 256, "%-8s %s  %s", row.name, row.value, summary);
        }
        if (!label) {
            status = XXWIDGETS_OUT_OF_MEMORY;
            break;
        }
        for (char *p = label; *p; ++p) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        items[i] = (xxwidgets_command_item){label, NULL, NULL, (int)i};
    }
    int selected = 0, accepted = 0;
    xxwidgets_search_state state = {0};
    if (status == XXWIDGETS_OK) {
        if (changes) {
            for (size_t i = 0; i < count; ++i) {
                if (offsets[i] >= offset) {
                    state.index = i;
                    break;
                }
            }
        } else if (hex) state.index = offset / columns;
        else if (xxwidgets_widget_get_value(table, &selected) == XXWIDGETS_OK && selected >= 0) state.index = (size_t)selected;
        status = xxwidgets_searchable_list_ex(ui->window, title, items, count, &selected, &accepted, &state);
    }
    for (size_t i = 0; i < count; ++i) free((void *)items[i].label);
    free(items);
    if (status == XXWIDGETS_OK && accepted && navigation_ready(ui) && ui->update.snapshot_revision == revision) {
        if (hex) {
            if ((size_t)selected >= count) return;
            offset = changes ? offsets[selected] : (size_t)selected * columns;
            length = changes ? 1 : s->memory_size - offset;
            status = xxwidgets_hexview_set_selection(table, offset, length < columns ? length : columns);
        } else {
            status = xxwidgets_widget_set_value(table, selected);
        }
        if (status == XXWIDGETS_OK && code) status = follow_instruction(ui, selected);
        if (status == XXWIDGETS_OK) focus_table(ui, pane, table);
    }
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
}

#ifdef __linux__
static void tui_signal_handling(debugger_ui *ui)
{
    static const xxwidgets_command_item choices[] = {
        {"Stop", "pause for a decision", NULL, CX_SIGNAL_STOP},
        {"Pass", "deliver to the program", NULL, CX_SIGNAL_PASS},
        {"Ignore", "suppress and continue", NULL, CX_SIGNAL_IGNORE}
    };
    cx_stop_rules draft = ui->tui_rules;
    enum { LIMIT = sizeof(draft.action) };
    int last = SIGRTMAX;
    if (last >= LIMIT) last = LIMIT - 1;
    int selected = 1;
    for (;;) {
        xxwidgets_command_item items[LIMIT + 1];
        char labels[LIMIT][80];
        items[0] = (xxwidgets_command_item){"Apply and close", NULL, NULL, 0};
        for (int i = 1; i <= last; ++i) {
            char name[32];
            cx_signal_name(i, name);
            const char *action = i == SIGKILL ? "Pass (fixed)" : choices[draft.action[i]].label;
            snprintf(labels[i], sizeof(labels[i]), "%2d  %-16s  %s", i, name, action);
            items[i] = (xxwidgets_command_item){labels[i], i >= SIGRTMIN ? "real-time" : NULL, NULL, i};
        }
        items[last + 1] = (xxwidgets_command_item){"Reset signals", "defaults", NULL, last + 1};
        xxwidgets_search_state search = {.index = (size_t)selected};
        int accepted = 0;
        xxwidgets_status status = xxwidgets_searchable_list_ex(ui->window, "Signal handling (Linux)  Enter: edit  Esc: cancel",
                                                               items, (size_t)last + 2, &selected, &accepted, &search);
        if (status != XXWIDGETS_OK) {
            diagnostic(ui, xxwidgets_status_string(status));
            return;
        }
        if (!accepted) return;
        if (!selected) {
            ui->tui_rules = draft;
            cxdebugger_worker_stop_rules(ui->worker, &ui->tui_rules);
            return;
        }
        if (selected == last + 1) {
            memset(draft.action, CX_SIGNAL_STOP, sizeof(draft.action));
            selected = 1;
            continue;
        }
        if (selected < 1 || selected > last) return;
        if (selected == SIGKILL) {
            status = xxwidgets_text_dialog(ui->window, "SIGKILL", "Linux cannot intercept SIGKILL.");
        } else {
            char name[32], title[80];
            cx_signal_name(selected, name);
            snprintf(title, sizeof(title), "%s (%d) during Run", name, selected);
            int choice = draft.action[selected];
            xxwidgets_search_state current = {.index = (size_t)choice};
            status = xxwidgets_searchable_list_ex(ui->window, title, choices, sizeof(choices) / sizeof(*choices),
                                                  &choice, &accepted, &current);
            if (status == XXWIDGETS_OK && accepted) draft.action[selected] = (unsigned char)choice;
        }
        if (status != XXWIDGETS_OK) {
            diagnostic(ui, xxwidgets_status_string(status));
            return;
        }
    }
}

static void tui_event_stops(debugger_ui *ui)
{
    static const struct { unsigned flag; const char *label; } events[] = {
        {CX_STOP_THREAD_CREATE, "Thread created"},
        {CX_STOP_THREAD_EXIT, "Thread exited"},
        {CX_STOP_LOAD, "Module loaded"},
        {CX_STOP_UNLOAD, "Module unloaded"},
        {CX_STOP_FORK, "Child process created (fork)"},
        {CX_STOP_EXEC, "Program image replaced (exec)"}
    };
    enum { COUNT = sizeof(events) / sizeof(*events), APPLY = COUNT, RESET };
    unsigned draft = ui->tui_rules.events;
    int selected = 0;
    for (;;) {
        char labels[COUNT][64];
        xxwidgets_command_item items[COUNT + 2];
        for (int i = 0; i < COUNT; ++i) {
            snprintf(labels[i], sizeof(labels[i]), "[%c] %s", (draft & events[i].flag) ? 'x' : ' ', events[i].label);
            items[i] = (xxwidgets_command_item){labels[i], NULL, NULL, i};
        }
        items[APPLY] = (xxwidgets_command_item){"Apply and close", NULL, NULL, APPLY};
        items[RESET] = (xxwidgets_command_item){"Reset event stops", "clear all", NULL, RESET};
        xxwidgets_search_state search = {.index = (size_t)selected};
        int accepted = 0;
        xxwidgets_status status = xxwidgets_searchable_list_ex(ui->window, "Event stops (Linux)  Enter: toggle  Esc: cancel",
                                                               items, COUNT + 2, &selected, &accepted, &search);
        if (status != XXWIDGETS_OK) {
            diagnostic(ui, xxwidgets_status_string(status));
            return;
        }
        if (!accepted) return;
        if (selected == APPLY) {
            ui->tui_rules.events = draft;
            cxdebugger_worker_stop_rules(ui->worker, &ui->tui_rules);
            return;
        }
        if (selected == RESET) draft = 0;
        else if (selected >= 0 && selected < COUNT) draft ^= events[selected].flag;
        else return;
    }
}
#endif

#ifdef __linux__
static int tui_pending_signal(const debugger_ui *ui)
{
    return ui->update.native_pid && ui->update.stop_signal && ui->update.stop_kind == XXDEBUG_EVENT_EXCEPTION;
}
#endif

static int pass_available(const debugger_ui *ui)
{
#ifdef __linux__
    if (xxwidgets_app_backend(ui->app) == XXWIDGETS_BACKEND_TUI)
        return ui->update.native_pid ? tui_pending_signal(ui) : ui->update.stop_kind == XXDEBUG_EVENT_EXCEPTION;
#else
    (void)ui;
#endif
    return 1;
}

static int tui_commands(debugger_ui *ui)
{
    if (ui->pending_command || ui->ending || ui->update.tracing || ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING) {
        diagnostic(ui, "Pause with F6 before opening commands.");
        return ACTION_NONE;
    }
    const xxwidgets_command_item common[] = {
        {"Keyboard help", "shortcuts", "F1", ACTION_TUI_HELP},
#ifdef CXDEBUGGER_SYMBOLS
        {"Session Log", "journal events messages", NULL, ACTION_LOG},
#endif
        {"Code and Registers", "layout", NULL, ACTION_LAYOUT_CODE},
        {"Memory and Stack", "layout hex", NULL, ACTION_LAYOUT_MEMORY},
        {"Reset layout", "show all panes", NULL, ACTION_LAYOUT_DEFAULT},
        {"Hex: 8 bytes per row", "columns", NULL, ACTION_HEX_8},
        {"Hex: 16 bytes per row", "columns", NULL, ACTION_HEX_16},
        {"Hex: 24 bytes per row", "columns", NULL, ACTION_HEX_24},
        {"Hex: 32 bytes per row", "columns", NULL, ACTION_HEX_32},
        {"Hex: 48 bytes per row", "columns", NULL, ACTION_HEX_48},
        {"Hex: 64 bytes per row", "columns", NULL, ACTION_HEX_64}
    };
    const xxwidgets_command_item idle[] = {
#ifdef __linux__
        {"Signal handling", "linux policy automatic ignore", NULL, ACTION_TUI_SIGNALS},
        {"Event stops", "linux threads modules fork exec", NULL, ACTION_TUI_EVENTS},
#endif
        {"New Debug Project", "launch", NULL, ACTION_PROJECT},
        {"Open file", "browse", "Ctrl+O", ACTION_BROWSE},
        {"Attach to process", "pid", "Ctrl+P", ACTION_ATTACH_DIALOG}
    };
    const xxwidgets_command_item stopped[] = {
        {"Go to Disasm", "address instruction", "F2", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_DISASM},
        {"Hex changes", "changed bytes previous current offsets", NULL, ACTION_TUI_HEX_CHANGES},
        {"Hex list", "filter rows addresses bytes ASCII", NULL, ACTION_TUI_HEX},
        {"Disasm list", "filter instructions operands bytes addresses comments", NULL, ACTION_TUI_DISASM},
        {"Stack list", "filter slots values offsets comments", NULL, ACTION_TUI_STACK},
        {"Register list", "filter values roles aliases", NULL, ACTION_TUI_REGISTERS},
        {"Find register", "name", "F3", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_REGISTERS},
        {"Go to Hex", "address memory", "F7", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_HEX},
        {"Go to Stack", "address sp", "Ctrl+G", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_STACK},
        {ui->update.hex_pinned ? "Unpin Hex" : "Pin Hex", "address memory", "F11", ACTION_PIN_HEX},
        {"Step into", "instruction", "F10", ACTION_STEP},
        {"Step over", "call", "F8", ACTION_STEP_OVER},
#ifdef CXDEBUGGER_SYMBOLS
        {"Step out", "caller return", "F12", ACTION_STEP_OUT},
        {"Breakpoints", "manage points watchpoints", NULL, ACTION_BREAKPOINTS},
        {"Threads", "select tid event", NULL, ACTION_THREADS},
        {"Thread PC in Disasm", "tid instruction pointer follow", NULL, ACTION_TUI_THREAD_PC_DISASM},
        {"Thread PC in Hex", "tid instruction pointer follow", NULL, ACTION_TUI_THREAD_PC_HEX},
        {"Thread SP in Hex", "tid stack pointer follow", NULL, ACTION_TUI_THREAD_SP_HEX},
        {"Thread stack pointers", "tid sp", NULL, ACTION_TUI_THREAD_SP},
        {"Call Stack", "caller disassembly backtrace", NULL, ACTION_CALL_STACK},
        {"Frame stack pointers", "caller sp", NULL, ACTION_TUI_FRAME_SP},
        {"Frame return addresses", "caller disassembly", NULL, ACTION_TUI_FRAME_RETURN},
#endif
        {"Run to cursor", "instruction", "F4", ACTION_RUN_CURSOR},
        {"Run", "continue", "F5", ACTION_RUN},
        {"Toggle breakpoint", "bp", "F9", ACTION_BREAKPOINT},
        {"Trace", "log instructions", "Ctrl+T", ACTION_TRACE}
    };
#ifdef __linux__
    char pass_signal[96], suppress_signal[96];
    static const xxwidgets_command_item native[] = {
#ifdef CXDEBUGGER_SYMBOLS
        {"Modules to Hex", "library image", NULL, ACTION_TUI_MODULE_HEX},
        {"Modules to Disasm", "library code", NULL, ACTION_TUI_MODULE_CODE},
        {"Symbols to Hex", "symbol data", NULL, ACTION_TUI_SYMBOL_HEX},
        {"Symbols to Disasm", "symbol code", NULL, ACTION_TUI_SYMBOL_CODE},
        {"Load symbols", "module ELF DWARF annotations", NULL, ACTION_TUI_LOAD_SYMBOLS},
        {"Unload symbols", "module remove annotations", NULL, ACTION_TUI_UNLOAD_SYMBOLS},
#endif
        {"Signal handling", "linux policy automatic ignore", NULL, ACTION_TUI_SIGNALS},
        {"Event stops", "linux threads modules fork exec", NULL, ACTION_TUI_EVENTS},
        {"Process Properties", "process info auxv", NULL, ACTION_PROCESS_INFO},
        {"Memory Map to Hex", "maps regions", NULL, ACTION_MEMORY_MAP},
        {"Memory Map to Disasm", "maps regions code", NULL, ACTION_TUI_MAP_DISASM}
    };
    enum { native_count = sizeof(native) / sizeof(*native) };
#else
    enum { native_count = 0 };
#endif
#ifdef CXDEBUGGER_SYMBOLS
    char thread_labels[2][64 + sizeof(ui->update.contexts.threads[0].name)];
#endif
    /* Up to three thread switches, two signal actions and Restart. */
    xxwidgets_command_item items[(sizeof(common) + sizeof(idle) + sizeof(stopped)) / sizeof(*common) + native_count + 6 + TUI_LINK_LIMIT];
    tui_links links = {0};
    size_t count = sizeof(common) / sizeof(*common);
    memcpy(items, common, sizeof(common));
    if (target_is_idle(ui)) {
        memcpy(items + count, idle, sizeof(idle));
        count += sizeof(idle) / sizeof(*idle);
    } else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->session) {
        for (size_t i = 0; i < sizeof(stopped) / sizeof(*stopped); ++i) {
#ifdef CXDEBUGGER_SYMBOLS
            if (ui->update.contexts.managed && stopped[i].action == ACTION_TUI_FRAME_RETURN) continue;
#endif
            items[count++] = stopped[i];
        }
#ifdef CXDEBUGGER_SYMBOLS
        if (ui->update.snapshot.valid) {
            for (int prev = 0; prev < 2; ++prev) {
                const cx_thread_record *t = cx_adjacent_thread(&ui->update.contexts, ui->update.snapshot.tid, prev);
                if (!t) continue;
                snprintf(thread_labels[prev], sizeof(thread_labels[prev]), "%s thread  TID %" PRIu64 "  %s",
                         prev ? "Previous" : "Next", t->tid, t->name);
                items[count++] = (xxwidgets_command_item){thread_labels[prev], "switch cycle", NULL,
                                                         prev ? ACTION_TUI_PREV_THREAD : ACTION_TUI_NEXT_THREAD};
            }
        }
        if (ui->update.snapshot.valid && cx_event_thread_target(&ui->update.contexts, ui->update.snapshot.tid))
            items[count++] = (xxwidgets_command_item){"Return to event thread", "switch tid stop", NULL, ACTION_TUI_EVENT_THREAD};
#endif
#ifdef __linux__
        if (!ui->update.native_pid && pass_available(ui))
            items[count++] = (xxwidgets_command_item){"Pass exception (end emulation)", "emulator fault", NULL, ACTION_PASS};
        if (ui->update.native_pid) {
            if (tui_pending_signal(ui)) {
                char name[32];
                cx_signal_name(ui->update.stop_signal, name);
                snprintf(pass_signal, sizeof(pass_signal), "Pass signal %s (%u) to TID %" PRIu64,
                         name, ui->update.stop_signal, ui->update.stop_tid);
                snprintf(suppress_signal, sizeof(suppress_signal), "Suppress signal %s (%u) for TID %" PRIu64,
                         name, ui->update.stop_signal, ui->update.stop_tid);
                items[count++] = (xxwidgets_command_item){pass_signal, "deliver pending", NULL, ACTION_PASS};
                items[count++] = (xxwidgets_command_item){suppress_signal, "ignore pending", "F5", ACTION_RUN};
            }
            memcpy(items + count, native, sizeof(native));
            count += native_count;
        }
#ifdef CXDEBUGGER_SYMBOLS
        else if (ui->update.has_modules) {
            for (size_t i = 0; i < native_count; ++i)
                if (native[i].action >= ACTION_TUI_MODULE_HEX && native[i].action <= ACTION_TUI_UNLOAD_SYMBOLS) items[count++] = native[i];
        }
#endif
#endif
        links.items = items + count;
        tui_navigation(ui, &links);
        count += links.count;
    }
    if (can_restart(ui)) items[count++] = (xxwidgets_command_item){"Restart", "relaunch project", NULL, ACTION_RESTART};
    int selected = ACTION_NONE, accepted = 0;
    xxwidgets_status status = xxwidgets_command_palette(ui->window, "Debugger commands", items, count, &selected, &accepted);
    if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
    if (status != XXWIDGETS_OK || !accepted) return ACTION_NONE;
    if (selected >= 0) return selected;
    if (selected >= -(int)links.count && navigation_ready(ui) && ui->rendered_snapshot == ui->update.snapshot_revision) {
        const tui_link *link = &links.links[-selected - 1];
        if (link->details) tui_details(ui, link);
        else navigate(ui, link->pane, link->address, link->direction);
    }
    return ACTION_NONE;
}

#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
static const char *current_source_path(const cxdebugger_worker_update *u)
{
    const cx_contexts *c = &u->contexts;
    if (!u->snapshot.valid || !c->depth || c->frames[0].pc != u->snapshot.target.pc) return NULL;
    return cx_context_source(c, &c->frames[0].detail);
}
#endif

static void perform_action(debugger_ui *ui)
{
    int action = ui->action;
    cxdebugger_worker_command command = {0};
    ui->action = ACTION_NONE;
    ui->diagnostic[0] = 0;
#ifdef CXDEBUGGER_SYMBOLS
    ui->symbol_change = 0;
#endif
#ifdef CXDEBUGGER_GTK_COLORS
    if (action == ACTION_EMULATE || (action >= ACTION_TOGGLE_DISASM && action <= ACTION_TOGGLE_STACK)) {
        xxwidgets_widget *box = action == ACTION_EMULATE ? ui->emulate : ui->panes[action - ACTION_TOGGLE_DISASM];
        GtkWidget *button = xxwidgets_widget_native_handle(box);
        if (gtk_widget_is_sensitive(button)) gtk_button_clicked(GTK_BUTTON(button));
        return;
    }
#ifdef CXDEBUGGER_SYMBOLS
#ifdef __linux__
    if (action == ACTION_STATE_SNAPSHOT && ui->has_menu) {
        if (navigation_ready(ui) && ui->update.snapshot.valid && ui->rendered_snapshot == ui->update.snapshot_revision)
            cx_state_show(ui->app, ui->window, ui->view, &ui->update, ui->snapshot_session);
        return;
    }
    if (action == ACTION_BOOKMARKS && ui->has_menu) {
        cx_bookmark_view_show(&ui->bookmark_view, ui->app, ui->window, &ui->marks, module_action, ui);
        cx_bookmark_view_update(ui->bookmark_view, &ui->update);
        return;
    }
    if ((action == ACTION_MEMORY_MAP || action == ACTION_PROCESS_INFO) && ui->has_menu) {
        gboolean properties = action == ACTION_PROCESS_INFO;
        GtkWidget **dialog = properties ? &ui->process_info : &ui->memory_map;
        cx_map_show(dialog, properties, ui->app, ui->window, ui->worker, module_action, ui);
        cx_map_update(*dialog, &ui->update);
        return;
    }
#endif
    if ((action == ACTION_THREADS || action == ACTION_CALL_STACK) && ui->has_menu) {
        GtkWidget **dialog = action == ACTION_THREADS ? &ui->threads : &ui->call_stack;
        cx_context_show(dialog, ui->app, ui->window, ui->worker, action == ACTION_THREADS, module_action, ui);
        cx_context_update(*dialog, &ui->update);
        return;
    }
    if (action == ACTION_LOG && ui->has_menu) {
        cx_log_show(&ui->log, ui->app, ui->window, ui->worker, module_action, log_watch_action, ui);
        cx_log_update(ui->log, &ui->update);
        return;
    }
    if (action == ACTION_BREAKPOINTS && ui->has_menu) {
        cx_breakpoints_show(&ui->breakpoints, ui->app, ui->window, module_action, submit_bp_edit, ui);
        cx_breakpoints_update(ui->breakpoints, ui->worker, &ui->update);
        return;
    }
    if (action == ACTION_PC_SOURCE && ui->has_menu) {
        const char *path = current_source_path(&ui->update);
        if (path && navigation_ready(ui))
            cx_source_show(ui->app, GTK_WINDOW(xxwidgets_widget_native_handle(ui->window)), path,
                           ui->update.contexts.frames[0].detail.source_line);
        return;
    }
    if (action == ACTION_PC_SYMBOLS && ui->has_menu) {
        if (navigation_ready(ui))
            cx_current_symbols_show(&ui->modules, ui->app, ui->window, module_action, ui, &ui->update);
        return;
    }
    if (action == ACTION_MODULES && ui->has_menu) {
        cx_modules_show(&ui->modules, ui->app, ui->window, module_action, ui);
        cx_modules_update(ui->modules, ui->worker, &ui->update);
        return;
    }
#endif
#ifdef __linux__
    if (action == ACTION_SCRIPT) {
        char program[4096] = {0};
        if (xxwidgets_widget_get_text(ui->path, program, sizeof(program), NULL) != XXWIDGETS_OK) program[0] = 0;
        cx_script_dialog(ui->app, GTK_WINDOW(xxwidgets_widget_native_handle(ui->window)), program);
        return;
    }
#endif
    if (action == ACTION_SHORTCUTS) {
        xxwidgets_status status = cx_keys_dialog(ui->app, ui->window);
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        ui->menu_state = ui->has_state = 0;
        return;
    }
    if (action == ACTION_OPTIONS) {
        GObject *window = G_OBJECT(xxwidgets_widget_native_handle(ui->window));
        gpointer language = g_object_get_data(window, "cx-language");
#ifdef CXDEBUGGER_SYMBOLS
        ui->launch_defaults.symbol_stopped = ui->update.has_target && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED &&
                                             !ui->update.tracing && !ui->project.emulate;
#endif
        unsigned trace_revision = ui->launch_defaults.trace_revision;
        unsigned revision = ui->launch_defaults.bp_revision;
        int previous_type = ui->launch_defaults.project.breakpoint_type;
        cxdebugger_options_dialog(ui->app, ui->window, ui->view, &ui->launch_defaults);
        if (trace_revision != ui->launch_defaults.trace_revision) ui->trace_settings = ui->launch_defaults.trace;
        if (revision != ui->launch_defaults.bp_revision && ui->update.has_target) {
            if (previous_type != ui->launch_defaults.project.breakpoint_type)
                ui->project.breakpoint_type = ui->launch_defaults.project.breakpoint_type;
            ui->apply_bp_defaults = ui->bp_choices_dirty = 1;
        }
        ui->menu_state = ui->has_state = 0;
        if (language == g_object_get_data(window, "cx-language")) return;
        for (size_t i = 0; i < ui->label_count; ++i)
            set_text(ui->labels[i].widget, xxwidgets_app_gettext(ui->app, ui->labels[i].source));
        breakpoint_choices(ui, !ui->update.has_target);
        repeat_choices(ui, combo_choice(ui->bp_repeat));
        ui->refresh = 1;
        return;
    }
#endif
    if (action == ACTION_TUI_COMMANDS) {
        action = tui_commands(ui);
        if (action == ACTION_NONE) return;
    }
#ifdef CXDEBUGGER_SYMBOLS
    if (!ui->has_menu && action == ACTION_LOG) {
        tui_log(ui);
        return;
    }
    if (!ui->has_menu && action == ACTION_BREAKPOINTS) {
        tui_breakpoints(ui);
        return;
    }
    if (!ui->has_menu && action >= ACTION_TUI_MODULE_HEX && action <= ACTION_TUI_UNLOAD_SYMBOLS) {
        tui_modules(ui, action);
        return;
    }
    if (!ui->has_menu && (action == ACTION_THREADS || action == ACTION_CALL_STACK ||
                          action == ACTION_TUI_FRAME_SP || action == ACTION_TUI_FRAME_RETURN ||
                          action == ACTION_TUI_THREAD_PC_DISASM || action == ACTION_TUI_THREAD_PC_HEX ||
                          action == ACTION_TUI_THREAD_SP_HEX || action == ACTION_TUI_THREAD_SP || action == ACTION_TUI_EVENT_THREAD ||
                          action == ACTION_TUI_NEXT_THREAD || action == ACTION_TUI_PREV_THREAD)) {
        tui_context(ui, action);
        return;
    }
#endif
#ifdef __linux__
    if (!ui->has_menu && action == ACTION_TUI_SIGNALS) {
        tui_signal_handling(ui);
        return;
    }
    if (!ui->has_menu && action == ACTION_TUI_EVENTS) {
        tui_event_stops(ui);
        return;
    }
    if (!ui->has_menu && action == ACTION_PROCESS_INFO) {
        tui_process_properties(ui);
        return;
    }
    if (!ui->has_menu && (action == ACTION_MEMORY_MAP || action == ACTION_TUI_MAP_DISASM)) {
        tui_memory_map(ui, action == ACTION_TUI_MAP_DISASM);
        return;
    }
#endif
    if (!ui->has_menu && (action == ACTION_TUI_REGISTERS || action == ACTION_TUI_STACK ||
                          action == ACTION_TUI_HEX || action == ACTION_TUI_HEX_CHANGES || action == ACTION_TUI_DISASM)) {
        tui_value_list(ui, (action == ACTION_TUI_HEX || action == ACTION_TUI_HEX_CHANGES) ? XXWIDGETS_DEBUGGER_CONTROL_HEX :
                           action == ACTION_TUI_DISASM ? XXWIDGETS_DEBUGGER_CONTROL_DISASM :
                           action == ACTION_TUI_STACK ? XXWIDGETS_DEBUGGER_CONTROL_STACK : XXWIDGETS_DEBUGGER_CONTROL_REGISTERS,
                       action == ACTION_TUI_HEX_CHANGES);
        return;
    }
    if (action == ACTION_TUI_HELP) {
        if (ui->pending_command || ui->update.tracing || ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING) {
            diagnostic(ui, "Pause with F6 before opening help.");
            return;
        }
        xxwidgets_status status = xxwidgets_text_dialog(ui->window, "Debugger shortcuts",
            "Ctrl+K Search commands by name or shortcut\n"
            "       Search details for full pane values at a stop\n"
#ifdef __linux__
            "Ctrl+K Pass signal / Suppress signal at a signal stop\n"
            "Ctrl+K Signal handling for native Linux Run\n"
            "Ctrl+K Event stops for native Linux debugging\n"
#endif
            "Ctrl+K Hex changes shows previous and current bytes\n"
            "Ctrl+K Hex list filters row addresses, bytes and ASCII\n"
            "Ctrl+K Disasm list filters instructions, bytes and comments\n"
            "Ctrl+K Stack list filters addresses, values and comments\n"
            "Ctrl+K Register list filters names, values and descriptions\n"
            "F2  Go to Disasm     F3  Find register\n"
            "F4  Run to cursor    F5  Run       F6  Pause\n"
            "F7  Go to Hex        F8  Step over F9  Breakpoint\n"
            "F10 Step into        F11 Pin or unpin Hex\n"
#ifdef CXDEBUGGER_SYMBOLS
            "F12 Step out (requires a caller frame)\n"
            "Ctrl+K Thread PC in Disasm / Thread PC in Hex / Thread SP in Hex\n"
            "Ctrl+K Load symbols / Unload symbols (ELF, PE)\n"
#endif
            "Ctrl+G Go to Stack   Ctrl+T Trace\n"
            "Ctrl+O Open file     Ctrl+P Attach Ctrl+Q Quit\n"
            "Addresses: hex, PC+10, SP-8 or a register name.\n"
            "Tab / Shift+Tab move focus. Arrows select rows.");
        if (status != XXWIDGETS_OK) diagnostic(ui, xxwidgets_status_string(status));
        return;
    }
    if (action >= ACTION_PROMPT_PANE && action <= ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_STACK) {
        prompt_address(ui, (xxwidgets_debugger_control_id)(action - ACTION_PROMPT_PANE));
        return;
    }
    if (action == ACTION_PIN_HEX) {
        if (!navigation_ready(ui)) return;
        command.kind = CXDEBUGGER_COMMAND_PIN_HEX;
        command.module_revision = ui->update.snapshot_revision;
        (void)submit_command(ui, &command);
        return;
    }
    if (action >= ACTION_HEX_8 && action <= ACTION_HEX_64) {
        static const unsigned widths[] = {8, 16, 24, 32, 48, 64};
        xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
        uint64_t base;
        unsigned columns;
        xxwidgets_status status = xxwidgets_hexview_get_layout(hex, &base, &columns);
        if (status == XXWIDGETS_OK) status = xxwidgets_hexview_set_layout(hex, base, widths[action - ACTION_HEX_8]);
        if (status != XXWIDGETS_OK) session_error(ui, status);
        return;
    }
    if (action == ACTION_LAYOUT_DEFAULT || action == ACTION_LAYOUT_CODE || action == ACTION_LAYOUT_MEMORY) {
        unsigned mask = action == ACTION_LAYOUT_DEFAULT ? 15 : action == ACTION_LAYOUT_CODE ? 3 : 12;
        xxwidgets_status status = set_panes(ui, mask);
        if (status == XXWIDGETS_OK && action == ACTION_LAYOUT_DEFAULT) status = xxwidgets_debugger_set_split(ui->view, 65, 60);
        if (status != XXWIDGETS_OK) session_error(ui, status);
        ui->refresh = 1;
        return;
    }
    if (action == ACTION_RESTART) {
        if (!can_restart(ui)) return;
        if (ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED) restart_launch(ui);
        else {
            const xxwidgets_debugger_project_settings *saved = &ui->restart_project;
            const char *problem = cx_restart_problem(saved->program, saved->working_directory, saved->emulate);
            if (problem) {
                diagnostic(ui, problem);
                if (ui->update.snapshot.valid) {
                    const cxdebugger_snapshot *s = &ui->update.snapshot;
                    size_t used = strlen(ui->diagnostic);
                    /* GTK already adds PC and TID for signal stops. */
                    if (ui->has_menu && ui->update.stop_kind == XXDEBUG_EVENT_EXCEPTION)
                        snprintf(ui->diagnostic + used, sizeof(ui->diagnostic) - used, " | BP: %zu", ui->update.breakpoint_count);
                    else
                        snprintf(ui->diagnostic + used, sizeof(ui->diagnostic) - used, " | TID %" PRIu64 " | BP: %zu | PC 0x%" PRIX64,
                                 s->tid, ui->update.breakpoint_count, s->target.pc);
                }
                return;
            }
            if (saved->emulate) {
                restart_launch(ui);
                return;
            }
            /* Wait for the worker to release the old target before submitting
             * a new launch. A subsequent Quit or End cancels this request. */
            request_end(ui, 0);
            ui->restart_after_end = ui->pending_command;
        }
        return;
    }
    if (action == ACTION_QUIT || action == ACTION_END) {
        request_end(ui, action == ACTION_QUIT);
        return;
    }
    if (action == ACTION_BROWSE || action == ACTION_PROJECT) {
        open_project(ui, action == ACTION_BROWSE, NULL);
        return;
    }
    if (ui->recent && action == ACTION_RECENT_CLEAR) {
        change_recent(ui, NULL);
        return;
    }
    if (ui->recent && action >= ACTION_RECENT_FIRST) {
        size_t index = xxwidgets_recent_files_menu_index(ui->recent, ACTION_RECENT_FIRST, action);
        if (index != SIZE_MAX) open_project(ui, 0, xxwidgets_recent_files_get(ui->recent, index));
        return;
    }
    if (action == ACTION_ATTACH_DIALOG) {
        attach_process(ui);
        return;
    }
    if (action == ACTION_LAUNCH || action == ACTION_ATTACH) {
        start_target(ui, action == ACTION_ATTACH, 0);
        return;
    }
    if (!ui->update.has_target && !ui->pending_command) {
        diagnostic(ui, "Launch or attach a target first.");
        return;
    }
    if (ui->ending) {
        diagnostic(ui, "Waiting for the target to stop before detaching.");
        return;
    }
    if (action == ACTION_TRACE) {
        int accepted = 0;
        xxwidgets_status status;
        xxwidgets_debugger_trace_settings settings = ui->trace_settings;
        if (ui->pending_command || ui->update.tracing || ui->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
            diagnostic(ui, "Pause the target before starting a trace.");
            return;
        }
        status = xxwidgets_debugger_trace_dialog(ui->window, &settings, &accepted);
        if (status != XXWIDGETS_OK) {
            diagnostic(ui, xxwidgets_status_string(status));
            return;
        }
        if (!accepted) return;
        ui->trace_settings = settings;
        command.kind = CXDEBUGGER_COMMAND_TRACE;
        command.trace = settings;
        (void)submit_command(ui, &command);
        return;
    }
    switch (action) {
        case ACTION_RUN: command.kind = CXDEBUGGER_COMMAND_RUN; break;
        case ACTION_PASS: command.kind = CXDEBUGGER_COMMAND_PASS; break;
#ifdef CXDEBUGGER_SYMBOLS
        case ACTION_STEP_OUT:
#endif
        case ACTION_RUN_CURSOR:
        case ACTION_STEP_OVER: {
            if (!navigation_ready(ui)) return;
            command.context_tid = ui->update.snapshot.tid;
            command.module_revision = ui->update.snapshot_revision;
            command.kind = CXDEBUGGER_COMMAND_STEP_OVER;
#ifdef CXDEBUGGER_SYMBOLS
            if (action == ACTION_STEP_OUT) command.kind = CXDEBUGGER_COMMAND_STEP_OUT;
#endif
            if (action == ACTION_RUN_CURSOR) {
                if (!cursor_instruction(ui, &command.address)) {
                    diagnostic(ui, "Select a decoded instruction in Disassembly.");
                    return;
                }
                command.kind = CXDEBUGGER_COMMAND_RUN_CURSOR;
            }
            command.keep_step_views = CX_STEP_KEEP_VIEWS;
            break;
        }
        case ACTION_STEP:
            command.kind = CXDEBUGGER_COMMAND_STEP;
            command.keep_step_views = CX_STEP_KEEP_VIEWS;
            break;
        case ACTION_PAUSE: command.kind = CXDEBUGGER_COMMAND_PAUSE; break;
        case ACTION_BREAKPOINT: {
            char text[64];
            int type = combo_choice(ui->bp_type), access = combo_choice(ui->bp_access), size = combo_choice(ui->bp_size);
            command.kind = CXDEBUGGER_COMMAND_BREAKPOINT;
            if (type < 0 || type >= XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT || access < 0 || access > XXWIDGETS_DEBUGGER_BREAKPOINT_READ_WRITE || size < 1 ||
                !(ui->update.breakpoint_support[type][access].sizes & (uint32_t)size)) {
                diagnostic(ui, "Choose breakpoint settings supported by this target.");
                return;
            }
            if (type == XXWIDGETS_DEBUGGER_BREAKPOINT_HIDDEN && !(ui->update.backend_caps & XXDEBUG_CAP_HIDDEN_BREAKPOINTS)) {
                diagnostic(ui, "Hidden breakpoints are unavailable for this target.");
                return;
            }
            command.breakpoint_type = (xxwidgets_debugger_breakpoint_type)type;
            int encoding = combo_choice(ui->bp_opcode);
            if (encoding < XXWIDGETS_DEBUGGER_SW_DEFAULT || encoding > XXWIDGETS_DEBUGGER_SW_HLT ||
                (type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE && !(ui->update.software_encodings & (1u << encoding)))) {
                diagnostic(ui, "Choose a software opcode supported by this target.");
                return;
            }
            command.software_encoding = (xxwidgets_debugger_software_encoding)encoding;
            command.breakpoint_access = (xxwidgets_debugger_breakpoint_access)access;
            command.breakpoint_size = (uint32_t)size;
            if (!breakpoint_policy(ui, &command)) return;
            if (xxwidgets_widget_get_text(ui->bp_address, text, sizeof(text), NULL) != XXWIDGETS_OK || (text[0] && !parse_number(text, &command.address))) {
                diagnostic(ui, "Breakpoint address: decimal or 0x-prefixed hex; leave empty for PC.");
                return;
            }
            command.address_is_pc = !text[0];
            if (command.address_is_pc && access != XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE) {
                diagnostic(ui, "Enter a memory address for a data breakpoint.");
                return;
            }
            if (ui->update.breakpoint_support[type][access].aligned && command.address % (uint32_t)size) {
                diagnostic(ui, "The breakpoint address must be aligned to its size.");
                return;
            }
            break;
        }
        default: return;
    }
    (void)submit_command(ui, &command);
}

static void tui_quit_after_dialog(void *context)
{
    debugger_ui *ui = context;
    /* Let the modal unwind before the normal worker shutdown. */
    ui->action_count = 0;
    ui->action = ACTION_QUIT;
}

static void queue_action(debugger_ui *ui, int action)
{
    /* Auto-repeat or a double click can enqueue a second modal before the
     * first one opens. Cancel should return to the main window. Only fold
     * adjacent pending requests, never steps or other execution commands. */
    if (ui->action_count && (action == ACTION_TRACE || action == ACTION_BROWSE || action == ACTION_PROJECT ||
                             action == ACTION_ATTACH_DIALOG || action == ACTION_SCRIPT || action == ACTION_OPTIONS || action == ACTION_SHORTCUTS) &&
        ui->actions[(ui->action_head + ui->action_count - 1) % 32] == action)
        return;
    if (ui->action_count == 32) {
        diagnostic(ui, "Too many queued commands; wait for the debugger.");
        return;
    }
    ui->actions[(ui->action_head + ui->action_count++) % 32] = action;
}

static xxwidgets_status update_menu(debugger_ui *ui, int idle, int stopped, int running)
{
    int can_end = (ui->update.has_target || ui->pending_command) && !ui->ending;
    int state = 1 | (idle << 1) | (stopped << 2) | (running << 3) | (can_end << 4);
    int can_pin = stopped && ui->update.snapshot.valid && (ui->update.hex_pinned || ui->update.snapshot.memory_size);
    state |= (ui->update.hex_pinned << 5) | (can_pin << 6);
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
    int can_step_out = stopped && ui->update.snapshot.valid && ui->update.contexts.depth > 1;
    state |= can_step_out << 7;
    int can_symbols = stopped && ui->update.snapshot.valid && ui->update.pc_module_symbols;
    state |= can_symbols << 10;
    int can_source = stopped && current_source_path(&ui->update);
    state |= can_source << 11;
#endif
    int can_cursor = stopped && cursor_instruction(ui, NULL);
    state |= can_cursor << 8;
    state |= can_restart(ui) << 9;
    if (state == ui->menu_state) return XXWIDGETS_OK;
    const xxwidgets_menu_item rest[] = {
        {"File", "New Debug Project...", ACTION_PROJECT, idle},
        {"File", "Attach to Process...", ACTION_ATTACH_DIALOG, idle},
#if defined(CXDEBUGGER_GTK_COLORS) && defined(__linux__)
        {"File", "Run Script...", ACTION_SCRIPT, idle},
#endif
        {"File", NULL, 0, 1},
        {"File", "Exit", ACTION_QUIT, 1},
        {"Debug", "Run (F5)", ACTION_RUN, stopped},
        {"Debug", "Pass", ACTION_PASS, stopped},
        {"Debug", "Step Into (F10)", ACTION_STEP, stopped},
        {"Debug", "Step Over (F8)", ACTION_STEP_OVER, stopped},
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
        {"Debug", "Step Out", ACTION_STEP_OUT, can_step_out},
#endif
        {"Debug", "Run to Cursor (F4)", ACTION_RUN_CURSOR, can_cursor},
        {"Debug", "Pause (F6)", ACTION_PAUSE, running},
        {"Debug", "Breakpoint (F9)", ACTION_BREAKPOINT, stopped},
        {"Debug", "Trace...", ACTION_TRACE, stopped},
        {"Debug", NULL, 0, 1},
        {"Debug", "Restart", ACTION_RESTART, can_restart(ui)},
        {"Debug", "End Session", ACTION_END, can_end},
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
        {"View", "Threads", ACTION_THREADS, 1},
        {"View", "Call Stack", ACTION_CALL_STACK, 1},
#ifdef __linux__
        {"View", "Memory Map", ACTION_MEMORY_MAP, 1},
        {"View", "Process Properties", ACTION_PROCESS_INFO, 1},
        {"View", "Bookmarks", ACTION_BOOKMARKS, 1},
        {"View", "State Snapshot", ACTION_STATE_SNAPSHOT, stopped && ui->update.snapshot.valid},
#endif
        {"View", "Modules", ACTION_MODULES, 1},
        {"View", "Current Module Symbols", ACTION_PC_SYMBOLS, can_symbols},
        {"View", "Current Source Line", ACTION_PC_SOURCE, can_source},
        {"View", "Breakpoints", ACTION_BREAKPOINTS, 1},
        {"View", "Log", ACTION_LOG, 1},
        {"View", NULL, 0, 1},
#endif
        {"View", "Code and Registers", ACTION_LAYOUT_CODE, 1},
        {"View", "Memory and Stack", ACTION_LAYOUT_MEMORY, 1},
        {"View", "Reset Layout", ACTION_LAYOUT_DEFAULT, 1},
        {"View", NULL, 0, 1},
        {"View", ui->update.hex_pinned ? "Unpin Hex address" : "Pin Hex address", ACTION_PIN_HEX, can_pin},
        {"View", "Hex: 8 bytes per row", ACTION_HEX_8, 1},
        {"View", "Hex: 16 bytes per row", ACTION_HEX_16, 1},
        {"View", "Hex: 24 bytes per row", ACTION_HEX_24, 1},
        {"View", "Hex: 32 bytes per row", ACTION_HEX_32, 1},
        {"View", "Hex: 48 bytes per row", ACTION_HEX_48, 1},
        {"View", "Hex: 64 bytes per row", ACTION_HEX_64, 1},
#ifdef CXDEBUGGER_GTK_COLORS
        {"Options", "Preferences...", ACTION_OPTIONS, 1},
        {"Options", "Shortcuts", ACTION_SHORTCUTS, 1},
#endif
    };
    enum { capacity = 1 + XXWIDGETS_RECENT_FILES_DEFAULT_LIMIT + 2 + sizeof(rest) / sizeof(*rest) };
    xxwidgets_menu_item items[capacity] = {{"File", "Open File...", ACTION_BROWSE, idle}};
    const char *submenus[capacity] = {0}, *tooltips[capacity] = {0};
    char labels[XXWIDGETS_RECENT_FILES_LABELS_SIZE];
    size_t n = xxwidgets_recent_files_menu_items(ui->recent, "File", ACTION_RECENT_FIRST, ACTION_RECENT_CLEAR,
                                                items + 1, XXWIDGETS_RECENT_FILES_DEFAULT_LIMIT + 2, labels, sizeof(labels));
    if (!n) return XXWIDGETS_INVALID_ARGUMENT;
    for (size_t i = 1; i <= n; ++i) {
        submenus[i] = "Recent Files";
        if (items[i].action >= ACTION_RECENT_FIRST) {
            items[i].enabled = idle;
            tooltips[i] = xxwidgets_recent_files_get(ui->recent, (size_t)(items[i].action - ACTION_RECENT_FIRST));
        }
    }
    if (xxwidgets_recent_files_count(ui->recent)) items[n].label = "Clear";
    memcpy(items + n + 1, rest, sizeof(rest));
    for (size_t i = 0; i < n + 1 + sizeof(rest) / sizeof(*rest); ++i) {
        if (items[i].action >= ACTION_HEX_8 && items[i].action <= ACTION_HEX_64)
            submenus[i] = "Hex row width";
        items[i].menu = xxwidgets_app_gettext(ui->app, items[i].menu);
        if (items[i].label && items[i].action < ACTION_RECENT_FIRST)
            items[i].label = xxwidgets_app_gettext(ui->app, items[i].label);
        if (submenus[i]) submenus[i] = xxwidgets_app_gettext(ui->app, submenus[i]);
    }
#ifdef CXDEBUGGER_GTK_COLORS
    char captions[capacity][160];
    for (size_t i = 0; i < n + 1 + sizeof(rest) / sizeof(*rest); ++i) {
        if (items[i].label && items[i].action < ACTION_RECENT_FIRST)
            items[i].label = cx_key_caption(ui->window, items[i].action, items[i].label, captions[i], sizeof(captions[i]));
    }
#endif
    xxwidgets_status status = xxwidgets_window_set_menu_with_tooltips(ui->window, items, n + 1 + sizeof(rest) / sizeof(*rest), submenus, tooltips);
    if (status == XXWIDGETS_OK) {
        ui->menu_state = state;
        /* Global shortcuts must respect the same conditions as their
         * menu entries, including commands without a toolbar button. */
        memset(ui->menu_disabled, 0, sizeof(ui->menu_disabled));
        for (size_t i = 0; i < n + 1 + sizeof(rest) / sizeof(*rest); ++i) {
            unsigned action = (unsigned)items[i].action;
            if (action && action < ACTION_RECENT_FIRST) ui->menu_disabled[action] = !items[i].enabled;
        }
    }
    return status;
}

static xxwidgets_status update_controls(debugger_ui *ui)
{
    int emulate = 0;
    xxwidgets_status get_status = xxwidgets_widget_get_value(ui->emulate, &emulate);
    if (get_status != XXWIDGETS_OK) return get_status;
    int idle = target_is_idle(ui);
#ifdef CXDEBUGGER_GTK_COLORS
    /* Keep an active session intact. Seed the next project once idle. */
    if (idle && ui->has_menu && ui->applied_revision != ui->launch_defaults.revision) {
        ui->project = ui->launch_defaults.project;
        emulate = ui->project.emulate;
        xxwidgets_status status = xxwidgets_widget_set_value(ui->emulate, emulate);
        if (status == XXWIDGETS_OK) status = set_text(ui->format, "auto");
        if (status != XXWIDGETS_OK) return status;
        ui->applied_revision = ui->launch_defaults.revision;
    }
#endif
    int stopped = ui->update.has_target && !ui->pending_command && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && !ui->ending && !ui->update.tracing;
    if (ui->has_menu) {
        xxwidgets_debugger_set_target_actions_enabled(ui->view, stopped && ui->update.snapshot.valid);
        uint64_t frame;
        xxwidgets_debugger_set_frame_navigation(ui->view, stopped && ui->update.snapshot.valid &&
                                                xxwidgets_debugger_frame_pointer(&ui->update.snapshot.target.cpu, &frame) && frame);
        if (ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED && ui->rendered_stop && ui->update.snapshot.valid && ui->update.has_target) {
            const char *caption = xxwidgets_app_gettext(ui->app, "Last stop");
            for (int i = XXWIDGETS_DEBUGGER_CONTROL_DISASM; i <= XXWIDGETS_DEBUGGER_CONTROL_STACK; ++i) {
                xxwidgets_status status = xxwidgets_debugger_set_pane_status(ui->view, (xxwidgets_debugger_control_id)i, caption);
                if (status != XXWIDGETS_OK) return status;
            }
        }
    }
    int running = ui->update.has_target && (ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING || ui->pending_command || ui->update.tracing) && !ui->ending;
    struct {
        xxwidgets_widget *widget;
        int enabled;
    } controls[] = {{ui->path, idle},
                    {ui->browse, idle},
                    {ui->launch, idle},
                    {ui->pid, idle && !emulate},
                    {ui->attach, idle && !emulate},
                    {ui->emulate, idle},
                    {ui->format, idle},
                    {ui->run, stopped},
                    {ui->pass, stopped && pass_available(ui)},
                    {ui->step, stopped},
                    {ui->trace, stopped},
                    {ui->pause, running},
                    {ui->end, (ui->update.has_target || ui->pending_command) && !ui->ending},
                    {ui->bp_address, stopped},
                    {ui->bp_type, stopped},
                    {ui->bp_access, stopped && combo_choice(ui->bp_type) >= 0},
                    {ui->bp_size, stopped && combo_choice(ui->bp_access) > XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE},
                    {ui->breakpoint, stopped},
                    {ui->bp_repeat, stopped},
                    {ui->bp_count, stopped && combo_choice(ui->bp_repeat) == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT},
                    {ui->bp_opcode, stopped && combo_choice(ui->bp_type) == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE}};
    size_t i;
    for (i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i) {
        xxwidgets_status status = xxwidgets_widget_set_enabled(controls[i].widget, controls[i].enabled);
        if (status != XXWIDGETS_OK) return status;
    }
    if (ui->has_menu) return update_menu(ui, idle, stopped, running);
    return XXWIDGETS_OK;
}

#ifdef CXDEBUGGER_GTK_COLORS
static const char *register_string(void *context, int index)
{
    const debugger_ui *ui = context;
    if (index < 0 || (size_t)index >= CX_PREVIEW_REGISTERS || !ui->update.snapshot.valid ||
        ui->rendered_snapshot != ui->update.snapshot_revision) return NULL;
    const char *text = ui->update.snapshot.previews.register_strings[index];
    return *text ? text : NULL;
}

static const char *stack_string(void *context, int index)
{
    const debugger_ui *ui = context;
    if (index < 0 || (size_t)index >= CXDEBUGGER_SNAPSHOT_STACK_WORDS || !ui->update.snapshot.valid ||
        ui->rendered_snapshot != ui->update.snapshot_revision) return NULL;
    const char *text = ui->update.snapshot.previews.stack_strings[index];
    return *text ? text : NULL;
}

/* Only inspect the published bytes. Hovering never reads from a live process. */
static void hex_tooltip(xxwidgets_widget *widget, uint64_t address, unsigned column, char *text, size_t capacity, void *context)
{
    debugger_ui *ui = context;
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    (void)column;
    if (!s->valid || ui->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED || ui->pending_command ||
        ui->rendered_snapshot != ui->update.snapshot_revision || address < s->memory_address ||
        address - s->memory_address >= s->memory_size) return;
    size_t offset = (size_t)(address - s->memory_address);
    const unsigned char *p = s->memory + offset;
    size_t left = s->memory_size - offset;
    GString *tip = g_string_new(NULL);
    g_string_append_printf(tip, "0x%" PRIX64 "    ", address);
    if (offset < s->previous_size && s->previous_memory[offset] != *p)
        g_string_append_printf(tip, "%02X → ", s->previous_memory[offset]);
    g_string_append_printf(tip, "%02X    %s", *p, s->target.big_endian ? "BE" : "LE");
    size_t start, length;
    if (xxwidgets_hexview_get_selection(widget, &start, &length) == XXWIDGETS_OK &&
        length > 1 && length <= XXNUM_MAX_BYTES && start <= offset && offset - start < length && length <= s->memory_size - start) {
        g_string_append_printf(tip, "\nSelection at 0x%" PRIX64 " (%zu bits)", s->memory_address + start, length * 8);
        for (int be = 0; be <= 1; ++be) {
            char raw[XXNUM_RAW_SIZE], u[XXNUM_TEXT_SIZE], d[XXNUM_TEXT_SIZE];
            if (xxwidgets_debug_memory_number(s->memory + start, length, be, raw))
                g_string_append_printf(tip, "\n%s    signed %s    unsigned %s", be ? "BE" : "LE",
                                       xxwidgets_debug_number(raw, XXNUM_SIGNED, d), xxwidgets_debug_number(raw, XXNUM_UNSIGNED, u));
        }
    }
    for (size_t width = 1; width <= 8 && width <= left; width *= 2) {
        uint64_t value = 0;
        for (size_t i = 0; i < width; ++i) value = (value << 8) | p[s->target.big_endian ? i : width - 1 - i];
        g_string_append_printf(tip, "\n%zu bit    0x%0*" PRIX64 "    %" PRIu64, width * 8, (int)width * 2, value, value);
        if (value >> (width * 8 - 1)) {
            uint64_t mask = UINT64_MAX >> (64 - width * 8);
            g_string_append_printf(tip, "    -%" PRIu64, (0 - value) & mask);
        }
        char number[48];
        if (width >= 4 && xxwidgets_debug_float(value, width, number, sizeof(number)))
            g_string_append_printf(tip, "\nFloat%zu    %s", width * 8, number);
    }
    g_string_append(tip, "\nBin    ");
    for (int bit = 7; bit >= 0; --bit) g_string_append_c(tip, (*p >> bit) & 1 ? '1' : '0');
    char preview[CX_PREVIEW_SIZE];
    const char *encoding = hex_preview(s, offset, preview);
    if (encoding) g_string_append_printf(tip, "\n%s", encoding);
    if (*preview && g_utf8_validate(preview, -1, NULL)) g_string_append_printf(tip, "\n%s", preview);
    g_strlcpy(text, tip->str, capacity);
    g_string_free(tip, TRUE);
}
#endif

typedef struct preview_rows {
    const cxdebugger_previews *previews;
    size_t pc_row;
} preview_rows;

/* The PC is not necessarily a GPR and its position varies by CPU. Use
 * the incoming snapshot, since the current view can still show another CPU. */
static size_t preview_pc_row(const cxdebugger_snapshot *s)
{
    xxwidgets_debugger_register_rows rows;
    if (!s->previews.pc_symbol[0] || xxwidgets_debugger_format_registers(&s->target.cpu, &rows) != XXWIDGETS_OK) return SIZE_MAX;
    for (size_t i = 0; i < rows.count; ++i) {
        xxwidgets_debugger_register_info info;
        if (xxwidgets_debugger_describe_register(s->target.cpu.arch, &rows.rows[i], &info) && info.kind == XXWIDGETS_REG_PC)
            return i;
    }
    return SIZE_MAX;
}

static const char *preview_comment(const void *context, xxwidgets_debugger_control_id pane, size_t row)
{
    const preview_rows *rows = context;
    const cxdebugger_previews *p = rows->previews;
    const char *comment = NULL;
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM && row < CXDEBUGGER_SNAPSHOT_INSTRUCTIONS) comment = p->code[row];
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) {
        if (row == rows->pc_row) comment = p->pc_symbol;
        else if (row < CX_PREVIEW_REGISTERS) comment = p->registers[row];
    }
    if (pane == XXWIDGETS_DEBUGGER_CONTROL_STACK && row < CXDEBUGGER_SNAPSHOT_STACK_WORDS) comment = p->stack[row];
#ifdef CXDEBUGGER_GTK_COLORS
    if (comment && !g_utf8_validate(comment, -1, NULL)) return NULL;
#endif
    return comment;
}

#ifdef CXDEBUGGER_GTK_COLORS
/* Replacing the GTK models scrolls to the cursor, which can be outside
 * the visible region the user is inspecting at this stop. */
static void pane_scroll(debugger_ui *ui, int restore)
{
    for (int i = 0; i < 4; ++i) {
        xxwidgets_widget *pane = xxwidgets_debugger_control(ui->view, (xxwidgets_debugger_control_id)i);
        GtkWidget *view = xxwidgets_widget_native_handle(pane);
        if (!GTK_IS_TREE_VIEW(view) || !gtk_widget_get_mapped(view)) continue;
        GtkAdjustment *x = gtk_scrollable_get_hadjustment(GTK_SCROLLABLE(view));
        GtkAdjustment *y = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(view));
        if (restore) {
            gtk_adjustment_set_value(x, ui->scroll[i][0]);
            gtk_adjustment_set_value(y, ui->scroll[i][1]);
        } else {
            ui->scroll[i][0] = gtk_adjustment_get_value(x);
            ui->scroll[i][1] = gtk_adjustment_get_value(y);
        }
    }
}
#endif

/* A thread switch leaves the process stopped, but changes the source
 * of the register, stack and instruction rows. */
static int same_rendered_context(const debugger_ui *ui)
{
    return ui->rendered_stop && ui->rendered_stop == ui->update.stop_revision &&
           ui->rendered_tid == ui->update.snapshot.tid;
}

static xxwidgets_status refresh_stop(debugger_ui *ui, const xxwidgets_debugger_refresh_options *options,
                                     xxwidgets_debugger_session_error *error)
{
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    xxwidgets_widget *regs = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_REGISTERS);
    xxwidgets_widget *stack = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_STACK);
    xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
    xxwidgets_widget *code = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM);
    char register_name[XXWIDGETS_DEBUGGER_REGISTER_NAME_CAPACITY] = {0};
    int slot = -1, line = -1;
    const xxwidgets_debugger_view_profile *profile = xxwidgets_debugger_view_for_cpu(&s->target.cpu);
    int reg_order, stack_order;
    int same_registers = xxwidgets_debugger_table_profile(regs, &reg_order) == profile && reg_order == !!s->target.big_endian;
    int same_stack = xxwidgets_debugger_table_profile(stack, &stack_order) == profile && stack_order == !!s->target.big_endian;
    xxwidgets_hex_position position;
    uint64_t previous_base;
    unsigned int columns;
    int same_stop = same_rendered_context(ui);
    int saved_hex = 0;
    xxwidgets_debugger_stack_entry prior = {0};
    xxwidgets_debugger_instruction instruction = {0};
    /* Annotation and breakpoint updates can replace every model without
     * moving the target. Preserve the inspected instruction by address. */
    int have_instruction = same_stop && xxwidgets_widget_get_value(code, &line) == XXWIDGETS_OK && line >= 0 &&
                           xxwidgets_debugger_disasm_get_row(code, (size_t)line, &instruction) == XXWIDGETS_OK;
    if (same_stop || s->stepped) {
        xxwidgets_debugger_register selected;
        int reg;
        if (same_registers && xxwidgets_widget_get_value(regs, &reg) == XXWIDGETS_OK && reg >= 0 &&
            xxwidgets_debugger_registers_get_row(regs, (size_t)reg, &selected) == XXWIDGETS_OK && selected.name)
            snprintf(register_name, sizeof(register_name), "%s", selected.name);
        if (!same_stack || xxwidgets_widget_get_value(stack, &slot) != XXWIDGETS_OK || slot < 0 ||
            xxwidgets_debugger_stack_get_row(stack, (size_t)slot, &prior) != XXWIDGETS_OK) slot = -1;
    }
    if ((same_stop || s->stepped || ui->update.hex_pinned) && xxwidgets_hexview_size(hex) &&
        xxwidgets_hexview_get_layout(hex, &previous_base, &columns) == XXWIDGETS_OK && previous_base == s->memory_address)
        saved_hex = xxwidgets_hexview_get_position(hex, &position) == XXWIDGETS_OK;
    xxwidgets_debugger_change_mode changes = !ui->rendered_stop || ui->rendered_tid != s->tid ? XXWIDGETS_DEBUGGER_RESET_CHANGES :
                                             same_stop ? XXWIDGETS_DEBUGGER_PRESERVE_CHANGES : XXWIDGETS_DEBUGGER_COMPARE_CHANGES;
    xxwidgets_status status = xxwidgets_debugger_refresh_session_ex(ui->view, ui->session, 0, options, changes, error);
    /* A partial memory read can report an error after the healthy panes
     * were committed. Restore their selection and still report the error. */
    if (same_stop || s->stepped) {
        if (register_name[0]) {
            size_t key = cil_slot_length(s->target.cpu.arch, register_name);
            if (key) {
                register_name[key] = 0;
                (void)select_register_name(regs, &s->target.cpu, register_name);
            } else (void)xxwidgets_registers_select(regs, register_name);
        }
        /* Let the current row follow SP. Other selections identify a
         * memory location, even when push/pop changes its row number. */
        if (slot >= 0 && (same_stop || !(prior.flags & XXWIDGETS_DEBUGGER_CURRENT)))
            (void)xxwidgets_stack_select(stack, prior.address);
    }
    if (status != XXWIDGETS_OK) return status;
    if (saved_hex) saved_hex = xxwidgets_hexview_set_position(hex, &position) == XXWIDGETS_OK;
    if (have_instruction) {
        for (size_t i = 0; i < s->instruction_count; ++i) {
            if (s->instructions[i].address != instruction.address) continue;
            (void)xxwidgets_widget_set_value(code, (int)i);
            return status;
        }
    }
    /* Keep both front ends on the current instruction. A manually
     * browsed data selection can overlap the next PC and still be valid. */
    for (size_t i = 0; i < s->instruction_count; ++i) {
        if (s->instructions[i].address != s->target.pc) continue;
        (void)xxwidgets_widget_set_value(code, (int)i);
        if (!saved_hex || (!same_stop && !s->memory_browsed)) (void)follow_instruction(ui, (int)i);
        break;
    }
    return status;
}

static void trace_stop_text(const debugger_ui *ui, char *text, size_t capacity)
{
    const cxdebugger_worker_update *u = &ui->update;
    const cxdebugger_snapshot *s = &u->snapshot;
    size_t width = ui->has_menu || ui->terminal_width <= 4 ? capacity - 1 : (size_t)ui->terminal_width - 4;
    snprintf(text, capacity, "Stopped. %s", u->trace_status);
    char location[72] = "";
    if (s->valid)
        snprintf(location, sizeof(location), " | PC 0x%" PRIX64 " | TID %" PRIu64, s->target.pc, s->tid);

    /* Keep counts intact on narrow terminals. Prefer a shorter sentence
     * to a partially visible address or thread ID. */
    size_t used = strlen(text);
    if (used + strlen(location) > width && u->trace_reason[0]) {
        char counts[48];
        snprintf(counts, sizeof(counts), " (%" PRIu64 "/%" PRIu64 ")", u->trace_count, u->trace_limit);
        const char *reason = u->trace_reason;
        size_t room = width > strlen(counts) ? width - strlen(counts) : 0;
        if (strlen(reason) > room) {
            const char *detail = strstr(reason, ": ");
            if (detail) reason = detail + 2;
        }
        snprintf(text, capacity, "%.*s%s", (int)room, reason, counts);
        used = strlen(text);
    }
    if (!s->valid) return;
    if (used + strlen(location) > width)
        snprintf(location, sizeof(location), " PC 0x%" PRIX64 " TID %" PRIu64, s->target.pc, s->tid);
    if (used + strlen(location) > width)
        snprintf(location, sizeof(location), " PC 0x%" PRIX64, s->target.pc);
    if (used + strlen(location) <= width && used + strlen(location) < capacity)
        strcpy(text + used, location);
}

static xxwidgets_status refresh_worker(debugger_ui *ui, int attempted)
{
    xxwidgets_status status = XXWIDGETS_OK;
    int changed = 0, followed = 0, toggled = 0;
    char state_text[384];
    uint64_t previous_stop = ui->update.stop_revision, previous_tid = ui->update.snapshot.tid;
    status = cxdebugger_worker_poll(ui->worker, &ui->update, &changed);
    if (status != XXWIDGETS_OK) return status;
    if (changed) {
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
#ifdef __linux__
        if (ui->bookmark_view) cx_bookmark_view_update(ui->bookmark_view, &ui->update);
        if (ui->process_info) cx_map_update(ui->process_info, &ui->update);
        if (ui->memory_map) cx_map_update(ui->memory_map, &ui->update);
#endif
        if (ui->threads) cx_context_update(ui->threads, &ui->update);
        if (ui->call_stack) cx_context_update(ui->call_stack, &ui->update);
        if (ui->log_editor) cx_bp_editor_update(ui->log_editor, &ui->update);
        if (ui->log) cx_log_update(ui->log, &ui->update);
        if (ui->breakpoints && (ui->state != ui->update.state || ui->rendered_snapshot != ui->update.snapshot_revision || ui->pending_command))
            cx_breakpoints_update(ui->breakpoints, ui->worker, &ui->update);
        else if (ui->breakpoints) cx_breakpoints_log(ui->breakpoints, ui->update.breakpoint_log);
        if (ui->modules && (ui->state != ui->update.state || ui->rendered_snapshot != ui->update.snapshot_revision))
            cx_modules_update(ui->modules, ui->worker, &ui->update);
        else if (ui->has_menu && !ui->modules && ui->rendered_snapshot != ui->update.snapshot_revision)
            cx_symbol_list_free(cxdebugger_worker_take_symbols(ui->worker));
#endif
        ui->state = ui->update.state;
        ui->ending = ui->update.ending;
        ui->exit_code = ui->update.exit_code;
        if (ui->update.completed_command >= ui->pending_command) ui->pending_command = 0;
        diagnostic(ui, ui->update.diagnostic);
        if (ui->launch_command && ui->update.completed_command >= ui->launch_command) {
            if (ui->update.has_target && !ui->update.attached) remember_launch(ui);
            ui->launch_command = 0;
        }
        if (ui->follow_command && ui->update.completed_command >= ui->follow_command) {
            followed = ui->update.completed_command == ui->follow_command && !ui->update.diagnostic[0] &&
                       ui->update.snapshot.valid && ui->rendered_snapshot != ui->update.snapshot_revision;
            ui->follow_command = 0;
        }
        if (ui->toggle_command && ui->update.completed_command >= ui->toggle_command) {
            toggled = ui->update.completed_command == ui->toggle_command && ui->update.snapshot.valid;
            ui->toggle_command = 0;
        }
        if (toggled) ui->follow_pane = XXWIDGETS_DEBUGGER_CONTROL_DISASM;
        if (!ui->update.has_target || previous_stop != ui->update.stop_revision || previous_tid != ui->update.snapshot.tid) {
            memset(ui->history, 0, sizeof(ui->history));
            for (int pane = XXWIDGETS_DEBUGGER_CONTROL_DISASM; pane <= XXWIDGETS_DEBUGGER_CONTROL_STACK; ++pane)
                xxwidgets_debugger_set_history_available(ui->view, (xxwidgets_debugger_control_id)pane, 0, 0);
        }
        if ((ui->apply_bp_defaults && ui->update.snapshot.valid) || memcmp(ui->shown_support, ui->update.breakpoint_support, sizeof(ui->shown_support)) || ui->shown_encodings != ui->update.software_encodings) {
            status = breakpoint_choices(ui, 0);
            if (status != XXWIDGETS_OK) return status;
        }
        if (ui->update.finished) {
            ui->running = 0;
            return XXWIDGETS_OK;
        }
        if (ui->restart_after_end && ui->update.completed_command >= ui->restart_after_end) {
            ui->restart_after_end = 0;
            if (!ui->update.has_target && !ui->update.diagnostic[0]) restart_launch(ui);
        }
        if (ui->update.snapshot.valid && ui->update.has_target) {
            cxdebugger_snapshot_session(&ui->update.snapshot, &ui->cached_session);
            ui->session = &ui->cached_session;
            if (ui->rendered_snapshot != ui->update.snapshot_revision) ui->refresh = 1;
        } else {
            ui->session = NULL;
            ui->refresh = 0;
            status = xxwidgets_debugger_clear(ui->view);
            if (status != XXWIDGETS_OK) return status;
        }
    }
    if (ui->session && ui->refresh && !ui->pending_command && !ui->update.tracing && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        xxwidgets_debugger_refresh_options options = {0};
        xxwidgets_debugger_session_error error = {0};
        if (followed) {
            status = xxwidgets_widget_set_value(ui->panes[ui->follow_pane], 1);
            if (status == XXWIDGETS_OK) status = xxwidgets_debugger_set_panel_visible(ui->view, ui->follow_pane, 1);
            if (status != XXWIDGETS_OK) return status;
        }
        options.has_memory_address = options.has_disassembly_address = options.has_stack_address = 1;
        options.stack_address = ui->update.snapshot.stack_address;
        options.memory_address = ui->update.snapshot.memory_address;
        options.disassembly_address = ui->update.snapshot.disassembly_address;
        options.row_comment = preview_comment;
        preview_rows comments = {&ui->update.snapshot.previews, preview_pc_row(&ui->update.snapshot)};
        options.comment_context = &comments;
        options.instruction_count = 32;
        options.memory_size = 256;
        options.stack_count = CXDEBUGGER_SNAPSHOT_STACK_WORDS;
        if (followed || toggled) {
            xxwidgets_debugger_change_mode changes = same_rendered_context(ui)
                                                       ? XXWIDGETS_DEBUGGER_PRESERVE_CHANGES : XXWIDGETS_DEBUGGER_COMPARE_CHANGES;
            status = xxwidgets_debugger_refresh_pane_ex(ui->view, ui->follow_pane, ui->session, 0, &options, changes, &error);
            xxwidgets_widget *pane = xxwidgets_debugger_control(ui->view, ui->follow_pane);
            /* Select the requested instruction even when the current PC
             * is also present in the newly decoded range. */
            if (followed && ui->direction == NAV_NEW && status == XXWIDGETS_OK &&
                ui->follow_pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM && ui->update.snapshot.instruction_count)
                status = xxwidgets_widget_set_value(pane, 0);
            if (followed && status == XXWIDGETS_OK && ui->follow_pane == XXWIDGETS_DEBUGGER_CONTROL_HEX &&
                ui->follow_bytes && ui->follow_bytes <= xxwidgets_hexview_size(pane))
                status = xxwidgets_hexview_set_selection(pane, 0, ui->follow_bytes);
            if (toggled && status == XXWIDGETS_OK) {
                for (size_t i = 0; i < ui->update.snapshot.instruction_count; ++i) {
                    if (ui->update.snapshot.instructions[i].address != ui->toggle_address) continue;
                    status = xxwidgets_widget_set_value(pane, (int)i);
                    break;
                }
            }
            /* Compare the actual selection after the pane has accepted the
             * new data. A jump can move the cursor without moving the base. */
            if (followed && status == XXWIDGETS_OK) {
                remember_navigation(ui);
                const navigation_history *h = &ui->history[ui->follow_pane];
                xxwidgets_debugger_set_history_available(ui->view, ui->follow_pane, h->back.count != 0, h->forward.count != 0);
            }
            (void)xxwidgets_widget_focus(pane);
            if (followed && ui->direction != NAV_NEW && status == XXWIDGETS_OK) restore_position(ui, pane);
            /* Only move Hex if it still selects the previous instruction.
             * An independent byte selection must survive Disasm history. */
            if (followed && status == XXWIDGETS_OK && ui->follow_pane == XXWIDGETS_DEBUGGER_CONTROL_DISASM && ui->linked_hex_length) {
                xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
                size_t offset, length;
                int row;
                if (xxwidgets_hexview_get_selection(hex, &offset, &length) == XXWIDGETS_OK &&
                    offset == ui->linked_hex_offset && length == ui->linked_hex_length &&
                    xxwidgets_widget_get_value(pane, &row) == XXWIDGETS_OK)
                    status = follow_instruction(ui, row);
            }
        } else {
#ifdef CXDEBUGGER_GTK_COLORS
            int retain = ui->has_menu && same_rendered_context(ui);
            if (retain) pane_scroll(ui, 0);
#endif
            status = refresh_stop(ui, &options, &error);
#ifdef CXDEBUGGER_GTK_COLORS
            ui->restore_scroll = retain && status == XXWIDGETS_OK;
#endif
        }
        if (status != XXWIDGETS_OK && !ui->diagnostic[0]) diagnostic(ui, error.message[0] ? error.message : xxwidgets_status_string(status));
        const cxdebugger_snapshot *s = &ui->update.snapshot;
        if ((!followed || ui->follow_pane == XXWIDGETS_DEBUGGER_CONTROL_HEX) && !toggled &&
            s->memory_status == XXWIDGETS_OK && s->memory_size == sizeof(s->memory)) {
            if (s->changed_bytes) {
                char message[96];
                snprintf(message, sizeof(message), "%zu byte%s changed at 0x%" PRIX64, s->changed_bytes,
                         s->changed_bytes == 1 ? "" : "s", s->memory_address + s->first_change);
                (void)xxwidgets_debugger_set_pane_status(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX, message);
            } else if (s->previews.hex[0]) {
                (void)xxwidgets_debugger_set_pane_status(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX, s->previews.hex);
            }
        }
        ui->rendered_snapshot = ui->update.snapshot_revision;
        ui->rendered_stop = ui->update.stop_revision;
        ui->rendered_tid = ui->update.snapshot.tid;
        ui->refresh = 0;
    }
#ifdef CXDEBUGGER_SYMBOLS
    if (!ui->has_menu && changed) tui_symbols(ui);
#endif
    if (!ui->has_state || changed || attempted) {
        status = update_controls(ui);
        if (status != XXWIDGETS_OK) return status;
        ui->has_state = 1;
    }
#if defined(CXDEBUGGER_GTK_COLORS) && defined(__linux__)
    if (ui->hex_find && (changed || attempted)) {
        if (!ui->update.has_target) gtk_widget_destroy(ui->hex_find);
        else cx_hex_find_update(ui->hex_find, ui->session && !ui->ending && !ui->pending_command && !ui->update.tracing &&
                                ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid &&
                                ui->rendered_snapshot == ui->update.snapshot_revision);
    }
#endif
    /* The event ID survives one-shot removal and subsequent edits. The
     * BP counter describes the current list and cannot identify the hit. */
    char hit[96] = "";
    if (ui->update.stop_kind == XXDEBUG_EVENT_BREAKPOINT) {
        if (ui->update.stop_breakpoint_id)
            snprintf(hit, sizeof(hit), "%s #%" PRIu64, xxwidgets_app_gettext(ui->app, "breakpoint"), ui->update.stop_breakpoint_id);
        else snprintf(hit, sizeof(hit), "%s", xxwidgets_app_gettext(ui->app, "breakpoint (no ID)"));
    }
    if (ui->small_window) {
        if (ui->has_menu) snprintf(state_text, sizeof(state_text), "Enlarge the debugger window.");
        else {
            /* The TUI frame occupies one cell on each side. */
            int columns = ui->terminal_width + 2, rows = ui->terminal_height + 2;
            const char *state = ui->ending ? "Ending" : ui->update.tracing ? "Tracing" :
                                ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING ? "Running" :
                                ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED ? "Stopped" :
                                ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED ? "Exited" : "Idle";
            const char *pause = ui->update.tracing || ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING ? "F6 Pause | " : "";
            int length = snprintf(state_text, sizeof(state_text), "%s | Min 69x24 (%dx%d) | %sCtrl+Q Quit", state, columns, rows, pause);
            if (length > ui->terminal_width)
                length = snprintf(state_text, sizeof(state_text), "%s | Min 69x24 (%dx%d)", state, columns, rows);
            if (length > ui->terminal_width)
                length = snprintf(state_text, sizeof(state_text), "Min 69x24 | %dx%d", columns, rows);
            if (length > ui->terminal_width)
                snprintf(state_text, sizeof(state_text), "%s", ui->terminal_width >= 9 ? "Min 69x24" : "69x24");
        }
    } else if (ui->diagnostic[0])
        snprintf(state_text, sizeof(state_text), "%s", xxwidgets_app_gettext(ui->app, ui->diagnostic));
    else if (ui->ending) snprintf(state_text, sizeof(state_text), "Stopping the target before detaching...");
    else if (ui->pending_command) snprintf(state_text, sizeof(state_text), "%s", xxwidgets_app_gettext(ui->app, "Processing debugger command..."));
    else if (ui->update.tracing)
        snprintf(state_text, sizeof(state_text), "Tracing %" PRIu64 "/%" PRIu64 " instructions. Pause%s%s stops tracing.", ui->update.trace_count, ui->update.trace_limit, *KEY(ACTION_PAUSE, "F6") ? "/" : "", KEY(ACTION_PAUSE, "F6"));
    else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_RUNNING) snprintf(state_text, sizeof(state_text), "%s %s%s%s", xxwidgets_app_gettext(ui->app, "Running."),
                 xxwidgets_app_gettext(ui->app, "Pause"), *KEY(ACTION_PAUSE, "F6") ? "/" : "", KEY(ACTION_PAUSE, "F6"));
    else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.trace_status[0])
        trace_stop_text(ui, state_text, sizeof(state_text));
    else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid && ui->update.watch_detail[0])
        snprintf(state_text, sizeof(state_text), "%s PC 0x%" PRIX64 " | %s %s | BP: %zu | %s %" PRIu64,
                 xxwidgets_app_gettext(ui->app, "Stopped."), ui->update.snapshot.target.pc, xxwidgets_app_gettext(ui->app, "watchpoint"),
                 ui->update.watch_detail, ui->update.breakpoint_count, xxwidgets_app_gettext(ui->app, "Selected thread"), ui->update.snapshot.tid);
#ifdef CXDEBUGGER_SYMBOLS
    else if (ui->symbol_change && ui->symbol_change == ui->update.completed_command && !ui->update.diagnostic[0] &&
             ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid)
        snprintf(state_text, sizeof(state_text), "%s | PC 0x%" PRIX64 " | TID %" PRIu64 " | BP: %zu",
                 xxwidgets_app_gettext(ui->app, ui->symbol_loading ? "Symbols loaded" : "Symbols unloaded"),
                 ui->update.snapshot.target.pc, ui->update.snapshot.tid, ui->update.breakpoint_count);
#endif
    else if (ui->has_menu && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid)
        snprintf(state_text, sizeof(state_text), "%s PC 0x%" PRIX64 " | %s | BP: %zu | TID %" PRIu64 " | %s %s | %s %s | %s BP (%s)", xxwidgets_app_gettext(ui->app, "Stopped."),
                 ui->update.snapshot.target.pc, *hit ? hit : xxwidgets_app_gettext(ui->app, xxdebug_event_name((xxdebug_event_kind)ui->update.last_backend_kind)), ui->update.breakpoint_count, ui->update.snapshot.tid,
                 KEY(ACTION_RUN, "F5"), xxwidgets_app_gettext(ui->app, "Run"), KEY(ACTION_STEP, "F10"), xxwidgets_app_gettext(ui->app, "Step"),
                 KEY(ACTION_BREAKPOINT, "F9"),
                 xxwidgets_app_gettext(ui->app, combo_choice(ui->bp_access) == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE ? "empty = PC" : "address required"));
    else if (!ui->has_menu && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->terminal_width < 116) {
        /* Keep PC and the selected thread visible before optional key hints. */
        int used = snprintf(state_text, sizeof(state_text), "Stopped. PC 0x%" PRIX64 " | TID %" PRIu64 " | BP: %zu",
                            ui->update.snapshot.target.pc, ui->update.snapshot.tid, ui->update.breakpoint_count);
        if (*hit && used > 0 && used + 3 + (int)strlen(hit) <= ui->terminal_width - 4)
            used += snprintf(state_text + used, sizeof(state_text) - (size_t)used, " | %s", hit);
        if (!ui->update.hex_pinned && !ui->update.memory_enabled && used > 0 && (size_t)used < sizeof(state_text)) {
            const char *hints = " | F5 Run | F10 Step | F9 BP | F1 Help";
            if (used + (int)strlen(hints) > ui->terminal_width - 4) hints = " | F5 Run | F10 Step";
            if (used + (int)strlen(hints) <= ui->terminal_width - 4)
                snprintf(state_text + used, sizeof(state_text) - (size_t)used, "%s", hints);
        }
    }
    else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        snprintf(state_text, sizeof(state_text),
                 combo_choice(ui->bp_access) == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE ? "Stopped. F5 Run | F10 Step | F9 BP (empty = PC). BP: %zu | F1 Help | TID %" PRIu64 " | PC 0x%" PRIX64
                                                                                      : "Stopped. F5 Run | F10 Step | F9 data (address required). BP: %zu | F1 Help | TID %" PRIu64 " | PC 0x%" PRIX64,
                 ui->update.breakpoint_count, ui->update.snapshot.tid, ui->update.snapshot.target.pc);
        size_t used = strlen(state_text);
        if (*hit && used + 3 + strlen(hit) + 4 <= (size_t)ui->terminal_width)
            snprintf(state_text + used, sizeof(state_text) - used, " | %s", hit);
    }
    else if (ui->state == XXWIDGETS_DEBUGGER_SESSION_EXITED)
        snprintf(state_text, sizeof(state_text), "%s %d. %s", xxwidgets_app_gettext(ui->app, "Target exited with code"), ui->exit_code,
                 ui->update.trace_status[0] ? ui->update.trace_status : xxwidgets_app_gettext(ui->app, "Choose another program to launch."));
    else snprintf(state_text, sizeof(state_text), "%s", xxwidgets_app_gettext(ui->app, "File > Open File to start a debug project; File > Attach to Process for a running target."));
    if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.pending_watches) {
        size_t used = strlen(state_text);
        snprintf(state_text + used, sizeof(state_text) - used, " | %s %zu",
                 xxwidgets_app_gettext(ui->app, "Pending watchpoints"), ui->update.pending_watches);
    }
    /* A signal diagnostic replaces the usual stop line. Keep the inspected
     * PC and thread visible, including when another thread raised the event. */
    if (ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid &&
        !ui->small_window && !ui->ending && !ui->pending_command && !ui->update.tracing) {
        const cxdebugger_snapshot *s = &ui->update.snapshot;
        if (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_16 && !ui->diagnostic[0] && !ui->update.diagnostic[0]) {
            /* The linear PC alone does not identify a real-mode segment. */
            const xxwidgets_debugger_x86_state *x86 = &s->target.cpu.regs.x86;
            char segments[48];
            snprintf(segments, sizeof(segments), " | CS:IP=%04X:%04X | SS:SP=%04X:%04X",
                     (unsigned)x86->seg[1], (unsigned)(uint16_t)x86->ip, (unsigned)x86->seg[2], (unsigned)(uint16_t)x86->gpr[4]);
            size_t used = strlen(state_text), length = strlen(segments);
            if (used + length < sizeof(state_text) && (ui->has_menu || (int)(used + length) <= ui->terminal_width - 4))
                memcpy(state_text + used, segments, length + 1);
        }
        if (ui->diagnostic[0] && ui->update.stop_kind == XXDEBUG_EVENT_EXCEPTION) {
            size_t used = strlen(state_text);
            snprintf(state_text + used, sizeof(state_text) - used, " | PC 0x%" PRIX64 " | TID %" PRIu64, s->target.pc, s->tid);
        }
        /* The initial thread-exit message already lists both TIDs. */
        int exit_summary = ui->update.stop_kind == XXDEBUG_EVENT_THREAD_EXITED &&
                           ui->diagnostic[0] && !strcmp(ui->diagnostic, ui->update.diagnostic) &&
                           strstr(ui->diagnostic, "Selected TID ") != NULL;
        if (!exit_summary && ui->update.stop_tid && ui->update.stop_tid != s->tid) {
            size_t used = strlen(state_text);
            snprintf(state_text + used, sizeof(state_text) - used, " | %s %" PRIu64,
                     xxwidgets_app_gettext(ui->app, "Event TID"), ui->update.stop_tid);
        }
    }
    if (!ui->small_window && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.memory_enabled) {
        size_t used = strlen(state_text);
        if (ui->update.memory_pages)
            snprintf(state_text + used, sizeof(state_text) - used, " | %s (%" PRIu64 " %s)",
                     xxwidgets_app_gettext(ui->app, "Memory: mprotect"), ui->update.memory_page_count,
                     xxwidgets_app_gettext(ui->app, ui->update.memory_page_count == 1 ? "page" : "pages"));
        else
            snprintf(state_text + used, sizeof(state_text) - used, " | %s (%s)",
                     xxwidgets_app_gettext(ui->app, "Memory: single-step"),
                     xxwidgets_app_gettext(ui->app, ui->update.memory_reason ? ui->update.memory_reason : "Unsupported backend"));
    }
    if (!ui->small_window && ui->update.hex_pinned && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        size_t used = strlen(state_text);
        snprintf(state_text + used, sizeof(state_text) - used, " | %s 0x%" PRIX64,
                 xxwidgets_app_gettext(ui->app, "Hex pinned"), ui->update.snapshot.memory_address);
    }
#ifdef CXDEBUGGER_GTK_COLORS
    const char *symbol = ui->update.snapshot.previews.pc_symbol;
    if (ui->has_menu && ui->state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && ui->update.snapshot.valid && *symbol &&
        !ui->update.tracing && !ui->pending_command && !ui->ending && g_utf8_validate(symbol, -1, NULL)) {
        size_t used = strlen(state_text);
        if (used + 4 + strlen(symbol) <= sizeof(state_text)) snprintf(state_text + used, sizeof(state_text) - used, " | %s", symbol);
    }
#endif
    if (ui->update.has_target && ui->project.emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM) {
        size_t used = strlen(state_text);
        snprintf(state_text + used, sizeof(state_text) - used, " | KVM");
    }
    status = set_text(ui->status, state_text);
    if (status == XXWIDGETS_OK) status = set_text(ui->output, ui->update.output_text[0] ? ui->update.output_text : xxwidgets_app_gettext(ui->app, "Program output:"));
    return status;
}

static xxwidgets_status tick(debugger_ui *ui)
{
#ifdef CXDEBUGGER_GTK_COLORS
    /* GTK applies the tree cursor's scroll request during layout. Restore
     * only once, after polling the backend and before the next command. */
    if (ui->restore_scroll) {
        ui->restore_scroll = 0;
        if (!ui->pending_command && !ui->ending) pane_scroll(ui, 1);
    }
#endif
    if (ui->bp_choices_dirty) {
        ui->has_state = 0;
        xxwidgets_status status = breakpoint_choices(ui, 0);
        if (status != XXWIDGETS_OK) return status;
    }
    if (!ui->action && ui->action_count) {
        ui->action = ui->actions[ui->action_head];
        ui->action_head = (ui->action_head + 1) % 32;
        --ui->action_count;
    }
    /* A pasted terminal sequence can request a palette or a second
     * address prompt while navigation is still publishing its result.
     * Leave the query in the terminal buffer and refresh the snapshot
     * before building the dialog. Never wait for target execution. */
    if (!ui->has_menu && ui->follow_command &&
        (ui->action == ACTION_TUI_COMMANDS ||
         (ui->action >= ACTION_PROMPT_PANE && ui->action <= ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_STACK))) {
        for (int retry = 0; retry < 32 && ui->follow_command; ++retry) {
            if (retry) xx_thread_sleep(1);
            xxwidgets_status status = refresh_worker(ui, 0);
            if (status != XXWIDGETS_OK || !ui->running) return status;
        }
    }
    int attempted = ui->action != ACTION_NONE;
    if (attempted) perform_action(ui);
    return refresh_worker(ui, attempted);
}

static xxwidgets_status resize_view(debugger_ui *ui)
{
    xxwidgets_rect bounds;
    xxwidgets_status status = xxwidgets_widget_get_rect(ui->window, &bounds);
    if (status != XXWIDGETS_OK) return status;
    int small = bounds.width < 67 || bounds.height < minimum_rows(ui);
    int transition = ui->tui_control_count && small != ui->small_window;
    if (transition && small) {
        /* Hiding a widget moves focus, so remember it before hiding any pane. */
        size_t count = xxwidgets_widget_child_count(ui->window);
        for (size_t i = 0; i < count; ++i) {
            xxwidgets_widget *child = xxwidgets_widget_child(ui->window, i);
            if (xxwidgets_widget_has_focus(child) == 1) {
                ui->resize_focus = child;
                break;
            }
        }
    }
    ui->small_window = small;
    status = xxwidgets_debugger_set_visible(ui->view, !small);
    if (status == XXWIDGETS_OK && transition) {
        status = xxwidgets_window_begin_update(ui->window);
        if (status != XXWIDGETS_OK) return status;
        for (size_t i = 0; i < ui->tui_control_count && status == XXWIDGETS_OK; ++i) {
            xxwidgets_widget *child = xxwidgets_widget_child(ui->window, i);
            if (child != ui->status) status = xxwidgets_widget_set_visible(child, !small);
        }
        xxwidgets_status end = xxwidgets_window_end_update(ui->window);
        if (status == XXWIDGETS_OK) status = end;
    }
    if (status == XXWIDGETS_OK && ui->small_window && xxwidgets_app_backend(ui->app) == XXWIDGETS_BACKEND_TUI)
        return xxwidgets_widget_set_rect(ui->status, (xxwidgets_rect){0, 0, bounds.width, 1});
    if (status != XXWIDGETS_OK || ui->small_window) return status;
    status = xxwidgets_debugger_set_rect(ui->view, (xxwidgets_rect){1, 9, bounds.width - 2, bounds.height - 9});
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_rect(ui->path, (xxwidgets_rect){7, 1, bounds.width - 30, 1});
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_rect(ui->browse, (xxwidgets_rect){bounds.width - 22, 1, 10, 1});
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_rect(ui->launch, (xxwidgets_rect){bounds.width - 11, 1, 10, 1});
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_rect(ui->status, (xxwidgets_rect){1, 5, bounds.width - 2, 1});
    if (status == XXWIDGETS_OK) status = xxwidgets_widget_set_rect(ui->output, (xxwidgets_rect){1, 6, bounds.width - 2, 1});
    if (transition && ui->resize_focus) {
        xxwidgets_widget *focus = ui->resize_focus;
        ui->resize_focus = NULL;
        if (status == XXWIDGETS_OK && xxwidgets_widget_is_visible(focus) && xxwidgets_widget_is_enabled(focus))
            (void)xxwidgets_widget_focus(focus);
    }
    return status;
}

static int terminal_size(int *width, int *height)
{
#ifndef _WIN32
    struct winsize terminal;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &terminal) != 0 || !terminal.ws_col || !terminal.ws_row) return 0;
    *width = terminal.ws_col - 2;
    *height = terminal.ws_row - 2;
#else
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return 0;
    *width = info.srWindow.Right - info.srWindow.Left - 1;
    *height = info.srWindow.Bottom - info.srWindow.Top - 1;
#endif
    if (*width < 1) *width = 1;
    if (*height < 1) *height = 1;
    if (*width > 32767) *width = 32767;
    if (*height > 32767) *height = 32767;
    return 1;
}

static xxwidgets_status follow_terminal_size(debugger_ui *ui)
{
    int width, height;
    xxwidgets_status status;
    if (xxwidgets_app_backend(ui->app) != XXWIDGETS_BACKEND_TUI || !terminal_size(&width, &height) || (width == ui->terminal_width && height == ui->terminal_height))
        return XXWIDGETS_OK;
    status = xxwidgets_widget_set_rect(ui->window, (xxwidgets_rect){0, 0, width, height});
    if (status == XXWIDGETS_OK) status = resize_view(ui);
    if (status == XXWIDGETS_OK) {
        ui->terminal_width = width;
        ui->terminal_height = height;
    }
    return status;
}

#if defined(CXDEBUGGER_GTK_COLORS) && defined(__linux__)
typedef struct {
    debugger_ui *ui;
    GtkWidget *entry, *preview[4], *restore, *error;
    uint64_t limit;
    cxdebugger_worker_command command;
} value_editor;

static int row_action_available(void *context, xxwidgets_widget *widget, int index)
{
    debugger_ui *ui = context;
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    if (index < 0 || !ui->session || ui->ending || ui->pending_command || ui->update.tracing ||
        ui->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED || !s->valid ||
        ui->rendered_snapshot != ui->update.snapshot_revision) return 0;
    if (widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX)) {
        uint64_t base;
        unsigned columns;
        return s->changed_bytes && s->previous_size &&
               xxwidgets_hexview_get_layout(widget, &base, &columns) == XXWIDGETS_OK && base == s->memory_address;
    }
    if (widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM)) {
        xxwidgets_debugger_instruction row;
        return (size_t)index < s->instruction_count && s->previews.operands[index].kind &&
               xxwidgets_debugger_disasm_get_row(widget, index, &row) == XXWIDGETS_OK && row.address == s->instructions[index].address;
    }
    if (ui->update.attached || !!ui->project.emulate != cx_riscv_snapshot(s)) return 0;
    if (widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_STACK)) {
        xxwidgets_debugger_stack_entry slot;
        uint64_t prior, raw;
        return xxwidgets_debugger_stack_get_row(widget, index, &slot) == XXWIDGETS_OK &&
               slot.address < ui->update.editable_stack_end &&
               ui->update.editable_stack_end - slot.address >= xxwidgets_debugger_arch_word_size(s->target.cpu.arch) &&
               cx_stack_word(s, slot.address, &prior) && hex_address(slot.value, &raw) && prior == raw;
    }
    xxwidgets_debugger_register row;
    uint64_t value;
    return widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) &&
           cx_editable_gpr(s, index) && xxwidgets_debugger_registers_get_row(widget, index, &row) == XXWIDGETS_OK &&
           hex_address(row.value, &value) && cx_snapshot_gpr(s, index) == value;
}

static void hex_change_action(debugger_ui *ui, const xxwidgets_event *event)
{
    xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
    if (event->widget != hex || !row_action_available(ui, hex, 0)) return;
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    size_t count = s->previous_size;
    if (event->type == XXWIDGETS_EVENT_COPY_CHANGES) {
        GString *text = g_string_new(NULL);
        for (size_t i = 0; i < count; ++i) {
            if (s->previous_memory[i] == s->memory[i]) continue;
            g_string_append_printf(text, "%s0x%" PRIX64 "\t%02X → %02X", text->len ? "\n" : "",
                                   s->memory_address + i, s->previous_memory[i], s->memory[i]);
        }
        gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text->str, -1);
        g_string_free(text, TRUE);
        return;
    }
    int next = event->type == XXWIDGETS_EVENT_NEXT_CHANGE;
    size_t at, length;
    if (xxwidgets_hexview_get_selection(hex, &at, &length) != XXWIDGETS_OK) return;
    if (!length || at >= count) at = next ? count - 1 : 0;
    for (size_t i = 0; i < count; ++i) {
        at = (at + (next ? 1 : count - 1)) % count;
        if (s->previous_memory[at] == s->memory[at]) continue;
        (void)xxwidgets_hexview_set_selection(hex, at, 1);
        (void)xxwidgets_widget_focus(hex);
        break;
    }
}

static int parse_edit(const char *text, uint64_t limit, uint64_t *result)
{
    int negative = *text == '-';
    if (negative) ++text;
    int hex = !negative && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    /* The base-16 parser consumes the prefix itself. */
    if (hex ? !g_ascii_isxdigit(text[2]) : !g_ascii_isdigit(*text)) return 0;
    char *end;
    errno = 0;
    uint64_t n = g_ascii_strtoull(text, &end, hex ? 16 : 10);
    if (*end || errno || n > (negative ? limit / 2 + 1 : limit)) return 0;
    *result = negative ? (0 - n) & limit : n;
    return 1;
}

static void validate_edit(GtkEditable *entry, gpointer data)
{
    GtkDialog *dialog = data;
    value_editor *editor = g_object_get_data(G_OBJECT(dialog), "value-editor");
    int valid = parse_edit(gtk_entry_get_text(GTK_ENTRY(entry)), editor->limit, &editor->command.new_value);
    gtk_dialog_set_response_sensitive(dialog, GTK_RESPONSE_ACCEPT, valid);
    gtk_widget_set_sensitive(editor->restore, !valid || editor->command.new_value != editor->command.prior_value);
    gtk_widget_set_visible(editor->error, !valid);
    if (!valid) {
        for (size_t i = 0; i < G_N_ELEMENTS(editor->preview); ++i) gtk_label_set_text(GTK_LABEL(editor->preview[i]), "—");
        return;
    }
    uint64_t value = editor->command.new_value;
    int digits = editor->limit == UINT64_MAX ? 16 : 8;
    char raw[19], buf[XXNUM_TEXT_SIZE];
    snprintf(raw, sizeof(raw), "0x%0*" PRIX64, digits, value);
    gtk_label_set_text(GTK_LABEL(editor->preview[0]), raw);
    gtk_label_set_text(GTK_LABEL(editor->preview[1]), xxwidgets_debug_number(raw, XXNUM_SIGNED, buf));
    gtk_label_set_text(GTK_LABEL(editor->preview[2]), xxwidgets_debug_number(raw, XXNUM_UNSIGNED, buf));
    unsigned changed = 0;
    for (uint64_t diff = value ^ editor->command.prior_value; diff; diff &= diff - 1) ++changed;
    snprintf(buf, sizeof(buf), "%u / %d", changed, digits * 4);
    gtk_label_set_text(GTK_LABEL(editor->preview[3]), buf);
}

static void restore_edit(GtkButton *button, gpointer data)
{
    (void)button;
    value_editor *editor = data;
    char raw[19];
    snprintf(raw, sizeof(raw), "0x%0*" PRIX64, editor->limit == UINT64_MAX ? 16 : 8, editor->command.prior_value);
    gtk_entry_set_text(GTK_ENTRY(editor->entry), raw);
    gtk_widget_grab_focus(editor->entry);
    gtk_editable_select_region(GTK_EDITABLE(editor->entry), 0, -1);
}

static void finish_edit(GtkDialog *dialog, gint response, gpointer data)
{
    value_editor *editor = data;
    debugger_ui *ui = editor->ui;
    cxdebugger_worker_command *command = &editor->command;
    if (response == GTK_RESPONSE_ACCEPT) {
        if (!parse_edit(gtk_entry_get_text(GTK_ENTRY(editor->entry)), editor->limit, &command->new_value)) return;
        if (command->module_revision != ui->update.snapshot_revision || !navigation_ready(ui))
            diagnostic(ui, "Target unavailable or changed. Refresh and retry.");
        else if (command->new_value != command->prior_value) submit_command(ui, command);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void begin_edit(debugger_ui *ui, const xxwidgets_event *event)
{
    if ((event->widget != xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_REGISTERS) &&
         event->widget != xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_STACK)) ||
        !row_action_available(ui, event->widget, event->value)) return;
    const cxdebugger_snapshot *s = &ui->update.snapshot;
    char name[48];
    uint64_t address, prior;
    int stack = event->widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_STACK);
    if (stack) {
        xxwidgets_debugger_stack_entry slot;
        if (xxwidgets_debugger_stack_get_row(event->widget, event->value, &slot) != XXWIDGETS_OK ||
            !cx_stack_word(s, slot.address, &prior)) return;
        address = slot.address;
        snprintf(name, sizeof(name), "[0x%" PRIX64 "]", address);
    } else {
        xxwidgets_debugger_register row;
        if (xxwidgets_debugger_registers_get_row(event->widget, event->value, &row) != XXWIDGETS_OK) return;
        address = event->value;
        prior = cx_snapshot_gpr(s, address);
        snprintf(name, sizeof(name), "%s", row.name);
    }
    unsigned width = xxwidgets_debugger_arch_word_size(s->target.cpu.arch);
    uint64_t limit = width == 8 ? UINT64_MAX : UINT32_MAX;
    uint64_t next = prior;
    if (event->type == XXWIDGETS_EVENT_INCREMENT_VALUE) next = (prior + 1) & limit;
    if (event->type == XXWIDGETS_EVENT_DECREMENT_VALUE) next = (prior - 1) & limit;
    value_editor *editor = g_new0(value_editor, 1);
    editor->ui = ui;
    editor->limit = limit;
    editor->command.kind = stack ? CXDEBUGGER_COMMAND_EDIT_STACK : CXDEBUGGER_COMMAND_EDIT_GPR;
    editor->command.address = address;
    editor->command.prior_value = prior;
    editor->command.module_revision = ui->update.snapshot_revision;
    editor->command.context_tid = s->tid;
    char text[128];
    snprintf(text, sizeof(text), "%s   0x%0*" PRIX64 "   (%u bit, TID %" PRIu64 ")", name, (int)width * 2, prior, width * 8, s->tid);
    GtkWidget *dialog = gtk_dialog_new_with_buttons(xxwidgets_app_gettext(ui->app, "Edit value"),
        GTK_WINDOW(xxwidgets_widget_native_handle(ui->window)), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        xxwidgets_app_gettext(ui->app, "Cancel"), GTK_RESPONSE_CANCEL, xxwidgets_app_gettext(ui->app, "Save"), GTK_RESPONSE_ACCEPT, NULL);
    g_object_set_data_full(G_OBJECT(dialog), "value-editor", editor, g_free);
    GtkBox *box = GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog)));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(box, 8);
    gtk_box_pack_start(box, gtk_label_new(text), FALSE, FALSE, 0);
    editor->entry = gtk_entry_new();
    gtk_box_pack_start(box, editor->entry, FALSE, FALSE, 0);
    gtk_box_pack_start(box, gtk_label_new(xxwidgets_app_gettext(ui->app, "Decimal or hexadecimal with 0x prefix")), FALSE, FALSE, 0);
    editor->error = gtk_label_new(xxwidgets_app_gettext(ui->app, width == 8 ? "Enter a valid 64-bit integer." : "Enter a valid 32-bit integer."));
    gtk_style_context_add_class(gtk_widget_get_style_context(editor->error), "error");
    gtk_widget_set_no_show_all(editor->error, TRUE);
    gtk_box_pack_start(box, editor->error, FALSE, FALSE, 0);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_box_pack_start(box, grid, FALSE, FALSE, 0);
    static const char *const fields[] = {"Hexadecimal", "Signed decimal", "Unsigned decimal", "Changed bits"};
    for (size_t i = 0; i < G_N_ELEMENTS(fields); ++i) {
        GtkWidget *label = gtk_label_new(xxwidgets_app_gettext(ui->app, fields[i]));
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_grid_attach(GTK_GRID(grid), label, 0, (int)i, 1, 1);
        GtkWidget *preview = editor->preview[i] = gtk_label_new("");
        gtk_label_set_selectable(GTK_LABEL(preview), TRUE);
        gtk_label_set_width_chars(GTK_LABEL(preview), 20);
        gtk_label_set_xalign(GTK_LABEL(preview), 0);
        gtk_grid_attach(GTK_GRID(grid), preview, 1, (int)i, 1, 1);
    }
    editor->restore = gtk_button_new_with_label(xxwidgets_app_gettext(ui->app, "Restore original value"));
    gtk_widget_set_halign(editor->restore, GTK_ALIGN_START);
    gtk_box_pack_start(box, editor->restore, FALSE, FALSE, 0);
    g_signal_connect(editor->restore, "clicked", G_CALLBACK(restore_edit), editor);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    gtk_entry_set_activates_default(GTK_ENTRY(editor->entry), TRUE);
    g_signal_connect_object(editor->entry, "changed", G_CALLBACK(validate_edit), dialog, 0);
    g_signal_connect(dialog, "response", G_CALLBACK(finish_edit), editor);
    snprintf(text, sizeof(text), "0x%0*" PRIX64, (int)width * 2, next);
    gtk_entry_set_text(GTK_ENTRY(editor->entry), text);
    gtk_widget_show_all(dialog);
    gtk_widget_grab_focus(editor->entry);
    gtk_editable_select_region(GTK_EDITABLE(editor->entry), 0, -1);
}
#endif

#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS) && defined(__linux__)
static int bookmark_available(void *data, xxwidgets_widget *widget, int index)
{
    debugger_ui *ui = data;
    if (!ui->session || ui->pending_command || ui->ending || ui->update.tracing || !ui->update.snapshot.valid ||
        ui->state != XXWIDGETS_DEBUGGER_SESSION_STOPPED || ui->rendered_snapshot != ui->update.snapshot_revision) return 0;
    uint64_t address;
    for (int i = 0; i <= XXWIDGETS_DEBUGGER_CONTROL_STACK; ++i)
        if (widget == xxwidgets_debugger_control(ui->view, i))
            return row_address(i, widget, index, 0, &address) && cx_mark_available(ui->update.contexts.native_pid, address);
    return 0;
}
#endif

static void navigate_event(debugger_ui *ui, const xxwidgets_event *event)
{
    xxwidgets_debugger_control_id source = XXWIDGETS_DEBUGGER_CONTROL_DISASM;
    while (source <= XXWIDGETS_DEBUGGER_CONTROL_STACK && event->widget != xxwidgets_debugger_control(ui->view, source)) ++source;
    if (source > XXWIDGETS_DEBUGGER_CONTROL_STACK || !navigation_ready(ui)) return;
    const cxdebugger_snapshot *snapshot = &ui->update.snapshot;
    switch (event->type) {
        case XXWIDGETS_EVENT_GOTO_ADDRESS: queue_action(ui, ACTION_PROMPT_PANE + source); return;
        case XXWIDGETS_EVENT_GOTO_PC:
            if (source == XXWIDGETS_DEBUGGER_CONTROL_HEX)
                navigate(ui, source, cx_instruction_base(snapshot, snapshot->target.pc), NAV_INSTRUCTION);
            else navigate(ui, source, snapshot->target.pc, NAV_NEW);
            return;
        case XXWIDGETS_EVENT_GOTO_FP: {
            uint64_t frame;
            if ((source == XXWIDGETS_DEBUGGER_CONTROL_HEX || source == XXWIDGETS_DEBUGGER_CONTROL_STACK) &&
                xxwidgets_debugger_frame_pointer(&snapshot->target.cpu, &frame) && frame)
                navigate(ui, source, frame, NAV_NEW);
            return;
        }
        case XXWIDGETS_EVENT_GOTO_SP: navigate(ui, source, snapshot->target.sp, 0); return;
        case XXWIDGETS_EVENT_NAVIGATE_BACK:
        case XXWIDGETS_EVENT_NAVIGATE_FORWARD: {
            int back = event->type == XXWIDGETS_EVENT_NAVIGATE_BACK;
            navigation_stack *h = back ? &ui->history[source].back : &ui->history[source].forward;
            if (h->count) navigate(ui, source, h->positions[h->count - 1].address, back ? NAV_BACK : NAV_FORWARD);
            else diagnostic(ui, xxwidgets_app_gettext(ui->app, back ? "No earlier address in this pane." : "No later address in this pane."));
            return;
        }
        default: break;
    }
    uint64_t address;
    if (!row_address(source, event->widget, event->value, event->type == XXWIDGETS_EVENT_STACK_SLOT_HEX, &address)) return;
    if (source == XXWIDGETS_DEBUGGER_CONTROL_DISASM && event->type == XXWIDGETS_EVENT_TOGGLE_BREAKPOINT) {
        execution_breakpoint(ui, address, 0);
        return;
    }
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS) && defined(__linux__)
    if (event->type == XXWIDGETS_EVENT_ADD_BOOKMARK) {
        if (ui->rendered_snapshot != ui->update.snapshot_revision || !ui->update.contexts.native_pid) return;
        cx_bookmark_view_show(&ui->bookmark_view, ui->app, ui->window, &ui->marks, module_action, ui);
        cx_bookmark_view_update(ui->bookmark_view, &ui->update);
        cx_bookmark_capture(ui->bookmark_view, address);
        return;
    }
#endif
#if defined(CXDEBUGGER_GTK_COLORS) && defined(CXDEBUGGER_SYMBOLS)
    if (event->type == XXWIDGETS_EVENT_COPY_MODULE_OFFSET) {
        if (!cx_copy_module_offset(ui->worker, address))
            diagnostic(ui, xxwidgets_app_gettext(ui->app, "No module contains this address."));
        return;
    }
#endif
    xxwidgets_debugger_control_id dest = event->type == XXWIDGETS_EVENT_FOLLOW_DISASM ? XXWIDGETS_DEBUGGER_CONTROL_DISASM :
        event->type == XXWIDGETS_EVENT_FOLLOW_STACK ? XXWIDGETS_DEBUGGER_CONTROL_STACK : XXWIDGETS_DEBUGGER_CONTROL_HEX;
    if (source == XXWIDGETS_DEBUGGER_CONTROL_REGISTERS && dest == XXWIDGETS_DEBUGGER_CONTROL_DISASM) {
        xxwidgets_debugger_register reg;
        if (xxwidgets_debugger_registers_get_row(event->widget, event->value, &reg) != XXWIDGETS_OK) return;
        address = cxdebugger_register_code_address(snapshot->target.cpu.arch, reg.name, address);
    } else if (source == XXWIDGETS_DEBUGGER_CONTROL_STACK && dest == XXWIDGETS_DEBUGGER_CONTROL_DISASM) {
        address = cxdebugger_stack_code_address(&snapshot->target.cpu, address);
    }
    if (source == XXWIDGETS_DEBUGGER_CONTROL_DISASM && dest == XXWIDGETS_DEBUGGER_CONTROL_HEX)
        navigate(ui, dest, cx_instruction_base(snapshot, address), NAV_INSTRUCTION);
    else navigate(ui, dest, address, NAV_NEW);
}

static void on_event(xxwidgets_app *app, const xxwidgets_event *event, void *context)
{
    debugger_ui *ui = context;
    xxwidgets_status status = XXWIDGETS_OK;
    unsigned i;
    if (event->type == XXWIDGETS_EVENT_CLOSE && event->widget == ui->window) {
        queue_action(ui, ACTION_QUIT);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_SHORTCUT) {
        /* Don't run commands or open clipped dialogs while the controls are hidden. */
        if (!ui->has_menu && ui->small_window && event->value != ACTION_QUIT && event->value != ACTION_PAUSE) return;
        if (ui->has_menu) {
            if ((unsigned)event->value < ACTION_RECENT_FIRST && ui->menu_disabled[event->value]) return;
            xxwidgets_widget *buttons[] = {
                [ACTION_RUN] = ui->run, [ACTION_PASS] = ui->pass, [ACTION_STEP] = ui->step, [ACTION_PAUSE] = ui->pause,
                [ACTION_BREAKPOINT] = ui->breakpoint, [ACTION_TRACE] = ui->trace, [ACTION_END] = ui->end,
                [ACTION_LAUNCH] = ui->launch, [ACTION_ATTACH] = ui->attach, [ACTION_BROWSE] = ui->browse,
                [ACTION_PROJECT] = ui->launch, [ACTION_ATTACH_DIALOG] = ui->launch
            };
            if ((unsigned)event->value < sizeof(buttons) / sizeof(*buttons) && buttons[event->value] &&
                !xxwidgets_widget_is_enabled(buttons[event->value])) return;
        }
        queue_action(ui, event->value == ACTION_LAUNCH ? ACTION_PROJECT : event->value);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_SELECT && (event->widget == ui->bp_type || event->widget == ui->bp_access)) {
        ui->bp_type_changed |= event->widget == ui->bp_type;
        ui->bp_access_changed |= event->widget == ui->bp_access;
        ui->bp_choices_dirty = 1;
        ui->has_state = 0;
    }
    if (event->type == XXWIDGETS_EVENT_SELECT && event->widget == ui->bp_repeat) ui->has_state = 0;
    if (!ui->view) return;
#if defined(CXDEBUGGER_GTK_COLORS) && defined(__linux__)
    if (event->type >= XXWIDGETS_EVENT_HEX_FIND && event->type <= XXWIDGETS_EVENT_HEX_FIND_PREVIOUS) {
        xxwidgets_widget *hex = xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_HEX);
        if (event->widget == hex && navigation_ready(ui) && ui->update.snapshot.valid &&
            ui->rendered_snapshot == ui->update.snapshot_revision)
            cx_hex_find(&ui->hex_find, ui->app, ui->window, hex,
                        event->type == XXWIDGETS_EVENT_HEX_FIND ? 0 : event->type == XXWIDGETS_EVENT_HEX_FIND_NEXT ? 1 : -1);
        return;
    }
    if (event->type >= XXWIDGETS_EVENT_NEXT_CHANGE && event->type <= XXWIDGETS_EVENT_COPY_CHANGES) {
        hex_change_action(ui, event);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_FOLLOW_OPERAND || event->type == XXWIDGETS_EVENT_COPY_OPERAND_ADDRESS ||
        event->type == XXWIDGETS_EVENT_OPERAND_HEX || event->type == XXWIDGETS_EVENT_OPERAND_DISASM) {
        if (event->widget != xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM) ||
            !row_action_available(ui, event->widget, event->value)) return;
        const cx_operand_reference *ref = &ui->update.snapshot.previews.operands[event->value];
        if (event->type == XXWIDGETS_EVENT_COPY_OPERAND_ADDRESS) {
            char text[32];
            snprintf(text, sizeof(text), "0x%" PRIX64, ref->address);
            gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), text, -1);
        } else {
            int code = event->type == XXWIDGETS_EVENT_OPERAND_DISASM ||
                       (event->type == XXWIDGETS_EVENT_FOLLOW_OPERAND && ref->kind == CX_OPERAND_CODE);
            navigate(ui, code ? XXWIDGETS_DEBUGGER_CONTROL_DISASM : XXWIDGETS_DEBUGGER_CONTROL_HEX, ref->address, NAV_NEW);
        }
        return;
    }
    if (event->type >= XXWIDGETS_EVENT_EDIT_VALUE && event->type <= XXWIDGETS_EVENT_DECREMENT_VALUE) {
        begin_edit(ui, event);
        return;
    }
#endif
    if (event->type == XXWIDGETS_EVENT_RUN_CURSOR) {
        if (navigation_ready(ui) && event->widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM))
            queue_action(ui, ACTION_RUN_CURSOR);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_ADD_BOOKMARK || event->type == XXWIDGETS_EVENT_COPY_MODULE_OFFSET ||
        event->type == XXWIDGETS_EVENT_NAVIGATE_FORWARD || event->type == XXWIDGETS_EVENT_GOTO_FP ||
        (event->type >= XXWIDGETS_EVENT_FOLLOW_HEX && event->type <= XXWIDGETS_EVENT_STACK_SLOT_HEX)) {
        navigate_event(ui, event);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_SELECT &&
        event->widget == xxwidgets_debugger_control(ui->view, XXWIDGETS_DEBUGGER_CONTROL_DISASM)) {
        ui->has_state = 0;
        status = follow_instruction(ui, event->value);
        if (status != XXWIDGETS_OK) session_error(ui, status);
        return;
    }
    status = xxwidgets_debugger_handle_event(ui->view, event);
    if (status == XXWIDGETS_OK && event->type == XXWIDGETS_EVENT_RESIZE && event->widget == ui->window) status = resize_view(ui);
    if (status != XXWIDGETS_OK) {
        ui->failed = 1;
        ui->running = 0;
        xxwidgets_app_quit(app, 1);
        return;
    }
    if (event->type == XXWIDGETS_EVENT_CHANGE || event->type == XXWIDGETS_EVENT_CLICK) {
        if (event->widget == ui->emulate) ui->has_state = 0;
        for (i = 0; i < 4u; ++i)
            if (event->widget == ui->panes[i]) {
                int visible = 0;
                status = xxwidgets_widget_get_value(ui->panes[i], &visible);
                if (status == XXWIDGETS_OK) status = xxwidgets_debugger_set_panel_visible(ui->view, (xxwidgets_debugger_control_id)i, visible);
                if (status != XXWIDGETS_OK) session_error(ui, status);
                ui->refresh = 1;
                return;
            }
    }
    if (event->type != XXWIDGETS_EVENT_CLICK) return;
    if (event->widget == ui->browse) queue_action(ui, ACTION_BROWSE);
    else if (event->widget == ui->launch) queue_action(ui, ACTION_PROJECT);
    else if (event->widget == ui->attach) queue_action(ui, ACTION_ATTACH);
    else if (event->widget == ui->run) queue_action(ui, ACTION_RUN);
    else if (event->widget == ui->pass) queue_action(ui, ACTION_PASS);
    else if (event->widget == ui->step) queue_action(ui, ACTION_STEP);
    else if (event->widget == ui->trace) queue_action(ui, ACTION_TRACE);
    else if (event->widget == ui->pause) queue_action(ui, ACTION_PAUSE);
    else if (event->widget == ui->end) queue_action(ui, ACTION_END);
    else if (event->widget == ui->breakpoint) queue_action(ui, ACTION_BREAKPOINT);
}

static xxwidgets_widget *widget(debugger_ui *ui, xxwidgets_kind kind, const char *text, int x, int y, int width)
{
    xxwidgets_widget *result = NULL;
    int label = *text && (kind == XXWIDGETS_BUTTON || kind == XXWIDGETS_CHECKBOX || kind == XXWIDGETS_LABEL);
    const char *caption = label ? xxwidgets_app_gettext(ui->app, text) : text;
    if (xxwidgets_widget_create(ui->app, ui->window, kind, caption, (xxwidgets_rect){x, y, width, 1}, &result) != XXWIDGETS_OK) return NULL;
    if (label && ui->label_count < sizeof(ui->labels) / sizeof(*ui->labels)) {
        ui->labels[ui->label_count].widget = result;
        ui->labels[ui->label_count++].source = text;
    }
    return result;
}

static void usage(FILE *stream, const char *name)
{
    fprintf(stream,
            "CXDebugger %s\nUsage: %s [--native|--emul] [--auto-pages] [--stop entry|start|none] [--cwd DIR] [--format FORMAT] [-- PROGRAM [ARG...]]\n"
            "       %s [--native] --attach PID\nNo target: open an empty debugger window. Native backend is default.\n"
            "Launch aliases: --stop and --break accept entry, start (creation), or none.\n"
            "Emulator formats: auto, com, mz, pe32, pe64, elf32, elf64, macho32 (standalone ARM32 or i386), macho64 (macOS ARM64 or standalone x86-64), hunk (Amiga), lx (OS/2), ne (Win16), dos-exe (DOS stub), prg (Atari ST), cpm-z80, cpm-8080, cbm-prg, s19-6800, s19-6809, dex, apk, cil.\n"
            "F5 Run, F10 Step, Ctrl+T trace, F6 Pause, F9 breakpoint, Ctrl+O open file, Ctrl+P attach, Ctrl+Q close.\n",
            CXDEBUGGER_VERSION, name, name);
}

int cxdebugger_ui_main(int argc, char **argv, xxwidgets_backend backend)
{
    debugger_ui ui = {0};
#ifdef CXDEBUGGER_GTK_COLORS
    pane_layout initial_layout = {0};
#endif
    xxwidgets_config config = {backend, on_event, &ui};
    const char *path = "", *format = "auto";
    uint64_t attach_pid = 0;
    int emulate = -1, program = 0, stop_set = 0, pages_set = 0, i, width = 184, height = 40, result = 1;
    char pid_text[32] = "";
    static const xxwidgets_shortcut shortcuts[] = {
        {"Ctrl+K", ACTION_TUI_COMMANDS}, {"F1", ACTION_TUI_HELP},
        {"F2", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_DISASM},
        {"F3", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_REGISTERS}, {"F4", ACTION_RUN_CURSOR},
        {"F5", ACTION_RUN}, {"F6", ACTION_PAUSE}, {"F7", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_HEX},
        {"F8", ACTION_STEP_OVER}, {"F9", ACTION_BREAKPOINT}, {"F10", ACTION_STEP}, {"F11", ACTION_PIN_HEX},
#ifdef CXDEBUGGER_SYMBOLS
        {"F12", ACTION_STEP_OUT},
#endif
        {"Ctrl+G", ACTION_PROMPT_PANE + XXWIDGETS_DEBUGGER_CONTROL_STACK},
        {"Ctrl+O", ACTION_BROWSE}, {"Ctrl+P", ACTION_ATTACH_DIALOG}, {"Ctrl+Q", ACTION_QUIT}, {"Ctrl+T", ACTION_TRACE}
    };
#ifdef CXDEBUGGER_GTK_COLORS
    if (backend == XXWIDGETS_BACKEND_NATIVE) {
        cx_debugger_defaults_load(&ui.launch_defaults);
        ui.project = ui.launch_defaults.project;
    }
#endif
    cxdebugger_trace_defaults(&ui.trace_settings);
    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout, argv[0]);
            if (backend == XXWIDGETS_BACKEND_TUI)
                puts("Terminal size: at least 69 columns by 24 rows. F1 Help, Ctrl+K Commands.");
            return 0;
        }
        if (!strcmp(argv[i], "--native") || !strcmp(argv[i], "--emul")) {
            if (emulate >= 0) goto invalid;
            emulate = !strcmp(argv[i], "--emul");
        }
#ifdef __linux__
        else if (!strcmp(argv[i], "--auto-pages")) pages_set = ui.project.auto_pages = 1;
#endif
        else if ((!strcmp(argv[i], "--stop") || !strcmp(argv[i], "--break")) && i + 1 < argc) {
            if (stop_set) goto invalid;
            stop_set = 1;
            const char *stop = argv[++i];
            if (!strcmp(stop, "entry")) ui.project.breakpoint = XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT;
            else if (!strcmp(stop, "start") || !strcmp(stop, "creation")) ui.project.breakpoint = XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION;
            else if (!strcmp(stop, "none")) ui.project.breakpoint = XXWIDGETS_DEBUGGER_BREAK_NONE;
            else goto invalid;
        } else if (!strcmp(argv[i], "--cwd") && i + 1 < argc) ui.working_directory = argv[++i];
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) format = argv[++i];
        else if (!strcmp(argv[i], "--attach") && i + 1 < argc) {
            if (attach_pid || !parse_number(argv[++i], &attach_pid) || !attach_pid) goto invalid;
        } else if (!strcmp(argv[i], "--")) {
            if (++i >= argc) goto invalid;
            program = i;
            break;
        } else if (argv[i][0] != '-') {
            program = i;
            break;
        }
#ifdef __APPLE__
        else if (!strncmp(argv[i], "-psn_", 5))
            continue;
#endif
        else goto invalid;
    }
    if (emulate < 0) emulate = attach_pid ? 0 : ui.project.emulate;
    if ((pages_set && (emulate || attach_pid)) || (stop_set && attach_pid)) goto invalid;
    if (!emulate && ui.project.breakpoint_type == XXWIDGETS_DEBUGGER_BREAKPOINT_HIDDEN)
        ui.project.breakpoint_type = XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE;
    {
        xxdebug_format parsed;
        if (!parse_format(format, &parsed) || (!emulate && parsed != XXDEBUG_FORMAT_AUTO) ||
            (attach_pid && (program || emulate || ui.working_directory || parsed != XXDEBUG_FORMAT_AUTO)))
            goto invalid;
    }
    if (program) {
        path = argv[program];
#ifdef CXDEBUGGER_GTK_COLORS
        /* A saved directory must never redirect a relative command-line target. */
        char resolved[PATH_MAX];
        if (!ui.working_directory && ui.project.working_directory[0] && path[0] != '/') {
            if (!realpath(path, resolved) || strlen(resolved) >= sizeof(ui.project.program)) goto invalid;
            strcpy(ui.project.program, resolved);
            path = ui.project.program;
        }
#endif
        ui.initial_argv = (const char *const *)(argv + program);
        ui.initial_argc = argc - program;
    }
    if (ui.working_directory) {
        if (strlen(ui.working_directory) >= sizeof(ui.project.working_directory)) goto invalid;
        strcpy(ui.project.working_directory, ui.working_directory);
    }
    if (attach_pid) snprintf(pid_text, sizeof(pid_text), "%" PRIu64, attach_pid);
    if (backend == XXWIDGETS_BACKEND_TUI) {
        (void)terminal_size(&width, &height);
        if (width < 67 || height < minimum_rows(&ui)) {
            fprintf(stderr, "CXDebuggerTUI needs at least 69 columns by 24 rows. Current size: %dx%d.\n", width + 2, height + 2);
            return 1;
        }
        ui.terminal_width = width;
        ui.terminal_height = height;
    }
    if (xxwidgets_app_create(&config, &ui.app) != XXWIDGETS_OK) {
        fputs("Cannot initialize the widget backend.\n", stderr);
        return 1;
    }
    if (xxwidgets_widget_create(ui.app, NULL, XXWIDGETS_WINDOW, backend == XXWIDGETS_BACKEND_TUI ? "CXDebugger TUI" : "CXDebugger", (xxwidgets_rect){0, 0, width, height},
                                &ui.window) != XXWIDGETS_OK)
        goto done;
    if (backend == XXWIDGETS_BACKEND_NATIVE) {
#ifdef CXDEBUGGER_GTK_COLORS
        cxdebugger_general_load(ui.app, ui.window);
        if (!cx_keys_load(ui.window)) goto done;
#endif
        if (xxwidgets_recent_files_create(0, &ui.recent) != XXWIDGETS_OK) goto done;
        if (xxwidgets_recent_files_default_path("CXDebugger", ui.recent_path, sizeof(ui.recent_path)) == XXWIDGETS_OK) {
            if (xxwidgets_recent_files_load(ui.recent, ui.recent_path) != XXWIDGETS_OK)
                diagnostic(&ui, "Could not read Recent Files.");
        } else ui.recent_path[0] = 0;
        if (update_menu(&ui, 1, 0, 0) != XXWIDGETS_OK) goto done;
        ui.has_menu = 1;

    }
    if (!widget(&ui, XXWIDGETS_LABEL, "Path:", 1, 1, 6)) goto done;
    ui.path = widget(&ui, XXWIDGETS_EDIT, path, 7, 1, width - 30);
    ui.browse = widget(&ui, XXWIDGETS_BUTTON, "Open...", width - 22, 1, 10);
    ui.launch = widget(&ui, XXWIDGETS_BUTTON, "Launch", width - 11, 1, 10);
    if (!widget(&ui, XXWIDGETS_LABEL, "PID:", 1, 2, 5)) goto done;
    ui.pid = widget(&ui, XXWIDGETS_EDIT, pid_text, 7, 2, 12);
    ui.attach = widget(&ui, XXWIDGETS_BUTTON, "Attach", 20, 2, 9);
    ui.emulate = widget(&ui, XXWIDGETS_CHECKBOX, "Emulator", 30, 2, 14);
    if (!widget(&ui, XXWIDGETS_LABEL, "Format:", 44, 2, 9)) goto done;
    ui.format = widget(&ui, XXWIDGETS_EDIT, format, 53, 2, 13);
    ui.run = widget(&ui, XXWIDGETS_BUTTON, "Run", 1, 3, 7);
    ui.pass = widget(&ui, XXWIDGETS_BUTTON, "Pass", 9, 3, 7);
    ui.step = widget(&ui, XXWIDGETS_BUTTON, "Step", 17, 3, 7);
    ui.pause = widget(&ui, XXWIDGETS_BUTTON, "Pause", 25, 3, 8);
    ui.end = widget(&ui, XXWIDGETS_BUTTON, "End", 34, 3, 8);
    ui.bp_address = widget(&ui, XXWIDGETS_EDIT, "", 44, 3, 14);
    ui.breakpoint = widget(&ui, XXWIDGETS_BUTTON, "BP", 59, 3, 7);
    ui.panes[0] = widget(&ui, XXWIDGETS_CHECKBOX, "Disasm", 1, 4, 13);
    ui.panes[1] = widget(&ui, XXWIDGETS_CHECKBOX, "Registers", 15, 4, 16);
    ui.panes[2] = widget(&ui, XXWIDGETS_CHECKBOX, "Hex", 32, 4, 10);
    ui.panes[3] = widget(&ui, XXWIDGETS_CHECKBOX, "Stack", 43, 4, 13);
    ui.trace = widget(&ui, XXWIDGETS_BUTTON, "Trace", 57, 4, 9);
    if (!widget(&ui, XXWIDGETS_LABEL, "BP type:", 1, 7, 8)) goto done;
    ui.bp_type = widget(&ui, XXWIDGETS_COMBOBOX, "", 10, 7, 14);
    if (!widget(&ui, XXWIDGETS_LABEL, "Access:", 25, 7, 8) || !widget(&ui, XXWIDGETS_LABEL, "Size:", 52, 7, 6)) goto done;
    ui.bp_access = widget(&ui, XXWIDGETS_COMBOBOX, "", 33, 7, 18);
    ui.bp_size = widget(&ui, XXWIDGETS_COMBOBOX, "", 58, 7, 8);
    if (!widget(&ui, XXWIDGETS_LABEL, "Repeat:", 1, 8, 8) || !widget(&ui, XXWIDGETS_LABEL, "Count:", 26, 8, 7) || !widget(&ui, XXWIDGETS_LABEL, "Opcode:", 39, 8, 8))
        goto done;
    ui.bp_repeat = widget(&ui, XXWIDGETS_COMBOBOX, "", 10, 8, 16);
    ui.bp_count = widget(&ui, XXWIDGETS_EDIT, "1", 33, 8, 6);
    ui.bp_opcode = widget(&ui, XXWIDGETS_COMBOBOX, "", 47, 8, 19);
    ui.status = widget(&ui, XXWIDGETS_LABEL, "", 1, 5, width - 2);
    ui.output = widget(&ui, XXWIDGETS_LABEL, "Program output:", 1, 6, width - 2);
    if (!ui.path || !ui.browse || !ui.launch || !ui.pid || !ui.attach || !ui.emulate || !ui.format || !ui.run || !ui.pass || !ui.step || !ui.trace || !ui.pause ||
        !ui.end || !ui.bp_address || !ui.bp_type || !ui.bp_access || !ui.bp_size || !ui.bp_repeat || !ui.bp_count || !ui.bp_opcode || !ui.breakpoint || !ui.status ||
        !ui.output)
        goto done;
    if (breakpoint_choices(&ui, 1) != XXWIDGETS_OK) goto done;
    if (repeat_choices(&ui, XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS) != XXWIDGETS_OK) goto done;
    for (i = 0; i < 4; ++i)
        if (!ui.panes[i] || xxwidgets_widget_set_value(ui.panes[i], 1) != XXWIDGETS_OK) goto done;
    /* Controls precede the debugger panes, which manage their own visibility. */
    if (backend == XXWIDGETS_BACKEND_TUI) ui.tui_control_count = xxwidgets_widget_child_count(ui.window);
    if (xxwidgets_widget_set_value(ui.emulate, emulate) != XXWIDGETS_OK ||
        xxwidgets_debugger_create(ui.window, (xxwidgets_rect){1, 9, width - 2, height - 9}, &ui.view) != XXWIDGETS_OK ||
        xxwidgets_window_set_minimum_size(ui.window, 67, minimum_rows(&ui)) != XXWIDGETS_OK)
        goto done;
#ifdef CXDEBUGGER_GTK_COLORS
    if (!ui.has_menu)
#endif
    {
        if (xxwidgets_window_set_shortcuts(ui.window, shortcuts, sizeof(shortcuts) / sizeof(shortcuts[0])) != XXWIDGETS_OK) goto done;
        if (backend == XXWIDGETS_BACKEND_TUI && xxwidgets_app_set_modal_cancel_shortcut(ui.app, "Ctrl+Q", tui_quit_after_dialog, &ui) != XXWIDGETS_OK)
            goto done;
    }
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui.has_menu) {
        if (load_panes(&ui, &initial_layout) != XXWIDGETS_OK) goto done;
        cx_keys_connect(ui.window, ui.view);
        xxwidgets_debugger_set_register_string_query(ui.view, register_string, &ui);
        xxwidgets_debugger_set_stack_string_query(ui.view, stack_string, &ui);
#ifdef __linux__
        xxwidgets_debugger_set_row_query(ui.view, row_action_available, &ui);
#ifdef CXDEBUGGER_SYMBOLS
        xxwidgets_debugger_set_bookmark_query(ui.view, bookmark_available, &ui);
#endif
#endif
        cxdebugger_colors_load(ui.app, ui.window, ui.view, &ui.update.snapshot);
        xxwidgets_hexview_set_tooltip_handler(xxwidgets_debugger_control(ui.view, XXWIDGETS_DEBUGGER_CONTROL_HEX), hex_tooltip, &ui);
        cxdebugger_fonts_load(ui.view);
    }
#endif
    const cx_breakpoint_store *store = NULL;
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui.has_menu) store = &cx_gui_breakpoint_store;
#endif
#ifdef CXDEBUGGER_STORE
    const char *persist = getenv("CXDEBUGGER_PERSIST");
    if (persist && !strcmp(persist, "1")) store = &cx_gui_breakpoint_store;
    if (persist && !strcmp(persist, "0")) store = NULL;
#endif
    if (cxdebugger_worker_create_with_store(&ui.worker, store) != XXWIDGETS_OK) goto done;
#if defined(CXDEBUGGER_GTK_COLORS) && defined(__linux__)
    ui.launch_defaults.worker = ui.worker;
#ifdef CXDEBUGGER_SYMBOLS
    if (ui.has_menu) cxdebugger_worker_symbols(ui.worker, &ui.launch_defaults.symbols, 0);
    else {
        const cx_symbol_options options = {.automatic = 1, .elf = 1, .dwarf = 1, .lines = 1, .offsets = 1, .demangle = 1};
        cxdebugger_worker_symbols(ui.worker, &options, 0);
    }
#endif
    cxdebugger_worker_stop_rules(ui.worker, &ui.launch_defaults.rules);
#endif
    ui.running = 1;
    ui.action = attach_pid ? ACTION_ATTACH : program ? ACTION_LAUNCH : ACTION_NONE;
    while (ui.running) {
        if (follow_terminal_size(&ui) != XXWIDGETS_OK || tick(&ui) != XXWIDGETS_OK || (ui.running && xxwidgets_app_poll(ui.app, 16) != XXWIDGETS_OK)) {
            ui.failed = 1;
            break;
        }
    }
    result = ui.failed ? 1 : 0;
#ifdef CXDEBUGGER_GTK_COLORS
    if (!result && ui.has_menu) save_panes(&ui, initial_layout);
#endif
done:
#ifdef CXDEBUGGER_GTK_COLORS
    if (ui.hex_find) gtk_widget_destroy(ui.hex_find);
#ifdef CXDEBUGGER_SYMBOLS
#ifdef __linux__
    if (ui.bookmark_view) gtk_widget_destroy(ui.bookmark_view);
    cx_marks_clear(&ui.marks);
#endif
    if (ui.process_info) gtk_widget_destroy(ui.process_info);
    if (ui.memory_map) gtk_widget_destroy(ui.memory_map);
    if (ui.threads) gtk_widget_destroy(ui.threads);
    if (ui.call_stack) gtk_widget_destroy(ui.call_stack);
#endif
    if (ui.log) gtk_widget_destroy(ui.log);
    if (ui.breakpoints) gtk_widget_destroy(ui.breakpoints);
    if (ui.modules) gtk_widget_destroy(ui.modules);
#endif
    if (ui.view && xxwidgets_debugger_destroy(ui.view) != XXWIDGETS_OK) result = 1;
    cxdebugger_worker_destroy(ui.worker);
    xxwidgets_recent_files_destroy(ui.recent);
    if (ui.app && xxwidgets_app_destroy(ui.app) != XXWIDGETS_OK) result = 1;
    return result;
invalid:
    usage(stderr, argv[0]);
    return 1;
}
