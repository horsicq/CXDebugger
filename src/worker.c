/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "worker.h"
#ifdef __linux__
#include "linux_maps.h"
#endif
#include <cdisasm/cdisasm.h>
#include "trace_writer.h"
#include <xxwidgets/xxwidgets_debugger_xxdebug.h>
#include "launch_diagnostic.h"
#include "event_address.h"
#include "watch_access.h"
#include <xxwidgets/debugger/xxwidgets_debugger_arguments.h>
#include <xxfclib/threads/xx_threads.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#define COMMAND_CAPACITY 16u
#define ARGUMENT_BYTES_LIMIT (1024u * 1024u)

typedef struct prepared_target {
    xxdebug *debugger;
    int output_fd;
    char diagnostic[320];
} prepared_target;

typedef struct owned_command {
    cxdebugger_worker_command command;
    uint64_t id;
    char **argv;
    int prepared;
    prepared_target target;
} owned_command;

struct cxdebugger_worker {
    xx_thread_t *thread;
    xx_mutex_t *mutex;
    xx_semaphore_t *wake;
    owned_command *queue[COMMAND_CAPACITY];
    size_t head, count;
    uint64_t next_command, delivered_sequence;
    int force_stop, quitting, busy, bootstrapping;
    cxdebugger_worker_update published;
#ifdef CXDEBUGGER_SYMBOLS
    cx_breakpoint_row *breakpoint_rows;
    size_t breakpoint_rows_count;
    cx_symbol_list *published_symbols;
    cx_symbol_options requested_symbols;
    int symbols_pending, manual_load;
#endif
#ifdef __linux__
    cx_stop_rules rules;
#endif

    /* Everything below is exclusively owned by the dedicated worker. */
    cxdebugger_worker_update current;
#ifdef CXDEBUGGER_SYMBOLS
    struct {
        uint64_t pc, sp;
    } calls[CX_CONTEXT_LIMIT - 1];
    size_t call_count;
    uint64_t call_tid;
    unsigned call_link, call_thumb;
    cx_symbols symbols;
    char guest_file[sizeof(((cx_location_detail *)0)->module)];
    char guest_label[CX_COMMENT_SIZE];
    cx_symbol_list *pending_list;
    cx_module_row *modules;
    size_t module_count;
#endif
    xxdebug *debugger;
    xxwidgets_debugger_xxdebug *adapter;
    const xxwidgets_debugger_session *session;
    uint64_t selected_tid;
    uint64_t destination, destination_sp;
    int destination_depth_only;
    unsigned steps_left;
    xxwidgets_debugger_initial_breakpoint initial_breakpoint;
#ifdef __linux__
    unsigned events;
    uint64_t ignored_tid, ignored_pc;
    unsigned ignored_signal, ignored_count;
#endif
    int emulate, run_intent, step_intent, initial_stop_pending;
    char guest_path[sizeof(((xxwidgets_debugger_project_settings *)0)->program)];
    xxwidgets_debugger_project_format guest_format;
    const cx_breakpoint_store *store;
    void *store_session;
    int restore_engine, restore_pending, track_modules;
    cxdebugger_step_view keep_step_views;
    enum { REFRESH_NONE, REFRESH_STOP, REFRESH_THREAD, REFRESH_BREAKPOINTS } refresh;
    int quit_after_end, dirty, preview_strings;
    size_t output_size;
    int output_fd;
    cxdebugger_trace_writer trace_writer;
    int trace_pending, trace_cancel, pending_trace_interrupt;
    unsigned end_interrupt_waits;
};

#ifdef __linux__
void cxdebugger_worker_stop_rules(cxdebugger_worker *worker, const cx_stop_rules *rules)
{
    xx_mutex_lock(worker->mutex);
    worker->rules = *rules;
    xx_mutex_unlock(worker->mutex);
}

void cx_signal_name(unsigned number, char name[32])
{
#define SIGNAL_NAME(sig) case sig: strcpy(name, #sig); return
    switch (number) {
        SIGNAL_NAME(SIGHUP); SIGNAL_NAME(SIGINT); SIGNAL_NAME(SIGQUIT); SIGNAL_NAME(SIGILL);
        SIGNAL_NAME(SIGTRAP); SIGNAL_NAME(SIGABRT); SIGNAL_NAME(SIGBUS); SIGNAL_NAME(SIGFPE);
        SIGNAL_NAME(SIGKILL); SIGNAL_NAME(SIGUSR1); SIGNAL_NAME(SIGSEGV); SIGNAL_NAME(SIGUSR2);
        SIGNAL_NAME(SIGPIPE); SIGNAL_NAME(SIGALRM); SIGNAL_NAME(SIGTERM); SIGNAL_NAME(SIGCHLD);
        SIGNAL_NAME(SIGCONT); SIGNAL_NAME(SIGSTOP); SIGNAL_NAME(SIGTSTP); SIGNAL_NAME(SIGTTIN);
        SIGNAL_NAME(SIGTTOU); SIGNAL_NAME(SIGURG); SIGNAL_NAME(SIGXCPU); SIGNAL_NAME(SIGXFSZ);
        SIGNAL_NAME(SIGVTALRM); SIGNAL_NAME(SIGPROF); SIGNAL_NAME(SIGWINCH); SIGNAL_NAME(SIGIO);
        SIGNAL_NAME(SIGSYS);
#ifdef SIGSTKFLT
        SIGNAL_NAME(SIGSTKFLT);
#endif
#ifdef SIGPWR
        SIGNAL_NAME(SIGPWR);
#endif
#ifdef SIGEMT
        SIGNAL_NAME(SIGEMT);
#endif
    }
#undef SIGNAL_NAME
    if (number == (unsigned)SIGRTMIN) strcpy(name, "SIGRTMIN");
    else if (number == (unsigned)SIGRTMAX) strcpy(name, "SIGRTMAX");
    else if (number > (unsigned)SIGRTMIN) snprintf(name, 32, "SIGRTMIN+%u", number - SIGRTMIN);
    else snprintf(name, 32, "SIG%u", number);
}

/* Never turn a requested pause, single step or instruction trace into free running. */
static int signal_action(cxdebugger_worker *worker, const xxwidgets_debugger_session_event *event)
{
    unsigned sig = event->exception_os_code;
    if (worker->ignored_signal != sig || worker->ignored_pc != event->address || worker->ignored_tid != event->tid)
        worker->ignored_count = 0;
    if (worker->emulate || !worker->run_intent || worker->current.ending || worker->current.tracing ||
        event->backend_kind != XXDEBUG_EVENT_EXCEPTION || event->kind != XXWIDGETS_DEBUGGER_EVENT_STOPPED ||
        !sig || sig == SIGKILL || sig >= sizeof(worker->rules.action)) return CX_SIGNAL_STOP;
    xx_mutex_lock(worker->mutex);
    int action = worker->rules.action[sig];
    xx_mutex_unlock(worker->mutex);
    /* Suppressing a synchronous fault retries the same instruction. Bound
     * consecutive retries so an invalid instruction cannot spin forever. */
    if (action == CX_SIGNAL_IGNORE && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
        worker->ignored_signal = sig;
        worker->ignored_pc = event->address;
        worker->ignored_tid = event->tid;
        if (++worker->ignored_count > 8) return CX_SIGNAL_STOP;
    } else worker->ignored_count = 0;
    return action;
}
#endif

#ifdef CXDEBUGGER_SYMBOLS
cx_breakpoint_row *cxdebugger_worker_breakpoints(cxdebugger_worker *worker, size_t *count)
{
    xx_mutex_lock(worker->mutex);
    size_t n = worker->breakpoint_rows_count;
    cx_breakpoint_row *rows = n ? malloc(n * sizeof(*rows)) : NULL;
    if (rows) memcpy(rows, worker->breakpoint_rows, n * sizeof(*rows));
    *count = rows ? n : 0;
    xx_mutex_unlock(worker->mutex);
    return rows;
}

cx_symbol_list *cxdebugger_worker_take_symbols(cxdebugger_worker *worker)
{
    xx_mutex_lock(worker->mutex);
    cx_symbol_list *list = worker->published_symbols;
    worker->published_symbols = NULL;
    xx_mutex_unlock(worker->mutex);
    return list;
}

int cxdebugger_worker_has_module(cxdebugger_worker *worker, uint64_t address)
{
    int found = 0;
    xx_mutex_lock(worker->mutex);
    for (size_t i = 0; i < worker->module_count; ++i) {
        const cx_module_row *row = &worker->modules[i];
        if (address >= row->base && address - row->base < row->size) {
            found = 1;
            break;
        }
    }
    xx_mutex_unlock(worker->mutex);
    return found;
}

cx_module_row *cxdebugger_worker_modules(cxdebugger_worker *worker, size_t *count)
{
    xx_mutex_lock(worker->mutex);
    size_t n = worker->module_count;
    cx_module_row *rows = n ? malloc(n * sizeof(*rows)) : NULL;
    if (rows) memcpy(rows, worker->modules, n * sizeof(*rows));
    *count = rows ? n : 0;
    xx_mutex_unlock(worker->mutex);
    return rows;
}

void cxdebugger_worker_symbols(cxdebugger_worker *worker, const cx_symbol_options *options, int manual)
{
    xx_mutex_lock(worker->mutex);
    worker->requested_symbols = *options;
    worker->manual_load = manual;
    worker->symbols_pending = 1;
    xx_mutex_unlock(worker->mutex);
    (void)xx_semaphore_post(worker->wake, 1);
}
#endif

static void message(char *buffer, size_t capacity, const char *text)
{
    size_t i = 0;
    if (!capacity) return;
    while (text && *text && i + 1 < capacity) {
        unsigned char ch = (unsigned char)*text++;
        buffer[i++] = ch >= 32 && ch < 127 ? (char)ch : ' ';
    }
    buffer[i] = 0;
}

static void diagnostic(cxdebugger_worker *worker, const char *text)
{
    message(worker->current.diagnostic, sizeof(worker->current.diagnostic), text);
    worker->dirty = 1;
}

static void backend_error(char *buffer, size_t capacity, const char *operation, xxdebug *debugger, xxdebug_status status)
{
    uint32_t code = status == XXDEBUG_E_OS ? xxdebug_os_error(debugger) : 0;
    const char *detail = code ? xxdebug_os_error_text(debugger) : NULL;
    if (code)
        snprintf(buffer, capacity, "%s: %s (%" PRId32 ", OS %" PRIu32 ")", operation,
                 detail ? detail : xxdebug_status_string(status), status, code);
    else
        snprintf(buffer, capacity, "%s: %s (%" PRId32 ")", operation, xxdebug_status_string(status), status);
}

static void session_error(cxdebugger_worker *worker, xxwidgets_status status)
{
    const char *text = worker->session && worker->session->ops->error_message ? worker->session->ops->error_message(worker->session->context) : NULL;
    diagnostic(worker, text && *text ? text : xxwidgets_status_string(status));
}

static void trace_finish(cxdebugger_worker *worker, const char *reason)
{
    worker->current.tracing = 0;
    worker->trace_pending = worker->trace_cancel = 0;
    worker->run_intent = worker->step_intent = 0;
    message(worker->current.trace_reason, sizeof(worker->current.trace_reason), reason);
    snprintf(worker->current.trace_status, sizeof(worker->current.trace_status), "%s (%" PRIu64 "/%" PRIu64 " instructions)", reason, worker->current.trace_count,
             worker->current.trace_limit);
    char error[256];
    if (cxdebugger_trace_writer_close(&worker->trace_writer, error, sizeof(error)) != XXWIDGETS_OK) {
        diagnostic(worker, error);
        worker->current.trace_reason[0] = 0;
        message(worker->current.trace_status, sizeof(worker->current.trace_status), "Trace file close/flush failed.");
    }
    worker->refresh = REFRESH_STOP;
    worker->dirty = 1;
}

static void trace_reset(cxdebugger_worker *worker)
{
    worker->current.trace_count = worker->current.trace_limit = 0;
    worker->current.trace_status[0] = worker->current.trace_reason[0] = 0;
}

static int trace_prepare_line(cxdebugger_worker *worker)
{
    char error[256];
    xxwidgets_status status = cxdebugger_trace_writer_prepare(&worker->trace_writer, worker->session, worker->selected_tid, error, sizeof(error));
    if (status != XXWIDGETS_OK) {
        diagnostic(worker, error);
        return 0;
    }
    return 1;
}

static void trace_start(cxdebugger_worker *worker, const xxwidgets_debugger_trace_settings *settings)
{
    if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        diagnostic(worker, "Pause the target before tracing.");
        return;
    }
    trace_reset(worker);
    worker->current.trace_limit = settings->instruction_limit;
    /* Validate the entire template against this CPU before creating a file or
     * executing anything. Each following line is captured before its step. */
    char error[256];
    if (cxdebugger_trace_writer_open(&worker->trace_writer, settings, worker->session, worker->selected_tid, error, sizeof(error)) != XXWIDGETS_OK) {
        diagnostic(worker, error);
        trace_finish(worker, "Trace did not start");
        return;
    }
    worker->current.tracing = 1;
    worker->trace_pending = worker->trace_cancel = 0;
    worker->run_intent = worker->step_intent = 0;
    worker->refresh = 0;
    message(worker->current.trace_status, sizeof(worker->current.trace_status), "Tracing...");
    worker->dirty = 1;
}

static void trace_drive(cxdebugger_worker *worker)
{
    xxwidgets_status status;
    if (!worker->current.tracing || worker->trace_pending) return;
    if (worker->trace_cancel) {
        trace_finish(worker, "Trace paused");
        return;
    }
    if (!trace_prepare_line(worker)) {
        trace_finish(worker, "Trace stopped: register/format error");
        return;
    }
    status = xxwidgets_debugger_session_step(worker->session, worker->selected_tid);
    if (status != XXWIDGETS_OK) {
        session_error(worker, status);
        trace_finish(worker, "Trace stopped: step failed");
        return;
    }
    worker->trace_pending = 1;
}

static void trace_event(cxdebugger_worker *worker, const xxwidgets_debugger_session_event *event)
{
    int informational = event->kind == XXWIDGETS_DEBUGGER_EVENT_OUTPUT || event->kind == XXWIDGETS_DEBUGGER_EVENT_OTHER;
    if (informational) {
        /* An exec/image event may itself complete a syscall rather than defer
         * its step outcome. The session interface has no exec-completion bit;
         * stop explicitly instead of silently skipping the new entry point. */
        if (event->backend_kind == XXDEBUG_EVENT_MODULE_LOADED || event->backend_kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
            trace_finish(worker, "Trace stopped: target image changed");
            return;
        }
        /* OUTPUT may precede a deferred step/exit outcome. Reissue the same
         * step without recapturing registers or adding another record. */
        xxwidgets_status status = xxwidgets_debugger_session_step(worker->session, worker->selected_tid);
        if (status != XXWIDGETS_OK) {
            session_error(worker, status);
            trace_finish(worker, "Trace stopped: step failed");
        }
        return;
    }
    if (event->tid) worker->selected_tid = event->tid;
    if (cxdebugger_trace_event_completed(event) && worker->trace_pending) {
        char error[256];
        xxwidgets_status status = cxdebugger_trace_writer_commit(&worker->trace_writer, error, sizeof(error));
        worker->current.trace_count = worker->trace_writer.count;
        if (status != XXWIDGETS_OK) {
            diagnostic(worker, error);
            trace_finish(worker, "Trace stopped: file write failed");
            return;
        }
    }
    worker->trace_pending = 0;
    if (event->kind == XXWIDGETS_DEBUGGER_EVENT_EXITED) trace_finish(worker, "Program exited");
    else if (worker->trace_cancel) trace_finish(worker, "Trace paused");
    else if (worker->current.trace_count >= worker->current.trace_limit) trace_finish(worker, "Trace complete");
    else if (event->backend_kind == XXDEBUG_EVENT_SINGLE_STEP || event->backend_kind == XXDEBUG_EVENT_BREAKPOINT) {
        if (!(worker->current.trace_count % 64)) {
            snprintf(worker->current.trace_status, sizeof(worker->current.trace_status), "Tracing: %" PRIu64 "/%" PRIu64 " instructions", worker->current.trace_count,
                     worker->current.trace_limit);
            worker->dirty = 1;
        }
    } else if (event->backend_kind == XXDEBUG_EVENT_EXCEPTION) {
        diagnostic(worker, "Target exception. Inspect the panes; Pass delivers the exception to the target.");
        trace_finish(worker, "Trace stopped: target exception");
    } else if (event->backend_kind == XXDEBUG_EVENT_INPUT_REQUIRED) {
        diagnostic(worker, "Target requests input; use the console frontend for interactive target input.");
        trace_finish(worker, "Trace stopped: input required");
    } else if (event->backend_kind == XXDEBUG_EVENT_WATCHPOINT) trace_finish(worker, "Trace stopped: watchpoint");
    else if (event->backend_kind == XXDEBUG_EVENT_BREAK_IN) trace_finish(worker, "Trace interrupted");
    else trace_finish(worker, "Trace stopped: debugger event");
}

