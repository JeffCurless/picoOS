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

/*
 * tests/sync/test_sync.c — host-native tests for the picoOS sync primitives.
 *
 * Scheduler calls (sched_block, sched_unblock, sched_yield) are provided by
 * mock_sched.c as stubs.  Because sched_yield() is a no-op, tests cover only
 * the non-blocking fast paths:
 *
 *   Spinlock   — acquire / release, IRQ-save variant
 *   Mutex      — init state, lock-free, unlock, re-lock
 *   Semaphore  — init count, signal, wait when count > 0
 *   Event flags — set, clear, wait when condition already satisfied
 *   Message queue — send / recv round-trips, FIFO order, capacity, size clamp
 *
 * Build (from tests/):
 *   cmake -B build && make -C build
 *   ./build/test_sync
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "sync.h"
#include "task.h"    /* tcb_t, current_tcb */
#include "../framework.h"

/* External symbols provided by mock_sched.c -------------------------------- */
extern void (*mock_yield_hook)(void);
extern int    mock_kill_point_calls;

#ifdef PICOOS_LOCK_DEBUG
#include <setjmp.h>
extern jmp_buf     mock_lock_panic_jmp;
extern bool        mock_lock_panic_fired;
extern char        mock_lock_panic_type[32];
extern int32_t     mock_lock_panic_wait_tid;
extern int32_t     mock_lock_panic_hold_tid;
extern const char *mock_lock_panic_wait_file;
extern const char *mock_lock_panic_hold_file;
#endif

/* -------------------------------------------------------------------------
 * Spinlock tests
 * ------------------------------------------------------------------------- */

static void test_spinlock_default_state(void)
{
    BEGIN_TEST(spinlock_default_state_is_unlocked);
    spinlock_t s = {0};
    CHECK(s.lock == 0u, "zero-initialised spinlock must have lock == 0 (free)");
    END_TEST();
}

static void test_spinlock_acquire_sets_lock(void)
{
    BEGIN_TEST(spinlock_acquire_sets_lock_to_1);
    spinlock_t s = {0};
    uint32_t saved = spinlock_irq_acquire(&s);
    CHECK(s.lock == 1u, "lock must be 1 after acquire");
    spinlock_irq_release(&s, saved);
    END_TEST();
}

static void test_spinlock_release_clears_lock(void)
{
    BEGIN_TEST(spinlock_release_clears_lock_to_0);
    spinlock_t s = {0};
    uint32_t saved = spinlock_irq_acquire(&s);
    spinlock_irq_release(&s, saved);
    CHECK(s.lock == 0u, "lock must be 0 after release");
    END_TEST();
}

static void test_spinlock_irq_acquire_release(void)
{
    BEGIN_TEST(spinlock_irq_acquire_release_round_trip);
    spinlock_t s = {0};
    uint32_t saved = spinlock_irq_acquire(&s);
    CHECK(s.lock == 1u, "irq_acquire must set lock to 1");
    spinlock_irq_release(&s, saved);
    CHECK(s.lock == 0u, "irq_release must set lock back to 0");
    END_TEST();
}

static void test_spinlock_reacquire_after_release(void)
{
    BEGIN_TEST(spinlock_reacquire_after_release);
    spinlock_t s = {0};
    uint32_t saved = spinlock_irq_acquire(&s);
    spinlock_irq_release(&s, saved);
    saved = spinlock_irq_acquire(&s);
    CHECK(s.lock == 1u, "lock must be 1 on second acquire");
    spinlock_irq_release(&s, saved);
    END_TEST();
}

/* -------------------------------------------------------------------------
 * Mutex tests
 * ------------------------------------------------------------------------- */

static void test_mutex_init_state(void)
{
    BEGIN_TEST(mutex_init_state);
    kmutex_t m;
    kmutex_init(&m);
    CHECK(m.owner_tid == -1,    "owner_tid must be -1 after init");
    CHECK(m.count     == 0u,    "count must be 0 after init");
    CHECK(m.waiters   == NULL,  "waiters must be NULL after init");
    CHECK(m.spin.lock == 0u,    "internal spinlock must be free after init");
    END_TEST();
}

static void test_mutex_lock_when_free(void)
{
    BEGIN_TEST(mutex_lock_when_free);
    kmutex_t m;
    kmutex_init(&m);
    kmutex_lock(&m);
    CHECK(m.owner_tid == (int32_t)CURRENT_TCB->tid,
          "owner_tid must equal current thread's tid after lock");
    CHECK(m.count == 1u, "count must be 1 after lock");
    kmutex_unlock(&m);
    END_TEST();
}

static void test_mutex_unlock(void)
{
    BEGIN_TEST(mutex_unlock_clears_owner);
    kmutex_t m;
    kmutex_init(&m);
    kmutex_lock(&m);
    kmutex_unlock(&m);
    CHECK(m.owner_tid == -1, "owner_tid must be -1 after unlock");
    CHECK(m.count     == 0u, "count must be 0 after unlock");
    END_TEST();
}

static void test_mutex_relock_after_unlock(void)
{
    BEGIN_TEST(mutex_relock_after_unlock);
    kmutex_t m;
    kmutex_init(&m);
    kmutex_lock(&m);
    kmutex_unlock(&m);
    kmutex_lock(&m);
    CHECK(m.owner_tid == (int32_t)CURRENT_TCB->tid,
          "owner_tid must be set again after second lock");
    kmutex_unlock(&m);
    END_TEST();
}

