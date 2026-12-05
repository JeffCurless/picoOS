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

#ifndef KERNEL_TASK_H
#define KERNEL_TASK_H

#include <stdint.h>
#include <stdbool.h>
#include "arch.h"

/* -------------------------------------------------------------------------
 * Compile-time constants
 * ------------------------------------------------------------------------- */

/*
 * Thread and process pool sizes.
 *
 * src/CMakeLists.txt sets MAX_THREADS / MAX_PROCESSES (PICOOS_MAX_THREADS,
 * PICOOS_MAX_PROCESSES) and the kernel heap size (PICOOS_HEAP_KB, see
 * mem.h); the defaults below are for builds that bypass it.
 *
 * The pools themselves are cheap: about 72 B per TCB and 300 B per PCB, in
 * static RAM.  What a live thread really costs is its stack, kmalloc'd from
 * the kernel heap: 32 threads x DEFAULT_STACK_SIZE = 64 KB, so the heap and
 * not MAX_THREADS is the limit for big-stack threads.  Run tools/mem_report.py
 * on a build's .elf.map for the actual SRAM picture.
 *
 * Every pool scan (SysTick sleep wake-up, event posts, task_find_process) is
 * O(MAX_THREADS), and the SysTick one runs every 1 ms with interrupts off,
 * so raise MAX_THREADS far beyond 32 only after replacing those scans.
 */
#ifndef MAX_THREADS
#define MAX_THREADS        32
#endif
#ifndef MAX_PROCESSES
#define MAX_PROCESSES      16
#endif
#define DEFAULT_STACK_SIZE 2048    /* general-purpose threads       */
#define DEEP_STACK_SIZE    3072    /* threads with deep call chains */
#define IDLE_STACK_SIZE     512    /* idle thread                   */
#define MIN_STACK_SIZE      256    /* task_create_thread refuses less.  Being
                                    * switched out takes 64 B of it, and
                                    * 200 B on RP2350 after FPU use */
#define STACK_CANARY       0xDEADBEEFu
#define STACK_FILL         0xA5A5A5A5u  /* painted over a new stack: words
                                         * still holding it were never used */

/* Thread affinity values: which core(s) may run this thread. */
#define THREAD_AFFINITY_ANY  ((int8_t)-1)  /* eligible on either core */
#define THREAD_AFFINITY_C0   ((int8_t) 0)  /* core 0 only             */
#define THREAD_AFFINITY_C1   ((int8_t) 1)  /* core 1 only             */

/* -------------------------------------------------------------------------
 * PID ranges
 *
 * Each way of starting a process draws its PID from its own range, so a PID
 * says how the process was started.  1..9 is the kernel range: PID 1 is the
 * kernel process, PID 2 the shell, 3..9 reserved.  killproc, kill and
 * SYS_KILL refuse the whole kernel range.  The other ranges are handed out
 * by task_alloc_pid().
 * ------------------------------------------------------------------------- */
#define PID_KERNEL          1u     /* kernel process (idle, wifi-poll, ...) */
#define PID_SHELL           2u     /* shell process                         */
#define PID_KERNEL_MIN      1u
#define PID_KERNEL_MAX      9u

/* True for a PID in the kernel range: killproc, kill and SYS_KILL
 * refuse these and their threads. */
#define PID_IS_KERNEL(pid)  ((pid) >= PID_KERNEL_MIN && (pid) <= PID_KERNEL_MAX)

typedef enum {
    PID_RANGE_SPAWN = 0,    /*  10.. 49  SYS_SPAWN                    */
    PID_RANGE_AUTORUN,      /*  50.. 99  config.txt AUTORUN=          */
    PID_RANGE_RUN,          /* 100..199  shell 'run'                  */
    PID_RANGE_BUTTON,       /* 200..299  Display Pack BUTTONx=        */
    PID_RANGE_COUNT
} pid_range_t;

/* -------------------------------------------------------------------------
 * Thread states
 * ------------------------------------------------------------------------- */

typedef enum {
    THREAD_NEW,       /* a free TCB; a thread is READY once others can see it */
    THREAD_READY,
    THREAD_RUNNING,
    THREAD_BLOCKED,
    THREAD_SLEEPING,
    THREAD_ZOMBIE
} thread_state_t;