static void append_output(cxdebugger_worker *worker, const void *data, size_t size)
{
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        char encoded[5];
        size_t count = 1;
        unsigned char ch = bytes[i];
        if (ch >= 32 && ch < 127) encoded[0] = (char)ch;
        else if (ch == '\n' || ch == '\r' || ch == '\t') encoded[0] = ' ';
        else {
            snprintf(encoded, sizeof(encoded), "\\x%02X", (unsigned)ch);
            count = 4;
        }
        if (worker->output_size + count >= sizeof(worker->current.output_text)) {
            size_t discard = worker->output_size + count - sizeof(worker->current.output_text) + 1;
            worker->output_size -= discard;
            memmove(worker->current.output_text, worker->current.output_text + discard, worker->output_size);
        }
        memcpy(worker->current.output_text + worker->output_size, encoded, count);
        worker->output_size += count;
    }
    worker->current.output_text[worker->output_size] = 0;
    if (size) worker->dirty = 1;
}

#ifndef _WIN32
static int private_descriptor(int fd)
{
    if (fd < 0) return -1;
    if (fd < 3) {
        int replacement = fcntl(fd, F_DUPFD, 3);
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        fd = replacement;
    }
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }
    return fd;
}

static xxdebug_status captured_launch(prepared_target *target, xxdebug_launch_options *options)
{
    int pipes[2] = {-1, -1}, nullfd = -1, error = 0;
    xxdebug_status status = XXDEBUG_E_IO;
    if (pipe(pipes) != 0) {
        error = errno;
        goto done;
    }
    pipes[0] = private_descriptor(pipes[0]);
    if (pipes[0] < 0) {
        error = errno;
        goto done;
    }
    pipes[1] = private_descriptor(pipes[1]);
    if (pipes[1] < 0) {
        error = errno;
        goto done;
    }
    if (fcntl(pipes[0], F_SETFL, O_NONBLOCK) < 0) {
        error = errno;
        goto done;
    }
    nullfd = private_descriptor(open("/dev/null", O_RDONLY));
    if (nullfd < 0) {
        error = errno;
        goto done;
    }
    options->flags |= XXDEBUG_LAUNCH_REDIRECT_STDIO;
    options->stdin_fd = nullfd;
    options->stdout_fd = options->stderr_fd = pipes[1];
    status = xxdebug_launch(target->debugger, options);
done:
    if (nullfd >= 0) close(nullfd);
    if (pipes[1] >= 0) close(pipes[1]);
    if (status == XXDEBUG_OK) target->output_fd = pipes[0];
    else if (pipes[0] >= 0) close(pipes[0]);
    if (error) snprintf(target->diagnostic, sizeof(target->diagnostic), "Cannot capture target output: %s", strerror(error));
    return status;
}
#endif

