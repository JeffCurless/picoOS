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
 * test_task.c — thread IDs and the thread table (src/kernel/task.c).
 *
 * A TID says which slot of the table its thread is in (tid % MAX_THREADS), and
 * the TID stored there says whether it is still that thread.  task.c is
 * included, not linked, so that the tests can set next_tid and reach the wrap.
 * Threads are created and freed here but never run.
 */

#include "task.c"

#include <stdlib.h>
#include "../framework.h"

/* --- What task.c needs from the rest of the kernel ------------------------ */
static int live_blocks;

void *kmalloc(size_t size)
{
    void *p = malloc(size);
    live_blocks += (p != NULL);
    return p;
}

void kfree(void *p)
{
    live_blocks -= (p != NULL);
    free(p);
}

void          spinlock_init(spinlock_t *s)                       { (void)s; }
uint32_t      spinlock_irq_acquire(spinlock_t *s)                { (void)s; return 0u; }
void          spinlock_irq_release(spinlock_t *s, uint32_t save) { (void)s; (void)save; }
uint32_t      sched_lock_acquire(void)                           { return 0u; }
void          sched_lock_release(uint32_t save)                  { (void)save; }
void          sched_add_thread(tcb_t *t)                         { (void)t; }
void          sched_yield(void)                                  { }
kill_result_t sync_kill(tcb_t *t, uint32_t tid)
{
    return (t->tid == tid) ? KILL_FREE : KILL_GONE;   /* as for a READY thread */
}

/* --- Helpers -------------------------------------------------------------- */
static pcb_t *proc;

static void entry(void *arg) { (void)arg; }

static void start(void)
{
    task_init();
    proc = task_create_process("test", 1u);
    live_blocks = 0;
}

/* Returns the new thread's TID, 0 on failure. */
static uint32_t make(void)
{
    uint32_t     tid = 0u;
    const tcb_t *t   = task_create_thread_on(proc, "t", entry, NULL, 4u, 512u,
                                             THREAD_AFFINITY_ANY, &tid);
    CHECK((t != NULL) == (tid != 0u), "the TID is set exactly when there is a thread");
    CHECK(t == NULL || t->tid == tid, "the TID returned is the one in the TCB");
    CHECK(t == NULL || task_find_thread(tid) == t, "a new thread is found by its TID");
    return tid;
}

/* Free every thread.  The process goes with the last one. */
static void finish(void)
{
    for (int i = 0; i < MAX_THREADS; i++) {
        task_free_thread(task_get_thread_slot(i));
    }
    CHECK(live_blocks == 0, "all stacks are freed");
}

/* --- Tests ---------------------------------------------------------------- */
static void test_first_tids(void)
{
    BEGIN_TEST(first_tids_count_up_from_1);
    start();
    for (uint32_t i = 1u; i <= 5u; i++) {
        CHECK(make() == i, "TIDs are 1, 2, 3, ...");
    }
    finish();
    END_TEST();
}

static void test_bad_tids(void)
{
    BEGIN_TEST(tids_nobody_has_are_not_found);
    start();
    uint32_t tid = make();
    CHECK(task_find_thread(0u) == NULL, "0 is nobody, though free slots hold it");
    CHECK(task_find_thread(tid + 1u) == NULL, "a TID not given out yet");
    CHECK(task_find_thread(tid + MAX_THREADS) == NULL, "another TID of the same slot");
    CHECK(task_find_thread(UINT32_MAX) == NULL, "an error code used as a TID");
    CHECK(!task_kill_thread(0u) && !task_kill_thread(tid + MAX_THREADS), "nor can they be killed");
    CHECK(task_find_thread(tid) != NULL, "the real thread is still there");
    finish();
    END_TEST();
}

static void test_stale_tid(void)
{
    BEGIN_TEST(tid_of_an_ended_thread_never_means_another);
    start();
    uint32_t keeper = make();          /* keeps the process alive */
    uint32_t old    = make();
    task_free_thread(task_find_thread(old));
    CHECK(task_find_thread(old) == NULL, "gone");

    uint32_t tid = 0u;                 /* until its slot is in use again */
    while (tid % MAX_THREADS != old % MAX_THREADS) {
        task_free_thread(task_find_thread(tid));
        tid = make();
        CHECK(tid != 0u, "there is room");
        if (tid == 0u) { break; }
    }
    CHECK(tid != old, "the slot's new thread has another TID");
    CHECK(task_find_thread(old) == NULL, "the old TID still finds nothing");
    CHECK(!task_kill_thread(old), "a kill with it does nothing");
    CHECK(task_find_thread(tid) != NULL && task_find_thread(keeper) != NULL, "nobody was hit");
    finish();
    END_TEST();
}

