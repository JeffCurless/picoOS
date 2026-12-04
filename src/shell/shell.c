/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 *
 * This software is licensed under the MIT License, subject to the Commons Clause
 * License Condition v1.0. You may use, copy, modify, and distribute this software,
 * but you may not sell the software itself, offer it as a paid service, or use it
 * in a product or service whose value derives substantially from the software
 * without prior written permission from the copyright holder.
 */

#include "shell.h"
#include "../kernel/task.h"
#include "../kernel/sched.h"
#include "../kernel/mem.h"
#include "../kernel/vfs.h"
#include "../kernel/fs.h"
#include "../kernel/syscall.h"
#include "../kernel/sync.h"
#include "../apps/app_table.h"

#include "../kernel/arch.h"   /* SDK wrappers + host stubs */

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>   /* strtol */

/* -------------------------------------------------------------------------
 * Version — defined by CMakeLists.txt via target_compile_definitions
 * ------------------------------------------------------------------------- */
#ifdef PICOOS_WIFI_AP_ENABLE
#  include "../kernel/netcon.h"
#  define NETCON_CONNECTED()  netcon_connected()
#else
#  define NETCON_CONNECTED()  false
#endif
#include "../kernel/dev.h"   /* dev_console_poll; DEV_DISPLAY, IOCTL_DISP_* */
#ifdef PICOOS_DISPLAY_ENABLE
#include "../drivers/display.h"
#endif

/* -------------------------------------------------------------------------
 * Command table
 * ------------------------------------------------------------------------- */
static shell_cmd_t cmd_table[SHELL_MAX_CMDS];
static int         cmd_count = 0;

/* -------------------------------------------------------------------------
 * shell_print / shell_println
 * ------------------------------------------------------------------------- */
void shell_print(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    bool locked = dev_console_lock();
    vprintf(fmt, args);
    dev_console_unlock(locked);
    va_end(args);
}

void shell_println(const char *s)
{
    shell_print("%s\r\n", s);
}

/* -------------------------------------------------------------------------
 * shell_register_cmd
 * ------------------------------------------------------------------------- */
int shell_register_cmd(const shell_cmd_t *cmd)
{
    if (cmd == NULL || cmd_count >= (int)SHELL_MAX_CMDS) {
        return -1;
    }
    cmd_table[cmd_count++] = *cmd;
    return 0;
}

/* =========================================================================
 * Built-in command handlers
 * ========================================================================= */

/* --- help ---------------------------------------------------------------- */
static int cmd_help(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_println("Available commands:");
    for (int i = 0; i < cmd_count; i++) {
        shell_print("  %-12s  %s\r\n", cmd_table[i].name, cmd_table[i].help);
    }
    return 0;
}

/* app_stack_size — the stack an app_table[] entry asks for; 0 means the
 * kernel default.  Used by every launcher (run, AUTORUN=, BUTTONx=). */
static uint32_t app_stack_size(const app_entry_t *app)
{
    return (app->stack_size != 0u) ? app->stack_size : (uint32_t)DEFAULT_STACK_SIZE;
}

/* --- ps ------------------------------------------------------------------ */
static int cmd_ps(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_println("PID  NAME             THREADS  ALIVE");
    shell_println("---  ---------------  -------  -----");
    for (int i = 0; i < MAX_PROCESSES; i++) {
        pcb_t *p = task_get_process_slot(i);
        if (p == NULL) { continue; }
        shell_print("%-4u %-16s %-8u %s\r\n",
                    (unsigned)p->pid, p->name, (unsigned)p->thread_count,
                    p->alive ? "yes" : "no");
    }
    return 0;
}

/* --- threads ------------------------------------------------------------- */
/* state_name — return a short human-readable string for a thread state.
 * Used by cmd_threads to format the 'threads' command output table. */
static const char *state_name(thread_state_t s)
{
    switch (s) {
    case THREAD_NEW:      return "NEW";
    case THREAD_READY:    return "READY";
    case THREAD_RUNNING:  return "RUNNING";
    case THREAD_BLOCKED:  return "BLOCKED";
    case THREAD_SLEEPING: return "SLEEPING";
    case THREAD_ZOMBIE:   return "ZOMBIE";
    default:              return "UNKNOWN";
    }
}

/* format_cpu_time — convert microseconds to a human-readable time string.
 * Picks the largest unit where the value is >= 1, with one decimal place
 * for all units above milliseconds. */
static void format_cpu_time(uint64_t us, char *buf, size_t buf_size)
{
    uint64_t ms = us / 1000u;
    if (ms < 1000u) {
        snprintf(buf, buf_size, "%llums", (unsigned long long)ms);
        return;
    }
    uint64_t t = us / 100000u;          /* tenths of a second */
    if (t < 600u) {                     /* < 60 s */
        snprintf(buf, buf_size, "%llu.%llus",
                 (unsigned long long)(t / 10u), (unsigned long long)(t % 10u));
        return;
    }
    t = us / 6000000u;                  /* tenths of a minute */
    if (t < 600u) {                     /* < 60 min */
        snprintf(buf, buf_size, "%llu.%llum",
                 (unsigned long long)(t / 10u), (unsigned long long)(t % 10u));
        return;
    }
    t = us / 360000000u;                /* tenths of an hour */
    if (t < 240u) {                     /* < 24 h */
        snprintf(buf, buf_size, "%llu.%lluh",
                 (unsigned long long)(t / 10u), (unsigned long long)(t % 10u));
        return;
    }
    t = us / 8640000000u;               /* tenths of a day */
    snprintf(buf, buf_size, "%llu.%llud",
             (unsigned long long)(t / 10u), (unsigned long long)(t % 10u));
}

