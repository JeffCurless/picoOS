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
 * panic.c — what happens when the kernel cannot go on: the panic message, and
 * the handler for CPU faults (#22, #58).
 *
 * A fault is an instruction the CPU cannot carry out: a read from an address
 * where nothing is, an unaligned access, a jump to garbage.  Without a handler
 * of our own that core would just stop, and nobody would know why.
 *
 * Printing is the hard part.  printf() and the SDK's USB code take locks, and
 * their owner may be a thread that never runs again, or the very code that
 * failed.  So the other core is stopped first, and then we do the work of the
 * USB interrupt and of TinyUSB's task ourselves, without those locks.
 *
 * TinyUSB keeps state of its own, and a thread that was printing may have been
 * stopped while it changed it.  Then USB is restarted from the beginning, which
 * the computer sees as unplugging the board for a moment.
 */

#include "panic.h"
#include "arch.h"
#include "dev.h"     /* dev_console_busy */
#include "task.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PANIC_STOP_US    5000u      /* the other core's next tick is < 1 ms away */
#define PANIC_REPEAT_US  3000000u
#define PANIC_STUCK_US   1000000u   /* nothing can be sent for this long */
#define PANIC_UNPLUG_US  250000u    /* until the computer sees we are gone */

#define EXC_HARDFAULT    3u
#define EXC_PENDSV       14u

/* 0, or the number of the core that panics, plus 1. */
static volatile uint32_t panic_core;
static char              panic_text[640];
static uint32_t          panic_len;
static bool              usb_restarted;      /* at most once */
static bool              fault_in_thread;    /* the fault was not in an interrupt */

static void __attribute__((noreturn)) stop_core(void)
{
    __disable_irq();
    for (;;) { tight_loop_contents(); }
}

void panic_check(void)
{
    if (panic_core != 0u) {
        stop_core();
    }
}

void __attribute__((weak)) panic_hook(void)
{
}

static void usb_restart(void)
{
    usb_restarted = true;
    (void)tud_deinit(0);
    busy_wait_us_32(PANIC_UNPLUG_US);
    (void)tusb_init();
}

/* panic_print — send panic_text for ever.  Interrupts are off. */
static void __attribute__((noreturn)) panic_print(void)
{
    /* The SDK allows a USB restart only outside interrupts. */
    bool can_restart = __get_IPSR() == 0u;
    if (can_restart && !usb_restarted && dev_console_busy()) {
        usb_restart();
    }

    uint32_t pos  = 0u;
    uint32_t last = time_us_32();              /* when we last sent something */
    for (;;) {
        tud_int_handler(0);                    /* no interrupt does it now */
        tud_task();
        uint32_t now = time_us_32();
        if (!tud_cdc_connected()) {
            pos  = 0u;                         /* from the start for the next reader */
            last = now;
            continue;
        }
        if (pos == panic_len) {
            if (now - last < PANIC_REPEAT_US) { continue; }
            pos  = 0u;
            last = now;
        }
        while (pos < panic_len && tud_cdc_write_available() > 0u) {
            (void)tud_cdc_write_char(panic_text[pos]);
            pos++;
            last = now;
        }
        (void)tud_cdc_write_flush();
        if (can_restart && !usb_restarted && pos < panic_len && now - last > PANIC_STUCK_US) {
            usb_restart();
            last = time_us_32();
        }
    }
}

/* panic_leave_exception — end the fault handler or PendSV by "returning" to
 * panic_print() as a thread would run it, on this core's main stack.  Only if
 * no other interrupt is active below ours. */
static void __attribute__((noreturn)) panic_leave_exception(void)
{
    static uint32_t frame_pc;
    frame_pc = (uint32_t)(uintptr_t)panic_print & ~1u;
    __asm volatile(
        ".syntax unified      \n"     /* GCC expects the old one on M0+ */
        "mov  r1, sp          \n"
        "movs r2, #7          \n"
        "bics r1, r2          \n"     /* exception frames are 8-byte aligned */
        "subs r1, #32         \n"
        "mov  sp, r1          \n"
        "movs r2, #0          \n"
        "str  r2, [r1, #20]   \n"     /* lr */
        "str  %[pc], [r1, #24]\n"
        "movs r2, #1          \n"
        "lsls r2, r2, #24     \n"
        "str  r2, [r1, #28]   \n"     /* xpsr: Thumb */
        "movs r2, #6          \n"
        "mvns r2, r2          \n"     /* 0xFFFFFFF9: thread mode, main stack */
        "bx   r2              \n"
        : : [pc] "l" (frame_pc) : "r1", "r2", "cc", "memory");
    __builtin_unreachable();
}

void panic_halt(const char *fmt, ...)
{
    __disable_irq();

    /* One message only.  If both cores get here at once, the last to write
     * panic_core wins: each looks again after the wait. */
    uint32_t me = get_core_num() + 1u;
    if (panic_core != 0u && panic_core != me) {
        stop_core();
    }
    panic_core = me;
    busy_wait_us_32(PANIC_STOP_US);
    if (panic_core != me) {
        stop_core();
    }

    panic_hook();

    static const char tail[] = "System halted. Reboot required.\r\n\r\n";
    const uint32_t    room   = sizeof(panic_text) - sizeof(tail);
    va_list args;
    va_start(args, fmt);
    int len = vsnprintf(panic_text, room, fmt, args);
    va_end(args);
    panic_len = (len < 0) ? 0u : ((uint32_t)len < room) ? (uint32_t)len : room - 1u;
    memcpy(&panic_text[panic_len], tail, sizeof(tail));
    panic_len += sizeof(tail) - 1u;

    uint32_t exception = __get_IPSR();
    if (exception == EXC_PENDSV || (exception == EXC_HARDFAULT && fault_in_thread)) {
        panic_leave_exception();
    }
    panic_print();
}

/* -------------------------------------------------------------------------
 * CPU faults
 * ------------------------------------------------------------------------- */

/* fault_reason — why, in words.  Only the Cortex-M33 keeps a record, in the
 * Configurable Fault Status Register. */
static const char *fault_reason(uint32_t cfsr)
{
#if defined(__ARM_ARCH_8M_MAIN__)
    static const struct { uint32_t bits; const char *text; } reasons[] = {
        { 1u << 25, "division by zero" },
        { 1u << 24, "unaligned access" },
        { 1u << 20, "stack limit reached" },
        { 1u << 19, "coprocessor or FPU is off" },
        { 1u << 18, "bad return from an interrupt" },
        { 1u << 17, "jump to an address that is not Thumb code" },
        { 1u << 16, "undefined instruction" },
        { 1u << 8,  "jump to an address where nothing is" },
        { 3u << 9,  "access to an address where nothing is" },
        { 7u << 11, "bad stack pointer" },
        { 0xFFu,    "access that is not allowed" },
    };
    for (uint32_t i = 0u; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        if ((cfsr & reasons[i].bits) != 0u) {
            return reasons[i].text;
        }
    }
    return "unknown";
#else
    (void)cfsr;
    return "not recorded by this CPU (often an unaligned or bad address)";
#endif
}

/* fault_report — called by isr_hardfault.  frame: the registers the CPU saved,
 * r0-r3, r12, lr, pc, xpsr.  exc_return: the handler's LR; bit 3 says whether
 * a thread or an interrupt was running. */
void __attribute__((noreturn, used)) fault_report(const uint32_t *frame, uint32_t exc_return);
void fault_report(const uint32_t *frame, uint32_t exc_return)
{
    uint32_t cfsr = 0u, addr = 0u;
#if defined(__ARM_ARCH_8M_MAIN__)
    /* Forget a late write of s0-s15 (sched_asm.S): that stack may be bad. */
    FPU->FPCCR &= ~FPU_FPCCR_LSPACT_Msk;
    cfsr = SCB->CFSR;
    addr = (cfsr & (1u << 15)) != 0u ? SCB->BFAR : 0u;
#endif

    /* Reading a bad stack pointer would be a second fault, which stops the
     * core for good. */
    static const uint32_t none[8];
    uint32_t              sp = (uint32_t)(uintptr_t)frame;
    if (sp < SRAM_BASE || sp > SRAM_END - sizeof(none) || (sp & 3u) != 0u) {
        frame = none;
    }

    fault_in_thread = (exc_return & 8u) != 0u;
    uint32_t     core = get_core_num();
    const tcb_t *t    = current_tcb[core];
    panic_halt("\r\n\r\n"
               "!!! CPU FAULT !!!\r\n"
               "  Core   : %u, in %s\r\n"
               "  Thread : TID %u \"%.15s\"  PID %u\r\n"
               "  Reason : %s\r\n"
               "  PC     : 0x%08X   called from (LR): 0x%08X\r\n"
               "  Status : 0x%08X   address: 0x%08X   SP: 0x%08X\r\n"
               "  r0-r3  : 0x%08X 0x%08X 0x%08X 0x%08X\r\n"
               "To find the line: arm-none-eabi-addr2line -fe <file>.elf 0x%08X\r\n",
               (unsigned)core, fault_in_thread ? "a thread" : "an interrupt",
               (unsigned)(t != NULL ? t->tid : 0u), t != NULL ? t->name : "(none yet)",
               (unsigned)(t != NULL ? t->pid : 0u),
               fault_reason(cfsr),
               (unsigned)frame[6], (unsigned)frame[5],
               (unsigned)cfsr, (unsigned)addr, (unsigned)sp,
               (unsigned)frame[0], (unsigned)frame[1], (unsigned)frame[2], (unsigned)frame[3],
               (unsigned)frame[6]);
}

/* isr_hardfault — replaces the SDK's, which only stops the core.  The CPU saved
 * the registers on the stack in use: PSP for a thread, MSP for an interrupt;
 * bit 2 of LR (EXC_RETURN) says which. */
void __attribute__((naked)) isr_hardfault(void)
{
    __asm volatile(
        ".syntax unified      \n"
        "mov  r1, lr          \n"
        "movs r0, #4          \n"
        "tst  r0, r1          \n"
        "beq  1f              \n"
        "mrs  r0, psp         \n"
        "b    2f              \n"
        "1: mrs r0, msp       \n"
        "2: ldr r2, =fault_report \n"
        "bx   r2              \n"
        ".ltorg               \n");
}