static void test_mutex_trylock(void)
{
    BEGIN_TEST(mutex_trylock);
    kmutex_t m;
    kmutex_init(&m);
    uint32_t depth = CURRENT_TCB->mutex_depth;
    CHECK(kmutex_trylock(&m), "a free mutex is taken");
    CHECK(m.owner_tid == (int32_t)CURRENT_TCB->tid, "the caller owns it");
    CHECK(CURRENT_TCB->mutex_depth == depth + 1u, "a kill waits for it");
    CHECK(!kmutex_trylock(&m), "a held mutex is refused");
    CHECK(CURRENT_TCB->mutex_depth == depth + 1u, "a refusal is not counted");
    CHECK(m.waiters == NULL, "and does not wait");
    kmutex_unlock(&m);
    CHECK(CURRENT_TCB->mutex_depth == depth, "unlock balances the count");
    CHECK(kmutex_trylock(&m), "it can be taken again");
    kmutex_unlock(&m);
    END_TEST();
}

/* A kill waits while the thread holds a kmutex (#26): mutex_depth counts
 * held mutexes, and the last unlock reaches sched_kill_point(). */
static void test_mutex_depth_and_kill_point(void)
{
    BEGIN_TEST(mutex_depth_and_kill_point);
    kmutex_t a, b;
    kmutex_init(&a);
    kmutex_init(&b);
    tcb_t *self = (tcb_t *)CURRENT_TCB;
    self->mutex_depth = 0u;
    mock_kill_point_calls = 0;

    kmutex_lock(&a);
    CHECK(self->mutex_depth == 1u, "depth must be 1 holding one mutex");
    kmutex_lock(&b);
    CHECK(self->mutex_depth == 2u, "depth must be 2 holding two mutexes");
    kmutex_unlock(&b);
    CHECK(self->mutex_depth == 1u, "depth must drop to 1");
    CHECK(mock_kill_point_calls == 0, "no kill point while a mutex is held");
    kmutex_unlock(&a);
    CHECK(self->mutex_depth == 0u, "depth must be 0 after the last unlock");
    CHECK(mock_kill_point_calls == 1, "last unlock must reach the kill point");
    END_TEST();
}

/* Only the owner can unlock (#20). */
static void test_mutex_unlock_by_non_owner_is_refused(void)
{
    BEGIN_TEST(mutex_unlock_by_non_owner_is_refused);
    kmutex_t m;
    kmutex_init(&m);
    tcb_t *self = (tcb_t *)CURRENT_TCB;
    self->mutex_depth = 0u;
    mock_kill_point_calls = 0;

    m.owner_tid = (int32_t)self->tid + 100;   /* held by someone else */
    m.count     = 1u;
    tcb_t waiter = { .tid = 50u, .state = THREAD_BLOCKED };
    m.waiters = &waiter;
    CHECK(!kmutex_unlock(&m), "unlock by another thread must be refused");
    CHECK(m.owner_tid == (int32_t)self->tid + 100 && m.count == 1u, "mutex must stay locked");
    CHECK(m.waiters == &waiter && waiter.state == THREAD_BLOCKED, "nobody must be woken");
    CHECK(self->mutex_depth == 0u, "depth must not underflow");
    CHECK(mock_kill_point_calls == 0, "non-owner unlock is no kill point");

    kmutex_init(&m);
    CHECK(!kmutex_unlock(&m), "unlock of a free mutex must be refused");
    kmutex_lock(&m);
    CHECK(kmutex_unlock(&m), "unlock by the owner must succeed");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * Semaphore tests
 * ------------------------------------------------------------------------- */

static void test_semaphore_init_count(void)
{
    BEGIN_TEST(semaphore_init_count);
    ksemaphore_t s;
    ksemaphore_init(&s, 5);
    CHECK(s.count   == 5,    "count must equal the initial value");
    CHECK(s.waiters == NULL, "waiters must be NULL after init");
    END_TEST();
}

static void test_semaphore_signal_increments(void)
{
    BEGIN_TEST(semaphore_signal_increments_count);
    ksemaphore_t s;
    ksemaphore_init(&s, 0);
    ksemaphore_signal(&s);
    CHECK(s.count == 1, "count must be 1 after one signal");
    ksemaphore_signal(&s);
    CHECK(s.count == 2, "count must be 2 after two signals");
    END_TEST();
}

static void test_semaphore_wait_decrements(void)
{
    BEGIN_TEST(semaphore_wait_decrements_count);
    ksemaphore_t s;
    ksemaphore_init(&s, 3);
    ksemaphore_wait(&s);
    CHECK(s.count == 2, "count must be 2 after one wait on count=3");
    ksemaphore_wait(&s);
    CHECK(s.count == 1, "count must be 1 after two waits on count=3");
    END_TEST();
}

static void test_semaphore_signal_wait_neutral(void)
{
    BEGIN_TEST(semaphore_signal_then_wait_restores_count);
    ksemaphore_t s;
    ksemaphore_init(&s, 2);
    ksemaphore_signal(&s);   /* count → 3 */
    ksemaphore_wait(&s);     /* count → 2 */
    CHECK(s.count == 2, "count must return to initial value after signal + wait");
    END_TEST();
}

static void test_semaphore_multi_signal_multi_wait(void)
{
    BEGIN_TEST(semaphore_multi_signal_multi_wait);
    ksemaphore_t s;
    ksemaphore_init(&s, 0);

    for (int i = 0; i < 8; i++) ksemaphore_signal(&s);
    CHECK(s.count == 8, "count must be 8 after 8 signals");

    for (int i = 0; i < 8; i++) ksemaphore_wait(&s);
    CHECK(s.count == 0, "count must return to 0 after 8 waits");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * Event flags tests
 * ------------------------------------------------------------------------- */

static void test_event_flags_init_zero(void)
{
    BEGIN_TEST(event_flags_init_zero);
    event_flags_t e;
    event_flags_init(&e);
    CHECK(e.flags   == 0u,   "flags must be 0 after init");
    CHECK(e.waiters == NULL, "waiters must be NULL after init");
    END_TEST();
}

static void test_event_flags_set_individual_bits(void)
{
    BEGIN_TEST(event_flags_set_individual_bits);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0x01u);
    CHECK(e.flags == 0x01u, "bit 0 must be set");

    event_flags_set(&e, 0x8000u);
    CHECK(e.flags == 0x8001u, "bit 15 must be added without clearing bit 0");

    event_flags_set(&e, 0x80000000u);
    CHECK(e.flags == 0x80008001u, "bit 31 must be added without clearing others");

    END_TEST();
}

static void test_event_flags_clear_bits(void)
{
    BEGIN_TEST(event_flags_clear_bits);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0xFFFFFFFFu);
    event_flags_clear(&e, 0x0Fu);
    CHECK((e.flags & 0x0Fu) == 0u,
          "cleared bits must be 0");
    CHECK((e.flags & ~0x0Fu) == (0xFFFFFFFFu & ~0x0Fu),
          "uncleaned bits must remain set");

    END_TEST();
}

