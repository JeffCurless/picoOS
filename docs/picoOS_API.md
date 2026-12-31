# picoOS API Reference

A developer reference for writing built-in applications that run on picoOS.

---

## 1. Overview

picoOS is a dual-core preemptive operating system for the Raspberry Pi Pico family
(RP2040 and RP2350). It provides threads, processes, synchronization primitives, a
virtual filesystem, device drivers, an interactive shell, optional WiFi support, and
optional Bluetooth scanning support.

**Key constraints:**
- No MPU — there is no hardware memory isolation between processes.
- No SVC instruction — syscalls are direct C function calls (`syscall_dispatch`).
- Full SMP scheduling — both RP2040/RP2350 cores run the preemptive scheduler
  concurrently. Each core has its own SysTick, PendSV, and `current_tcb` slot.
  Core 1 also registers as a multicore lockout victim so the filesystem's flash writes
  (`flash_safe_execute()`) can safely pause it during flash erase/program.
  Ready queues, the heap and the thread and process tables each have a dedicated hardware
  spinlock; mutexes, semaphores, event flags and message queues keep their lock in RAM
  and share two hardware locks to change it; VFS and filesystem operations are serialised by mutexes.
  See [locking.md](locking.md).
- On RP2350 (Cortex-M33) the hardware FPU is present. picoOS saves/restores
  `EXC_RETURN` per-thread in `tcb_t.exc_return` so the correct exception frame size
  (basic 8-word or extended 26-word FP frame) is used on every context switch, and
  `s16`–`s31` for a thread that has used the FPU. Any thread may use floats. Being
  switched out then takes 200 bytes of its stack instead of 64. The compiler may use
  FPU registers in code without floats too, so allow for this on every RP2350 stack.

### Which functions to use