static void read_output(cxdebugger_worker *worker)
{
#ifndef _WIN32
    unsigned char data[4096];
    /* Bound each drain so a verbose target cannot starve control commands. */
    for (unsigned i = 0; worker->output_fd >= 0 && i < 4; ++i) {
        ssize_t count = read(worker->output_fd, data, sizeof(data));
        if (count > 0) append_output(worker, data, (size_t)count);
        else if (!count) {
            close(worker->output_fd);
            worker->output_fd = -1;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
        else {
            diagnostic(worker, "Cannot read captured target output.");
            close(worker->output_fd);
            worker->output_fd = -1;
        }
    }
#else
    (void)worker;
#endif
}

static void open_target(const owned_command *owned, prepared_target *target, xxdebug *reuse)
{
    const cxdebugger_worker_command *command = &owned->command;
    int attach = command->kind == CXDEBUGGER_COMMAND_ATTACH;
    int emulate = !attach && command->project.emulate;
    int kvm = emulate && command->project.emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM;
    const xxdebug_backend *backend = kvm ? xxdebug_backend_kvm() : emulate ? xxdebug_backend_emul() : xxdebug_backend_native();
    xxdebug_launch_options options = {0};
    char **parsed_argv = NULL;
    int parsed_argc = 0;
    xxdebug_status status;
    memset(target, 0, sizeof(*target));
    target->output_fd = -1;
    if (!backend) {
        xxdebug_destroy(reuse);
        message(target->diagnostic, sizeof(target->diagnostic), "This debugger backend is unavailable on this host.");
        return;
    }
    if (!attach && !command->argc) {
        xxwidgets_status parsed = xxwidgets_debugger_arguments_parse(command->project.program, command->project.arguments, &parsed_argc, &parsed_argv, target->diagnostic,
                                                                     sizeof(target->diagnostic));
        if (parsed != XXWIDGETS_OK) {
            xxdebug_destroy(reuse);
            return;
        }
    }
    target->debugger = reuse;
    status = reuse ? XXDEBUG_OK : xxdebug_create(backend, NULL, &target->debugger);
    if (status != XXDEBUG_OK) {
        backend_error(target->diagnostic, sizeof(target->diagnostic), "Create debugger", NULL, status);
        goto done;
    }
    static const xxdebug_x86_profile profiles[] = {XXDEBUG_X86_GENERIC, XXDEBUG_X86_INTEL, XXDEBUG_X86_AMD,
                                                  XXDEBUG_X86_GENERIC, XXDEBUG_X86_SKYLAKE, XXDEBUG_X86_ZEN4};
    unsigned profile = (unsigned)command->project.cpu_profile;
    if (profile < sizeof(profiles) / sizeof(*profiles))
        xxdebug_set_x86_disassembly(target->debugger, profiles[profile], command->project.att_syntax);
    if (attach) status = xxdebug_attach(target->debugger, command->pid);
    else {
        options.path = command->project.program;
        options.working_directory = command->project.working_directory[0] ? command->project.working_directory : NULL;
        options.argc = command->argc ? command->argc : parsed_argc;
        options.argv = command->argc ? command->argv : (const char *const *)parsed_argv;
        options.format = (xxdebug_format)command->project.format;
        options.instruction_slice = 1000;
        options.flags = command->project.breakpoint == XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT ? XXDEBUG_LAUNCH_BREAK_ON_ENTRY : 0;
        if (emulate) {
            options.flags |= XXDEBUG_LAUNCH_CAPTURE_OUTPUT;
            status = xxdebug_launch(target->debugger, &options);
        } else {
#ifdef _WIN32
            options.flags |= XXDEBUG_LAUNCH_NEW_CONSOLE;
            status = xxdebug_launch(target->debugger, &options);
#else
#ifdef __linux__
            if (command->project.auto_pages) options.flags |= XXDEBUG_LAUNCH_AUTO_PAGES;
            if (command->project.keep_on_exit) options.flags |= XXDEBUG_LAUNCH_NO_EXITKILL;
#endif
            status = command->project.inherit_stdio ? xxdebug_launch(target->debugger, &options) : captured_launch(target, &options);
#endif
        }
    }
    if (status != XXDEBUG_OK) {
        if (!target->diagnostic[0]) backend_error(target->diagnostic, sizeof(target->diagnostic), attach ? "Attach" : "Launch", target->debugger, status);
        if (kvm && status == XXDEBUG_E_BAD_IMAGE)
            message(target->diagnostic, sizeof(target->diagnostic), "KVM accepts only the CXDebugger test programs.");
        else if (emulate && !kvm && !attach) cx_emulator_launch_hint(&options, status, target->diagnostic, sizeof(target->diagnostic));
        xxdebug_destroy(target->debugger);
        target->debugger = NULL;
    }
done:
    xxwidgets_debugger_arguments_free(parsed_argc, parsed_argv);
}

static void save_breakpoints(cxdebugger_worker *worker)
{
    if (worker->store_session && !worker->store->save(worker->debugger, worker->store_session))
        diagnostic(worker, "Cannot save breakpoints for this program.");
}

static void close_breakpoints(cxdebugger_worker *worker)
{
    if (worker->store_session) worker->store->close(worker->store_session);
    worker->store_session = NULL;
    worker->track_modules = 0;
    worker->current.pending_watches = 0;
}

static void release_target(cxdebugger_worker *worker)
{
    if (worker->current.tracing || worker->trace_writer.opened) trace_finish(worker, "Trace cancelled");
#ifdef CXDEBUGGER_SYMBOLS
    cx_symbols_image(&worker->symbols, NULL, 0);
#endif
    /* Restart transfers ownership of the debugger and keeps its store. */
    if (worker->debugger) {
        save_breakpoints(worker);
        close_breakpoints(worker);
    }
    worker->restore_pending = 0;
    worker->session = NULL;
    xxwidgets_debugger_xxdebug_destroy(worker->adapter);
    worker->adapter = NULL;
    xxdebug_destroy(worker->debugger);
    worker->debugger = NULL;
    read_output(worker);
#ifndef _WIN32
    if (worker->output_fd >= 0) close(worker->output_fd);
#endif
    worker->output_fd = -1;
    worker->current.has_target = worker->current.attached = worker->current.ending = 0;
    worker->current.native_pid = 0;
    worker->current.backend_caps = 0;
    worker->current.software_encodings = 0;
    memset(worker->current.breakpoint_support, 0, sizeof(worker->current.breakpoint_support));
    worker->current.breakpoint_count = 0;
    worker->current.memory_enabled = worker->current.memory_pages = 0;
    worker->current.memory_page_count = 0;
    memset(&worker->current.page_stats, 0, sizeof(worker->current.page_stats));
    worker->current.memory_reason = NULL;
    memset(&worker->current.page_issue, 0, sizeof(worker->current.page_issue));
#ifdef CXDEBUGGER_SYMBOLS
    worker->call_count = 0;
#endif
    worker->current.state = XXWIDGETS_DEBUGGER_SESSION_EMPTY;
#ifdef __linux__
    worker->ignored_count = 0;
#endif
    worker->run_intent = worker->step_intent = worker->initial_stop_pending = worker->refresh = 0;
    worker->pending_trace_interrupt = 0;
    worker->selected_tid = 0;
    worker->keep_step_views = 0;
    worker->current.hex_pinned = 0;
    worker->current.snapshot.valid = 0;
    ++worker->current.snapshot_revision;
    worker->dirty = 1;
}

static int idle_target(const cxdebugger_worker *worker)
{
    return !worker->session || worker->current.state == XXWIDGETS_DEBUGGER_SESSION_EMPTY || worker->current.state == XXWIDGETS_DEBUGGER_SESSION_EXITED;
}

/* Keep complete UTF-8 lines even when older hits roll out of the window. */
static size_t append_line(char *log, size_t capacity, const char *line)
{
    size_t used = strlen(log), len = strlen(line), dropped = 0;
    const char *keep = log;
    while (used + len >= capacity) {
        const char *end = strchr(keep, '\n');
        if (!end) return dropped;
        used -= (size_t)(end + 1 - keep);
        keep = end + 1;
        ++dropped;
    }
    if (dropped) memmove(log, keep, used);
    memcpy(log + used, line, len + 1);
    return dropped;
}

#ifdef CXDEBUGGER_SYMBOLS
static void session_line(cxdebugger_worker *worker, const char *line)
{
    cxdebugger_worker_update *u = &worker->current;
    u->log_first += append_line(u->session_log, sizeof(u->session_log), line);
    ++u->log_next;
    worker->dirty = 1;
}

static void clear_log(cxdebugger_worker *worker)
{
    cxdebugger_worker_update *u = &worker->current;
    u->session_log[0] = u->breakpoint_log[0] = 0;
    u->log_first = ++u->log_next;
    worker->dirty = 1;
}

static void log_event(cxdebugger_worker *worker, const xxdebug_event *event)
{
    if (!event || event->kind == XXDEBUG_EVENT_NONE || event->kind == XXDEBUG_EVENT_OUTPUT ||
        (worker->current.tracing && event->kind == XXDEBUG_EVENT_SINGLE_STEP)) return;
    char detail[768] = "", line[1024];
    switch (event->kind) {
        case XXDEBUG_EVENT_PROCESS_CREATED:
        case XXDEBUG_EVENT_MODULE_LOADED:
        case XXDEBUG_EVENT_MODULE_UNLOADED:
            if (worker->emulate && event->kind == XXDEBUG_EVENT_PROCESS_CREATED && cx_event_has_entry(event, 1))
                snprintf(detail, sizeof(detail), "base=0x%" PRIX64 "  entry=0x%" PRIX64 "  %s", event->u.module.base,
                         event->u.module.entry, event->u.module.path ? event->u.module.path : "");
            else
                snprintf(detail, sizeof(detail), "base=0x%" PRIX64 "  %s", event->u.module.base,
                         event->u.module.path ? event->u.module.path : "");
            break;
        case XXDEBUG_EVENT_PROCESS_EXITED:
        case XXDEBUG_EVENT_THREAD_EXITED:
            snprintf(detail, sizeof(detail), "%s=%" PRId64, event->u.exit.signaled ? "signal" : "exit", event->u.exit.exit_code);
            break;
        case XXDEBUG_EVENT_EXCEPTION: {
            const char *reason = xxdebug_emulator_error(worker->debugger);
            snprintf(detail, sizeof(detail), "PC=0x%" PRIX64 "  code=%" PRIu32 "%s%s", event->address, event->u.exception.os_code,
                     reason ? "  " : "", reason ? reason : "");
            break;
        }
        case XXDEBUG_EVENT_FORK:
            snprintf(detail, sizeof(detail), "child=%" PRIu64, event->u.forked.child_pid);
            break;
        case XXDEBUG_EVENT_WATCHPOINT: {
            const char *operation = cx_watch_access(event);
            snprintf(detail, sizeof(detail), "PC=0x%" PRIX64 "  data=0x%" PRIX64, event->address, event->u.breakpoint.data_address);
            if (operation) {
                size_t used = strlen(detail);
                snprintf(detail + used, sizeof(detail) - used, "  operation=%s  bytes=%" PRIu32, operation, event->u.breakpoint.data_size);
            }
            break;
        }
        default:
            if (cx_event_has_pc(event, worker->emulate)) snprintf(detail, sizeof(detail), "PC=0x%" PRIX64, event->address);
            break;
    }
    if ((event->kind == XXDEBUG_EVENT_BREAKPOINT || event->kind == XXDEBUG_EVENT_WATCHPOINT) && event->u.breakpoint.id) {
        const char *error = xxdebug_condition_error(worker->debugger);
        size_t used = strlen(detail);
        snprintf(detail + used, sizeof(detail) - used, "  BP #%" PRIu32 "%s%s", event->u.breakpoint.id,
                 error ? "  " : "", error ? error : "");
    }
    for (char *p = detail; *p; ++p) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    snprintf(line, sizeof(line), "%s  PID=%" PRIu64 "  TID=%" PRIu64 "  %s\n",
             event->kind == XXDEBUG_EVENT_MODULE_LOADED && event->u.module.is_exec ? "exec" : xxdebug_event_name(event->kind),
             event->pid, event->tid, detail);
    session_line(worker, line);
}
#endif

static void log_hit(void *user, uint32_t id, const char *message)
{
    cxdebugger_worker *worker = user;
    char *log = worker->current.breakpoint_log;
    const size_t capacity = sizeof(worker->current.breakpoint_log);
    char line[XXDEBUG_LOG_LINE_SIZE + 32];
    snprintf(line, sizeof(line), "#%" PRIu32 "  %s\n", id, message);
    /* Each hit occupies exactly one row in the journal and TSV export. */
    for (char *p = line; p[1]; ++p) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    append_line(log, capacity, line);
#ifdef CXDEBUGGER_SYMBOLS
    session_line(worker, line);
#endif
    worker->dirty = 1;
}

static void start_target(cxdebugger_worker *worker, owned_command *owned)
{
    prepared_target prepared;
    xxdebug *reuse = NULL;
    if (owned->command.kind == CXDEBUGGER_COMMAND_RESTART_EMULATED) {
        const xxwidgets_debugger_project_settings *project = &owned->command.project;
        const xxdebug_backend *backend = project->emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM ? xxdebug_backend_kvm() : xxdebug_backend_emul();
        if (!worker->emulate || !worker->debugger || !project->emulate || worker->current.ending ||
            xxdebug_get_backend(worker->debugger) != backend || project->format != worker->guest_format ||
            strcmp(project->program, worker->guest_path) ||
            (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED && worker->current.state != XXWIDGETS_DEBUGGER_SESSION_EXITED)) {
            diagnostic(worker, "Restart requires the same emulated project.");
            return;
        }
        /* Finish the old guest before relaunching on the same debugger.
         * Its breakpoint records own the conditions, logs and hit counters. */
        if (worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
            xxdebug_event exit_event;
            xxdebug_status result = xxdebug_terminate(worker->debugger, 0);
            if (result == XXDEBUG_OK) {
                result = xxdebug_wait_event(worker->debugger, &exit_event, 1000);
                if (result == XXDEBUG_OK && exit_event.kind != XXDEBUG_EVENT_PROCESS_EXITED) result = XXDEBUG_E_STATE;
                if (result != XXDEBUG_OK) release_target(worker);
            }
            if (result != XXDEBUG_OK) {
                diagnostic(worker, "Could not finish the emulated session for restart.");
                return;
            }
        }
        /* Keep a checkpoint even if reopening the file fails. */
        save_breakpoints(worker);
        reuse = worker->debugger;
        worker->debugger = NULL;
    } else if (!idle_target(worker)) {
        diagnostic(worker, "End the current session before opening another target.");
        return;
    }
    release_target(worker);
    trace_reset(worker);
#ifdef CXDEBUGGER_SYMBOLS
    clear_log(worker);
#else
    worker->current.breakpoint_log[0] = 0;
#endif
    worker->output_size = 0;
    worker->current.output_text[0] = 0;
    worker->current.exit_code = 0;
    worker->current.last_backend_kind = 0;
    worker->current.stop_kind = 0;
    worker->current.stop_tid = 0;
    worker->current.stop_breakpoint_id = 0;
    worker->current.stop_signal = 0;
    worker->current.stop_reason[0] = 0;
    worker->current.watch_detail[0] = 0;
    if (owned->prepared) {
        prepared = owned->target;
        owned->target.debugger = NULL;
        owned->target.output_fd = -1;
    } else open_target(owned, &prepared, reuse);
    if (!prepared.debugger) {
        close_breakpoints(worker);
        diagnostic(worker, prepared.diagnostic);
        return;
    }
    worker->preview_strings = owned->command.preview_strings;
    worker->debugger = prepared.debugger;
    xxdebug_set_log_sink(worker->debugger, log_hit, worker);
    worker->output_fd = prepared.output_fd;
    xxwidgets_status status = xxwidgets_debugger_xxdebug_create(worker->debugger, &worker->adapter);
    if (status != XXWIDGETS_OK) {
        diagnostic(worker, xxwidgets_status_string(status));
        release_target(worker);
        return;
    }
    worker->session = xxwidgets_debugger_xxdebug_session(worker->adapter);
    worker->current.has_target = 1;
    worker->current.backend_caps = xxdebug_get_backend(worker->debugger)->caps;
    worker->current.attached = owned->command.kind == CXDEBUGGER_COMMAND_ATTACH;
    worker->emulate = !worker->current.attached && owned->command.project.emulate;
    if (worker->emulate) {
        strcpy(worker->guest_path, owned->command.project.program);
        worker->guest_format = owned->command.project.format;
    }
    if (worker->store && !reuse) {
        /* Native launch and attach share the executable identity read from
         * /proc at the initial stop. Never use a PID as a persistent key. */
        worker->restore_engine = worker->emulate ? owned->command.project.emulate : 0;
#ifdef __linux__
        worker->restore_pending = 1;
#else
        worker->restore_pending = worker->emulate;
#endif
    }
#ifdef CXDEBUGGER_SYMBOLS
    const char *path = worker->emulate ? owned->command.project.program : "";
    const char *slash = strrchr(path, '/');
    cxdebugger_symbol_label(worker->guest_file, sizeof(worker->guest_file), slash ? slash + 1 : path);
#endif
    worker->initial_breakpoint = owned->command.project.breakpoint;
    worker->initial_stop_pending = !worker->current.attached;
    worker->current.state = XXWIDGETS_DEBUGGER_SESSION_RUNNING;
    worker->refresh = REFRESH_STOP;
}

static void allow_commands(cxdebugger_worker *worker)
{
    xx_mutex_lock(worker->mutex);
    worker->quitting = 0;
    xx_mutex_unlock(worker->mutex);
}

static void request_end(cxdebugger_worker *worker, int quit)
{
    if (worker->current.tracing || worker->trace_writer.opened) trace_finish(worker, "Trace cancelled");
    worker->run_intent = worker->step_intent = 0;
    worker->quit_after_end = quit;
    if (!worker->current.ending) worker->end_interrupt_waits = 0;
    if (worker->session && worker->current.attached && worker->current.state == XXWIDGETS_DEBUGGER_SESSION_RUNNING) {
        xxwidgets_status status = worker->pending_trace_interrupt ? XXWIDGETS_OK : xxwidgets_debugger_session_interrupt(worker->session);
        if (status != XXWIDGETS_OK) {
            session_error(worker, status);
            worker->quit_after_end = 0;
            allow_commands(worker);
            return;
        }
        worker->pending_trace_interrupt = 1;
        worker->current.ending = 1;
        worker->dirty = 1;
        return;
    }
    if (worker->session && worker->current.attached && worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        if (worker->pending_trace_interrupt) {
            /* A late native interrupt must be acknowledged before detaching;
             * otherwise its pending stop signal can escape into the process.
             * Keep execution bounded to one step until BREAK_IN is delivered. */
            xxwidgets_status status = xxwidgets_debugger_session_step(worker->session, worker->selected_tid);
            if (status != XXWIDGETS_OK) {
                session_error(worker, status);
                worker->current.ending = worker->quit_after_end = 0;
                allow_commands(worker);
                return;
            }
            worker->current.state = XXWIDGETS_DEBUGGER_SESSION_RUNNING;
            worker->current.ending = 1;
            worker->dirty = 1;
            return;
        }
        /* Detach clears hardware enables and resets the live target.
         * Save while stopped and keep the store open if detach fails. */
        save_breakpoints(worker);
        xxdebug_status status = xxdebug_detach(worker->debugger);
        if (status != XXDEBUG_OK) {
            backend_error(worker->current.diagnostic, sizeof(worker->current.diagnostic), "Detach", worker->debugger, status);
            worker->current.ending = worker->quit_after_end = 0;
            worker->dirty = 1;
            allow_commands(worker);
            return;
        }
        close_breakpoints(worker);
    }
    release_target(worker);
    if (quit) worker->current.finished = 1;
}

static xxwidgets_status toggle_breakpoint(cxdebugger_worker *worker, const cxdebugger_worker_command *command)
{
    uint64_t address = command->address, id;
    uint32_t size = command->breakpoint_size ? command->breakpoint_size : 1;
    size_t count = 0, actual = 0;
    xxwidgets_debugger_breakpoint_info *breakpoints = NULL;
    xxwidgets_status status;
    if (command->address_is_pc) {
        xxwidgets_debugger_target target;
        status = xxwidgets_debugger_session_get_target(worker->session, worker->selected_tid, &target);
        if (status != XXWIDGETS_OK) return status;
        address = target.pc;
    }
    status = xxwidgets_debugger_session_list_breakpoint_info(worker->session, NULL, 0, &count);
    if (status != XXWIDGETS_OK) return status;
    if (count > CXDEBUGGER_SNAPSHOT_BREAKPOINTS) return XXWIDGETS_BUFFER_TOO_SMALL;
    if (count) {
        breakpoints = calloc(count, sizeof(*breakpoints));
        if (!breakpoints) return XXWIDGETS_OUT_OF_MEMORY;
        status = xxwidgets_debugger_session_list_breakpoint_info(worker->session, breakpoints, count, &actual);
        if (status == XXWIDGETS_OK && actual > count) status = XXWIDGETS_BUFFER_TOO_SMALL;
        if (status == XXWIDGETS_OK)
            for (size_t i = 0; i < actual; ++i) {
                const xxwidgets_debugger_breakpoint_spec *spec = &breakpoints[i].spec;
                if (spec->address == address && spec->type == command->breakpoint_type && spec->access == command->breakpoint_access && spec->size == size) {
                    xxwidgets_debugger_breakpoint_policy policy;
                    uint64_t hits;
                    status = xxwidgets_debugger_session_get_breakpoint_policy(worker->session, breakpoints[i].id, &policy, &hits);
                    if (status != XXWIDGETS_OK) break;
                    if (policy.mode != command->breakpoint_policy.mode || policy.count != command->breakpoint_policy.count) continue;
                    xxwidgets_debugger_software_encoding encoding;
                    status = xxwidgets_debugger_session_get_breakpoint_encoding(worker->session, breakpoints[i].id, &encoding);
                    if (status != XXWIDGETS_OK) break;
                    if (encoding != command->software_encoding) continue;
                    id = breakpoints[i].id;
                    free(breakpoints);
                    return xxwidgets_debugger_session_remove_breakpoint(worker->session, id);
                }
            }
        free(breakpoints);
        if (status != XXWIDGETS_OK) return status;
    }
    xxwidgets_debugger_breakpoint_spec spec = {address, command->breakpoint_type, command->breakpoint_access, size};
    return xxwidgets_debugger_session_set_breakpoint_ex(worker->session, &spec, &command->breakpoint_policy, command->software_encoding, &id);
}

static const char *guest_export(void *context, uint64_t address)
{
    cxdebugger_worker *worker = context;
    const char *name = xxdebug_symbol_qualified_name(worker->debugger, address);
#ifdef CXDEBUGGER_SYMBOLS
    if (!name) name = cx_symbols_guest_label(&worker->symbols, address, worker->guest_label);
#endif
    return name;
}

static void annotate_operands(cxdebugger_worker *worker)
{
    cxdebugger_snapshot *s = &worker->current.snapshot;
    for (size_t i = 0; i < s->instruction_count; ++i) {
        const cx_operand_reference *ref = &s->previews.operands[i];
        if (!ref->kind) continue;
        char symbol[CX_COMMENT_SIZE] = "";
        if (worker->emulate) {
            const char *name = guest_export(worker, ref->address);
            /* Reserve space for the operand address and any preview. */
            size_t used = strlen(s->previews.code[i]);
            if (used + 26 < sizeof(symbol)) cxdebugger_symbol_label(symbol, sizeof(symbol) - used - 26, name);
        }
#ifdef CXDEBUGGER_SYMBOLS
        if (!worker->emulate) cx_symbols_name(&worker->symbols, ref->address, symbol);
#endif
        char *out = s->previews.code[i];
        /* Preserve a plain string literal for Copy comment on stripped binaries. */
        if (ref->kind == CX_OPERAND_MEMORY && !*symbol && (*out == '"' || (out[0] == 'u' && out[1] == '"'))) continue;
        char text[2 * CX_COMMENT_SIZE + 32];
        snprintf(text, sizeof(text), "%s0x%" PRIX64 "%s%s%s%s%s", ref->kind == CX_OPERAND_CODE ? "→ " : "[",
                 ref->address, ref->kind == CX_OPERAND_CODE ? "" : "]", *symbol ? " " : "", symbol, *out ? "  " : "", out);
        if (strlen(text) >= CX_COMMENT_SIZE) {
            size_t end = CX_COMMENT_SIZE - 4;
            while (end && ((unsigned char)text[end] & 0xc0) == 0x80) --end;
            strcpy(text + end, "...");
        }
        strcpy(out, text);
    }
}

#ifdef __linux__
typedef struct {
    uint64_t address;
    size_t width;
    uint64_t writable_end;
} stack_check;

static void check_stack_region(const cx_linux_region *region, void *data)
{
    stack_check *check = data;
    if (region->start <= check->address && check->address < region->end && region->end - check->address >= check->width &&
        !strcmp(region->perms, "rw-p") && (!*region->path || !strncmp(region->path, "[stack", 6) || !strncmp(region->path, "[anon:", 6)))
        check->writable_end = region->end;
}

static uint64_t stack_mapping_end(cxdebugger_worker *worker, uint64_t sp)
{
    if (worker->emulate) return xxdebug_emulated_range_end(worker->debugger, sp, 0);
    stack_check check = {sp, 1, 0};
    return cx_read_maps(xxdebug_pid(worker->debugger), check_stack_region, &check) ? check.writable_end : 0;
}
#endif

/* The initial empty 6502 and Motorola stacks wrap at the top of
 * their address space. Compare depth using the exclusive upper bound,
 * while keeping the actual CPU addresses for the UI. */
static uint64_t stack_level(xxwidgets_debugger_arch arch, uint64_t sp)
{
    if (arch == XXWIDGETS_DEBUGGER_ARCH_MOS6502 && sp == 0x100) return 0x200;
    if ((arch == XXWIDGETS_DEBUGGER_ARCH_MC6800 || arch == XXWIDGETS_DEBUGGER_ARCH_MC6809) && !sp) return 0x10000;
    return sp;
}

#ifdef CXDEBUGGER_SYMBOLS
static int stack_calls(xxwidgets_debugger_arch arch)
{
    switch (arch) {
        case XXWIDGETS_DEBUGGER_ARCH_X86_16:
        case XXWIDGETS_DEBUGGER_ARCH_X86_32:
        case XXWIDGETS_DEBUGGER_ARCH_X86_64:
        case XXWIDGETS_DEBUGGER_ARCH_Z80:
        case XXWIDGETS_DEBUGGER_ARCH_8080:
        case XXWIDGETS_DEBUGGER_ARCH_MC6800:
        case XXWIDGETS_DEBUGGER_ARCH_MC6809:
        case XXWIDGETS_DEBUGGER_ARCH_M68K:
        case XXWIDGETS_DEBUGGER_ARCH_MOS6502: return 1;
        default: return 0;
    }
}

/* Track only calls stepped through by this worker. The saved return slot
 * may lie beyond the sixteen words visible in Stack, or Stack may be pinned. */
static int saved_return(cxdebugger_worker *worker, uint64_t address, size_t width, uint64_t *value)
{
    int big = worker->current.snapshot.target.big_endian;
    if (!big && cx_stack_word(&worker->current.snapshot, address, value)) return 1;
    unsigned char bytes[8];
    size_t got = 0;
    if (width != 2 && width != 4 && width != 8) return 0;
    if (xxwidgets_debugger_session_read_memory(worker->session, address, bytes, width, &got) != XXWIDGETS_OK ||
        got != width) return 0;
    *value = 0;
    for (size_t i = 0; i < width; ++i) *value = (*value << 8) | bytes[big ? i : width - 1 - i];
    return 1;
}

static int observed_return(cxdebugger_worker *worker, uint64_t pc, uint64_t sp)
{
    const xxwidgets_debugger_cpu_snapshot *cpu = &worker->current.snapshot.target.cpu;
    uint64_t link;
    switch (cpu->arch) {
        case XXWIDGETS_DEBUGGER_ARCH_X86_32:
        case XXWIDGETS_DEBUGGER_ARCH_M68K:
        case XXWIDGETS_DEBUGGER_ARCH_X86_64: {
            size_t width = xxwidgets_debugger_arch_word_size(cpu->arch);
            if (sp < width || !saved_return(worker, sp - width, width, &link)) return 0;
            break;
        }
        case XXWIDGETS_DEBUGGER_ARCH_X86_16:
        case XXWIDGETS_DEBUGGER_ARCH_Z80:
        case XXWIDGETS_DEBUGGER_ARCH_8080:
        case XXWIDGETS_DEBUGGER_ARCH_MC6800:
        case XXWIDGETS_DEBUGGER_ARCH_MC6809:
        case XXWIDGETS_DEBUGGER_ARCH_MOS6502:
            sp = stack_level(cpu->arch, sp);
            if (sp < 2 || !saved_return(worker, sp - 2, 2, &link)) return 0;
            if (cpu->arch == XXWIDGETS_DEBUGGER_ARCH_X86_16) {
                /* A near call saves IP, while debugger addresses are linear. */
                link += cpu->regs.x86.pc - cpu->regs.x86.ip;
            } else if (cpu->arch == XXWIDGETS_DEBUGGER_ARCH_MOS6502) {
                link = (uint16_t)(link + 1); /* RTS increments the saved PC. */
            }
            break;
        case XXWIDGETS_DEBUGGER_ARCH_SPU: {
            /* The link can live in any vector's preferred word. */
            char name[8];
            snprintf(name, sizeof(name), "R%u", worker->call_link);
            if (!xxwidgets_debugger_read_gpr(cpu, name, NULL, &link)) return 0;
            break;
        }
        case XXWIDGETS_DEBUGGER_ARCH_ARM32: link = cpu->regs.arm32.r[14]; break;
        case XXWIDGETS_DEBUGGER_ARCH_ARM64: link = cpu->regs.arm64.x[30]; break;
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64: link = cpu->regs.ppc.lr; break;
        case XXWIDGETS_DEBUGGER_ARCH_MIPS32:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS64: link = cpu->regs.mips.gpr[worker->call_link]; break;
        case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC64: {
            /* SAVE rotates the caller's O6/O7 into I6/I7. Only trust
             * this window if its frame pointer matches the observed SP. */
            unsigned reg = worker->call_link;
            uint64_t bias = cpu->arch == XXWIDGETS_DEBUGGER_ARCH_SPARC64 ? 2047u : 0u;
            if (reg == 15 && cpu->regs.sparc.sp != sp && sp >= bias && cpu->regs.sparc.r[30] == sp - bias) reg = 31;
            if (pc < 8 || cpu->regs.sparc.r[reg] != pc - 8) return 0;
            link = pc;
            break;
        }
        case XXWIDGETS_DEBUGGER_ARCH_RISCV32:
        case XXWIDGETS_DEBUGGER_ARCH_RISCV64: link = cpu->regs.riscv.x[worker->call_link]; break;
        default: return 0;
    }
    if (link != (pc | worker->call_thumb)) return 0;
    uint8_t byte;
    size_t got = 0;
    (void)xxwidgets_debugger_session_read_memory(worker->session, pc, &byte, 1, &got);
    return got == 1;
}

/* In the byte-oriented panes a saved address spans two rows. Label only
 * verified calls and leave the underlying values in their native order. */
static void annotate_return_word(cxdebugger_snapshot *s, uint64_t pc, uint64_t caller_sp)
{
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    if (arch != XXWIDGETS_DEBUGGER_ARCH_Z80 && arch != XXWIDGETS_DEBUGGER_ARCH_8080 &&
        arch != XXWIDGETS_DEBUGGER_ARCH_MC6800 && arch != XXWIDGETS_DEBUGGER_ARCH_MC6809 &&
        arch != XXWIDGETS_DEBUGGER_ARCH_MOS6502 && arch != XXWIDGETS_DEBUGGER_ARCH_X86_16) return;
    uint64_t top = stack_level(arch, caller_sp);
    if (top < 2 || top - 2 < s->stack_address) return;
    uint64_t offset = top - 2 - s->stack_address;
    size_t width = xxwidgets_debugger_arch_word_size(arch);
    if (!width || offset % width || s->stack_size < 2 || offset > s->stack_size - 2) return;
    size_t row = (size_t)offset / width;
    if (row + 2 / width > CXDEBUGGER_SNAPSHOT_STACK_WORDS) return;
    if (width == 1) {
        snprintf(s->previews.stack[row], CX_PREVIEW_SIZE, "Return 0x%04" PRIX64 " (%s)", pc, s->target.big_endian ? "high" : "low");
        snprintf(s->previews.stack[row + 1], CX_PREVIEW_SIZE, "Return %s", s->target.big_endian ? "low" : "high");
    } else {
        snprintf(s->previews.stack[row], CX_PREVIEW_SIZE, "Return 0x%04" PRIX64, pc);
    }
}

static void capture_loader_caller(cxdebugger_worker *worker)
{
    cx_contexts *c = &worker->current.contexts;
    uint64_t pc, sp;
    if (!worker->emulate || !worker->current.snapshot.valid || !c->depth || c->depth >= CX_CONTEXT_LIMIT ||
        !xxdebug_emulated_pe_callback_return(worker->debugger, &pc, &sp)) return;

    /* An ordinary call inside DllMain returns first. The LoadLibrary
     * caller, if observed, resumes after all callbacks have completed. */
    size_t index = 1;
    while (index < c->depth && c->frames[index].sp < sp) ++index;
    if (index < c->depth && c->frames[index].pc == pc && c->frames[index].sp == sp) return;
    cx_frame_record *frame = &c->frames[index];
    memmove(frame + 1, frame, (c->depth - index) * sizeof(*frame));
    ++c->depth;
    memset(frame, 0, sizeof(*frame));
    frame->pc = pc;
    frame->sp = sp;
    const char *name = xxdebug_symbol_qualified_name(worker->debugger, pc);
    snprintf(frame->location, sizeof(frame->location), "%s", name ? name : "Windows loader");
    c->reason = "End of verified calls.";
}

static void capture_observed_caller(cxdebugger_worker *worker)
{
    const cxdebugger_snapshot *s = &worker->current.snapshot;
    cx_contexts *c = &worker->current.contexts;
    if (!worker->call_count) return;
    if (!worker->emulate || !s->valid || c->depth != 1 || s->tid != worker->call_tid) {
        worker->call_count = 0;
        return;
    }
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    /* Recursive calls can share a return PC. Only retire a stack frame
     * once execution has actually unwound past its saved return slot. */
    while (worker->call_count) {
        size_t i = worker->call_count - 1;
        if (stack_calls(arch) ? stack_level(arch, s->target.sp) < stack_level(arch, worker->calls[i].sp) :
                  s->target.sp <= worker->calls[i].sp && s->target.pc != worker->calls[i].pc) break;
        --worker->call_count;
    }
    for (size_t n = worker->call_count; n; --n) {
        uint64_t pc = worker->calls[n - 1].pc, sp = worker->calls[n - 1].sp;
        if (!observed_return(worker, pc, sp)) {
            /* Never bridge a missing or overwritten return slot. */
            worker->call_count -= n;
            memmove(worker->calls, worker->calls + n, worker->call_count * sizeof(worker->calls[0]));
            break;
        }
        cx_frame_record *frame = &c->frames[c->depth++];
        frame->pc = pc;
        frame->sp = sp;
        snprintf(frame->location, sizeof(frame->location), "Observed caller");
        annotate_return_word(&worker->current.snapshot, pc, sp);
    }
    if (c->depth > 1) c->reason = "End of verified calls.";
}
#endif

static void capture_comments(cxdebugger_worker *worker)
{
    /* The launch event supplies the PID after backend preparation. */
    worker->current.native_pid = worker->emulate ? 0 : xxdebug_pid(worker->debugger);
    if (!worker->preview_strings) return;
    cxdebugger_capture_previews(worker->session, &worker->current.snapshot);
#ifdef __linux__
    const cxdebugger_snapshot *s = &worker->current.snapshot;
    worker->current.editable_stack_end = !worker->current.attached && s->valid && (!worker->emulate || cx_riscv_snapshot(s)) && s->stack_address == s->target.sp
        ? stack_mapping_end(worker, s->target.sp) : 0;
#endif
#ifdef CXDEBUGGER_SYMBOLS
    if (worker->emulate) cx_symbols_sync_guest(&worker->symbols, worker->debugger);
    else cx_symbols_annotate(&worker->symbols, worker->debugger, &worker->current.snapshot);
    cx_capture_contexts(&worker->current.contexts, worker->debugger, worker->session,
                        &worker->current.snapshot, &worker->symbols, worker->emulate,
                        worker->current.stop_tid, worker->current.stop_kind == XXDEBUG_EVENT_THREAD_EXITED);
    cx_contexts *ctx = &worker->current.contexts;
    if (ctx->managed) {
        for (size_t i = 0; i < ctx->depth; ++i)
            snprintf(ctx->frames[i].detail.module, sizeof(ctx->frames[i].detail.module), "%s", worker->guest_file);
        for (size_t i = 0; i < ctx->thread_count; ++i) {
            cx_thread_record *row = &ctx->threads[i];
            if (row->readable && row->tid == worker->current.snapshot.tid && ctx->depth) {
                row->detail = ctx->frames[0].detail;
                snprintf(row->location, sizeof(row->location), "%s", ctx->frames[0].location);
            }
        }
    }
    capture_observed_caller(worker);
    capture_loader_caller(worker);
#endif
    annotate_operands(worker);
    if (worker->emulate) cxdebugger_annotate_exports(&worker->current.snapshot, guest_export, worker);
    cxdebugger_mark_code_registers(&worker->current.snapshot);
}

/* Return the offset after a call, zero for an ordinary step, -1 for an
 * unsafe decode or -2 for an unsupported CPU. Use the actual opcode rather
 * than the rendered mnemonic, which may be an architecture-specific alias. */
static int call_return_offset(cxdebugger_worker *worker, const cxdebugger_snapshot *s, unsigned *link)
{
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    if (arch == XXWIDGETS_DEBUGGER_ARCH_M68K) {
        uint8_t bytes[6];
        size_t got = 0;
        uint64_t pc = s->target.pc;
        if ((pc & 1u) || pc > UINT32_MAX - 1u) return -1;
        if (xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, 2, &got) != XXWIDGETS_OK || got != 2) return -1;
        unsigned length;
        if (bytes[0] == 0x61) length = bytes[1] ? 2 : 4; /* MC68000 BSR.b / BSR.w */
        else if (bytes[0] == 0x4e && (bytes[1] & 0xc0u) == 0x80) {
            /* JSR accepts only control addressing modes. The base 68000
             * uses a single extension word except for absolute long. */
            unsigned mode = (bytes[1] >> 3) & 7u, reg = bytes[1] & 7u;
            if (mode == 2) length = 2;
            else if (mode == 5 || mode == 6) length = 4;
            else if (mode == 7 && reg < 4) length = reg == 1 ? 6 : 4;
            else return -1;
        } else return 0;
        if (pc > UINT32_MAX - length) return -1;
        if (length > 2) (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, length, &got);
        return got == length ? (int)length : -1;
    }
    if (arch == XXWIDGETS_DEBUGGER_ARCH_MOS6502 || arch == XXWIDGETS_DEBUGGER_ARCH_MC6800 ||
        arch == XXWIDGETS_DEBUGGER_ARCH_MC6809 || arch == XXWIDGETS_DEBUGGER_ARCH_8080 || arch == XXWIDGETS_DEBUGGER_ARCH_Z80) {
        uint8_t bytes[4];
        size_t got = 0;
        if (s->target.pc > UINT16_MAX) return -1;
        size_t available = 0x10000u - (size_t)s->target.pc;
        size_t want = available < sizeof(bytes) ? available : sizeof(bytes);
        (void)xxwidgets_debugger_session_read_memory(worker->session, s->target.pc, bytes, want, &got);
        if (!got) return -1;
        unsigned op = bytes[0], length = 0;
        if (arch == XXWIDGETS_DEBUGGER_ARCH_MOS6502) {
            if (op == 0x20) length = 3; /* JSR */
        } else if (arch == XXWIDGETS_DEBUGGER_ARCH_8080 || arch == XXWIDGETS_DEBUGGER_ARCH_Z80) {
            if (op == 0xcd || (op & 0xc7u) == 0xc4) length = 3; /* CALL, CALL cc */
            if ((op & 0xc7u) == 0xc7) length = 1; /* RST */
        } else {
            if (op == 0xbd || (op == 0x17 && arch == XXWIDGETS_DEBUGGER_ARCH_MC6809)) length = 3; /* JSR extended, LBSR */
            if (op == 0x8d || op == 0x9d || (op == 0xad && arch == XXWIDGETS_DEBUGGER_ARCH_MC6800)) length = 2;
            if (op == 0xad && arch == XXWIDGETS_DEBUGGER_ARCH_MC6809) {
                /* The indexed JSR postbyte determines displacement size. */
                char text[96];
                uint32_t decoded = 0;
                if (xxwidgets_debugger_session_disassemble(worker->session, s->tid, s->target.pc, text, sizeof(text), &decoded) != XXWIDGETS_OK ||
                    decoded < 2 || decoded > 4) return -1;
                length = decoded;
            }
        }
        if (length > got || s->target.pc > UINT16_MAX - length) return -1;
        return (int)length;
    }
    if (arch == XXWIDGETS_DEBUGGER_ARCH_X86_16 || arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 || arch == XXWIDGETS_DEBUGGER_ARCH_X86_64) {
        cdisasm_mode mode = arch == XXWIDGETS_DEBUGGER_ARCH_X86_16 ? CDISASM_X86_MODE_16 :
                            arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 ? CDISASM_X86_MODE_32 : CDISASM_X86_MODE_64;
        uint8_t bytes[15];
        size_t got = 0;
        uint64_t pc = s->target.pc;
        (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, sizeof(bytes), &got);
        cdisasm_x86_instruction instruction = {0};
        cdisasm_x86_decode_flags flags;
        int available = cdisasm_x86_cpu_decode_flag_mask(CDISASM_CPU_X86, mode, &flags) == CDISASM_STATUS_OK;
        uint32_t length = got ? cdisasm_x86_decode(CDISASM_CPU_X86, mode, bytes, got, pc, available ? &flags : NULL, &instruction) : 0;
        if (!length || length > got || instruction.name_id == CDISASM_X86_NAME_CALL_FAR) return -1;
        if (instruction.name_id != CDISASM_X86_NAME_CALL && instruction.name_id != CDISASM_X86_NAME_CALL_NEAR) return 0;
        if (arch == XXWIDGETS_DEBUGGER_ARCH_X86_16 && s->target.cpu.regs.x86.ip > UINT16_MAX - length) return -1;
        return (int)length;
    }
    if (cx_riscv_snapshot(s)) {
        uint8_t bytes[4];
        size_t got = 0;
        uint64_t pc = s->target.pc;
        uint64_t limit = s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 ? UINT32_MAX : UINT64_MAX;
        (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, 2, &got);
        if (got != 2 || (pc & 1u)) return -1;
        unsigned low = bytes[0] | ((unsigned)bytes[1] << 8);
        unsigned length = (low & 3u) == 3u ? 4u : 2u;
        int call;
        *link = 1;
        if (length == 2) {
            /* C.JAL is RV32-only. C.JALR shares its encoding with C.EBREAK when rs1 is zero. */
            call = (limit == UINT32_MAX && (low & 0xe003u) == 0x2001u) ||
                   ((low & 0xf07fu) == 0x9002u && (low & 0x0f80u));
        } else {
            /* JAL/JALR with the standard or alternate link register. */
            unsigned rd = (low >> 7) & 31u;
            *link = rd;
            call = (rd == 1 || rd == 5) && ((low & 0x7fu) == 0x6fu || (low & 0x707fu) == 0x67u);
        }
        if (!call) return 0;
        if (length == 4) (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, length, &got);
        if (got != length || pc > limit - length) return -1;
        return (int)length;
    }

    switch (s->target.cpu.arch) {
        case XXWIDGETS_DEBUGGER_ARCH_ARM32:
        case XXWIDGETS_DEBUGGER_ARCH_ARM64:
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS32:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS64:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC64:
        case XXWIDGETS_DEBUGGER_ARCH_SPU: break;
        default: return -2;
    }
    uint8_t bytes[4];
    size_t got = 0;
    uint64_t pc = s->target.pc;
    int thumb = s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 && (s->target.cpu.regs.arm32.cpsr & 0x20u);
    if (thumb) {
        (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, 2, &got);
        if (got != 2 || (pc & 1u)) return -1;
        unsigned first = s->target.big_endian ? (bytes[0] << 8) | bytes[1] : bytes[0] | (bytes[1] << 8);
        if ((first & 0xff87u) == 0x4780u) return 2; /* BLX Rm */
        if ((first & 0xf800u) != 0xf000u) return 0;
    } else if (pc & 3u) return -1;

    (void)xxwidgets_debugger_session_read_memory(worker->session, pc, bytes, sizeof(bytes), &got);
    if (got != sizeof(bytes)) return -1;
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) word = (word << 8) | bytes[s->target.big_endian ? i : 3 - i];
    unsigned op = word >> 26;
    switch (s->target.cpu.arch) {
        case XXWIDGETS_DEBUGGER_ARCH_SPU:
            if ((word & 0xff800000u) != 0x31000000u && (word & 0xff800000u) != 0x33000000u &&
                (word & 0xffffc000u) != 0x35200000u) return 0; /* BRASL, BRSL, BISL */
            *link = word & 127u;
            return pc <= 0x3fffcu ? 4 : -1;
        case XXWIDGETS_DEBUGGER_ARCH_ARM32:
            if (thumb) {
                unsigned second = s->target.big_endian ? word & 0xffffu : word >> 16;
                return (second & 0xd000u) == 0xd000u || (second & 0xd001u) == 0xc000u ? 4 : 0;
            }
            return (word & 0x0f000000u) == 0x0b000000u || (word & 0xfe000000u) == 0xfa000000u ||
                   (word & 0x0ffffff0u) == 0x012fff30u ? 4 : 0; /* BL, BLX */
        case XXWIDGETS_DEBUGGER_ARCH_ARM64:
            return op == 37 || (word & 0xfffffc1fu) == 0xd63f0000u ? 4 : 0; /* BL, BLR */
        case XXWIDGETS_DEBUGGER_ARCH_PPC32:
        case XXWIDGETS_DEBUGGER_ARCH_PPC64: {
            unsigned xo = (word >> 1) & 1023u;
            return (word & 1u) && (op == 18 || op == 16 || (op == 19 && (xo == 16 || xo == 528))) ? 4 : 0;
        }
        case XXWIDGETS_DEBUGGER_ARCH_SPARC32:
        case XXWIDGETS_DEBUGGER_ARCH_SPARC64:
            /* CALL and JMPL save the current PC. A return skips the
             * instruction in the delay slot. JMPL to G0 is a plain jump. */
            if ((word >> 30) == 1) *link = 15;
            else if ((word & 0xc1f80000u) == 0x81c00000u) *link = (word >> 25) & 31u;
            else return 0;
            return *link ? 8 : 0;
        case XXWIDGETS_DEBUGGER_ARCH_MIPS32:
        case XXWIDGETS_DEBUGGER_ARCH_MIPS64:
            /* Linkers relax PIC calls to BAL (BGEZAL $zero). Its return
             * address, like JAL's, follows the delay slot. */
            if ((word >> 16) == 0x0411u) {
                *link = 31u;
                return 8;
            }
            *link = op == 3 ? 31u : (word >> 11) & 31u;
            /* Classic JAL/JALR return past the delay slot. JALR to $zero is a jump. */
            return op == 3 || (!op && (word & 63u) == 9 && (word & 0xf800u)) ? 8 : 0;
        default: return -1;
    }
}