static void test_event_flags_clear_unset_bits_is_harmless(void)
{
    BEGIN_TEST(event_flags_clear_of_unset_bits_changes_nothing);
    event_flags_t e;
    event_flags_init(&e);
    event_flags_set(&e, 0x0Fu);

    event_flags_clear(&e, 0xF0u);
    CHECK(e.flags == 0x0Fu, "clearing bits that are not set must change nothing");
    event_flags_clear(&e, 0u);
    CHECK(e.flags == 0x0Fu, "clearing an empty mask must change nothing");
    event_flags_set(&e, 0u);
    CHECK(e.flags == 0x0Fu, "setting an empty mask must change nothing");
    event_flags_clear(&e, 0xFFFFFFFFu);
    CHECK(e.flags == 0u, "clearing every bit leaves none set");
    END_TEST();
}

static void test_event_flags_set_does_not_clear_others(void)
{
    BEGIN_TEST(event_flags_set_does_not_clear_other_bits);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0xAAAAAAAAu);
    event_flags_set(&e, 0x55555555u);
    CHECK(e.flags == 0xFFFFFFFFu, "OR semantics: all bits must be set");

    END_TEST();
}

static void test_event_flags_all_32_bits(void)
{
    BEGIN_TEST(event_flags_all_32_bits_set_and_clear);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0xFFFFFFFFu);
    CHECK(e.flags == 0xFFFFFFFFu, "all 32 bits must be set");

    event_flags_clear(&e, 0xFFFFFFFFu);
    CHECK(e.flags == 0u, "all 32 bits must be cleared");

    END_TEST();
}

static void test_event_flags_wait_any_already_set(void)
{
    BEGIN_TEST(event_flags_wait_any_condition_already_met);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0x01u);
    uint32_t result = event_flags_wait(&e, 0x07u, false);
    CHECK((result & 0x07u) != 0u,
          "wait-for-any must return immediately when any bit in mask is set");

    END_TEST();
}

static void test_event_flags_wait_all_already_set(void)
{
    BEGIN_TEST(event_flags_wait_all_condition_already_met);
    event_flags_t e;
    event_flags_init(&e);

    event_flags_set(&e, 0x07u);   /* set bits 0, 1, 2 */
    uint32_t result = event_flags_wait(&e, 0x07u, true);
    CHECK((result & 0x07u) == 0x07u,
          "wait-for-all must return immediately when all mask bits are set");

    END_TEST();
}