| You are writing | Use |
|-----------------|-----|
| An app (`src/apps/`, or a project's own apps) | Sections 2 to 9. Apps never call the Pico SDK, lwIP or the CYW43 driver, and do not include `arch.h` |
| A kernel module or driver | The same, plus [section 11](#11-kernel-internal-functions) |

**Thread or callback.** Most functions may sleep, so call them only from a thread. Two
kinds of code are not on a thread: `wifi_mcast_*` receive callbacks (an interrupt on
core 0) and your own interrupt handlers. From there, call only functions that never wait:
`mqueue_try_send`, `mqueue_try_recv`, `ksemaphore_signal`, `event_flags_set`,
`event_flags_clear`, and `dev_ioctl()` on `DEV_TIMER`. Not `kmutex_trylock`: a mutex
belongs to a thread. The callbacks of `wifi_scan_start()` and `bt_scan_start()` run on an
ordinary thread and may call anything.

---

## 2. Application Model

Built-in apps are registered in `app_table[]`.  The type definition and extern declarations
live in `src/apps/app_table.h` (the stable ABI header).  In a standalone picoOS build,
`src/apps/demo.c` defines the table with the built-in demo apps.  When picoOS is used as a
submodule, the parent project provides its own `app_table[]` definition.
The shell `run <name> [arg]` command searches this table and spawns the matching entry as a
new process.  If a second word is supplied it is copied to a heap buffer and passed to the
entry function as `void *arg`; the app owns that allocation and must call `kfree(arg)` when
done with it.

### `app_entry_t`

```c
typedef struct {
    const char *name;          /* Name used with the 'run' shell command */
    void      (*entry)(void *); /* Thread entry function                  */
    uint8_t    priority;       /* Scheduling priority: 0 = highest        */
    uint32_t   stack_size;     /* Stack bytes; 0 = DEFAULT_STACK_SIZE (2 KB) */
} app_entry_t;
```

`stack_size` sets the stack of the thread the shell starts for the app (`run`,
`AUTORUN=`, `BUTTONx=`). Use 0 for the 2 KB default, or size it from the
high-water mark plus a margin. `threads` shows the high-water mark of live
threads (STACK column, used/size). `stacks` also covers threads that have
already exited, and the hardware test `hwtest/test_30_stacks.py` runs the
apps and suggests a size for each.
It is rounded up to a multiple of 8, and a value below `MIN_STACK_SIZE`
(256 B) makes the launch fail. Worker threads the app creates pass their own
size to `task_create_thread()`.

Kernel code can read the same records:

```c
// Deepest stack use per thread name, recorded by task_free_thread() as each
// thread is freed (STACK_STATS_MAX = 24 names).  Live threads are not
// included: use task_stack_used() on them.
int  task_stack_stats(stack_stat_t *out, int max, uint32_t *dropped);
void task_stack_stats_reset(void);
```

### Adding an app

**Step 1** — Write a thread entry function:

```c
void my_app(void *arg) {
    (void)arg;
    // app logic here
    sys_exit(0);
}
```

**Step 2** — Add an entry to `app_table[]`.  In a standalone build, edit `src/apps/demo.c`:

```c
const app_entry_t app_table[] = {
    { "producer", demo_producer, 4u, 1024u },
    { "consumer", demo_consumer, 4u, 1024u },
    { "sensor",   demo_sensor,   5u, 1024u },
    { "myapp",    my_app,        4u, 0u },  /* <-- add your entry (0 = 2 KB
                                             *     until you measure it) */
};
```

**Step 3** — Add the source file to `PICOOS_SOURCES` in `src/CMakeLists.txt` (inside
`if(PICOOS_INCLUDE_DEMO_APPS)`, or a board-feature block if the app needs WiFi or the
display), and declare the entry function in a header that `demo.c` includes.

**Step 4** (optional) — Launch it at boot with `AUTORUN=myapp` in `config.txt`, or bind
it to a Display Pack button. See [Launching Apps at Boot](#launching-apps-at-boot-configtxt).

A full walkthrough is in [application.md](application.md).

---

## 3. Process and Thread Management

### 3.1 Syscall Wrappers (recommended for apps)

Include: `src/kernel/syscall.h`

| Function | Signature | Description |
|----------|-----------|-------------|
| `sys_yield` | `void sys_yield(void)` | Give up the rest of the time slice. Threads of equal or higher priority run first; lower ones do not |
| `sys_sleep` | `void sys_sleep(uint32_t ms)` | Sleep for at least `ms` milliseconds |
| `sys_exit` | `void sys_exit(int code)` | End the calling **thread**. Does not return. Returning from the entry function does the same |
| `sys_getpid` | `int sys_getpid(void)` | Return the current process ID |
| `sys_gettid` | `int sys_gettid(void)` | Return the current thread ID |
| `sys_getcore` | `int sys_getcore(void)` | Return the core (0 or 1) the caller is running on now. The next call can differ unless the thread is pinned |

A process ends when its last thread does, so `sys_exit()` leaves the other threads of an
app running. Before a thread ends, release its mutexes and free its memory: neither is
done for it. (A *kill* does wait for mutexes, see 3.6.) Open files are closed once the
whole process is gone. The exit code goes into the PCB, which is freed with the last
thread, and there is no call to wait for a process: nobody can read its final code.

### 3.2 Spawning Processes and Threads

For apps running inside the OS (not from shell input), use the task API directly:

Include: `src/kernel/task.h`

```c
// Allocate a new PCB
pcb_t *proc = task_create_process("myapp", pid);

// Create a thread inside that process
tcb_t *t = task_create_thread(proc, "worker", my_entry, arg, priority, stack_size);
```

**`task_create_process`**

```c
pcb_t *task_create_process(const char *name, uint32_t pid);
```

Allocates a PCB from the static pool. Returns `NULL` if the pool is full
(`MAX_PROCESSES = 16`), if `pid` is 0, or if a live process already has `pid`.

**`task_alloc_pid`**

```c
uint32_t task_alloc_pid(pid_range_t range);
```

Returns the next PID in `range` that no live process uses, or 0 if the range is
full. It continues after the last PID it handed out and wraps at the top of the
range, so a freed PID is not reused straight away. Pass the result to
`task_create_process()`.

| PIDs | Used by |
|------|---------|
| 1 (`PID_KERNEL`) | kernel process: `idle`, `idle1`, `wifi-poll`, `btn-mon`, `netcon` |
| 2 (`PID_SHELL`) | shell process |
| 3–9 | reserved (kernel range, `PID_KERNEL_MIN`..`PID_KERNEL_MAX`) |
| 10–49 (`PID_RANGE_SPAWN`) | `SYS_SPAWN` |
| 50–99 (`PID_RANGE_AUTORUN`) | `config.txt` `AUTORUN=` |
| 100–199 (`PID_RANGE_RUN`) | shell `run` |
| 200–299 (`PID_RANGE_BUTTON`) | Display Pack `BUTTONx=` |

`killproc` refuses every PID in the kernel range (1–9), and `kill <tid>` /
`SYS_KILL` refuse any thread owned by one (`PID_IS_KERNEL(pid)`).

**`task_create_thread`**

```c
tcb_t *task_create_thread(pcb_t      *proc,
                           const char *name,
                           void      (*entry)(void *),
                           void       *arg,
                           uint8_t     priority,
                           uint32_t    stack_size);
```

Allocates a TCB and a stack from the kernel heap. Returns `NULL` if the thread pool
(`MAX_THREADS = 32`) or heap is exhausted, if `stack_size` is below `MIN_STACK_SIZE`
(256 B), or if `proc` has been killed. The new thread enters `THREAD_READY` and the
scheduler will pick it up. If `entry` returns, the thread ends.

| Parameter | Meaning |
|-----------|---------|
| `proc` | The process it belongs to. For your own: `task_find_process((uint32_t)sys_getpid())` |
| `name` | Copied; at most 15 characters are kept |
| `entry`, `arg` | `entry(arg)` is the thread's code. `arg` is not copied, so it must outlive the thread's use of it: not a local variable of a function that returns |
| `priority` | 0 (highest) to 7 |
| `stack_size` | Bytes, rounded up to a multiple of 8. 0 is **not** a default here (it is in `app_table[]`): pass `DEFAULT_STACK_SIZE` |

```c
tcb_t *task_create_thread_on(pcb_t *proc, const char *name, void (*entry)(void *), void *arg,
                              uint8_t priority, uint32_t stack_size, int8_t affinity,
                              uint32_t *tid_out);
```

The same, but the thread only ever runs on the core(s) in `affinity`
(`THREAD_AFFINITY_C0`, `_C1` or `_ANY`), from its first instruction. If `tid_out` is not
`NULL`, it receives the new thread's TID.

The new thread may run, and even exit, before either call returns. Its TCB can then
belong to another thread. Use the pointer only to check for `NULL`, unless you know
that the thread is still there. Take the TID from `tid_out`, not from the pointer.

To spawn via the syscall interface (e.g., from inside a running thread):

```c
// Spawn a new process with one thread: priority 4, 2 KB stack, any core.
// Returns its PID, or -1.
syscall_dispatch(SYS_SPAWN, (uint32_t)name, (uint32_t)entry, (uint32_t)arg, 0);

// Add a thread named "thread" to an existing process, with the same settings.
// Returns its TID, or -1.
syscall_dispatch(SYS_THREAD_CREATE, pid, (uint32_t)entry, (uint32_t)arg, 0);
```

### 3.3 Finding Threads and Processes

```c
tcb_t *task_find_thread(uint32_t tid);
pcb_t *task_find_process(uint32_t pid);

// Returns the kernel process (PID 1); useful for spawning background service threads
pcb_t *task_get_kernel_proc(void);
```

Returns `NULL` if not found.  The pointer is good only while that thread or process
lives, and nothing keeps it alive: its slot is reused when it ends.  It is always safe for
your own process.  For any other, use it at once, or remember the number and look it up
again.  PIDs are reused, so to remember a process keep its serial too:

```c
uint32_t serial = task_process_serial(pid);   // 0 = no live process has this PID
...
bool same = task_process_serial(pid) == serial;   // false once it has ended
```

**TIDs** count up from 1.  A thread's slot in the table is `tid % MAX_THREADS`, so
`task_find_thread()` looks at that one slot and checks that the TID stored there is the
one asked for.  A new thread gets the next TID whose slot is free.  So:

- Gaps in the numbers are normal: a TID is skipped while its slot is in use.
- Two live threads never have the same TID.
- An old TID finds nothing, even when its slot holds another thread.  It can come back
  only after the numbers have reached 2³¹ − 1 and started again at 1.
- `threads` lists by slot, so the TIDs are not always in order.

`task_get_kernel_proc()` is safe to call after
`task_create_process("kernel", 1u)` runs in `main.c`; kernel modules (e.g. the WiFi
poll thread) use it to create threads without needing a PCB pointer passed in.

### 3.4 Priority, Stack Sizes, and Thread Affinity

| Constant | Value | Use |
|----------|-------|-----|
| `DEFAULT_STACK_SIZE` | 2048 bytes | General-purpose threads |
| `DEEP_STACK_SIZE` | 3072 bytes | Threads with deep call chains |
| `IDLE_STACK_SIZE` | 512 bytes | Idle thread only |

Priority `0` is highest; `7` is lowest. Default for apps is `4`.

**Thread affinity** controls which core may schedule a thread.  Choose it when you
create the thread, with `task_create_thread_on()`.  A thread can also change its own,
which takes effect at its next switch:

```c
// Pin to Core 0 (USB, shell, filesystem-heavy work)
CURRENT_TCB->affinity = THREAD_AFFINITY_C0;

// Pin to Core 1 (compute workers, background tasks)
CURRENT_TCB->affinity = THREAD_AFFINITY_C1;

// Eligible on either core (default)
CURRENT_TCB->affinity = THREAD_AFFINITY_ANY;
```

`CURRENT_TCB` is the calling thread's own TCB.  It calls `task_current()`, which reads
it with interrupts off.  Never index `current_tcb[]` with `get_core_num()` yourself: a
thread moved to the other core between the two steps gets another thread's TCB.

| Constant | Value | Meaning |
|----------|-------|---------|
| `THREAD_AFFINITY_ANY` | -1 | Scheduled on either core (default) |
| `THREAD_AFFINITY_C0` | 0 | Core 0 only |
| `THREAD_AFFINITY_C1` | 1 | Core 1 only |

### 3.5 Thread States

```
THREAD_NEW → THREAD_READY → THREAD_RUNNING → THREAD_BLOCKED
                                           → THREAD_SLEEPING
                                           → THREAD_ZOMBIE
```

`THREAD_NEW` is the state of a free TCB. A thread is filled in and put on its ready
queue in one step under the scheduler lock, so it is `THREAD_READY` as soon as any
other thread, or a kill, can find it.

### 3.6 Killing Threads and Processes

```c
// Kill a single thread by TID (frees its stack and TCB).
// Returns -1 if not found or owned by a kernel-range process (PIDs 1–9).
syscall_dispatch(SYS_KILL, tid, 0, 0, 0);

// Same from kernel code, without the check for kernel-range processes.
// Returns false if there is no such thread.
bool task_kill_thread(uint32_t tid);

// Kill all threads in a process; the PCB is freed with its last thread.
// Returns false if there is no such process.
bool task_kill_process(uint32_t pid);
```

They take a TID or PID, not a pointer. A TCB or PCB is reused as soon as its
thread or process is gone, so a pointer could come to mean another one. A TID
does not (see 3.3), and the kill checks it under the scheduler lock.

A killed thread is freed only once nothing can still be using it:

| Thread is… | Freed |
|------------|-------|
| READY, SLEEPING | at once |
| BLOCKED on a mutex, semaphore, queue or event flags | at once: the kill unlinks it from the primitive's waiter list (under that list's lock) |
| running on the other core | when it next switches out (within one 10 ms time slice) |
| the caller | at its next yield — `SYS_KILL` and the shell yield for you |
| holding a `kmutex` (in any state above) | when it releases the last one: `kmutex_unlock()` ends the thread instead of returning. Until then it keeps running |

The `kmutex` rule comes first. Freeing a thread that holds a mutex would leave
the mutex locked for good, with the data it guards half-updated. If the mutex
is `fs_mutex` or the VFS lock, that hangs every file operation. The cost is
that a thread which never releases its mutex (deadlocked, or blocked forever
while holding it) cannot be killed. Each thread's `mutex_depth` counts the
mutexes it holds.

Open files belong to the process that opened them. Once that process is gone,
its files are closed for it: any fd it left open, even one being written, is
closed (and committed to flash) by the next `vfs_open()` from any thread, or
right away by `kill`, `killproc` and `SYS_KILL`.

`task_kill_process()` marks the process not alive at once, so a WiFi/BT
continuous scan it owned is reclaimed even while a thread is still waiting to
be freed.

### 3.7 Additional Task API

```c
// Walk every thread or process, as 'ps' and 'threads' do: idx runs from 0 to
// MAX_THREADS - 1 or MAX_PROCESSES - 1.  NULL = empty slot or bad index.
tcb_t *task_get_thread_slot(int idx);
pcb_t *task_get_process_slot(int idx);

// Deepest the thread's stack has ever been, in bytes
uint32_t task_stack_used(const tcb_t *t);

// Give back a process that task_create_process() made but whose first thread
// could not be created.  A process that has had threads frees itself.
void task_free_process(pcb_t *p);
```

Fields worth reading (never write them, except your own `affinity`):

| `tcb_t` | Meaning |
|---------|---------|
| `tid`, `pid`, `name` | The thread, its process, its name (15 characters) |
| `priority`, `affinity`, `state` | See 3.4 and 3.5 |
| `stack_size` | Bytes |
| `cpu_time_us` | CPU time used, counted in whole 1 ms ticks |

| `pcb_t` | Meaning |
|---------|---------|
| `pid`, `name`, `serial` | The process, its name, and a number no other process ever gets |
| `thread_count`, `alive` | Threads left; `false` once it was killed |

### 3.8 Boot Threads

At boot, these threads are created before `sched_start()`:

| TID | Priority | Core | Name | Purpose |
|-----|----------|------|------|---------|
| 1 | 7 | 0 | `idle` | Core 0 idle — runs when no other thread is eligible |
| 2 | 7 | 1 | `idle1` | Core 1 idle — pinned to Core 1 (`THREAD_AFFINITY_C1`) |
| 3 | 2 | any | `shell` | USB CDC interactive shell |

On pico_w / pico2_w builds `wifi_init()` runs first and creates `wifi-poll` (priority 6,
any core) as TID 1, so `idle`, `idle1` and `shell` become TIDs 2–4.

`MAX_THREADS = 32`, so **29 thread slots** are free at startup (28 on WiFi builds).
After the scheduler starts, the shell may add an AUTORUN app and, on display builds
with button bindings, a `btn-mon` thread (priority 3).

### 3.9 Scheduler Trace

A flight recorder of scheduling events, behind the shell `trace` command.
While recording, the scheduler copies each event into a ring of the last
`TRACE_EVENTS` (128) events, overwriting the oldest. Events are recorded in
PendSV, SysTick, `sched_unblock()` and `sched_kill()`, all under the scheduler
lock, and nothing is printed there; read the ring from a thread.

```c
void sched_trace_start(const char *filter);  // empty the ring, start recording;
                                             // filter = thread-name prefix (NULL/"" = all)
void sched_trace_pause(bool pause);          // stop / resume, keeping the ring
bool sched_trace_info(uint32_t *first, uint32_t *end, const char **filter);
                                             // kept events are [first, end); true while recording
bool sched_trace_get(uint32_t seq, trace_event_t *out);
                                             // false if overwritten or not yet recorded
```

| `trace_event_t.type` | Meaning | Fields |
|---|---|---|
| `TRACE_SWITCH` | core switched threads | `tid`/`name` outgoing, `to_tid`/`to_name` incoming, `state` = outgoing state (RUNNING: preempted or yielded; SLEEPING; BLOCKED; ZOMBIE: exited) |
| `TRACE_WAKE` | SysTick woke a sleeper | `tid`, `name` |
| `TRACE_UNBLOCK` | a sync primitive woke a waiter | `tid`, `name` |
| `TRACE_KILL` | a thread was killed | `tid`, `name`, `state` before the kill |

Every event also has `time_us` (low 32 bits of the µs timer) and `core`.
Names are copied (11 chars max) because a thread may exit before the ring is read.
The ring costs 5 KB of static RAM.

---

## 4. Synchronization Primitives

Include: `src/kernel/sync.h`

All blocking primitives (mutex, semaphore, event flags, message queue) are
SMP-safe: each contains an embedded `spinlock_t`, whose state is a word in RAM.
You can create as many of them as you like without using up hardware locks.
While the lock is held, interrupts are disabled on the local core only.
Waiters block in the scheduler; they do not spin. See [locking.md](locking.md).

**Initialise once.** Every object below must be initialised exactly once, before any
thread uses it, and must stay in memory as long as anyone may use it. Initialising it
again while a thread waits on it loses that thread for good. There is no destroy call.
There is also no wait with a timeout; poll with `kmutex_trylock` or `mqueue_try_recv`
and `sys_sleep` instead.

### 4.0 Spinlock

Low-level building block used internally by all higher-level primitives.  Most
application code should use a mutex or semaphore instead.

```c
spinlock_t s;
spinlock_init(&s);        // never fails

uint32_t saved = spinlock_irq_acquire(&s);
// ... critical section ...
spinlock_irq_release(&s, saved);
```

`spinlock_irq_acquire` disables IRQs and acquires the lock; the saved IRQ state
is returned and must be passed back to `spinlock_irq_release`.

You can create as many spinlocks as you like. The first few get one of the 8 claimable
hardware spinlocks each, and keep it for good; the others are a word in RAM and a little
slower. Different spinlocks may be held inside each other, if everybody takes them in the same
order. Taking one you already hold never returns.

**Prefer a `kmutex_t`.** While a spinlock is held, interrupts are off on this core and the
other core spins if it wants the lock too. Use one only to share a few words with the other
core or an interrupt handler, for a few microseconds, and never sleep or print meanwhile.

A core waits for a spinlock for as long as it takes.  In a `PICOOS_LOCK_DEBUG` build,
`lock_deadlock_panic()` reports who waits, where, and who holds the lock, and stops the
system, after `PICOOS_LOCK_TIMEOUT_MS` (default 5 000 ms).  That is for the primitives below
and for spinlocks without a hardware lock of their own.

### 4.1 Mutex (non-recursive)

```c
kmutex_t m;
kmutex_init(&m);

kmutex_lock(&m);   // blocks if already held
// critical section
kmutex_unlock(&m);

if (kmutex_trylock(&m)) {   // never blocks; false = already held
    kmutex_unlock(&m);
}
```

Blocked threads are woken in FIFO order, but a woken thread re-checks the lock, so a
thread arriving at that moment can take it first.  Locking a mutex you already hold
blocks forever.  Only the owner can unlock: for any other thread `kmutex_unlock` changes
nothing and returns `false`.  Use a mutex
only from threads, and never end a thread that holds one.

### 4.2 Semaphore (counting)

```c
ksemaphore_t s;
ksemaphore_init(&s, initial_count);

ksemaphore_wait(&s);    // P() — decrement; blocks if count reaches 0
ksemaphore_signal(&s);  // V() — increment; wakes a blocked waiter if any
```

`ksemaphore_wait` blocks while the count is 0; the count never goes below that.  There is
no upper limit.  `ksemaphore_signal` never waits.

### 4.3 Event Flags (32-bit bitmask)

```c
event_flags_t e;
event_flags_init(&e);

event_flags_set(&e, mask);               // set bits
event_flags_clear(&e, mask);             // clear bits

// Block until condition is met; returns flags value at wake time
uint32_t bits = event_flags_wait(&e, mask, wait_for_all);
//   wait_for_all = true  : ALL bits in mask must be set
//   wait_for_all = false : ANY bit in mask is sufficient
```

Waiting does **not** clear the flags, so the next wait returns at once until someone
calls `event_flags_clear`.  Clear a flag before you look at what it announces, not after,
or you can erase one that was set in between.  `event_flags_set` wakes every thread whose
condition is now met.

### 4.4 Message Queue (ring buffer)

Fixed depth (`MQ_MAX_MSG = 16`) and fixed message width (`MQ_MSG_SIZE = 64` bytes).
`msg_size` passed to `mqueue_init` must be ≤ `MQ_MSG_SIZE`.

```c
mqueue_t q;
mqueue_init(&q, sizeof(my_msg_t));  // msg_size ≤ 64

mqueue_send(&q, &msg);   // blocks if queue is full
mqueue_recv(&q, &buf);   // blocks if queue is empty

// Non-blocking variants — return false immediately rather than blocking
bool sent = mqueue_try_send(&q, &msg);   // false = queue was full
bool got  = mqueue_try_recv(&q, &buf);   // false = queue was empty
```

Every message is copied in and out, always `msg_size` bytes, so `msg` and `buf` must be at
least that big.  A larger `msg_size` is cut to 64 without an error.  An `mqueue_t` is about
1 KB whatever the message size: make it `static`, never a local variable.

---

## 5. I/O — Virtual File System (VFS)

Include: `src/kernel/vfs.h`

```c
int vfs_open(const char *path, int mode);
int vfs_read(int fd, uint8_t *buf, uint32_t n);
int vfs_write(int fd, const uint8_t *buf, uint32_t n);
int vfs_ioctl(int fd, uint32_t cmd, void *arg);
int vfs_close(int fd);
```

| Function | Returns |
|----------|---------|
| `vfs_open` | A descriptor `>= 0`, or -1 |
| `vfs_read` | Bytes read; 0 at the end of a file, or when a device has no data; -1 on error |
| `vfs_write` | Bytes written, which is fewer than `n` if the filesystem fills up; -1 on error, or if nothing could be written |
| `vfs_ioctl` | What the device returns (0, or negative); -1 if the fd is bad or is a file |
| `vfs_close` | 0, or -1 if the fd is bad or the data could not be written to flash |

Always check `vfs_write` **and** `vfs_close`.  There is no seek: each descriptor reads or
writes on from where it stopped, so close and open the file again to start over.  All these
calls take one lock for the whole system and may sleep.  `vfs_ioctl` releases it before it
calls the device, so a slow command does not hold up other files.

### Open Mode Flags (OR-able)

| Flag | Value | Meaning |
|------|-------|---------|
| `VFS_O_RDONLY` | 0x01 | Open for reading |
| `VFS_O_WRONLY` | 0x02 | Open for writing |
| `VFS_O_RDWR` | 0x03 | Open for reading and writing |
| `VFS_O_CREAT` | 0x04 | Create the file if it does not exist |
| `VFS_O_TRUNC` | 0x08 | Truncate to zero length on open. Only together with `WRONLY` or `RDWR` |
| `VFS_O_APPEND` | 0x10 | Start at the end of the file. Only together with `WRONLY` or `RDWR` |

`vfs_open` fails if the file does not exist (without `VFS_O_CREAT`), if the file table or
the descriptor table is full, if another file is open for writing, or if the name is bad.
Without `VFS_O_TRUNC` or `VFS_O_APPEND`, writing starts at the beginning and replaces
what is there, keeping the rest.
A filesystem name is 1 to 15 characters (`FS_NAME_MAX - 1`) after an optional
leading `/`; a longer or empty name fails instead of being stored cut short.
Written data reaches flash at `vfs_close`; until then other descriptors (and `ls`)
see the file as it was.  A descriptor left open on a file that is deleted or
formatted away fails every read and write until it is closed.
Maximum simultaneously open VFS descriptors: `VFS_MAX_OPEN = 16`, of which at most
`FS_MAX_OPEN_FDS = 8` can be filesystem files.  Only one file can be open for writing
at a time.

Each fd records the process that opened it. When that process exits or is
killed, its open fds are closed for it, so a dead app cannot keep the single
write buffer. `vfs_open()` does this first. Kernel code can also call it
directly:

```c
int vfs_reap_orphans(void);   // close fds whose owner process is gone; returns how many
```

### Device Paths

| Path | Device | Notes |
|------|--------|-------|
| `/dev/console` | USB CDC serial | Read what has been typed (never waits; 0 = nothing) and write text |
| `/dev/timer` | System timer | Read: the time in µs, 8 bytes (`uint64_t`). No write |
| `/dev/flash` | Raw flash | Can be opened, but not read or written |
| `/dev/gpio` | GPIO pins | Can be opened, but not read or written |
| `/dev/display` | ST7789 framebuffer | Write RGB332 pixels, row by row; each open starts again at the top left. No read. Requires `PICOOS_DISPLAY_ENABLE` |
| `/dev/led` | RGB LED | Write 3 bytes, R G B. Opening and closing it turn the LED off. Requires `PICOOS_LED_ENABLE` |
| `/dev/network` | WiFi | ioctls only (section 6.5). Requires `PICOOS_WIFI_ENABLE` |
| `/dev/bluetooth` | Bluetooth | ioctls only (section 6.6). Requires `PICOOS_BT_ENABLE` |

A project can add its own: see [Devices of your own](#devices-of-your-own).

The open mode is ignored for devices.  `vfs_ioctl()` sends a device a command, like
`dev_ioctl()` (section 6).  All other paths are forwarded to the filesystem layer.

---

## 6. Devices

Include: `src/kernel/dev.h`

Devices can be accessed directly via `dev_ioctl()` without going through VFS:

```c
int  dev_ioctl(dev_id_t id, uint32_t cmd, void *arg);   // 0, or -1
int  dev_open(dev_id_t id);                              // 0, or -1
int  dev_read(dev_id_t id, uint8_t *buf, uint32_t len);          // as vfs_read
int  dev_write(dev_id_t id, const uint8_t *buf, uint32_t len);   // as vfs_write
void dev_close(dev_id_t id);
```

`id` is `DEV_CONSOLE`, `DEV_TIMER`, `DEV_FLASH`, `DEV_GPIO`, `DEV_DISPLAY`, `DEV_LED`,
`DEV_NETWORK` or `DEV_BLUETOOTH`.  The last four exist only in builds with that hardware, so
test `#ifdef PICOOS_DISPLAY_ENABLE`, `PICOOS_LED_ENABLE`, `PICOOS_WIFI_ENABLE` or
`PICOOS_BT_ENABLE`.  An unknown command, or a `NULL` argument
where one is needed, returns -1.  Only the LED needs `dev_open()` before its ioctls.
The console, network and bluetooth devices have their own locks.  If two threads use the
same one of the others, they must take turns with a mutex of their own.

### Devices of your own

```c
int dev_register(const device_t *dev);                // a device ID, or -1
int vfs_mount_dev(const char *path, dev_id_t id);     // 0, or -1
```

A project can add up to `DEV_MAX_PROJECT` (4) devices.  Fill in a `device_t` with a name
and the operations the device has; one left `NULL` returns -1 to the caller.  Register it
from `picoos_project_init()`:

```c
static int  my_open(void) { return 0; }
static int  my_read(uint8_t *buf, uint32_t len);
static const device_t my_dev = { .name = "my", .open = my_open, .read = my_read };

int id = dev_register(&my_dev);
if (id >= 0) { vfs_mount_dev("/dev/my", (dev_id_t)id); }
```

- Number your ioctls from `IOCTL_PROJECT_BASE` (0x8000) up.
- `vfs_read()` and `vfs_write()` hold the lock of the whole VFS while your driver runs, so
  they must not wait for data.  An ioctl may.
- A driver is not told which descriptor a call came through.
- There is no way to remove a device again.

### 6.1 Timer

```c
uint32_t ticks;
dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_TICK, &ticks);  // scheduler tick count

uint64_t us;
dev_ioctl(DEV_TIMER, IOCTL_TIMER_GET_US, &us);       // absolute time in µs
```

| Command | Arg type | Description |
|---------|----------|-------------|
| `IOCTL_TIMER_GET_TICK` (0x0100) | `uint32_t *` | Milliseconds since the scheduler started. Wraps after 49 days |
| `IOCTL_TIMER_GET_US` (0x0101) | `uint64_t *` | Microseconds since reset |

### 6.2 GPIO

Every GPIO ioctl takes a **pointer to a `uint32_t` word**.  The pin number goes in
bits [7:0] and the value or direction in bit 16.  (Passing the encoded value itself,
cast to a pointer, makes the driver read from a bogus address.)

```c
uint32_t w;

// Set pin 22 as output
w = 22u | (1u << 16);
dev_ioctl(DEV_GPIO, IOCTL_GPIO_SET_DIR, &w);

// Drive pin 22 high, then low
w = 22u | (1u << 16);
dev_ioctl(DEV_GPIO, IOCTL_GPIO_SET_VAL, &w);
w = 22u;
dev_ioctl(DEV_GPIO, IOCTL_GPIO_SET_VAL, &w);

// Read pin 15: put the pin number in the word; it is replaced by 0 or 1
w = 15u;
dev_ioctl(DEV_GPIO, IOCTL_GPIO_GET_VAL, &w);
```

| Command | Arg (`uint32_t *` to) | Description |
|---------|-------------|-------------|
| `IOCTL_GPIO_SET_DIR` (0x0200) | `pin \| (dir << 16)` — dir: 1=output, 0=input | Set GPIO direction |
| `IOCTL_GPIO_SET_VAL` (0x0201) | `pin \| (val << 16)` — val: 1=high, 0=low | Set GPIO output level |
| `IOCTL_GPIO_GET_VAL` (0x0202) | `pin` in; 0 or 1 out | Read GPIO pin level |

A pin needs no set-up. If nothing has used it since reset, the first ioctl makes it
a GPIO input with its output value low. To start an output high, set the value before
the direction.

Each ioctl returns 0, or -1 if:

- the argument is `NULL`, or the chip has no such pin;
- it would **change** a pin that a peripheral uses (PWM, SPI, I2C and so on);
- it would **change** a pin that belongs to the system on this build:

| Pins | On |
|------|----|
| 12–20 (buttons, SPI, backlight) | display builds |
| 6, 7, 8 (RGB LED) | builds with the LED driver |
| 23, 24, 25, 29 (radio) | W boards |

Reading any pin is allowed, so an app can read a Display Pack button.
`vfs_read`/`vfs_write` on `/dev/gpio` are not implemented yet.

### 6.3 Display (requires `PICOOS_DISPLAY_ENABLE`)

Include: `src/kernel/dev.h` for the commands and arg structs, and `src/drivers/display.h`
for colours, the panel size and pin numbers.

Panel dimensions depend on the compile-time flag:
- Default (`PICOOS_DISPLAY_PACK2` not set): ST7789 **240×135**, ~32 KB framebuffer
- `PICOOS_DISPLAY_PACK2=ON`: ST7789V **320×240**, ~75 KB framebuffer

Both use RGB332 framebuffer (1 byte/pixel), expanded to RGB565 on SPI flush.

```c
// Clear the framebuffer
dev_ioctl(DEV_DISPLAY, IOCTL_DISP_CLEAR, NULL);

// Draw text
disp_text_arg_t t = {
    .x = 10, .y = 10,
    .color = COLOR_WHITE, .bg = COLOR_BLACK,
    .scale = 1,
    .str = "Hello picoOS"
};
dev_ioctl(DEV_DISPLAY, IOCTL_DISP_DRAW_TEXT, &t);

// Flush dirty rows to the panel (only changed rows are sent)
dev_ioctl(DEV_DISPLAY, IOCTL_DISP_FLUSH, NULL);

// Read buttons
uint8_t btns;
dev_ioctl(DEV_DISPLAY, IOCTL_DISP_GET_BTNS, &btns);
if (btns & DISP_BTN_A) { /* A pressed */ }
if (btns & DISP_BTN_B) { /* B pressed */ }
if (btns & DISP_BTN_X) { /* X pressed */ }
if (btns & DISP_BTN_Y) { /* Y pressed */ }
```

**Color:** `RGB332(r, g, b)` macro packs 8-bit r, g, b into one byte (top bits only).

| Predefined color | Value |
|-----------------|-------|
| `COLOR_BLACK` | `RGB332(0, 0, 0)` |
| `COLOR_WHITE` | `RGB332(255, 255, 255)` |
| `COLOR_RED` | `RGB332(255, 0, 0)` |
| `COLOR_GREEN` | `RGB332(0, 255, 0)` |
| `COLOR_BLUE` | `RGB332(0, 0, 255)` |
| `COLOR_YELLOW` | `RGB332(255, 255, 0)` |
| `COLOR_CYAN` | `RGB332(0, 255, 255)` |
| `COLOR_MAGENTA` | `RGB332(255, 0, 255)` |

**Display ioctl table:**

| Command | Code | Arg type | Description |
|---------|------|----------|-------------|
| `IOCTL_DISP_CLEAR` | 0x0300 | `NULL` | Fill framebuffer with background color |
| `IOCTL_DISP_FLUSH` | 0x0301 | `NULL` | Push dirty rows to panel via SPI |
| `IOCTL_DISP_SET_BG` | 0x0302 | `uint8_t *` | Set background color (RGB332) |
| `IOCTL_DISP_DRAW_PIXEL` | 0x0303 | `disp_pixel_arg_t *` | Draw a single pixel |
| `IOCTL_DISP_DRAW_LINE` | 0x0304 | `disp_line_arg_t *` | Draw a line |
| `IOCTL_DISP_DRAW_RECT` | 0x0305 | `disp_rect_arg_t *` | Draw a rectangle |
| `IOCTL_DISP_DRAW_TEXT` | 0x0306 | `disp_text_arg_t *` | Draw a text string |
| `IOCTL_DISP_SET_BL` | 0x0307 | `uint8_t *` | Set backlight brightness (0–255) |
| `IOCTL_DISP_GET_BTNS` | 0x0308 | `uint8_t *` | Read button bitmask |
| `IOCTL_DISP_GET_DIMS` | 0x0309 | `disp_dims_arg_t *` | Read panel dimensions |

**Button bitmask bits:**

| Bit | Constant | GPIO |
|-----|----------|------|
| 0 | `DISP_BTN_A` | 12 |
| 1 | `DISP_BTN_B` | 13 |
| 2 | `DISP_BTN_X` | 14 |
| 3 | `DISP_BTN_Y` | 15 |

**Drawing rules**

- (0, 0) is the top left. Drawing changes only the framebuffer: call
  `IOCTL_DISP_FLUSH` to show it. A flush sends all rows between the first and the last
  one that changed.
- Pixels outside the panel are skipped.
- Text uses an 8×8 font, `scale` 1 to 4 (0 counts as 1). The background colour `bg` is
  always drawn. Text wraps at the right edge and at `\n`, back to the starting `x`, and stops
  at the bottom. Characters outside ASCII 0x20–0x7E show as `?`.
- A rectangle covers `w` × `h` pixels from its top left corner; `filled` 0 draws only the
  outline.
- The panel is started at boot, so no `dev_open()` is needed. There is no lock: let one
  thread do the drawing.

**Arg structs** (from `src/kernel/dev.h`):

```c
typedef struct { uint16_t x, y; uint8_t color, _pad;                        } disp_pixel_arg_t;
typedef struct { uint16_t x0,y0,x1,y1; uint8_t color, _pad;                } disp_line_arg_t;
typedef struct { uint16_t x,y,w,h; uint8_t color,filled,_pad1,_pad2;       } disp_rect_arg_t;
typedef struct { uint16_t x,y; uint8_t color,bg,scale,_pad; const char *str; } disp_text_arg_t;
typedef struct { uint16_t width, height;                                     } disp_dims_arg_t;
```

### 6.4 LED (requires `PICOOS_LED_ENABLE`)

```c
dev_open(DEV_LED);             // sets up the pins, LED off.  Needed once, first

// Set LED color (packed 0x00RRGGBB)
uint32_t color = 0x00FF0000u;  // red
dev_ioctl(DEV_LED, IOCTL_LED_SET_RGB, &color);

// Turn off
dev_ioctl(DEV_LED, IOCTL_LED_OFF, NULL);
```

| Command | Code | Arg type | Description |
|---------|------|----------|-------------|
| `IOCTL_LED_SET_RGB` | 0x0400 | `uint32_t *` packed as `0x00RRGGBB` | Set LED color |
| `IOCTL_LED_OFF` | 0x0401 | ignored | Turn LED off |

`dev_close(DEV_LED)` turns the LED off and lets go of its PWM; open it again to use it.

### 6.5 WiFi (requires `PICOOS_WIFI_ENABLE` — pico_w / pico2_w builds only)

Include: `src/kernel/wifi.h`

`wifi_init()` is called automatically by `main.c` when `PICOOS_WIFI_ENABLE` is defined.
It initialises the CYW43 radio in STA mode, spawns the `wifi-poll` thread (priority 6),
and registers the `wifi` shell command.  Applications can query and control WiFi state
directly via the API below.

```c
// Query current state
wifi_state_t s = wifi_get_state();
// Returns: WIFI_STATE_DOWN, WIFI_STATE_SCANNING, WIFI_STATE_CONNECTING,
//          WIFI_STATE_UP, or WIFI_STATE_ERROR

// Start a background scan.  Returns 0, WIFI_ERR_BUSY if a scan is already
// running (the running scan and its results are left alone), or a CYW43 error.
wifi_scan();
while (!wifi_scan_is_done()) { sys_sleep(50); }

// Copy the results out.  Safe while a scan is still running; returns the
// number copied (0..max) or WIFI_ERR_ARG.  Keep the buffer static — 16
// entries is 832 bytes, 40% of a default thread stack.
static wifi_scan_result_t nets[WIFI_MAX_SCAN_RESULTS];
int n = wifi_copy_scan_results(nets, WIFI_MAX_SCAN_RESULTS);

// Connect to an AP and get an address by DHCP.  Blocks until that is done or has
// failed: up to 3 tries of 10 s, so about 30 s.  0, or a negative code.  WPA2 only.
int rc = wifi_connect("MyNetwork", "password");

// Connect to an open AP
int rc = wifi_connect("OpenNetwork", "");

// A name that is not 1 to WIFI_SSID_MAX (32) characters: WIFI_ERR_ARG

// The board's address as text, "0.0.0.0" without one.  The string is in one
// static buffer that the next call, from any thread, overwrites.
const char *ip = wifi_get_ip_str();

// Disconnect.  Always returns 0
wifi_disconnect();

// STA MAC address
uint8_t mac[6];
wifi_get_mac(mac);                               // 0 on success
```

**`wifi_state_t`:**

| Value | Meaning |
|-------|---------|
| `WIFI_STATE_DOWN` | Radio on, not connected. Also after a working link drops: nothing reconnects by itself |
| `WIFI_STATE_SCANNING` | One-shot scan in progress, with no link. A scan while connected or connecting leaves those states as they are |
| `WIFI_STATE_CONNECTING` | Association attempt in progress |
| `WIFI_STATE_UP` | Associated and link is up |
| `WIFI_STATE_ERROR` | The last `wifi_connect()` failed. The next `wifi_scan()` sets it back to `DOWN` |

**Shell command:**

```
wifi status                      — print current state
wifi scan                        — scan and list visible APs (SSID, RSSI, channel, auth)
wifi watch [n]                   — continuous scan: print n windows (default 5), then stop
wifi connect <ssid> [password]   — connect to an AP
wifi disconnect                  — drop the current connection
wifi ap [<ssid> <password> [ch]] — the board's own network and the shell on it (below)
wifi ap leases                   — the DHCP server's table: address, MAC, age, joined/left
wifi ap off                      — stop both
```

**`wifi_scan_result_t`** (from `src/kernel/wifi.h`):

```c
typedef struct {
    char    ssid[33];
    uint8_t bssid[6];
    int16_t rssi;
    uint8_t channel;
    uint8_t  auth_mode;   // WIFI_AUTH_* bits; 0 = open
    int8_t   noise;       // dBm, 0 = unknown
    int8_t   snr;         // dB,  0 = unknown
    uint16_t beacon_tu;   // beacon interval in TU (1.024 ms)
    uint16_t capability;  // 802.11 capability field
    uint8_t  max_rate;    // highest legacy rate, in 500 kb/s units
    uint8_t  phy;         // WIFI_PHY_* bits
} wifi_scan_result_t;     // 52 bytes
```

| `auth_mode` bit | Meaning | `phy` bit | Meaning |
|---|---|---|---|
| `WIFI_AUTH_WEP` (1) | Privacy bit; also set by WPA and WPA2 networks | `WIFI_PHY_OFDM` (1) | 802.11g rates |
| `WIFI_AUTH_WPA` (2) | WPA | `WIFI_PHY_HT` (2) | 802.11n |
| `WIFI_AUTH_RSN` (4) | WPA2 or WPA3 | `WIFI_PHY_HT40` (4) | 40 MHz channel allowed |

An empty `ssid` is a hidden network. These are not the `CYW43_AUTH_*` values of the driver.

Up to `WIFI_MAX_SCAN_RESULTS` (16) results are stored internally, one per BSSID: repeat reports of the same BSS during a scan keep its strongest RSSI instead of using another slot.

**Where the radio code runs.**  picoOS links `pico_cyw43_arch_lwip_threadsafe_background`,
so CYW43, lwIP and BTstack work runs in the SDK async context: a low-priority IRQ on
core 0, the core that called `wifi_init()`.  `cyw43_arch_poll()` does nothing in this
mode.  The `wifi-poll` thread only watches for the end of a scan and for link drops.
Scan results, multicast receive callbacks and BT events are all delivered from that IRQ.

**Scan results are copied out.**  The kernel buffer is filled from the IRQ while a scan
runs, so read it only with `wifi_copy_scan_results()`, which copies under the async
context lock.  `wifi_get_scan_results(&ptr, &count)` still exists but is deprecated: it
returns the live buffer with no lock, so entries can be torn mid-scan (see
`docs/imperfections.md` §10).

**Continuous scanning (list swap).**  For an app that monitors the air rather than
taking one snapshot, `wifi_scan_start()` keeps the radio scanning back to back and hands
the app one list per *window* — one scan pass, at most `WIFI_WINDOW_MAX_MS` (1000 ms).
Firmware dwell times are shortened while it runs (25 ms active, 60 ms passive per
channel), so a pass normally takes well under a second.  The list holds every network
heard in that window, one entry per BSSID with its strongest RSSI; a network that has gone
quiet simply drops out of the next list.

The handover is a buffer swap, not a copy: the kernel keeps three lists (being filled,
ready, held by the app — see `src/kernel/scanbuf.h`).  The list `wifi_scan_wait()`
returns is the app's until its next `wifi_scan_wait()`, so it can be read and processed
with no lock while the radio fills another one.  If the app falls behind, the newest
window replaces the unread one and `dropped` counts it.

```c
// Pull model: your own worker thread does the processing.
static void scan_worker(void *arg)
{
    if (wifi_scan_start(NULL, NULL) != 0) return;      // WIFI_ERR_BUSY if in use
    const wifi_scan_list_t *l;
    while (wifi_scan_wait(&l) == 0) {                   // blocks until next window
        for (int i = 0; i < l->count; i++)
            process(&l->items[i]);                      // merge, graph, ...
    }
    // WIFI_ERR_STOPPED: someone called wifi_scan_stop()
}

// Callback model: the kernel creates a "wifi-listen" thread in your process,
// at your priority, and calls on_window() once per window from it.
static void on_window(const wifi_scan_list_t *l, void *ctx) { /* may block */ }
wifi_scan_start(on_window, NULL);
...
wifi_scan_stop();
```

```c
typedef struct {
    uint32_t           seq;        // window number, 1, 2, 3, ...
    uint32_t           dropped;    // total windows lost to a slow reader
    uint32_t           window_ms;  // how long this window lasted
    int                count;      // valid entries in items[]
    wifi_scan_result_t items[WIFI_MAX_SCAN_RESULTS];
} wifi_scan_list_t;
```

| Function | Returns |
|----------|---------|
| `wifi_scan_start(cb, ctx)` | `0`, `WIFI_ERR_BUSY` (scan or subscriber active), `WIFI_ERR_NOMEM` (no listener thread), or a CYW43 error |
| `wifi_scan_wait(&list)` | `0`, `WIFI_ERR_STOPPED`, or `WIFI_ERR_ARG` |
| `wifi_scan_stop()` | — (safe when not running) |
| `wifi_scan_running()` | `true` while continuous mode is on |

One subscriber at a time.  Continuous mode and one-shot `wifi_scan()` refuse each other
with `WIFI_ERR_BUSY`.  If the subscriber's process exits, the `wifi-poll` thread stops
the scan by itself.  Scanning while connected works but takes airtime from traffic.

**The board's own network (access point).**  Only in builds with
`PICOOS_WIFI_AP_ENABLE`, which the CMake option `PICOOS_WIFI_AP` controls: by default all
WiFi boards except Pico W + Display Pack 2.  Code that must build without it tests
`#ifdef PICOOS_WIFI_AP_ENABLE`.  `wifi_ap_start()` makes a WPA2 network that
computers join directly, with no router.  The board is at `WIFI_AP_IP_STR`
(192.168.77.1) and gives out addresses with a small DHCP server (`kernel/dhcpd.c`).  It
sends no gateway or DNS server, so a computer that is also wired keeps its internet.
There are 8 addresses (.10 to .17).  When all are taken, a new computer gets the one of a
computer that has left the network, never of one still joined; if every holder is still
there, it gets none.  An address a computer declines, because something else answers on it,
is set aside and offered again only when no other is left.

| Function | Returns |
|----------|---------|
| `wifi_ap_start(ssid, password, channel)` | `0`, `WIFI_ERR_ARG`, `WIFI_ERR_NOMEM` or `WIFI_ERR_BIND`. Password 8-63 characters, channel 1-11 |
| `wifi_ap_stop()` | — (safe when not running) |
| `wifi_ap_is_up()` | `true` while it is on |
| `wifi_ap_clients()` | Number of computers joined |
| `wifi_ap_get_leases(out[WIFI_AP_LEASES])` | Copies the DHCP server's 8 leases into `wifi_ap_lease_t`s (`ip_last`, `used`, `declined`, `mac`, `joined`: `WIFI_LEASE_JOINED`/`_LEFT`/`_UNKNOWN`, `age` in DHCP requests since its last one). Returns 8, or 0 if the access point is off |

Starting it while it is up replaces the network and drops whoever had joined. The radio
has one channel, so using `wifi_connect()` at the same time can move or disturb it.

**The shell over WiFi** (`kernel/netcon.h`, same option).  `netcon_start()` listens on TCP port 7777 of
that network, and `netcon_stop()` ends it.  It is a second console beside USB: output goes
to both, and both can type.  There is no log-in, so the network's password is the only
protection.  One computer can connect at a time.  Printing never waits for the network: if
the 4 KB buffer fills, output is dropped and `[some output was lost]` is sent.  A computer
that vanishes is dropped after about 15 s.  When a connection starts or ends, the shell
drops a line it was reading (from USB too, and in `fs write`, which ends there and keeps
the lines so far), and a new computer never receives input the one before it sent and the
shell had not read.  `netcon_session()` gives a number that changes at each such moment.
The first `netcon_start()` takes 8 KB of kernel heap for its buffers, plus a thread's
stack, and keeps them.

| Function | Returns |
|----------|---------|
| `netcon_start()` | `0`, `WIFI_ERR_ARG` (the network is not up), `WIFI_ERR_NOMEM` or `WIFI_ERR_BIND` |
| `netcon_stop()` | — Call it before `wifi_ap_stop()` |
| `netcon_connected()` | `true` while a computer is connected |
| `netcon_session()` | A number that changes each time a connection starts or ends |

From the shell, `wifi ap <ssid> <password> [channel]` starts both and `wifi ap off` stops
them.  `wifi ap leases` shows which computer has which address and whether the radio still
lists it as joined.  On the computer, join the network and run
`python3 tools/console.py --host 192.168.77.1`.  It probes an idle connection with TCP
keepalive, so it notices a board that was reset or switched off within about 15 s and
connects again.

**Multicast UDP** — a socket-style wrapper so applications never call lwIP or the
CYW43 driver directly.  The link must be up before `wifi_mcast_open()`.

```c
static void on_rx(const char *data, uint16_t len, const char *src_ip, void *ctx)
{
    // Runs in the CYW43 async context (IRQ on core 0): copy the data out and
    // return quickly.  Never block or sleep here.
    // data[len] == '\0'; payloads over WIFI_MCAST_MAX_PAYLOAD (128) are truncated.
}

int sock = wifi_mcast_open("239.255.0.1", 4210, on_rx, NULL);  // handle >= 0
if (sock >= 0) {
    wifi_mcast_send(sock, "hello", 5);                         // 0 on success
    wifi_mcast_close(sock);
}
```

| Function | Returns |
|----------|---------|
| `wifi_mcast_open(group, port, cb, ctx)` | Socket handle `>= 0`, or a `WIFI_ERR_*` code |
| `wifi_mcast_send(sock, data, len)` | `0`, or a `WIFI_ERR_*` code |
| `wifi_mcast_close(sock)` | — (invalid handles are ignored) |

A datagram that arrives in fragments is put together if it is no larger than about
5.9 KB (4 fragments). Larger ones are dropped.

| Error | Value | Meaning |
|-------|-------|---------|
| `WIFI_ERR_ARG` | -1 | Bad argument or handle, or link not up |
| `WIFI_ERR_NOSOCK` | -2 | All `WIFI_MCAST_MAX_SOCKETS` (2) in use |
| `WIFI_ERR_NOMEM` | -3 | Out of memory: lwIP, or no room for a new thread |
| `WIFI_ERR_BIND` | -4 | Port already bound |
| `WIFI_ERR_JOIN` | -5 | IGMP join failed |
| `WIFI_ERR_SEND` | -6 | lwIP could not send the datagram |
| `WIFI_ERR_BUSY` | -7 | `wifi_scan()` / `wifi_scan_start()`: a scan is already running |
| `WIFI_ERR_STOPPED` | -8 | `wifi_scan_wait()`: continuous scanning is not running |

The driver's own error codes are negative too, and overlap with these.  `wifi_scan()`,
`wifi_scan_start()` and `wifi_connect()` can return either, so test for `0` first and treat
the rest as a hint.  `wifi_connect()` returns -1 both for a bad name and when every try
failed.

Sockets are not owned by a process.  An app that may be killed should keep its handle
in a `static int` initialised to `-1` and close it on its next start.

**Calling lwIP or the CYW43 driver directly.**  Wrap every lwIP call (`udp_*`,
`pbuf_*`, `igmp_*`, `netif`) and every CYW43 call (`cyw43_wifi_*`, `cyw43_ioctl`, ...)
made from a thread in `wifi_lwip_begin()` / `wifi_lwip_end()`.  Do not use
`cyw43_arch_lwip_begin()` / `cyw43_arch_lwip_end()` on their own: that lock is owned
by a *core*, so two threads on the same core both get in, and two threads talking to
the chip at once wedge it.  `wifi_lwip_begin()` takes a picoOS mutex first, then the
core lock, and keeps the caller on core 0 until `wifi_lwip_end()`.  It is not recursive, and must not be called from IRQ context or from
lwIP/CYW43 callbacks, which already run under the lock.

| Function | Returns |
|----------|---------|
| `wifi_lwip_begin()` | — (blocks until no other thread is inside) |
| `wifi_lwip_end()` | — (may run pending driver work, including receive callbacks) |

### 6.6 Bluetooth (requires `PICOOS_BT_ENABLE` — pico_w / pico2_w builds only)

Include: `src/kernel/bluetooth.h`

`bt_init()` is called automatically by `main.c` after `wifi_init()` when `PICOOS_BT_ENABLE`
is defined.  It hooks BTstack into the CYW43 async context already created by `wifi_init()`
and powers on the BT radio asynchronously.  No separate thread is created: BTstack
events are delivered from the same async-context IRQ as WiFi (see §6.5).

```c
// Query current state
bt_state_t s = bt_get_state();
// Returns: BT_STATE_OFF, BT_STATE_IDLE, BT_STATE_SCANNING, or BT_STATE_ERROR

// Start a simultaneous Classic inquiry (~6.4 s) + BLE active scan.  Takes up to 8 s
// longer if Classic devices still have to be asked for their names.
// Returns 0, or -1 if the radio is off, a scan (of either kind) is running or a
// driver has claimed the radio.
bt_scan();

// Poll for completion (or sleep-loop as shown in cmd_bt)
while (!bt_scan_is_done()) { sys_sleep(100); }

// Copy the results out (safe while a scan is still running).  Returns the
// number copied (0..max) or -1 on a bad argument.  BLE results keep arriving
// after bt_scan_is_done(), and Classic names fill in as name requests return,
// so copy again for the latest view.  Keep the buffer static: 20 entries is
// 2400 bytes, more than a default stack.
static bt_scan_result_t results[BT_MAX_SCAN_RESULTS];
int count = bt_copy_scan_results(results, BT_MAX_SCAN_RESULTS);
for (int i = 0; i < count; i++) {
    const bt_scan_result_t *r = &results[i];
    // r->addr[6]          — device address, last byte first: print addr[5] .. addr[0]
    // r->name             — device name (empty string if unavailable)
    // r->rssi             — signal strength in dBm
    // r->type             — BT_DEVTYPE_CLASSIC or BT_DEVTYPE_BLE
    // r->dev_class        — bt_devclass_t (see table below)
    // r->class_of_device  — raw 24-bit CoD (Classic only; 0 for BLE)
}
```

**`bt_state_t`:**

| Value | Meaning |
|-------|---------|
| `BT_STATE_OFF` | BT radio not yet powered on |
| `BT_STATE_IDLE` | Radio up, no active scan |
| `BT_STATE_SCANNING` | Classic inquiry + BLE scan in progress |
| `BT_STATE_ERROR` | Initialization failed |

**`bt_devclass_t`** — derived from the Classic Bluetooth Class of Device major class field:

| Value | String (`bt_devclass_str()`) | CoD major class |
|-------|------------------------------|----------------|
| `BT_CLASS_UNKNOWN` | `"unknown"` | BLE devices; or CoD = 0 |
| `BT_CLASS_COMPUTER` | `"computer"` | 0x01 |
| `BT_CLASS_PHONE` | `"phone"` | 0x02 |
| `BT_CLASS_NETWORK` | `"network"` | 0x03 |
| `BT_CLASS_AUDIO` | `"audio"` | 0x04 |
| `BT_CLASS_PERIPHERAL` | `"peripheral"` | 0x05 (mouse, keyboard, etc.) |
| `BT_CLASS_IMAGING` | `"imaging"` | 0x06 (printer, scanner, camera) |
| `BT_CLASS_WEARABLE` | `"wearable"` | 0x07 |
| `BT_CLASS_TOY` | `"toy"` | 0x08 |
| `BT_CLASS_HEALTH` | `"health"` | 0x09 |
| `BT_CLASS_OTHER` | `"other"` | All other major classes |

**Shell command:**

```
bt status     — print current state (off / idle / scanning / error)
bt scan       — run a combined Classic + BLE scan (7 to 15 s) and print a device table
bt watch [n]  — continuous scan: print n 1-second windows (default 5), then stop
bt on | off   — turn Bluetooth on or off (it is on after every start)
```

**`bt_scan_result_t`** (from `src/kernel/bluetooth.h`):

```c
typedef struct {
    uint8_t       addr[BT_ADDR_LEN]; /* 6 bytes, last first: addr[5] is printed first */
    char          name[BT_NAME_LEN]; /* 32 bytes; empty string if not available */
    int8_t        rssi;              /* dBm, BT_RSSI_UNKNOWN (-127) if absent */
    bt_devtype_t  type;              /* BT_DEVTYPE_CLASSIC or BT_DEVTYPE_BLE */
    bt_devclass_t dev_class;         /* major device class */
    uint32_t      class_of_device;   /* raw 24-bit CoD (0 for BLE) */
    int8_t        tx_power;          /* TX power dBm, BT_TX_POWER_UNKNOWN if absent */
    uint8_t       flags;             /* AD flags, BT_FLAGS_NONE if absent */
    uint16_t      company_id;        /* manufacturer ID, BT_COMPANY_NONE if absent */
    uint16_t      service_uuid;      /* first 16-bit service UUID, BT_SERVICE_NONE if absent */
    uint8_t       addr_type;         /* BLE: BT_ADDR_PUBLIC or BT_ADDR_RANDOM;
                                        Classic: BT_ADDR_TYPE_NONE */
    uint8_t       adv_type;          /* BLE: BT_ADV_*; otherwise BT_ADV_TYPE_NONE */
    uint16_t      appearance;        /* GAP Appearance, BT_APPEARANCE_NONE if absent */
    uint32_t      uuid32;            /* first 32-bit service UUID, or the top 32 bits of a
                                        128-bit one; BT_UUID32_NONE if absent */
    uint16_t      pkt_count;         /* reports heard in this window or scan */
    uint16_t      svc_data_uuid;     /* UUID that svc_data[] belongs to */
    uint8_t       svc_data_len;      /* valid bytes in svc_data[], 0 = none */
    uint8_t       mfr_data_len;      /* valid bytes in mfr_data[], 0 = none */
    uint8_t       svc_data[BT_SVC_DATA_LEN];   /* 16: Service Data after the UUID */
    uint8_t       mfr_data[BT_MFR_DATA_LEN];   /* 24: manufacturer data after company_id */
    uint16_t      did_source;        /* Classic Device ID: BT_DID_SRC_*, BT_DID_NONE if absent */
    uint16_t      did_vendor;
    uint16_t      did_product;
    uint16_t      did_version;
} bt_scan_result_t;                  /* 120 bytes */
```

| Constant | Meaning |
|----------|---------|
| `BT_ADV_IND` (0) | Connectable and scannable |
| `BT_ADV_DIRECT_IND` (1) | Connectable, meant for one device |
| `BT_ADV_SCAN_IND` (2) | Scannable, not connectable |
| `BT_ADV_NONCONN_IND` (3) | Neither: a beacon |
| `BT_DID_SRC_BT_SIG` (1), `BT_DID_SRC_USB_IF` (2) | `did_vendor` is a Bluetooth company ID, or a USB vendor ID |

A `BT_ADDR_RANDOM` address may change over time: phones do this, so the same phone can
show up again as a new device.

Up to `BT_MAX_SCAN_RESULTS` (20) devices are stored, one per address.  Repeat
reports of a device during the scan refresh its `rssi` with the latest reading.  The Classic
inquiry takes 5 × 1.28 s ≈ 6.4 s.  Many devices send their name with it.  The others have
to be asked one at a time, which the radio does only after the inquiry: about a second for
each, or 2.6 s for one that has left.  `bt_scan_is_done()` turns true when the last name has
come, or 8 s after the inquiry (so after about 14.5 s at most, or up to 3 s more if the scan
before was cut short).  Allow 20 s.  The BLE scan runs concurrently and is **not** stopped then: call
`bt_scan_stop()` once you have read the results (the `bt scan` shell command does), or
the radio keeps receiving BLE reports until the next `bt_scan()`.

`bt_get_state()` stays `BT_STATE_OFF` until BTstack reports the controller is up
(`HCI_STATE_WORKING`), shortly after boot; `bt_scan()` and `bt_scan_start()` refuse
until then.

**Continuous scanning (list swap).**  `bt_scan_start()` works like `wifi_scan_start()`
(§6.5): BLE active scanning stays on at 100% duty, a 2.56 s Classic inquiry
(`BT_INQUIRY_LEN` 2, both inquiry trains) starts every `BT_INQUIRY_PERIOD_MS`
(10.24 s), and every `BT_WINDOW_MS` (1000 ms) the list of every device heard in that
window is swapped to the subscriber.

```c
if (bt_scan_start(NULL, NULL) == 0) {                   // or bt_scan_start(cb, ctx)
    const bt_scan_list_t *l;
    while (bt_scan_wait(&l) == 0) {
        for (int i = 0; i < l->count; i++) process(&l->items[i]);
    }
}
```

`bt_scan_list_t` has the same header fields as `wifi_scan_list_t` (`seq`, `dropped`,
`window_ms`, `count`) and `items[BT_MAX_SCAN_RESULTS]`.  Notes:

- The inquiry is duty-cycled because the controller shares one radio between inquiry
  and LE scanning.  With back-to-back inquiry, measured on a Pico W, strong BLE
  advertisers were missing from about half the 1 s windows; with this schedule they
  are in 18–20 of 20.  The cost is that Classic devices appear only in windows during
  an inquiry, so treat a Classic device as present for `BT_INQUIRY_PERIOD_MS` after it
  was last heard, and a BLE device for a few windows (slow advertisers, every 1–2 s,
  regularly miss one).
- Names are cached for the session.  A Classic name is requested once per device; a BLE
  name is taken from advertising data whenever one carries it.  Later windows get the
  cached name even when the packet carrying it was not heard.  A failed name request is
  not retried until the next `bt_scan_start()`.
- Within one window, every BLE report from a device is merged into its entry (name,
  flags, TX power, company ID, service UUID), not only the first.

| Function | Returns |
|----------|---------|
| `bt_scan_start(cb, ctx)` | `0`, `BT_ERR_BUSY`, `BT_ERR_NOTREADY` (radio off / HCI not up), `BT_ERR_NOMEM` |
| `bt_scan_wait(&list)` | `0`, `BT_ERR_STOPPED`, or `BT_ERR_ARG` |
| `bt_scan_stop()` | — ends continuous mode, or cuts a one-shot scan short and stops its BLE scan |
| `bt_scan_running()` | `true` while continuous mode is on |

| Error | Value | Meaning |
|-------|-------|---------|
| `BT_ERR_ARG` | -1 | Bad argument |
| `BT_ERR_BUSY` | -2 | A scan or subscriber is already active |
| `BT_ERR_NOTREADY` | -3 | Radio off, or not up yet |
| `BT_ERR_NOMEM` | -4 | Could not create the listener thread |
| `BT_ERR_STOPPED` | -5 | Continuous scanning is not running |

`bt_scan()` and `bt_copy_scan_results()` only return -1.  `bt_get_scan_results()` is
deprecated, like its WiFi counterpart.

#### Power

```c
int bt_power(bool on);      // 0, BT_ERR_NOTREADY, or (on) BT_ERR_BUSY
```

`bt_power(false)` stops any scan, takes the radio back from a driver that claimed it,
closes every connection and turns Bluetooth off.  `bt_power(true)` turns it on again.
Both return at once.  The state is `BT_STATE_OFF` from `bt_power(false)` until the radio is
up again.  While it is still going down, `bt_power(true)` returns `BT_ERR_BUSY`: try again.
That takes about 0.2 s, or up to 3 s while a device is being asked for its name.  WiFi,
which uses the same chip, goes on.  Shell: `bt off`, `bt on`.

#### Drivers in a project

picoOS only scans.  A project that connects to Bluetooth devices brings its own driver.
[project-submodule.md](project-submodule.md#extending-wifi-and-bluetooth) shows how.

| Function | Purpose |
|----------|---------|
| `void picoos_bt_setup(void)` | Yours to define; picoOS's own does nothing. Called once during boot, after BTstack is initialised and before the radio is powered on. The scheduler does not run yet: do not sleep or take a lock |
| `int bt_claim(const char *who)` | Keep the inquiry and the LE scan for yourself. 0 (also if you have them already), `BT_ERR_NOTREADY`, `BT_ERR_BUSY` or `BT_ERR_ARG` |
| `void bt_release(const char *who)` | Give them back |
| `const char *bt_claimed_by(void)` | Who has them, or NULL |

Call `bt_claim()` and `bt_release()` between `wifi_lwip_begin()` and `wifi_lwip_end()`, or
from a BTstack callback.  While the radio is claimed, `bt_scan()` and `bt_scan_start()`
refuse and picoOS ignores scan results.

---

### 6.7 Flash

```c
uint8_t uid[FLASH_UID_SIZE];                        // 8 bytes
dev_ioctl(DEV_FLASH, IOCTL_FLASH_GET_UID, uid);    // unique ID of the flash chip
```

| Command | Arg type | Description |
|---------|----------|-------------|
| `IOCTL_FLASH_GET_UID` (0x0500) | `uint8_t[FLASH_UID_SIZE]` | Fills the board's unique 8-byte flash ID |

---

## 7. Filesystem

Include: `src/kernel/fs.h` (or use VFS paths — preferred for read/write).

The filesystem is flash-backed: it starts 1 MB into flash and takes the rest of it, less
the last 12 KB, where BTstack keeps its pairing keys: about 1 MB on RP2040 boards, 3 MB on
RP2350 and 15 MB on the Pimoroni Pico Plus 2 W and the SparkFun XRP Controller.  A file is a
chain of clusters (4 KB; 8 KB on the Plus 2 W) linked by an allocation table that fits in
one 4 KB sector, so a file can use all the free space (`ls` shows it).

Reads come straight from XIP flash.  Writes go through a single 4 KB RAM buffer, a sector
at a time, into clusters the file does not use yet (copy on write), so only one file can
be open for writing at a time.  `vfs_close()` commits: the table and then the directory,
each to the second of its two copies.  Until then every other reader sees the old file;
if the power fails before the commit, the old file is still there, whole.
**Flash writes briefly pause both cores** (via `flash_safe_execute()`).

Free space: `fs_free_bytes()` and `fs_total_bytes()`.

### Reading and Writing Files via VFS (preferred)

```c
// Write a file
int fd = vfs_open("myfile.txt", VFS_O_WRONLY | VFS_O_CREAT | VFS_O_TRUNC);
vfs_write(fd, (const uint8_t *)"hello", 5);
vfs_close(fd);  // commits to flash

// Read it back
uint8_t buf[64];
fd = vfs_open("myfile.txt", VFS_O_RDONLY);
int n = vfs_read(fd, buf, sizeof(buf));
vfs_close(fd);
```

### Listing and Deleting Files

```c
// List all files (callback receives one fs_entry_t * per file)
static int list_cb(const fs_entry_t *e) {
    shell_print("%s  %u bytes\r\n", e->name, (unsigned)e->size);
    return 0;  // non-zero stops iteration early
}
fs_list(list_cb);

// Delete a file
fs_delete("myfile.txt");  // returns 0 on success, -1 if not found

// Delete every file
fs_format();

// Space left
shell_print("%u of %u bytes free\r\n", (unsigned)fs_free_bytes(), (unsigned)fs_total_bytes());
```

The callback runs while the filesystem is locked.  It may print, but it must not open,
read, write, delete or list files: that waits for itself forever.  Copy the names out and
work on them afterwards.

### `fs_entry_t`

```c
typedef struct {
    bool     used;
    char     name[FS_NAME_MAX];   /* 16 bytes: max 15-char name + NUL */
    uint32_t size;                /* current file size in bytes        */
    uint32_t start_block;         /* first cluster (FS_FAT_EOC if empty) */
    uint32_t block_count;         /* clusters in the chain              */
} fs_entry_t;
```

### Filesystem Limits

| Constant | Value | Meaning |
|----------|-------|---------|
| `FS_MAX_FILES` | 64 (RP2040) / 127 (RP2350) | Maximum number of files — set per-board by CMake |
| `FS_NAME_MAX` | 16 | Filename buffer (15 chars + NUL); longer names are refused |
| `FS_BLOCK_SIZE` | 4096 bytes | Flash erase sector size, and the size of the write buffer |
| `FS_CLUSTER_SECTORS` | 1 / 2 (Plus 2 W) | Sectors per cluster: CMake picks the smallest that fits the table in one sector |
| `FS_CLUSTERS` | 249 / 761 / 1916 | Clusters (RP2040 / RP2350 / Plus 2 W): the most a file, or all files, can use |
| `FS_TABLE_MAX` | 2040 | Most clusters one table sector can hold |

A file is limited only by free space.  RAM for the filesystem (static, no heap):

| | RP2040 | RP2350 | Plus 2 W |
|---|---|---|---|
| Directory mirror | 2304 B | 4096 B | 4096 B |
| Allocation table mirror (page-padded) | 768 B | 1792 B | 4096 B |
| Write buffer `fs_buffer` | 4096 B | 4096 B | 4096 B |
| Writer's cluster list `wchain` + `wnew` bits | 530 B | 1618 B | 4072 B |
| Open fds (8), mutex and the rest | 190 B | 190 B | 190 B |
| **Total** (measured, 0.8.0) | **7,888 B** | **11,792 B** | **16,550 B** |

---

## 8. Shell Integration

Include: `src/shell/shell.h`

### Registering a Command

Call `shell_register_cmd()` from a kernel module's init function, called from `main.c`
before `sched_start()` (this is what `wifi_init()` and the display/LED drivers do).
A project built on picoOS defines `picoos_project_init()` instead and calls it there.
The command table has no lock, so do not register commands from app threads while the
shell is running.

```c
void picoos_project_init(void);   // yours to define; picoOS's own does nothing
```

The shell calls it once at boot, on its own thread and 2 KB stack, after `AUTORUN=` and
before the first prompt.  The filesystem is ready.  It must return soon.  See
[project-submodule.md](project-submodule.md).

```c
static int cmd_myapp(int argc, char **argv) {
    if (argc < 2) {
        shell_print("usage: myapp <value>\r\n");
        return -1;
    }
    shell_print("myapp got: %s\r\n", argv[1]);
    return 0;
}

static const shell_cmd_t my_cmd = {
    .name    = "myapp",
    .help    = "myapp <value> — example command",
    .handler = cmd_myapp,
};

// call during init, before sched_start():
shell_register_cmd(&my_cmd);
```

The shell splits the line at spaces: `argv[0]` is the command, and there are at most
`SHELL_ARGC_MAX` (8) words in a line of up to `SHELL_LINE_MAX` (128) bytes.  Further words
are ignored, and there is no quoting.  `argv` points into the shell's line buffer, so copy
what must outlive the handler.  The descriptor itself is copied, but `name` and `help` are
not.  The handler's return value is ignored; use 0 for success and -1 for an error.

The handler runs on the shell thread, so a long-running command blocks the shell.
Use `run` and an app for anything that should run in the background.

`shell_register_cmd` returns `0` on success, `-1` if the command table is full
(`SHELL_MAX_CMDS = 32`, including the built-in ones) or `cmd` is `NULL`.

### Output Functions

```c
shell_print("value = %u\r\n", (unsigned)val);   // printf-style; format-checked like printf
shell_println("done");                 // print string + CRLF
```

Any thread may print at any time.  Threads take turns, one call at a time, so the text of
one call is never mixed with another's, but a line built from several calls can be split.
A thread that finds the console busy sleeps until its turn, for at most 1 s
(`CONSOLE_WAIT_MS`).  Use these functions, not `printf`: `printf` does not take turns, and
its output is lost if another thread was preempted while printing.

### Reading a line

```c
int shell_readline(char *buf, uint32_t size);   // characters read, without the NUL; or -1
```

Echoes, handles backspace and returns when Enter is pressed.  It returns -1, with `buf`
empty, if a WiFi console connection starts or ends meanwhile: whoever was typing may be
gone, and the next computer must not continue their line.  Use it only inside a command
handler, where the shell itself is not reading.  An app on its own thread would compete with
the shell for every character.

### Launching Apps at Boot (`config.txt`)

The shell reads `config.txt` from the filesystem once, when it starts:

| Line | Effect |
|------|--------|
| `AUTORUN=<app>` | Spawn `<app>` from `app_table[]` at boot (PID 50–99, priority and stack size from the table, `arg = NULL`) |
| `BUTTONA=<app>` … `BUTTONY=<app>` | Display builds: launch `<app>` when that Display Pack button is pressed (PID 200–299; a second press while it runs is ignored) |

```
pico> fs write config.txt AUTORUN=sensor
pico> reboot
...
[shell] autorun: started 'sensor' PID 50 TID 4
```

The first line of each key is used. Spaces around the key and the value do not matter. An
app that does not exist is reported at boot.  See
[application.md](application.md#launching-an-app-automatically) for details.

Apps can read their own keys from `config.txt` with `vfs_open` / `vfs_read`.
The full list of keys is in
[application.md](application.md#configtxt-reference).

---

## 9. Memory

Include: `src/kernel/mem.h`

```c
void *p = kmalloc(size);  // 8-byte aligned; NULL if out of memory or size is 0
kfree(p);                  // adjacent free blocks are coalesced; safe with NULL

uint32_t used, free_bytes, largest;
kmem_stats(&used, &free_bytes, &largest);
// used     — bytes currently allocated (including block headers)
// free_bytes — total free bytes (including headers of free blocks)
// largest  — largest single contiguous free allocation available
```

Pass `kfree` only a pointer that `kmalloc` returned, and only once.  An address outside the
heap (a static or local variable, memory from `malloc`) is ignored.  A wrong address inside
the heap, such as the middle of a block or a block already freed, is not detected and can
corrupt the heap.

Any pointer passed to `kmem_stats` may be `NULL`.  The memory is not cleared.  There is one
heap for everyone and no record of who owns a block, so what a thread does not free before
it ends, or is killed, is lost until the next reset.  Use these functions, not
`malloc`/`free`.

Heap size: `HEAP_SIZE` is set per build variant by `PICOOS_HEAP_KB` in `src/CMakeLists.txt`: 128 KB on RP2350, 96 KB on RP2040, 64 KB on pico_w + Display Pack 2. Builds with the access point (`PICOOS_WIFI_AP`) have 8 KB more, which the WiFi console takes when it first starts. It is shared between dynamic thread stacks and kernel objects.

The heap usually runs out before the thread table: 32 threads with `DEFAULT_STACK_SIZE`
need 64 KB, the whole heap of a pico_w with Display Pack 2. The shell `mem` command shows
what is left.

---

### When the system stops: panics

Some errors cannot be repaired: a CPU fault (a read from a bad address, an unaligned access,
a jump to garbage), a stack overflow, or a deadlock in a `PICOOS_LOCK_DEBUG` build. Then
`panic_halt()` (`kernel/panic.h`) stops both cores and prints why, every 3 seconds, until the
board is reset:

```
!!! CPU FAULT !!!
  Core   : 1, in a thread
  Thread : TID 8 "myapp"  PID 100
  Reason : access to an address where nothing is
  PC     : 0x100045A6   called from (LR): 0x10000F07
  Status : 0x00008200   address: 0x2F000000   SP: 0x20004130
  r0-r3  : 0x100233DE 0x00000001 0xE000ED00 0x2F000000
To find the line: arm-none-eabi-addr2line -fe <file>.elf 0x100045A6
System halted. Reboot required.
```

`addr2line` needs the `.elf` of exactly this build, from `builds/<board>_<variant>/src/`. The
reason, status and address are recorded by RP2350 only. If a thread was printing at that moment,
the USB port drops and comes back before the message. The message goes to USB only, not to the
WiFi console. `picotool reboot -f` and `picotool load -f` still work.

**If your project moves things**, define `panic_hook()`. PWM and GPIO outputs keep their last
state when the system stops, so a motor would go on running:

```c
#include "kernel/panic.h"

void panic_hook(void)        /* replaces an empty one in the kernel */
{
    motors_off();            /* write registers only: no locks, sleep or printing */
}
```

It runs once, before the message, with the other core stopped and interrupts off.

---

## 10. Quick Reference

### Syscall Numbers and Wrappers

`int32_t syscall_dispatch(uint32_t num, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)`
is a plain function call.  Cast pointers to `uint32_t`.  Arguments not listed are ignored
(pass 0), and an unknown number returns -1.

| Number | Constant | Wrapper | Arguments | Returns |
|--------|----------|---------|-----------|---------|
| 0 | `SYS_SPAWN` | — | name, entry, arg | PID (10–49), or -1 |
| 1 | `SYS_THREAD_CREATE` | — | pid, entry, arg | TID, or -1 |
| 2 | `SYS_EXIT` | `sys_exit(code)` | exit code | Does not return |
| 3 | `SYS_YIELD` | `sys_yield()` | — | 0 |
| 4 | `SYS_SLEEP` | `sys_sleep(ms)` | milliseconds | 0 |
| 5 | `SYS_OPEN` | — | path, mode | As `vfs_open` |
| 6 | `SYS_READ` | — | fd, buf, n | As `vfs_read` |
| 7 | `SYS_WRITE` | — | fd, buf, n | As `vfs_write` |
| 8 | `SYS_CLOSE` | — | fd | As `vfs_close` |
| 9 | `SYS_MQ_SEND` | — | `mqueue_t *`, message | 0, after waiting for room |
| 10 | `SYS_MQ_RECV` | — | `mqueue_t *`, buffer | 0, after waiting for a message |
| 11 | `SYS_MUTEX_LOCK` | — | `kmutex_t *` | 0, once locked |
| 12 | `SYS_MUTEX_UNLOCK` | — | `kmutex_t *` | 0, or −1 if the caller does not own it |
| 13 | `SYS_GETPID` | `sys_getpid()` | — | PID |
| 14 | `SYS_GETTID` | `sys_gettid()` | — | TID |
| 15 | `SYS_PS` | — | — | 0. Prints the process list on the console |
| 16 | `SYS_KILL` | — | tid | 0, or -1 (no such thread, or one of PIDs 1–9) |
| 17 | `SYS_GETCORE` | `sys_getcore()` | — | 0 or 1 |

### Thread Affinity

| Constant | Value | Meaning |
|----------|-------|---------|
| `THREAD_AFFINITY_ANY` | -1 | Eligible on either core (default) |
| `THREAD_AFFINITY_C0` | 0 | Core 0 only |
| `THREAD_AFFINITY_C1` | 1 | Core 1 only |

Choose it with `task_create_thread_on()`, or set your own with
`CURRENT_TCB->affinity = THREAD_AFFINITY_C1;` (effective at the next switch).
`CURRENT_TCB` is the calling thread (`task_current()`).

### Synchronization Primitives

| Type | Init | Blocking operations | Non-blocking |
|------|------|---------------------|--------------|
| `spinlock_t` | `spinlock_init(&s)` | `spinlock_irq_acquire/release` | — |
| `kmutex_t` | `kmutex_init(&m)` | `kmutex_lock(&m)`, `kmutex_unlock(&m)` | `kmutex_trylock(&m)` |
| `ksemaphore_t` | `ksemaphore_init(&s, n)` | `ksemaphore_wait(&s)`, `ksemaphore_signal(&s)` | — |
| `event_flags_t` | `event_flags_init(&e)` | `event_flags_set/clear/wait` | — |
| `mqueue_t` | `mqueue_init(&q, size)` | `mqueue_send(&q, &msg)`, `mqueue_recv(&q, &buf)` | `mqueue_try_send`, `mqueue_try_recv` |

### VFS Mode Flags

| Flag | Value | Meaning |
|------|-------|---------|
| `VFS_O_RDONLY` | 0x01 | Read-only |
| `VFS_O_WRONLY` | 0x02 | Write-only |
| `VFS_O_RDWR` | 0x03 | Read-write |
| `VFS_O_CREAT` | 0x04 | Create if absent |
| `VFS_O_TRUNC` | 0x08 | Truncate on open |
| `VFS_O_APPEND` | 0x10 | Write at end of file |

### All ioctl Commands

| Command | Code | Device | Arg type |
|---------|------|--------|----------|
| `IOCTL_TIMER_GET_TICK` | 0x0100 | `DEV_TIMER` | `uint32_t *` |
| `IOCTL_TIMER_GET_US` | 0x0101 | `DEV_TIMER` | `uint64_t *` |
| `IOCTL_GPIO_SET_DIR` | 0x0200 | `DEV_GPIO` | `uint32_t *` → `pin \| (dir << 16)` |
| `IOCTL_GPIO_SET_VAL` | 0x0201 | `DEV_GPIO` | `uint32_t *` → `pin \| (val << 16)` |
| `IOCTL_GPIO_GET_VAL` | 0x0202 | `DEV_GPIO` | `uint32_t *` → pin in, 0/1 out |
| `IOCTL_FLASH_GET_UID` | 0x0500 | `DEV_FLASH` | `uint8_t[FLASH_UID_SIZE]` |
| `IOCTL_DISP_CLEAR` | 0x0300 | `DEV_DISPLAY` | `NULL` |
| `IOCTL_DISP_FLUSH` | 0x0301 | `DEV_DISPLAY` | `NULL` |
| `IOCTL_DISP_SET_BG` | 0x0302 | `DEV_DISPLAY` | `uint8_t *` |
| `IOCTL_DISP_DRAW_PIXEL` | 0x0303 | `DEV_DISPLAY` | `disp_pixel_arg_t *` |
| `IOCTL_DISP_DRAW_LINE` | 0x0304 | `DEV_DISPLAY` | `disp_line_arg_t *` |
| `IOCTL_DISP_DRAW_RECT` | 0x0305 | `DEV_DISPLAY` | `disp_rect_arg_t *` |
| `IOCTL_DISP_DRAW_TEXT` | 0x0306 | `DEV_DISPLAY` | `disp_text_arg_t *` |
| `IOCTL_DISP_SET_BL` | 0x0307 | `DEV_DISPLAY` | `uint8_t *` |
| `IOCTL_DISP_GET_BTNS` | 0x0308 | `DEV_DISPLAY` | `uint8_t *` |
| `IOCTL_DISP_GET_DIMS` | 0x0309 | `DEV_DISPLAY` | `disp_dims_arg_t *` |
| `IOCTL_LED_SET_RGB` | 0x0400 | `DEV_LED` | `uint32_t *` (0x00RRGGBB) |
| `IOCTL_LED_OFF` | 0x0401 | `DEV_LED` | ignored |
| `IOCTL_NET_GET_STATE` | 0x0600 | `DEV_NETWORK` | `uint32_t *` (a `wifi_state_t`) |
| `IOCTL_NET_GET_MAC` | 0x0601 | `DEV_NETWORK` | `uint8_t[6]` |
| `IOCTL_NET_GET_IP` | 0x0602 | `DEV_NETWORK` | `char[WIFI_IP_STR_LEN]` |
| `IOCTL_NET_CONNECT` | 0x0603 | `DEV_NETWORK` | `wifi_connect_arg_t *` (waits up to 30 s) |
| `IOCTL_NET_DISCONNECT` | 0x0604 | `DEV_NETWORK` | ignored |
| `IOCTL_NET_SCAN` | 0x0605 | `DEV_NETWORK` | ignored |
| `IOCTL_NET_SCAN_DONE` | 0x0606 | `DEV_NETWORK` | `uint32_t *` (0/1) |
| `IOCTL_NET_GET_RESULTS` | 0x0607 | `DEV_NETWORK` | `wifi_results_arg_t *` |
| `IOCTL_BT_GET_STATE` | 0x0700 | `DEV_BLUETOOTH` | `uint32_t *` (a `bt_state_t`) |
| `IOCTL_BT_POWER` | 0x0701 | `DEV_BLUETOOTH` | `uint32_t *` (1 = on, 0 = off) |
| `IOCTL_BT_SCAN` | 0x0702 | `DEV_BLUETOOTH` | ignored |
| `IOCTL_BT_SCAN_STOP` | 0x0703 | `DEV_BLUETOOTH` | ignored |
| `IOCTL_BT_SCAN_DONE` | 0x0704 | `DEV_BLUETOOTH` | `uint32_t *` (0/1) |
| `IOCTL_BT_GET_RESULTS` | 0x0705 | `DEV_BLUETOOTH` | `bt_results_arg_t *` |

`/dev/network` and `/dev/bluetooth` are a second way to call the functions of
`kernel/wifi.h` and `kernel/bluetooth.h`, with the same error codes.  Continuous scans,
multicast and the access point have only the functions.

### Stack Size Constants

| Constant | Value | Use |
|----------|-------|-----|
| `DEFAULT_STACK_SIZE` | 2048 | General-purpose threads |
| `DEEP_STACK_SIZE` | 3072 | Threads with deep call chains |
| `IDLE_STACK_SIZE` | 512 | Idle thread only |

### System Limits

| Constant | Value | Meaning |
|----------|-------|---------|
| `MAX_THREADS` | 32 | Maximum live threads (3 used at boot: idle, idle1, shell → **29 free**; 4 on WiFi builds). The kernel may add `btn-mon` (display builds with button bindings) and `netcon` (from the first `wifi ap`). CMake `PICOOS_MAX_THREADS` |
| `MAX_PROCESSES` | 16 | Maximum processes (kernel and shell use 2). CMake `PICOOS_MAX_PROCESSES` |
| `MQ_MAX_MSG` | 16 | Messages per queue |
| `MQ_MSG_SIZE` | 64 | Max bytes per message |
| `VFS_MAX_OPEN` | 16 | Max simultaneous open VFS fds |
| `FS_MAX_OPEN_FDS` | 8 | Max simultaneously open filesystem files |
| `FS_MAX_FILES` | 64 / 127 | Max files — 64 on RP2040, 127 on RP2350 |
| `SHELL_MAX_CMDS` | 32 | Max registered shell commands |
| `HEAP_SIZE` | 128 / 96 / 64 KB | Kernel heap: RP2350 / RP2040 / pico_w + Display Pack 2, and 8 KB more with the access point. CMake `PICOOS_HEAP_KB` |
| `WIFI_MAX_SCAN_RESULTS` | 16 | Max WiFi scan results stored |
| `BT_MAX_SCAN_RESULTS` | 20 | Max Bluetooth scan results stored |
| `DISP_WIDTH` | 240 or 320 | Display width — 240 (Display Pack) / 320 (Display Pack 2) |
| `DISP_HEIGHT` | 135 or 240 | Display height — 135 (Display Pack) / 240 (Display Pack 2) |

---

## 11. Kernel-internal functions

For kernel modules and drivers. Apps do not need them. The comment at each declaration
has the details.

### Started by `main.c`, once

`kmem_init`, `sync_init`, `task_init`, `dev_init`, `vfs_init`, `fs_init`, `demo_ipc_init`, `wifi_init`,
`bt_init`, `sched_init` and `sched_start` on core 0, in that order, and
`sched_init_core1` and `sched_start_core1` on core 1. The shell thread then calls
`shell_init` and `shell_run`. `dev_init` calls `display_shell_register` and
`led_shell_register`.

### Scheduler (`kernel/sched.h`)

| Function | Purpose |
|----------|---------|
| `sched_yield()`, `sched_sleep(ms)` | What `sys_yield` and `sys_sleep` call |
| `sched_hold_preempt(hold)` | Put off preemption in a short section that holds an SDK lock or has stopped the other core |
| `sched_block(t)`, `sched_unblock(t)` | Used by the blocking primitives in `sync.c` |
| `sched_kill(t, tid, on_list)`, `sched_kill_point()` | The kill decision, and the kill put off until the last mutex is released. Use `task_kill_thread()` |
| `sched_lock_acquire()`, `sched_lock_release(save)`, `sched_add_thread(t)` | Only for `task_create_thread_on()` |
| `sched_remove_thread(t)` | Take a thread off its ready queue. No callers now |
| `sched_next_thread()` | Called by PendSV to choose the next thread |
| `panic_halt(fmt, ...)`, `panic_check()` | `kernel/panic.h`: stop both cores and repeat a message; SysTick calls the second to stop the other core |
| `dev_console_busy()` | `kernel/dev.h`: does a thread hold the console lock? |
| `lock_deadlock_panic(...)` | `PICOOS_LOCK_DEBUG` builds: report a lock held too long and stop |
| `tick_count` | The millisecond counter. Apps read it with `IOCTL_TIMER_GET_TICK` |

### Tasks and synchronisation (`kernel/task.h`, `kernel/sync.h`)

| Function | Purpose |
|----------|---------|
| `task_free_thread(t)` | Free a thread that nothing can use any more. Only the scheduler and the kill code can know that: to end a thread, use `task_kill_thread()` |
| `task_thread_state(t, tid, &state)` | The state of a thread, if the slot still holds it |
| `task_exit(code)` | What `sys_exit` calls, and where a returning entry function ends up |
| `sync_kill(t, tid)` | One try at a kill, taking the thread off its waiter list |
| `sync_spinlock_report(&used, &total)` | Claimable hardware spinlocks in use, for `info` |
| `kmutex_lock_dbg`, `ksemaphore_wait_dbg`, `event_flags_wait_dbg`, `mqueue_send_dbg`, `mqueue_recv_dbg` | `PICOOS_LOCK_DEBUG` builds: macros call these in place of the normal functions, adding the file and line |

### Devices and files (`kernel/dev.h`, `kernel/vfs.h`, `kernel/fs.h`)

| Function | Purpose |
|----------|---------|
| `dev_get(id)` | The `device_t` of a device (its name and functions), or `NULL` |
| `dev_console_lock()`, `dev_console_unlock(locked)` | Take turns on the console. Needed around any direct use of the SDK's `printf` or `putchar_raw`; `shell_print()` does it for you |
| `dev_console_poll()` | Run the USB code from a thread. Never call `tud_task()` directly |
| `vfs_mount_dev(path, id)` | Give a device a path. 0, or -1 if all 8 mounts are taken. Only at boot: there is no lock |
| `fs_open`, `fs_read`, `fs_write`, `fs_close` | What the VFS calls. Their descriptors are not VFS descriptors, and nobody closes them for a process that ends: use `vfs_*` |
| `display_open`, `display_read`, `display_write`, `display_ioctl`, `display_close`, and the same five for `led_` | The drivers behind `DEV_DISPLAY` and `DEV_LED`. Use `dev_*` |

To add a device: write its five functions, add an ID before `DEV_COUNT` in `dev.h`, an entry
in `devices[]` in `dev.c`, and a `vfs_mount_dev()` line in `vfs_init()`.

### Radio (`kernel/bluetooth.h`, `kernel/scanbuf.h`, `kernel/dhcpd.h`)

| Function | Purpose |
|----------|---------|
| `bt_scan_poll()` | Called by `wifi-poll` every 10 ms to publish windows, restart the inquiry and finish `bt_power(false)` |
| `wifi_dev_open/ioctl()`, `bt_dev_open/ioctl()` | `/dev/network` and `/dev/bluetooth`, called by `dev.c` |
| `scanbuf_init`, `scanbuf_publish`, `scanbuf_take` | Swap the three lists of a continuous scan. No locking of their own |
| `dhcpd_init`, `dhcpd_handle` | Turn a DHCP request into a reply. No network code, so the host tests run them |
