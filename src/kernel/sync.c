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

#include "sync.h"
#include "sched.h"   /* sched_block, sched_unblock, sched_yield, CURRENT_TCB */
#include "arch.h"

#include <string.h>

/* =========================================================================
 * Module-level sync_init
 *
 * Initialises module-level spinlocks that must be claimed before any
 * sync primitive can be used from more than one core simultaneously.
 * Call once from main() before sched_start().
 * ========================================================================= */

/* -------------------------------------------------------------------------
 * HW spinlock budget
 *
 * The RP2040 has 32 HW spinlock registers, but only 8 of them — IDs 24-31,
 * the SDK's "claim-free" range — can be claimed on demand.  IDs 0-13 are
 * reserved for the SDK's own use; 16-23 are a separate "striped" pool that the
 * SDK shares internally for mutex_init()/sem_init()/critical_section_init().
 * On a W board the SDK, lwIP and the CYW43 driver take some of the 8 too.
 *
 * So there are two kinds of spinlock_t:
 *
 *   dedicated  It has a HW spinlock of its own and holds it for as long as the
 *              lock is held.  For the hottest paths in the kernel: heap_lock
 *              (mem.c), sched_lock (sched.c) and task_lock (task.c).
 *   shared     The lock is the word s->lock, in RAM.  Only the test-and-set of
 *              that word needs the hardware, so one of the HW spinlocks in
 *              prim_pool[] is held for a few instructions and never while
 *              waiting.  Any number of locks can share one, and they can be
 *              held inside each other.  All of kmutex_t, ksemaphore_t,
 *              event_flags_t and mqueue_t use these, and so does
 *              spinlock_init() once the 8 are gone.
 *
 * prim_pool[] is the two IDs (14, 15) that the SDK keeps free for an operating
 * system, so it takes none of the 8.
 *
 * History: at first every primitive claimed a HW spinlock of its own, and a
 * handful of them halted the system (9a4ac10).  Then they shared HW spinlocks
 * that were held like dedicated ones, so holding two primitives at once could
 * make a core wait for itself.
 * ------------------------------------------------------------------------- */
#define PRIM_POOL_SIZE 2

static spin_lock_t *prim_pool[PRIM_POOL_SIZE];

static void spinlock_reset(spinlock_t *s, spin_lock_t *hw, bool shared)
{
    s->hw     = hw;
    s->shared = shared;
    s->lock   = 0u;
#ifdef PICOOS_LOCK_DEBUG
    s->acq_file = NULL;
    s->acq_line = 0;
    s->acq_tid  = -1;
#endif
}

/* spinlock_init_shared — make *s a shared lock, which costs no HW spinlock.
 * Which one it borrows for the test-and-set follows from its address: that
 * spreads the locks without a counter that would need a lock itself.  Must be
 * called before *s is used from more than one core. */
static void spinlock_init_shared(spinlock_t *s)
{
    spinlock_reset(s, prim_pool[((uintptr_t)s >> 4) % PRIM_POOL_SIZE], true);
}

void sync_spinlock_report(uint32_t *used, uint32_t *total)
{
    uint32_t n = 0;

    for (uint id = PICO_SPINLOCK_ID_CLAIM_FREE_FIRST; id <= PICO_SPINLOCK_ID_CLAIM_FREE_LAST; id++) {
        if (spin_lock_is_claimed(id)) {
            n++;
        }
    }
    *used  = n;
    *total = (uint32_t)(PICO_SPINLOCK_ID_CLAIM_FREE_LAST - PICO_SPINLOCK_ID_CLAIM_FREE_FIRST + 1);
}

void sync_init(void)
{
    /* Claiming them is only hygiene: spin_lock_claim_unused() never picks these
     * IDs, but a second claim by someone else now fails loudly. */
    static const uint ids[PRIM_POOL_SIZE] = { PICO_SPINLOCK_ID_OS1, PICO_SPINLOCK_ID_OS2 };
    for (uint32_t i = 0u; i < PRIM_POOL_SIZE; i++) {
        spin_lock_claim(ids[i]);
        prim_pool[i] = spin_lock_init(ids[i]);
    }
}