static void test_event_flags_wait_any_partial_match(void)
{
    BEGIN_TEST(event_flags_wait_any_partial_match_satisfied);
    event_flags_t e;
    event_flags_init(&e);

    /* Set only bit 1 out of a 3-bit wait mask. */
    event_flags_set(&e, 0x02u);
    uint32_t result = event_flags_wait(&e, 0x07u, false);
    CHECK((result & 0x02u) != 0u,
          "wait-for-any must succeed when at least one mask bit is set");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * Message queue tests
 * ------------------------------------------------------------------------- */

static void test_mqueue_init_state(void)
{
    BEGIN_TEST(mqueue_init_state);
    mqueue_t q;
    mqueue_init(&q, 16u);
    CHECK(q.count        == 0u,   "count must be 0 after init");
    CHECK(q.head         == 0u,   "head must be 0 after init");
    CHECK(q.tail         == 0u,   "tail must be 0 after init");
    CHECK(q.msg_size     == 16u,  "msg_size must match requested size");
    CHECK(q.send_waiters == NULL, "send_waiters must be NULL after init");
    CHECK(q.recv_waiters == NULL, "recv_waiters must be NULL after init");
    END_TEST();
}

static void test_mqueue_size_clamp(void)
{
    BEGIN_TEST(mqueue_size_clamped_to_MQ_MSG_SIZE);
    mqueue_t q;
    mqueue_init(&q, MQ_MSG_SIZE + 100u);
    CHECK(q.msg_size == MQ_MSG_SIZE,
          "msg_size must be clamped to MQ_MSG_SIZE when request exceeds limit");
    END_TEST();
}

static void test_mqueue_send_recv_single(void)
{
    BEGIN_TEST(mqueue_send_recv_single_message);
    mqueue_t q;
    mqueue_init(&q, 8u);

    uint8_t send_buf[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t recv_buf[8] = {0};

    mqueue_send(&q, send_buf);
    CHECK(q.count == 1u, "count must be 1 after one send");

    mqueue_recv(&q, recv_buf);
    CHECK(q.count == 0u, "count must be 0 after one recv");
    CHECK(memcmp(send_buf, recv_buf, 8) == 0,
          "received bytes must match sent bytes");

    END_TEST();
}

static void test_mqueue_fifo_order(void)
{
    BEGIN_TEST(mqueue_fifo_order_preserved);
    mqueue_t q;
    mqueue_init(&q, sizeof(uint32_t));

    uint32_t vals[4] = {10u, 20u, 30u, 40u};
    for (int i = 0; i < 4; i++) mqueue_send(&q, &vals[i]);

    bool order_ok = true;
    for (int i = 0; i < 4; i++) {
        uint32_t out = 0;
        mqueue_recv(&q, &out);
        if (out != vals[i]) order_ok = false;
    }
    CHECK(order_ok, "messages must be received in the same order they were sent");
    CHECK(q.count == 0u, "count must be 0 after draining all messages");

    END_TEST();
}

static void test_mqueue_fill_to_capacity(void)
{
    BEGIN_TEST(mqueue_fill_to_MQ_MAX_MSG_capacity);
    mqueue_t q;
    mqueue_init(&q, 4u);

    uint32_t val = 0xBEEFu;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        mqueue_send(&q, &val);
    }
    CHECK(q.count == MQ_MAX_MSG,
          "count must equal MQ_MAX_MSG after filling the queue");

    END_TEST();
}

static void test_mqueue_drain_to_empty(void)
{
    BEGIN_TEST(mqueue_drain_to_empty);
    mqueue_t q;
    mqueue_init(&q, 4u);

    uint32_t val = 0xCAFEu;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) mqueue_send(&q, &val);

    uint32_t out;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) mqueue_recv(&q, &out);
    CHECK(q.count == 0u, "count must be 0 after draining all messages");

    END_TEST();
}

static void test_mqueue_msg_content_integrity(void)
{
    BEGIN_TEST(mqueue_message_content_integrity);
    mqueue_t q;
    mqueue_init(&q, 16u);

    /* Send MQ_MAX_MSG different payloads; receive and verify each. */
    uint8_t send_bufs[MQ_MAX_MSG][16];
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        memset(send_bufs[i], (int)(i + 1u), 16);
        mqueue_send(&q, send_bufs[i]);
    }

    bool all_ok = true;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        uint8_t recv_buf[16] = {0};
        mqueue_recv(&q, recv_buf);
        if (memcmp(recv_buf, send_bufs[i], 16) != 0) {
            all_ok = false;
            break;
        }
    }
    CHECK(all_ok, "all received payloads must exactly match the sent payloads");

    END_TEST();
}

/* mqueue_try_send / mqueue_try_recv: the non-blocking pair (safe in IRQs). */
static void test_mqueue_try_send_recv(void)
{
    BEGIN_TEST(mqueue_try_send_and_try_recv_succeed);
    static mqueue_t q;
    mqueue_init(&q, sizeof(uint32_t));

    uint32_t in = 0x1234u, out = 0u;
    CHECK(mqueue_try_send(&q, &in), "try_send to an empty queue must succeed");
    CHECK(q.count == 1u, "count must be 1 after try_send");
    CHECK(mqueue_try_recv(&q, &out), "try_recv from a non-empty queue must succeed");
    CHECK(out == 0x1234u, "try_recv must return the message sent");
    CHECK(q.count == 0u, "count must be 0 after try_recv");

    /* They share the ring with the blocking calls. */
    in = 7u;
    mqueue_send(&q, &in);
    CHECK(mqueue_try_recv(&q, &out) && out == 7u, "try_recv takes what send queued");
    in = 8u;
    CHECK(mqueue_try_send(&q, &in), "try_send to an empty queue must succeed");
    mqueue_recv(&q, &out);
    CHECK(out == 8u, "recv takes what try_send queued");
    END_TEST();
}

static void test_mqueue_try_send_full_refused(void)
{
    BEGIN_TEST(mqueue_try_send_on_full_queue_is_refused);
    static mqueue_t q;
    mqueue_init(&q, sizeof(uint32_t));

    bool all_ok = true;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        all_ok = all_ok && mqueue_try_send(&q, &i);
    }
    CHECK(all_ok, "MQ_MAX_MSG try_sends must all succeed");

    uint32_t extra = 0xDEADu;
    CHECK(!mqueue_try_send(&q, &extra), "try_send to a full queue must return false");
    CHECK(q.count == MQ_MAX_MSG, "a refused try_send must not change count");
    CHECK(q.send_waiters == NULL, "and must not wait");

    /* Nothing was overwritten: the queue still holds 0..MQ_MAX_MSG-1. */
    bool order_ok = true;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        uint32_t out = 0xFFFFFFFFu;
        order_ok = order_ok && mqueue_try_recv(&q, &out) && out == i;
    }
    CHECK(order_ok, "the queued messages are intact and in order");

    /* Room again after one is taken. */
    CHECK(mqueue_try_send(&q, &extra), "try_send succeeds once there is room");
    END_TEST();
}