/* -------------------------------------------------------------------------
 * Thread Control Block (TCB)
 *
 * Field order is fixed so that sched_asm.S can use hard-coded offsets:
 *   offset  0 : tid        (4 bytes)
 *   offset  4 : pid        (4 bytes)
 *   offset  8 : stack_base (4 bytes — pointer)
 *   offset 12 : stack_size (4 bytes)
 *   offset 16 : saved_sp   (4 bytes — pointer)   <-- used by PendSV handler
 *   offset 20 : exc_return (4 bytes)              <-- EXC_RETURN for PendSV
 *
 * exc_return tracks the ARM EXC_RETURN value for this thread.  On Cortex-M33
 * (RP2350) the FPU is present; if a thread uses FP instructions the hardware
 * saves an extended exception frame (26 words, LR=0xFFFFFFED) instead of the
 * basic frame (8 words, LR=0xFFFFFFFD).  Storing the correct EXC_RETURN per
 * thread lets PendSV return with the right value, keeping PSP aligned.  It also
 * tells PendSV whether to save and restore s16-s31.
 * On Cortex-M0+ (RP2040) there is no FPU so exc_return is always 0xFFFFFFFD.
 *
 * Do NOT reorder these first six fields without updating sched_asm.S.
 * ------------------------------------------------------------------------- */

struct spinlock;   /* sync.h; tcb_t only points at one */

typedef struct tcb {
    uint32_t        tid;            /* Unique thread ID; its slot in the pool
                                     * is tid % MAX_THREADS                  */
    uint32_t        pid;            /* PID of the owning process             */
    uint8_t        *stack_base;     /* Lowest byte of the thread's stack     */
    uint32_t        stack_size;     /* Stack size in bytes                   */
    uint32_t       *saved_sp;       /* Saved stack pointer (context switch)  */
    uint32_t        exc_return;     /* EXC_RETURN used by PendSV on restore  */

    uint8_t         priority;       /* Scheduling priority: 0 = highest      */
    int8_t          affinity;       /* 0 = core 0, 1 = core 1, -1 = any     */
    thread_state_t  state;          /* Current lifecycle state               */
    bool            kill_pending;   /* Killed, but not yet safe to free: it
                                     * was running on the other core, or it
                                     * holds a kmutex.  It dies at its next
                                     * switch-out with mutex_depth == 0, or
                                     * at its last kmutex_unlock().          */
    uint16_t        mutex_depth;    /* kmutexes this thread holds now.  A
                                     * kill waits for 0: freeing a holder
                                     * would leave the mutex locked forever
                                     * and the data it guards half-updated.  */
    uint16_t        slice_left;     /* Ticks left of its time slice.  It is
                                     * the thread's own, so a thread that a
                                     * higher one preempts resumes with the
                                     * rest of its turn (sched.c only).      */
    bool            hold_preempt;   /* Set by sched_hold_preempt()           */
    uint64_t        wake_time_us;   /* Absolute wake time (us) when sleeping */
    uint64_t        cpu_time_us;    /* Accumulated CPU time in microseconds  */
    char            name[16];       /* Human-readable name (NUL-terminated)  */
    struct tcb     *next;           /* Ready-queue link (sched.c only)       */
    struct tcb     *wait_next;      /* Waiter-list link (sync.c only).  Kept
                                     * apart from next: a thread is still in
                                     * its ready queue when it joins a waiter
                                     * list, and sharing one link cut the
                                     * ready queue behind it.                */
    struct tcb    **wait_list;      /* Head of the waiter list it is on, and */
    struct spinlock *wait_lock;     /* the lock guarding it; both NULL when
                                     * on none.  Written under that lock
                                     * (sync.c).  A kill uses them to unlink
                                     * a blocked thread and free it at once. */
    uint32_t        wait_mask;      /* What an event-flags waiter waits for: */
    bool            wait_for_all;   /* all of these flags, or any of them    */

#ifdef PICOOS_LOCK_DEBUG
    /* -----------------------------------------------------------------------
     * Deadlock detection — populated by the _dbg lock variants before
     * calling sched_block(), cleared after the thread is unblocked.
     * The SysTick scanner in sched.c checks these fields every 1 ms.
     * ----------------------------------------------------------------------- */
    uint64_t        blk_time_us;      /* absolute time sched_block() was called    */
    const char     *blk_file;         /* source file of the blocking lock call     */
    int             blk_line;         /* source line of the blocking lock call     */
    const char     *blk_what;         /* tag: "mutex"|"semaphore"|"event_flags"|.. */
    int32_t         blk_holder_tid;   /* TID of lock holder recorded at block time */
    const char     *blk_holder_file;  /* file where holder acquired the lock       */
    int             blk_holder_line;  /* line where holder acquired the lock       */
#endif
} tcb_t;

/* -------------------------------------------------------------------------
 * Process Control Block (PCB)
 * ------------------------------------------------------------------------- */

