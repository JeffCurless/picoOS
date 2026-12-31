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

#include "demo.h"
#include "pi.h"
#include "hwtest.h"
#ifdef PICOOS_WIFI_ENABLE
#include "scantest.h"
#endif
#include "../kernel/mem.h"
#include "../kernel/sync.h"
#include "../kernel/syscall.h"
#include "../kernel/task.h"   /* CURRENT_TCB, THREAD_AFFINITY_* */

#include <stdint.h>
#include "../shell/shell.h"


/* =========================================================================
 * Shared IPC objects for the producer-consumer demo
 *
 * These are global so both threads can access them without passing pointers
 * through the 'arg' parameter (which only carries one void*).  For a more
 * complete design, arg would point to a struct holding both.
 * ========================================================================= */

/* Message format: a single 32-bit counter value. */
typedef struct {
    uint32_t value;
} demo_message_t;

/* Semaphore: count = number of unconsumed items available. */
static ksemaphore_t producer_sem;

/* Message queue: producer sends here, consumer reads here. */
static mqueue_t producer_queue;

/* =========================================================================
 * demo_ipc_init — initialises the shared IPC objects.
 *
 * main() calls this once at boot, before any thread runs.  So the apps can be
 * started in any order, on either core, and more than once.  An app must not
 * do it itself: initialising a queue that a thread waits on wipes the list of
 * waiters, and that thread is never woken (#10).
 *
 * The queue outlives the apps.  Messages that were not read stay in it, and a
 * new consumer gets them first.
 * ========================================================================= */
void demo_ipc_init(void)
{
    ksemaphore_init(&producer_sem, 0);
    mqueue_init(&producer_queue, sizeof(demo_message_t));
}

/* =========================================================================
 * demo_producer
 *
 * Runs at priority 4.  Every 500 ms it increments a counter, packs it into
 * a message, sends the message to the queue, then signals the semaphore so
 * the consumer knows an item is ready.
 * ========================================================================= */
void demo_producer(void *arg)
{
    kfree(arg);   /* the argument of "run", unused; NULL is fine */

    CURRENT_TCB->affinity = THREAD_AFFINITY_C0;
    shell_print("[producer] core %u: starting\r\n", (unsigned)sys_getcore());

    uint32_t counter = 0u;

    for (;;) {
        sys_sleep(500);   /* produce one item every 500 ms */

        demo_message_t msg;
        msg.value = counter;
        counter++;

        mqueue_send(&producer_queue, &msg);
        ksemaphore_signal(&producer_sem);

        shell_print("[producer] core %u: sent %u\r\n",
                    (unsigned)sys_getcore(), (unsigned)(counter - 1u));
    }
}

/* =========================================================================
 * demo_consumer
 *
 * Runs at priority 4.  Blocks on the semaphore waiting for the producer,
 * then reads the message from the queue and prints the counter value.
 * ========================================================================= */
void demo_consumer(void *arg)
{
    kfree(arg);   /* the argument of "run", unused; NULL is fine */

    CURRENT_TCB->affinity = THREAD_AFFINITY_C1;
    shell_print("[consumer] core %u: starting\r\n", (unsigned)sys_getcore());

    for (;;) {
        ksemaphore_wait(&producer_sem);   /* block until item available */

        demo_message_t msg;
        mqueue_recv(&producer_queue, &msg);

        shell_print("[consumer] core %u: received %u\r\n",
                    (unsigned)sys_getcore(), (unsigned)msg.value);
    }
}

/* =========================================================================
 * demo_sensor
 *
 * Simulates a temperature sensor that samples every 2 seconds.  The "reading"
 * is a deterministic sawtooth so output is reproducible without real hardware.
 * ========================================================================= */
void demo_sensor(void *arg)
{
    kfree(arg);   /* the argument of "run", unused; NULL is fine */

    uint32_t tick = 0u;

    for (;;) {
        sys_sleep(2000);   /* sample every 2 seconds */

        /* Fake temperature: 20.0 C + (tick % 50) * 0.2 C
         * Expressed as integer tenths of a degree to avoid floating point. */
        uint32_t temp_tenths = 200u + (tick % 50u) * 2u;
        uint32_t integer_part  = temp_tenths / 10u;
        uint32_t decimal_part  = temp_tenths % 10u;

        shell_print("[sensor] temp=%u.%u C\r\n",
                    (unsigned)integer_part, (unsigned)decimal_part);

        tick++;
    }
}

/* =========================================================================
 * Application table
 * ========================================================================= */
const app_entry_t app_table[] = {
    /* Stack sizes come from hwtest/test_30_stacks.py (Pico W + Display
     * Pack, v0.4.6): the deepest use seen plus max(256 B, 25%), rounded up
     * to 256 B.  The peak is in brackets.  Re-run it after changing an app:
     *   python3 hwtest/run.py -k test_30 --slow
     * 0 would mean DEFAULT_STACK_SIZE (2 KB), for an app not measured yet. */
    /* name        entry          prio  stack */
    { "producer",  demo_producer, 4u,   1024u },   /* [584]  */
    { "consumer",  demo_consumer, 4u,   1024u },   /* [576]  */
    { "sensor",    demo_sensor,   5u,   1024u },   /* [568]  */
    { "pi",        pi_estimate,   3u,   1024u },   /* [608]  */
    { "hwtest",    hwtest,        4u,   1792u },   /* [1232], v0.10.0 */
#ifdef PICOOS_WIFI_ENABLE
    { "scantest",  scantest,      4u,   1792u },   /* [1264] */
#endif
};

const int app_table_size = (int)(sizeof(app_table) / sizeof(app_table[0]));
