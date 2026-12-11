# picoOS Intentional Imperfections

This document catalogs every known deliberate limitation in picoOS (as of v0.8.0). Each
entry notes where the imperfect code lives, what a real OS would do instead,
the SRAM impact of fixing it, and a rough difficulty rating.

Students are expected to find, analyze, and improve these. The imperfections
are real — they are the same trade-offs a junior OS developer would make when
optimizing for readability over production readiness.

---

## Entry Format

| Field | Meaning |
|-------|---------|
| **Current behavior** | What the code does today |
| **File:line** | Where to look |
| **Better implementation** | What a production OS would do |
| **SRAM impact** | Savings if fixed (or N/A) |
| **Difficulty** | Low / Medium / High |

---

## 1. O(n) ready-queue scan in the SysTick handler

**Current behavior**: Every millisecond the SysTick ISR iterates all
`MAX_THREADS` TCB slots to find sleeping threads whose alarm has expired
(`isr_systick`, core 0 only). On every context switch `sched_next_thread` walks
priority queues, which is O(priorities × queue depth) but degrades to O(n) at
a single priority level.

**File:line**: `src/kernel/sched.c:684` (sleep scan in `isr_systick`),
`src/kernel/sched.c:516` (`sched_next_thread`)

**Better implementation**: Maintain a sorted sleep queue (min-heap or sorted
list keyed on `wake_time_us`). Wake only threads at the head whose deadline has
passed. For scheduling, a 32-bit priority-ready bitmap (`__builtin_clz`) gives
O(1) pick.

**SRAM impact**: None (CPU/latency improvement only)

**Difficulty**: Medium

---

## 2. First-fit heap allocator

**Current behavior**: `kmalloc` walks the block list from the
beginning and returns the first block large enough to satisfy the request.
Over time, small allocations fragment the low end of the heap and large
requests fail even when total free space is sufficient. Fragmentation is
visible via the `mem` shell command.

**File:line**: `src/kernel/mem.c:80` (`kmalloc`; first-fit search at line 92)

**Better implementation**: A buddy allocator eliminates external fragmentation
for power-of-two sizes and has O(log n) alloc/free. A slab allocator layered
on top serves the fixed-size kernel objects (TCBs, PCBs, queue messages)
without any per-object header overhead.

**SRAM impact**: None (same pool size; reduces wasted space within it)

**Difficulty**: High

---

## 3. Linear file lookup

**Current behavior**: `fs_open()` calls `find_file()`, which iterates all
`FS_MAX_FILES` directory entries sequentially, comparing names with `strncmp`. `FS_MAX_FILES` is 64
on RP2040 and 127 on RP2350 — at these sizes the scan is still fast in
practice, but the linear pattern does not scale and illustrates a common
beginner mistake.

**File:line**: `src/kernel/fs.c:277` (`find_file`)

**Better implementation**: A small open-addressing hash table (64 buckets,
FNV-1a hash) reduces average lookup to O(1). Alternatively a sorted directory
with binary search gives O(log n) with no extra RAM.

**SRAM impact**: None (performance improvement)

**Difficulty**: Medium

---

## 4. Single-root filesystem (no directories)

**Current behavior**: All files share a single flat namespace. `fs_open("foo")`
and `fs_open("bar/foo")` are treated identically — there is no path component
parsing and no directory inode concept.

**File:line**: `src/kernel/fs.c`, `src/kernel/fs.h`

**Better implementation**: Add a directory inode type; parse path components in
VFS before dispatching to `fs_open`. The minimum viable form is a two-level
hierarchy (root + one directory layer), which covers most embedded use cases.

**SRAM impact**: None (feature addition)

**Difficulty**: High

---

## 5. Single concurrent writer

**Current behavior**: Only one file can be open for writing at a time. A
global `fs_buffer[FS_BLOCK_SIZE]` (4 KB) holds the sector being written, and
the writer's state (`scratch_owner`, `scratch_size`, and the cluster list
`wchain[]`/`wnew[]` of the file as it will be) exists once. A second
`fs_open()` for write fails (returns -1) until the first writer closes.

**File:line**: `src/kernel/fs.c` (the writer's state under "Module state",
and the check in `fs_open`)

**Better implementation**: Move the writer's state into a structure
allocated per writing fd (from `kmalloc`), released on `fs_close()`. Two
writers may then take clusters at the same time, which works because each
commit writes the whole table: the second commit includes the first.

**SRAM impact**: None at fixed concurrency (trades static reservation for
dynamic allocation; one writer is about 4.5 KB on RP2040, 8 KB on the Plus 2 W)

**Difficulty**: Medium

---

## 6. No MPU / pointer validation in syscalls

