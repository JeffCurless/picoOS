# picoOS Locking Mechanisms

As of 0.7.4 (2026-12-05)

## Overview

picoOS locks in two layers: a few hardware spinlocks give short, cross-core atomic sections, and every blocking primitive (mutex, semaphore, event flags, message queue) is a plain memory structure guarded by a kernel spinlock.

There are only a few hardware spinlocks, so only the three hottest locks in the kernel own one. All the others keep their state in a word in RAM, and share two hardware spinlocks that are held just long enough to change such a word. So there is no limit on how many primitives or spinlocks can be created.

| Layer | Type | Where | Holds a HW spinlock? | Blocks or spins |
| --- | --- | --- | --- | --- |
| Hardware | `spin_lock_t` (SIO register) | RP2040 silicon | is one | spins |
| Kernel spinlock | `spinlock_t` | `src/kernel/sync.c` | dedicated, or shared when none is left | spins, IRQs off |
| Scheduler lock | `sched_lock` | `src/kernel/sched.c` | dedicated | spins |
| Heap lock | `heap_lock` | `src/kernel/mem.c` | dedicated | spins |
| Task pools | `task_lock` | `src/kernel/task.c` | dedicated | spins |
| Mutex | `kmutex_t` | `src/kernel/sync.c` | shared | blocks |
| Semaphore | `ksemaphore_t` | `src/kernel/sync.c` | shared | blocks |
| Event flags | `event_flags_t` | `src/kernel/sync.c` | shared | blocks |
| Message queue | `mqueue_t` | `src/kernel/sync.c` | shared | blocks |

## RP2040 hardware spinlocks

The RP2040 SIO block has 32 spinlock registers, and only 8 of them can be handed out on demand. Cortex-M0+ has no LDREX/STREX, so these registers are the only atomic test-and-set the two cores share.

- **Acquire:** read `SPINLOCKn`. A non-zero result means this core now owns it; zero means it was already held.
- **Release:** write any value to `SPINLOCKn`.
- **No owner, no nesting:** the hardware does not record which core holds the lock. A core that reads its own held lock again gets zero and spins forever.
- **IRQs are separate:** a held hardware lock does not mask interrupts. `spin_lock_blocking()` disables IRQs first, then spins, then issues a `dmb`.

| IDs | SDK use | Can picoOS run out? |
| --- | --- | --- |
| 0–13 | Reserved for the SDK (IRQ, timer, claim bitmap, etc.) | No, not ours |
| 14–15 | `PICO_SPINLOCK_ID_OS1/OS2`, reserved for an OS | No: picoOS claims both for `prim_pool[0..1]` |
| 16–23 | SDK striped pool for `mutex_init`, `sem_init`, `critical_section_init` (lwIP, BTstack, async_context) | No: shared, never claimed |
| 24–31 | Claim-free range for `spin_lock_claim_unused()` | Yes: 8 slots. `spinlock_init()` then makes a shared lock |

picoOS takes 3 of the 8 claim-free slots: `heap_lock`, `sched_lock` and `task_lock`. The SDK and the WiFi driver claim some as well: on a Pico W 5 of the 8 are in use. (Before 0.6.9 all 8 were, and the first `spinlock_init()` of an app halted the board.) The shell `info` command shows the live count through `sync_spinlock_report()`.

## Kernel spinlock (`spinlock_t`)

A `spinlock_t` has a hardware lock pointer (`hw`), a word (`lock`) and a flag (`shared`). There are two kinds, which work the same for the caller:

| | Dedicated | Shared |
| --- | --- | --- |
| Hardware lock | its own | one of the two in `prim_pool[]`, picked from the object's address: `(addr >> 4) % 2` |
| The lock is | the hardware lock | the word `lock`: 1 = held |
| `spinlock_irq_acquire()` | IRQs off, spin on the register | IRQs off, take the hardware lock, test and set the word, release the hardware lock. If the word was set, IRQs back on, wait until it looks free, try again |
| `spinlock_irq_release()` | write the register, restore IRQs | memory barrier, clear the word, restore IRQs |
| Made by | `spinlock_init()` while a claim-free slot is left | `spinlock_init()` after that, and every primitive's `*_init()` |

The rule that makes sharing safe: **the shared hardware lock is never held while waiting.** It is held for a few instructions, and nothing else is taken meanwhile. So a core that holds one shared lock can take another, even if both use the same hardware lock.

A `spinlock_t` that was never initialised has `hw == NULL`. It turns IRQs off and sets the word, which is enough as long as only one core runs.

The price, measured on a Pico W: locking and unlocking a free `kmutex_t` takes 3.6 µs instead of 2.8.

IRQs stay off while a lock is held. That matters because PendSV (the context switch) is an interrupt: with IRQs off, the current thread cannot be switched out while it holds a lock, so the other core never waits on a lock whose owner is asleep.

