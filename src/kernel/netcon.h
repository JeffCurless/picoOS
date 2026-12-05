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

/*
 * netcon.h — the shell over the board's own WiFi network.
 *
 * A second console beside USB: what the shell and shell_print() write goes to
 * both, and both can type.  It is a plain TCP connection with no log-in, so it
 * listens only on the wifi_ap_start() network, whose password is the lock.
 *
 * One computer at a time.  Another one is told so and turned away.  The same
 * one connecting again replaces its old connection.  A computer that vanishes is
 * dropped after about 15 s.  Nothing one computer left unfinished reaches the
 * next one: see netcon_session().
 *
 * Printing never waits for the network.  If it cannot keep up, output is
 * dropped and NETCON_LOST is sent on a line of its own.
 */

#ifndef KERNEL_NETCON_H
#define KERNEL_NETCON_H

#include <stdbool.h>
#include <stdint.h>

#define NETCON_PORT  7777u
#define NETCON_LOST  "[some output was lost]"
#define NETCON_BUSY  "[another computer is connected]"

/* Start listening.  Call after wifi_ap_start(), which has to be up.  0 or a
 * WIFI_ERR_* code. */
int  netcon_start(void);

/* Stop listening and drop the connection.  Call before wifi_ap_stop(). */
void netcon_stop(void);

/* True while a computer is connected. */
bool netcon_connected(void);

/* Changes each time a computer connects or its connection ends.  The shell
 * drops a line it was reading when this changes, so a line one computer left
 * unfinished is never joined to the next one's input.  Input a computer sent
 * that was not read before the next one connected is dropped too. */
uint32_t netcon_session(void);

#endif /* KERNEL_NETCON_H */
