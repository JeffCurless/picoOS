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

#include "sched.h"
#include "task.h"
#include "arch.h"
#include "sync.h"   /* spinlock_t, PICOOS_LOCK_TIMEOUT_MS */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* RP2040 CMSIS-style register definitions (SCB, NVIC, SysTick_Config, etc.)
 * are pulled in through arch.h, which centralises all Pico SDK / CMSIS
 * includes for the kernel.  Never include pico/stdlib.h directly. */

/* -------------------------------------------------------------------------
 * Configuration
 * ------------------------------------------------------------------------- */
#define TIME_SLICE_MS  10u   /* preemption interval in milliseconds */
#define NUM_PRIORITIES  8u   /* matches the priority range 0..7     */

/* -------------------------------------------------------------------------
 * Module state
 * ------------------------------------------------------------------------- */

/* Exposed as extern (declared in sched.h). */
volatile uint32_t  tick_count  = 0;

/* current_tcb is defined in task.c and declared extern in both task.h and
 * sched.h.  sched.c only reads/writes it; it does NOT redefine it here. */

/* One singly-linked READY list per priority level (0 = highest). */
static tcb_t *ready_queues[NUM_PRIORITIES];

/* -------------------------------------------------------------------------
 * Deadlock detection state (debug builds only)
 *
 * g_deadlock_victim is set by the SysTick scanner when a BLOCKED thread
 * has exceeded PICOOS_LOCK_TIMEOUT_MS.  sched_next_thread() checks it and
 * calls lock_deadlock_panic() in PendSV context (same env as stack overflow).
 * ------------------------------------------------------------------------- */
#ifdef PICOOS_LOCK_DEBUG
static volatile tcb_t *g_deadlock_victim = NULL;

void __attribute__((noreturn)) lock_deadlock_panic(
    const char *lock_type,
    const char *wait_file, int wait_line,
    uint32_t    wait_tid,  const char *wait_name,
    const char *hold_file, int hold_line, int32_t hold_tid)
{
    __enable_irq();   /* allow USB IRQ to drain the CDC TX ring-buffer */

    printf("\r\n\r\n"
           "!!! DEADLOCK DETECTED !!!\r\n"
           "  Lock     : %s\r\n"
           "  Waiting  : TID %u \"%s\"  at %s:%d  (> %u ms)\r\n"
           "  Holder   : TID %d  at %s:%d\r\n"
           "System halted. Reboot required.\r\n\r\n",
           lock_type ? lock_type : "?",
           (unsigned)wait_tid, wait_name ? wait_name : "?",
           wait_file ? wait_file : "?", wait_line,
           (unsigned)PICOOS_LOCK_TIMEOUT_MS,
           (int)hold_tid,
           hold_file ? hold_file : "(no single holder)", hold_line);

    /* Pump USB for ~0.5 s so the message reaches the host terminal. */
    for (int i = 0; i < 50; i++) {
        tud_task();
        sleep_ms(10);
    }

    for (;;) { __wfi(); }
}
#endif

/* Spinlock protecting ready_queues[] across both cores.
 * Acquired by sched_lock_acquire (for task_create_thread_on), sched_remove_thread,
 * sched_block/unblock/sleep, and sched_next_thread.  Lock order: sched_lock → heap_lock (in task_free_thread).
 * Never acquire sched_lock while holding a sync-primitive spinlock would
 * violate the ordering — callers of sched_block/unblock do acquire them in
 * the correct order: sync-spinlock first, sched_lock inside. */
static spinlock_t sched_lock = {0};

/* -------------------------------------------------------------------------
 * Scheduler trace ring (see sched.h)
 *
 * Every field below is read and written only under sched_lock.  Writers
 * run in PendSV, SysTick or with the lock taken by sched_unblock/sched_kill,
 * so recording costs one copy and never prints: printing from an interrupt
 * would stall the core on USB.  The shell's `trace show` reads the ring
 * one event at a time with sched_trace_get(), which takes the lock briefly.
 * ------------------------------------------------------------------------- */
static trace_event_t trace_ring[TRACE_EVENTS];
static uint32_t      trace_seq;                    /* events recorded      */
static bool          trace_on;
static char          trace_filter[TRACE_NAME_LEN]; /* "" = every thread    */

static bool trace_match(const char *name)
{
    size_t n = strlen(trace_filter);
    return n == 0u || (name != NULL && strncmp(name, trace_filter, n) == 0);
}

/* trace_record — append one event.  Caller holds sched_lock and has
 * checked trace_on.  to_name is NULL for every event but a switch. */