Lock order: a primitive's lock first, then `sched_lock`, then `heap_lock`. No path takes them in reverse. `task_lock` (TCB/PCB pools, `next_tid`, PID ranges) nests inside `sched_lock`, because `task_free_thread()` runs from `sched_next_thread()` and `sched_unblock()`, and it is a leaf: `task.c` calls `kmalloc` and `kfree` only outside it. `task_create_thread_on()` takes `sched_lock` and then `task_lock`, so that a new thread becomes visible and ready to run in one step (about 4 µs on RP2040) and a kill never finds it half made.

## Blocking primitives

All four blocking primitives follow the same pattern: the spinlock guards a few words of state for a few dozen cycles, and a thread that must wait is parked on a FIFO waiter list instead of spinning. The waiter list is threaded through `tcb_t.wait_next`.

The wait path, shared by `kmutex_lock`, `ksemaphore_wait`, `event_flags_wait`, `mqueue_send` and `mqueue_recv`. Each primitive has its loop once, in `mutex_lock_at()`, `semaphore_wait_at()`, `event_flags_wait_at()`, `mqueue_send_at()` and `mqueue_recv_at()`; the plain calls and the `PICOOS_LOCK_DEBUG` `_dbg` variants both run it (since 0.7.4):

1. `spinlock_irq_acquire(&obj->spin)`: IRQs off, lock held.
2. Test the condition (owner free, count > 0, flags match, queue not full/empty). If it holds, update state, release, return.
3. Otherwise `waiter_enqueue()` the current TCB.
4. `sched_block()`: take `sched_lock`, set BLOCKED, remove from the ready queue.
5. `spinlock_irq_release()`: lock released, IRQs back on.
6. `sched_yield()`: pend PendSV; the context switch happens here.
7. When woken, loop back to step 1 and re-test. Wakeups are hints, not hand-offs.

The wake path (`kmutex_unlock`, `ksemaphore_signal`, `event_flags_set`, the other side of a queue) takes the same lock, changes state, `waiter_dequeue()`s the first waiter and calls `sched_unblock()`, which sets it READY and appends it to its ready queue.

| Primitive | State under the lock | Waiter lists | Notes |
| --- | --- | --- | --- |
| `kmutex_t` | `owner_tid`, `count` | 1 | Non-recursive; only the owner can unlock (`kmutex_unlock()` returns false for others); no priority inheritance; a woken waiter can lose the race to a new caller |
| `ksemaphore_t` | `count` | 1 | Count never goes negative |
| `event_flags_t` | `flags` | 1; what each waiter waits for is in its TCB (`wait_mask`, `wait_for_all`) | `event_flags_set` wakes every satisfied waiter |
| `mqueue_t` | ring of 16 × 64 B, `head`, `tail`, `count` | 2 (senders, receivers) | `memcpy` of up to 64 B runs with IRQs off; `try_` variants never block |

## How the sharing came about

| Version | Design | Problem |
| --- | --- | --- |
| 9a4ac10 | Each primitive claims its own hardware lock | A handful of objects halts the system |
| aa38e26 | Semaphores, event flags and queues share one | Each `kmutex_t` still claimed its own |
| 02ea2b3 | All primitives share four, held like dedicated ones | Holding two primitives' locks at once could make a core wait for itself with IRQs off, and `spinlock_init()` still panicked when the 8 were gone |
| 0.6.9 | The lock is a word in RAM; two hardware locks are held only to change it | |

```
 Shared locks (any number)        prim_pool[2]         RP2040 HW spinlock IDs
 +----------------------+        +------------+       +------------------------------+
 | kmutex_t             |        |            |       | OS1, ID 14                   |
 | ksemaphore_t         |  addr  | 0          |------>| OS2, ID 15                   |
 | event_flags_t        |------->| 1          |------>+------------------------------+
 | mqueue_t             |  hash  |            |       | Claim-free IDs 24-31         |
 | spinlock_init() when |        +------------+       |   heap_lock  sched_lock      |
 |   no ID is left      |     held only to change     |   task_lock                  |
 +----------------------+     the word in the object  |   SDK and WiFi driver        |
                                                      |   the next spinlock_init()   |
                                                      +------------------------------+
```

Two things a shared lock does not do:

- **It is not recursive.** Taking a spinlock you already hold never returns. For a shared lock, a `PICOOS_LOCK_DEBUG` build reports it after `PICOOS_LOCK_TIMEOUT_MS`.
- **It is not fair.** Nothing serves the waiting cores in order. With two cores and sections of a few microseconds that does not matter; a ticket lock would fix it.

`run hwtest locks` checks both kinds on the hardware.

## lwIP and the CYW43 driver (`wifi_lwip_begin`)