static int cmd_threads(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* STACK is high-water mark / size in bytes (task_stack_used). */
    shell_println("TID  PID  PRI  CORE  STATE     Time    STACK      NAME            CANARY");
    shell_println("---  ---  ---  ----  --------  ------  ---------  ---------------  --------");
    for (int i = 0; i < MAX_THREADS; i++) {
        tcb_t *t = task_get_thread_slot(i);
        if (t == NULL) { continue; }
        uint32_t *canary_ptr = (uint32_t *)t->stack_base;
        const char *stack_str = (*canary_ptr == STACK_CANARY) ? "OK" : "OVERFLOW";
        char time_buf[16];   /* longest: "213503982.3d" */
        format_cpu_time(t->cpu_time_us, time_buf, sizeof(time_buf));
        const char *core_str = (t->affinity == THREAD_AFFINITY_ANY) ? "*"
                             : (t->affinity == THREAD_AFFINITY_C0)  ? "0"
                             :                                         "1";
        char stack_buf[24];  /* "used/size", e.g. "1236/2048" */
        snprintf(stack_buf, sizeof(stack_buf), "%u/%u",
                 (unsigned)task_stack_used(t), (unsigned)t->stack_size);
        shell_print("%-4u %-4u %-4u %-5s %-9s %-7s %-10s %-16s %s\r\n",
                    (unsigned)t->tid, (unsigned)t->pid, (unsigned)t->priority,
                    core_str,
                    state_name(t->state),
                    time_buf,
                    stack_buf,
                    t->name,
                    stack_str);
    }
    return 0;
}

/* --- stacks ------------------------------------------------------------- */
/* Deepest stack use per thread name: threads that have exited (recorded by
 * task_free_thread) merged with the threads alive now.  `stacks reset`
 * forgets the exited ones. */
static int cmd_stacks(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
        task_stack_stats_reset();
        shell_println("stacks: exited-thread peaks cleared");
        return 0;
    }

    /* Static: 24 entries of 28 B is too much for the shell's 2 KB stack. */
    static stack_stat_t rows[STACK_STATS_MAX + MAX_THREADS];
    static uint32_t     live[STACK_STATS_MAX + MAX_THREADS];
    uint32_t dropped = 0u;
    int n = task_stack_stats(rows, STACK_STATS_MAX, &dropped);
    for (int i = 0; i < n; i++) {
        live[i] = 0u;
    }

    /* Merge the live threads (unlocked, like `threads`). */
    for (int s = 0; s < MAX_THREADS; s++) {
        tcb_t *t = task_get_thread_slot(s);
        if (t == NULL || t->stack_base == NULL) {
            continue;
        }
        uint32_t used = task_stack_used(t);
        int k = 0;
        while (k < n && strncmp(rows[k].name, t->name, sizeof(rows[k].name)) != 0) {
            k++;
        }
        if (k == n) {
            if (n >= (int)(sizeof(rows) / sizeof(rows[0]))) {
                continue;
            }
            memset(&rows[n], 0, sizeof(rows[n]));
            memcpy(rows[n].name, t->name, sizeof(rows[n].name) - 1u);  /* both 16 B */
            live[n] = 0u;
            n++;
        }
        live[k]++;
        if (used >= rows[k].peak) {
            rows[k].peak = used;
            rows[k].size = t->stack_size;
        }
    }

    shell_println("NAME             PEAK   SIZE   USE%  EXITED  LIVE");
    shell_println("---------------  -----  -----  ----  ------  ----");
    for (int i = 0; i < n; i++) {
        unsigned pct = rows[i].size ? (unsigned)((rows[i].peak * 100u) / rows[i].size) : 0u;
        shell_print("%-16s %-6u %-6u %3u%%  %-7u %u\r\n",
                    rows[i].name, (unsigned)rows[i].peak, (unsigned)rows[i].size,
                    pct, (unsigned)rows[i].exits, (unsigned)live[i]);
    }
    if (dropped > 0u) {
        shell_print("(%u exited thread name(s) not recorded: table full)\r\n",
                    (unsigned)dropped);
    }
    return 0;
}

/* --- kill --------------------------------------------------------------- */
static int cmd_kill(int argc, char **argv)
{
    if (argc < 2) {
        shell_println("Usage: kill <tid>");
        return -1;
    }
    uint32_t tid = (uint32_t)strtol(argv[1], NULL, 10);
    tcb_t *t = task_find_thread(tid);
    if (t == NULL) {
        shell_print("kill: thread %u not found\r\n", (unsigned)tid);
        return -1;
    }
    if (PID_IS_KERNEL(t->pid)) {
        shell_print("kill: thread %u (%s) belongs to kernel process %u\r\n",
                    (unsigned)tid, t->name, (unsigned)t->pid);
        return -1;
    }
    /* Copy the name first: the TCB may be freed (and zeroed) right away. */
    char name[sizeof(t->name)];
    memcpy(name, t->name, sizeof(name));

    /* Never this thread: the shell is PID_SHELL, in the kernel range
     * refused above, so no self-kill handling is needed (SYS_KILL has it). */
    if (!task_kill_thread(tid)) {
        shell_print("kill: thread %u has just exited\r\n", (unsigned)tid);
        return -1;
    }
    shell_print("kill: thread %u (%s) killed\r\n", (unsigned)tid, name);
    /* If that was the process's last thread, close what it left open.
     * A thread that holds a kmutex dies only when it releases it; its
     * files are closed by the next vfs_open() instead. */
    vfs_reap_orphans();
    return 0;
}