/* Prevent the PICOOS_LOCK_DEBUG macro wrappers declared in sync.h from
 * expanding function-definition tokens below.  External callers still use
 * the macro versions (via their own #include "sync.h"). */
#ifdef PICOOS_LOCK_DEBUG
#undef kmutex_lock
#undef ksemaphore_wait
#undef event_flags_wait
#undef mqueue_send
#undef mqueue_recv
#endif

/* =========================================================================
 * Spinlock
 * =========================================================================
 *
 * spinlock_irq_acquire() saves the interrupt state, disables interrupts for as
 * long as the lock is held, and spinlock_irq_release() restores it.  Interrupts
 * must be off: the critical sections make scheduler calls (sched_block, ...)
 * that must be atomic with respect to PendSV, and a holder that was switched
 * out would keep the other core spinning.
 *
 * Cortex-M0+ has no LDREX/STREX, so cross-core atomicity comes from a HW
 * spinlock: see "HW spinlock budget" for the two kinds.  Before sync_init(),
 * and for a spinlock_t that was never initialised, hw is NULL.  Only core 0
 * runs then, and turning interrupts off is enough.
 * ========================================================================= */

/* spinlock_init — a dedicated lock if there is a free HW spinlock, else a
 * shared one.  Both work the same for the caller. */
void spinlock_init(spinlock_t *s)
{
    int id = spin_lock_claim_unused(false);
    if (id >= 0) {
        spinlock_reset(s, spin_lock_init((uint)id), false);
    } else {
        spinlock_init_shared(s);
    }
}

uint32_t spinlock_irq_acquire(spinlock_t *s)
{
    uint32_t save;

    if (s->hw != NULL && !s->shared) {
        save = spin_lock_blocking(s->hw);
    } else {
#ifdef PICOOS_LOCK_DEBUG
        uint64_t deadline = time_us_64() + (uint64_t)PICOOS_LOCK_TIMEOUT_MS * 1000u;
#endif
        while (1) {
            /* Test and set the word.  The HW spinlock keeps the other core from
             * doing the same, and is released at once. */
            save = (s->hw != NULL) ? spin_lock_blocking(s->hw) : save_and_disable_interrupts();
            bool got = (s->lock == 0u);
            if (got) {
                s->lock = 1u;
            }
            if (s->hw != NULL) {
                spin_unlock_unsafe(s->hw);    /* includes the memory barrier */
            }
            if (got) {
                break;
            }
            restore_interrupts(save);

            /* Wait until it looks free, without the HW spinlock. */
            while (s->lock != 0u) {
#ifdef PICOOS_LOCK_DEBUG
                if (time_us_64() > deadline) {
                    (void)save_and_disable_interrupts();   /* it halts the system */
                    lock_deadlock_panic("spinlock",
                        "(spin-wait)", 0,
                        CURRENT_TCB ? (uint32_t)CURRENT_TCB->tid : 0u,
                        CURRENT_TCB ? CURRENT_TCB->name : "?",
                        s->acq_file, s->acq_line, s->acq_tid);
                }
#endif
                tight_loop_contents();
            }
        }
    }
#ifdef PICOOS_LOCK_DEBUG
    s->acq_tid = CURRENT_TCB ? (int32_t)CURRENT_TCB->tid : -1;
#endif
    return save;
}

void spinlock_irq_release(spinlock_t *s, uint32_t saved_irq)
{
#ifdef PICOOS_LOCK_DEBUG
    s->acq_tid  = -1;
    s->acq_file = NULL;
    s->acq_line = 0;
#endif
    if (s->hw != NULL && !s->shared) {
        spin_unlock(s->hw, saved_irq);
        return;
    }

    /* Everything written under the lock must be visible before it is free.
     * The store itself is atomic, so it needs no HW spinlock. */
    __dmb();
    s->lock = 0u;
    restore_interrupts(saved_irq);
}

