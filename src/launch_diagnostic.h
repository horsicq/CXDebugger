/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_LAUNCH_DIAGNOSTIC_H
#define CXDEBUGGER_LAUNCH_DIAGNOSTIC_H

#include <xxwidgets/xxwidgets_debugger_xxdebug.h>
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include <xxwidgets/debugger/xxwidgets_debugger_project_dialog.h>
#include <stdio.h>
#include <string.h>

/* Keep the loader's error. A header probe can explain a missing CPU but
 * cannot verify the entire executable or a different forced format. */
static inline void cx_emulator_launch_hint(const xxdebug_launch_options *options, xxdebug_status status,
                                           char *text, size_t capacity)
{
    xxwidgets_debugger_project_info info;
    if (status != XXDEBUG_E_BAD_IMAGE && status != XXDEBUG_E_INVALID_ARGUMENT && status != XXDEBUG_E_UNSUPPORTED) return;
    /* Headerless COM files have no CPU marker. A forced interpretation
     * may be unavailable even though a different one can run. */
    const char *disabled = NULL;
    if (options->format == XXDEBUG_FORMAT_COM && !xxdebug_emulator_supports_target(options->format, XXDEBUG_MODE_X86_16))
        disabled = "DOS COM";
    if (options->format == XXDEBUG_FORMAT_CPM_Z80 && !xxdebug_emulator_supports_target(options->format, XXDEBUG_MODE_Z80))
        disabled = "CP/M Z80";
    if (options->format == XXDEBUG_FORMAT_CPM_8080 && !xxdebug_emulator_supports_target(options->format, XXDEBUG_MODE_8080))
        disabled = "CP/M 8080";
    static const struct {
        const char *name;
        xxdebug_mode mode;
    } macho[] = {
        {"macho-i386", XXDEBUG_MODE_X86_32}, {"macho-arm", XXDEBUG_MODE_ARM_A32}, {"macho-x64", XXDEBUG_MODE_X86_64},
        {"macho-arm64", XXDEBUG_MODE_ARM64}, {"macho-arm64e", XXDEBUG_MODE_ARM64E}
    };
    if (options->format >= XXDEBUG_FORMAT_MACHO_I386 && options->format <= XXDEBUG_FORMAT_MACHO_ARM64E) {
        size_t index = options->format - XXDEBUG_FORMAT_MACHO_I386;
        if (!xxdebug_emulator_supports_target(options->format, macho[index].mode)) disabled = macho[index].name;
    }
    if (disabled) {
        size_t used = strlen(text);
        if (used < capacity) snprintf(text + used, capacity - used, "%s%s emulation is disabled in this build.", used ? " " : "", disabled);
        return;
    }
    if (xxwidgets_debugger_xxdebug_probe_project(options->path, &info, NULL) != XXWIDGETS_OK) return;
    xxdebug_format format = options->format == XXDEBUG_FORMAT_AUTO ? (xxdebug_format)info.format : options->format;
    if (status == XXDEBUG_E_INVALID_ARGUMENT) {
        char reason[160] = {0};
        if (format == XXDEBUG_FORMAT_OS2_LX)
            xxwidgets_debugger_os2_arguments(options->path, options->argc, options->argv, reason, sizeof(reason));
        else if (format == XXDEBUG_FORMAT_COM || format == XXDEBUG_FORMAT_MZ || format == XXDEBUG_FORMAT_DOS_EXE || format == XXDEBUG_FORMAT_WINDOWS_NE)
            xxwidgets_debugger_psp_arguments(format == XXDEBUG_FORMAT_WINDOWS_NE, options->argc, options->argv, reason, sizeof(reason));
        if (reason[0]) {
            size_t used = strlen(text);
            if (used < capacity) snprintf(text + used, capacity - used, "%s%s", used ? " " : "", reason);
            return;
        }
    }
    /* A valid universal table may contain a preferred slice without a
     * runnable entry. Keep the loader error and offer a concrete alternative. */
    if ((format == XXDEBUG_FORMAT_MACHO32 || format == XXDEBUG_FORMAT_MACHO64) &&
        !(info.backends & XXWIDGETS_DEBUGGER_PROJECT_EMULATOR) &&
        (info.backends & XXWIDGETS_DEBUGGER_PROJECT_MACHO_MASK)) {
        for (size_t i = sizeof(macho) / sizeof(macho[0]); i > 0; --i) {
            if (!(info.backends & (XXWIDGETS_DEBUGGER_PROJECT_MACHO_FIRST << (i - 1)))) continue;
            size_t used = strlen(text);
            if (used < capacity)
                snprintf(text + used, capacity - used, "%sTry --format %s for another Mach-O slice. %s",
                         used ? " " : "", macho[i - 1].name, info.message);
            return;
        }
    }
    if (options->format == XXDEBUG_FORMAT_AUTO && info.format == XXWIDGETS_DEBUGGER_FORMAT_S19_6800 && info.backends) {
        size_t used = strlen(text);
        if (used < capacity) snprintf(text + used, capacity - used, "%sS19 has no CPU identifier. Choose --format s19-6800 or --format s19-6809.", used ? " " : "");
        return;
    }
    int cpm = info.cpm_available && (options->format == XXDEBUG_FORMAT_CPM_Z80 || options->format == XXDEBUG_FORMAT_CPM_8080 ||
              (options->format == XXDEBUG_FORMAT_AUTO && info.format == XXWIDGETS_DEBUGGER_FORMAT_CPM_Z80));
    if (cpm || (status == XXDEBUG_E_INVALID_ARGUMENT && info.format == XXWIDGETS_DEBUGGER_FORMAT_ATARI_PRG &&
                (options->format == XXDEBUG_FORMAT_AUTO || options->format == XXDEBUG_FORMAT_ATARI_PRG))) {
        size_t bytes = xxwidgets_debugger_argument_bytes(options->argc, options->argv);
        size_t used = strlen(text);
        if (bytes > 126 && bytes != SIZE_MAX && used < capacity)
            snprintf(text + used, capacity - used, "%s%s arguments use %zu bytes. The limit is 126 bytes including spaces.",
                     used ? " " : "", cpm ? "CP/M" : "Atari ST", bytes);
        return;
    }
    if ((info.backends & XXWIDGETS_DEBUGGER_PROJECT_CBM_ALTERNATE) &&
        (options->format == XXDEBUG_FORMAT_AUTO || options->format == XXDEBUG_FORMAT_ATARI_PRG)) {
        size_t used = strlen(text);
        if (used < capacity) snprintf(text + used, capacity - used, "%s%s%sIf this is MOS 6502 code at 0x1A60, use --format cbm-prg.",
                                      used ? " " : "", info.message, info.message[0] ? " " : "");
        return;
    }
    if (info.backends || !info.format || !info.target[0] || !info.message[0]) return;
    if (options->format != XXDEBUG_FORMAT_AUTO && options->format != (xxdebug_format)info.format &&
        !(options->format == XXDEBUG_FORMAT_S19_6809 && info.format == XXDEBUG_FORMAT_S19_6800)) return;
    const char *alternative = info.dos_exe_available ? " Use --format dos-exe for the DOS stub only." : "";
    char hint[sizeof(info.target) + sizeof(info.message) + 64];
    size_t used = strlen(text);
    snprintf(hint, sizeof(hint), "%s%s: %s%s", used ? " " : "", info.target, info.message, alternative);
    if (used + strlen(hint) < capacity) memcpy(text + used, hint, strlen(hint) + 1);
}

#endif