The CYW43 async-context lock (`cyw43_arch_lwip_begin/end`) is a recursive mutex whose owner is a **core**, not a thread. It keeps the async-context IRQ out, and keeps the other core out, but two picoOS threads on the same core both pass it. If one is preempted inside lwIP or the driver, for example while `cyw43_arch_lwip_end()` is running pending driver work over SPI, a second thread on that core gets in as well. Two SPI conversations with the chip at once wedge it: sends stop being acknowledged, then a send never returns.

`wifi_lwip_begin()` / `wifi_lwip_end()` (`kernel/wifi.c`) close this. They take `g_lwip_lock`, a kmutex, before the async-context lock and release it after.

They also pin the calling thread to core 0, the core the async context was set up on, until `wifi_lwip_end()` (the same idea as `fs_flash_safe()`). The SDK assumes the lock holder never changes cores. On core 0, `cyw43_arch_lwip_end()` runs the driver's pending work in the calling thread, and that work ends by re-enabling the CYW43 GPIO interrupt through a per-core register (`cyw43_post_poll_hook`). Without the pin, a thread preempted there could resume on core 1. Core 1 then spun in the driver for ever (its idle thread's time stopped while the app thread's grew), the interrupt was never re-armed on core 0, and the network went dead. Every thread-side lwIP or CYW43 call in picoOS (`wifi.c`, `bluetooth.c`) goes through them, and apps that call lwIP directly must as well.

| Rule | Why |
| --- | --- |
| Never call `cyw43_arch_lwip_begin()` directly from a thread | It does not order threads on the same core |
| Not recursive | A kmutex; holding it while calling a `wifi_*` function that takes it deadlocks |
| Never from IRQ context or from lwIP/CYW43 callbacks | They already run under the async-context lock, and may run inside a `wifi_lwip_end()` |
| Keep `g_lwip_lock` sections short | kmutexes have no priority inheritance. `wifi-poll` runs at priority 6, so busy app threads at 4–5 can starve it while it holds `g_lwip_lock`, and every network user waits until they yield |

Raising `wifi-poll` to priority 2 to avoid that starvation was tried and backed out: boards powered without a USB host (power-only cable) then never finished joining WiFi, while boards with a host connected were fine. The cause was not found. Possibly an SDK wait that only wakes on an interrupt, which a connected USB host supplies every millisecond. An open question for a student.

Found in picoCluster (picoOS 0.4.8), where several threads (the cluster daemon, an app sending requests, `wifi-poll`) used the network at once. After a few minutes under load the chip stopped acknowledging sends, and the next send never returned.

## The console (`dev_console_lock`)

The SDK's USB lock (`stdio_usb_mutex`) and print lock also belong to a **core**. When a thread is preempted while printing, a thread that prints on the same core looks like the owner taking the lock twice, so the SDK drops its text at once. One on the other core waits up to 1 s, then drops it. On a Pico W a thread that woke at every tick lost 1 to 27 of 300 lines this way, and in one run USB output stopped altogether (#44).

`dev_console_lock()` / `dev_console_unlock()` (`kernel/dev.c`) put a kmutex, `s_console`, in front of the SDK's locks. `shell_print()`, `/dev/console` and `dev_console_poll()` take it.

| Rule | Why |
| --- | --- |
| Threads print with `shell_print()` or `/dev/console`, never plain `printf()` | `printf()` skips the lock |
| `printf()` is for boot code and panics | They cannot sleep. `dev_console_lock()` also returns `false` at once before the scheduler starts, in an interrupt, or with IRQs off |
| Waiters poll with `kmutex_trylock()` once per tick, for at most `CONSOLE_WAIT_MS` | `kmutex_lock()` has no time limit, and a starved holder would hold up every thread that prints |
| A thread that has not waited lets recent waiters go first (`s_wait_tick`) | Otherwise a thread that prints in a loop takes the lock again before they look |
| `dev_console_poll()` only tries the lock | The idle thread calls it and must never block |
| It is a leaf: nothing else is locked while it is held | So a thread may print while it holds another kmutex, such as `fs_mutex` |