static void test_mqueue_try_recv_empty_refused(void)
{
    BEGIN_TEST(mqueue_try_recv_on_empty_queue_is_refused);
    static mqueue_t q;
    mqueue_init(&q, sizeof(uint32_t));

    uint32_t out = 0xA5A5A5A5u;
    CHECK(!mqueue_try_recv(&q, &out), "try_recv from an empty queue must return false");
    CHECK(out == 0xA5A5A5A5u, "a refused try_recv must not touch the buffer");
    CHECK(q.count == 0u && q.head == 0u && q.tail == 0u, "nor the queue");
    CHECK(q.recv_waiters == NULL, "and must not wait");

    uint32_t in = 1u;
    mqueue_send(&q, &in);
    mqueue_recv(&q, &out);
    CHECK(!mqueue_try_recv(&q, &out), "drained again: try_recv must return false");
    END_TEST();
}

/* Exactly msg_size bytes are copied: bytes past it are never touched. */
static void test_mqueue_copies_only_msg_size(void)
{
    BEGIN_TEST(mqueue_copies_only_msg_size_bytes);
    static mqueue_t q;
    mqueue_init(&q, 4u);

    uint8_t in[8]  = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t out[8];
    memset(out, 0xEE, sizeof(out));
    mqueue_send(&q, in);
    mqueue_recv(&q, out);
    CHECK(memcmp(out, in, 4) == 0, "the first msg_size bytes arrive");
    bool tail_ok = true;
    for (int i = 4; i < 8; i++) { tail_ok = tail_ok && out[i] == 0xEEu; }
    CHECK(tail_ok, "bytes past msg_size are left alone");
    END_TEST();
}

static void test_mqueue_interleaved_send_recv(void)
{
    BEGIN_TEST(mqueue_interleaved_send_recv);
    mqueue_t q;
    mqueue_init(&q, sizeof(uint32_t));

    /* Alternate: send two, recv one, send one, recv two. */
    uint32_t a = 1u, b = 2u, c = 3u;
    mqueue_send(&q, &a);
    mqueue_send(&q, &b);
    uint32_t out;
    mqueue_recv(&q, &out);
    CHECK(out == 1u, "first recv must return first sent value");
    mqueue_send(&q, &c);
    mqueue_recv(&q, &out);
    CHECK(out == 2u, "second recv must return second sent value");
    mqueue_recv(&q, &out);
    CHECK(out == 3u, "third recv must return third sent value");
    CHECK(q.count == 0u, "queue must be empty after all receives");

    END_TEST();
}

/* =========================================================================
 * Deadlock detection tests  (PICOOS_LOCK_DEBUG only)
 *
 * These tests verify the PICOOS_LOCK_DEBUG instrumentation added to sync.c:
 *
 *   debug init fields    — _init() functions zero all debug fields.
 *   debug acquire fields — _dbg variants set acq_* on the lock and clear
 *                          on release.
 *   macro routing        — the kmutex_lock() macro calls the _dbg variant.
 *   blocked-path fields  — _dbg sets blk_* on the TCB before sched_block().
 *   spinlock timeout     — spinlock_irq_acquire() calls lock_deadlock_panic()
 *                          after PICOOS_LOCK_TIMEOUT_MS of spinning.
 * ========================================================================= */
#ifdef PICOOS_LOCK_DEBUG

/* State used by the yield hook to release a mutex during the blocked path. */
static kmutex_t *_hook_mutex_ptr;
static uint64_t  _hook_blk_time_us;
static const char *_hook_blk_file;
static int       _hook_blk_line;
static const char *_hook_blk_what;
static int32_t   _hook_blk_holder_tid;

static void mutex_capture_and_release_hook(void)
{
    /* Capture TCB debug fields while they're live (before the clear). */
    _hook_blk_time_us    = CURRENT_TCB->blk_time_us;
    _hook_blk_file       = CURRENT_TCB->blk_file;
    _hook_blk_line       = CURRENT_TCB->blk_line;
    _hook_blk_what       = CURRENT_TCB->blk_what;
    _hook_blk_holder_tid = CURRENT_TCB->blk_holder_tid;
    /* Release the mutex so the next iteration of kmutex_lock_dbg succeeds. */
    if (_hook_mutex_ptr) {
        _hook_mutex_ptr->owner_tid = -1;
    }
}

/* --- debug init fields --------------------------------------------------- */
static void test_lock_debug_mutex_init_fields(void)
{
    BEGIN_TEST(lock_debug_mutex_init_zeros_all_debug_fields);
    kmutex_t m;
    kmutex_init(&m);
    CHECK(m.spin.acq_file == NULL,  "spinlock acq_file must be NULL after init");
    CHECK(m.spin.acq_line == 0,     "spinlock acq_line must be 0 after init");
    CHECK(m.spin.acq_tid  == -1,    "spinlock acq_tid must be -1 after init");
    CHECK(m.acq_file      == NULL,  "mutex acq_file must be NULL after init");
    CHECK(m.acq_line      == 0,     "mutex acq_line must be 0 after init");
    CHECK(m.acq_time_us   == 0u,    "mutex acq_time_us must be 0 after init");
    END_TEST();
}

static void test_lock_debug_semaphore_init_fields(void)
{
    BEGIN_TEST(lock_debug_semaphore_init_zeros_spinlock_debug_fields);
    ksemaphore_t s;
    ksemaphore_init(&s, 3);
    CHECK(s.spin.acq_file == NULL,  "spinlock acq_file must be NULL after init");
    CHECK(s.spin.acq_line == 0,     "spinlock acq_line must be 0 after init");
    CHECK(s.spin.acq_tid  == -1,    "spinlock acq_tid must be -1 after init");
    END_TEST();
}