static void trace_record(trace_type_t type, uint8_t state,
                         uint32_t tid, const char *name,
                         uint32_t to_tid, const char *to_name)
{
    if (!trace_match(name) && !(to_name != NULL && trace_match(to_name))) {
        return;
    }
    trace_event_t *e = &trace_ring[trace_seq % TRACE_EVENTS];
    e->time_us = time_us_32();
    e->type    = (uint8_t)type;
    e->core    = (uint8_t)get_core_num();
    e->state   = state;
    e->tid     = tid;
    e->to_tid  = to_tid;
    strncpy(e->name, name != NULL ? name : "", TRACE_NAME_LEN - 1u);
    e->name[TRACE_NAME_LEN - 1u] = '\0';
    strncpy(e->to_name, to_name != NULL ? to_name : "", TRACE_NAME_LEN - 1u);
    e->to_name[TRACE_NAME_LEN - 1u] = '\0';
    trace_seq++;
}

/* -------------------------------------------------------------------------
 * sched_add_thread_raw / sched_remove_thread_raw
 *
 * Bare linked-list operations on ready_queues[].  Caller MUST hold
 * sched_lock before calling either of these.
 * ------------------------------------------------------------------------- */
static void sched_add_thread_raw(tcb_t *t)
{
    if (t == NULL) {
        return;
    }

    uint8_t prio = t->priority;
    if (prio >= NUM_PRIORITIES) {
        prio = NUM_PRIORITIES - 1;
    }

    t->next = NULL;

    if (ready_queues[prio] == NULL) {
        ready_queues[prio] = t;
        return;
    }

    tcb_t *cur = ready_queues[prio];
    while (cur->next != NULL) {
        cur = cur->next;
    }
    cur->next = t;
}

static void sched_remove_thread_raw(tcb_t *t)
{
    if (t == NULL) {
        return;
    }

    uint8_t prio = t->priority;
    if (prio >= NUM_PRIORITIES) {
        prio = NUM_PRIORITIES - 1;
    }

    tcb_t *prev = NULL;
    tcb_t *cur  = ready_queues[prio];

    while (cur != NULL) {
        if (cur == t) {
            if (prev == NULL) {
                ready_queues[prio] = cur->next;
            } else {
                prev->next = cur->next;
            }
            cur->next = NULL;
            return;
        }
        prev = cur;
        cur  = cur->next;
    }
}

/* -------------------------------------------------------------------------
 * The scheduler lock and the ready queues for task.c.  sched_add_thread()
 * expects the caller to hold the lock; sched_remove_thread() takes it.
 * ------------------------------------------------------------------------- */
uint32_t sched_lock_acquire(void)
{
    return spinlock_irq_acquire(&sched_lock);
}

void sched_lock_release(uint32_t save)
{
    spinlock_irq_release(&sched_lock, save);
}

void sched_add_thread(tcb_t *t)
{
    sched_add_thread_raw(t);
}

void sched_remove_thread(tcb_t *t)
{
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    sched_remove_thread_raw(t);
    spinlock_irq_release(&sched_lock, save);
}

/* -------------------------------------------------------------------------
 * sched_block
 * ------------------------------------------------------------------------- */
bool sched_block(tcb_t *t)
{
    if (t == NULL) {
        return false;
    }
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    /* Killed while it ran on the other core (sched_kill set kill_pending):
     * die here rather than block.  Blocked with the kill still pending, it
     * would wait on a primitive that may never be signalled (#5). */
    bool block = !(t->kill_pending && t->mutex_depth == 0u);
    if (block) {
        t->state = THREAD_BLOCKED;
    } else {
        t->kill_pending = false;
        t->state        = THREAD_ZOMBIE;   /* reaped at the caller's yield */
    }
    sched_remove_thread_raw(t);
    spinlock_irq_release(&sched_lock, save);
    return block;
}

/* -------------------------------------------------------------------------
 * sched_unblock
 * ------------------------------------------------------------------------- */
bool sched_unblock(tcb_t *t)
{
    if (t == NULL) {
        return false;
    }
    uint32_t save = spinlock_irq_acquire(&sched_lock);

    if (t->state == THREAD_ZOMBIE) {
        /* Defensive: a kill unlinks a blocked thread from its waiter list
         * itself (sync_kill), so a ZOMBIE should never be dequeued here.
         * If one is, the primitive has just dropped its reference, so it
         * is safe to free.  Release the scheduler lock first to avoid
         * holding two spinlocks across task_free_thread's heap work. */
        spinlock_irq_release(&sched_lock, save);
        task_free_thread(t);
        return false;
    }

    t->state = THREAD_READY;
    sched_add_thread_raw(t);
    if (trace_on) {
        trace_record(TRACE_UNBLOCK, 0u, t->tid, t->name, 0u, NULL);
    }
    spinlock_irq_release(&sched_lock, save);
    return true;
}

