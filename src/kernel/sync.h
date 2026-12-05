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
 * in a product or service without prior written permission from the copyright holder.
 */

#ifndef KERNEL_SYNC_H
#define KERNEL_SYNC_H

#include <stdint.h>
#include <stdbool.h>
#include "task.h"
#include "sched.h"   /* kill_result_t */

/* -------------------------------------------------------------------------
 * Deadlock detection (debug builds only)
 *
 * Enable by building with -DPICOOS_LOCK_DEBUG=1  (see CMakeLists option).
 * Override the timeout with -DPICOOS_LOCK_TIMEOUT_MS=N  (default 5000 ms).
 *
 * When any blocking lock call waits longer than PICOOS_LOCK_TIMEOUT_MS,
 * lock_deadlock_panic() prints the lock type, waiting thread TID/file/line,
 * and known holder info, then halts the system.  Waiting for a spinlock is
 * timed too, except for one with a hardware spinlock of its own: there a core
 * spins for ever, with or without this option.
 * ------------------------------------------------------------------------- */
#ifdef PICOOS_LOCK_DEBUG
#  ifndef PICOOS_LOCK_TIMEOUT_MS
#    define PICOOS_LOCK_TIMEOUT_MS  5000u   /* ms — tune for your workload */
#  endif
#endif

/* -------------------------------------------------------------------------
 * Spinlock
 *
 *   spinlock_irq_acquire / spinlock_irq_release
 *     Saves the current interrupt state, disables interrupts, and acquires
 *     the lock.  The saved state is returned and must be passed back to
 *     spinlock_irq_release so the interrupt state is correctly restored.
 *     Interrupts are off on this core while the lock is held: keep it short,
 *     and never wait, print or yield meanwhile.
 *
 * Create as many as you like.  spinlock_init() gives a lock a hardware spinlock
 * of its own while there are any: only 8 (IDs 24-31) can be claimed, and
 * the kernel, the SDK and the WiFi driver need most of them.  After that it makes a
 * shared one, whose state is the word `lock` in RAM; hardware spinlocks that
 * all shared locks have in common are only used to change that word.  The
 * two kinds work the same.  Different locks may be held inside each other, if
 * everybody takes them in the same order.  Taking one you already hold never
 * returns.  See docs/locking.md.
 * ------------------------------------------------------------------------- */
typedef struct spinlock {   /* tag: task.h points at it (tcb_t.wait_lock) */
    spin_lock_t      *hw;         /* HW spinlock; NULL until spinlock_init()    */
    volatile uint32_t lock;       /* 1 = held; not used by a dedicated lock     */
    bool              shared;     /* hw is shared: only held to change `lock`   */
#ifdef PICOOS_LOCK_DEBUG
    const char       *acq_file;   /* source file where the lock was last taken */
    int               acq_line;   /* source line where the lock was last taken */
    volatile int32_t  acq_tid;    /* TID of current holder (-1 = free)         */
#endif
} spinlock_t;

/* Initialise module-level sync state (call once from main before sched_start). */
void sync_init(void);

/* sync_spinlock_report — diagnostics for the shell `info` command.
 *
 * Reports how many of the 8 scarce "claim-free" RP2040 HW spinlocks (IDs
 * 24-31 — the only range spin_lock_claim_unused() can hand out) are claimed
 * system-wide right now, and how many exist in that range in total.  See the
 * "HW spinlock budget" comment at the top of sync.c for the full picture of
 * how picoOS allocates its HW spinlocks and why this range is the one to
 * watch. */
void sync_spinlock_report(uint32_t *used, uint32_t *total);

/* Must be called once before the spinlock is first used.  Never fails.  Takes
 * one of the 8 claimable hardware spinlocks for good, if one is left. */
void spinlock_init(spinlock_t *s);

/* IRQ-aware pair — saves and restores interrupt enable state. */
uint32_t spinlock_irq_acquire(spinlock_t *s);
void     spinlock_irq_release(spinlock_t *s, uint32_t saved_irq);

/* -------------------------------------------------------------------------
 * Mutex
 *
 * Non-recursive.  Threads that cannot acquire the mutex are moved to
 * BLOCKED state and placed on the waiter queue.
 * ------------------------------------------------------------------------- */
typedef struct {
    spinlock_t       spin;
    volatile int32_t owner_tid;   /* TID of the holding thread, -1 = free  */
    volatile uint32_t count;      /* lock depth (always 0 or 1 here)       */
    tcb_t           *waiters;     /* head of blocked-thread list            */
#ifdef PICOOS_LOCK_DEBUG
    const char      *acq_file;    /* file where the mutex was last locked   */
    int              acq_line;    /* line where the mutex was last locked   */
    uint64_t         acq_time_us; /* time_us_64() when lock was acquired    */
#endif
} kmutex_t;

/* As for all the types below: initialise once, before any thread uses it.
 * Doing it again strands the threads waiting on it. */
void kmutex_init(kmutex_t *m);
/* Sleep until the mutex is free, then take it.  Locking one you already hold
 * never returns. */
void kmutex_lock(kmutex_t *m);
/* Take it if it is free.  Never blocks; false = already held. */
bool kmutex_trylock(kmutex_t *m);
/* Release it and wake the first waiter.  Only the thread that locked it may: for
 * any other nothing changes, and the result is false.  Does not return if the caller was killed while it held
 * the mutex and this was its last one.  Thread context only, like the rest. */
bool kmutex_unlock(kmutex_t *m);

/* -------------------------------------------------------------------------
 * Semaphore
 *
 * Counting semaphore.  count never goes below 0: a thread that finds
 * count == 0 blocks on the waiter list without touching count.
 * ------------------------------------------------------------------------- */