/* --- spinlock debug tracking --------------------------------------------- */
static void test_lock_debug_spinlock_acq_tid(void)
{
    BEGIN_TEST(lock_debug_spinlock_records_and_clears_holder_tid);
    spinlock_t s = {0};
    s.lock     = 0u;
    s.acq_tid  = -1;
    s.acq_file = NULL;
    s.acq_line = 0;

    uint32_t saved = spinlock_irq_acquire(&s);
    CHECK(s.acq_tid == (int32_t)CURRENT_TCB->tid,
          "acq_tid must equal current TID after acquire");
    spinlock_irq_release(&s, saved);
    CHECK(s.acq_tid  == -1,   "acq_tid must be -1 after release");
    CHECK(s.acq_file == NULL, "acq_file must be NULL after release");
    END_TEST();
}

/* --- mutex acquire / release debug fields -------------------------------- */
static void test_lock_debug_mutex_acq_fields_on_lock(void)
{
    BEGIN_TEST(lock_debug_mutex_sets_acq_fields_on_lock_and_clears_on_unlock);
    kmutex_t m;
    kmutex_init(&m);

    /* Use the _dbg variant directly so we control the file/line. */
    kmutex_lock_dbg(&m, "sentinel_file.c", 999);

    CHECK(m.acq_file != NULL,                       "acq_file must not be NULL after lock");
    CHECK(strcmp(m.acq_file, "sentinel_file.c") == 0, "acq_file must match argument");
    CHECK(m.acq_line == 999,                        "acq_line must match argument");
    CHECK(m.acq_time_us != 0u,                      "acq_time_us must be non-zero after lock");
    CHECK(m.owner_tid == (int32_t)CURRENT_TCB->tid, "owner_tid must be current TID");

    kmutex_unlock(&m);

    CHECK(m.acq_file  == NULL, "acq_file must be NULL after unlock");
    CHECK(m.acq_line  == 0,    "acq_line must be 0 after unlock");
    CHECK(m.owner_tid == -1,   "owner_tid must be -1 after unlock");
    END_TEST();
}

/* --- macro wrapper routes to _dbg ---------------------------------------- */
static void test_lock_debug_macro_wrapper_routes_to_dbg(void)
{
    BEGIN_TEST(lock_debug_kmutex_lock_macro_calls_dbg_variant);
    kmutex_t m;
    kmutex_init(&m);

    /* kmutex_lock() expands to kmutex_lock_dbg(m, __FILE__, __LINE__) */
    kmutex_lock(&m);

    CHECK(m.acq_file != NULL,  "macro wrapper must call _dbg and set acq_file");
    CHECK(m.acq_line >  0,     "macro wrapper must call _dbg and set acq_line > 0");

    kmutex_unlock(&m);
    END_TEST();
}

/* --- blocked-path TCB fields --------------------------------------------- */
static void test_lock_debug_mutex_blk_fields_on_block(void)
{
    BEGIN_TEST(lock_debug_mutex_dbg_sets_tcb_blk_fields_before_sched_block);

    kmutex_t m;
    kmutex_init(&m);

    /* Simulate the mutex being held by a different thread (TID 42). */
    m.owner_tid = 42;
    m.acq_file  = "other_thread.c";
    m.acq_line  = 77;

    /* Install hook: runs once during sched_yield() after sched_block().
     * It captures the TCB blk_* fields (still live at that moment) and
     * then releases the mutex so the next iteration acquires it. */
    _hook_mutex_ptr = &m;
    _hook_blk_time_us = 0u;
    mock_yield_hook = mutex_capture_and_release_hook;

    /* kmutex_lock_dbg will:
     *  1. Find mutex held → set TCB blk_* fields
     *  2. sched_block() → state = BLOCKED
     *  3. sched_yield() → hook fires: capture fields, release mutex
     *  4. Clear blk_time_us
     *  5. Loop back → mutex free → acquire → return */
    kmutex_lock_dbg(&m, "caller_file.c", 55);

    /* After successful acquire, verify what the hook captured. */
    CHECK(_hook_blk_time_us != 0u,
          "blk_time_us must be non-zero when thread is blocked");
    CHECK(_hook_blk_file != NULL && strcmp(_hook_blk_file, "caller_file.c") == 0,
          "blk_file must equal the call-site file passed to _dbg");
    CHECK(_hook_blk_line == 55,
          "blk_line must equal the call-site line passed to _dbg");
    CHECK(_hook_blk_what != NULL && strcmp(_hook_blk_what, "mutex") == 0,
          "blk_what must be \"mutex\" for a mutex block");
    CHECK(_hook_blk_holder_tid == 42,
          "blk_holder_tid must snapshot the holder TID at block time");

    /* After acquiring, blk_time_us must be cleared. */
    CHECK(CURRENT_TCB->blk_time_us == 0u,
          "blk_time_us must be 0 after the lock is acquired");

    /* The acq_* fields on the mutex must now reflect our acquisition. */
    CHECK(m.owner_tid == (int32_t)CURRENT_TCB->tid,
          "owner_tid must equal current TID after retry-acquire");
    CHECK(m.acq_file != NULL && strcmp(m.acq_file, "caller_file.c") == 0,
          "acq_file must be set on successful acquire");

    kmutex_unlock(&m);
    END_TEST();
}