/* -------------------------------------------------------------------------
 * sched_kill
 *
 * Decide, under the scheduler lock, how a killed thread is freed.  The lock
 * makes the answer stick: sched_next_thread() records current_tcb[] under
 * it, so a thread that is not current on either core here cannot start
 * running before we are done.
 *
 *   t no longer holds tid KILL_GONE — it exited, and t is free or reused
 *   already ZOMBIE        KILL_DONE — someone else is freeing it
 *   the caller itself     ZOMBIE (or kill_pending if it holds a kmutex);
 *                         reaped by sched_next_thread() at its next yield
 *   holds a kmutex        kill_pending; it runs on until its last
 *   (mutex_depth > 0)     kmutex_unlock(), which calls sched_kill_point()
 *                         and dies there.  Freeing it now would leave the
 *                         mutex locked forever — and fs_mutex/vfs_lock
 *                         with it, hanging every file operation — with
 *                         the data it guards half-updated.
 *   current on the other  running: kill_pending; that core's
 *   core                  sched_next_thread() reaps it at its next switch,
 *                         or sched_block() if it blocks first.
 *                         BLOCKED: it is still switching out — KILL_RETRY
 *   BLOCKED, on_list      ZOMBIE, KILL_FREE: the caller holds its waiter
 *                         list's lock and unlinks it (sync_kill)
 *   BLOCKED, not on_list  KILL_RETRY: between sched_block() and joining the
 *                         list, or dequeued by a waker that has not yet
 *                         called sched_unblock()
 *   READY / SLEEPING /    ZOMBIE, removed from the ready queue, KILL_FREE
 *   NEW
 *
 * Before #5 a BLOCKED thread was only marked ZOMBIE and left on its waiter
 * list for the primitive's next wake-up to free; if that never came, the
 * TCB, stack and PCB leaked.
 *
 * mutex_depth is changed only by the thread itself.  It is read here for a
 * thread that is not running, so it cannot change under us; a running one
 * goes the kill_pending way and sched_next_thread() reads it at switch-out.
 * ------------------------------------------------------------------------- */
kill_result_t sched_kill(tcb_t *t, uint32_t tid, bool on_list)
{
    uint32_t      core   = get_core_num();
    kill_result_t result = KILL_DONE;

    uint32_t save = spinlock_irq_acquire(&sched_lock);
    /* A thread that is not ZOMBIE cannot be freed while we hold sched_lock. */
    thread_state_t state;
    if (!task_thread_state(t, tid, &state)) {
        spinlock_irq_release(&sched_lock, save);
        return KILL_GONE;
    }
    bool other = (t == current_tcb[core ^ 1u]);

    if (state == THREAD_ZOMBIE) {
        /* nothing — already dying */
    } else if (t == current_tcb[core]) {
        if (t->mutex_depth > 0u) {
            t->kill_pending = true;   /* sched_kill_point() finishes it */
        } else {
            t->state = THREAD_ZOMBIE;
        }
    } else if (t->mutex_depth > 0u) {
        t->kill_pending = true;
    } else if (state == THREAD_BLOCKED) {
        if (other || !on_list) {
            result = KILL_RETRY;
        } else {
            t->state = THREAD_ZOMBIE;   /* caller unlinks, then frees */
            result   = KILL_FREE;
        }
    } else if (other) {
        t->kill_pending = true;
    } else {
        /* ZOMBIE before the free, so the SysTick wake loop (which reads
         * state without this lock) never re-queues a SLEEPING thread. */
        sched_remove_thread_raw(t);
        t->state = THREAD_ZOMBIE;
        result   = KILL_FREE;
    }

    /* Trace the kill once: not on a retry, not for a thread already dying. */
    if (trace_on && state != THREAD_ZOMBIE && result != KILL_RETRY) {
        trace_record(TRACE_KILL, (uint8_t)state, t->tid, t->name, 0u, NULL);
    }
    spinlock_irq_release(&sched_lock, save);
    return result;
}

/* -------------------------------------------------------------------------
 * sched_kill_point
 *
 * The other half of a kill deferred because the thread held a kmutex.  The
 * check and the state change are made under sched_lock, the same lock
 * sched_kill() sets kill_pending under, so a kill that lands just after
 * this check is still seen: by then mutex_depth is 0, so sched_kill() or
 * sched_next_thread() finishes the thread instead.
 * ------------------------------------------------------------------------- */
void sched_kill_point(void)
{
    tcb_t *self = CURRENT_TCB;
    if (self == NULL) {
        return;
    }

    uint32_t save = spinlock_irq_acquire(&sched_lock);
    bool die = self->kill_pending && self->mutex_depth == 0u;
    if (die) {
        self->kill_pending = false;
        self->state        = THREAD_ZOMBIE;   /* the kill was traced by
                                                 * sched_kill(); the switch
                                                 * out shows it as ZOMBIE */
    }
    spinlock_irq_release(&sched_lock, save);

    if (die) {
        for (;;) {
            sched_yield();   /* reaped by sched_next_thread(); no return */
        }
    }
}

