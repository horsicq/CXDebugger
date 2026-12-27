/* SPDX-License-Identifier: MIT */
#include "console_line.h"
#include "console_commands.h"
#include "console_formats.h"

#include <errno.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifdef CXDEBUGGER_EDIT_HEADER
#include <editline/readline.h>
#else
/* Linux runtime-only installations of libedit.so.2 provide the same
 * readline compatibility ABI without installing the development header. */
extern char *readline(const char *);
extern int rl_initialize(void);
extern int rl_catch_signals, rl_attempted_completion_over;
extern const char *rl_readline_name;
extern char *rl_line_buffer;
extern char **(*rl_attempted_completion_function)(const char *, int, int);
extern char **rl_completion_matches(const char *, char *(*)(const char *, int));
extern int add_history(const char *);
extern void stifle_history(int);
extern void clear_history(void);
#endif

static const char *const project[] = {"args", "auto-pages", "backend", "break", "cwd", "format", "program", NULL};
static const char *const marks[] = {"add", "delete", "disasm", "hex", "list", "rename", NULL};
static const char *const *choices;

static char *candidate(const char *text, int state)
{
    static size_t index;
    if (!state) index = 0;
    while (choices[index]) {
        const char *word = choices[index++];
        if (!strncmp(word, text, strlen(text))) return strdup(word);
    }
    return NULL;
}

static const char *const *completion_list(const char *line, size_t start)
{
    static const char *const backend[] = {"native", "emul", NULL};
    static const char *const initial[] = {"entry", "none", "creation", NULL};
    static const char *const formats[] = {"auto", "com", "mz", "pe32", "pe64", "elf32", "elf64", "macho32", "macho64", "hunk", "lx", "ne", "dos-exe", "prg", "cpm-z80", "cpm-8080", "cbm-prg", "s19-6800", "s19-6809", "dex", "apk", "cil", "macho-i386", "macho-arm", "macho-x64", "macho-arm64", "macho-arm64e", NULL};
    static const char *const toggle[] = {"on", "off", NULL};
    static const char *const all[] = {"all", "details", "frame", "view", NULL};

    /* Only offer keywords following complete, unquoted tokens. Never
     * interpret a path, input string or project argument as a command. */
    char args[4][32];
    size_t count = 0;
    for (size_t i = 0; i < start;) {
        if (line[i] == ' ' || line[i] == '\t') {
            ++i;
            continue;
        }
        size_t n = strcspn(line + i, " \t\"'\\");
        if (!n || i + n >= start || n >= sizeof(args[0]) || count == 4) return NULL;
        memcpy(args[count], line + i, n);
        args[count++][n] = '\0';
        i += n;
    }
    if (!count) return cx_console_commands;
    if (!strcmp(args[0], "frames")) {
        static const char *const option[] = {"--filter", NULL};
        return count == 1 || (count == 2 && strcmp(args[1], "--filter")) ? option : NULL;
    }
    if (!strcmp(args[0], "stack")) {
        static const char *const option[] = {"--symbols", NULL};
        if (count == 1 && line[start] == '-') return option;
        return count < 4 || !strcmp(args[1], "--symbols") ? cx_number_formats : NULL;
    }
    if (count > 3) return NULL;
    if (count == 3 && !strcmp(args[0], "regs") && !strcmp(args[1], "frame")) return cx_number_formats;
    if (count == 1) {
        if (!strcmp(args[0], "help") || !strcmp(args[0], "?") || !strcmp(args[0], ".help") || !strcmp(args[0], ".hh")) return cx_console_topics;
        if (!strcmp(args[0], "project")) return project;
        if (!strcmp(args[0], "mark")) return marks;
        if (!strcmp(args[0], "regs")) return all;
    } else if (count == 2) {
        if (!strcmp(args[0], "reg") || (!strcmp(args[0], "regs") && !strcmp(args[1], "all"))) return cx_number_formats;
        if (!strcmp(args[0], "project")) {
            if (!strcmp(args[1], "backend")) return backend;
            if (!strcmp(args[1], "format")) return formats;
            if (!strcmp(args[1], "break")) return initial;
            if (!strcmp(args[1], "auto-pages")) return toggle;
        }
    }
    return NULL;
}

static char **complete(const char *text, int start, int end)
{
    (void)end;
    rl_attempted_completion_over = 1;
    if (!rl_line_buffer || start < 0 || (size_t)start > strlen(rl_line_buffer)) return NULL;
    choices = completion_list(rl_line_buffer, (size_t)start);
    if (!choices) return NULL;
    return rl_completion_matches(text, candidate);
}

static locale_t utf8;

static void finish_editor(void)
{
    clear_history();
    freelocale(utf8);
}

int cx_console_interactive(void)
{
    const char *term = getenv("TERM");
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || !term || !*term || !strcmp(term, "dumb")) return 0;
    /* Fall back to byte-preserving stdio if a UTF-8 locale is unavailable. */
    if (!utf8) utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    return utf8 != (locale_t)0;
}

char *cx_console_line(const char *prompt, char *line, size_t capacity, volatile sig_atomic_t *interrupted)
{
    /* libedit decodes multibyte input using LC_CTYPE. Keep debugger
     * parsing and the target environment independent of the editor. */
    locale_t previous = uselocale(utf8);
    static int initialized;
    if (!initialized) {
        rl_readline_name = "CXDebugger";
        rl_initialize();
        rl_catch_signals = 0;
        rl_attempted_completion_function = complete;
        stifle_history(100);
        atexit(finish_editor);
        initialized = 1;
    }
    /* SIGINT may have stopped the target before the execution poll saw
     * it. Only an interrupt received at this prompt cancels this line. */
    *interrupted = 0;
    errno = 0;
    char *text = readline(prompt);
    int read_error = errno;
    uselocale(previous);
    errno = read_error;
    if (*interrupted) {
        free(text);
        errno = EINTR;
        return NULL;
    }
    if (!text) return NULL;
    size_t n = strlen(text);
    if (n + 2 > capacity) {
        free(text);
        errno = E2BIG;
        return NULL;
    }
    /* A leading space suppresses recall. Never recall raw target input. */
    size_t verb = strcspn(text, " \t");
    if (verb && !(verb == 5 && !strncasecmp(text, "input", verb)) &&
        !(verb == 8 && !strncasecmp(text, "inputhex", verb)))
        add_history(text);
    memcpy(line, text, n);
    line[n] = '\n';
    line[n + 1] = 0;
    free(text);
    return line;
}