/* --- spinlock timeout → deadlock panic ----------------------------------- */
static void test_lock_debug_spinlock_timeout_fires(void)
{
    BEGIN_TEST(lock_debug_spinlock_timeout_calls_deadlock_panic);

    spinlock_t s = {0};
    s.lock     = 1u;    /* pre-locked — simulate another holder */
    s.acq_tid  = 99;    /* holder TID */
    s.acq_file = "holder.c";
    s.acq_line = 123;

    mock_lock_panic_fired    = false;
    mock_lock_panic_wait_tid = 0;
    mock_lock_panic_hold_tid = 0;
    memset(mock_lock_panic_type, 0, sizeof(mock_lock_panic_type));

    if (setjmp(mock_lock_panic_jmp) == 0) {
        /* This spins until PICOOS_LOCK_TIMEOUT_MS elapses, then panics. */
        uint32_t saved = spinlock_irq_acquire(&s);
        /* Should never reach here. */
        spinlock_irq_release(&s, saved);
        CHECK(false, "spinlock_irq_acquire must have panicked before returning");
    } else {
        /* longjmp arrived — verify panic fired with the right information. */
        CHECK(mock_lock_panic_fired,
              "lock_deadlock_panic must have been called");
        CHECK(strcmp(mock_lock_panic_type, "spinlock") == 0,
              "panic lock_type must be \"spinlock\"");
        CHECK(mock_lock_panic_hold_tid == 99,
              "panic must report holder TID from s.acq_tid");
        CHECK(mock_lock_panic_wait_tid == (int32_t)CURRENT_TCB->tid,
              "panic must report current thread as the waiter");
    }

    /* Restore the spinlock so it doesn't interfere with subsequent tests. */
    s.lock    = 0u;
    s.acq_tid = -1;

    END_TEST();
}

#endif /* PICOOS_LOCK_DEBUG */

/* -------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------
 * Kill of a blocked thread (#5)
 *
 * A thread killed while it waits on a primitive used to stay on the waiter
 * list until the primitive was signalled again; if it never was, the TCB
 * and stack leaked.  sync_kill() now unlinks it under the list's lock and
 * hands it back to be freed.  The tests block the one mock thread, and the
 * yield hook (running "while it is blocked") kills it, checks, then lets
 * the wait finish so the test can continue.
 * ------------------------------------------------------------------------- */
static ksemaphore_t   kb_sem;
static event_flags_t  kb_ev;
static kill_result_t  kb_result;
static bool           kb_was_listed;
static bool           kb_list_empty;
static bool           kb_fields_clear;

static void kill_blocked_sem_hook(void)
{
    tcb_t *self    = (tcb_t *)current_tcb[0];
    kb_was_listed  = (kb_sem.waiters == self && self->wait_list == &kb_sem.waiters &&
                      self->wait_lock == &kb_sem.spin);
    kb_result      = sync_kill(self, self->tid);
    kb_list_empty  = (kb_sem.waiters == NULL);
    kb_fields_clear = (self->wait_list == NULL && self->wait_lock == NULL &&
                       self->wait_next == NULL);
    self->state    = THREAD_RUNNING;   /* the mock "thread" carries on */
    kb_sem.count   = 1;                /* let ksemaphore_wait() return  */
}

static void test_kill_blocked_semaphore_waiter(void)
{
    BEGIN_TEST(kill_unlinks_blocked_semaphore_waiter);
    ksemaphore_init(&kb_sem, 0);
    mock_yield_hook = kill_blocked_sem_hook;
    ksemaphore_wait(&kb_sem);

    CHECK(kb_was_listed,   "the blocked thread records its list and lock");
    CHECK(kb_result == KILL_FREE, "sync_kill hands a blocked waiter back to be freed");
    CHECK(kb_list_empty,   "it is unlinked from the semaphore's waiter list");
    CHECK(kb_fields_clear, "and its wait_list/wait_lock/wait_next are cleared");
    END_TEST();
}

/* #27: the TCB of a thread that exited may already be another thread's. */
static void kill_stale_tid_hook(void)
{
    tcb_t *self    = (tcb_t *)current_tcb[0];
    kb_result      = sync_kill(self, self->tid + 1u);
    kb_was_listed  = (kb_sem.waiters == self && self->state == THREAD_BLOCKED);
    ksemaphore_signal(&kb_sem);        /* a normal wake-up still works */
    self->state    = THREAD_RUNNING;
}

static void test_kill_of_a_reused_tcb(void)
{
    BEGIN_TEST(kill_with_a_stale_tid_leaves_the_new_thread_alone);
    ksemaphore_init(&kb_sem, 0);
    mock_yield_hook = kill_stale_tid_hook;
    ksemaphore_wait(&kb_sem);

    CHECK(kb_result == KILL_GONE, "sync_kill says that the thread is gone");
    CHECK(kb_was_listed, "the thread that has the TCB now still waits");
    END_TEST();
}

static jmp_buf kb_left_wait;

/* Leave a blocked event_flags_wait() with the thread still on the list. */
static void leave_event_wait_hook(void)
{
    longjmp(kb_left_wait, 1);
}

static void kill_blocked_event_hook(void)
{
    tcb_t *self    = (tcb_t *)current_tcb[0];
    kb_was_listed  = (kb_ev.waiters == self && self->wait_lock == &kb_ev.spin);
    kb_result      = sync_kill(self, self->tid);
    kb_list_empty  = (kb_ev.waiters == NULL);
    self->state    = THREAD_RUNNING;
    kb_ev.flags    = 0x1u;             /* let event_flags_wait() return */
}

static void test_kill_blocked_event_waiter(void)
{
    BEGIN_TEST(kill_unlinks_blocked_event_flags_waiter);
    event_flags_init(&kb_ev);
    mock_yield_hook = kill_blocked_event_hook;
    (void)event_flags_wait(&kb_ev, 0x1u, false);

    CHECK(kb_was_listed,   "the blocked thread is on the event-flags list");
    CHECK(kb_result == KILL_FREE, "sync_kill hands it back to be freed");
    CHECK(kb_list_empty,   "it is unlinked from the event-flags waiter list");
    END_TEST();
}