/* -------------------------------------------------------------------------
 * sched_sleep
 * ------------------------------------------------------------------------- */
void sched_sleep(uint32_t ms)
{
    if (CURRENT_TCB == NULL) {
        return;
    }

    CURRENT_TCB->wake_time_us = time_us_64() + (uint64_t)ms * 1000u;

    /* Atomically mark SLEEPING and remove from the ready queue under the
     * scheduler lock so that sched_next_thread() on either core cannot
     * observe a SLEEPING thread still in the queue mid-transition. */
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    CURRENT_TCB->state = THREAD_SLEEPING;
    sched_remove_thread_raw((tcb_t *)CURRENT_TCB);
    spinlock_irq_release(&sched_lock, save);

    sched_yield();
}

/* -------------------------------------------------------------------------
 * sched_yield
 *
 * Trigger a PendSV exception.  The exception will fire as soon as the
 * current exception priority allows it (i.e. after any higher-priority ISR
 * returns), resulting in a call to sched_next_thread() from sched_asm.S.
 * ------------------------------------------------------------------------- */
void sched_yield(void)
{
    /* Giving up the CPU gives up the rest of the slice, so equals go first.
     * IRQs off: CURRENT_TCB must not change between the read and the write. */
    uint32_t save = save_and_disable_interrupts();
    if (CURRENT_TCB != NULL) {
        CURRENT_TCB->slice_left = 0u;
    }
    restore_interrupts(save);

    /* Set the PENDSVSET bit in the Interrupt Control and State Register. */
    SCB->ICSR |= SCB_ICSR_PENDSVSET_Msk;
    __dsb();
    __isb();
}

/* -------------------------------------------------------------------------
 * stack_overflow_panic
 *
 * Called when the canary at the bottom of a thread's stack has been
 * overwritten, indicating a stack overflow.
 *
 * We are inside the PendSV handler with interrupts disabled (cpsid i from
 * step 1 of isr_pendsv).  Re-enable interrupts so the USB CDC ring-buffer
 * can drain, print the panic message, pump the USB stack for ~0.5 s, then
 * halt forever.  The user must reboot the device.
 * ------------------------------------------------------------------------- */
static void __attribute__((noreturn)) stack_overflow_panic(const tcb_t *t)
{
    __enable_irq();   /* allow USB IRQ to drain the TX ring-buffer */

    printf("\r\n\r\n"
           "!!! STACK OVERFLOW !!!\r\n"
           "  Thread : TID %u \"%s\"\r\n"
           "  Base   : 0x%08X\r\n"
           "  Canary : 0x%08X  (expected 0x%08X)\r\n"
           "System halted. Reboot required.\r\n\r\n",
           (unsigned)t->tid, t->name,
           (unsigned)(uintptr_t)t->stack_base,
           (unsigned)*(const uint32_t *)t->stack_base,
           STACK_CANARY);

    /* Pump USB for ~0.5 s so the message reaches the host terminal. */
    for (int i = 0; i < 50; i++) {
        tud_task();
        sleep_ms(10);
    }

    for (;;) { __wfi(); }
}

/* can_run_here — may this core switch to t?  Caller holds sched_lock.  The
 * caller in sched_next_thread() explains the current_tcb[] test. */
static bool can_run_here(const tcb_t *t, uint32_t core)
{
    return t->state == THREAD_READY &&
           t != current_tcb[core ^ 1u] &&
           (t->affinity == THREAD_AFFINITY_ANY || t->affinity == (int8_t)core);
}

/* outranked — is a thread ready that this core should be running instead of
 * cur?  Caller holds sched_lock. */
static bool outranked(const tcb_t *cur, uint32_t core)
{
    for (uint8_t prio = 0; prio < cur->priority && prio < NUM_PRIORITIES; prio++) {
        for (const tcb_t *t = ready_queues[prio]; t != NULL; t = t->next) {
            if (can_run_here(t, core)) {
                return true;
            }
        }
    }
    return false;
}

/* preempt_if_outranked — called by each core's SysTick, so a thread that woke,
 * was unblocked or was created in the last tick runs now rather than when
 * the running thread's slice ends.  Caller holds sched_lock. */
static void preempt_if_outranked(const tcb_t *cur, uint32_t core)
{
    if (cur != NULL && !cur->hold_preempt && outranked(cur, core)) {
        SCB->ICSR |= SCB_ICSR_PENDSVSET_Msk;
    }
}

/* -------------------------------------------------------------------------
 * sched_hold_preempt — see sched.h
 * ------------------------------------------------------------------------- */