/* =========================================================================
 * Internal helpers
 * =========================================================================
 *
 * Waiter queues are singly-linked lists through tcb_t.wait_next, never
 * tcb_t.next: that one links the ready queues, and a thread that blocks is
 * still in its ready queue when it is enqueued here.  Clearing next at that
 * point used to drop every thread queued behind it at the same priority —
 * they stayed READY but were never scheduled again.
 * These helpers must be called with the relevant spinlock already held.
 * ========================================================================= */

/* waiter_enqueue — append t to the tail of the waiter list rooted at *head.
 *
 * Waiters are kept in FIFO order so that the first thread to block is the
 * first to be woken (fair scheduling).  The list is singly-linked through
 * tcb_t.wait_next.  Must be called with the owning spinlock already held. */
static void waiter_enqueue(tcb_t **head, spinlock_t *lock, tcb_t *t)
{
    t->wait_next = NULL;
    t->wait_list = head;   /* lets a kill find and unlink it (sync_kill) */
    t->wait_lock = lock;
    if (*head == NULL) {
        *head = t;
        return;
    }
    tcb_t *cur = *head;
    while (cur->wait_next != NULL) {
        cur = cur->wait_next;
    }
    cur->wait_next = t;
}

/* waiter_dequeue — remove and return the head of the waiter list.
 *
 * Returns NULL if the list is empty.  The returned TCB's wait_next pointer is
 * cleared so it does not dangle.  Must be called with the owning spinlock
 * already held. */
static tcb_t *waiter_dequeue(tcb_t **head)
{
    if (*head == NULL) {
        return NULL;
    }
    tcb_t *t = *head;
    *head = t->wait_next;
    t->wait_next = NULL;
    t->wait_list = NULL;
    t->wait_lock = NULL;
    return t;
}

/* waiter_remove — unlink t from the waiter list rooted at *head, wherever
 * it is.  Must be called with the owning spinlock already held. */
static void waiter_remove(tcb_t **head, tcb_t *t)
{
    for (tcb_t **pp = head; *pp != NULL; pp = &(*pp)->wait_next) {
        if (*pp == t) {
            *pp = t->wait_next;
            break;
        }
    }
    t->wait_next = NULL;
    t->wait_list = NULL;
    t->wait_lock = NULL;
}

/* block_current — block the calling thread on the waiter list *head,
 * guarded by lock, which the caller holds (IRQs off).  The caller then
 * releases the lock and yields.  Returns false if the thread was not
 * queued because a kill is pending on it: it is a ZOMBIE now, and the
 * yield reaps it (sched_block). */
static bool block_current(tcb_t **head, spinlock_t *lock)
{
    tcb_t *self = (tcb_t *)CURRENT_TCB;
    if (!sched_block(self)) {
        return false;
    }
    waiter_enqueue(head, lock, self);
    return true;
}

/* wake_one — hand one wake-up to the first live waiter on the list.  A
 * waiter that was killed while blocked is freed by sched_unblock() instead
 * of woken; pass the wake-up on to the next one, or the live waiters behind
 * it would stay blocked on a free mutex, a counted semaphore, or a queue
 * with room/data.  Must be called with the owning spinlock already held. */
static void wake_one(tcb_t **head)
{
    tcb_t *t;
    while ((t = waiter_dequeue(head)) != NULL && !sched_unblock(t)) {
    }
}

/* sync_kill — one attempt at killing t; task_kill_thread() repeats it on
 * KILL_RETRY.  If t is on a waiter list, take that list's lock first (lock
 * order: the primitive's, then sched_lock), so sched_kill() can mark a
 * BLOCKED t dead and it can be unlinked here in one step.  The caller then
 * frees it at once instead of leaving it for a wake-up that may never
 * come (#5).
 *
 * t->wait_lock is read without a lock to find which lock to take, then
 * checked again under it: if t was woken (or moved) in between, retry.
 * sched_kill() checks that t still is thread tid. */
kill_result_t sync_kill(tcb_t *t, uint32_t tid)
{
    spinlock_t *lock = t->wait_lock;
    uint32_t    save = 0u;

    if (lock != NULL) {
        save = spinlock_irq_acquire(lock);
        if (t->wait_lock != lock) {
            spinlock_irq_release(lock, save);
            return KILL_RETRY;
        }
    }

    kill_result_t r = sched_kill(t, tid, lock != NULL);

    if (lock != NULL) {
        if (r == KILL_FREE) {
            waiter_remove(t->wait_list, t);
        }
        spinlock_irq_release(lock, save);
    }
    return r;
}