static void test_skip_busy(void)
{
    BEGIN_TEST(tids_of_busy_slots_are_skipped);
    start();
    uint32_t a = make(), b = make();   /* 1 and 2 stay */
    uint32_t last = b;
    for (uint32_t i = 0u; i < 5u * MAX_THREADS; i++) {
        uint32_t tid = make();
        uint32_t want = last + 1u;
        while (want % MAX_THREADS == a || want % MAX_THREADS == b) { want++; }
        CHECK(tid == want, "the next TID whose slot is free");
        task_free_thread(task_find_thread(tid));
        last = tid;
    }
    CHECK(task_find_thread(a) != NULL && task_find_thread(b) != NULL, "the others stay");
    finish();
    END_TEST();
}

static void test_full(void)
{
    BEGIN_TEST(full_table);
    start();
    uint32_t tids[MAX_THREADS];
    for (int i = 0; i < MAX_THREADS; i++) {
        tids[i] = make();
        CHECK(tids[i] != 0u, "every slot can be used");
    }
    int blocks = live_blocks;
    CHECK(make() == 0u && make() == 0u, "then creating fails");
    CHECK(live_blocks == blocks, "and does not leak the stack");

    uint32_t freed = tids[MAX_THREADS / 2];
    task_free_thread(task_find_thread(freed));
    uint32_t tid = make();
    CHECK(tid != 0u && tid % MAX_THREADS == freed % MAX_THREADS, "the one free slot is found");
    CHECK(tid != freed, "under a new TID");
    finish();
    END_TEST();
}

/* Create threads across the wrap, with `stay` others alive all the time. */
static void check_wrap(uint32_t stay)
{
    start();
    uint32_t kept[MAX_THREADS];
    next_tid = TID_MAX - MAX_THREADS - stay - 3u;
    for (uint32_t i = 0u; i < stay; i++) { kept[i] = make(); }

    uint32_t last = 0u;
    int      wraps = 0;
    for (uint32_t i = 0u; i < 6u * MAX_THREADS; i++) {
        uint32_t tid = make();
        CHECK(tid != 0u, "a free slot is always found");
        CHECK((int32_t)tid > 0, "a TID is never 0 or negative");
        for (uint32_t k = 0u; k < stay; k++) {
            CHECK(tid != kept[k], "no live thread has the same TID");
            CHECK(task_find_thread(kept[k]) != NULL, "the others stay");
        }
        wraps += (tid < last);
        last = tid;
        task_free_thread(task_find_thread(tid));
    }
    CHECK(wraps == 1, "the numbers wrapped once");
    finish();
}

static void test_wrap(void)
{
    BEGIN_TEST(tids_wrap);
    check_wrap(1u);
    check_wrap(MAX_THREADS / 2u);
    END_TEST();
}

/* With one free slot, the search may start anywhere near the wrap. */
static void test_wrap_one_free(void)
{
    BEGIN_TEST(the_last_free_slot_is_found_across_the_wrap);
    for (uint32_t before = 0u; before < 2u * MAX_THREADS; before++) {
        for (uint32_t hole = 0u; hole < MAX_THREADS; hole++) {
            start();
            for (int i = 0; i < MAX_THREADS; i++) { (void)make(); }
            task_free_thread(task_get_thread_slot((int)hole));
            next_tid = TID_MAX - before;
            uint32_t tid = make();
            CHECK(tid != 0u && tid % MAX_THREADS == hole, "found");
            CHECK((int32_t)tid > 0, "a TID is never 0 or negative");
            finish();
        }
    }
    END_TEST();
}

static void test_process_ends(void)
{
    BEGIN_TEST(process_ends_with_its_last_thread);
    start();
    uint32_t a = make(), b = make();
    CHECK(task_kill_thread(a) && task_find_process(1u) == proc, "one thread left");
    CHECK(task_kill_thread(b) && task_find_process(1u) == NULL, "none left");
    CHECK(live_blocks == 0, "all stacks are freed");
    END_TEST();
}