/* #13: each waiter keeps its own condition.  Four threads block one after the
 * other, as the mock's current thread. */
static void test_event_waiters_have_their_own_condition(void)
{
    BEGIN_TEST(event_flags_set_wakes_only_waiters_whose_condition_is_met);
    static const struct { uint32_t mask; bool all; } waits[4] = {
        { 0x1u, false }, { 0x6u, true }, { 0x6u, false }, { 0x8u, true },
    };
    tcb_t  t[4];
    tcb_t *real = (tcb_t *)current_tcb[0];
    memset(t, 0, sizeof(t));
    event_flags_init(&kb_ev);

    for (int i = 0; i < 4; i++) {
        current_tcb[0]  = &t[i];
        mock_yield_hook = leave_event_wait_hook;
        if (setjmp(kb_left_wait) == 0) {
            (void)event_flags_wait(&kb_ev, waits[i].mask, waits[i].all);
            CHECK(false, "the thread must block");
        }
    }
    current_tcb[0] = real;

    event_flags_set(&kb_ev, 0x2u);
    CHECK(t[2].state == THREAD_READY, "any of two flags is enough for the third");
    CHECK(t[0].state == THREAD_BLOCKED && t[1].state == THREAD_BLOCKED &&
          t[3].state == THREAD_BLOCKED, "the others still wait");
    CHECK(kb_ev.waiters == &t[0] && t[0].wait_next == &t[1] && t[1].wait_next == &t[3],
          "and are still listed in order");
    event_flags_set(&kb_ev, 0x4u);
    CHECK(t[1].state == THREAD_READY && t[0].state == THREAD_BLOCKED, "now both flags are set");
    event_flags_set(&kb_ev, 0x9u);
    CHECK(t[0].state == THREAD_READY && t[3].state == THREAD_READY, "one call wakes two");
    CHECK(kb_ev.waiters == NULL && t[3].wait_lock == NULL, "nobody is left on the list");
    END_TEST();
}

static void test_kill_unblocked_thread_not_unlinked(void)
{
    BEGIN_TEST(kill_of_thread_on_no_list_leaves_lists_alone);
    tcb_t *self = (tcb_t *)current_tcb[0];
    CHECK(self->wait_lock == NULL, "a running thread is on no waiter list");
    CHECK(sync_kill(self, self->tid) == KILL_DONE, "the mock sched_kill decides (nothing to unlink)");
    END_TEST();
}

int main(void)
{
    printf("picoOS sync primitives — unit tests\n");
    printf("=====================================\n\n");

    /* Spinlock */
    test_spinlock_default_state();
    test_spinlock_acquire_sets_lock();
    test_spinlock_release_clears_lock();
    test_spinlock_irq_acquire_release();
    test_spinlock_reacquire_after_release();

    /* Mutex */
    test_mutex_init_state();
    test_mutex_lock_when_free();
    test_mutex_unlock();
    test_mutex_relock_after_unlock();
    test_mutex_trylock();
    test_mutex_depth_and_kill_point();
    test_mutex_unlock_by_non_owner_is_refused();

    /* Semaphore */
    test_semaphore_init_count();
    test_semaphore_signal_increments();
    test_semaphore_wait_decrements();
    test_semaphore_signal_wait_neutral();
    test_semaphore_multi_signal_multi_wait();

    /* Event flags */
    test_event_flags_init_zero();
    test_event_flags_set_individual_bits();
    test_event_flags_clear_bits();
    test_event_flags_set_does_not_clear_others();
    test_event_flags_clear_unset_bits_is_harmless();
    test_event_flags_all_32_bits();
    test_event_flags_wait_any_already_set();
    test_event_flags_wait_all_already_set();
    test_event_flags_wait_any_partial_match();

    /* Message queue */
    test_mqueue_init_state();
    test_mqueue_size_clamp();
    test_mqueue_send_recv_single();
    test_mqueue_fifo_order();
    test_mqueue_fill_to_capacity();
    test_mqueue_drain_to_empty();
    test_mqueue_msg_content_integrity();
    test_mqueue_interleaved_send_recv();
    test_mqueue_try_send_recv();
    test_mqueue_try_send_full_refused();
    test_mqueue_try_recv_empty_refused();
    test_mqueue_copies_only_msg_size();
    test_kill_blocked_semaphore_waiter();
    test_kill_blocked_event_waiter();
    test_kill_of_a_reused_tcb();
    test_event_waiters_have_their_own_condition();
    test_kill_unblocked_thread_not_unlinked();

#ifdef PICOOS_LOCK_DEBUG
    printf("\nDeadlock detection (PICOOS_LOCK_DEBUG)\n");
    printf("----------------------------------------\n\n");

    /* Debug field initialisation */
    test_lock_debug_mutex_init_fields();
    test_lock_debug_semaphore_init_fields();

    /* Per-lock holder tracking */
    test_lock_debug_spinlock_acq_tid();
    test_lock_debug_mutex_acq_fields_on_lock();

    /* Macro wrapper verification */
    test_lock_debug_macro_wrapper_routes_to_dbg();

    /* Blocked-path TCB field recording */
    test_lock_debug_mutex_blk_fields_on_block();

    /* Spinlock timeout → panic (the primary deadlock detection test) */
    test_lock_debug_spinlock_timeout_fires();
#endif

    SUMMARY();
}
