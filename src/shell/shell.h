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

#ifndef SHELL_H
#define SHELL_H

#include <stdint.h>
#include <stdarg.h>

/* -------------------------------------------------------------------------
 * Shell constants
 * ------------------------------------------------------------------------- */
#define SHELL_LINE_MAX   128u
#define SHELL_ARGC_MAX   8u
#define SHELL_MAX_CMDS   32u

/* -------------------------------------------------------------------------
 * Command descriptor
 * ------------------------------------------------------------------------- */
typedef struct {
    const char *name;
    const char *help;
    int (*handler)(int argc, char **argv);   /* result is ignored; 0 = success.
                                              * argv[0] is the command.  argv
                                              * is only valid until it returns */
} shell_cmd_t;

/* -------------------------------------------------------------------------
 * Shell API
 * ------------------------------------------------------------------------- */

/*
 * shell_init — register all built-in commands, start the AUTORUN= app and the
 *              button bindings of config.txt, and call picoos_project_init().
 *              Must be called once, on the shell thread, before shell_run().
 */
void shell_init(void);

/*
 * picoos_project_init — a project built on picoOS may define this to register
 *              its shell commands and start its own threads at boot.  The
 *              picoOS version is weak and does nothing.  Called once from the
 *              shell thread, after the built-in commands and AUTORUN=, with
 *              the filesystem mounted.  The shell has not waited for a USB
 *              host yet, so this also runs with no computer connected.  It
 *              must return soon: the shell starts after it.  It runs on the
 *              shell's stack (DEFAULT_STACK_SIZE), and an AUTORUN= app may
 *              already be running, so that app cannot rely on it.
 */
void picoos_project_init(void);

/*
 * shell_run — main interactive shell loop.
 *             Reads lines from stdin (USB CDC), tokenises them, and
 *             dispatches to the matching command handler.
 *             This function never returns.
 */
void shell_run(void);

/*
 * shell_register_cmd — add a command to the command table.
 *                      Returns 0 on success, -1 if the table is full.
 *                      *cmd is copied, but its strings are not.  Takes no
 *                      lock: call it during boot (a module's init function or
 *                      picoos_project_init()), not from an app.
 */
int shell_register_cmd(const shell_cmd_t *cmd);

/*
 * shell_print — printf-style formatted output to the USB console.
 *               The format attribute lets the compiler check the arguments
 *               against fmt, exactly as it does for printf.  Any thread may
 *               call it; the output of one call stays together.  It may
 *               sleep while another thread prints.
 */
void shell_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * shell_println — print a string followed by CRLF.
 */
void shell_println(const char *s);

/*
 * shell_readline — read one line from the console (USB and the WiFi console)
 *                  into buf (max size-1 chars plus NUL).  Echoes characters
 *                  and handles backspace.  Blocks until Enter is pressed.
 *                  Only for the shell thread, which includes command handlers:
 *                  two readers would each get some of the characters.
 *                  Returns the number of characters in the line (not counting
 *                  the NUL terminator), or -1 if a WiFi console connection
 *                  started or ended while it waited: the line is dropped
 *                  (buf is empty), since whoever was typing may be gone.
 */
int shell_readline(char *buf, uint32_t size);

#endif /* SHELL_H */