**Current behavior**: `syscall_dispatch()` casts `uint32_t` arguments directly
to pointers and dereferences them without any validation. There is no SVC
instruction and no MPU configuration: the `sys_*` wrappers call
`syscall_dispatch()` as an ordinary function, so a buggy user thread can
corrupt kernel memory by passing a bad pointer to `read`, `write`, or
`mq_send`.

**File:line**: `src/kernel/syscall.c:35` (`syscall_dispatch`)

**Better implementation**: Configure MPU regions for each process (read-only
flash, read-write stack+heap, no-access kernel). Validate pointer arguments in
the SVC handler before entering `syscall_dispatch`. On MPU fault, kill the
offending thread rather than crashing the kernel.

**SRAM impact**: None (security improvement; small code increase)

**Difficulty**: High

---

## 7. Synchronous console I/O

**Current behavior**: The shell polls `/dev/console` (sleeping 1 ms between
polls) and `shell_print()` calls `vprintf` directly under the console lock,
blocking the calling thread for the entire duration of each USB CDC transaction.
During a long print the shell thread cannot accept new input or service
commands from other sources.

**File:line**: `src/shell/shell.c`

**Better implementation**: Decouple I/O from the shell logic with a pair of
ring buffers (RX and TX). An ISR or USB callback fills RX and drains TX;
the shell thread blocks on a semaphore when RX is empty. TX drains
asynchronously, freeing the shell to process the next command immediately.

**SRAM impact**: None (two small ring buffers added; similar total RAM)

**Difficulty**: Medium

---

## 8. Linear waiter scan in event flags (fixed in 0.6.9)

`event_flags_set()` used to search a table of all waiters in the system, with a
lock of its own, once for every thread that waited on the object. Now each waiter
keeps its condition in its TCB (`wait_mask`, `wait_for_all`), and
`event_flags_set()` only walks the list of threads that wait on this object. The
change is worth reading as an example: moving data to where it is used removed a
table, a lock and a bug.

---

## 9. Unimplemented device read/write (flash and GPIO via VFS)

**Current behavior**: the `read`/`write` handlers of the flash and GPIO devices
(`flash_read`, `flash_write`, `gpio_read`, `gpio_write`) are stubs that return
-1. TODO comments mark them as Phase 5 work. Opening `/dev/flash` or
`/dev/gpio` via VFS and calling `read`/`write` does nothing useful; only the
ioctls work (flash UID, GPIO direction/value).

**File:line**: `src/kernel/dev.c:247–268` (flash stubs),
`src/kernel/dev.c:309–327` (GPIO stubs)

**Better implementation**:
- **Flash**: sector-aligned buffered read (XIP cache flush + memcpy from flash
  base address); sector-aligned erase+program write with core-1 halt and
  interrupt disable per the RP2040 flash constraint.
- **GPIO**: encode a pin-value bitmap into `buf` for reads; parse a
  pin-direction/value struct from `buf` for writes, mapping to
  `gpio_set_dir`/`gpio_put`.

**SRAM impact**: None (implements existing stubs)

**Difficulty**: Medium

---

## 10. Scan-result pointer getters share a live buffer with an IRQ

**Current behavior**: `wifi_get_scan_results()` and `bt_get_scan_results()`
return a pointer to the kernel's `g_scan[]` array and its current count, with
no lock and no copy. The array is written by the CYW43 async context, a
low-priority IRQ on core 0. A reader on core 1 runs in parallel with it, and a
reader on core 0 can be interrupted by it partway through a read. Either way
the reader can see a half-written SSID or name, a Classic device name being
filled in, or the buffer being reset by a new scan. Both getters are
deprecated and kept as an example of this bug.

**File:line**: `src/kernel/wifi.c` (`wifi_get_scan_results`),
`src/kernel/bluetooth.c` (`bt_get_scan_results`)

**Better implementation**: already provided as `wifi_copy_scan_results()` and
`bt_copy_scan_results()`, which copy the buffer while holding the async
context lock (`cyw43_arch_lwip_begin/end`). The writers also fill a slot
before publishing it by bumping the count. Exercises for students:
- Run `run scantest raw` and compare it with `run scantest`. Which checks catch
  the race, and which kinds of tearing does publish-after-fill already prevent?
- `cyw43_arch_lwip_begin()` is a recursive mutex owned by a *core*, not a
  thread. Two picoOS threads on the same core do not exclude each other
  through it. (Fixed in 0.4.9: `wifi_lwip_begin()` takes a picoOS mutex
  around the lwIP lock. See `docs/locking.md` for how it showed up.)

**SRAM impact**: None. Callers need their own result buffer (832 B for WiFi,
2400 B for BT), which should be `static`.