static int call_return_address(cxdebugger_worker *worker, const cxdebugger_snapshot *s, unsigned *link, uint64_t *address)
{
    int offset = call_return_offset(worker, s, link);
    if (offset <= 0) return offset;
    uint64_t limit = xxwidgets_debugger_arch_word_size(s->target.cpu.arch) == 4 ? UINT32_MAX : UINT64_MAX;
    if (s->target.pc > limit - (unsigned)offset) return -1;
    *address = s->target.pc + (unsigned)offset;
    /* Cell SPU fetch and branch links wrap within the 256 KiB local store. */
    if (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_SPU) *address &= 0x3ffffu;
    return 1;
}

#ifdef CXDEBUGGER_SYMBOLS
static void remember_call(cxdebugger_worker *worker, const cxdebugger_snapshot *s, uint64_t pc, unsigned link)
{
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    /* Link-register targets only prove the innermost call. */
    if (!stack_calls(arch) || s->tid != worker->call_tid ||
        (worker->call_count && stack_level(arch, s->target.sp) >= stack_level(arch, worker->calls[worker->call_count - 1].sp))) worker->call_count = 0;
    if (worker->call_count == CX_CONTEXT_LIMIT - 1) {
        --worker->call_count;
        memmove(worker->calls, worker->calls + 1, worker->call_count * sizeof(worker->calls[0]));
    }
    worker->calls[worker->call_count].pc = pc;
    worker->calls[worker->call_count++].sp = s->target.sp;
    worker->call_tid = s->tid;
    worker->call_link = link;
    worker->call_thumb = s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_ARM32 && (s->target.cpu.regs.arm32.cpsr & 0x20u);
}
#endif