/* --- killproc ----------------------------------------------------------- */
static int cmd_killproc(int argc, char **argv)
{
    if (argc < 2) {
        shell_println("Usage: killproc <pid>");
        return -1;
    }
    uint32_t pid = (uint32_t)strtol(argv[1], NULL, 10);
    if (PID_IS_KERNEL(pid)) {
        /* Killing the kernel process would take both idle threads and
         * wifi-poll with it; killing the shell leaves no way back. */
        shell_print("killproc: PIDs %u-%u are kernel processes\r\n",
                    PID_KERNEL_MIN, PID_KERNEL_MAX);
        return -1;
    }
    pcb_t *p = task_find_process(pid);
    if (p == NULL) {
        shell_print("killproc: process %u not found\r\n", (unsigned)pid);
        return -1;
    }
    shell_print("killproc: killing process %u (%s)\r\n",
                (unsigned)pid, p->name);
    if (!task_kill_process(pid)) {
        shell_print("killproc: process %u has just exited\r\n", (unsigned)pid);
        return -1;
    }
    if (CURRENT_TCB->state == THREAD_ZOMBIE) {
        sched_yield();   /* killed our own process: reaped, does not return */
    }
    int closed = vfs_reap_orphans();   /* its open files, if it is gone */
    if (closed > 0) {
        shell_print("killproc: closed %d open file(s)\r\n", closed);
    }
    return 0;
}

/* --- mem ----------------------------------------------------------------- */
static int cmd_mem(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    uint32_t used, free_bytes, largest;
    kmem_stats(&used, &free_bytes, &largest);

    shell_print("Kernel heap:\r\n");
    shell_print("  Used        : %u bytes\r\n",  (unsigned)used);
    shell_print("  Free        : %u bytes\r\n",  (unsigned)free_bytes);
    shell_print("  Largest free: %u bytes\r\n",  (unsigned)largest);

    /* Stack canary check for all threads. */
    shell_println("Thread stack canaries:");
    for (int i = 0; i < MAX_THREADS; i++) {
        tcb_t *t = task_get_thread_slot(i);
        if (t == NULL) { continue; }
        uint32_t *canary_ptr = (uint32_t *)t->stack_base;
        bool ok = (*canary_ptr == STACK_CANARY);
        shell_print("  TID %-3u %-14s  canary=%08X  %s\r\n",
                    (unsigned)t->tid, t->name,
                    (unsigned)*canary_ptr,
                    ok ? "OK" : "*** OVERFLOWED ***");
    }
    return 0;
}

/* --- ls ------------------------------------------------------------------ */
static int ls_callback(const fs_entry_t *entry)
{
    shell_print("  %-16s  %u bytes\r\n", entry->name, (unsigned)entry->size);
    return 0;
}

static int cmd_ls(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_println("Name              Size");
    shell_println("----------------  ----");
    fs_list(ls_callback);
    return 0;
}

/* --- cat ----------------------------------------------------------------- */
static int cmd_cat(int argc, char **argv)
{
    if (argc < 2) {
        shell_println("Usage: cat <file>");
        return -1;
    }

    int fd = vfs_open(argv[1], VFS_O_RDONLY);
    if (fd < 0) {
        shell_print("cat: cannot open '%s'\r\n", argv[1]);
        return -1;
    }

    uint8_t buf[128];
    int n;
    while ((n = vfs_read(fd, buf, sizeof(buf) - 1u)) > 0) {
        buf[n] = '\0';
        shell_print("%s", (char *)buf);
    }
    shell_println("");   /* newline after file content */
    vfs_close(fd);
    return 0;
}

/* --- fs ------------------------------------------------------------------ */

/* fs_name_fits — false (with a message) if name is too long to store.
 * fs_open() refuses such a name; this just says why instead of a bare
 * "cannot open".  Device paths (/dev/...) are all short enough. */
static bool fs_name_fits(const char *cmd, const char *name)
{
    const char *n = (name[0] == '/') ? name + 1 : name;
    if (strlen(n) < FS_NAME_MAX) {
        return true;
    }
    shell_print("%s: name '%s' is too long (max %u characters)\r\n",
                cmd, name, (unsigned)(FS_NAME_MAX - 1u));
    return false;
}

/* fs write <file>          — interactive multi-line mode (end with '.' alone)
 * fs write <file> <text>   — write a single line and newline, overwriting file
 * fs append <file> <text>  — append a line and newline to an existing file
 * fs format                — erase all files */