void sched_hold_preempt(bool hold)
{
    uint32_t save = save_and_disable_interrupts();
    if (CURRENT_TCB != NULL) {
        CURRENT_TCB->hold_preempt = hold;
    }
    restore_interrupts(save);
}

/* -------------------------------------------------------------------------
 * sched_next_thread
 *
 * Called from the PendSV handler (in sched_asm.S) with interrupts disabled.
 *
 * Algorithm: priority round-robin.
 *   1. If the outgoing thread can still run but has used up its slice (or
 *      yielded), move it to the tail of its queue: its equals get a turn.
 *      If a higher thread preempted it, it keeps its place and the rest of
 *      its slice.  Otherwise frequent preemption would restart its slice
 *      for ever and starve its equals.
 *   2. Scan priority queues 0..7 for the first thread this core may run.
 *   3. Move the selected thread to RUNNING; leave the old thread in whatever
 *      state it was already placed in (the caller sets it before yielding).
 *
 * If no thread is ready at all, return current_tcb unchanged (the idle
 * thread should always be READY at priority 7 to prevent this case).
 * ------------------------------------------------------------------------- */
tcb_t *sched_next_thread(void)
{
    uint32_t core = get_core_num();
    tcb_t   *cur  = current_tcb[core];

    /* Acquire the scheduler spinlock.  IRQs are already disabled by the
     * PendSV entry sequence (cpsid i in sched_asm.S), so the inner
     * save_and_disable_interrupts() in spinlock_irq_acquire is a no-op. */
    uint32_t lock_save = spinlock_irq_acquire(&sched_lock);

#ifdef PICOOS_LOCK_DEBUG
    if (g_deadlock_victim != NULL) {
        const tcb_t *v = (const tcb_t *)g_deadlock_victim;
        lock_deadlock_panic(
            v->blk_what        ? v->blk_what        : "?",
            v->blk_file        ? v->blk_file        : "?", v->blk_line,
            v->tid, v->name,
            v->blk_holder_file,  v->blk_holder_line, v->blk_holder_tid);
    }
#endif

    /* Stack canary check for the outgoing thread. */
    if (cur != NULL && cur->stack_base != NULL) {
        if (*(const uint32_t *)cur->stack_base != STACK_CANARY) {
            stack_overflow_panic(cur);
        }
    }

    /* Killed from the other core while it ran here (sched_kill).  If it
     * holds a kmutex, leave it be: it dies at its last kmutex_unlock().
     * It cannot be BLOCKED here: sched_block() turns a thread with a kill
     * pending into a ZOMBIE instead, and sched_kill() never sets
     * kill_pending on a BLOCKED thread. */
    if (cur != NULL && cur->kill_pending && cur->mutex_depth == 0u) {
        cur->kill_pending = false;
        cur->state        = THREAD_ZOMBIE;
    }

    /* Trace: note the outgoing thread now, before a zombie is freed below.
     * Its state says why it is leaving: RUNNING (preempted or yielded),
     * SLEEPING, BLOCKED or ZOMBIE (exited or killed). */
    tcb_t   *prev      = cur;
    uint32_t out_tid   = 0u;
    uint8_t  out_state = 0u;
    char     out_name[TRACE_NAME_LEN];
    out_name[0] = '\0';
    if (trace_on && cur != NULL) {
        out_tid   = cur->tid;
        out_state = (uint8_t)cur->state;
        strncpy(out_name, cur->name, TRACE_NAME_LEN - 1u);
        out_name[TRACE_NAME_LEN - 1u] = '\0';
    }

    /* Outgoing thread that can still run: round-robin (step 1 above). */
    if (cur != NULL && cur->state == THREAD_RUNNING) {
        cur->state = THREAD_READY;
        if (cur->slice_left == 0u) {
            sched_remove_thread_raw(cur);
            sched_add_thread_raw(cur);
        }
    }

    /* Reap zombie: the thread set itself ZOMBIE and yielded, or was killed
     * above; assembly has already saved its context, so freeing the stack
     * here is safe. */
    if (cur != NULL && cur->state == THREAD_ZOMBIE) {
        sched_remove_thread_raw(cur);
        task_free_thread(cur);   /* frees stack + TCB slot; may acquire heap_lock */
        cur = NULL;   /* TCB is zeroed — do not dereference */
    }

    /* Select the next thread: highest-priority eligible READY thread.
     * Affinity: THREAD_AFFINITY_ANY (-1) = any core, 0 = core 0, 1 = core 1. */
    tcb_t *selected = NULL;

    for (uint8_t prio = 0; prio < NUM_PRIORITIES && selected == NULL; prio++) {
        /* Pick the first READY thread whose affinity matches this core.
         *
         * Skip a thread that is still current on the other core.  It can be
         * READY there: it blocked or went to sleep and was woken before its
         * own core's PendSV saved its context and switched away.  Running
         * it here would resume it from a stale saved_sp while it is still
         * executing.  current_tcb[] is written under sched_lock (below), so
         * this check is exact; that core picks something else at its next
         * switch, and then the thread is free to run anywhere. */
        for (tcb_t *t = ready_queues[prio]; t != NULL; t = t->next) {
            if (can_run_here(t, core)) {
                selected = t;
                break;
            }
        }
    }

    if (selected == NULL) {
        /* No eligible thread — should never happen (per-core idle exists).
         * Return NULL here; the assembly will write NULL to current_tcb[core]
         * and spin in a WFI loop until the next SysTick wakes a thread. */
        spinlock_irq_release(&sched_lock, lock_save);
        return (tcb_t *)current_tcb[core];
    }

    selected->state = THREAD_RUNNING;
    if (selected->slice_left == 0u) {
        selected->slice_left = TIME_SLICE_MS;
    }

    /* sched_asm.S stores this again after we return; setting it here, under
     * the lock, is what lets sched_kill() trust current_tcb[]. */
    current_tcb[core] = selected;

    /* Every slice ends here, so record only real switches.  prev is only
     * compared: a reaped TCB is never in a ready queue to be selected. */
    if (trace_on && selected != prev) {
        trace_record(TRACE_SWITCH, out_state, out_tid, out_name,
                     selected->tid, selected->name);
    }

    spinlock_irq_release(&sched_lock, lock_save);
    return selected;
}