/* =========================================================================
 * Mutex
 * ========================================================================= */

void kmutex_init(kmutex_t *m)
{
    spinlock_init_shared(&m->spin);
    m->owner_tid  = -1;
    m->count      = 0u;
    m->waiters    = NULL;
#ifdef PICOOS_LOCK_DEBUG
    m->acq_file      = NULL;
    m->acq_line      = 0;
    m->acq_time_us   = 0u;
#endif
}

void kmutex_lock(kmutex_t *m)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&m->spin);

        if (m->owner_tid == -1) {
            /* Mutex is free — claim it. */
            m->owner_tid = (int32_t)CURRENT_TCB->tid;
            m->count     = 1u;
            CURRENT_TCB->mutex_depth++;   /* a kill now waits for unlock */
            spinlock_irq_release(&m->spin, irq_save);
            return;
        }

        /* Mutex is held by another thread — block and yield. */
        block_current(&m->waiters, &m->spin);
        spinlock_irq_release(&m->spin, irq_save);

        /* When we are unblocked the mutex may still be held; loop. */
        sched_yield();
    }
}

bool kmutex_trylock(kmutex_t *m)
{
    tcb_t   *self     = CURRENT_TCB;
    uint32_t irq_save = spinlock_irq_acquire(&m->spin);
    bool     got      = (m->owner_tid == -1);
    if (got) {
        m->owner_tid = (int32_t)self->tid;
        m->count     = 1u;
        self->mutex_depth++;          /* a kill now waits for unlock */
#ifdef PICOOS_LOCK_DEBUG
        m->acq_file    = "(trylock)";
        m->acq_line    = 0;
        m->acq_time_us = time_us_64();
#endif
    }
    spinlock_irq_release(&m->spin, irq_save);
    return got;
}

/* kmutex_unlock also ends a deferred kill.  sched_kill() does not free a
 * thread that holds a kmutex — that would leave the mutex locked for good —
 * it sets kill_pending instead.  So when the owner drops its last mutex,
 * sched_kill_point() checks for that and, if set, the thread dies here.
 * Only the owner's unlock counts: an unlock by another thread (L5, no
 * owner check) leaves both threads' counts alone. */
void kmutex_unlock(kmutex_t *m)
{
    tcb_t   *self     = CURRENT_TCB;
    uint32_t irq_save = spinlock_irq_acquire(&m->spin);

    bool by_owner = self != NULL && m->owner_tid == (int32_t)self->tid;
    m->owner_tid = -1;
    m->count     = 0u;
#ifdef PICOOS_LOCK_DEBUG
    m->acq_file    = NULL;
    m->acq_line    = 0;
    m->acq_time_us = 0u;
#endif

    /* Wake the first waiting thread (FIFO policy). */
    wake_one(&m->waiters);

    spinlock_irq_release(&m->spin, irq_save);

    if (by_owner && self->mutex_depth > 0u && --self->mutex_depth == 0u) {
        sched_kill_point();   /* returns unless a kill was waiting on us */
    }
}