typedef struct pcb {
    uint32_t  pid;                      /* Unique process ID                 */
    uint32_t  parent_pid;               /* Parent process ID (0 = none).
                                         * Not tracked yet: always 0      */
    char      name[16];                 /* Human-readable process name       */

    tcb_t    *threads[MAX_THREADS];     /* Threads owned by this process     */
    uint32_t  thread_count;             /* Number of live threads            */

    /* No open-file table here: the VFS keeps one fd table for the whole
     * system and records each fd's owner as (pid, serial), closing a
     * process's files once it is gone (vfs_reap_orphans).  All processes
     * share the kernel heap, so there is no per-process heap either. */

    int       exit_code;                /* Code of the last thread to exit.
                                         * The PCB goes with the last one,
                                         * so nobody can read the final code */
    bool      alive;                    /* False once the process is killed  */
    uint32_t  serial;                   /* Unique per process ever created
                                         * (never 0).  A PID is reused; a
                                         * serial is not — see
                                         * task_process_serial().            */
} pcb_t;

/* -------------------------------------------------------------------------
 * Per-core "currently running" TCB pointer.
 * current_tcb[0] = Core 0's running thread; current_tcb[1] = Core 1's.
 * Only the scheduler indexes it; everyone else uses CURRENT_TCB.
 * There is exactly one definition (in task.c).
 * ------------------------------------------------------------------------- */

extern tcb_t * volatile current_tcb[2];

/* The calling thread.  Interrupts are off for the read because it takes two
 * steps: a thread moved to the other core after reading the core number would
 * get the thread that now runs on its old core (#42).  The SDK's
 * get_core_num() is also a plain read, which a compiler may reuse; turning
 * interrupts off makes it read again.  The result stays right however often
 * the caller moves, so keep it rather than asking twice. */
static inline tcb_t *task_current(void)
{
    uint32_t save = save_and_disable_interrupts();
    tcb_t   *self = current_tcb[get_core_num()];
    restore_interrupts(save);
    return self;
}
#define CURRENT_TCB  task_current()

/* -------------------------------------------------------------------------
 * Task manager API
 * ------------------------------------------------------------------------- */

/* Empty the thread and process tables.  Called once by main(). */
void     task_init(void);

/*
 * task_create_thread — create a thread and make it ready to run, on either core.
 *
 *   proc        the process it belongs to
 *   name        copied; at most 15 characters are kept
 *   entry, arg  it runs entry(arg) and ends when that returns.  arg is not
 *               copied: it must not point at a local variable of a caller
 *               that may return first.
 *   priority    0 (highest) to 7
 *   stack_size  bytes, from the kernel heap; rounded up to a multiple of 8
 *
 * Returns NULL if stack_size is below MIN_STACK_SIZE, if the heap or the
 * thread table is full, or if proc has been killed.  The thread may run, and
 * even end, before this returns: use the pointer only to test for NULL,
 * unless you know that the thread is still there.
 */
tcb_t   *task_create_thread(pcb_t      *proc,
                             const char *name,
                             void      (*entry)(void *),
                             void       *arg,
                             uint8_t     priority,
                             uint32_t    stack_size);

/*
 * task_create_thread_on — the same, for a thread that may only run on the
 *                         core(s) in affinity (THREAD_AFFINITY_*) from its
 *                         first instruction.
 *
 * Use it instead of setting affinity through the pointer that
 * task_create_thread() returns.  By then the thread may have started on the
 * other core, or have exited and left its TCB to another thread.
 *
 * tid_out, if not NULL, receives the new thread's TID before the thread can
 * run.  Use it instead of reading the TID through the pointer, for the same
 * reason (#56).  It is not written on failure.
 */
tcb_t   *task_create_thread_on(pcb_t      *proc,
                                const char *name,
                                void      (*entry)(void *),
                                void       *arg,
                                uint8_t     priority,
                                uint32_t    stack_size,
                                int8_t      affinity,
                                uint32_t   *tid_out);

/*
 * task_exit — end the calling thread; never returns.  Returning from the
 *             entry function is the same as task_exit(0), and sys_exit(code)
 *             the same as task_exit(code).  The scheduler frees the thread at
 *             its next switch, and the process with its last thread.
 */
void     task_exit(int code) __attribute__((noreturn));

/*
 * task_create_process — create a process, with no threads yet.  Take pid from
 *                       task_alloc_pid().  Returns NULL if pid is 0 or in
 *                       use, or if the process table is full.  The process
 *                       is freed with its last thread.  If its first thread
 *                       cannot be created, free it with task_free_process().
 */
pcb_t   *task_create_process(const char *name, uint32_t pid);

/*
 * task_alloc_pid — pick the next PID in range that no live process uses.
 *                  Continues after the last PID it gave out and wraps at the
 *                  top of the range, so a freed PID is not reused straight
 *                  away.  Returns 0 if every PID in the range is in use.
 */
uint32_t task_alloc_pid(pid_range_t range);

/*
 * task_find_thread / task_find_process — look up a TID or PID.  NULL if there
 * is none.  Nothing keeps the thread or process alive: the slot is reused as
 * soon as it ends.  Always safe for the caller's own; for any other, use the
 * pointer at once or keep the number (and the serial, below) instead.
 */