/* What task_create_process() refuses: PID 0, a PID in use, a full table. */
static void test_process_refusals(void)
{
    BEGIN_TEST(process_creation_refusals);
    start();
    CHECK(proc != NULL && task_find_process(1u) == proc, "a process is made and found");
    CHECK(task_create_process("zero", 0u) == NULL, "PID 0 is refused");
    CHECK(task_create_process("dup", 1u) == NULL, "a PID in use is refused");
    CHECK(task_find_process(1u) == proc, "and the first process is untouched");
    CHECK(task_find_process(0u) == NULL, "PID 0 is never found");
    CHECK(task_find_process(12345u) == NULL, "an unused PID is not found");
    CHECK(!task_kill_process(12345u), "killing an unused PID reports failure");

    int made = 1;   /* proc */
    for (uint32_t pid = 2u; made < MAX_PROCESSES; pid++, made++) {
        CHECK(task_create_process("p", pid) != NULL, "the table fills");
    }
    CHECK(task_create_process("over", 999u) == NULL, "a full table refuses another");
    for (int i = 0; i < MAX_PROCESSES; i++) {
        task_free_process(task_get_process_slot(i));
    }
    CHECK(task_create_process("again", 999u) != NULL, "freed slots can be used again");
    END_TEST();
}

/* task_alloc_pid() stays in its range and skips live PIDs. */
static void test_alloc_pid(void)
{
    BEGIN_TEST(alloc_pid_ranges);
    start();
    CHECK(task_alloc_pid(PID_RANGE_COUNT) == 0u, "an unknown range gives 0");
    CHECK(task_alloc_pid((pid_range_t)-1) == 0u, "so does a negative one");

    uint32_t a = task_alloc_pid(PID_RANGE_SPAWN);
    CHECK(a >= 10u && a <= 49u, "SYS_SPAWN PIDs are 10..49");
    CHECK(!PID_IS_KERNEL(a), "and never in the kernel range");
    CHECK(task_create_process("a", a) != NULL, "the PID can be used");
    uint32_t b = task_alloc_pid(PID_RANGE_RUN);
    CHECK(b >= 100u && b <= 199u, "run PIDs are 100..199");

    /* Fill the 40 spawn PIDs (fewer if the process table is smaller). */
    bool skipped_live = true;
    int  made = 2;   /* proc and a */
    for (; made < MAX_PROCESSES; made++) {
        uint32_t pid = task_alloc_pid(PID_RANGE_SPAWN);
        if (pid == 0u) { break; }
        skipped_live = skipped_live && (task_find_process(pid) == NULL);
        if (task_create_process("s", pid) == NULL) { break; }
    }
    CHECK(skipped_live, "a live PID is never handed out");
    END_TEST();
}

/* What thread creation refuses, and that tid_out is left alone then. */
static void test_thread_refusals(void)
{
    BEGIN_TEST(thread_creation_refusals);
    start();
    uint32_t tid = 0xC0FFEEu;
    CHECK(task_create_thread_on(proc, "tiny", entry, NULL, 4u, MIN_STACK_SIZE - 1u,
                                THREAD_AFFINITY_ANY, &tid) == NULL,
          "a stack below MIN_STACK_SIZE is refused");
    CHECK(tid == 0xC0FFEEu, "tid_out is not written on failure");
    CHECK(live_blocks == 0, "and nothing is allocated");

    CHECK(task_create_thread_on(proc, "min", entry, NULL, 4u, MIN_STACK_SIZE,
                                THREAD_AFFINITY_ANY, &tid) != NULL,
          "MIN_STACK_SIZE itself is accepted");
    CHECK(task_find_thread(tid) != NULL, "and tid_out names the thread");

    proc->alive = false;   /* as task_kill_process() leaves it */
    uint32_t tid2 = 0xC0FFEEu;
    CHECK(task_create_thread_on(proc, "late", entry, NULL, 4u, 512u,
                                THREAD_AFFINITY_ANY, &tid2) == NULL,
          "a process being killed gets no new thread");
    CHECK(tid2 == 0xC0FFEEu, "tid_out is not written on failure");
    CHECK(live_blocks == 1, "the refused thread's stack is freed");
    proc->alive = true;
    finish();
    END_TEST();
}

int main(void)
{
    printf("=== thread table tests (%d slots) ===\n", (int)MAX_THREADS);
    test_first_tids();
    test_bad_tids();
    test_stale_tid();
    test_skip_busy();
    test_full();
    test_wrap();
    test_wrap_one_free();
    test_process_ends();
    test_process_refusals();
    test_alloc_pid();
    test_thread_refusals();
    SUMMARY();
}