#ifdef PICOOS_LOCK_DEBUG
void kmutex_lock_dbg(kmutex_t *m, const char *file, int line)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&m->spin);

        if (m->owner_tid == -1) {
            m->owner_tid   = (int32_t)CURRENT_TCB->tid;
            m->count       = 1u;
            m->acq_file    = file;
            m->acq_line    = line;
            m->acq_time_us = time_us_64();
            /* Record location on the spinlock for spinlock-level diagnostics. */
            m->spin.acq_file = file;
            m->spin.acq_line = line;
            CURRENT_TCB->mutex_depth++;   /* a kill now waits for unlock */
            spinlock_irq_release(&m->spin, irq_save);
            return;
        }

        /* Record blocking info on the TCB before yielding. */
        ((tcb_t *)CURRENT_TCB)->blk_time_us     = time_us_64();
        ((tcb_t *)CURRENT_TCB)->blk_file        = file;
        ((tcb_t *)CURRENT_TCB)->blk_line        = line;
        ((tcb_t *)CURRENT_TCB)->blk_what        = "mutex";
        ((tcb_t *)CURRENT_TCB)->blk_holder_tid  = m->owner_tid;
        ((tcb_t *)CURRENT_TCB)->blk_holder_file = m->acq_file;
        ((tcb_t *)CURRENT_TCB)->blk_holder_line = m->acq_line;

        block_current(&m->waiters, &m->spin);
        spinlock_irq_release(&m->spin, irq_save);
        sched_yield();

        /* Unblocked — clear block marker and loop to re-check. */
        ((tcb_t *)CURRENT_TCB)->blk_time_us = 0u;
    }
}
#endif

/* =========================================================================
 * Semaphore
 * ========================================================================= */

void ksemaphore_init(ksemaphore_t *s, int32_t initial_count)
{
    spinlock_init_shared(&s->spin);
    s->count   = initial_count;
    s->waiters = NULL;
}

void ksemaphore_wait(ksemaphore_t *s)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&s->spin);

        if (s->count > 0) {
            s->count--;
            spinlock_irq_release(&s->spin, irq_save);
            return;
        }

        /* Count is 0 — block without touching count. */
        block_current(&s->waiters, &s->spin);
        spinlock_irq_release(&s->spin, irq_save);

        sched_yield();
    }
}

void ksemaphore_signal(ksemaphore_t *s)
{
    uint32_t irq_save = spinlock_irq_acquire(&s->spin);

    s->count++;

    /* Always try to wake a waiter; count > 0 ensures it will succeed. */
    wake_one(&s->waiters);

    spinlock_irq_release(&s->spin, irq_save);
}

#ifdef PICOOS_LOCK_DEBUG
void ksemaphore_wait_dbg(ksemaphore_t *s, const char *file, int line)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&s->spin);

        if (s->count > 0) {
            s->count--;
            spinlock_irq_release(&s->spin, irq_save);
            return;
        }

        ((tcb_t *)CURRENT_TCB)->blk_time_us     = time_us_64();
        ((tcb_t *)CURRENT_TCB)->blk_file        = file;
        ((tcb_t *)CURRENT_TCB)->blk_line        = line;
        ((tcb_t *)CURRENT_TCB)->blk_what        = "semaphore";
        ((tcb_t *)CURRENT_TCB)->blk_holder_tid  = -1;
        ((tcb_t *)CURRENT_TCB)->blk_holder_file = NULL;
        ((tcb_t *)CURRENT_TCB)->blk_holder_line = 0;

        block_current(&s->waiters, &s->spin);
        spinlock_irq_release(&s->spin, irq_save);
        sched_yield();

        ((tcb_t *)CURRENT_TCB)->blk_time_us = 0u;
    }
}
#endif

/* =========================================================================
 * Event flags
 * ========================================================================= */

/* Waiters do not all wait for the same thing, so each leaves its condition in
 * its own TCB (wait_mask, wait_for_all) before it joins the list.  Like the
 * list, that is guarded by the event flags' lock. */
static bool event_satisfied(uint32_t flags, uint32_t mask, bool wait_for_all)
{
    return wait_for_all ? (flags & mask) == mask : (flags & mask) != 0u;
}

/* event_block — block the calling thread until its condition may be met.  The
 * caller holds e's lock, then releases it and yields. */
static void event_block(event_flags_t *e, uint32_t mask, bool wait_for_all)
{
    tcb_t *self = (tcb_t *)CURRENT_TCB;
    self->wait_mask    = mask;
    self->wait_for_all = wait_for_all;
    block_current(&e->waiters, &e->spin);
}

void event_flags_init(event_flags_t *e)
{
    spinlock_init_shared(&e->spin);
    e->flags   = 0u;
    e->waiters = NULL;
}