/* -------------------------------------------------------------------------
 * isr_systick — SysTick interrupt service routine (1 ms period)
 *
 * The name "isr_systick" is the Pico SDK's weak-symbol name for the SysTick
 * handler.  Defining it here overrides the default no-op.
 * ------------------------------------------------------------------------- */
void isr_systick(void)
{
    uint32_t core = get_core_num();
    /* PendSV cannot interrupt SysTick, so cur stays current throughout. */
    tcb_t   *cur  = current_tcb[core];

    if (cur != NULL) {
        cur->cpu_time_us += 1000u;   /* 1 ms = 1000 us */

        /* End of its time slice: give its equals a turn. */
        if (cur->slice_left > 0u) {
            cur->slice_left--;
        }
        if (cur->slice_left == 0u) {
            SCB->ICSR |= SCB_ICSR_PENDSVSET_Msk;
        }
    }

    /* Core 0 only: global tick counter, sleep wakeups, deadlock scanner.
     * Running these once per tick (not once per core per tick) avoids
     * double-waking sleepers and double-incrementing tick_count. */
    if (core != 0u) {
        uint32_t s = spinlock_irq_acquire(&sched_lock);
        preempt_if_outranked(cur, core);
        spinlock_irq_release(&sched_lock, s);
        return;
    }

    tick_count++;

    /* Wake any sleeping threads whose alarm has expired.  Check and
     * re-queue under sched_lock, so a thread that core 1 kills (sched_kill)
     * or that is still mid-switch cannot change state between the two. */
    uint64_t now = time_us_64();
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    for (int i = 0; i < MAX_THREADS; i++) {
        tcb_t *t = task_get_thread_slot(i);
        if (t == NULL) {
            continue;
        }
        if (t->state == THREAD_SLEEPING && t->wake_time_us <= now) {
            t->state = THREAD_READY;
            sched_add_thread_raw(t);
            if (trace_on) {
                trace_record(TRACE_WAKE, 0u, t->tid, t->name, 0u, NULL);
            }
        }
    }
    preempt_if_outranked(cur, core);
    spinlock_irq_release(&sched_lock, save);

#ifdef PICOOS_LOCK_DEBUG
    /* Deadlock scanner: find BLOCKED threads that have been waiting longer
     * than PICOOS_LOCK_TIMEOUT_MS.  Only the first victim is recorded;
     * sched_next_thread() reads it and calls lock_deadlock_panic(). */
    if (g_deadlock_victim == NULL) {
        for (int _di = 0; _di < MAX_THREADS; _di++) {
            tcb_t *_dt = task_get_thread_slot(_di);
            if (_dt == NULL) continue;
            if (_dt->state == THREAD_BLOCKED && _dt->blk_time_us != 0u &&
                now > _dt->blk_time_us + (uint64_t)PICOOS_LOCK_TIMEOUT_MS * 1000u) {
                g_deadlock_victim = _dt;
                SCB->ICSR |= SCB_ICSR_PENDSVSET_Msk;
                break;
            }
        }
    }
#endif
}

/* -------------------------------------------------------------------------
 * Scheduler trace — public API (see sched.h)
 * ------------------------------------------------------------------------- */
