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

#ifndef KERNEL_PANIC_H
#define KERNEL_PANIC_H

/* panic_halt — stop the whole system and say why.
 *
 * Stops the other core, then prints the message on the USB console and repeats
 * it every few seconds, so it can still be read after connecting later.  The
 * message should say what happened and end its lines with \r\n; "System halted"
 * is added.  USB stays alive, so `picotool reboot -f` and `picotool load -f`
 * work.  Nothing else does: no thread runs again.
 *
 * Can be called from anywhere: a thread, an interrupt or a fault handler, with
 * any lock held.  Never returns. */
void __attribute__((noreturn, format(printf, 1, 2))) panic_halt(const char *fmt, ...);

/* panic_hook — called once by panic_halt(), before it prints.  Does nothing
 * unless a project defines its own, to make hardware safe: PWM and GPIO outputs
 * keep their last state when the system halts, so a motor would go on running.
 * The other core is stopped and interrupts are off: only write registers.  Do
 * not lock, wait, sleep or print.  If it faults, there will be no message. */
void panic_hook(void);

/* panic_check — called by each core's SysTick: stops this core for good if the
 * other one is in panic_halt(). */
void panic_check(void);

#endif /* KERNEL_PANIC_H */