void event_flags_set(event_flags_t *e, uint32_t mask)
{
    uint32_t irq_save = spinlock_irq_acquire(&e->spin);

    e->flags |= mask;

    /* Wake all threads whose wait condition is now satisfied. */
    tcb_t *next;
    for (tcb_t *t = e->waiters; t != NULL; t = next) {
        next = t->wait_next;
        if (event_satisfied(e->flags, t->wait_mask, t->wait_for_all)) {
            waiter_remove(&e->waiters, t);
            sched_unblock(t);
        }
    }

    spinlock_irq_release(&e->spin, irq_save);
}

void event_flags_clear(event_flags_t *e, uint32_t mask)
{
    uint32_t irq_save = spinlock_irq_acquire(&e->spin);
    e->flags &= ~mask;
    spinlock_irq_release(&e->spin, irq_save);
}

uint32_t event_flags_wait(event_flags_t *e, uint32_t mask, bool wait_for_all)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&e->spin);

        if (event_satisfied(e->flags, mask, wait_for_all)) {
            uint32_t result = e->flags;
            spinlock_irq_release(&e->spin, irq_save);
            return result;
        }

        /* Not yet satisfied — block this thread. */
        event_block(e, mask, wait_for_all);
        spinlock_irq_release(&e->spin, irq_save);

        sched_yield();
        /* Loop back to re-check in case of spurious wakeup. */
    }
}

#ifdef PICOOS_LOCK_DEBUG
uint32_t event_flags_wait_dbg(event_flags_t *e, uint32_t mask, bool wait_for_all,
                               const char *file, int line)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&e->spin);

        if (event_satisfied(e->flags, mask, wait_for_all)) {
            uint32_t result = e->flags;
            spinlock_irq_release(&e->spin, irq_save);
            return result;
        }

        ((tcb_t *)CURRENT_TCB)->blk_time_us     = time_us_64();
        ((tcb_t *)CURRENT_TCB)->blk_file        = file;
        ((tcb_t *)CURRENT_TCB)->blk_line        = line;
        ((tcb_t *)CURRENT_TCB)->blk_what        = "event_flags";
        ((tcb_t *)CURRENT_TCB)->blk_holder_tid  = -1;
        ((tcb_t *)CURRENT_TCB)->blk_holder_file = NULL;
        ((tcb_t *)CURRENT_TCB)->blk_holder_line = 0;

        event_block(e, mask, wait_for_all);
        spinlock_irq_release(&e->spin, irq_save);
        sched_yield();

        ((tcb_t *)CURRENT_TCB)->blk_time_us = 0u;
    }
}
#endif

/* =========================================================================
 * Message queue
 * ========================================================================= */

void mqueue_init(mqueue_t *q, uint32_t msg_size)
{
    spinlock_init_shared(&q->spin);
    q->msg_size     = (msg_size <= MQ_MSG_SIZE) ? msg_size : MQ_MSG_SIZE;
    q->head         = 0u;
    q->tail         = 0u;
    q->count        = 0u;
    q->send_waiters = NULL;
    q->recv_waiters = NULL;
    memset(q->buf, 0, sizeof(q->buf));
}

void mqueue_send(mqueue_t *q, const void *msg)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&q->spin);

        if (q->count < MQ_MAX_MSG) {
            /* Space available — copy message into ring buffer. */
            memcpy(q->buf[q->tail], msg, q->msg_size);
            q->tail = (q->tail + 1u) % MQ_MAX_MSG;
            q->count++;

            /* Wake a waiting receiver if any. */
            wake_one(&q->recv_waiters);

            spinlock_irq_release(&q->spin, irq_save);
            return;
        }

        /* Queue full — block sender. */
        block_current(&q->send_waiters, &q->spin);
        spinlock_irq_release(&q->spin, irq_save);

        sched_yield();
    }
}

void mqueue_recv(mqueue_t *q, void *msg_out)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&q->spin);

        if (q->count > 0u) {
            /* Data available — copy out of ring buffer. */
            memcpy(msg_out, q->buf[q->head], q->msg_size);
            q->head = (q->head + 1u) % MQ_MAX_MSG;
            q->count--;

            /* Wake a waiting sender if any. */
            wake_one(&q->send_waiters);

            spinlock_irq_release(&q->spin, irq_save);
            return;
        }

        /* Queue empty — block receiver. */
        block_current(&q->recv_waiters, &q->spin);
        spinlock_irq_release(&q->spin, irq_save);

        sched_yield();
    }
}