static int cmd_fs(int argc, char **argv)
{
    const char *sub = (argc >= 2) ? argv[1] : "";

    /* ---- fs write ---- */
    if (strcmp(sub, "write") == 0) {
        if (argc < 3) {
            shell_println("Usage: fs write <file> [text]");
            shell_println("       Without [text]: interactive multi-line mode.");
            shell_println("       End input with a single '.' on its own line.");
            return -1;
        }
        if (!fs_name_fits("fs write", argv[2])) {
            return -1;
        }

        /* Through the VFS, not fs_open(): vfs_open() first closes files a
         * dead process left open, one of which may hold the write buffer. */
        int fd = vfs_open(argv[2], VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
        if (fd < 0) {
            shell_print("fs write: cannot open '%s'\r\n", argv[2]);
            return -1;
        }

        int total = 0;

        if (argc >= 4) {
            /* Single-line mode: join remaining tokens with spaces, add newline. */
            char line[SHELL_LINE_MAX];
            line[0] = '\0';
            for (int i = 3; i < argc; i++) {
                if (i > 3) strncat(line, " ", sizeof(line) - strlen(line) - 1u);
                strncat(line, argv[i], sizeof(line) - strlen(line) - 1u);
            }
            strncat(line, "\n", sizeof(line) - strlen(line) - 1u);
            total = vfs_write(fd, (const uint8_t *)line, (uint32_t)strlen(line));
        } else {
            /* Multi-line interactive mode.  Read lines until '.' alone. */
            shell_print("Entering multi-line mode for '%s'.\r\n", argv[2]);
            shell_println("Type lines, then enter '.' alone to finish.");
            char line[SHELL_LINE_MAX];
            for (;;) {
                shell_print("> ");
                int n = shell_readline(line, sizeof(line));
                if (n == 1 && line[0] == '.') {
                    break;   /* sentinel: done */
                }
                /* Then the newline, as its own write: a full-length line
                 * (SHELL_LINE_MAX - 1 chars) leaves no room for it in line[]. */
                int w  = vfs_write(fd, (const uint8_t *)line, (uint32_t)n);
                int nl = (w >= 0) ? vfs_write(fd, (const uint8_t *)"\n", 1u) : -1;
                if (w < 0 || nl < 0) {
                    shell_println("fs write: write error (file full?)");
                    break;
                }
                total += w + nl;
            }
        }

        if (vfs_close(fd) != 0) {
            shell_print("fs write: flash commit failed for '%s'\r\n", argv[2]);
            return -1;
        }
        if (total < 0) {
            shell_print("fs write: failed writing to '%s'\r\n", argv[2]);
            return -1;
        }
        shell_print("fs write: wrote %d bytes to '%s'\r\n", total, argv[2]);
        return 0;
    }

    /* ---- fs append ---- */
    if (strcmp(sub, "append") == 0) {
        if (argc < 4) {
            shell_println("Usage: fs append <file> <text>");
            return -1;
        }
        if (!fs_name_fits("fs append", argv[2])) {
            return -1;
        }

        int fd = vfs_open(argv[2], VFS_O_WRONLY | VFS_O_CREAT | VFS_O_APPEND);
        if (fd < 0) {
            shell_print("fs append: cannot open '%s'\r\n", argv[2]);
            return -1;
        }

        char line[SHELL_LINE_MAX];
        line[0] = '\0';
        for (int i = 3; i < argc; i++) {
            if (i > 3) strncat(line, " ", sizeof(line) - strlen(line) - 1u);
            strncat(line, argv[i], sizeof(line) - strlen(line) - 1u);
        }
        strncat(line, "\n", sizeof(line) - strlen(line) - 1u);

        int written = vfs_write(fd, (const uint8_t *)line,
                                (uint32_t)strlen(line));
        if (vfs_close(fd) != 0) {
            shell_print("fs append: flash commit failed for '%s'\r\n", argv[2]);
            return -1;
        }

        if (written < 0) {
            shell_print("fs append: failed writing to '%s'\r\n", argv[2]);
            return -1;
        }
        shell_print("fs append: appended %d bytes to '%s'\r\n",
                    written, argv[2]);
        return 0;
    }

    /* ---- fs format ---- */
    if (strcmp(sub, "format") == 0) {
        shell_println("Formatting filesystem — all files will be erased...");
        fs_format();
        shell_println("Format complete.");
        return 0;
    }

    shell_println("Usage: fs <write|append|format>");
    shell_println("  fs write <file> [text]   — create/overwrite (multi-line if no text)");
    shell_println("  fs append <file> <text>  — append a line to a file");
    shell_println("  fs format                — erase all files");
    return -1;
}

/* --- rm ------------------------------------------------------------------ */
static int cmd_rm(int argc, char **argv)
{
    if (argc < 2) {
        shell_println("Usage: rm <file>");
        return -1;
    }
    if (fs_delete(argv[1]) < 0) {
        shell_print("rm: '%s' not found\r\n", argv[1]);
        return -1;
    }
    shell_print("rm: deleted '%s'\r\n", argv[1]);
    return 0;
}

/* --- reboot -------------------------------------------------------------- */
static int cmd_reboot(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_println("Rebooting...");
    watchdog_reboot(0u, 0u, 0u);
    /* Not reached. */
    for (;;) {}
    return 0;
}

/* --- update -------------------------------------------------------------- */
static int cmd_update(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_println("Rebooting into USB BOOTSEL mode...");
    reset_usb_boot(0u, 0u);
    /* Not reached. */
    for (;;) {}
    return 0;
}

/* --- trace ---------------------------------------------------------------
 * The scheduler records events into a ring under its own lock (sched.c);
 * this command starts and stops it and prints the ring from thread context.
 * ------------------------------------------------------------------------- */

/* Why a thread left the CPU: its state when the switch was recorded. */
static const char *trace_why(uint8_t state)
{
    switch (state) {
    case THREAD_RUNNING:  return "preempt/yield";
    case THREAD_SLEEPING: return "sleep";
    case THREAD_BLOCKED:  return "block";
    case THREAD_ZOMBIE:   return "exit";
    default:              return "?";
    }
}

/* trace_show — print the newest want events (0 = all kept), oldest first,
 * timed in ms from the first one printed.  Recording is paused while
 * printing, so the shell's own output does not push out what it shows. */
static void trace_show(uint32_t want)
{
    uint32_t first, end;
    bool was_on = sched_trace_info(NULL, NULL, NULL);
    sched_trace_pause(true);
    sched_trace_info(&first, &end, NULL);
    if (want != 0u && end - first > want) {
        first = end - want;
    }
    if (first == end) {
        shell_println("trace: no events (start with: trace on [name])");
    } else {
        shell_println("      ms  core  event");
    }

    uint32_t t0 = 0u;
    bool     have_t0 = false;
    for (uint32_t seq = first; seq < end; seq++) {
        trace_event_t e;
        if (!sched_trace_get(seq, &e)) {
            continue;
        }
        if (!have_t0) {
            t0      = e.time_us;
            have_t0 = true;
        }
        uint32_t dt = e.time_us - t0;   /* unsigned: correct across wrap */
        shell_print("%4lu.%03lu  c%u   ", (unsigned long)(dt / 1000u),
                    (unsigned long)(dt % 1000u), (unsigned)e.core);
        switch (e.type) {
        case TRACE_SWITCH:
            shell_print("%s(%lu) -> %s(%lu)  %s\r\n",
                        e.name[0] ? e.name : "-", (unsigned long)e.tid,
                        e.to_name, (unsigned long)e.to_tid,
                        trace_why(e.state));
            break;
        case TRACE_WAKE:
            shell_print("wake     %s(%lu)\r\n", e.name, (unsigned long)e.tid);
            break;
        case TRACE_UNBLOCK:
            shell_print("unblock  %s(%lu)\r\n", e.name, (unsigned long)e.tid);
            break;
        case TRACE_KILL:
            shell_print("kill     %s(%lu)\r\n", e.name, (unsigned long)e.tid);
            break;
        default:
            shell_print("event %u\r\n", (unsigned)e.type);
            break;
        }
    }

    if (was_on) {
        sched_trace_pause(false);
    }
}

static int cmd_trace(int argc, char **argv)
{
    if (argc < 2) {
        uint32_t    first, end;
        const char *filter;
        bool on = sched_trace_info(&first, &end, &filter);
        shell_print("trace: %s, %lu events recorded, %lu kept",
                    on ? "on" : "off", (unsigned long)end,
                    (unsigned long)(end - first));
        if (filter[0] != '\0') {
            shell_print(", threads named %s*", filter);
        }
        shell_print("\r\n");
        return 0;
    }
    if (strcmp(argv[1], "on") == 0) {
        sched_trace_start(argc > 2 ? argv[2] : NULL);
        if (argc > 2) {
            shell_print("Tracing threads named %s*.\r\n", argv[2]);
        } else {
            shell_println("Tracing all threads.");
        }
    } else if (strcmp(argv[1], "off") == 0) {
        sched_trace_pause(true);
        shell_println("Tracing stopped; 'trace show' prints the events.");
    } else if (strcmp(argv[1], "show") == 0) {
        trace_show(argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 10) : 0u);
    } else {
        shell_println("Usage: trace [on [name] | off | show [n]]");
        return -1;
    }
    return 0;
}