/* Advance one instruction at a time so a cursor stop never owns or changes
 * a user's breakpoint. Poll the command queue between steps, including in
 * recursive calls. A real exception or breakpoint always takes precedence. */
static int start_destination(cxdebugger_worker *worker, const cxdebugger_worker_command *cmd)
{
    const cxdebugger_snapshot *s = &worker->current.snapshot;
    if (!s->valid || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
        cmd->module_revision != worker->current.snapshot_revision || s->tid != cmd->context_tid ||
        worker->selected_tid != s->tid) {
        diagnostic(worker, "The stopped context changed. Select the instruction again.");
        return 0;
    }
    uint64_t address = cmd->address, sp = 0;
    xxwidgets_debugger_arch arch = s->target.cpu.arch;
    int managed = worker->emulate && (arch == XXWIDGETS_DEBUGGER_ARCH_DALVIK ||
                                      arch == XXWIDGETS_DEBUGGER_ARCH_CIL32 || arch == XXWIDGETS_DEBUGGER_ARCH_CIL64);
    worker->destination_depth_only = managed && cmd->kind != CXDEBUGGER_COMMAND_RUN_CURSOR;
    if (cmd->kind == CXDEBUGGER_COMMAND_RUN_CURSOR) {
        if (!cxdebugger_snapshot_decoded(s, address)) {
            diagnostic(worker, "Select a decoded instruction in Disassembly.");
            return 0;
        }
        if (address == s->target.pc) {
            diagnostic(worker, "Already at the selected instruction.");
            return 0;
        }
    }
#ifdef CXDEBUGGER_SYMBOLS
    else if (cmd->kind == CXDEBUGGER_COMMAND_STEP_OUT) {
        const cx_contexts *c = &worker->current.contexts;
        if (c->depth < 2) {
            diagnostic(worker, c->reason ? c->reason : "Cannot determine a safe return address. Use Step.");
            return 0;
        }
        address = c->frames[1].pc;
        sp = c->frames[1].sp;
    }
#endif
    else if (managed) {
        /* The synthetic stack has one slot per invocation. Suspended
         * bytecode PCs identify call sites, not resume addresses. */
        sp = s->target.sp;
    } else {
        unsigned link = 0;
        int call = call_return_address(worker, s, &link, &address);
        if (!call) return 1;
        if (call < 0) {
            diagnostic(worker, call == -2 ? "Step Over is unavailable for this architecture. Use Step."
                                            : "Cannot determine a safe return address. Use Step.");
            return 0;
        }
        sp = s->target.sp;
#ifdef CXDEBUGGER_SYMBOLS
        if (worker->emulate) remember_call(worker, s, address, link);
#endif
    }
    worker->destination = address;
    worker->destination_sp = cmd->kind == CXDEBUGGER_COMMAND_RUN_CURSOR ? 0 : stack_level(s->target.cpu.arch, sp);
    worker->steps_left = 100000;
    return 1;
}

static int advance_destination(cxdebugger_worker *worker, const xxwidgets_debugger_session_event *event)
{
    if (!worker->steps_left || !worker->step_intent || worker->current.ending ||
        event->backend_kind != XXDEBUG_EVENT_SINGLE_STEP || worker->current.diagnostic[0] ||
        (event->tid && event->tid != worker->selected_tid)) return 0;
    xxwidgets_debugger_target target;
    if (xxwidgets_debugger_session_get_target(worker->session, worker->selected_tid, &target) != XXWIDGETS_OK) {
        diagnostic(worker, "Cannot inspect the current thread.");
        return 0;
    }
    if ((worker->destination_depth_only || target.pc == worker->destination) &&
        stack_level(target.cpu.arch, target.sp) >= worker->destination_sp) return 0;
    if (!--worker->steps_left) {
        diagnostic(worker, "Stopped after 100000 instructions before reaching the destination.");
        return 0;
    }
    xxwidgets_status status = xxwidgets_debugger_session_step(worker->session, worker->selected_tid);
    if (status != XXWIDGETS_OK) {
        session_error(worker, status);
        return 0;
    }
    return 1;
}

#ifdef __linux__
static int matches_word(xxdebug *debugger, const stack_check *check, const unsigned char *expected)
{
    unsigned char actual[8];
    size_t done;
    return xxdebug_read_memory(debugger, check->address, actual, check->width, &done) == XXDEBUG_OK &&
           done == check->width && !memcmp(actual, expected, done);
}

static void edit_stack(cxdebugger_worker *worker, const cxdebugger_worker_command *command, uint64_t live_sp)
{
    const cxdebugger_snapshot *s = &worker->current.snapshot;
    stack_check check = {command->address, xxwidgets_debugger_arch_word_size(s->target.cpu.arch), 0};
    uint64_t prior, end = stack_mapping_end(worker, s->target.sp);
    if (live_sp != s->target.sp || !cx_stack_word(s, check.address, &prior) || prior != command->prior_value ||
        check.address >= end || end - check.address < check.width) {
        diagnostic(worker, "Stack word unavailable or not writable.");
        return;
    }
    const unsigned char *before = s->stack + (check.address - s->stack_address);
    if (!matches_word(worker->debugger, &check, before)) {
        diagnostic(worker, "Stack word changed. Refresh and retry.");
        return;
    }
    unsigned char bytes[8];
    for (size_t i = 0; i < check.width; ++i) bytes[i] = (unsigned char)(command->new_value >> (8 * i));
    size_t done = 0;
    if (xxdebug_write_memory(worker->debugger, check.address, bytes, check.width, &done) == XXDEBUG_OK &&
        done == check.width && matches_word(worker->debugger, &check, bytes)) return;
    if (done) (void)xxdebug_write_memory(worker->debugger, check.address, before, check.width, &done);
    diagnostic(worker, matches_word(worker->debugger, &check, before) ? "Stack edit failed. Original value intact." :
               "Stack edit failed. Cannot verify original value.");
}
#endif

static void perform_command(cxdebugger_worker *worker, owned_command *owned)
{
    const cxdebugger_worker_command *command = &owned->command;
    xxwidgets_status status = XXWIDGETS_OK;
#ifdef CXDEBUGGER_SYMBOLS
    if (command->kind == CXDEBUGGER_COMMAND_CLEAR_LOG) {
        clear_log(worker);
        return;
    }
#endif
    worker->current.diagnostic[0] = 0;
    worker->dirty = 1;
    if (worker->steps_left && command->kind != CXDEBUGGER_COMMAND_PAUSE && command->kind != CXDEBUGGER_COMMAND_END &&
        command->kind != CXDEBUGGER_COMMAND_QUIT) {
        diagnostic(worker, "Pause execution before sending another command.");
        return;
    }
    worker->steps_left = 0;
    if (command->kind == CXDEBUGGER_COMMAND_QUIT || command->kind == CXDEBUGGER_COMMAND_END) {
        request_end(worker, command->kind == CXDEBUGGER_COMMAND_QUIT);
        return;
    }
    if (worker->current.tracing) {
        if (command->kind != CXDEBUGGER_COMMAND_PAUSE) {
            diagnostic(worker, "Pause or end the current trace before sending another command.");
            return;
        }
        worker->trace_cancel = 1;
        if (!worker->trace_pending) trace_finish(worker, "Trace paused");
        /* tick first drains an already-completed step. Only interrupt a native
         * instruction if it is still pending, e.g. a blocking syscall. */
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_LAUNCH || command->kind == CXDEBUGGER_COMMAND_RESTART_EMULATED || command->kind == CXDEBUGGER_COMMAND_ATTACH) {
        start_target(worker, owned);
        return;
    }
    if (!worker->session) {
        diagnostic(worker, "Launch or attach a target first.");
        return;
    }
    if (worker->current.ending) {
        diagnostic(worker, "Waiting for the target to stop before detaching.");
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_EDIT_GPR || command->kind == CXDEBUGGER_COMMAND_EDIT_STACK) {
#ifdef __linux__
        const cxdebugger_snapshot *s = &worker->current.snapshot;
        xxdebug_x86_regs regs;
        uint64_t i = command->address;
        if (worker->emulate && cx_riscv_snapshot(s)) {
            xxdebug_riscv_regs rv;
            if (worker->current.attached || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
                !s->valid || s->tid != command->context_tid || worker->current.snapshot_revision != command->module_revision ||
                (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_RISCV32 && command->new_value > UINT32_MAX) ||
                xxdebug_get_riscv_regs(worker->debugger, s->tid, &rv) != XXDEBUG_OK || rv.pc != s->target.pc) {
                diagnostic(worker, "Target unavailable or changed. Refresh and retry.");
                return;
            }
            worker->refresh = REFRESH_BREAKPOINTS;
            if (command->kind == CXDEBUGGER_COMMAND_EDIT_STACK) {
                edit_stack(worker, command, rv.x[2]);
                return;
            }
            if (!cx_editable_gpr(s, i) || cx_snapshot_gpr(s, i) != command->prior_value || rv.x[i] != command->prior_value) {
                diagnostic(worker, "Register unavailable or changed. Refresh and retry.");
                return;
            }
            rv.x[i] = command->new_value;
            if (xxdebug_set_riscv_regs(worker->debugger, s->tid, &rv) != XXDEBUG_OK ||
                xxdebug_get_riscv_regs(worker->debugger, s->tid, &rv) != XXDEBUG_OK || rv.x[i] != command->new_value)
                diagnostic(worker, "Cannot verify register change.");
            return;
        }
        if (worker->emulate || worker->current.attached || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
            !s->valid || s->tid != command->context_tid || worker->current.snapshot_revision != command->module_revision ||
            (s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_64 && s->target.cpu.arch != XXWIDGETS_DEBUGGER_ARCH_X86_32) ||
            (s->target.cpu.arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 && command->new_value > UINT32_MAX) ||
            xxdebug_get_regs(worker->debugger, s->tid, &regs) != XXDEBUG_OK) {
            diagnostic(worker, "Target unavailable or changed. Refresh and retry.");
            return;
        }
        /* Reread all views in place, preserving addresses chosen by the user. */
        worker->refresh = REFRESH_BREAKPOINTS;
        if (command->kind == CXDEBUGGER_COMMAND_EDIT_STACK) {
            edit_stack(worker, command, regs.gpr[4]);
            return;
        }
        if (!cx_editable_gpr(s, i) || s->target.cpu.regs.x86.gpr[i] != command->prior_value || regs.gpr[i] != command->prior_value) {
            diagnostic(worker, "Register unavailable or changed. Refresh and retry.");
            return;
        }
        regs.gpr[i] = command->new_value;
        if (xxdebug_set_regs(worker->debugger, s->tid, &regs) != XXDEBUG_OK ||
            xxdebug_get_regs(worker->debugger, s->tid, &regs) != XXDEBUG_OK || regs.gpr[i] != command->new_value)
            diagnostic(worker, "Cannot verify register change.");
#else
        diagnostic(worker, "Value editing requires Linux.");
#endif
        return;
    }
#ifdef CXDEBUGGER_SYMBOLS
    if (command->kind == CXDEBUGGER_COMMAND_SELECT_THREAD) {
        const cx_contexts *c = &worker->current.contexts;
        if (worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && worker->current.snapshot.valid &&
            command->module_revision == worker->current.snapshot_revision) {
            for (size_t i = 0; i < c->thread_count; ++i) {
                if (c->threads[i].tid != command->address || !c->threads[i].readable) continue;
                xxwidgets_debugger_target target;
                if (xxwidgets_debugger_session_get_target(worker->session, command->address, &target) != XXWIDGETS_OK) break;
                worker->selected_tid = command->address;
                worker->refresh = REFRESH_THREAD;
                return;
            }
        }
        diagnostic(worker, "The selected thread is no longer available.");
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_WATCH_ADD) {
        if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED || !worker->current.snapshot.valid ||
            command->module_revision != worker->current.snapshot_revision) {
            diagnostic(worker, "Target state changed. Select the address again.");
            return;
        }
        xxwidgets_debugger_breakpoint_spec spec = {command->address, XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE,
                                                  command->breakpoint_access, command->breakpoint_size};
        uint64_t id;
        status = xxwidgets_debugger_session_set_breakpoint_ex(worker->session, &spec, &command->breakpoint_policy,
                                                              XXWIDGETS_DEBUGGER_SW_DEFAULT, &id);
        if (status != XXWIDGETS_OK) session_error(worker, status);
        if (!worker->refresh) worker->refresh = REFRESH_BREAKPOINTS;
        return;
    }
    int creating = command->kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION || command->kind == CXDEBUGGER_COMMAND_BP_NEW_LOG;
    if (creating || command->kind == CXDEBUGGER_COMMAND_BP_EDIT || command->kind == CXDEBUGGER_COMMAND_BP_ENABLE || command->kind == CXDEBUGGER_COMMAND_BP_DISABLE ||
        command->kind == CXDEBUGGER_COMMAND_BP_DELETE) {
        if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
            worker->current.snapshot_revision != command->module_revision ||
            (!creating && (!command->breakpoint_id || command->breakpoint_id > UINT32_MAX))) {
            diagnostic(worker, "Breakpoint list changed. Select the breakpoint again.");
            return;
        }
        uint32_t id = (uint32_t)command->breakpoint_id;
        xxdebug_status result;
        if (creating || command->kind == CXDEBUGGER_COMMAND_BP_EDIT) {
            static const xxdebug_bp_type types[XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT][4] = {
                {XXDEBUG_BP_SOFTWARE, 0, 0, 0},
                {XXDEBUG_BP_HW_EXECUTE, XXDEBUG_BP_HW_READ, XXDEBUG_BP_HW_WRITE, XXDEBUG_BP_HW_ACCESS},
                {XXDEBUG_BP_HIDDEN, XXDEBUG_BP_HIDDEN_READ, XXDEBUG_BP_HIDDEN_WRITE, XXDEBUG_BP_HIDDEN_ACCESS},
                {XXDEBUG_BP_TRACE, 0, 0, 0},
                {XXDEBUG_BP_MEMORY_EXECUTE, XXDEBUG_BP_MEMORY_READ, XXDEBUG_BP_MEMORY_WRITE, XXDEBUG_BP_MEMORY_ACCESS}
            };
            xxdebug_bp_policy policy = {command->breakpoint_policy.mode, command->breakpoint_policy.count};
            if (!memchr(command->condition, 0, sizeof(command->condition)) || xxdebug_validate_condition(command->condition, NULL) != XXDEBUG_OK) {
                diagnostic(worker, "Invalid breakpoint condition.");
                worker->refresh = REFRESH_BREAKPOINTS;
                return;
            }
            if (!memchr(command->log_template, 0, sizeof(command->log_template)) ||
                xxdebug_validate_log_template(command->log_template, NULL) != XXDEBUG_OK) {
                diagnostic(worker, "Invalid breakpoint log template.");
                worker->refresh = REFRESH_BREAKPOINTS;
                return;
            }
            xxdebug_bp_type type = types[command->breakpoint_type][command->breakpoint_access];
            if (creating) {
                const cxdebugger_snapshot *s = &worker->current.snapshot;
                if (!s->valid || s->breakpoint_status != XXWIDGETS_OK ||
                    (command->breakpoint_access == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE && cx_execution_bp(s, command->address))) {
                    diagnostic(worker, "Breakpoint list changed. Select the address again.");
                    return;
                }
                if ((command->kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION && (!command->condition[0] || command->log_template[0])) ||
                    (command->kind == CXDEBUGGER_COMMAND_BP_NEW_LOG && !command->log_template[0])) {
                    diagnostic(worker, "Missing condition or log message.");
                    return;
                }
                id = 0;
                result = xxdebug_set_breakpoint_ex(worker->debugger, type, command->address, command->breakpoint_size, 0,
                                                    &policy, command->software_encoding, &id);
            } else {
                result = xxdebug_edit_breakpoint(worker->debugger, id, type, command->address, command->breakpoint_size,
                                                 &policy, command->software_encoding);
            }
            int added = creating && result == XXDEBUG_OK;
            if (result == XXDEBUG_OK) result = xxdebug_set_breakpoint_condition(worker->debugger, id, command->condition);
            if (result == XXDEBUG_OK) result = xxdebug_set_breakpoint_log(worker->debugger, id, command->log_template);
            if (added && result != XXDEBUG_OK) {
                xxdebug_status rollback = xxdebug_remove_breakpoint(worker->debugger, id);
                if (rollback != XXDEBUG_OK) result = rollback;
            }
        } else if (command->kind == CXDEBUGGER_COMMAND_BP_DELETE) result = xxdebug_remove_breakpoint(worker->debugger, id);
        else result = xxdebug_enable_breakpoint(worker->debugger, id, command->kind == CXDEBUGGER_COMMAND_BP_ENABLE);
        if (result != XXDEBUG_OK)
            backend_error(worker->current.diagnostic, sizeof(worker->current.diagnostic), "Breakpoint", worker->debugger, result);
        if (!worker->refresh) worker->refresh = REFRESH_BREAKPOINTS;
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_REMOVE_EXEC_BP ||
        (command->kind == CXDEBUGGER_COMMAND_BREAKPOINT && command->module_revision)) {
        const cxdebugger_snapshot *snapshot = &worker->current.snapshot;
        if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
            worker->current.snapshot_revision != command->module_revision || !snapshot->valid ||
            snapshot->breakpoint_status != XXWIDGETS_OK) {
            diagnostic(worker, "Breakpoint list changed. Select the address again.");
            return;
        }
        const xxwidgets_debugger_session_breakpoint *found = cx_execution_bp(snapshot, command->address);
        if (command->kind == CXDEBUGGER_COMMAND_REMOVE_EXEC_BP) {
            if (!found) return;
            status = xxwidgets_debugger_session_remove_breakpoint(worker->session, found->id);
        } else {
            if (found) return;
            status = toggle_breakpoint(worker, command);
        }
        if (status != XXWIDGETS_OK) session_error(worker, status);
        if (!worker->refresh) worker->refresh = REFRESH_BREAKPOINTS;
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_LIST_SYMBOLS || command->kind == CXDEBUGGER_COMMAND_LOAD_SYMBOLS || command->kind == CXDEBUGGER_COMMAND_UNLOAD_SYMBOLS) {
        if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED ||
            worker->current.snapshot_revision != command->module_revision) {
            diagnostic(worker, "Module list changed. Select a module at the current stop.");
            return;
        }
        if (command->kind == CXDEBUGGER_COMMAND_LIST_SYMBOLS) {
            worker->pending_list = cx_symbols_enumerate(&worker->symbols, command->address);
            if (!worker->pending_list) diagnostic(worker, "Cannot read symbols for this module.");
        } else if (!cx_symbols_toggle(&worker->symbols, command->address, command->kind == CXDEBUGGER_COMMAND_LOAD_SYMBOLS))
            diagnostic(worker, "Module symbols unavailable. Check the image, symbol options and debug file paths.");
        capture_comments(worker);
        ++worker->current.snapshot_revision;
        return;
    }