bool mqueue_try_send(mqueue_t *q, const void *msg)
{
    uint32_t irq_save = spinlock_irq_acquire(&q->spin);

    if (q->count >= MQ_MAX_MSG) {
        spinlock_irq_release(&q->spin, irq_save);
        return false;
    }

    memcpy(q->buf[q->tail], msg, q->msg_size);
    q->tail = (q->tail + 1u) % MQ_MAX_MSG;
    q->count++;

    wake_one(&q->recv_waiters);

    spinlock_irq_release(&q->spin, irq_save);
    return true;
}

bool mqueue_try_recv(mqueue_t *q, void *msg_out)
{
    uint32_t irq_save = spinlock_irq_acquire(&q->spin);

    if (q->count == 0u) {
        spinlock_irq_release(&q->spin, irq_save);
        return false;
    }

    memcpy(msg_out, q->buf[q->head], q->msg_size);
    q->head = (q->head + 1u) % MQ_MAX_MSG;
    q->count--;

    wake_one(&q->send_waiters);

    spinlock_irq_release(&q->spin, irq_save);
    return true;
}

#ifdef PICOOS_LOCK_DEBUG
void mqueue_send_dbg(mqueue_t *q, const void *msg, const char *file, int line)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&q->spin);

        if (q->count < MQ_MAX_MSG) {
            memcpy(q->buf[q->tail], msg, q->msg_size);
            q->tail = (q->tail + 1u) % MQ_MAX_MSG;
            q->count++;

            wake_one(&q->recv_waiters);

            spinlock_irq_release(&q->spin, irq_save);
            return;
        }

        ((tcb_t *)CURRENT_TCB)->blk_time_us     = time_us_64();
        ((tcb_t *)CURRENT_TCB)->blk_file        = file;
        ((tcb_t *)CURRENT_TCB)->blk_line        = line;
        ((tcb_t *)CURRENT_TCB)->blk_what        = "mqueue_send";
        ((tcb_t *)CURRENT_TCB)->blk_holder_tid  = -1;
        ((tcb_t *)CURRENT_TCB)->blk_holder_file = NULL;
        ((tcb_t *)CURRENT_TCB)->blk_holder_line = 0;

        block_current(&q->send_waiters, &q->spin);
        spinlock_irq_release(&q->spin, irq_save);
        sched_yield();

        ((tcb_t *)CURRENT_TCB)->blk_time_us = 0u;
    }
}

void mqueue_recv_dbg(mqueue_t *q, void *msg_out, const char *file, int line)
{
    while (1) {
        uint32_t irq_save = spinlock_irq_acquire(&q->spin);

        if (q->count > 0u) {
            memcpy(msg_out, q->buf[q->head], q->msg_size);
            q->head = (q->head + 1u) % MQ_MAX_MSG;
            q->count--;

            wake_one(&q->send_waiters);

            spinlock_irq_release(&q->spin, irq_save);
            return;
        }

        ((tcb_t *)CURRENT_TCB)->blk_time_us     = time_us_64();
        ((tcb_t *)CURRENT_TCB)->blk_file        = file;
        ((tcb_t *)CURRENT_TCB)->blk_line        = line;
        ((tcb_t *)CURRENT_TCB)->blk_what        = "mqueue_recv";
        ((tcb_t *)CURRENT_TCB)->blk_holder_tid  = -1;
        ((tcb_t *)CURRENT_TCB)->blk_holder_file = NULL;
        ((tcb_t *)CURRENT_TCB)->blk_holder_line = 0;

        block_current(&q->recv_waiters, &q->spin);
        spinlock_irq_release(&q->spin, irq_save);
        sched_yield();

        ((tcb_t *)CURRENT_TCB)->blk_time_us = 0u;
    }
}
#endif /* PICOOS_LOCK_DEBUG */