/* --- run ----------------------------------------------------------------- */
static int cmd_run(int argc, char **argv)
{
    if (argc < 2) {
        shell_println("Usage: run <appname> [arg]");
        shell_println("Available apps:");
        for (int i = 0; i < app_table_size; i++) {
            shell_print("  %s\r\n", app_table[i].name);
        }
        return 0;
    }

    const char *appname = argv[1];
    for (int i = 0; i < app_table_size; i++) {
        if (strcmp(app_table[i].name, appname) == 0) {
            /* PIDs 100..199 are for apps started with 'run'. */
            uint32_t pid = task_alloc_pid(PID_RANGE_RUN);

            /* If an extra argument was supplied, copy it to the kernel heap
             * and pass the pointer as the thread's arg.  The launched app
             * owns the allocation and must call kfree(arg) when done.
             * argv[2] points into the shell's line buffer which is reused
             * after cmd_run returns, so we must copy rather than alias. */
            char *app_arg = NULL;
            if (argc >= 3 && argv[2] != NULL) {
                size_t len = strlen(argv[2]);
                app_arg = (char *)kmalloc(len + 1u);
                if (app_arg != NULL) {
                    memcpy(app_arg, argv[2], len + 1u);
                }
            }

            pcb_t *proc = task_create_process(appname, pid);
            if (proc == NULL) {
                shell_println("run: cannot create process (pool full)");
                if (app_arg != NULL) { kfree(app_arg); }
                return -1;
            }
            tcb_t *t = task_create_thread(proc, appname,
                                          app_table[i].entry, app_arg,
                                          app_table[i].priority,
                                          app_stack_size(&app_table[i]));
            if (t == NULL) {
                shell_println("run: cannot create thread (pool or heap full, or stack_size below MIN_STACK_SIZE)");
                task_free_process(proc);
                if (app_arg != NULL) { kfree(app_arg); }
                return -1;
            }
            shell_print("run: started '%s' as PID %u TID %u\r\n",
                        appname, (unsigned)pid, (unsigned)t->tid);
            return 0;
        }
    }

    shell_print("run: app '%s' not found\r\n", appname);
    return -1;
}

/* =========================================================================
 * Built-in command table
 * ========================================================================= */
/* --- info ----------------------------------------------------------------- */
static int cmd_info(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    shell_print("\r\npicoOS v%u.%u.%u\r\n\n",
                PICOOS_VERSION_MAJOR, PICOOS_VERSION_MINOR, PICOOS_VERSION_EDIT);
    shell_print("Built On  : %s %s\r\n", __DATE__, __TIME__);
    shell_print("Compiler  : %s\r\n",    __VERSION__);
    shell_print("Platform  : " PICOOS_PLATFORM_STR "\r\n");
    shell_print("SRAM      : " PICOOS_SRAM_STR "\r\n");
    shell_print("Flash     : " PICOOS_FLASH_STR "\r\n");
    {
        uint32_t spin_used, spin_total;
        sync_spinlock_report(&spin_used, &spin_total);
        shell_print("Spinlocks : %u/%u claim-free HW slots in use\r\n",
                    (unsigned)spin_used, (unsigned)spin_total);
    }
#ifdef PICOOS_WIFI_ENABLE
    shell_print("WiFi      : CYW43 (enabled)\r\n");
#ifdef PICOOS_WIFI_AP_ENABLE
    shell_print("WiFi AP   : included\r\n");
#else
    shell_print("WiFi AP   : not in this build\r\n");
#endif
#endif
#ifdef PICOOS_BT_ENABLE
    shell_print("Bluetooth : CYW43 (enabled)\r\n");
#endif
#ifdef PICOOS_DISPLAY_ENABLE
    shell_print("Display   : %ux%u RGB332 ST7789\r\n", DISP_WIDTH, DISP_HEIGHT);
#endif
    return 0;
}