**Difficulty**: Low

---

## 11. One continuous-scan subscriber per radio

**Current behavior**: `wifi_scan_start()` / `bt_scan_start()` accept one
subscriber per radio and refuse a second with `*_ERR_BUSY`. Every window is a
single list handed over by a buffer swap, so there is nothing to share between
two readers.

(This entry also used to list a second problem: a thread killed while it held
a `kmutex_t` never released it. That is fixed. Each TCB's `mutex_depth`
counts the mutexes it holds, and `sched_kill()` defers the kill until the
last `kmutex_unlock()`. The other approach, releasing the mutexes as part of
the kill, was rejected because it would expose half-updated data.)

**File:line**: `src/kernel/wifi.c` / `src/kernel/bluetooth.c`
(`*_scan_start`, `*_scan_wait`)

**Better implementation**:
- Fan-out: give each subscriber its own held list (N+2 lists for N
  subscribers) and publish a reference-counted ready list that is recycled
  when the last subscriber swaps it out.

**SRAM impact**: One extra list per subscriber (~700 B WiFi, ~1 KB BT).

**Difficulty**: Medium

---

## 12. Kernel-process protection is a check, not a boundary

**Current behavior**: PIDs come from fixed ranges (`task_alloc_pid()`: 10–49
`SYS_SPAWN`, 50–99 `AUTORUN=`, 100–199 `run`, 200–299 buttons; 1–9 is the
kernel range). `killproc`, `kill` and `SYS_KILL` refuse the kernel range with
`PID_IS_KERNEL()`. That is the only protection: any code can still call
`task_kill_thread()` or `task_kill_process()` directly, or write over a TCB,
because nothing stops an app from reaching kernel functions and memory
(see 6). The TCB/PCB pools and PID allocation are guarded by `task_lock`
(`task.c`), so two cores creating threads or processes at once no longer
race, but that only makes the bookkeeping safe; it is not protection.

**File:line**: `src/kernel/task.c` (`task_alloc_pid`, `task_create_process`),
`src/shell/shell.c` (`cmd_kill`, `cmd_killproc`), `src/kernel/syscall.c`
(`SYS_KILL`)

**Better implementation**:
- Give each process a privilege level or owner, and check it inside
  `task_kill_*()` so every path is covered, not just the shell and syscall.
- With an MPU and SVC entry (6), apps can only reach the kernel through the
  syscall table, which makes the check a real boundary.

**SRAM impact**: N/A

**Difficulty**: Low (lock, privilege field) / High (with MPU)

---

## 13. No exit status and no wait

**Current behavior**: `sys_exit(code)` stores the code in the process's PCB, but
the scheduler frees the PCB with the last thread. No other process can read the
code, and nothing tells a parent that its child has ended: `parent_pid` is
always 0. An app that starts threads has to make its own signal, as `pi` does
with a semaphore.

**File:line**: `src/kernel/task.c` (`task_exit`, `task_free_thread`)

**Better implementation**: Record the parent, keep an ended process as a small
zombie record with its exit code, and add a `SYS_WAIT` that blocks until a child
ends, returns the code and frees the record. Then decide who cleans up when the
parent ends first.

**SRAM impact**: None; the PCB has the fields already.

**Difficulty**: Medium

---

## 14. Thread stacks share the general heap

**Current behavior**: Each stack is a `kmalloc()` block of whatever size the
thread asks for. Threads with different stack sizes that start and end leave
holes between blocks that live longer, so a big stack can fail although enough
memory is free in total. It makes the fragmentation of the first-fit heap (2)
worse.

**File:line**: `src/kernel/task.c` (`task_create_thread_on`, `task_free_thread`)

**Better implementation**: A slab allocator for stacks: a few fixed sizes (512 B,
2 KB, 3 KB), each with a list of free blocks. Getting and returning a stack then
takes constant time, and stacks no longer break up the heap. Choosing how many
blocks of each size to set aside is the hard part.

**SRAM impact**: Saves holes, but a stack may be bigger than the thread asked for

**Difficulty**: Medium

---

## 15. Mutexes and semaphores: no queue order, no priority inheritance

**Current behavior**: A woken waiter has to try again. If another thread takes
the mutex or the count first, the woken one goes back to the end of the queue.
So waiters are not served in order, and an unlucky one can wait for ever. This is
called *barging*. Nor does the holder of a mutex inherit the priority of a more
important thread that waits for it, so threads of medium priority can hold both
up (priority inversion).

**File:line**: `src/kernel/sync.c` (`mutex_lock_at`, `semaphore_wait_at`: the wait loops behind `kmutex_lock` and `ksemaphore_wait`)