#endif
    if (command->kind == CXDEBUGGER_COMMAND_PIN_HEX) {
        const cxdebugger_snapshot *s = &worker->current.snapshot;
        if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED || !s->valid ||
            worker->current.snapshot_revision != command->module_revision ||
            (!worker->current.hex_pinned && !s->memory_size)) {
            diagnostic(worker, "Cannot pin this memory range.");
            return;
        }
        worker->current.hex_pinned = !worker->current.hex_pinned;
        /* Unpin resumes automatic tracking at the next step, even if the
         * pinned range was opened explicitly or moved while pinned. */
        if (!worker->current.hex_pinned) worker->current.snapshot.memory_browsed = 0;
        return;
    }
    if (command->kind == CXDEBUGGER_COMMAND_FOLLOW_HEX || command->kind == CXDEBUGGER_COMMAND_FOLLOW_DISASM ||
        command->kind == CXDEBUGGER_COMMAND_FOLLOW_STACK) {
        int disasm = command->kind == CXDEBUGGER_COMMAND_FOLLOW_DISASM;
        xxwidgets_debugger_control_id pane = disasm ? XXWIDGETS_DEBUGGER_CONTROL_DISASM :
            command->kind == CXDEBUGGER_COMMAND_FOLLOW_STACK ? XXWIDGETS_DEBUGGER_CONTROL_STACK : XXWIDGETS_DEBUGGER_CONTROL_HEX;
        status = cxdebugger_snapshot_follow(worker->session, &worker->current.snapshot, command->address, pane);
        if (status == XXWIDGETS_OK) {
            capture_comments(worker);
            ++worker->current.snapshot_revision;
        }
        else snprintf(worker->current.diagnostic, sizeof(worker->current.diagnostic), "Cannot %s at 0x%" PRIX64 ": %s",
                      disasm ? "disassemble" : "read memory", command->address, xxwidgets_status_string(status));
        return;
    }
#ifdef CXDEBUGGER_SYMBOLS
    if (command->kind == CXDEBUGGER_COMMAND_TRACE || command->kind == CXDEBUGGER_COMMAND_RUN ||
        command->kind == CXDEBUGGER_COMMAND_PASS) worker->call_count = 0;
#endif
    if (command->kind == CXDEBUGGER_COMMAND_TRACE) {
        trace_start(worker, &command->trace);
        return;
    }
    if (command->kind != CXDEBUGGER_COMMAND_PAUSE) trace_reset(worker);
    switch (command->kind) {
        case CXDEBUGGER_COMMAND_RUN:
        case CXDEBUGGER_COMMAND_PASS:
            worker->step_intent = 0;
            status = xxwidgets_debugger_session_resume(worker->session, command->kind == CXDEBUGGER_COMMAND_PASS);
            worker->run_intent = status == XXWIDGETS_OK;
            break;
#ifdef CXDEBUGGER_SYMBOLS
        case CXDEBUGGER_COMMAND_STEP_OUT:
#endif
        case CXDEBUGGER_COMMAND_RUN_CURSOR:
        case CXDEBUGGER_COMMAND_STEP_OVER:
            if (!start_destination(worker, command)) return;
            /* fall through */
        case CXDEBUGGER_COMMAND_STEP:
#ifdef CXDEBUGGER_SYMBOLS
            if (command->kind == CXDEBUGGER_COMMAND_STEP && worker->emulate && worker->preview_strings) {
                const cxdebugger_snapshot *s = &worker->current.snapshot;
                unsigned link = 0;
                uint64_t address = 0;
                int call = s->valid ? call_return_address(worker, s, &link, &address) : -1;
                if (call > 0) remember_call(worker, s, address, link);
                else if (call < 0) worker->call_count = 0;
            } else if (command->kind == CXDEBUGGER_COMMAND_RUN_CURSOR) worker->call_count = 0;
#endif
            worker->run_intent = 0;
            status = xxwidgets_debugger_session_step(worker->session, worker->selected_tid);
            worker->step_intent = status == XXWIDGETS_OK;
            worker->keep_step_views = worker->step_intent ? command->keep_step_views : CX_STEP_RESET;
            break;
        case CXDEBUGGER_COMMAND_PAUSE:
            worker->run_intent = worker->step_intent = 0;
            status = xxwidgets_debugger_session_interrupt(worker->session);
            break;
        case CXDEBUGGER_COMMAND_BREAKPOINT:
            status = toggle_breakpoint(worker, command);
            if (!worker->refresh) worker->refresh = REFRESH_BREAKPOINTS;
            break;
        default: status = XXWIDGETS_INVALID_ARGUMENT; break;
    }
    if (status != XXWIDGETS_OK) {
        worker->run_intent = worker->step_intent = 0;
        worker->steps_left = 0;
#ifdef CXDEBUGGER_SYMBOLS
        worker->call_count = 0;
#endif
        session_error(worker, status);
    }
}

#ifdef __linux__
static void sync_watches(cxdebugger_worker *worker, int capture)
{
    if (!worker->store_session || worker->emulate || !worker->store->watches) return;
    int result = worker->store->watches(worker->debugger, worker->store_session, capture, &worker->current.pending_watches);
    if (!result) diagnostic(worker, "Cannot restore a stack or heap watchpoint.");
    else if (result == 3) diagnostic(worker, "Allocator tracking unavailable. Heap watchpoints update at stops.");
    else if (result == 2) diagnostic(worker, "No stable stack or heap reference. This watchpoint is session-only.");
}

static void sync_modules(cxdebugger_worker *worker, const xxdebug_event *event)
{
    if (!worker->store_session || worker->emulate || !worker->store->modules) return;
    int result = worker->store->modules(worker->debugger, worker->store_session, event);
    worker->track_modules = result != 0;
    if (result < 0) diagnostic(worker, "Cannot synchronize shared library breakpoints.");
}

static int monitoring_modules(const cxdebugger_worker *worker)
{
    return worker->track_modules || (worker->events & (CX_STOP_LOAD | CX_STOP_UNLOAD));
}

static void configure_events(cxdebugger_worker *worker)
{
    if (worker->debugger && !worker->emulate)
        xxdebug_set_linux_events(worker->debugger, worker->events & CX_STOP_FORK, monitoring_modules(worker),
                                 worker->events & CX_STOP_THREAD_EXIT);
}

static int stop_for_event(cxdebugger_worker *worker, const xxwidgets_debugger_session_event *event)
{
    if (!worker->events || worker->emulate || worker->current.ending || event->kind != XXWIDGETS_DEBUGGER_EVENT_OTHER) return 0;
    const xxdebug_event *native = xxwidgets_debugger_xxdebug_last_event(worker->adapter);
    char text[320];
    unsigned flag;
    switch (native->kind) {
        case XXDEBUG_EVENT_THREAD_CREATED:
        case XXDEBUG_EVENT_THREAD_EXITED:
            flag = native->kind == XXDEBUG_EVENT_THREAD_CREATED ? CX_STOP_THREAD_CREATE : CX_STOP_THREAD_EXIT;
            snprintf(text, sizeof(text), "%s | TID %" PRIu64, xxdebug_event_name(native->kind), event->tid);
            break;
        case XXDEBUG_EVENT_MODULE_LOADED:
        case XXDEBUG_EVENT_MODULE_UNLOADED:
            flag = native->u.module.is_exec ? CX_STOP_EXEC :
                   native->kind == XXDEBUG_EVENT_MODULE_LOADED ? CX_STOP_LOAD : CX_STOP_UNLOAD;
            snprintf(text, sizeof(text), "%s | %s", flag == CX_STOP_EXEC ? "exec" : xxdebug_event_name(native->kind),
                     native->u.module.path ? native->u.module.path : "");
            break;
        case XXDEBUG_EVENT_FORK:
            flag = CX_STOP_FORK;
            snprintf(text, sizeof(text), "fork | child PID %" PRIu64, native->u.forked.child_pid);
            break;
        default: return 0;
    }
    if (!(worker->events & flag)) return 0;
    /* The exiting thread no longer has a register context. */
    worker->selected_tid = flag == CX_STOP_THREAD_EXIT ? native->pid : event->tid;
    if (flag == CX_STOP_THREAD_EXIT)
        snprintf(text, sizeof(text), "thread-exited | TID %" PRIu64 " | Selected TID %" PRIu64,
                 event->tid, worker->selected_tid);
    worker->run_intent = worker->step_intent = worker->keep_step_views = 0;
    if (worker->current.tracing) trace_finish(worker, "Trace stopped on event");
    worker->refresh = REFRESH_STOP;
    diagnostic(worker, text);
    return 1;
}
#endif

/* Only record an event that actually interrupts execution. Output, ignored
 * signals and automatic resumes must not replace the inspected stop. */
static void remember_stop(cxdebugger_worker *worker, const xxwidgets_debugger_session_event *event, const xxdebug_event *native)
{
    cxdebugger_worker_update *u = &worker->current;
    u->stop_kind = event->backend_kind;
    u->stop_tid = event->tid;
    u->stop_breakpoint_id = event->breakpoint_id;
    u->stop_signal = 0;
    u->watch_detail[0] = 0;
    const char *name = xxdebug_event_name((xxdebug_event_kind)event->backend_kind);
    switch (native->kind) {
        case XXDEBUG_EVENT_THREAD_EXITED:
            snprintf(u->stop_reason, sizeof(u->stop_reason), "%s  %s=%" PRId64, name,
                     native->u.exit.signaled ? "signal" : "exit", native->u.exit.exit_code);
            return;
        case XXDEBUG_EVENT_MODULE_LOADED:
        case XXDEBUG_EVENT_MODULE_UNLOADED: {
            const char *path = native->u.module.path;
            const char *file = path ? strrchr(path, '/') : NULL;
            file = file ? file + 1 : path;
            char label[144];
            cxdebugger_symbol_label(label, sizeof(label), file);
            snprintf(u->stop_reason, sizeof(u->stop_reason), "%s%s%s  @ 0x%" PRIX64,
                     native->u.module.is_exec ? "exec" : name, *label ? "  " : "", label, native->u.module.base);
            return;
        }
        case XXDEBUG_EVENT_FORK:
            snprintf(u->stop_reason, sizeof(u->stop_reason), "%s  child PID %" PRIu64, name, native->u.forked.child_pid);
            return;
        case XXDEBUG_EVENT_WATCHPOINT: {
            const char *operation = cx_watch_access(native);
            /* Native x86 reports the slot and its filter, not necessarily
             * the direction of the instruction that touched it. */
            if (!operation && native->u.breakpoint.data_size) {
                switch (native->u.breakpoint.type) {
                    case XXDEBUG_BP_HW_WRITE: operation = "filter=write"; break;
                    case XXDEBUG_BP_HW_ACCESS: operation = "filter=rw"; break;
                    case XXDEBUG_BP_HW_READ: operation = "filter=read"; break;
                    default: break;
                }
            }
            if (operation)
                snprintf(u->watch_detail, sizeof(u->watch_detail),
                         "BP #%" PRIu32 "  %s %" PRIu32 " B @ 0x%" PRIX64 "  TID %" PRIu64,
                         native->u.breakpoint.id, operation, native->u.breakpoint.data_size, native->u.breakpoint.data_address, native->tid);
            snprintf(u->stop_reason, sizeof(u->stop_reason), "%s  BP #%" PRIu32 "  %s%s0x%" PRIX64,
                     name, native->u.breakpoint.id, operation ? operation : "", operation ? " @ " : "@ ",
                     native->u.breakpoint.data_address);
            return;
        }
        default: break;
    }
#ifdef __linux__
    if (!worker->emulate && event->backend_kind == XXDEBUG_EVENT_EXCEPTION && event->exception_os_code) {
        char signal[32];
        u->stop_signal = event->exception_os_code;
        cx_signal_name(u->stop_signal, signal);
        snprintf(u->stop_reason, sizeof(u->stop_reason), "%s (%u)", signal, event->exception_os_code);
        return;
    }
#endif
    if (event->breakpoint_id)
        snprintf(u->stop_reason, sizeof(u->stop_reason), "%s  BP #%" PRIu64, name, event->breakpoint_id);
    else if (event->backend_kind == XXDEBUG_EVENT_BREAKPOINT)
        snprintf(u->stop_reason, sizeof(u->stop_reason), "%s (no ID)", name);
    else
        snprintf(u->stop_reason, sizeof(u->stop_reason), "%s", name);
}