void sched_trace_start(const char *filter)
{
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    strncpy(trace_filter, filter != NULL ? filter : "", TRACE_NAME_LEN - 1u);
    trace_filter[TRACE_NAME_LEN - 1u] = '\0';
    trace_seq = 0u;
    trace_on  = true;
    spinlock_irq_release(&sched_lock, save);
}

void sched_trace_pause(bool pause)
{
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    trace_on = !pause;
    spinlock_irq_release(&sched_lock, save);
}

bool sched_trace_info(uint32_t *first, uint32_t *end, const char **filter)
{
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    uint32_t e  = trace_seq;
    bool     on = trace_on;
    spinlock_irq_release(&sched_lock, save);

    if (first != NULL)  { *first  = (e > TRACE_EVENTS) ? e - TRACE_EVENTS : 0u; }
    if (end != NULL)    { *end    = e; }
    if (filter != NULL) { *filter = trace_filter; }   /* changed only by the shell */
    return on;
}

bool sched_trace_get(uint32_t seq, trace_event_t *out)
{
    bool ok = false;
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    if (seq < trace_seq && trace_seq - seq <= TRACE_EVENTS) {
        *out = trace_ring[seq % TRACE_EVENTS];
        ok   = true;
    }
    spinlock_irq_release(&sched_lock, save);
    return ok;
}

/* -------------------------------------------------------------------------
 * sched_init
 *
 * Configure interrupt priorities:
 *   SysTick: medium priority (0x40)
 *   PendSV : lowest priority (0xFF) so it fires after every other ISR
 * ------------------------------------------------------------------------- */
void sched_init(void)
{
    /* Claim the RP2040 hardware spinlock for SMP-safe ready-queue access.
     * Must be done before Core 1 starts scheduling (i.e. before sched_start). */
    spinlock_init(&sched_lock);

    /* Note: ready_queues[] is populated by sched_add_thread() as threads
     * are created.  We do NOT reset the queues here — by the time sched_init
     * is called all initial threads have already been added.
     *
     * Time slices need no setup: a thread gets one when it is selected. */

    /* Set PendSV to the lowest possible priority so that context switches
     * never preempt real device ISRs. */
    NVIC_SetPriority(PendSV_IRQn, 0xFFu);

    /* SysTick at a medium priority — above PendSV but below critical ISRs. */
    NVIC_SetPriority(SysTick_IRQn, 0x40u);
}

/* -------------------------------------------------------------------------
 * sched_start
 *
 * Teaching approach: rather than engineering a first exception-return (which
 * is fiddly on M0+), we simply:
 *  1. Find the highest-priority READY thread.
 *  2. Set it as current_tcb.
 *  3. Set the PSP to just above its hardware exception frame (so that when
 *     the CPU later saves/restores context it uses the right stack).
 *  4. Switch to PSP (CONTROL.SPSEL = 1).
 *  5. Start the SysTick timer.
 *  6. Enable global interrupts.
 *  7. Call the thread's entry function directly — the SysTick/PendSV
 *     machinery will preempt it as soon as the first tick fires.
 *
 * This function never returns.
 * ------------------------------------------------------------------------- */