**Better implementation**:
- Hand over: `kmutex_unlock()` makes the first waiter the owner before it wakes
  it. That is fair, but costs a context switch each time the mutex is in demand.
- Priority inheritance: while a thread of higher priority waits, the holder runs
  at that priority. The scheduler needs a way to move a thread to another ready
  queue.

**SRAM impact**: A few bytes per TCB and mutex

**Difficulty**: Medium (hand over) / High (priority inheritance)

---

## 16. A mutex locked twice by the same thread blocks forever

**Current behavior**: `kmutex_lock()` on a mutex the caller already holds waits
for the owner to release it, and the owner is waiting. The thread cannot even be
killed, because a kill waits until it releases its mutexes. A `PICOOS_LOCK_DEBUG`
build reports it after 5 s.

**File:line**: `src/kernel/sync.c` (`mutex_lock_at`, the loop behind `kmutex_lock`)

**Better implementation**: Compare `owner_tid` with the caller. Then either stop
with a message (`panic_halt()`), as it can only be a bug, or allow it: count the
locks in `count`, and release at the last unlock (a recursive mutex).

**SRAM impact**: None

**Difficulty**: Low

---

## 17. Message queues copy with interrupts off

**Current behavior**: `mqueue_send()` and `mqueue_recv()` copy up to 64 bytes while
they hold the queue's lock, with interrupts off. Nothing else runs on that core
meanwhile, so every interrupt is a little late.

**File:line**: `src/kernel/sync.c` (`mq_put_locked`, `mq_get_locked`, used by `mqueue_send`, `mqueue_recv` and the `try_` variants)

**Better implementation**: Under the lock only reserve a slot, copy without the
lock, then mark the slot as filled. Queues of pointers avoid the copy, but then
sender and receiver must agree who frees the memory.

**SRAM impact**: One flag per slot

**Difficulty**: Medium

---

## 18. The filesystem's allocation is simple (format 3, 0.8.0)

**Current behavior**: Four simplifications in the cluster-chain filesystem:
- `fat_alloc()` scans the table from cluster 0 for the first free cluster
  (O(n) per cluster, and the low clusters wear first).
- Reading at a position walks the chain from the start of the file, or from
  the fd's cached cluster: in order it costs one link per cluster, but there
  is no seek and no index.
- There is no wear levelling.  Every commit erases one table sector and one
  directory sector; the two copies take turns, so each sector is erased on
  every second commit: about 100,000 commits per copy's rated endurance.
- Each data sector written is erased first, even if it was free and still
  erased.

**File:line**: `src/kernel/fs.c` (`fat_alloc`, `chain_lookup`, `commit`,
`write_sector`)

**Better implementation**: Keep a "next free" hint and start the scan there
(also spreads wear); keep a free-cluster bitmap.  Rotate the directory and
table copies through a ring of sectors (a log), as wear-levelling flash
filesystems such as littlefs do.  Skip the erase of a sector that is
already all 0xFF.

**SRAM impact**: a free bitmap is FS_CLUSTERS/8 bytes (32–240 B)

**Difficulty**: Medium (hint, bitmap); High (a log of metadata copies)

---

## SRAM Impact Summary

None of the fixes above saves SRAM. Thread stacks are already `kmalloc`'d from
the kernel heap at creation and `kfree`'d on exit, so an unused TCB slot costs
only its TCB (88 bytes), and a PCB 168 bytes: with 32 threads and
16 processes the pools together are about 5.5 KB.

The large, adjustable items are:

| Item | SRAM | How to change it |
|------|------|------------------|
| Kernel heap | 128 / 96 / 64 KB | `PICOOS_HEAP_KB` in `src/CMakeLists.txt` (RP2350 / RP2040 / pico_w + Display Pack 2; 8 KB more with the access point) — limits how many threads (2–3 KB stacks) can exist at once. The `threads` STACK column shows each stack's high-water mark, so stacks can be sized from measurements |
| Display framebuffer | ~32 KB (Display Pack) / ~75 KB (Display Pack 2) | Build with `-DPICOOS_DISPLAY_ENABLE=OFF` |
| Filesystem: write buffer, directory and table mirrors, writer's cluster list | ~7.7 KB (RP2040) / ~11.5 KB (RP2350) / ~16 KB (Plus 2 W) | `FS_BLOCK_SIZE`, `FS_MAX_FILES` and the number of clusters (`docs/picoOS_API.md` §7) |

Run `python3 tools/mem_report.py <map>` on a build's `.elf.map` for the current
numbers; a pico + Display Pack build at v0.7.4 had about 97 KB free (0.8.0: about 1.5 KB less).