tcb_t   *task_find_thread(uint32_t tid);
pcb_t   *task_find_process(uint32_t pid);

/*
 * task_process_serial — the serial of the live process with this PID, or 0
 *                       if there is none.  Record (pid, serial) to refer to
 *                       a process later: if the process exits and its PID
 *                       is handed out again, the serial no longer matches.
 *                       The VFS uses this to find files left open by a
 *                       process that is gone.
 */
uint32_t task_process_serial(uint32_t pid);

/*
 * task_free_thread — free t's stack and TCB, and its process if t was the last
 *                    thread in it.  Only for the scheduler and the kill code,
 *                    which know that nothing can use t any more.  To end a
 *                    thread, use task_kill_thread().
 */
void     task_free_thread(tcb_t *t);

/* Free a process that never got a thread.  NULL is ignored. */
void     task_free_process(pcb_t *p);

/*
 * task_thread_state — the state of thread tid, if TCB slot t still holds it.
 *                     Returns false if that thread is gone, even if the slot
 *                     is already used by another one.  sched_kill() uses it;
 *                     it takes task_lock, so sched_lock may be held.
 */
bool     task_thread_state(const tcb_t *t, uint32_t tid, thread_state_t *state);

/*
 * task_kill_thread — kill the thread with this TID.  Returns false if there
 *                    is none.  It takes a TID and not a pointer because a
 *                    TCB is reused as soon as its thread is gone: a pointer
 *                    could come to mean another thread (#27).
 *                    When it is freed depends on where it is (see
 *                    sched_kill()):
 *                      READY / SLEEPING           freed now
 *                      BLOCKED                    freed now, off its waiter list
 *                      running on the other core  freed when it switches out
 *                      the caller itself          freed at the next yield;
 *                                                 the caller must yield
 *                    A thread that holds a kmutex lives until it releases
 *                    its last one.  Its memory from kmalloc() is not freed.
 *                    Afterwards call vfs_reap_orphans() to close the files
 *                    of a process that ended with it.
 */
bool     task_kill_thread(uint32_t tid);

/*
 * task_kill_process — kill every thread of the process with this PID and
 *                     mark it not alive.  Returns false if there is none.
 *                     The PCB is freed with its last thread.  If the calling
 *                     thread belongs to it (self-kill), it must yield
 *                     afterwards.
 */
bool     task_kill_process(uint32_t pid);

/*
 * task_stack_used — high-water mark of t's stack in bytes: the deepest the
 *                   stack has ever grown.  Every word of a new stack is
 *                   painted with STACK_FILL; this scans up from the canary
 *                   for the first word that no longer holds it.  O(stack size).
 */
uint32_t task_stack_used(const tcb_t *t);

/*
 * Stack peaks of threads that have exited
 *
 * task_stack_used() needs the thread to still exist, and a short-lived
 * thread (a pi worker, an app that finishes in milliseconds) is gone
 * before anyone can run `threads`.  So task_free_thread() measures the
 * stack once more as it frees a thread and keeps the deepest value seen
 * per thread name.  The shell `stacks` command shows these, merged with
 * the live threads; the hardware test hwtest/test_30_stacks.py uses it to
 * size app_table[] stacks.
 *
 * STACK_STATS_MAX names are kept; further names are counted in
 * `dropped` and not recorded.
 */
#define STACK_STATS_MAX  24

typedef struct {
    char     name[16];   /* thread name (NUL-terminated)              */
    uint32_t peak;       /* deepest stack use seen, bytes             */
    uint32_t size;       /* stack size of the thread that hit `peak`  */
    uint32_t exits;      /* threads of this name freed since reset    */
} stack_stat_t;

/* Copy up to max entries into out; returns how many.  *dropped (if not
 * NULL) receives the number of names that did not fit. */
int      task_stack_stats(stack_stat_t *out, int max, uint32_t *dropped);
/* Forget all recorded peaks (shell: stacks reset). */
void     task_stack_stats_reset(void);

/* Iterate over every TCB/PCB slot (used by shell 'ps'/'threads').  Returns
 * NULL if slot idx is empty or idx is out of range, so go on to MAX_THREADS
 * or MAX_PROCESSES.  As with task_find_*(), it may end while you look.    */
tcb_t   *task_get_thread_slot(int idx);
pcb_t   *task_get_process_slot(int idx);

/* Returns a pointer to the kernel process (PID 1), or NULL if not yet
 * created.  Used by kernel modules that need to spawn threads in the
 * kernel process (e.g. wifi-poll, future background services).           */
pcb_t   *task_get_kernel_proc(void);

#endif /* KERNEL_TASK_H */
