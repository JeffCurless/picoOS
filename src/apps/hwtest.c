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
 * hwtest.c — device side of the hardware test suite (hwtest/ on the host)
 *
 * The host drives picoOS through the USB shell, one command at a time.  A
 * round trip costs milliseconds, so anything that must happen inside a
 * narrower window than that cannot be timed from the host.  This app is
 * where such sequences live.  It has two kinds of mode:
 *
 *   self-checking   run the whole sequence on the device and print
 *                   "[hwtest] <mode>: RESULT: PASS|FAIL".  The host only
 *                   starts it and reads the verdict.
 *   holder          set up a state and hold it for a long, fixed time (or
 *                   forever), printing what the host needs (PID, TID).  The
 *                   host then acts on it at its own pace: the window is
 *                   seconds wide, so host timing does not matter.
 *
 *   run hwtest                 list the modes
 *   run hwtest kill-mutex      self-checking: a kill waits for kmutex_unlock (#26)
 *   run hwtest kill-file       self-checking: a killed process's files are closed (#26)
 *   run hwtest fs-longname     self-checking: an over-long file name is refused (#7)
 *   run hwtest fs-fds          self-checking: readers during a write, deleted-file fds (#31, #8)
 *   run hwtest kill-blocked    self-checking: a killed waiter is freed at once (#5)
 *   run hwtest kill-reuse      self-checking: a kill never hits another thread (#27)
 *   run hwtest kill-new        self-checking: a kill of a thread being created (#55)
 *   run hwtest exit            self-checking: both exits, and a new thread's TID (#30, #56)
 *   run hwtest gpio            self-checking: what /dev/gpio allows and refuses (#16, #32)
 *   run hwtest api             self-checking: every syscall, the device ioctls,
 *                              dev_register() and kmalloc, each with what it must accept and refuse
 *   run hwtest wake            self-checking: a woken thread preempts lower ones at once (#41)
 *   run hwtest current         self-checking: CURRENT_TCB while changing core (#42)
 *   run hwtest flash-wake      self-checking: core 1 runs again before a woken thread (#43)
 *   run hwtest locks           self-checking: spinlocks without limit, event-flag waiters (#13)
 *   run hwtest fpu             self-checking: FPU registers survive context switches (#57)
 *   run hwtest fault0, fault1  host-checked: the message after a CPU fault; halts the system (#58)
 *   run hwtest overflow        host-checked: the same for a stack overflow (#22)
 *   run hwtest deadlock        host-checked: the PICOOS_LOCK_DEBUG report; halts
 *                              the system (PICOOS_LOCK_DEBUG builds only)
 *   run hwtest print           host-checked: three threads print at once (#44)
 *   run hwtest holdmutex       holder: lock a mutex for HOLD_MS, then unlock
 *   run hwtest holdfile        holder: keep hwt_hold.txt open for writing, forever
 *   run hwtest leakfile        holder: write hwt_leak.txt and exit without closing
 */

#include "hwtest.h"
#include "../kernel/sync.h"
#include "../kernel/syscall.h"
#include "../kernel/task.h"
#include "../kernel/mem.h"
#include "../kernel/dev.h"    /* DEV_TIMER, IOCTL_TIMER_GET_US */
#include "../kernel/vfs.h"
#include "../kernel/fs.h"
#include "../shell/shell.h"
#ifdef PICOOS_WIFI_ENABLE
#include "../kernel/wifi.h"
#endif
#ifdef PICOOS_BT_ENABLE
#include "../kernel/bluetooth.h"
#endif

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define HOLD_MS  3000u   /* holdmutex: wide enough for a host to kill it */

/* -------------------------------------------------------------------------
 * Check helpers — every self-checking mode reports through these
 * ------------------------------------------------------------------------- */
static const char *s_mode;
static int         s_fails;

static void check(bool ok, const char *what)
{
    shell_print("[hwtest]   %s  %s\r\n", ok ? "ok  " : "FAIL", what);
    if (!ok) {
        s_fails++;
    }
}

static void result(void)
{
    shell_print("[hwtest] %s: RESULT: %s\r\n", s_mode, s_fails == 0 ? "PASS" : "FAIL");
}

/* Wait up to ms for *flag, polling every 10 ms. */
static bool wait_flag(volatile bool *flag, uint32_t ms)
{
    for (uint32_t t = 0u; t < ms && !*flag; t += 10u) {
        sys_sleep(10);
    }
    return *flag;
}

static bool thread_gone(uint32_t tid)
{
    return task_find_thread(tid) == NULL;
}

/* Start a thread of this process, pinned to a core or not. */
static bool wk_start(const char *name, void (*fn)(void *), int arg,
                     uint8_t prio, int8_t affinity)
{
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());
    tcb_t *t = task_create_thread_on(proc, name, fn, (void *)(intptr_t)arg, prio, 1024u,
                                     affinity, NULL);
    check(t != NULL, name);
    return t != NULL;
}

/* =========================================================================
 * kill-mutex — a thread killed while it holds a kmutex keeps running until
 * its last kmutex_unlock(), dies there, and leaves the mutex free.
 * ========================================================================= */
static kmutex_t       km_mutex;
static volatile bool  km_locked;
static volatile bool  km_after_unlock;   /* must never be set once killed */
static volatile bool  km_free_running;

static void km_holder(void *arg)
{
    (void)arg;
    kmutex_lock(&km_mutex);
    km_locked = true;
    sys_sleep(500);                  /* killed during this sleep */
    kmutex_unlock(&km_mutex);        /* ...and dies in here */
    km_after_unlock = true;
}

static void km_free_thread(void *arg)
{
    (void)arg;
    km_free_running = true;
    for (;;) {
        sys_sleep(100);
    }
}

static void mode_kill_mutex(void)
{
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());

    /* Control: a thread holding nothing is freed at once. */
    km_free_running = false;
    tcb_t *f = task_create_thread(proc, "hwt-free", km_free_thread, NULL, 4u,
                                  DEFAULT_STACK_SIZE);
    check(f != NULL, "create control thread");
    if (f != NULL) {
        uint32_t ftid = f->tid;
        wait_flag(&km_free_running, 1000u);
        syscall_dispatch(SYS_KILL, ftid, 0, 0, 0);
        check(thread_gone(ftid), "thread holding no mutex is freed at once");
    }

    /* The case under test. */
    kmutex_init(&km_mutex);
    km_locked       = false;
    km_after_unlock = false;
    tcb_t *h = task_create_thread(proc, "hwt-holder", km_holder, NULL, 4u,
                                  DEFAULT_STACK_SIZE);
    check(h != NULL, "create holder thread");
    if (h == NULL) {
        return;
    }
    uint32_t tid = h->tid;
    check(wait_flag(&km_locked, 1000u), "holder took the mutex");

    syscall_dispatch(SYS_KILL, tid, 0, 0, 0);
    tcb_t *t = task_find_thread(tid);
    check(t != NULL, "holder still exists right after the kill");
    check(t != NULL && t->kill_pending, "holder is marked kill_pending");
    check(t != NULL && t->mutex_depth == 1u, "holder's mutex_depth is 1");

    /* It sleeps 500 ms, then unlocks and should die in kmutex_unlock(). */
    bool gone = false;
    for (int i = 0; i < 150 && !gone; i++) {
        sys_sleep(10);
        gone = thread_gone(tid);
    }
    check(gone, "holder is gone after it unlocked");
    check(!km_after_unlock, "holder did not run past kmutex_unlock()");
    check(km_mutex.owner_tid == -1, "mutex is free");

    kmutex_lock(&km_mutex);          /* would hang if it had leaked */
    check(km_mutex.owner_tid == sys_gettid(), "mutex can be locked again");
    kmutex_unlock(&km_mutex);
}

/* =========================================================================
 * kill-file — a process killed with a file open for writing has that file
 * closed for it: the data is committed and the write buffer is free.
 * ========================================================================= */
#define KF_NAME  "hwt_kill.txt"
#define KF_DATA  "written-before-kill\n"

static volatile bool     kf_ready;
static volatile uint32_t kf_tid;

static void kf_writer(void *arg)
{
    (void)arg;
    kf_tid = (uint32_t)sys_gettid();
    int fd = vfs_open(KF_NAME, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    if (fd >= 0) {
        vfs_write(fd, (const uint8_t *)KF_DATA, (uint32_t)strlen(KF_DATA));
        kf_ready = true;
    }
    for (;;) {
        sys_sleep(1000);   /* never closes fd */
    }
}

static void mode_kill_file(void)
{
    kf_ready = false;
    kf_tid   = 0u;
    int pid = (int)syscall_dispatch(SYS_SPAWN, (uint32_t)(uintptr_t)"hwt-writer",
                                    (uint32_t)(uintptr_t)kf_writer, 0u, 0u);
    check(pid > 0, "spawn writer process");
    if (pid <= 0) {
        return;
    }
    check(wait_flag(&kf_ready, 2000u), "writer opened and wrote " KF_NAME);
    if (!kf_ready) {
        return;
    }

    int busy = vfs_open(KF_NAME, VFS_O_WRONLY);
    check(busy < 0, "a second writer is refused while the writer lives");
    if (busy >= 0) {
        vfs_close(busy);
    }

    syscall_dispatch(SYS_KILL, kf_tid, 0, 0, 0);   /* reaps its files too */
    check(task_find_process((uint32_t)pid) == NULL, "writer process is gone");

    char buf[64];
    int  n  = -1;
    int  fd = vfs_open(KF_NAME, VFS_O_RDONLY);
    if (fd >= 0) {
        n = vfs_read(fd, (uint8_t *)buf, sizeof(buf) - 1u);
        vfs_close(fd);
    }
    check(n == (int)strlen(KF_DATA) && memcmp(buf, KF_DATA, (size_t)n) == 0,
          "the killed writer's data was committed");

    fd = vfs_open(KF_NAME, VFS_O_WRONLY | VFS_O_TRUNC);
    check(fd >= 0, "the write buffer is free again");
    if (fd >= 0) {
        vfs_write(fd, (const uint8_t *)"ok\n", 3u);
        check(vfs_close(fd) == 0, "a new write commits");
    }
}

/* -------------------------------------------------------------------------
 * fs-longname (#7) — straight through the VFS, past the shell's own length
 * check.  A name of FS_NAME_MAX characters used to be stored cut to 15, so
 * every create made another entry under the short name.
 * ------------------------------------------------------------------------- */
#define LONG_NAME   "hwt_longname_16c"   /* FS_NAME_MAX (16) chars */
#define SHORT_NAME  "hwt_longname_16"    /* its first 15 */

_Static_assert(sizeof(LONG_NAME) - 1u == FS_NAME_MAX, "LONG_NAME must be FS_NAME_MAX chars");

static void mode_fs_longname(void)
{
    fs_delete(SHORT_NAME);   /* leftovers from an older build */

    for (int i = 0; i < 2; i++) {
        int fd = vfs_open(LONG_NAME, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
        check(fd < 0, "create with a 16-char name is refused");
        if (fd >= 0) { vfs_close(fd); }
    }
    int fd = vfs_open(SHORT_NAME, VFS_O_RDONLY);
    check(fd < 0, "no entry was made under the 15-char prefix");
    if (fd >= 0) { vfs_close(fd); }

    fd = vfs_open(SHORT_NAME, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    check(fd >= 0, "the 15-char prefix is a valid name");
    if (fd >= 0) { vfs_close(fd); }
    fd = vfs_open(LONG_NAME, VFS_O_RDONLY);
    check(fd < 0, "the 16-char name does not open the 15-char file");
    if (fd >= 0) { vfs_close(fd); }

    check(fs_delete(LONG_NAME) == -1, "delete with the 16-char name finds nothing");
    check(fs_delete(SHORT_NAME) == 0, "the 15-char file deletes");
}

/* -------------------------------------------------------------------------
 * fs-fds (#31, #8) — what other descriptors see.
 *   #31  While a write is pending, another fd reads the committed file: it
 *        used to get the writer's new size, and 0xFF from flash past the
 *        old end.
 *   #8   An fd left open on a deleted file used to point at a freed fs
 *        slot; the next file opened got that slot, and the old fd read it.
 * ------------------------------------------------------------------------- */
#define FDS_A  "hwt_fds_a.txt"
#define FDS_B  "hwt_fds_b.txt"

static void mode_fs_fds(void)
{
    uint8_t buf[32];
    fs_delete(FDS_A);
    fs_delete(FDS_B);

    int w = vfs_open(FDS_A, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    check(w >= 0 && vfs_write(w, (const uint8_t *)"old", 3u) == 3, "write 3 bytes");
    check(vfs_close(w) == 0, "commit them");

    /* #31 */
    w = vfs_open(FDS_A, VFS_O_WRONLY | VFS_O_APPEND);
    check(w >= 0 && vfs_write(w, (const uint8_t *)"-and-more", 9u) == 9, "pending append of 9");
    int r = vfs_open(FDS_A, VFS_O_RDONLY);
    memset(buf, 0, sizeof(buf));
    int n = vfs_read(r, buf, sizeof(buf));
    check(n == 3 && memcmp(buf, "old", 3) == 0, "another fd reads the committed 3 bytes");
    vfs_close(r);
    check(vfs_close(w) == 0, "commit the append");
    r = vfs_open(FDS_A, VFS_O_RDONLY);
    memset(buf, 0, sizeof(buf));
    n = vfs_read(r, buf, sizeof(buf));
    check(n == 12 && memcmp(buf, "old-and-more", 12) == 0, "then all 12 bytes");

    /* #8: r stays open across the delete */
    check(fs_delete(FDS_A) == 0, "delete the file while an fd is open on it");
    int b = vfs_open(FDS_B, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    check(b >= 0 && vfs_write(b, (const uint8_t *)"bbbb", 4u) == 4, "write another file");
    check(vfs_close(b) == 0, "commit it");
    b = vfs_open(FDS_B, VFS_O_RDONLY);
    check(vfs_read(r, buf, sizeof(buf)) == -1, "the old fd fails instead of reading the new file");
    memset(buf, 0, sizeof(buf));
    check(vfs_read(b, buf, sizeof(buf)) == 4 && memcmp(buf, "bbbb", 4) == 0,
          "the new file reads back intact");
    check(vfs_close(r) == 0, "the stale fd closes");
    vfs_close(b);
    check(fs_delete(FDS_B) == 0, "clean up");
}

/* -------------------------------------------------------------------------
 * kill-blocked (#5) — a thread killed while it waits on a primitive that
 * is never signalled must be freed at once.  It used to stay on the
 * waiter list as a ZOMBIE until the next wake-up: with none coming, its
 * TCB and stack leaked, and enough such kills used up the thread pool.
 * ------------------------------------------------------------------------- */
enum { KB_SEM, KB_EVENT, KB_MQ_RECV, KB_MQ_SEND, KB_MUTEX, KB_KINDS };

static const char *const kb_names[KB_KINDS] = {
    "semaphore", "event flags", "mqueue recv", "mqueue send", "mutex",
};

static ksemaphore_t   kb_sem;
static event_flags_t  kb_ev;
static mqueue_t       kb_mq;
static kmutex_t       kb_mutex;
static volatile bool  kb_started;
static volatile bool  kb_returned;   /* must never be set: killed while waiting */

static void kb_waiter(void *arg)
{
    uint32_t msg = 0u;
    kb_started = true;
    switch ((int)(intptr_t)arg) {
    case KB_SEM:     ksemaphore_wait(&kb_sem);                 break;
    case KB_EVENT:   (void)event_flags_wait(&kb_ev, 0x1u, false); break;
    case KB_MQ_RECV: mqueue_recv(&kb_mq, &msg);                break;
    case KB_MQ_SEND: mqueue_send(&kb_mq, &msg);                break;
    case KB_MUTEX:   kmutex_lock(&kb_mutex); kmutex_unlock(&kb_mutex); break;
    default:                                                   break;
    }
    kb_returned = true;
}

/* Start a waiter of this kind, wait until it is BLOCKED, kill it, and
 * check it is gone at once with its list empty and its stack returned. */
static bool kb_one(pcb_t *proc, int kind, bool report)
{
    uint32_t used_before, free_b, largest;
    kmem_stats(&used_before, &free_b, &largest);

    kb_started  = false;
    kb_returned = false;
    tcb_t *t = task_create_thread(proc, "hwt-waiter", kb_waiter, (void *)(intptr_t)kind,
                                  4u, 1024u);
    if (t == NULL) {
        check(false, "create a waiter thread (pool or heap exhausted?)");
        return false;
    }
    uint32_t tid = t->tid;

    bool blocked = false;
    for (int i = 0; i < 100 && !blocked; i++) {
        sys_sleep(10);
        tcb_t *w = task_find_thread(tid);
        blocked = kb_started && w != NULL && w->state == THREAD_BLOCKED;
    }

    syscall_dispatch(SYS_KILL, tid, 0, 0, 0);

    uint32_t used_after;
    kmem_stats(&used_after, &free_b, &largest);
    tcb_t *const *list = (kind == KB_SEM)     ? &kb_sem.waiters
                       : (kind == KB_EVENT)   ? &kb_ev.waiters
                       : (kind == KB_MQ_RECV) ? &kb_mq.recv_waiters
                       : (kind == KB_MQ_SEND) ? &kb_mq.send_waiters
                       :                        &kb_mutex.waiters;
    bool ok = blocked && thread_gone(tid) && *list == NULL &&
              used_after == used_before && !kb_returned;
    if (report || !ok) {
        shell_print("[hwtest]   %s waiter: blocked %d, gone %d, list empty %d, heap %+d B\r\n",
                    kb_names[kind], (int)blocked, (int)thread_gone(tid),
                    (int)(*list == NULL), (int)(used_after - used_before));
        check(blocked, "waiter is BLOCKED before the kill");
        check(thread_gone(tid), "killed waiter is freed at once");
        check(*list == NULL, "and unlinked from the waiter list");
        check(used_after == used_before, "and its stack is back on the heap");
    }
    return ok;
}

static void mode_kill_blocked(void)
{
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());

    ksemaphore_init(&kb_sem, 0);
    event_flags_init(&kb_ev);
    kmutex_init(&kb_mutex);

    for (int kind = 0; kind < KB_KINDS; kind++) {
        mqueue_init(&kb_mq, sizeof(uint32_t));
        if (kind == KB_MQ_SEND) {
            uint32_t m = 0u;
            for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
                mqueue_send(&kb_mq, &m);   /* fill it, so the sender blocks */
            }
        }
        if (kind == KB_MUTEX) {
            kmutex_lock(&kb_mutex);        /* held by us: the waiter blocks */
        }
        kb_one(proc, kind, true);
        if (kind == KB_MUTEX) {
            kmutex_unlock(&kb_mutex);
        }
    }

    /* More kills than there are TCBs: with a leak the pool runs out. */
    int rounds = MAX_THREADS + 8, passed = 0;
    for (int i = 0; i < rounds; i++) {
        if (!kb_one(proc, KB_SEM, false)) {
            break;
        }
        passed++;
    }
    shell_print("[hwtest]   %d of %d kill rounds clean\r\n", passed, rounds);
    check(passed == rounds, "more kills than MAX_THREADS leak nothing");

    check(!kb_returned, "no killed waiter ever returned from its wait");
}

/* =========================================================================
 * kill-reuse (#27) — threads exit while their process is being killed, and
 * their TCBs go at once to new threads of another process.  The kill must not
 * touch those.  In each round a killer on core 0 makes a process of KR_VICTIMS
 * threads that wait on core 1, lets them exit, and kills the process while
 * they do.  Makers on core 1 keep creating bystanders meanwhile, in this
 * process, KR_BATCH at a time so that freed TCBs are taken quickly.  A thread
 * that wakes at every tick often stops the killer halfway through the kill.
 * Every bystander must live to count itself.
 *
 * Slots are given out in turn, so a freed one is normally reused much later.
 * Sleeping threads fill the table first, until KR_FREE slots are left: just
 * enough for the victims and the bystanders.  With one more, a kill that goes
 * wrong hits almost nobody.
 *
 * All this keeps both cores busy at priority 1, so mode_kill_reuse() does not
 * run until the killer ends it, or KR_LIMIT_US passes.
 * ========================================================================= */
#define KR_ROUNDS   1000u
#define KR_VICTIMS  6u
#define KR_MAKERS   3u
#define KR_BATCH    3u
#define KR_FREE     (KR_VICTIMS + KR_MAKERS * KR_BATCH)
#define KR_STOP_US  400u
#define KR_LIMIT_US 30000000u

static volatile bool      kr_quit, kr_start, kr_go, kr_killer_done;
static volatile uint32_t  kr_made[KR_MAKERS], kr_lived;
static volatile uint32_t  kr_rounds, kr_killed;

static void kr_spin(uint32_t us)
{
    uint32_t t0 = time_us_32();
    while (time_us_32() - t0 < us) { }
}

static void kr_bystander(void *arg)
{
    (void)arg;
    kr_spin(20u);
    /* Not a kmutex: holding one would put off a kill. */
    spin_lock_t *lock = spin_lock_instance(PICO_SPINLOCK_ID_STRIPED_FIRST);
    uint32_t     irq  = spin_lock_blocking(lock);
    kr_lived++;
    spin_unlock(lock, irq);
}

static void kr_maker(void *arg)
{
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());
    while (!kr_start) {
        sys_sleep(1);
    }
    uint32_t t0 = time_us_32();
    while (!kr_quit && time_us_32() - t0 < KR_LIMIT_US) {
        for (uint32_t n = 0u; n < KR_BATCH; n++) {
            tcb_t *t = task_create_thread(proc, "hwt-by", kr_bystander, NULL, 1u, 512u);
            if (t != NULL) { kr_made[(intptr_t)arg]++; }
        }
        sys_yield();
    }
}

static void kr_stopper(void *arg)
{
    (void)arg;
    while (!kr_quit) {
        sys_sleep(1);
        kr_spin(KR_STOP_US);
    }
}

static void kr_filler(void *arg)
{
    (void)arg;
    while (!kr_quit) {
        sys_sleep(20);
    }
}

static void kr_victim(void *arg)
{
    (void)arg;
    while (!kr_go) {
        sys_yield();
    }
}

static void kr_killer(void *arg)
{
    (void)arg;
    kr_start = true;
    for (uint32_t i = 0u; i < KR_ROUNDS; i++) {
        kr_go = false;
        uint32_t pid  = task_alloc_pid(PID_RANGE_SPAWN);
        pcb_t   *proc = task_create_process("hwt-victims", pid);
        uint32_t made = 0u;
        for (uint32_t n = 0u; proc != NULL && n < KR_VICTIMS; n++) {
            if (task_create_thread_on(proc, "hwt-victim", kr_victim, NULL, 1u, 512u,
                                      THREAD_AFFINITY_C1, NULL) != NULL) {
                made++;
            }
        }
        if (made == KR_VICTIMS) { kr_rounds++; }
        sys_sleep(1);
        kr_spin(i % 700u);          /* so that some kills run into the next tick */
        kr_go = true;
        if (made == 0u) {
            if (proc != NULL) { task_free_process(proc); }
        } else if (task_kill_process(pid)) {
            kr_killed++;
        }
        sys_sleep(1);
    }
    kr_quit = kr_killer_done = true;
}

static void mode_kill_reuse(void)
{
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());

    /* The kernel call on its own: a TID that its TCB no longer has. */
    km_free_running = false;
    tcb_t *t = task_create_thread(proc, "hwt-free", km_free_thread, NULL, 4u, 1024u);
    check(t != NULL && wait_flag(&km_free_running, 1000u), "create a thread");
    if (t != NULL) {
        uint32_t tid = t->tid;
        check(sync_kill(t, tid + 1000u) == KILL_GONE, "a kill with a stale TID finds it gone");
        check(!thread_gone(tid), "and leaves the thread that has the TCB alone");
        check(task_kill_thread(tid) && thread_gone(tid), "its own TID kills it");
        check(!task_kill_thread(tid), "killing it again reports that it is gone");
    }

    kr_quit  = kr_start = kr_killer_done = false;
    kr_lived = kr_rounds = kr_killed = 0u;
    for (uint32_t i = 0u; i < KR_MAKERS; i++) {
        kr_made[i] = 0u;
        wk_start("hwt-maker", kr_maker, (int)i, 1u, THREAD_AFFINITY_C1);
    }
    wk_start("hwt-stopper", kr_stopper, 0, 0u, THREAD_AFFINITY_C0);

    uint32_t free_slots = 0u;
    for (int i = 0; i < MAX_THREADS; i++) {
        if (task_get_thread_slot(i) == NULL) { free_slots++; }
    }
    bool filled = true;
    for (; free_slots > KR_FREE + 1u; free_slots--) {     /* 1 for the killer */
        filled = task_create_thread(proc, "hwt-fill", kr_filler, NULL, 5u, 512u) != NULL && filled;
    }
    check(filled, "the thread table is nearly full");

    wk_start("hwt-killer", kr_killer, 0, 1u, THREAD_AFFINITY_C0);
    bool done = wait_flag(&kr_killer_done, 60000u);
    kr_quit = true;
    sys_sleep(200);
    uint32_t made = 0u;
    for (uint32_t i = 0u; i < KR_MAKERS; i++) { made += kr_made[i]; }
    shell_print("[hwtest]   %u full rounds, %u killed in time; %u of %u bystanders lived\r\n",
                (unsigned)kr_rounds, (unsigned)kr_killed, (unsigned)kr_lived, (unsigned)made);
    check(done && kr_rounds > KR_ROUNDS / 2u && kr_killed > KR_ROUNDS / 2u,
          "most processes were killed while their threads ran");
    check(made > KR_ROUNDS && kr_lived == made, "no bystander was killed");
}

/* =========================================================================
 * kill-new (#55) — a thread is killed at the moment it can first be found.
 * A maker on core 1 creates threads; the killer, on core 0, knows the next TID
 * and keeps trying to kill it.  A thread that wakes at every tick on core 1
 * stops the maker anywhere it can be stopped.  The new threads may only run on core 0, below
 * the killer, so none of them can ever start.  Then threads are created for
 * one core or the other, and each must start there.
 * ========================================================================= */
#define KN_ROUNDS   10000u
#define KN_WAIT_US  20000u
#define KN_PINNED   200u

static volatile uint32_t  kn_asked, kn_made, kn_failed, kn_killed, kn_ran;
static volatile uint32_t  kn_wrong_core, kn_started;
static volatile bool      kn_quit, kn_done;

static void kn_never(void *arg)
{
    (void)arg;
    kn_ran++;
}

static void kn_maker(void *arg)
{
    (void)arg;
    pcb_t *proc = task_find_process((uint32_t)sys_getpid());
    while (!kn_quit) {
        if (kn_made == kn_asked) {
            continue;
        }
        /* The thread may be gone before this returns: do not use the pointer. */
        if (task_create_thread_on(proc, "hwt-new", kn_never, NULL, 6u, 512u,
                                  THREAD_AFFINITY_C0, NULL) == NULL) {
            kn_failed++;
        }
        kn_made++;
    }
}

/* The TID the next thread will get: like the kernel, skip those whose slot a
 * longer-lived thread holds.  Call it while nobody creates or ends a thread. */
static uint32_t kn_next_tid(uint32_t tid)
{
    do {
        tid++;
    } while (task_get_thread_slot((int)(tid % MAX_THREADS)) != NULL);
    return tid;
}

static void kn_killer(void *arg)
{
    (void)arg;
    uint32_t tid = (uint32_t)sys_gettid();        /* we are the newest thread */
    for (uint32_t i = 0u; i < KN_ROUNDS && kn_failed == 0u; i++) {
        uint32_t t0 = time_us_32();
        bool     killed = false;
        tid      = kn_next_tid(tid);
        kn_asked = i + 1u;
        while (!killed && time_us_32() - t0 < KN_WAIT_US) {
            killed = task_kill_thread(tid);
        }
        if (killed) { kn_killed++; }
        while (kn_made != kn_asked && time_us_32() - t0 < 2u * KN_WAIT_US) { }
        if (kn_made != kn_asked || !killed) {
            break;
        }
    }
    kn_quit = kn_done = true;
}

static void kn_pinned(void *arg)
{
    spin_lock_t *lock = spin_lock_instance(PICO_SPINLOCK_ID_STRIPED_FIRST);
    uint32_t     irq  = spin_lock_blocking(lock);
    if ((int)get_core_num() != (int)(intptr_t)arg) { kn_wrong_core++; }
    kn_started++;
    spin_unlock(lock, irq);
}

static void mode_kill_new(void)
{
    uint32_t used_before, used_after, free_b, largest;
    sys_sleep(50);
    kmem_stats(&used_before, &free_b, &largest);

    kn_asked = kn_made = kn_failed = kn_killed = kn_ran = 0u;
    kn_wrong_core = kn_started = 0u;
    kn_quit = kn_done = kr_quit = false;
    wk_start("hwt-stopper", kr_stopper, 0, 0u, THREAD_AFFINITY_C1);
    wk_start("hwt-maker", kn_maker, 0, 1u, THREAD_AFFINITY_C1);
    wk_start("hwt-killer", kn_killer, 0, 1u, THREAD_AFFINITY_C0);
    bool done = wait_flag(&kn_done, 60000u);
    kn_quit = kr_quit = true;
    sys_sleep(100);
    kmem_stats(&used_after, &free_b, &largest);
    shell_print("[hwtest]   %u of %u new threads killed, %u ran, heap %+d B\r\n",
                (unsigned)kn_killed, KN_ROUNDS, (unsigned)kn_ran,
                (int)(used_after - used_before));
    check(done && kn_killed == KN_ROUNDS, "every thread was killed as it was created");
    check(kn_ran == 0u, "none of them ever ran");
    check(used_after == used_before, "and all their memory is back on the heap");

    pcb_t   *proc = task_find_process((uint32_t)sys_getpid());
    uint32_t made = 0u;
    for (uint32_t i = 0u; i < KN_PINNED; i++) {
        int8_t core = (i & 1u) ? THREAD_AFFINITY_C1 : THREAD_AFFINITY_C0;
        if (task_create_thread_on(proc, "hwt-pinned", kn_pinned, (void *)(intptr_t)core,
                                  1u, 512u, core, NULL) != NULL) {
            made++;
        }
        if ((i & 7u) == 7u) { sys_sleep(2); }
    }
    sys_sleep(50);
    check(made == KN_PINNED && kn_started == made, "threads made for one core all ran");
    check(kn_wrong_core == 0u, "and started on that core");
}

/* =========================================================================
 * exit (#30, #56) — SYS_THREAD_CREATE must return the TID of the thread it
 * made, even if that thread has ended by then.  A maker on core 0 makes
 * threads that note their own TID and end, every other one with sys_exit().
 * A thread that wakes at every tick on core 0 stops the maker anywhere it can
 * be stopped, long enough for the new thread to run on core 1, where only a
 * thread that keeps yielding is in its way.  Neither way to end may leave
 * anything behind.
 * ========================================================================= */
#define EX_ROUNDS   10000u
#define EX_WAIT_US  100000u

static volatile uint32_t  ex_tid;                /* noted by the new thread */
static volatile uint32_t  ex_made, ex_wrong, ex_silent, ex_after;
static volatile bool      ex_done;

static void ex_short(void *arg)
{
    ex_tid = (uint32_t)sys_gettid();
    if (arg != NULL) {
        sys_exit(1);
        ex_after++;
    }
}

static void ex_yielder(void *arg)
{
    (void)arg;
    while (!kr_quit) {
        sys_yield();
    }
}

static void ex_maker(void *arg)
{
    (void)arg;
    uint32_t pid = (uint32_t)sys_getpid();
    for (uint32_t i = 0u; i < EX_ROUNDS; i++) {
        ex_tid = 0u;
        int32_t  tid = syscall_dispatch(SYS_THREAD_CREATE, pid, (uint32_t)(uintptr_t)ex_short,
                                        i & 1u, 0u);
        uint32_t t0  = time_us_32();
        if (tid == -1) {                         /* core 1 is still freeing some */
            sys_sleep(1);
            continue;
        }
        ex_made++;
        while (ex_tid == 0u && time_us_32() - t0 < EX_WAIT_US) { }
        if (ex_tid == 0u) {
            ex_silent++;
        } else if (ex_tid != (uint32_t)tid) {
            ex_wrong++;
        }
    }
    kr_quit = ex_done = true;
}

static void mode_exit(void)
{
    uint32_t used_before, used_after, free_b, largest;
    sys_sleep(50);
    kmem_stats(&used_before, &free_b, &largest);

    ex_made = ex_wrong = ex_silent = ex_after = 0u;
    ex_done = kr_quit = false;
    wk_start("hwt-stopper", kr_stopper, 0, 0u, THREAD_AFFINITY_C0);
    wk_start("hwt-yield", ex_yielder, 0, 4u, THREAD_AFFINITY_C1);
    wk_start("hwt-maker", ex_maker, 0, 1u, THREAD_AFFINITY_C0);
    bool done = wait_flag(&ex_done, 60000u);
    kr_quit = true;
    sys_sleep(100);
    kmem_stats(&used_after, &free_b, &largest);

    pcb_t   *proc = task_find_process((uint32_t)sys_getpid());
    uint32_t left = proc->thread_count;
    shell_print("[hwtest]   %u threads made, %u wrong TIDs, %u threads left, heap %+d B\r\n",
                (unsigned)ex_made, (unsigned)ex_wrong, (unsigned)left,
                (int)(used_after - used_before));
    check(done && ex_made > EX_ROUNDS / 2u && ex_silent == 0u, "the new threads all ran");
    check(ex_wrong == 0u, "SYS_THREAD_CREATE returned their own TIDs");
    check(ex_after == 0u, "sys_exit() did not return");
    check(left == 1u && used_after == used_before, "both ways to end leave nothing behind");
}

/* =========================================================================
 * gpio (#16, #32) — what /dev/gpio allows and refuses.  Drives one pin, which
 * must have nothing connected; no Display Pack uses it.
 * ========================================================================= */
#define GP_PIN  22u

static int gp(uint32_t cmd, uint32_t pin, uint32_t val)
{
    uint32_t w = pin | (val << 16);
    int      r = dev_ioctl(DEV_GPIO, cmd, &w);
    return (r == 0 && cmd == IOCTL_GPIO_GET_VAL) ? (int)w : r;
}

static void mode_gpio(void)
{
    check(dev_ioctl(DEV_GPIO, IOCTL_GPIO_SET_DIR, NULL) < 0 &&
          dev_ioctl(DEV_GPIO, IOCTL_GPIO_SET_VAL, NULL) < 0 &&
          dev_ioctl(DEV_GPIO, IOCTL_GPIO_GET_VAL, NULL) < 0, "a NULL argument is refused");
    check(gp(IOCTL_GPIO_SET_DIR, NUM_BANK0_GPIOS, 1u) < 0 &&
          gp(IOCTL_GPIO_SET_VAL, 255u, 1u) < 0 &&
          gp(IOCTL_GPIO_GET_VAL, NUM_BANK0_GPIOS, 0u) < 0, "so is a pin the chip does not have");

    /* From the state after reset: no gpio_init() by the app. */
    gpio_deinit(GP_PIN);
    check(gp(IOCTL_GPIO_SET_VAL, GP_PIN, 1u) == 0 && gp(IOCTL_GPIO_SET_DIR, GP_PIN, 1u) == 0,
          "an unused pin can be used at once");
    sys_sleep(1);
    check(gp(IOCTL_GPIO_GET_VAL, GP_PIN, 0u) == 1, "it starts at the level set before");
    gp(IOCTL_GPIO_SET_VAL, GP_PIN, 0u);
    sys_sleep(1);
    check(gp(IOCTL_GPIO_GET_VAL, GP_PIN, 0u) == 0, "and can be driven low");

    gpio_set_function(GP_PIN, GPIO_FUNC_PWM);
    check(gp(IOCTL_GPIO_SET_DIR, GP_PIN, 1u) < 0 && gp(IOCTL_GPIO_SET_VAL, GP_PIN, 1u) < 0,
          "a pin that a peripheral uses cannot be changed");
    check(gp(IOCTL_GPIO_GET_VAL, GP_PIN, 0u) >= 0 &&
          gpio_get_function(GP_PIN) == GPIO_FUNC_PWM, "but can be read, and keeps its function");
    gpio_deinit(GP_PIN);

#ifdef PICOOS_DISPLAY_ENABLE
    check(gp(IOCTL_GPIO_SET_DIR, 17u, 0u) < 0 && gp(IOCTL_GPIO_SET_VAL, 16u, 0u) < 0,
          "the display's pins cannot be changed");
    check(gp(IOCTL_GPIO_GET_VAL, 12u, 0u) == 1, "a button can be read (not pressed)");
#endif
#ifdef PICOOS_LED_ENABLE
    check(gp(IOCTL_GPIO_SET_VAL, 6u, 0u) < 0, "nor can the LED's");
#endif
#ifdef PICOOS_WIFI_ENABLE
    check(gp(IOCTL_GPIO_SET_DIR, 23u, 0u) < 0 && gp(IOCTL_GPIO_SET_VAL, 25u, 1u) < 0,
          "nor can the radio's");
#endif
}

/* =========================================================================
 * api — the app-facing API through syscall_dispatch() and the device layer,
 * each call with arguments it must accept (positive) and arguments it must
 * refuse with an error (negative).  The host tests cover the layers below
 * (tests/sync, vfs, fs, mem, task); this checks the same calls as an app
 * makes them, on the device.
 * ========================================================================= */
#define API_FILE  "hwt_api.txt"
#define API_DATA  "api round trip"

static volatile bool api_spawned_ran;
static volatile bool api_thread_ran;
static mqueue_t      api_q;
static kmutex_t      api_m;

static void api_spawned(void *arg) { (void)arg; api_spawned_ran = true; }
static void api_thread(void *arg)  { (void)arg; api_thread_ran = true; }
static void api_sleeper(void *arg)
{
    (void)arg;
    for (;;) {
        sys_sleep(1000);
    }
}

static uint64_t api_us(void)
{
    uint64_t us = 0u;
    (void)dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_US, &us);
    return us;
}

static int32_t sc(uint32_t n, uint32_t a0, uint32_t a1, uint32_t a2)
{
    return syscall_dispatch(n, a0, a1, a2, 0u);
}

#define PTR(p) ((uint32_t)(uintptr_t)(p))

static void api_identity(void)
{
    int pid = sys_getpid(), tid = sys_gettid(), core = sys_getcore();
    check(pid > 0 && task_find_process((uint32_t)pid) != NULL, "sys_getpid names our process");
    check(tid > 0 && task_find_thread((uint32_t)tid) != NULL &&
          task_find_thread((uint32_t)tid)->pid == (uint32_t)pid, "sys_gettid names our thread");
    check(core == 0 || core == 1, "sys_getcore is 0 or 1");
    check(sc(SYS_GETCORE + 1u, 0u, 0u, 0u) == -1 &&
          sc(0xFFFFFFFFu, 0u, 0u, 0u) == -1, "an unknown syscall number gives -1");
}

static void api_time(void)
{
    uint32_t t0 = 0u, t1 = 0u;
    check(dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_TICK, &t0) == 0, "timer tick reads");
    uint64_t us0 = api_us();
    check(sc(SYS_SLEEP, 20u, 0u, 0u) == 0, "SYS_SLEEP returns 0");
    uint64_t slept = api_us() - us0;
    (void)dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_TICK, &t1);
    check(slept >= 20000u && slept < 200000u, "a 20 ms sleep takes 20 ms or a little more");
    check(t1 - t0 >= 20u, "and the tick moved on by at least 20");
    check(sc(SYS_YIELD, 0u, 0u, 0u) == 0, "SYS_YIELD returns 0");

    check(dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_TICK, NULL) < 0 &&
          dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_US, NULL) < 0, "timer ioctls refuse NULL");
    check(dev_ioctl(DEV_TIMER, 0xFFFFu, &t0) < 0, "an unknown timer ioctl is refused");
}

static void api_devices(void)
{
    uint8_t a[FLASH_UID_SIZE], b[FLASH_UID_SIZE];
    memset(a, 0x00, sizeof(a));
    memset(b, 0xFF, sizeof(b));
    check(dev_ioctl(DEV_FLASH, IOCTL_FLASH_GET_UID, a) == 0 &&
          dev_ioctl(DEV_FLASH, IOCTL_FLASH_GET_UID, b) == 0, "flash UID reads");
    bool zero = true, ones = true;
    for (uint32_t i = 0u; i < FLASH_UID_SIZE; i++) {
        zero = zero && a[i] == 0x00u;
        ones = ones && a[i] == 0xFFu;
    }
    check(memcmp(a, b, sizeof(a)) == 0 && !zero && !ones, "and is the same, real ID twice");
    check(dev_ioctl(DEV_FLASH, IOCTL_FLASH_GET_UID, NULL) < 0, "flash UID refuses NULL");
    check(dev_ioctl(DEV_FLASH, 0xFFFFu, a) < 0, "an unknown flash ioctl is refused");
    check(dev_ioctl(DEV_CONSOLE, 0xFFFFu, a) < 0, "an unknown console ioctl is refused");
    check(dev_ioctl(DEV_COUNT, IOCTL_TIMER_GET_US, a) < 0 &&
          dev_read(DEV_COUNT, a, 1u) < 0 && dev_write(DEV_COUNT, a, 1u) < 0 &&
          dev_open(DEV_COUNT) < 0, "a device ID that does not exist is refused");
}

/* A project's own device: read gives a count, ioctl adds its argument to it. */
static uint32_t s_own_count;
static int own_open(void) { return 0; }
static int own_read(uint8_t *buf, uint32_t len)
{
    if (len < sizeof(s_own_count)) { return -1; }
    memcpy(buf, &s_own_count, sizeof(s_own_count));
    return (int)sizeof(s_own_count);
}
static int own_ioctl(uint32_t cmd, void *arg)
{
    if (cmd != IOCTL_PROJECT_BASE || arg == NULL) { return -1; }
    s_own_count += *(const uint32_t *)arg;
    return 0;
}

static void api_own_device(void)
{
    static const device_t own = {
        .name = "hwt", .open = own_open, .read = own_read, .ioctl = own_ioctl,
    };
    static int s_id = -1;       /* there is no unregister: once per boot */
    if (s_id < 0) {
        s_id = dev_register(&own);
        check(s_id >= (int)DEV_PROJECT && s_id < (int)DEV_COUNT, "dev_register gives an ID");
        check(s_id >= 0 && vfs_mount_dev("/dev/hwt", (dev_id_t)s_id) == 0, "it gets a path");
    }
    static const device_t unnamed = { .open = own_open };
    check(dev_register(NULL) == -1 && dev_register(&unnamed) == -1,
          "dev_register refuses NULL and a device without a name");

    int      fd = vfs_open("/dev/hwt", VFS_O_RDWR);
    uint32_t add = 5u, before = s_own_count, got = 0u;
    check(fd >= 0, "it opens by path");
    check(vfs_ioctl(fd, IOCTL_PROJECT_BASE, &add) == 0 &&
          vfs_read(fd, (uint8_t *)&got, sizeof(got)) == (int)sizeof(got) &&
          got == before + 5u, "vfs_ioctl and vfs_read reach its driver");
    check(vfs_write(fd, (const uint8_t *)&got, sizeof(got)) == -1, "an operation it lacks gives -1");
    check(vfs_close(fd) == 0 && vfs_ioctl(fd, IOCTL_PROJECT_BASE, &add) == -1,
          "vfs_ioctl refuses a closed fd");
}

#ifdef PICOOS_WIFI_ENABLE
static void api_network(void)
{
    int fd = vfs_open("/dev/network", VFS_O_RDWR);
    check(fd >= 0, "/dev/network opens");
    uint32_t v = 99u;
    uint8_t  mac[6] = { 0 }, mac2[6] = { 0 };
    char     ip[WIFI_IP_STR_LEN] = "";
    check(vfs_ioctl(fd, IOCTL_NET_GET_STATE, &v) == 0 && v <= (uint32_t)WIFI_STATE_ERROR,
          "network state reads");
    check(vfs_ioctl(fd, IOCTL_NET_GET_MAC, mac) == 0 && wifi_get_mac(mac2) == 0 &&
          memcmp(mac, mac2, 6u) == 0 && (mac[3] | mac[4] | mac[5]) != 0u, "so does the MAC address");
    check(vfs_ioctl(fd, IOCTL_NET_GET_IP, ip) == 0 && strchr(ip, '.') != NULL, "and the IP address");
    wifi_connect_arg_t none = { .ssid = NULL, .password = NULL };
    check(vfs_ioctl(fd, IOCTL_NET_CONNECT, &none) == WIFI_ERR_ARG, "connect refuses no name");
    check(vfs_ioctl(fd, IOCTL_NET_GET_STATE, NULL) < 0 && vfs_ioctl(fd, 0xFFFFu, &v) < 0,
          "NULL and an unknown command are refused");

    check(vfs_ioctl(fd, IOCTL_NET_SCAN, NULL) == 0, "a network scan starts");
    v = 0u;
    for (int i = 0; i < 100 && v == 0u; i++) {
        sys_sleep(100u);
        (void)vfs_ioctl(fd, IOCTL_NET_SCAN_DONE, &v);
    }
    wifi_scan_result_t   one;
    wifi_results_arg_t   r = { .buf = &one, .max = 1, .count = -1 };
    check(v == 1u && vfs_ioctl(fd, IOCTL_NET_GET_RESULTS, &r) == 0 &&
          r.count >= 0 && r.count <= 1, "and finishes, with results to copy");
    vfs_close(fd);
}
#endif

#ifdef PICOOS_BT_ENABLE
/* Wait up to 15 s for Bluetooth to be up. */
static bool bt_comes_up(int fd)
{
    uint32_t on = 1u, v = 0u;
    int      rc = BT_ERR_BUSY;
    for (int i = 0; i < 150; i++) {
        if (rc == BT_ERR_BUSY) { rc = vfs_ioctl(fd, IOCTL_BT_POWER, &on); }
        (void)vfs_ioctl(fd, IOCTL_BT_GET_STATE, &v);
        if (v == (uint32_t)BT_STATE_IDLE) { return true; }
        sys_sleep(100u);
    }
    return false;
}

static void api_bluetooth(void)
{
    int fd = vfs_open("/dev/bluetooth", VFS_O_RDWR);
    check(fd >= 0, "/dev/bluetooth opens");
    uint32_t v = 99u, off = 0u;
    check(vfs_ioctl(fd, IOCTL_BT_GET_STATE, NULL) < 0 && vfs_ioctl(fd, 0xFFFFu, &v) < 0,
          "NULL and an unknown command are refused");
    check(bt_comes_up(fd), "Bluetooth is up");

    wifi_lwip_begin();
    int rc = bt_claim("hwtest");
    wifi_lwip_end();
    check(rc == 0 && vfs_ioctl(fd, IOCTL_BT_SCAN, NULL) < 0, "a claimed radio refuses a scan");
    wifi_lwip_begin();
    bt_release("hwtest");
    wifi_lwip_end();

    check(vfs_ioctl(fd, IOCTL_BT_SCAN, NULL) == 0, "a released one scans");
    check(vfs_ioctl(fd, IOCTL_BT_POWER, &off) == 0 &&
          vfs_ioctl(fd, IOCTL_BT_GET_STATE, &v) == 0 && v == (uint32_t)BT_STATE_OFF &&
          vfs_ioctl(fd, IOCTL_BT_SCAN, NULL) < 0, "power off ends the scan and refuses another");
    check(bt_comes_up(fd), "power on brings it back");
    check(vfs_ioctl(fd, IOCTL_BT_SCAN, NULL) == 0 &&
          vfs_ioctl(fd, IOCTL_BT_SCAN_STOP, NULL) == 0, "and it scans again");
    vfs_close(fd);
}
#endif

static void api_files(void)
{
    uint8_t buf[32];
    (void)fs_delete(API_FILE);

    int fd = sc(SYS_OPEN, PTR(API_FILE), (uint32_t)(VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC), 0u);
    check(fd >= 0, "SYS_OPEN creates a file");
    check(sc(SYS_WRITE, (uint32_t)fd, PTR(API_DATA), sizeof(API_DATA) - 1u)
          == (int)(sizeof(API_DATA) - 1u), "SYS_WRITE writes it");
    check(sc(SYS_READ, (uint32_t)fd, PTR(buf), 0u) == 0, "a 0-byte SYS_READ reads nothing");
    check(sc(SYS_CLOSE, (uint32_t)fd, 0u, 0u) == 0, "SYS_CLOSE commits it");
    check(sc(SYS_CLOSE, (uint32_t)fd, 0u, 0u) == -1, "a second SYS_CLOSE gives -1");
    check(sc(SYS_WRITE, (uint32_t)fd, PTR(API_DATA), 1u) == -1 &&
          sc(SYS_READ, (uint32_t)fd, PTR(buf), 1u) == -1, "a closed fd gives -1");

    fd = sc(SYS_OPEN, PTR(API_FILE), VFS_O_RDONLY, 0u);
    int n = sc(SYS_READ, (uint32_t)fd, PTR(buf), sizeof(buf));
    check(n == (int)(sizeof(API_DATA) - 1u) && memcmp(buf, API_DATA, (size_t)n) == 0,
          "SYS_READ reads it back");
    check(sc(SYS_READ, (uint32_t)fd, PTR(buf), sizeof(buf)) == 0, "then 0 at end of file");
    check(sc(SYS_WRITE, (uint32_t)fd, PTR(buf), 1u) < 0, "a read-only fd refuses SYS_WRITE");
    sc(SYS_CLOSE, (uint32_t)fd, 0u, 0u);

    fd = sc(SYS_OPEN, PTR("/dev/timer"), VFS_O_RDWR, 0u);
    check(fd >= 0 && sc(SYS_CLOSE, (uint32_t)fd, 0u, 0u) == 0, "SYS_OPEN opens a device");

    check(sc(SYS_OPEN, 0u, VFS_O_RDONLY, 0u) == -1, "SYS_OPEN of NULL gives -1");
    check(sc(SYS_OPEN, PTR("hwt_nope.txt"), VFS_O_RDONLY, 0u) == -1, "so does a missing file");
    check(sc(SYS_OPEN, PTR("/dev/nosuch"), VFS_O_RDONLY, 0u) == -1, "and a missing device");
    check(sc(SYS_OPEN, PTR("hwt_name_too_long.txt"), VFS_O_CREAT | VFS_O_WRONLY, 0u) == -1,
          "and a name that is too long");
    const uint32_t bad[] = { 0xFFFFFFFFu, VFS_MAX_OPEN, 1000u };
    bool all = true;
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        all = all && sc(SYS_READ, bad[i], PTR(buf), 1u) == -1 &&
                     sc(SYS_WRITE, bad[i], PTR(buf), 1u) == -1 &&
                     sc(SYS_CLOSE, bad[i], 0u, 0u) == -1;
    }
    check(all, "SYS_READ/WRITE/CLOSE of a bad fd give -1");
    check(fs_delete(API_FILE) == 0 && fs_delete(API_FILE) == -1, "the file deletes, once");
}

static void api_ipc(void)
{
    mqueue_init(&api_q, sizeof(uint32_t));
    uint32_t in = 0x5A5Au, out = 0u;
    check(sc(SYS_MQ_SEND, PTR(&api_q), PTR(&in), 0u) == 0 &&
          sc(SYS_MQ_RECV, PTR(&api_q), PTR(&out), 0u) == 0 && out == in,
          "SYS_MQ_SEND then SYS_MQ_RECV carries a message");
    check(!mqueue_try_recv(&api_q, &out), "mqueue_try_recv on an empty queue gives false");
    bool all = true;
    for (uint32_t i = 0u; i < MQ_MAX_MSG; i++) {
        all = all && mqueue_try_send(&api_q, &i);
    }
    check(all && !mqueue_try_send(&api_q, &in), "mqueue_try_send on a full queue gives false");

    kmutex_init(&api_m);
    check(sc(SYS_MUTEX_UNLOCK, PTR(&api_m), 0u, 0u) == -1, "SYS_MUTEX_UNLOCK of a free mutex gives -1");
    check(sc(SYS_MUTEX_LOCK, PTR(&api_m), 0u, 0u) == 0, "SYS_MUTEX_LOCK takes it");
    check(!kmutex_trylock(&api_m), "kmutex_trylock of a held mutex gives false (not recursive)");
    check(sc(SYS_MUTEX_UNLOCK, PTR(&api_m), 0u, 0u) == 0, "SYS_MUTEX_UNLOCK gives it back");
    check(sc(SYS_MUTEX_UNLOCK, PTR(&api_m), 0u, 0u) == -1, "a second unlock gives -1");
}

static void api_threads(void)
{
    uint32_t pid = (uint32_t)sys_getpid();

    api_spawned_ran = false;
    int32_t child = sc(SYS_SPAWN, PTR("hwt-api"), PTR(api_spawned), 0u);
    check(child >= 10 && child <= 49, "SYS_SPAWN gives a PID in 10..49");
    check(wait_flag(&api_spawned_ran, 1000u), "and its thread runs");
    for (int i = 0; i < 100 && task_find_process((uint32_t)child) != NULL; i++) {
        sys_sleep(10);
    }
    check(task_find_process((uint32_t)child) == NULL, "and the process ends with it");

    api_thread_ran = false;
    int32_t tid = sc(SYS_THREAD_CREATE, pid, PTR(api_thread), 0u);
    check(tid > 0, "SYS_THREAD_CREATE in our process gives a TID");
    check(wait_flag(&api_thread_ran, 1000u), "and the thread runs");
    check(sc(SYS_THREAD_CREATE, 0u, PTR(api_thread), 0u) == -1 &&
          sc(SYS_THREAD_CREATE, 9999u, PTR(api_thread), 0u) == -1,
          "SYS_THREAD_CREATE in a process that does not exist gives -1");

    tid = sc(SYS_THREAD_CREATE, pid, PTR(api_sleeper), 0u);
    sys_sleep(20);
    check(tid > 0 && sc(SYS_KILL, (uint32_t)tid, 0u, 0u) == 0, "SYS_KILL kills our sleeping thread");
    for (int i = 0; i < 100 && !thread_gone((uint32_t)tid); i++) {
        sys_sleep(10);
    }
    check(thread_gone((uint32_t)tid), "and it is gone");
    check(sc(SYS_KILL, (uint32_t)tid, 0u, 0u) == -1, "killing it again gives -1");
    check(sc(SYS_KILL, 0u, 0u, 0u) == -1 && sc(SYS_KILL, 0xFFFFFFFFu, 0u, 0u) == -1,
          "SYS_KILL of a TID nobody has gives -1");

    uint32_t ktid = 0u;
    for (int i = 0; i < MAX_THREADS && ktid == 0u; i++) {
        const tcb_t *t = task_get_thread_slot(i);
        if (t != NULL && PID_IS_KERNEL(t->pid)) {
            ktid = t->tid;
        }
    }
    check(ktid != 0u && sc(SYS_KILL, ktid, 0u, 0u) == -1, "SYS_KILL of a kernel thread gives -1");
    check(ktid != 0u && task_find_thread(ktid) != NULL, "and the kernel thread lives on");
}

static void api_heap(void)
{
    uint32_t free0 = 0u, free1 = 0u;
    kmem_stats(NULL, &free0, NULL);
    check(kmalloc(0u) == NULL, "kmalloc(0) gives NULL");
    check(kmalloc(0xFFFFFFFFu) == NULL && kmalloc(0xFFFFFFF9u) == NULL,
          "a size that wraps when rounded up gives NULL");
    check(kmalloc((size_t)free0 + 1u) == NULL, "more than the heap has gives NULL");
    kmem_stats(NULL, &free1, NULL);
    check(free1 == free0, "and the refusals used no memory");
    void *p = kmalloc(100u);
    check(p != NULL && ((uintptr_t)p & 7u) == 0u, "kmalloc(100) gives an 8-aligned block");
    kfree(p);
    kfree(NULL);
    kmem_stats(NULL, &free1, NULL);
    check(free1 == free0, "kfree gives it all back; kfree(NULL) does nothing");
}

static void mode_api(void)
{
    api_identity();
    api_time();
    api_devices();
    api_own_device();
#ifdef PICOOS_WIFI_ENABLE
    api_network();
#endif
#ifdef PICOOS_BT_ENABLE
    api_bluetooth();
#endif
    api_files();
    api_ipc();
    api_threads();
    api_heap();
}

/* =========================================================================
 * wake — a thread that wakes from a sleep or a semaphore runs within a tick
 * or two if it outranks whatever its core is running, instead of at the end
 * of that thread's 10 ms slice.  Busy threads of equal priority still share
 * the cores while it keeps interrupting them.
 * ========================================================================= */
#define WK_ROUNDS    200u
#define WK_LIMIT_US  2500u   /* well above a tick, well below a slice */
#define WK_HOGS      3u

static ksemaphore_t       wk_sem;
static volatile bool      wk_quit;
static volatile bool      wk_done;
static volatile int       wk_ask;          /* core asked to signal, -1 = none */
static volatile uint32_t  wk_signal_us;
static volatile uint32_t  wk_count[WK_HOGS];
static volatile uint32_t  wk_worst[3];     /* sleep, same core, other core */

/* Pinned to the core in arg: never sleeps, and signals when asked to. */
static void wk_signaller(void *arg)
{
    int core = (int)(intptr_t)arg;
    while (!wk_quit) {
        if (wk_ask == core) {
            wk_ask       = -1;
            wk_signal_us = time_us_32();
            ksemaphore_signal(&wk_sem);
        }
    }
}

static void wk_hog(void *arg)
{
    while (!wk_quit) {
        wk_count[(intptr_t)arg]++;
    }
}

static void wk_waiter(void *arg)
{
    int core = (int)(intptr_t)arg;
    for (uint32_t i = 0u; i < WK_ROUNDS; i++) {
        uint32_t t0 = time_us_32();
        sys_sleep(3);
        uint32_t late = time_us_32() - t0 - 3000u;
        if (late > wk_worst[0]) { wk_worst[0] = late; }
    }
    for (uint32_t i = 0u; i < WK_ROUNDS; i++) {
        uint32_t other = i & 1u;
        wk_ask = other ? 1 - core : core;
        ksemaphore_wait(&wk_sem);
        uint32_t late = time_us_32() - wk_signal_us;
        if (late > wk_worst[1u + other]) { wk_worst[1u + other] = late; }
    }
    wk_done = true;
}

static void mode_wake(void)
{
    for (int core = 0; core < 2; core++) {
        ksemaphore_init(&wk_sem, 0);
        wk_quit = wk_done = false;
        wk_ask  = -1;
        wk_worst[0] = wk_worst[1] = wk_worst[2] = 0u;
        wk_start("hwt-busy0", wk_signaller, 0, 6u, THREAD_AFFINITY_C0);
        wk_start("hwt-busy1", wk_signaller, 1, 6u, THREAD_AFFINITY_C1);
        wk_start("hwt-wake", wk_waiter, core, 1u, (int8_t)core);
        bool done = wait_flag(&wk_done, 20000u);
        wk_quit = true;
        sys_sleep(100);
        shell_print("[hwtest]   core %d, worst delay: sleep %u us, signal from same core %u us,"
                    " other core %u us\r\n", core, (unsigned)wk_worst[0],
                    (unsigned)wk_worst[1], (unsigned)wk_worst[2]);
        check(done, "every wake-up arrived");
        check(wk_worst[0] < WK_LIMIT_US, "a sleeper preempts a busy lower thread");
        check(wk_worst[1] < WK_LIMIT_US, "so does a waiter signalled on its own core");
        check(wk_worst[2] < WK_LIMIT_US, "and one signalled from the other core");
    }

    wk_quit = false;
    for (uint32_t i = 0u; i < WK_HOGS; i++) {
        wk_count[i] = 0u;
        wk_start("hwt-hog", wk_hog, (int)i, 6u, THREAD_AFFINITY_ANY);
    }
    for (uint32_t i = 0u; i < 1000u; i++) {
        sys_sleep(1);
    }
    wk_quit = true;
    sys_sleep(100);
    uint32_t lo = wk_count[0], hi = wk_count[0];
    for (uint32_t i = 1u; i < WK_HOGS; i++) {
        if (wk_count[i] < lo) { lo = wk_count[i]; }
        if (wk_count[i] > hi) { hi = wk_count[i]; }
    }
    shell_print("[hwtest]   3 equal busy threads on 2 cores counted %u to %u\r\n",
                (unsigned)lo, (unsigned)hi);
    check(lo > 0u && hi / 2u < lo, "equal threads still take turns while interrupted");
}

/* =========================================================================
 * current (#42) — CURRENT_TCB is the calling thread, even if the thread is
 * moved to the other core while it reads it.  Three threads keep changing
 * core and compare it with what it was at the start.
 * ========================================================================= */
#define CU_MS  4000u

static volatile uint32_t cu_wrong, cu_moves, cu_done;

static void cu_mover(void *arg)
{
    (void)arg;
    uint32_t irq = save_and_disable_interrupts();
    tcb_t   *me  = current_tcb[get_core_num()];
    restore_interrupts(irq);

    uint32_t wrong = 0u, moves = 0u, last = get_core_num();
    uint64_t end   = time_us_64() + CU_MS * 1000u;
    while (time_us_64() < end) {
        me->affinity = (int8_t)(last ^ 1u);     /* obeyed at the next switch */
        for (uint32_t i = 0u; i < 500u; i++) {
            if (CURRENT_TCB != me) { wrong++; }
        }
        uint32_t core = get_core_num();
        if (core != last) { moves++; last = core; }
    }
    me->affinity = THREAD_AFFINITY_ANY;

    irq = spin_lock_blocking(spin_lock_instance(PICO_SPINLOCK_ID_STRIPED_FIRST));
    cu_wrong += wrong;
    cu_moves += moves;
    cu_done++;
    spin_unlock(spin_lock_instance(PICO_SPINLOCK_ID_STRIPED_FIRST), irq);
}

static void mode_current(void)
{
    cu_wrong = cu_moves = cu_done = 0u;
    for (int i = 0; i < 3; i++) {
        wk_start("hwt-mover", cu_mover, i, 6u, THREAD_AFFINITY_ANY);
    }
    for (uint32_t t = 0u; t < CU_MS + 4000u && cu_done < 3u; t += 100u) {
        sys_sleep(100);
    }
    shell_print("[hwtest]   %u moves between cores, wrong thread %u times\r\n",
                (unsigned)cu_moves, (unsigned)cu_wrong);
    check(cu_done == 3u, "every thread finished");
    check(cu_moves > 100u, "the threads did change core");
    check(cu_wrong == 0u, "CURRENT_TCB is always the calling thread");
}

/* =========================================================================
 * flash-wake — core 1 is running again before a thread that woke during a
 * flash erase gets core 0 (#43).  A counter keeps core 1 busy, a low thread
 * writes files on core 0, and a high one wakes there at every tick and checks
 * that the counter still moves.
 * ========================================================================= */
#define FW_NAME      "hwt_wake.txt"
#define FW_WRITES    20u
#define FW_STALL_US  2000u   /* stop waiting for core 1 after this long */
#define FW_LIMIT_US  200u    /* core 1 only pauses for its own interrupts */
#define FW_ERASE_US  10000u  /* a 1 ms sleep this long had an erase in it */

static volatile bool      fw_quit, fw_done;
static volatile uint32_t  fw_count, fw_ok, fw_erases, fw_stalls, fw_worst;

static uint32_t fw_now(void)
{
    uint64_t us = 0u;
    dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_US, &us);
    return (uint32_t)us;
}

static void fw_counter(void *arg)
{
    (void)arg;
    while (!fw_quit) {
        fw_count++;
    }
}

static void fw_writer(void *arg)
{
    (void)arg;
    for (uint32_t i = 0u; i < FW_WRITES; i++) {
        int fd = vfs_open(FW_NAME, VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
        if (fd < 0) {
            continue;
        }
        bool wrote = vfs_write(fd, (const uint8_t *)"wake\n", 5u) == 5;
        if (vfs_close(fd) == 0 && wrote) {
            fw_ok++;
        }
    }
    fw_done = true;
}

static void fw_waker(void *arg)
{
    (void)arg;
    while (!fw_quit) {
        uint32_t t0 = fw_now();
        sys_sleep(1);
        uint32_t count = fw_count;
        uint32_t t1    = fw_now();
        uint32_t stall = 0u;
        while (fw_count == count && stall < FW_STALL_US && !fw_quit) {
            stall = fw_now() - t1;
        }
        if (t1 - t0 > FW_ERASE_US) { fw_erases++; }
        if (stall > FW_LIMIT_US)   { fw_stalls++; }
        if (stall > fw_worst)      { fw_worst = stall; }
    }
}

static void mode_flash_wake(void)
{
    fw_quit  = fw_done = false;
    fw_count = fw_ok = fw_erases = fw_stalls = fw_worst = 0u;

    bool ok = wk_start("hwt-count", fw_counter, 0, 1u, THREAD_AFFINITY_C1);
    sys_sleep(20);                   /* let it reach core 1 */
    ok = wk_start("hwt-waker", fw_waker, 0, 1u, THREAD_AFFINITY_C0) && ok;
    ok = wk_start("hwt-writer", fw_writer, 0, 6u, THREAD_AFFINITY_C0) && ok;
    bool done = ok && wait_flag(&fw_done, 30000u);
    fw_quit = true;
    sys_sleep(100);

    shell_print("[hwtest]   %u erases seen, core 1 found stopped %u times, worst %u us\r\n",
                (unsigned)fw_erases, (unsigned)fw_stalls, (unsigned)fw_worst);
    check(done && fw_ok == FW_WRITES, "every file was written");
    check(fw_erases >= FW_WRITES, "the high thread woke after the erases");
    check(fw_stalls == 0u, "core 1 was running whenever the high thread was");
}

/* =========================================================================
 * print — output is not lost when a thread is preempted while printing (#44).
 * Three threads print numbered lines at once: L (low) and H (high, waking at
 * every tick) on core 0, O (low) on core 1.  The host checks that every line
 * arrived whole, because the board cannot tell what the SDK dropped.
 * ========================================================================= */
#define PR_LINES  300u

static volatile uint32_t pr_done[3];

static void pr_printer(void *arg)
{
    int who = (int)(intptr_t)arg;
    for (uint32_t i = 0u; i < PR_LINES; i++) {
        if (who == 1) { sys_sleep(1); }
        shell_print("[prt] %c%03u abcdefghijklmnopqrstuvwxyz0123456789 end\r\n",
                    "LHO"[who], (unsigned)i);
    }
    pr_done[who] = 1u;
}

static void mode_print(void)
{
    pr_done[0] = pr_done[1] = pr_done[2] = 0u;
    wk_start("hwt-prt-l", pr_printer, 0, 6u, THREAD_AFFINITY_C0);
    wk_start("hwt-prt-h", pr_printer, 1, 1u, THREAD_AFFINITY_C0);
    wk_start("hwt-prt-o", pr_printer, 2, 6u, THREAD_AFFINITY_C1);
    for (uint32_t t = 0u; t < 60000u && pr_done[0] + pr_done[1] + pr_done[2] < 3u; t += 10u) {
        sys_sleep(10);
    }
    sys_sleep(100);
    shell_print("[hwtest] print: %u of 3 threads done, %u lines each\r\n",
                (unsigned)(pr_done[0] + pr_done[1] + pr_done[2]), PR_LINES);
}

/* =========================================================================
 * Holder modes — the host acts while these hold a state
 * ========================================================================= */
static void mode_holdmutex(void)
{
    static kmutex_t m;
    kmutex_init(&m);
    kmutex_lock(&m);
    shell_print("[hwtest] holdmutex: pid %d tid %d holding for %u ms\r\n",
                sys_getpid(), sys_gettid(), (unsigned)HOLD_MS);
    sys_sleep(HOLD_MS);
    shell_print("[hwtest] holdmutex: releasing\r\n");
    kmutex_unlock(&m);   /* a killed holder dies in here */
    shell_print("[hwtest] holdmutex: released (not killed)\r\n");
}

static void mode_holdfile(void)
{
    int fd = vfs_open("hwt_hold.txt", VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    if (fd < 0) {
        shell_print("[hwtest] holdfile: open failed\r\n");
        return;
    }
    vfs_write(fd, (const uint8_t *)"held-by-holdfile\n", 17u);
    shell_print("[hwtest] holdfile: pid %d tid %d holding fd %d\r\n",
                sys_getpid(), sys_gettid(), fd);
    for (;;) {
        sys_sleep(1000);
    }
}

static void mode_leakfile(void)
{
    int fd = vfs_open("hwt_leak.txt", VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
    if (fd < 0) {
        shell_print("[hwtest] leakfile: open failed\r\n");
        return;
    }
    vfs_write(fd, (const uint8_t *)"leaked-by-leakfile\n", 19u);
    shell_print("[hwtest] leakfile: pid %d exiting with fd %d open\r\n",
                sys_getpid(), fd);
    /* return without vfs_close(fd) */
}

/* =========================================================================
 * locks (#13) — more spinlocks than there are hardware ones, spinlocks held
 * inside each other, and event-flag waiters that each wait for something else.
 * One thread per core adds to a counter, which only the lock protects: if it
 * lets both in, additions get lost.
 * ========================================================================= */
#define LK_LOCKS   12u      /* only 8 hardware locks can be claimed */
#define LK_ROUNDS  20000u
#define LK_MUTEXES 8u       /* several share a hardware lock */
#define LK_TIMED   10000u

static spinlock_t        lk_locks[LK_LOCKS];
static kmutex_t          lk_mutexes[LK_MUTEXES];
static volatile uint32_t lk_count;
static volatile bool     lk_done[2];

static void lk_adder(void *arg)
{
    for (uint32_t i = 0u; i < LK_ROUNDS; i++) {
        /* The last lock guards the counter.  All the others are taken around
         * it, always in the same order: every lock is held at once. */
        uint32_t save[LK_LOCKS];
        uint32_t from = (i % 16u == 0u) ? 0u : LK_LOCKS - 1u;
        for (uint32_t k = from; k < LK_LOCKS; k++) { save[k] = spinlock_irq_acquire(&lk_locks[k]); }
        lk_count = lk_count + 1u;
        for (uint32_t k = LK_LOCKS; k-- > from; ) { spinlock_irq_release(&lk_locks[k], save[k]); }
    }
    lk_done[(intptr_t)arg] = true;
}

static event_flags_t     lk_ev;
static volatile uint32_t lk_woken;      /* one bit per waiter */

static const struct { uint32_t mask; bool all; } lk_waits[4] = {
    { 0x1u, false }, { 0x6u, true }, { 0x6u, false }, { 0x8u, true },
};

static void lk_waiter(void *arg)
{
    uint32_t i = (uint32_t)(intptr_t)arg;
    (void)event_flags_wait(&lk_ev, lk_waits[i].mask, lk_waits[i].all);
    uint32_t save = spinlock_irq_acquire(&lk_locks[0]);
    lk_woken |= 1u << i;
    spinlock_irq_release(&lk_locks[0], save);
}

static void lk_thief(void *arg)
{
    (void)arg;
    lk_woken = kmutex_unlock(&lk_mutexes[0]) ? 1u : 2u;
}

static bool lk_set(uint32_t flags, uint32_t want)
{
    event_flags_set(&lk_ev, flags);
    sys_sleep(50);
    return lk_woken == want;
}

static void mode_locks(void)
{
    uint32_t used, total, now;
    sync_spinlock_report(&used, &total);
    for (uint32_t i = 0u; i < LK_LOCKS; i++) { spinlock_init(&lk_locks[i]); }
    sync_spinlock_report(&now, &total);
    shell_print("[hwtest]   hardware locks in use: %u before, then %u of %u\r\n",
                (unsigned)used, (unsigned)now, (unsigned)total);
    check(now == total, "more spinlocks than hardware locks");

    lk_count = 0u;
    lk_done[0] = lk_done[1] = false;
    uint32_t t0 = time_us_32();
    wk_start("hwt-add0", lk_adder, 0, 4u, THREAD_AFFINITY_C0);
    wk_start("hwt-add1", lk_adder, 1, 4u, THREAD_AFFINITY_C1);
    bool done = wait_flag(&lk_done[0], 20000u) && wait_flag(&lk_done[1], 20000u);
    shell_print("[hwtest]   %u of %u additions, %u ms\r\n", (unsigned)lk_count,
                (unsigned)(2u * LK_ROUNDS), (unsigned)((time_us_32() - t0) / 1000u));
    check(done && lk_count == 2u * LK_ROUNDS, "each still keeps the other core out");

    /* Two primitives at once, whatever hardware lock they share. */
    uint32_t save[LK_MUTEXES];
    for (uint32_t i = 0u; i < LK_MUTEXES; i++) { kmutex_init(&lk_mutexes[i]); }
    for (uint32_t i = 0u; i < LK_MUTEXES; i++) { save[i] = spinlock_irq_acquire(&lk_mutexes[i].spin); }
    for (uint32_t i = LK_MUTEXES; i-- > 0u; )  { spinlock_irq_release(&lk_mutexes[i].spin, save[i]); }
    check(true, "the spinlocks of 8 mutexes can be held at once");

    lk_woken = 0u;
    kmutex_lock(&lk_mutexes[0]);
    wk_start("hwt-thief", lk_thief, 0, 4u, THREAD_AFFINITY_ANY);
    sys_sleep(50);
    check(lk_woken == 2u && lk_mutexes[0].owner_tid == sys_gettid(),
          "another thread cannot unlock our mutex (#20)");
    check(kmutex_unlock(&lk_mutexes[0]), "but we can");

    event_flags_init(&lk_ev);
    lk_woken = 0u;
    for (int i = 0; i < 4; i++) { wk_start("hwt-wait", lk_waiter, i, 4u, THREAD_AFFINITY_ANY); }
    sys_sleep(50);
    check(lk_woken == 0u, "four threads wait for event flags");
    check(lk_set(0x2u, 0x4u), "one flag of two wakes only the thread that takes any");
    check(lk_set(0x4u, 0x6u), "the second wakes the one that needs both");
    check(lk_set(0x9u, 0xFu), "two threads are woken at once");

    /* Not checked, only to see what a lock costs. */
    t0 = time_us_32();
    for (uint32_t i = 0u; i < LK_TIMED; i++) {
        kmutex_lock(&lk_mutexes[0]);
        kmutex_unlock(&lk_mutexes[0]);
    }
    uint32_t mutex_ns = (time_us_32() - t0) / (LK_TIMED / 1000u);
    shell_print("[hwtest]   mutex lock and unlock: %u ns\r\n", (unsigned)mutex_ns);

    for (uint32_t i = 0u; i < LK_LOCKS; i++) {       /* give the hardware locks back */
        if (!lk_locks[i].shared) { spin_lock_unclaim(spin_lock_get_num(lk_locks[i].hw)); }
        lk_locks[i].hw = NULL;
    }
    sync_spinlock_report(&now, &total);
    check(now == used, "the hardware locks are free again");
}

/* =========================================================================
 * fpu (#57) — a thread's FPU registers survive context switches and changes
 * of core.  Four threads, which is enough to keep both cores switching, fill
 * s0-s31 with values of their own, spin, and look whether they are still there.
 * Above them, threads that use the FPU are created and end all the time, so
 * stacks are reused.  The RP2040 has no FPU: there only the spinning is left.
 * ========================================================================= */
#define FP_THREADS  4u
#define FP_REGS     32u
#define FP_MS       4000u
#define FP_SPIN     20000u          /* about 0.3 ms */

static volatile bool     fp_quit;
static volatile uint32_t fp_rounds[FP_THREADS], fp_bad[FP_THREADS], fp_moves[FP_THREADS];
static volatile bool     fp_done[FP_THREADS];
static volatile uint32_t fp_short_ended;

static void fp_hold(const uint32_t *in, uint32_t *out, uint32_t spin)
{
#if defined(__ARM_FP)
    __asm volatile(
        "vldmia %[in], {s0-s31}   \n"
        "1: subs %[n], %[n], #1   \n"
        "bne    1b                \n"
        "vstmia %[out], {s0-s31}  \n"
        : [n] "+r" (spin)
        : [in] "r" (in), [out] "r" (out)
        : "cc", "memory",
          "s0",  "s1",  "s2",  "s3",  "s4",  "s5",  "s6",  "s7",
          "s8",  "s9",  "s10", "s11", "s12", "s13", "s14", "s15",
          "s16", "s17", "s18", "s19", "s20", "s21", "s22", "s23",
          "s24", "s25", "s26", "s27", "s28", "s29", "s30", "s31");
#else
    for (volatile uint32_t n = spin / 8u; n > 0u; n--) { }
    memcpy(out, in, FP_REGS * sizeof(uint32_t));
#endif
}

static void fp_keeper(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg;
    uint32_t in[FP_REGS], out[FP_REGS];
    int      core = sys_getcore();
    for (uint32_t round = 0u; !fp_quit; round++) {
        for (uint32_t i = 0u; i < FP_REGS; i++) {
            in[i] = 0x40000000u + (me << 20) + ((round & 0xFFFu) << 8) + i;
        }
        fp_hold(in, out, FP_SPIN);
        if (memcmp(in, out, sizeof(in)) != 0) { fp_bad[me]++; }
        fp_rounds[me]++;
        if (sys_getcore() != core) {
            core = sys_getcore();
            fp_moves[me]++;
        }
        if ((round & 15u) == me) { sys_sleep(1); }
    }
    fp_done[me] = true;
}

static void fp_short(void *arg)
{
    (void)arg;
    uint32_t in[FP_REGS] = { 0u }, out[FP_REGS];
    fp_hold(in, out, 100u);
    fp_short_ended++;
}

static void mode_fpu(void)
{
    pcb_t   *proc = task_find_process((uint32_t)sys_getpid());
    uint32_t made = 0u, rounds = 0u, bad = 0u, moves = 0u;
    bool     all  = true;

    fp_quit = false;
    fp_short_ended = 0u;
    for (uint32_t i = 0u; i < FP_THREADS; i++) {
        fp_rounds[i] = fp_bad[i] = fp_moves[i] = 0u;
        fp_done[i] = false;
        wk_start("hwt-fpu", fp_keeper, (int)i, 5u, THREAD_AFFINITY_ANY);
    }
    uint32_t t0 = time_us_32();
    while (time_us_32() - t0 < FP_MS * 1000u) {
        if (task_create_thread(proc, "hwt-short", fp_short, NULL, 3u, 1024u) != NULL) {
            made++;
        }
        sys_sleep(2);
    }
    fp_quit = true;
    for (uint32_t i = 0u; i < FP_THREADS; i++) {
        all = wait_flag(&fp_done[i], 2000u) && all;
        rounds += fp_rounds[i];
        bad    += fp_bad[i];
        moves  += fp_moves[i];
    }
    sys_sleep(50);
    shell_print("[hwtest]   %u rounds, %u wrong, %u changes of core, %u short threads\r\n",
                (unsigned)rounds, (unsigned)bad, (unsigned)moves, (unsigned)made);
    check(all, "every thread finished");
    check(moves > 0u, "the threads did change core");
    check(bad == 0u, "every register kept its value");
    check(made > 0u && fp_short_ended == made, "the short threads all ran");
}

/* =========================================================================
 * fault0, fault1, overflow (#58, #22) — crash on purpose.  The host reads the
 * panic message and then resets the board.  Other threads print all the time,
 * so that they are likely to hold the USB locks when the system stops.
 * ========================================================================= */
static void pn_printer(void *arg)
{
    for (;;) {
        shell_print("[hwtest] printer %d is printing\r\n", (int)(intptr_t)arg);
    }
}

static void __attribute__((noinline)) pn_bad_read(void *arg)
{
    (void)arg;
    sys_sleep(200);
    const volatile uint32_t *nothing = (const volatile uint32_t *)0x2F000000u;
    shell_print("[hwtest] read %u: no fault\r\n", (unsigned)*nothing);
}

/* Change the lowest word of our stack, as a real overflow would.  The next
 * context switch finds it. */
static void pn_overflow(void *arg)
{
    (void)arg;
    sys_sleep(200);
    tcb_t *self = task_find_thread((uint32_t)sys_gettid());
    *(volatile uint32_t *)(uintptr_t)self->stack_base = 0x12345678u;
    sys_sleep(1);
}

static void pn_start(void (*crash)(void *), int8_t core)
{
    wk_start("hwt-prt0", pn_printer, 0, 5u, THREAD_AFFINITY_C0);
    wk_start("hwt-prt1", pn_printer, 1, 5u, THREAD_AFFINITY_C1);
    wk_start("hwt-crash", crash, 0, 1u, core);
    sys_sleep(1000);
}

static void mode_fault0(void)   { pn_start(pn_bad_read, THREAD_AFFINITY_C0); }
static void mode_fault1(void)   { pn_start(pn_bad_read, THREAD_AFFINITY_C1); }
static void mode_overflow(void) { pn_start(pn_overflow, THREAD_AFFINITY_ANY); }

#ifdef PICOOS_LOCK_DEBUG
/* =========================================================================
 * deadlock — PICOOS_LOCK_DEBUG builds only.  This thread locks a mutex and
 * never unlocks it; hwt-dlwait blocks on it.  After PICOOS_LOCK_TIMEOUT_MS
 * the SysTick scan finds the waiter and the system halts with a report.
 * Each side prints its TID and the line of its kmutex_lock() first, so the
 * host can check that the report names the right threads and places.
 * ========================================================================= */
static kmutex_t dl_mutex;

static void dl_waiter(void *arg)
{
    (void)arg;
    shell_print("[hwtest] deadlock: waiter tid %d locks at line %d\r\n",
                sys_gettid(), __LINE__ + 1);
    kmutex_lock(&dl_mutex);
    shell_print("[hwtest] deadlock: the waiter got the mutex\r\n");
    kmutex_unlock(&dl_mutex);
}

static void mode_deadlock(void)
{
    kmutex_init(&dl_mutex);
    shell_print("[hwtest] deadlock: holder tid %d locks at line %d\r\n",
                sys_gettid(), __LINE__ + 1);
    kmutex_lock(&dl_mutex);
    wk_start("hwt-dlwait", dl_waiter, 0, 4u, THREAD_AFFINITY_ANY);
    shell_print("[hwtest] deadlock: expect a report after %u ms\r\n",
                (unsigned)PICOOS_LOCK_TIMEOUT_MS);
    for (;;) {
        sys_sleep(1000);   /* sleeping, not blocked: only the waiter is reported */
    }
}
#endif

/* =========================================================================
 * Entry point
 * ========================================================================= */
typedef struct {
    const char *name;
    void      (*fn)(void);
    bool        self_checking;
    const char *help;
} hwtest_mode_t;

static const hwtest_mode_t modes[] = {
    { "kill-mutex", mode_kill_mutex, true,  "kill waits for kmutex_unlock (#26)" },
    { "kill-file",  mode_kill_file,  true,  "killed process's files are closed (#26)" },
    { "fs-longname", mode_fs_longname, true, "over-long file name is refused (#7)" },
    { "fs-fds",     mode_fs_fds,     true,  "readers during a write, deleted-file fds (#31, #8)" },
    { "kill-blocked", mode_kill_blocked, true, "a killed waiter is freed at once (#5)" },
    { "kill-reuse", mode_kill_reuse, true,  "a kill never hits another thread (#27)" },
    { "kill-new",   mode_kill_new,   true,  "a kill of a thread being created (#55)" },
    { "exit",       mode_exit,       true,  "both ways to exit, and a new thread's TID (#30, #56)" },
    { "gpio",       mode_gpio,       true,  "what /dev/gpio allows and refuses (#16, #32)" },
    { "api",        mode_api,        true,  "syscalls, ioctls, kmalloc: accepted and refused" },
    { "wake",       mode_wake,       true,  "a woken thread preempts lower ones at once (#41)" },
    { "current",    mode_current,    true,  "CURRENT_TCB is right while a thread changes core (#42)" },
    { "flash-wake", mode_flash_wake, true,  "core 1 runs again before a woken thread does (#43)" },
    { "locks",      mode_locks,      true,  "spinlocks without limit, event-flag waiters (#13)" },
    { "fpu",        mode_fpu,        true,  "FPU registers survive context switches (#57)" },
    { "print",      mode_print,      false, "three threads print at once, the host checks (#44)" },
    { "fault0",     mode_fault0,     false, "crash on core 0: HALTS THE SYSTEM (#58)" },
    { "fault1",     mode_fault1,     false, "crash on core 1: HALTS THE SYSTEM (#58)" },
    { "overflow",   mode_overflow,   false, "overflow a stack: HALTS THE SYSTEM (#22)" },
#ifdef PICOOS_LOCK_DEBUG
    { "deadlock",   mode_deadlock,   false, "block on a mutex for good: HALTS THE SYSTEM" },
#endif
    { "holdmutex",  mode_holdmutex,  false, "hold a mutex for 3 s" },
    { "holdfile",   mode_holdfile,   false, "keep hwt_hold.txt open for writing" },
    { "leakfile",   mode_leakfile,   false, "exit with hwt_leak.txt still open" },
};

void hwtest(void *arg)
{
    char name[16] = "";
    if (arg != NULL) {
        strncpy(name, (const char *)arg, sizeof(name) - 1u);
        kfree(arg);   /* run's argument copy belongs to us */
    }

    for (size_t i = 0u; i < sizeof(modes) / sizeof(modes[0]); i++) {
        if (strcmp(name, modes[i].name) != 0) {
            continue;
        }
        if (modes[i].self_checking) {
            s_mode  = modes[i].name;
            s_fails = 0;
            shell_print("[hwtest] %s: start\r\n", s_mode);
            modes[i].fn();
            result();
        } else {
            modes[i].fn();
        }
        return;
    }

    shell_print("[hwtest] usage: run hwtest <mode>\r\n");
    for (size_t i = 0u; i < sizeof(modes) / sizeof(modes[0]); i++) {
        shell_print("[hwtest]   %-12s %s\r\n", modes[i].name, modes[i].help);
    }
}