There is no priority inheritance, so a starved holder still stops USB (#45).

## Continuous scan buffers (WiFi and BT)

`wifi_scan_start()` and `bt_scan_start()` hand scan windows to an app through a triple buffer (`src/kernel/scanbuf.[ch]`): three lists take turns as *fill* (written by the CYW43 async-context IRQ), *ready* (the newest finished window) and *held* (owned by the app until its next `*_scan_wait()`). Roles move and no data is copied.

| Operation | Runs on | Locks taken | Why |
| --- | --- | --- | --- |
| IRQ writes `lists[fill]` | async-context IRQ, core 0 | none (it is the IRQ) | Reads only `fill` |
| `scanbuf_publish()` (fill ↔ ready) | `wifi-poll` thread | `g_cont_lock` (kmutex), then `cyw43_arch_lwip_begin()` | Moves `fill`, so the IRQ must not run mid-swap |
| `scanbuf_take()` (ready ↔ held) | subscriber thread | `g_cont_lock` only | Never touches `fill`, so the IRQ is not involved |
| wake the subscriber | `wifi-poll` thread | `event_flags_set()` after both locks are dropped | Scheduler calls stay out of the IRQ |

Both locks are needed because the async-context lock is a recursive mutex owned by a **core**. Two picoOS threads on the same core would both get in through it, so the kmutex orders threads and the async lock keeps the IRQ out. Lock order is always `g_cont_lock` → `g_lwip_lock` → async lock (the last two taken together by `wifi_lwip_begin()`). The subscriber reads its held list with no lock at all, since neither the IRQ nor publish can reach it.

Waking up: `*_scan_wait()` waits on `CONT_EV_READY | CONT_EV_STOP`, then, under the kmutex, clears `READY` *before* it calls `take`. A publish that lands after the take sets the flag again, so no window is missed. A wake-up that finds nothing fresh just waits again.

Killing a subscriber thread while it holds `g_cont_lock` (a few instructions inside `*_scan_wait()`) is safe. A kill never frees a thread that holds a `kmutex_t`: `sched_kill()` sets `kill_pending` when the thread's `mutex_depth` is non-zero, and the thread dies in its last `kmutex_unlock()` (`sched_kill_point()`, which takes `sched_lock` only after the mutex's own lock is released, so no lock nests). The same rule protects `fs_mutex` and the VFS lock.

## Review findings and recommendations

The most serious finding was an SMP race in the block/wake path (fixed 2026-10-05). Between `spinlock_irq_release()` (step 5) and the PendSV switch (step 6), a thread is still running on its core. If the other core called `sched_unblock()` on it in that window, the thread became READY, and `sched_next_thread()` could resume it from a stale `saved_sp` while it was still running. The same happened when the SysTick wake loop woke a thread that had just gone to sleep. Now `sched_next_thread()` records `current_tcb[core]` under `sched_lock` and never picks a thread that is still current on the other core; that core switches away at its next PendSV, and then the thread can run anywhere. The wake loop and `sched_start_core1()` also run under `sched_lock`.

| # | Finding | Location | Severity | Suggested fix |
| --- | --- | --- | --- | --- |
| 1 | ~~Woken thread can be scheduled on the other core before it has switched out~~ | `sync.c` wait loops, `sched_next_thread()` | Fixed 2026-10-05 | `sched_next_thread()` skips `t == current_tcb[other core]`; `current_tcb[]` is set under `sched_lock` |
| 2 | ~~`event_waiter_alloc()` return value ignored; if the pool is full the waiter has mask 0 and is never woken~~ | `sync.c` | Fixed in 0.6.9 | Each waiter's mask is in its TCB; the pool is gone |
| 3 | ~~Nesting two primitives that share a hardware lock deadlocks with IRQs off~~ | `sync.c` | Fixed in 0.6.9 | The lock is a word in RAM |
| 4 | ~~`spinlock_init()` still panics when IDs 24–31 are gone~~ | `sync.c` | Fixed in 0.6.9 | Falls back to a shared lock |
| 5 | ~~`kmutex_unlock()` does not check the caller owns the mutex~~; a recursive lock blocks forever | `sync.c` | Fixed in 0.7.1 | It returns false for anyone else. The recursive lock is number 16 in [imperfections.md](imperfections.md) |
| 6 | `mqueue` copies up to 64 B with IRQs off and the lock held | `sync.c` | Low | Acceptable at 64 B; number 17 in [imperfections.md](imperfections.md) |
| 7 | ~~Stale comments: sync.h says atomicity comes from IRQ disable or LDREX; the semaphore header says count goes negative; the `spinlock_init` comment sits above `sync_init`~~ | `sync.h` | Fixed 2026-10-02 | Comments now describe the hardware-lock design |
| 8 | ~~`spinlock_acquire()` / `spinlock_release()` (no IRQ change) have no callers~~ | `sync.c` | Fixed in 0.6.9 | Removed. They read the hardware register directly, which is wrong on RP2350, where the SDK uses locks in RAM |

Suggested order of work:

- [x] Fix finding 1 (2026-10-05). The whole hardware suite has run on `PICOOS_LOCK_DEBUG` builds of both chips (0.7.4) without tripping the detector, and `run hwtest deadlock` checks that it does trip. A test that hammers one mutex from both cores is still worth writing
- [x] Make `spinlock_init()` fall back instead of panicking (finding 4)
- [x] A spinlock with its word inside the object, for applications: `spinlock_t` itself
- [x] Fix the ignored `event_waiter_alloc()` result (finding 2)
- [x] Let only the owner unlock a mutex (finding 5)
- [x] Clean up the stale comments (finding 7)