typedef struct {
    spinlock_t       spin;
    volatile int32_t count;    /* available units; always >= 0              */
    tcb_t           *waiters;  /* head of blocked-thread list               */
} ksemaphore_t;

void ksemaphore_init(ksemaphore_t *s, int32_t initial_count);
/* P() / down(): sleep until count > 0, then take one. */
void ksemaphore_wait(ksemaphore_t *s);
/* V() / up(): add one and wake a waiter.  Never blocks; safe in an IRQ. */
void ksemaphore_signal(ksemaphore_t *s);

/* -------------------------------------------------------------------------
 * Event flags
 *
 * A set of 32 independent binary flags.  Threads can wait for any subset
 * of flags (wait_for_all = false) or for all flags in a mask to be set
 * (wait_for_all = true).
 * ------------------------------------------------------------------------- */
typedef struct {
    spinlock_t       spin;
    volatile uint32_t flags;   /* bitmask of currently set flags */
    tcb_t           *waiters;  /* head of blocked-thread list    */
} event_flags_t;

void event_flags_init(event_flags_t *e);   /* all flags clear */
/* Set the flags in mask and wake every thread whose condition is now met.
 * Never blocks; safe in an IRQ, like event_flags_clear(). */
void event_flags_set(event_flags_t *e, uint32_t mask);
void event_flags_clear(event_flags_t *e, uint32_t mask);

/*
 * event_flags_wait — block until (flags & mask) satisfies the condition.
 *   wait_for_all = true  : ALL bits in mask must be set before waking.
 *   wait_for_all = false : ANY bit in mask is sufficient to wake.
 * Returns all the flags as they were when the condition was met.  It does
 * not clear any: without event_flags_clear() the next wait returns at once.
 */
uint32_t event_flags_wait(event_flags_t *e, uint32_t mask, bool wait_for_all);

/* -------------------------------------------------------------------------
 * Message queue
 *
 * Fixed-depth, fixed-width ring buffer.  Senders block when full; receivers
 * block when empty.  Messages are copied in and out, always msg_size bytes.
 * An mqueue_t is about 1 KB: make it static, not a local variable.
 * ------------------------------------------------------------------------- */
#define MQ_MAX_MSG  16u
#define MQ_MSG_SIZE 64u

typedef struct {
    spinlock_t       spin;
    uint8_t          buf[MQ_MAX_MSG][MQ_MSG_SIZE];
    uint32_t         msg_size;      /* size of each message in bytes        */
    uint32_t         head;          /* index of next message to read        */
    uint32_t         tail;          /* index of next slot to write          */
    uint32_t         count;         /* number of messages currently queued  */
    tcb_t           *send_waiters;  /* threads blocked on send (queue full) */
    tcb_t           *recv_waiters;  /* threads blocked on recv (queue empty)*/
} mqueue_t;

void mqueue_init(mqueue_t *q, uint32_t msg_size);   /* over MQ_MSG_SIZE is cut to it */
void mqueue_send(mqueue_t *q, const void *msg);     /* sleeps while the queue is full  */
void mqueue_recv(mqueue_t *q, void *msg_out);       /* sleeps while the queue is empty */
/* The same without blocking, so safe in an IRQ.  false = queue full / empty. */
bool mqueue_try_send(mqueue_t *q, const void *msg);
bool mqueue_try_recv(mqueue_t *q, void *msg_out);

/* =========================================================================
 * Deadlock detection — debug variants and macro wrappers
 *
 * When PICOOS_LOCK_DEBUG is defined, every blocking lock call is replaced by
 * a macro that injects __FILE__ / __LINE__ at the call site and delegates to
 * a _dbg variant.  The _dbg variants record the location on the calling
 * thread's TCB before sched_block() and clear it on wake-up.  The SysTick
 * handler in sched.c scans all BLOCKED threads and triggers a panic if any
 * have been waiting beyond PICOOS_LOCK_TIMEOUT_MS.
 * ========================================================================= */
#ifdef PICOOS_LOCK_DEBUG

void kmutex_lock_dbg(kmutex_t *m, const char *file, int line);
void ksemaphore_wait_dbg(ksemaphore_t *s, const char *file, int line);
uint32_t event_flags_wait_dbg(event_flags_t *e, uint32_t mask, bool wait_for_all,
                               const char *file, int line);
void mqueue_send_dbg(mqueue_t *q, const void *msg, const char *file, int line);
void mqueue_recv_dbg(mqueue_t *q, void *msg_out, const char *file, int line);

/* Replace public API with macros that capture the call site. */
#define kmutex_lock(m)                   kmutex_lock_dbg(m, __FILE__, __LINE__)
#define ksemaphore_wait(s)               ksemaphore_wait_dbg(s, __FILE__, __LINE__)
#define event_flags_wait(e, mask, all)   event_flags_wait_dbg(e, mask, all, __FILE__, __LINE__)
#define mqueue_send(q, msg)              mqueue_send_dbg(q, msg, __FILE__, __LINE__)
#define mqueue_recv(q, msg)              mqueue_recv_dbg(q, msg, __FILE__, __LINE__)

#endif /* PICOOS_LOCK_DEBUG */

/* -------------------------------------------------------------------------
 * sync_kill — one attempt at killing thread tid, whose TCB is t.
 * task_kill_thread() repeats it on KILL_RETRY and frees t on KILL_FREE.  A
 * thread blocked on a primitive is unlinked from its waiter list here, under
 * that list's lock, so it is freed at once even if the primitive is never
 * signalled again.
 * ------------------------------------------------------------------------- */
kill_result_t sync_kill(tcb_t *t, uint32_t tid);

#endif /* KERNEL_SYNC_H */