static void tick(cxdebugger_worker *worker, int attempted)
{
    xxwidgets_status status;
    xxwidgets_debugger_session_state previous = worker->current.state;
    if (!worker->session || worker->current.finished) return;
    trace_drive(worker);
    xxwidgets_debugger_session_event event;
    unsigned timeout = 0;
#ifdef __linux__
    configure_events(worker);
    if (!worker->emulate && (monitoring_modules(worker) ||
                             xxwidgets_debugger_xxdebug_monitoring(worker->adapter))) timeout = 2;
#endif
    status = xxwidgets_debugger_session_poll(worker->session, timeout, &event);
    if (status != XXWIDGETS_OK) {
        session_error(worker, status);
        worker->run_intent = worker->step_intent = 0;
        if (worker->current.tracing) trace_finish(worker, "Trace stopped: debugger error");
    } else if (event.kind == XXWIDGETS_DEBUGGER_EVENT_NONE && worker->current.tracing && worker->trace_cancel && worker->trace_pending && !worker->emulate &&
               !worker->pending_trace_interrupt) {
        status = xxwidgets_debugger_session_interrupt(worker->session);
        if (status == XXWIDGETS_OK) worker->pending_trace_interrupt = 1;
        else session_error(worker, status);
    } else if (event.backend_kind == XXDEBUG_EVENT_BREAK_IN && worker->pending_trace_interrupt &&
               ((worker->current.tracing && !worker->trace_cancel) || worker->step_intent || worker->run_intent)) {
        /* Native Pause can race with the pending SINGLE_STEP: that step wins,
         * but the requested interrupt arrives only after the next resume.
         * Consume our late interrupt and preserve that next command's intent.
         * In a trace, the pre-instruction line is still pending and unchanged. */
        worker->pending_trace_interrupt = 0;
        status = worker->current.tracing || worker->step_intent ? xxwidgets_debugger_session_step(worker->session, worker->selected_tid)
                                                                : xxwidgets_debugger_session_resume(worker->session, 0);
        if (status != XXWIDGETS_OK) {
            session_error(worker, status);
            if (worker->current.tracing) trace_finish(worker, "Trace stopped: step failed");
            worker->run_intent = worker->step_intent = 0;
            worker->refresh = REFRESH_STOP;
        }
    } else if (event.kind != XXWIDGETS_DEBUGGER_EVENT_NONE) {
        /* Preserve errors and the instruction-limit notice from this step. */
        if (!attempted) worker->current.diagnostic[0] = 0;
        if (advance_destination(worker, &event)) {
            read_output(worker);
            if (worker->current.state != XXWIDGETS_DEBUGGER_SESSION_RUNNING) worker->dirty = 1;
            worker->current.state = XXWIDGETS_DEBUGGER_SESSION_RUNNING;
            return;
        }
        if (event.backend_kind == XXDEBUG_EVENT_BREAK_IN) worker->pending_trace_interrupt = 0;
        int informational = event.kind == XXWIDGETS_DEBUGGER_EVENT_OUTPUT || event.kind == XXWIDGETS_DEBUGGER_EVENT_OTHER;
        int advance_initial = worker->initial_stop_pending && event.backend_kind == XXDEBUG_EVENT_PROCESS_CREATED &&
                              worker->initial_breakpoint != XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION;
        const xxdebug_event *native = xxwidgets_debugger_xxdebug_last_event(worker->adapter);
        /* A provider call can replace the adapter's last event. Keep the
         * scalar fields for the stop record, never dereference borrowed strings. */
        const xxdebug_event stop_event = native ? *native : (xxdebug_event){0};
        /* Install user points before automatic continuation, including
         * projects configured to run without an initial stop. */
        if (worker->restore_pending && event.backend_kind == XXDEBUG_EVENT_PROCESS_CREATED) {
            worker->store_session = worker->store->load(worker->debugger, worker->emulate ? worker->guest_path : NULL,
                                                        worker->restore_engine, worker->emulate ? worker->guest_format : 0);
            worker->restore_pending = 0;
            if (!worker->store_session) {
                diagnostic(worker, "Cannot restore breakpoints. The saved file will be preserved.");
                advance_initial = 0;
            }
        }
#ifdef __linux__
        if (stop_event.kind == XXDEBUG_EVENT_PROCESS_CREATED ||
            (stop_event.kind == XXDEBUG_EVENT_MODULE_LOADED && !stop_event.u.module.is_exec) ||
            stop_event.kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
            sync_modules(worker, &stop_event);
            configure_events(worker);
        }
        if (!worker->current.tracing && (event.kind == XXWIDGETS_DEBUGGER_EVENT_STOPPED ||
            stop_event.kind == XXDEBUG_EVENT_PROCESS_CREATED)) sync_watches(worker, 0);
#endif
        /* An exec replaces the mappings captured for the original ELF. */
        if (!worker->emulate && stop_event.kind == XXDEBUG_EVENT_MODULE_LOADED && stop_event.u.module.is_exec) {
            save_breakpoints(worker);
            close_breakpoints(worker);
        }
#ifdef CXDEBUGGER_SYMBOLS
        log_event(worker, native);
        if (native->kind == XXDEBUG_EVENT_MODULE_LOADED && native->u.module.is_exec) {
            worker->current.hex_pinned = 0;
            worker->keep_step_views = 0;
        }
        if (!worker->emulate && worker->preview_strings) {
            if (native->kind == XXDEBUG_EVENT_PROCESS_CREATED || (native->kind == XXDEBUG_EVENT_MODULE_LOADED && native->u.module.is_exec))
                cx_symbols_image(&worker->symbols, native->u.module.path, native->u.module.base);
            else if (native->kind == XXDEBUG_EVENT_MODULE_LOADED)
                cx_symbols_add(&worker->symbols, native->u.module.path, native->u.module.base, native->u.module.size);
            else if (native->kind == XXDEBUG_EVENT_MODULE_UNLOADED)
                cx_symbols_remove(&worker->symbols, native->u.module.base);
        }
#endif
        worker->current.last_backend_kind = event.backend_kind;
        if (!worker->current.tracing) worker->dirty = 1;
        if (!informational) worker->initial_stop_pending = 0;
        const char *condition_error = xxdebug_condition_error(worker->debugger);
        if (condition_error && event.breakpoint_id) {
            char text[sizeof(worker->current.diagnostic)];
            snprintf(text, sizeof(text), "BP #%" PRIu64 "  %s", event.breakpoint_id, condition_error);
            diagnostic(worker, text);
        } else if (condition_error) diagnostic(worker, condition_error);
        /* OUTPUT data is borrowed; copy it before any further provider call. */
        if (event.kind == XXWIDGETS_DEBUGGER_EVENT_OUTPUT && event.data) append_output(worker, event.data, event.data_size);
        if (event.kind == XXWIDGETS_DEBUGGER_EVENT_EXITED) {
            worker->current.exit_code = event.exit_code;
            worker->run_intent = worker->step_intent = 0;
        }
#ifdef __linux__
        int action = signal_action(worker, &event);
        if (stop_for_event(worker, &event)) {
            remember_stop(worker, &event, &stop_event);
        } else if (action == CX_SIGNAL_PASS || action == CX_SIGNAL_IGNORE) {
            status = xxwidgets_debugger_session_resume(worker->session, action == CX_SIGNAL_PASS);
            if (status != XXWIDGETS_OK) {
                session_error(worker, status);
                worker->run_intent = 0;
                worker->refresh = REFRESH_STOP;
            }
        } else
#endif
        if (worker->current.tracing) {
            trace_event(worker, &event);
            if (!worker->current.tracing && event.kind != XXWIDGETS_DEBUGGER_EVENT_EXITED)
                remember_stop(worker, &event, &stop_event);
        }
        else if (advance_initial && !worker->current.ending) {
            worker->selected_tid = event.tid;
            status = xxwidgets_debugger_session_resume(worker->session, 0);
            worker->run_intent = status == XXWIDGETS_OK;
            if (status != XXWIDGETS_OK) {
                session_error(worker, status);
                worker->refresh = REFRESH_STOP;
            }
        } else if (informational && (worker->run_intent || worker->step_intent) && !worker->current.ending && !worker->current.diagnostic[0]) {
            status = worker->step_intent ? xxwidgets_debugger_session_step(worker->session, worker->selected_tid) : xxwidgets_debugger_session_resume(worker->session, 0);
            if (status != XXWIDGETS_OK) {
                session_error(worker, status);
                worker->run_intent = worker->step_intent = 0;
                worker->refresh = REFRESH_STOP;
            }
        } else {
            if (event.kind == XXWIDGETS_DEBUGGER_EVENT_STOPPED) remember_stop(worker, &event, &stop_event);
            if (!informational) worker->run_intent = worker->step_intent = 0;
            if (event.tid && !informational) worker->selected_tid = event.tid;
            worker->refresh = REFRESH_STOP;
#ifdef __linux__
            if (!worker->emulate && event.backend_kind == XXDEBUG_EVENT_EXCEPTION && event.exception_os_code) {
                char name[32], text[160];
                cx_signal_name(event.exception_os_code, name);
                if (worker->ignored_count > 8)
                    snprintf(text, sizeof(text), "%s (%u) repeated at the same PC. Automatic suppression paused.", name, event.exception_os_code);
                else snprintf(text, sizeof(text), "%s (%u). Pass delivers the signal. Run suppresses it.", name, event.exception_os_code);
                diagnostic(worker, text);
            } else
#endif
            if (event.kind == XXWIDGETS_DEBUGGER_EVENT_STOPPED && event.backend_kind == XXDEBUG_EVENT_EXCEPTION) {
                const char *reason = xxdebug_emulator_error(worker->debugger);
                diagnostic(worker, reason ? reason : "Target exception. Inspect the panes; Pass delivers the exception to the target.");
            } else if (event.kind == XXWIDGETS_DEBUGGER_EVENT_STOPPED && event.backend_kind == XXDEBUG_EVENT_INPUT_REQUIRED)
                diagnostic(worker, "Target requests input; use the console frontend for interactive target input.");
        }
    }
    read_output(worker);
    status = xxwidgets_debugger_session_get_state(worker->session, &worker->current.state);
    if (status != XXWIDGETS_OK) {
        session_error(worker, status);
        if (worker->current.tracing) trace_finish(worker, "Trace stopped: debugger error");
        return;
    }
    if (!worker->step_intent || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_RUNNING) worker->steps_left = 0;
    if (previous != worker->current.state && !worker->current.tracing) worker->dirty = 1;
    if (worker->current.ending && worker->pending_trace_interrupt && ++worker->end_interrupt_waits >= 250) {
        diagnostic(worker, "Cannot acknowledge the trace interrupt before detaching. The target remains attached; retry End.");
        worker->current.ending = worker->quit_after_end = 0;
        allow_commands(worker);
    }
    if (worker->current.ending && worker->current.state != XXWIDGETS_DEBUGGER_SESSION_RUNNING) request_end(worker, worker->quit_after_end);
    if (worker->session && !worker->current.tracing && worker->refresh && worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
        (void)xxwidgets_debugger_session_get_software_breakpoint_encodings(worker->session, worker->selected_tid, &worker->current.software_encodings);
        xxdebug_page_info page_info;
        worker->current.memory_pages = xxwidgets_debugger_xxdebug_page_info_ex(worker->adapter, &page_info, &worker->current.page_issue);
        worker->current.memory_page_count = page_info.page_count;
        worker->current.page_stats = xxwidgets_debugger_xxdebug_page_stats(worker->adapter);
        worker->current.memory_reason = page_info.reason;
        memset(worker->current.breakpoint_support, 0, sizeof(worker->current.breakpoint_support));
        for (int type = 0; type < XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT; ++type)
            for (int access = 0; access < 4; ++access)
                (void)xxwidgets_debugger_session_get_breakpoint_support(worker->session, worker->selected_tid, (xxwidgets_debugger_breakpoint_type)type,
                                                                        (xxwidgets_debugger_breakpoint_access)access, &worker->current.breakpoint_support[type][access]);
        (void)xxwidgets_debugger_session_list_breakpoint_info(worker->session, NULL, 0, &worker->current.breakpoint_count);
        /* The terminal follows PC in both Disasm and unpinned Hex.
         * Retain register and stack selection only within the same thread. */
        int keep_rows = worker->refresh == REFRESH_STOP && worker->keep_step_views == CX_STEP_KEEP_ROWS &&
                        worker->current.snapshot.valid && worker->current.snapshot.tid == worker->selected_tid;
        cxdebugger_capture_mode mode = CX_CAPTURE_STOP;
        if (worker->refresh == REFRESH_BREAKPOINTS) mode = CX_CAPTURE_BREAKPOINT;
        else if (worker->refresh == REFRESH_THREAD) {
            if (worker->current.hex_pinned) mode = CX_CAPTURE_PINNED_THREAD;
        } else if (worker->keep_step_views == CX_STEP_KEEP_VIEWS)
            mode = worker->current.hex_pinned ? CX_CAPTURE_PINNED_STEP : CX_CAPTURE_STEP;
        else if (worker->current.hex_pinned) mode = CX_CAPTURE_PINNED_HEX;
        worker->keep_step_views = 0;
        status = cxdebugger_snapshot_refresh(worker->session, worker->selected_tid, &worker->current.snapshot, mode);
        if (keep_rows && worker->current.snapshot.valid) worker->current.snapshot.stepped = 1;
        if (status != XXWIDGETS_OK && !worker->current.diagnostic[0])
            diagnostic(worker, worker->current.snapshot.error.message[0] ? worker->current.snapshot.error.message : xxwidgets_status_string(status));
        capture_comments(worker);
        ++worker->current.snapshot_revision;
        if (worker->refresh == REFRESH_STOP) ++worker->current.stop_revision;
        worker->refresh = 0;
        worker->dirty = 1;
    }
}

#ifdef CXDEBUGGER_SYMBOLS
static cx_breakpoint_row *capture_breakpoint_rows(cxdebugger_worker *worker, size_t *count)
{
    size_t n = worker->current.breakpoint_count, received = 0;
    if (!worker->preview_strings || !worker->session || !n || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_STOPPED) return NULL;
    xxwidgets_debugger_breakpoint_info *info = calloc(n, sizeof(*info));
    cx_breakpoint_row *rows = calloc(n, sizeof(*rows));
    if (!info || !rows || xxwidgets_debugger_session_list_breakpoint_info(worker->session, info, n, &received) != XXWIDGETS_OK || received > n)
        goto failed;
    for (size_t i = 0; i < received; ++i) {
        cx_breakpoint_row *row = &rows[i];
        row->info = info[i];
        if (!info[i].enabled && info[i].spec.type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE)
            row->patch_lost = xxdebug_breakpoint_patch_lost(worker->debugger, (uint32_t)info[i].id);
        const char *condition = xxdebug_get_breakpoint_condition(worker->debugger, (uint32_t)info[i].id);
        const char *message = xxdebug_get_breakpoint_log(worker->debugger, (uint32_t)info[i].id);
        if (message) snprintf(row->log_template, sizeof(row->log_template), "%s", message);
        if (condition) snprintf(row->condition, sizeof(row->condition), "%s", condition);
        if (info[i].spec.type == XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE)
            xxwidgets_debugger_session_get_breakpoint_encoding(worker->session, info[i].id, &row->encoding);
        if (xxwidgets_debugger_session_get_breakpoint_policy(worker->session, info[i].id, &row->policy, &row->hits) != XXWIDGETS_OK)
            goto failed;
        if (worker->emulate) {
            const char *name = guest_export(worker, info[i].spec.address);
            if (name) snprintf(row->symbol, sizeof(row->symbol), "%s", name);
        } else cx_symbols_name(&worker->symbols, info[i].spec.address, row->symbol);
    }
    free(info);
    *count = received;
    return rows;
failed:
    free(info);
    free(rows);
    diagnostic(worker, "Cannot read the breakpoint list.");
    return NULL;
}
#endif

