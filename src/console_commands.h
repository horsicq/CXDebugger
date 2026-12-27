/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CONSOLE_COMMANDS_H
#define CXDEBUGGER_CONSOLE_COMMANDS_H
#include <stddef.h>

/* Canonical spellings for discovery and completion. Short aliases remain
 * valid but should not prevent a unique Tab completion. */
static const char *const cx_console_commands[] = {
    "attach", "backends", "bp", "break", "break-support", "breakinfo", "breaks", "capabilities",
    "condition", "continue", "cpu", "delete", "detach", "disable", "disasm", "dump", "enable", "end", "fill", "find", "formats", "frames",
    "hbreak", "help", "hiddenbreak", "input", "inputhex", "inspect", "kill", "load", "logpoint",
#ifdef __linux__
    "maps", "mark", "process",
#endif
    "memory", "open", "pass", "pause", "probe", "processes", "project",
    "quit", "reg", "regs", "restart", "run", "setreg", "stack", "start", "status", "step",
    "stop", "sw-opcodes", "symbol", "tbreak", "thread", "threads", "trace", "trace-settings",
    "trace-stop", "until", "watch", "write", NULL
};
static const char *const cx_console_topics[] = {
    "all", "breakpoints", "cpu", "formats", "memory", "project", "registers", "session", "threads", "trace",
#ifdef __linux__
    "bookmarks",
#endif
    NULL};
#endif