/* builtin_cmds — compile-time command table for all built-in shell commands.
 * Registered into cmd_table[] by shell_init() via shell_register_cmd().
 * Additional commands can be added at runtime from any module by calling
 * shell_register_cmd() directly — no changes to this table are required. */
static const shell_cmd_t builtin_cmds[] = {
    { "info",    "Show system information and version",         cmd_info    },
    { "help",    "List all commands",                          cmd_help    },
    { "ps",      "Show processes",                             cmd_ps      },
    { "threads", "Show all threads with state and CPU time",   cmd_threads },
    { "stacks",  "stacks [reset]  — deepest stack use per thread name, incl. exited", cmd_stacks },
    { "kill",    "kill <tid>  — kill a thread (not one in PIDs 1-9)", cmd_kill },
    { "killproc","killproc <pid>  — kill all threads in a process (not PIDs 1-9)", cmd_killproc },
    { "mem",     "Show heap usage and stack canary status",    cmd_mem     },
    { "ls",      "List filesystem contents",                   cmd_ls      },
    { "cat",     "cat <file>  — print file contents",          cmd_cat     },
    { "rm",      "rm <file>  — delete a file",                 cmd_rm      },
    { "fs",      "fs <write|append|format>  — filesystem ops", cmd_fs      },
    { "reboot",  "Reboot the system",                          cmd_reboot  },
    { "update",  "Reboot into USB BOOTSEL mode",               cmd_update  },
    { "trace",   "trace [on [name]|off|show [n]] — record scheduler events", cmd_trace   },
    { "run",     "run <appname>  — spawn an app thread",       cmd_run     },
};

#define BUILTIN_CMD_COUNT ((int)(sizeof(builtin_cmds) / sizeof(builtin_cmds[0])))

/* =========================================================================
 * Button-binding — config-driven app launch from display pack buttons
 *
 * Reads config.txt at startup for BUTTONA=, BUTTONB=, BUTTONX=, BUTTONY=
 * entries.  If any are present a background thread polls the buttons and
 * spawns the named app on a press edge, refusing to start a second instance.
 * All code is compiled only when PICOOS_DISPLAY_ENABLE is set.
 * ========================================================================= */
#ifdef PICOOS_DISPLAY_ENABLE

#define BTN_CFG_BUFSZ  256u
#define BTN_NAME_MAX    16u

typedef struct {
    uint8_t mask;                  /* DISP_BTN_A / B / X / Y             */
    char    appname[BTN_NAME_MAX]; /* NUL-terminated app name to launch  */
} btn_binding_t;

static btn_binding_t btn_bindings[4];
static int           btn_binding_count = 0;

/* parse_btn_config — extract BUTTONA/B/X/Y=<appname> lines from buf. */
static void parse_btn_config(const char *buf)
{
    static const struct { const char *key; size_t klen; uint8_t mask; } map[4] = {
        { "BUTTONA=", 8u, DISP_BTN_A },
        { "BUTTONB=", 8u, DISP_BTN_B },
        { "BUTTONX=", 8u, DISP_BTN_X },
        { "BUTTONY=", 8u, DISP_BTN_Y },
    };
    const char *p = buf;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        size_t line_len = (size_t)(eol - p);

        for (int i = 0; i < 4 && btn_binding_count < 4; i++) {
            if (line_len <= map[i].klen) continue;
            if (strncmp(p, map[i].key, map[i].klen) != 0) continue;
            size_t vlen = line_len - map[i].klen;
            if (vlen >= BTN_NAME_MAX) vlen = BTN_NAME_MAX - 1u;
            btn_bindings[btn_binding_count].mask = map[i].mask;
            memcpy(btn_bindings[btn_binding_count].appname, p + map[i].klen, vlen);
            btn_bindings[btn_binding_count].appname[vlen] = '\0';
            btn_binding_count++;
            break;
        }
        p = eol;
        while (*p == '\n' || *p == '\r') p++;
    }
}

/* btn_monitor_thread — polls buttons at 100 ms; launches bound app on press. */
static void btn_monitor_thread(void *arg)
{
    (void)arg;
    /* Read the actual hardware state into prev before entering the loop.
     * Without this, pins that float low before pull-ups are configured
     * appear "pressed" on the first poll, triggering a spurious launch. */
    uint8_t prev = 0u;
    dev_ioctl(DEV_DISPLAY, IOCTL_DISP_GET_BTNS, &prev);
    for (;;) {
        sys_sleep(100);

        uint8_t cur = 0u;
        dev_ioctl(DEV_DISPLAY, IOCTL_DISP_GET_BTNS, &cur);
        uint8_t pressed = cur & ~prev;   /* bits set only on the press edge */
        prev = cur;
        if (!pressed) continue;

        for (int i = 0; i < btn_binding_count; i++) {
            if (!(pressed & btn_bindings[i].mask)) continue;

            /* Check if the app is already running */
            bool running = false;
            for (int j = 0; j < MAX_PROCESSES; j++) {
                pcb_t *pr = task_get_process_slot(j);
                if (pr && pr->alive &&
                    strcmp(pr->name, btn_bindings[i].appname) == 0) {
                    running = true;
                    break;
                }
            }
            if (running) {
                shell_print("[shell] btn: '%s' already running\r\n",
                       btn_bindings[i].appname);
                continue;
            }

            /* Find entry point in app_table and launch */
            for (int j = 0; j < app_table_size; j++) {
                if (strcmp(app_table[j].name, btn_bindings[i].appname) != 0)
                    continue;
                pcb_t *proc = task_create_process(btn_bindings[i].appname,
                                                   task_alloc_pid(PID_RANGE_BUTTON));
                if (!proc) {
                    shell_print("[shell] btn: process pool full\r\n");
                    break;
                }
                tcb_t *t = task_create_thread(proc, btn_bindings[i].appname,
                                              app_table[j].entry, NULL,
                                              app_table[j].priority,
                                              app_stack_size(&app_table[j]));
                if (!t) {
                    shell_print("[shell] btn: thread pool full\r\n");
                    task_free_process(proc);
                    break;
                }
                shell_print("[shell] btn: started '%s' PID %u TID %u\r\n",
                       btn_bindings[i].appname, (unsigned)proc->pid, (unsigned)t->tid);
                break;
            }
        }
    }
}

