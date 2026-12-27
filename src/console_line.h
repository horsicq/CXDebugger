/* SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_CONSOLE_LINE_H
#define CXDEBUGGER_CONSOLE_LINE_H
#include <signal.h>
#include <stddef.h>

int cx_console_interactive(void);
char *cx_console_line(const char *prompt, char *line, size_t capacity, volatile sig_atomic_t *interrupted);
#endif