void sched_start(void)
{
    /* Pick the first Core-0-eligible READY thread. */
    tcb_t *first = NULL;
    for (uint8_t p = 0; p < NUM_PRIORITIES && first == NULL; p++) {
        for (tcb_t *t = ready_queues[p]; t != NULL; t = t->next) {
            if (t->affinity == THREAD_AFFINITY_ANY || t->affinity == THREAD_AFFINITY_C0) {
                first = t;
                break;
            }
        }
    }

    if (first == NULL) {
        printf("\r\nPANIC: sched_start — no ready thread for Core 0\r\n");
        for (;;) { __wfi(); }
    }

    first->state   = THREAD_RUNNING;
    current_tcb[0] = first;

    /* Compute the initial PSP value and read entry/arg from the exception frame
     * that task_create_thread() laid down.  These MUST be read before switching
     * to PSP, because any function call after __set_PSP(psp_init) pushes data
     * onto the new stack starting at psp_init — which sits exactly at the top of
     * the initial exception frame.  Calling printf() or anything else after the
     * switch corrupts saved_sp[8..15] (the pc field at saved_sp[14] in
     * particular) and turns the subsequent entry(arg) into a hard-fault.
     *
     * Frame layout set by task_create_thread():
     *   saved_sp[0..7]  = r4-r11   (software frame)
     *   saved_sp[8]     = r0 (arg)
     *   saved_sp[14]    = pc (entry)
     *   saved_sp[15]    = xpsr
     *   psp_init        = &saved_sp[16]  (one past xpsr — the initial PSP value)
     */
    uint32_t *hw_frame_bottom = first->saved_sp + 8;
    uint32_t  psp_init        = (uint32_t)(uintptr_t)(hw_frame_bottom + 8);

    /* Read entry and arg into register-class locals before any function call
     * and before the PSP switch.  Declared 'register' so the compiler is
     * explicitly told to keep these in CPU registers; if they were spilled to
     * the stack after __set_PSP they would be loaded from the wrong stack. */
    register void (*entry)(void *) = (void (*)(void *))((uintptr_t)first->saved_sp[14]);
    register void  *arg            = (void *)(uintptr_t)first->saved_sp[8];

    /* Diagnostic checkpoint — all printfs BEFORE the stack switch.
    printf("[sched] starting TID %u \"%s\"  entry=0x%08X  PSP=0x%08X\r\n",
           (unsigned)first->tid, first->name,
           (unsigned)(uintptr_t)entry, (unsigned)psp_init);
    */
    stdio_flush();

    /* 3. Set PSP to the top of the first thread's initial exception frame. */
    __set_PSP(psp_init);

    /* 4. Switch Thread mode to use PSP (CONTROL.SPSEL = 1).
     *    After __isb() every subsequent Thread-mode stack operation uses PSP.
     *    DO NOT call any C function between here and entry(arg): the compiler
     *    may spill locals to the new stack and overwrite the exception frame. */
    __set_CONTROL(__get_CONTROL() | 0x02u);
    __isb();

    /* 5. Start the SysTick timer (1 ms period). */
    SysTick_Config(clock_get_hz(clk_sys) / 1000u);

    /* 6. Enable global interrupts — SysTick and PendSV may now fire. */
    __enable_irq();

    /* 7. Call the thread's entry function directly.  The SysTick/PendSV
     *    machinery will preempt it on the first tick if a higher-priority
     *    thread becomes ready.  entry and arg are in CPU registers here
     *    (not on any stack), so the PSP switch above cannot corrupt them. */
    entry(arg);

    /* Unreachable in normal operation. */
    /* If entry returns, loop forever (the idle thread never returns). */
    for (;;) { __wfi(); }
}

/* -------------------------------------------------------------------------
 * sched_init_core1
 *
 * Configure Core 1's own NVIC interrupt priorities (each Cortex-M0+ core has
 * an independent NVIC).  Call from Core 1 before sched_start_core1().
 * ------------------------------------------------------------------------- */
void sched_init_core1(void)
{
    NVIC_SetPriority(PendSV_IRQn,  0xFFu);
    NVIC_SetPriority(SysTick_IRQn, 0x40u);
}

/* -------------------------------------------------------------------------
 * sched_start_core1
 *
 * Mirrors sched_start() but selects the first Core-1-eligible thread
 * (affinity == THREAD_AFFINITY_ANY or affinity == THREAD_AFFINITY_C1).
 * Sets current_tcb[1], switches Core 1 to PSP, starts Core 1's SysTick,
 * enables IRQs, and calls the thread's entry function directly.
 * This function never returns.
 * ------------------------------------------------------------------------- */
void sched_start_core1(void)
{
    /* Find the first Core-1-eligible READY thread.  Core 0 is already
     * scheduling, so pick and claim it under sched_lock: otherwise both
     * cores could start the same THREAD_AFFINITY_ANY thread. */
    uint32_t save = spinlock_irq_acquire(&sched_lock);
    tcb_t *first = NULL;
    for (uint8_t p = 0; p < NUM_PRIORITIES && first == NULL; p++) {
        for (tcb_t *t = ready_queues[p]; t != NULL; t = t->next) {
            if (t->state == THREAD_READY &&
                (t->affinity == THREAD_AFFINITY_ANY ||
                 t->affinity == THREAD_AFFINITY_C1)) {
                first = t;
                break;
            }
        }
    }

    if (first != NULL) {
        first->state   = THREAD_RUNNING;
        current_tcb[1] = first;
    }
    spinlock_irq_release(&sched_lock, save);

    if (first == NULL) {
        printf("\r\nPANIC: sched_start_core1 — no ready thread for Core 1\r\n");
        for (;;) { __wfi(); }
    }

    /* Read entry/arg from the initial exception frame before PSP switch
     * (same reasoning as sched_start — see comment there). */
    uint32_t *hw_frame_bottom = first->saved_sp + 8;
    uint32_t  psp_init        = (uint32_t)(uintptr_t)(hw_frame_bottom + 8);

    register void (*entry)(void *) = (void (*)(void *))((uintptr_t)first->saved_sp[14]);
    register void  *arg            = (void *)(uintptr_t)first->saved_sp[8];

    __set_PSP(psp_init);
    __set_CONTROL(__get_CONTROL() | 0x02u);
    __isb();

    /* Start Core 1's own SysTick (1 ms period). */
    SysTick_Config(clock_get_hz(clk_sys) / 1000u);

    __enable_irq();

    entry(arg);

    for (;;) { __wfi(); }
}