/* shell_btn_init — read config.txt, parse button bindings, spawn monitor. */
static void shell_btn_init(void)
{
    int fd = vfs_open("config.txt", VFS_O_RDONLY);
    if (fd < 0) return;   /* no config file — nothing to do */

    char buf[BTN_CFG_BUFSZ];
    int n = vfs_read(fd, (uint8_t *)buf, sizeof(buf) - 1u);
    vfs_close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    parse_btn_config(buf);
    if (btn_binding_count == 0) return;

    /* Ensure GPIO pull-ups are configured — display_open() sets them.
     * Safe to call multiple times. */
    dev_open(DEV_DISPLAY);
    dev_ioctl(DEV_DISPLAY, IOCTL_DISP_CLEAR,  NULL);
    dev_ioctl(DEV_DISPLAY, IOCTL_DISP_FLUSH,  NULL);

    static const char     *btn_names[] = { "A",         "B",         "X",         "Y"         };
    static const uint8_t   btn_masks[] = { DISP_BTN_A,  DISP_BTN_B,  DISP_BTN_X,  DISP_BTN_Y };
    for (int i = 0; i < btn_binding_count; i++) {
        for (int k = 0; k < 4; k++) {
            if (btn_bindings[i].mask == btn_masks[k]) {
                shell_print("[shell] btn %s -> %s\r\n",
                            btn_names[k], btn_bindings[i].appname);
                break;
            }
        }
    }

    pcb_t *kproc = task_get_kernel_proc();
    if (!kproc) return;
    task_create_thread(kproc, "btn-mon", btn_monitor_thread,
                       NULL, 3u, DEFAULT_STACK_SIZE);
}

#endif /* PICOOS_DISPLAY_ENABLE */

/* =========================================================================
 * AUTORUN — config-driven app launch on boot
 *
 * Reads config.txt for an AUTORUN=<appname> entry.  If found, spawns the
 * named app after the shell initialises its command table but before the
 * interactive prompt appears.
 * ========================================================================= */

#define AUTORUN_CFG_BUFSZ  256u
#define AUTORUN_NAME_MAX    32u

static void shell_autorun_init(void)
{
    int fd = vfs_open("config.txt", VFS_O_RDONLY);
    if (fd < 0) return;

    char buf[AUTORUN_CFG_BUFSZ];
    int n = vfs_read(fd, (uint8_t *)buf, sizeof(buf) - 1u);
    vfs_close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    static const char key[] = "AUTORUN=";
    static const size_t klen = sizeof(key) - 1u;
    char appname[AUTORUN_NAME_MAX];
    appname[0] = '\0';

    const char *p = buf;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        size_t line_len = (size_t)(eol - p);

        if (line_len > klen && strncmp(p, key, klen) == 0) {
            size_t vlen = line_len - klen;
            if (vlen >= AUTORUN_NAME_MAX) vlen = AUTORUN_NAME_MAX - 1u;
            memcpy(appname, p + klen, vlen);
            appname[vlen] = '\0';
            break;
        }

        p = eol;
        while (*p == '\n' || *p == '\r') p++;
    }

    if (appname[0] == '\0') return;

    for (int i = 0; i < app_table_size; i++) {
        if (strcmp(app_table[i].name, appname) != 0) continue;

        pcb_t *proc = task_create_process(appname,
                                          task_alloc_pid(PID_RANGE_AUTORUN));
        if (!proc) {
            shell_print("[shell] autorun: process pool full\r\n");
            return;
        }
        tcb_t *t = task_create_thread(proc, appname,
                                      app_table[i].entry, NULL,
                                      app_table[i].priority,
                                      app_stack_size(&app_table[i]));
        if (!t) {
            shell_print("[shell] autorun: thread pool full\r\n");
            task_free_process(proc);
            return;
        }
        shell_print("[shell] autorun: started '%s' PID %u TID %u\r\n",
               appname, (unsigned)proc->pid, (unsigned)t->tid);
        return;
    }

    shell_print("[shell] autorun: app '%s' not found\r\n", appname);
}

/* =========================================================================
 * shell_init
 * ========================================================================= */
__attribute__((weak)) void picoos_project_init(void)
{
}

void shell_init(void)
{
    for (int i = 0; i < BUILTIN_CMD_COUNT; i++) {
        shell_register_cmd(&builtin_cmds[i]);
    }
    shell_autorun_init();
#ifdef PICOOS_DISPLAY_ENABLE
    shell_btn_init();
#endif
    picoos_project_init();
}

/* =========================================================================
 * shell_run — main interactive loop
 * ========================================================================= */

/* Tokenise a NUL-terminated line in-place.
 * Writes NUL bytes at whitespace boundaries.
 * argv[] is populated with pointers to tokens.
 * Returns the number of tokens found.                            */