static void publish(cxdebugger_worker *worker)
{
    if (!worker->dirty) return;
#ifdef CXDEBUGGER_SYMBOLS
    int replace = worker->current.snapshot_revision != worker->published.snapshot_revision;
    size_t count = 0;
    size_t bp_count = 0;
    cx_breakpoint_row *bp_rows = replace ? capture_breakpoint_rows(worker, &bp_count) : NULL;
    if (replace) {
        worker->current.memory_enabled = 0;
        for (size_t i = 0; i < bp_count; ++i)
            if (bp_rows[i].info.enabled && bp_rows[i].info.spec.type == XXWIDGETS_DEBUGGER_BREAKPOINT_MEMORY &&
                bp_rows[i].info.spec.access != XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE)
                worker->current.memory_enabled = 1;
    }
    cx_module_row *rows = replace ? cx_symbols_rows(&worker->symbols, &count) : NULL;
    if (replace) {
        const cxdebugger_snapshot *snapshot = &worker->current.snapshot;
        worker->current.has_modules = count != 0;
        worker->current.main_mapping_id = worker->symbols.main.mapping_id;
        worker->current.pc_module_symbols = 0;
        worker->current.pc_module_base = 0;
        if (snapshot->valid) {
            uint64_t pc = snapshot->target.pc;
            for (size_t i = 0; i < count; ++i) {
                if (pc < rows[i].base || pc - rows[i].base >= rows[i].size) continue;
                worker->current.pc_module_base = rows[i].base;
                worker->current.pc_module_symbols = rows[i].loaded || rows[i].can_load;
                break;
            }
        }
    }
#endif
    xx_mutex_lock(worker->mutex);
#ifdef CXDEBUGGER_SYMBOLS
    if (worker->pending_list) {
        cx_symbol_list_free(worker->published_symbols);
        worker->published_symbols = worker->pending_list;
        worker->pending_list = NULL;
    }
    if (replace) {
        free(worker->modules);
        free(worker->breakpoint_rows);
        worker->breakpoint_rows = bp_rows;
        worker->breakpoint_rows_count = bp_count;
        worker->modules = rows;
        worker->module_count = count;
    }
#endif
    ++worker->current.sequence;
    worker->published = worker->current;
    xx_mutex_unlock(worker->mutex);
    worker->dirty = 0;
}

static void free_command(owned_command *owned)
{
    if (!owned) return;
    if (owned->argv) {
        for (int i = 0; i < owned->command.argc; ++i) free(owned->argv[i]);
        free(owned->argv);
    }
    /* Only an unadopted macOS bootstrap owns a backend here. */
    if (owned->target.debugger) xxdebug_destroy(owned->target.debugger);
#ifndef _WIN32
    if (owned->prepared && owned->target.output_fd >= 0) close(owned->target.output_fd);
#endif
    free(owned);
}

static int worker_main(void *context)
{
    cxdebugger_worker *worker = context;
    worker->current.worker_thread_id = xx_thread_current_id();
    worker->dirty = 1;
    publish(worker);
    for (;;) {
        owned_command *command = NULL;
        int stop;
        xx_mutex_lock(worker->mutex);
        stop = worker->force_stop;
#ifdef CXDEBUGGER_SYMBOLS
        int reload = worker->symbols_pending, manual = worker->manual_load;
        cx_symbol_options options;
        if (reload) options = worker->requested_symbols;
        worker->symbols_pending = 0;
#endif
#ifdef __linux__
        worker->events = worker->rules.events;
#endif
        if (!stop && worker->count && !worker->bootstrapping) {
            command = worker->queue[worker->head];
            worker->head = (worker->head + 1) % COMMAND_CAPACITY;
            --worker->count;
            worker->busy = 1;
        }
        xx_mutex_unlock(worker->mutex);
#ifdef CXDEBUGGER_SYMBOLS
        if (reload && !stop) {
            cx_symbols_configure(&worker->symbols, &options, manual);
            if (worker->session && worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED && !worker->current.tracing) {
                capture_comments(worker);
                ++worker->current.snapshot_revision;
                worker->dirty = 1;
            }
        }
#endif
        if (stop) {
            release_target(worker);
            worker->current.finished = 1;
            worker->dirty = 1;
        } else {
            if (command) {
#ifdef __linux__
                configure_events(worker);
#endif
                perform_command(worker, command);
#ifdef __linux__
                if (worker->current.state == XXWIDGETS_DEBUGGER_SESSION_STOPPED) {
                    switch (command->command.kind) {
                        case CXDEBUGGER_COMMAND_BREAKPOINT:
#ifdef CXDEBUGGER_SYMBOLS
                        case CXDEBUGGER_COMMAND_BP_NEW_CONDITION:
                        case CXDEBUGGER_COMMAND_BP_NEW_LOG:
                        case CXDEBUGGER_COMMAND_WATCH_ADD:
                        case CXDEBUGGER_COMMAND_BP_EDIT:
#endif
                            sync_watches(worker, 1);
                            sync_modules(worker, NULL);
                            configure_events(worker);
                            break;
                        default: break;
                    }
                }
#endif
                worker->current.completed_command = command->id;
            }
            tick(worker, command != NULL);
        }
        publish(worker);
        if (command) {
            free_command(command);
            xx_mutex_lock(worker->mutex);
            worker->busy = 0;
            xx_mutex_unlock(worker->mutex);
        }
        if (worker->current.finished) break;
        /* Emulator work is sliced; test the queue between every slice.
         * Native waits and stopped sessions sleep on the command wakeup. */
        if (worker->current.tracing && !worker->trace_pending) continue;
#ifdef __linux__
        if (!worker->emulate && worker->current.state == XXWIDGETS_DEBUGGER_SESSION_RUNNING &&
            (monitoring_modules(worker) || xxwidgets_debugger_xxdebug_monitoring(worker->adapter))) continue;
#endif
        if (!worker->emulate || worker->current.state != XXWIDGETS_DEBUGGER_SESSION_RUNNING)
            (void)xx_semaphore_wait(worker->wake, worker->current.state == XXWIDGETS_DEBUGGER_SESSION_RUNNING ? (worker->steps_left ? 1 : 4) : 16);
    }
    /* Forced shutdown cancels commands which have not run yet. */
    for (;;) {
        owned_command *command = NULL;
        xx_mutex_lock(worker->mutex);
        if (worker->count) {
            command = worker->queue[worker->head];
            worker->head = (worker->head + 1) % COMMAND_CAPACITY;
            --worker->count;
        }
        xx_mutex_unlock(worker->mutex);
        if (!command) break;
        free_command(command);
    }
    return 0;
}

static xxwidgets_status copy_command(const cxdebugger_worker_command *command, owned_command **out)
{
    owned_command *copy;
    size_t bytes = 0;
    *out = NULL;
    if (!command || command->kind < CXDEBUGGER_COMMAND_LAUNCH || command->kind > CXDEBUGGER_COMMAND_RESTART_EMULATED || command->argc < 0 || command->argc > 65535 ||
        (command->argc && !command->argv))
        return XXWIDGETS_INVALID_ARGUMENT;
    if (command->kind == CXDEBUGGER_COMMAND_LAUNCH || command->kind == CXDEBUGGER_COMMAND_RESTART_EMULATED) {
        const xxwidgets_debugger_project_settings *project = &command->project;
        if (!memchr(project->program, 0, sizeof(project->program)) || !project->program[0] || !memchr(project->arguments, 0, sizeof(project->arguments)) ||
            !memchr(project->working_directory, 0, sizeof(project->working_directory)) || (project->emulate != 0 && project->emulate != 1 &&
             !(project->emulate == XXWIDGETS_DEBUGGER_ENGINE_KVM &&
               (project->format == XXWIDGETS_DEBUGGER_FORMAT_COM || project->format == XXWIDGETS_DEBUGGER_FORMAT_MZ))) ||
            project->format < XXWIDGETS_DEBUGGER_FORMAT_AUTO || project->format > XXWIDGETS_DEBUGGER_FORMAT_LAST ||
            (!project->emulate && project->format != XXWIDGETS_DEBUGGER_FORMAT_AUTO) || project->breakpoint < XXWIDGETS_DEBUGGER_BREAK_ENTRY_POINT ||
            project->breakpoint > XXWIDGETS_DEBUGGER_BREAK_PROCESS_CREATION)
            return XXWIDGETS_INVALID_ARGUMENT;
    }
    if (command->kind == CXDEBUGGER_COMMAND_ATTACH && (!command->pid || command->project.emulate)) return XXWIDGETS_INVALID_ARGUMENT;
#ifdef CXDEBUGGER_SYMBOLS
    if (command->kind == CXDEBUGGER_COMMAND_WATCH_ADD &&
        (command->breakpoint_type != XXWIDGETS_DEBUGGER_BREAKPOINT_HARDWARE ||
         command->breakpoint_access == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE ||
         command->address > UINT64_MAX - (command->breakpoint_size - 1u))) return XXWIDGETS_INVALID_ARGUMENT;
#endif
    if (command->kind == CXDEBUGGER_COMMAND_BREAKPOINT
#ifdef CXDEBUGGER_SYMBOLS
        || command->kind == CXDEBUGGER_COMMAND_BP_EDIT || command->kind == CXDEBUGGER_COMMAND_BP_NEW_CONDITION
        || command->kind == CXDEBUGGER_COMMAND_BP_NEW_LOG || command->kind == CXDEBUGGER_COMMAND_WATCH_ADD
#endif
    ) {
        if (command->software_encoding < XXWIDGETS_DEBUGGER_SW_DEFAULT || command->software_encoding > XXWIDGETS_DEBUGGER_SW_HLT ||
            (command->software_encoding != XXWIDGETS_DEBUGGER_SW_DEFAULT && command->breakpoint_type != XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE))
            return XXWIDGETS_INVALID_ARGUMENT;
        if (command->breakpoint_policy.mode < XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS || command->breakpoint_policy.mode > XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT ||
            (command->breakpoint_policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_COUNT && !command->breakpoint_policy.count))
            return XXWIDGETS_INVALID_ARGUMENT;
        if (command->breakpoint_type < XXWIDGETS_DEBUGGER_BREAKPOINT_SOFTWARE || command->breakpoint_type >= XXWIDGETS_DEBUGGER_BREAKPOINT_TYPE_COUNT ||
            command->breakpoint_access < XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE || command->breakpoint_access > XXWIDGETS_DEBUGGER_BREAKPOINT_READ_WRITE)
            return XXWIDGETS_INVALID_ARGUMENT;
        if (command->breakpoint_access == XXWIDGETS_DEBUGGER_BREAKPOINT_EXECUTE) {
            if (command->breakpoint_size > 1) return XXWIDGETS_INVALID_ARGUMENT;
        } else if (command->address_is_pc ||
                   !(command->breakpoint_size == 1 || command->breakpoint_size == 2 || command->breakpoint_size == 4 || command->breakpoint_size == 8))
            return XXWIDGETS_INVALID_ARGUMENT;
    }
    if (command->kind == CXDEBUGGER_COMMAND_TRACE &&
        (!command->trace.instruction_limit || (command->trace.write_file != 0 && command->trace.write_file != 1) ||
         !memchr(command->trace.file_path, 0, sizeof(command->trace.file_path)) || !memchr(command->trace.format, 0, sizeof(command->trace.format)) ||
         (command->trace.write_file && (!command->trace.file_path[0] || !command->trace.format[0]))))
        return XXWIDGETS_INVALID_ARGUMENT;
    copy = calloc(1, sizeof(*copy));
    if (!copy) return XXWIDGETS_OUT_OF_MEMORY;
    copy->command = *command;
    if (copy->command.kind == CXDEBUGGER_COMMAND_BREAKPOINT) {
        if (copy->command.breakpoint_policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ALWAYS) copy->command.breakpoint_policy.count = 0;
        else if (copy->command.breakpoint_policy.mode == XXWIDGETS_DEBUGGER_BREAKPOINT_HIT_ONESHOT) copy->command.breakpoint_policy.count = 1;
    }
    copy->command.argv = NULL;
    copy->target.output_fd = -1;
    if (command->argc) {
        copy->argv = calloc((size_t)command->argc + 1, sizeof(*copy->argv));
        if (!copy->argv) {
            free_command(copy);
            return XXWIDGETS_OUT_OF_MEMORY;
        }
        for (int i = 0; i < command->argc; ++i) {
            if (!command->argv[i]) {
                free_command(copy);
                return XXWIDGETS_INVALID_ARGUMENT;
            }
            size_t length = strlen(command->argv[i]);
            if (length >= ARGUMENT_BYTES_LIMIT - bytes) {
                free_command(copy);
                return XXWIDGETS_BUFFER_TOO_SMALL;
            }
            bytes += length + 1;
            copy->argv[i] = malloc(length + 1);
            if (!copy->argv[i]) {
                free_command(copy);
                return XXWIDGETS_OUT_OF_MEMORY;
            }
            memcpy(copy->argv[i], command->argv[i], length + 1);
        }
        copy->command.argv = (const char *const *)copy->argv;
    }
    *out = copy;
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_worker_create(cxdebugger_worker **out)
{
    return cxdebugger_worker_create_with_store(out, NULL);
}

xxwidgets_status cxdebugger_worker_create_with_store(cxdebugger_worker **out, const cx_breakpoint_store *store)
{
    cxdebugger_worker *worker;
    if (!out || (store && (!store->load || !store->save || !store->close))) return XXWIDGETS_INVALID_ARGUMENT;
    *out = NULL;
    worker = calloc(1, sizeof(*worker));
    if (!worker) return XXWIDGETS_OUT_OF_MEMORY;
    worker->store = store;
    cxdebugger_trace_writer_init(&worker->trace_writer);
    worker->output_fd = -1;
    worker->mutex = xx_mutex_create();
    worker->wake = xx_semaphore_create(0);
    if (!worker->mutex || !worker->wake) {
        xx_semaphore_destroy(worker->wake);
        xx_mutex_destroy(worker->mutex);
        free(worker);
        return XXWIDGETS_OUT_OF_MEMORY;
    }
    worker->thread = xx_thread_create(worker_main, worker);
    if (!worker->thread) {
        xx_semaphore_destroy(worker->wake);
        xx_mutex_destroy(worker->mutex);
        free(worker);
        return XXWIDGETS_PLATFORM_ERROR;
    }
    *out = worker;
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_worker_submit(cxdebugger_worker *worker, const cxdebugger_worker_command *command, uint64_t *id)
{
    owned_command *owned;
    xxwidgets_status status;
    if (id) *id = 0;
    if (!worker || !id) return XXWIDGETS_INVALID_ARGUMENT;
    status = copy_command(command, &owned);
    if (status != XXWIDGETS_OK) return status;
    xx_mutex_lock(worker->mutex);
    if (worker->force_stop || worker->quitting || worker->published.finished || worker->bootstrapping || worker->count == COMMAND_CAPACITY) {
        xx_mutex_unlock(worker->mutex);
        free_command(owned);
        return XXWIDGETS_BUSY;
    }
#ifdef __APPLE__
    if ((command->kind == CXDEBUGGER_COMMAND_LAUNCH && !command->project.emulate) || command->kind == CXDEBUGGER_COMMAND_ATTACH) {
        if (worker->busy || worker->count ||
            (worker->published.has_target && worker->published.state != XXWIDGETS_DEBUGGER_SESSION_EMPTY &&
             worker->published.state != XXWIDGETS_DEBUGGER_SESSION_EXITED)) {
            xx_mutex_unlock(worker->mutex);
            free_command(owned);
            return XXWIDGETS_BUSY;
        }
        worker->bootstrapping = 1;
        xx_mutex_unlock(worker->mutex);
        /* Darwin's PT_DENY_ATTACH recovery requires main-thread startup.
         * No worker can observe this object before the handoff below. */
        open_target(owned, &owned->target, NULL);
        owned->prepared = 1;
        xx_mutex_lock(worker->mutex);
        worker->bootstrapping = 0;
    }
#endif
    owned->id = ++worker->next_command;
    worker->queue[(worker->head + worker->count) % COMMAND_CAPACITY] = owned;
    ++worker->count;
    if (command->kind == CXDEBUGGER_COMMAND_QUIT) worker->quitting = 1;
    *id = owned->id;
    (void)xx_semaphore_post(worker->wake, 1);
    xx_mutex_unlock(worker->mutex);
    return XXWIDGETS_OK;
}

xxwidgets_status cxdebugger_worker_poll(cxdebugger_worker *worker, cxdebugger_worker_update *update, int *changed)
{
    if (changed) *changed = 0;
    if (!worker || !update || !changed) return XXWIDGETS_INVALID_ARGUMENT;
    /* GUI polling must not block behind publication, even its short copy. */
    if (!xx_mutex_trylock(worker->mutex)) return XXWIDGETS_OK;
    if (worker->published.sequence != worker->delivered_sequence) {
        *update = worker->published;
        worker->delivered_sequence = worker->published.sequence;
        *changed = 1;
    }
    xx_mutex_unlock(worker->mutex);
    return XXWIDGETS_OK;
}

void cxdebugger_worker_destroy(cxdebugger_worker *worker)
{
    if (!worker) return;
    xx_mutex_lock(worker->mutex);
    worker->force_stop = 1;
    (void)xx_semaphore_post(worker->wake, 1);
    xx_mutex_unlock(worker->mutex);
    (void)xx_thread_join(worker->thread, NULL);
#ifdef CXDEBUGGER_SYMBOLS
    free(worker->modules);
    free(worker->breakpoint_rows);
    cx_symbol_list_free(worker->pending_list);
    cx_symbol_list_free(worker->published_symbols);
#endif
    xx_semaphore_destroy(worker->wake);
    xx_mutex_destroy(worker->mutex);
    free(worker);
}