/* tokenise — split a NUL-terminated line into whitespace-delimited tokens.
 *
 * Modifies line in-place by replacing the first whitespace byte after each
 * token with '\0'.  argv[] is populated with pointers into line; no heap
 * allocation is performed.
 *
 * Parameters:
 *   line      — the input string; modified in-place.
 *   argv      — output array; must hold at least max_argc pointers.
 *   max_argc  — maximum number of tokens to extract.
 *
 * Returns the number of tokens found (0 if line is empty or all whitespace).
 * Tokens beyond max_argc are silently ignored. */
static int tokenise(char *line, char **argv, int max_argc)
{
    int argc = 0;
    char *p = line;

    while (*p != '\0' && argc < max_argc) {
        /* Skip leading spaces. */
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        /* Start of a token. */
        argv[argc++] = p;
        /* Advance to end of token. */
        while (*p != '\0' && *p != ' ' && *p != '\t') {
            p++;
        }
        if (*p != '\0') {
            *p = '\0';
            p++;
        }
    }
    return argc;
}

/* shell_getchar — the next input character, or PICO_ERROR_TIMEOUT. */
static int shell_getchar(void)
{
    uint8_t c;
    return dev_read(DEV_CONSOLE, &c, 1u) == 1 ? (int)c : PICO_ERROR_TIMEOUT;
}

static void shell_echo(int ch)
{
    uint8_t c = (uint8_t)ch;
    dev_write(DEV_CONSOLE, &c, 1u);
}

/* =========================================================================
 * shell_readline — read one line from the USB console.
 *
 * Shares the same character-by-character approach as shell_run: non-blocking
 * shell_getchar() with a 1 ms sleep between polls so other threads
 * stay alive.  Handles backspace and echoes printable characters.
 * Returns the number of characters in the line (not the NUL terminator).
 * ========================================================================= */
int shell_readline(char *buf, uint32_t size)
{
    uint32_t len = 0u;
    for (;;) {
        int ch = PICO_ERROR_TIMEOUT;
        while (ch == PICO_ERROR_TIMEOUT) {
            ch = shell_getchar();
            if (ch == PICO_ERROR_TIMEOUT) {
                /* Explicitly service the USB stack so tud_cdc_available()
                 * is updated before the next poll.  The SDK's background
                 * IRQ mechanism handles this on RP2040; on RP2350 the IRQ
                 * chain may not fire reliably, so we poll here too.  The
                 * shell may run on either core, so go through
                 * dev_console_poll(), which serialises with the SDK. */
                dev_console_poll();
                sys_sleep(1);
            }
        }
        if (ch == '\r' || ch == '\n') {
            shell_print("\r\n");
            break;
        }
        if ((ch == '\b' || ch == 0x7F) && len > 0u) {
            len--;
            shell_print("\b \b");
        } else if (ch >= 0x20 && ch < 0x7F && len < size - 1u) {
            buf[len++] = (char)ch;
            shell_echo(ch);
        }
    }
    buf[len] = '\0';
    return (int)len;
}

void shell_run(void)
{
    char     line[SHELL_LINE_MAX];
    char    *argv[SHELL_ARGC_MAX];
    uint32_t line_len = 0u;

    /* On RP2350 the USB background IRQ may not fire reliably, so
     * stdio_usb_connected() can return false immediately after the
     * scheduler starts — even though a host is connected.  Poll here
     * until the CDC link is confirmed live before printing anything;
     * otherwise stdio_usb_out_chars() silently discards the output. */
#if defined(__arm__) || defined(__thumb__)
    while (!stdio_usb_connected() && !NETCON_CONNECTED()) {
        dev_console_poll();
        sys_sleep(5);
    }
#endif

    shell_print("\r\npicoOS shell ready.  Type 'help' for commands.\r\n");

    for (;;) {
        /* Print prompt. */
        shell_print("pico> ");

        /* Read a line character by character. */
        line_len = 0u;
        bool line_done = false;

        while (!line_done) {
            /* Non-blocking poll: sleep 1 ms between attempts so the shell
             * thread is removed from the ready queue while idle, giving
             * lower-priority threads (e.g. sensor, demo apps) a chance
             * to run.  getchar() busy-polls and would starve them. */
            int ch = PICO_ERROR_TIMEOUT;
            while (ch == PICO_ERROR_TIMEOUT) {
                ch = shell_getchar();
                if (ch == PICO_ERROR_TIMEOUT) {
                    dev_console_poll();
                    sys_sleep(1);
                }
            }

            if (ch == '\r' || ch == '\n') {
                /* Enter pressed — process the line. */
                shell_print("\r\n");
                line[line_len] = '\0';
                line_done = true;
            } else if ((ch == '\b' || ch == 0x7F) && line_len > 0u) {
                /* Backspace: erase last character on the terminal. */
                line_len--;
                shell_print("\b \b");
            } else if (ch >= 0x20 && ch < 0x7F && line_len < SHELL_LINE_MAX - 1u) {
                /* Printable character. */
                line[line_len++] = (char)ch;
                shell_echo(ch);
            }
            /* Ignore all other control characters. */
        }

        /* Skip empty lines. */
        if (line_len == 0u) {
            continue;
        }

        /* Tokenise. */
        int argc = tokenise(line, argv, (int)SHELL_ARGC_MAX);
        if (argc == 0) {
            continue;
        }

        /* Find and invoke the matching command. */
        bool found = false;
        for (int i = 0; i < cmd_count; i++) {
            if (strcmp(cmd_table[i].name, argv[0]) == 0) {
                int rc = cmd_table[i].handler(argc, argv);
                if (rc != 0) {
                    shell_print("Command returned error %d\r\n", rc);
                }
                found = true;
                break;
            }
        }

        if (!found) {
            shell_print("Unknown command: '%s'  (type 'help')\r\n", argv[0]);
        }
    }
}
