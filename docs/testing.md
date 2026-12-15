# Testing Guide

picoOS ships eight host-native C test suites that compile kernel source files directly against the host toolchain, plus a test of the Python tools — no Pico hardware, no Pico SDK, and no cross-compiler needed.  Every suite is registered with CTest so the whole collection runs in one command.

---

## Running the tests

### Quickest path (from the project root)

```bash
./build tests
```

This configures `builds/tests/` with CMake (if not already done), compiles the nine test programs, and runs them via CTest: eleven entries in all, since `test_task` is built twice (as `task` and `task_24`), `test_fs` is built twice (as `fs` and `fs_cs2`, with 4 KB and 8 KB clusters) and the Python tools are one more (`tools`).

### Manual path (from the `tests/` directory)

```bash
cd tests
cmake -B build
make -C build
ctest --test-dir build --output-on-failure
```

### Cleaning

```bash
./clean        # removes builds/tests as well as all firmware build directories
# or just the test build:
rm -rf builds/tests
```

`./build tests` also runs `tests/tools/test_tools.py`, which tests the parts of
`console.py`, `mem_report.py` and `mkimage.py` that need no board. It is left out if pyserial
is not installed.

---

## How host compilation works

The kernel modules under test (`mem.c`, `sync.c`, `task.c`, `bluetooth.c`, `fs.c`, `vfs.c`, `scanbuf.c`, `dhcpd.c`) are compiled directly by the host `gcc` toolchain.  Hardware dependencies are handled in two ways:

| Dependency | How it is satisfied |
|---|---|
| ARM CMSIS intrinsics (`__dmb`, `__disable_irq`, …) | No-op `static inline` stubs in `src/kernel/arch.h` (the `#else` host-stub block already present for LSP support) |
| `time_us_64()` | Returns real wall-clock time via `clock_gettime(CLOCK_MONOTONIC)` — this is required so the `PICOOS_LOCK_DEBUG` spinlock timeout test can actually expire |
| Flash hardware (`XIP_BASE`, `flash_range_erase`, `flash_range_program`, `flash_safe_execute`) | `HOST_TEST` guard in `arch.h` redirects the erase/program calls to `tests/fs/mock_flash.c`, which operates on a `malloc`-backed RAM buffer; `flash_safe_execute()` is a host stub that just calls the function |
| Multicore lockout | No-op stubs already in `arch.h` |
| Scheduler (`sched_block`, `sched_unblock`, `sched_yield`, `current_tcb[2]`) | Minimal stubs in `tests/sync/mock_sched.c`; `current_tcb` is a 2-element array matching the SMP layout (`current_tcb[0]` is a static dummy `tcb_t` with `tid = 1`; `current_tcb[1]` is `NULL`); the yield stub also fires a one-shot `mock_yield_hook` callback used by deadlock tests |
| `lock_deadlock_panic()` | Test stub in `mock_sched.c` captures panic arguments and `longjmp`s back to the test instead of halting |
| Device layer (`dev_*`) | Call-counting stubs in `tests/vfs/mock_dev.c` |
| Filesystem layer (`fs_*`) for VFS tests | Call-counting stubs in `tests/vfs/mock_fs.c` |

---

## Test suites

### 1 — `test_mem` (16 tests) — heap allocator

**Source**: `tests/mem/test_mem.c`  
**Module under test**: `src/kernel/mem.c`  
**Dependencies**: `src/kernel/sync.c` (heap spinlock), `tests/sync/mock_sched.c` (scheduler stubs)

`mem.c` uses the SMP-safe heap spinlock from `sync.c`, which in turn needs scheduler stubs.  No hardware mocking is required beyond those stubs.  Each test calls `kmem_init()` to reset the heap, and most capture the initial `kmem_stats()` values to verify the heap is completely restored after all allocations are freed.

| Test | What it verifies |
|---|---|
| `zero_size_returns_null` | `kmalloc(0)` must return NULL |
| `null_free_is_safe` | `kfree(NULL)` is a no-op; heap state unchanged |
| `single_byte_allocation` | 1-byte alloc succeeds, is writable, heap restored |
| `pointer_alignment_8_bytes` | Every returned pointer is 8-byte aligned regardless of requested size |
| `over_heap_size_returns_null` | `kmalloc(HEAP_SIZE + 1)` returns NULL without corruption |
| `huge_size_returns_null` | Sizes near `SIZE_MAX` and `UINT32_MAX`, which wrap to 0 when rounded up to 8, return NULL instead of a zero-byte block |
| `stats_null_pointers_and_totals` | `kmem_stats()` takes NULL for any output; used + free stays constant across an alloc and free |
| `max_single_allocation` | Allocate the entire heap payload in one block; write end-to-end; heap restored on free |
| `heap_exhaustion_and_restore` | Fill heap with 64-byte blocks; verify next alloc fails; free all; heap restored |
| `write_patterns_no_corruption` | 14 preset sizes live simultaneously; byte-fill patterns intact across all allocations |
| `random_size_allocations` | 512 random-size blocks (fixed seed); patterns verified; heap restored |
| `external_fragmentation` | Fill heap with 8-byte blocks; free alternating blocks; 16-byte alloc fails; free all; heap restored |
| `reverse_free_order_coalescing` | Free 64 blocks in reverse order; exercises backward O(n) coalesce path; heap restored |
| `repeated_alloc_free_cycles` | 1 000 alloc-then-free cycles of the same block; no fragmentation accumulation |
| `interleaved_alloc_free_mixed_sizes` | 5 different sizes freed out of order; exercises both forward and backward coalescing |
| `alignment_boundary_sizes` | Sizes 1–513 straddling every 8-byte boundary; per-size heap restore verified |

---

### 2 — `test_sync` (50 tests) — synchronisation primitives

**Source**: `tests/sync/test_sync.c`  
**Module under test**: `src/kernel/sync.c`  
**Mock**: `tests/sync/mock_sched.c`  
**Compile definitions**: `PICOOS_LOCK_DEBUG=1`, `PICOOS_LOCK_TIMEOUT_MS=100`

The mock provides `current_tcb[2]` — a 2-element array matching the SMP kernel layout, where `current_tcb[0]` points to a static dummy `tcb_t` with `tid = 1` and `current_tcb[1]` is `NULL` — and stub implementations of `sched_block` (sets `THREAD_BLOCKED`), `sched_unblock` (sets `THREAD_READY`), and `sched_yield` (fires the `mock_yield_hook` callback once if set, then clears it). `sched_kill_point` only counts its calls (`mock_kill_point_calls`). `task_process_serial` returns `mock_proc_serial`; `test_vfs` changes that value to make an fd's owning process look gone.

The mock also provides `lock_deadlock_panic()`, which instead of halting captures the panic arguments into public globals (`mock_lock_panic_type`, `mock_lock_panic_wait_tid`, `mock_lock_panic_hold_tid`, …) and `longjmp`s back to the test's `setjmp` recovery point.

**Scope of non-debug tests**: Because `sched_yield` would otherwise be a no-op, the core sync tests exercise only the **non-blocking fast paths**.  The deadlock detection tests use `mock_yield_hook` to simulate a second thread releasing a lock, allowing the blocked path to complete in a single-threaded host process.

#### Spinlock (5 tests)

| Test | What it verifies |
|---|---|
| `spinlock_default_state_is_unlocked` | Zero-initialised spinlock has `lock == 0` |
| `spinlock_acquire_sets_lock_to_1` | `acquire` sets `lock` to 1 |
| `spinlock_release_clears_lock_to_0` | `release` clears `lock` to 0 |
| `spinlock_irq_acquire_release_round_trip` | IRQ-save variant sets and clears `lock` correctly |
| `spinlock_reacquire_after_release` | `acquire → release → acquire` succeeds |

#### Mutex (7 tests)

| Test | What it verifies |
|---|---|
| `mutex_init_state` | `owner_tid == -1`, `count == 0`, `waiters == NULL`, `spin.lock == 0` after init |
| `mutex_lock_when_free` | Lock a free mutex; `owner_tid` becomes `current_tcb->tid`; `count == 1` |
| `mutex_unlock_clears_owner` | Unlock after lock; `owner_tid == -1`, `count == 0` |
| `mutex_relock_after_unlock` | Lock → unlock → lock again sets `owner_tid` again |
| `mutex_trylock` | Takes a free mutex, refuses a held one without waiting, and counts in `mutex_depth` like a lock |
| `mutex_depth_and_kill_point` | `mutex_depth` counts held mutexes (1, 2, 1, 0); only the last unlock reaches `sched_kill_point()` |
| `mutex_unlock_by_non_owner_is_refused` | `kmutex_unlock()` by a thread that is not the owner returns false: the mutex stays locked, no waiter is woken, the caller's `mutex_depth` is untouched and it is no kill point. Unlocking a free mutex is refused too (#20) |

#### Semaphore (5 tests)

| Test | What it verifies |
|---|---|
| `semaphore_init_count` | `count` equals the initial value after init |
| `semaphore_signal_increments_count` | Each `signal` increments `count` by 1 |
| `semaphore_wait_decrements_count` | `wait` when `count > 0` decrements `count` by 1 |
| `semaphore_signal_then_wait_restores_count` | `signal` then `wait` returns count to its starting value |
| `semaphore_multi_signal_multi_wait` | N signals followed by N waits returns count to 0 |

#### Event flags (10 tests)

| Test | What it verifies |
|---|---|
| `event_flags_init_zero` | `flags == 0`, `waiters == NULL` after init |
| `event_flags_set_individual_bits` | Bits are OR'd in; unrelated bits are unaffected |
| `event_flags_clear_bits` | Cleared bits become 0; other bits are preserved |
| `event_flags_set_does_not_clear_other_bits` | Two consecutive `set` calls produce the union of both masks |
| `event_flags_clear_of_unset_bits_changes_nothing` | Clearing bits that are not set, or an empty mask, and setting an empty mask leave the flags alone |
| `event_flags_all_32_bits_set_and_clear` | All 32 bits can be set and cleared independently |
| `event_flags_wait_any_condition_already_met` | `wait(any)` returns immediately when at least one mask bit is set |
| `event_flags_wait_all_condition_already_met` | `wait(all)` returns immediately when every mask bit is set |
| `event_flags_wait_any_partial_match_satisfied` | `wait(any)` with one of three mask bits set returns immediately |
| `event_flags_set_wakes_only_waiters_whose_condition_is_met` | Four waiters with different masks and any/all; each `set` wakes exactly those whose own condition (`wait_mask`, `wait_for_all` in the TCB) now holds (#13) |

#### Message queue (12 tests)

| Test | What it verifies |
|---|---|
| `mqueue_init_state` | `count`, `head`, `tail` all 0; `msg_size` matches request; `send_waiters` and `recv_waiters` NULL |
| `mqueue_size_clamped_to_MQ_MSG_SIZE` | Requesting a size larger than `MQ_MSG_SIZE` clamps to `MQ_MSG_SIZE` |
| `mqueue_send_recv_single_message` | One message round-trip; count goes 0→1→0; bytes match |
| `mqueue_fifo_order_preserved` | Four messages received in the same order sent |
| `mqueue_fill_to_MQ_MAX_MSG_capacity` | `MQ_MAX_MSG` sends succeed; `count == MQ_MAX_MSG` |
| `mqueue_drain_to_empty` | Fill then drain; count returns to 0 |
| `mqueue_message_content_integrity` | All `MQ_MAX_MSG` unique payloads match exactly on receive |
| `mqueue_interleaved_send_recv` | Alternating sends and receives preserve order and empty the queue |
| `mqueue_try_send_and_try_recv_succeed` | `mqueue_try_send`/`try_recv` carry a message, and share the ring with the blocking calls |
| `mqueue_try_send_on_full_queue_is_refused` | On a full queue `try_send` returns false without waiting; count and queued messages are unchanged |
| `mqueue_try_recv_on_empty_queue_is_refused` | On an empty queue `try_recv` returns false without waiting and leaves the buffer and queue untouched |
| `mqueue_copies_only_msg_size_bytes` | Bytes of the receive buffer past `msg_size` are never written |

#### Killing a waiter (4 tests)

| Test | What it verifies |
|---|---|
| `kill_unlinks_blocked_semaphore_waiter` | `sync_kill()` on a thread blocked on a semaphore returns `KILL_FREE`, unlinks it and clears its `wait_list`/`wait_lock`/`wait_next` (#5) |
| `kill_unlinks_blocked_event_flags_waiter` | The same for an event-flags waiter (#5) |
| `kill_with_a_stale_tid_leaves_the_new_thread_alone` | `sync_kill()` with a TID that the TCB no longer holds returns `KILL_GONE`; the thread there stays blocked and listed (#27) |
| `kill_of_thread_on_no_list_leaves_lists_alone` | A thread on no waiter list is left to `sched_kill()` (`KILL_DONE` in the mock) |

#### Deadlock detection — `PICOOS_LOCK_DEBUG` (7 tests)

These tests verify the instrumentation added to `sync.c` when `PICOOS_LOCK_DEBUG` is defined.  They are compiled into the same `test_sync` binary via the `PICOOS_LOCK_DEBUG=1` definition in `tests/CMakeLists.txt`; they are omitted from non-debug builds automatically via `#ifdef`.

`PICOOS_LOCK_TIMEOUT_MS` is set to **100 ms** for the test build.  This keeps the spinlock timeout test fast (the spin loop busy-waits for 100 ms of wall-clock time before the panic fires) while remaining reliable on slow machines.

| Test | What it verifies |
|---|---|
| `lock_debug_mutex_init_zeros_all_debug_fields` | `kmutex_init()` zeroes all debug fields: spinlock `acq_file/line/tid` and mutex `acq_file/line/time_us` |
| `lock_debug_semaphore_init_zeros_spinlock_debug_fields` | `ksemaphore_init()` zeroes the embedded spinlock's debug fields |
| `lock_debug_spinlock_records_and_clears_holder_tid` | `spinlock_irq_acquire` sets `acq_tid` to current TID; `spinlock_irq_release` clears it to -1 and nulls `acq_file` |
| `lock_debug_mutex_sets_acq_fields_on_lock_and_clears_on_unlock` | `kmutex_lock_dbg(m, file, line)` records `acq_file`, `acq_line`, and a non-zero `acq_time_us`; `kmutex_unlock` clears all three |
| `lock_debug_kmutex_lock_macro_calls_dbg_variant` | The `kmutex_lock(m)` macro expands to `kmutex_lock_dbg(m, __FILE__, __LINE__)` and produces a non-NULL `acq_file` |
| `lock_debug_mutex_dbg_sets_tcb_blk_fields_before_sched_block` | When a mutex is held by another thread, the `_dbg` variant sets `blk_time_us`, `blk_file`, `blk_line`, `blk_what == "mutex"`, and `blk_holder_tid` on the TCB before calling `sched_block()`; fields are cleared after the lock is acquired on retry |
| `lock_debug_spinlock_timeout_calls_deadlock_panic` | When `spinlock_irq_acquire` spins on a held lock for `PICOOS_LOCK_TIMEOUT_MS`, it calls `lock_deadlock_panic("spinlock", …)` with the correct waiter TID and holder TID; the test catches the panic via `setjmp`/`longjmp` |

---

### 3 — `test_fs` and `test_fs_cs2` (36 tests each) — flash filesystem

**Source**: `tests/fs/test_fs.c`  
**Module under test**: `src/kernel/fs.c`  
**Dependencies**: `src/kernel/sync.c` (the FS mutex), `tests/sync/mock_sched.c` (scheduler stubs, `current_tcb`)  
**Mock**: `tests/fs/mock_flash.c`

The same tests are built twice: `test_fs` with 4 KB clusters (as on the Pico and Pico 2) and `test_fs_cs2` with `FS_CLUSTER_SECTORS=2`, the 8 KB clusters of the Pico Plus 2 W.  Both use `FS_MAX_FILES=8` and a 128 KB region (`FS_FLASH_SIZE=131072`): 28 clusters of 4 KB, or 14 of 8 KB, so "filesystem full" is quick to reach.

Every test starts with `fs_init()`, which initialises the FS mutex; calling `fs_format()` or any other FS function first would find an uninitialised (apparently held) mutex and hang.

The flash mock provides a `malloc`-backed buffer of `FS_FLASH_SIZE` bytes, initialised to `0xFF` (erased state).  It behaves like the real NOR flash: `flash_range_erase` sets whole 4 KB sectors to `0xFF`, `flash_range_program` takes whole 256-byte pages and ANDs the data in (programming can only clear bits, so writing over unerased flash shows up as corrupt data), and a misaligned or out-of-range call aborts the test.  `host_xip_base` is set so that XIP pointer arithmetic in `fs.c` (`XIP_BASE + FS_FLASH_OFFSET + offset`) resolves to the correct position in the RAM buffer.  `mock_flash_power_cut(n)` lets the next n erase/program calls through and drops the rest, as if the power failed; the test then "reboots" with `fs_init()`.

Each test calls `fs_reset()` (helper in the test file) which calls `mock_flash_init()` to wipe the buffer back to `0xFF`, then `fs_format()`.  The helpers `cur_dir()` and `cur_table()` find the newest directory copy and the table copy it names in the raw flash, and `fix_dir_crc()`/`fix_table_crc()` re-sign a copy a test has edited.

| Test | What it verifies |
|---|---|
| `format_creates_valid_superblock` | The newest directory copy has version 3, file_count 0, this build's `max_files` and geometry; the table it names is on flash; all space is free |
| `format_idempotent` | Calling `fs_format()` twice produces the same valid empty filesystem |
| `corrupt_superblock_triggers_reformat` | Bad magic in both directory copies makes `fs_init()` format; all files are gone |
| `create_file_persists_metadata_across_reinit` | Create and close a file; call `fs_init()` to re-read flash; file is still listed |
| `write_read_small` | Write 32 bytes, close, reopen for read; exact bytes returned |
| `write_read_multi_cluster` | A file of 3 clusters + 123 bytes, written in 1000-byte pieces, reads back before and after a reboot; 4 clusters used |
| `fill_until_full_then_delete` | A write bigger than the filesystem is short, the next write returns -1, close commits what was taken; with no free cluster even a 1-byte overwrite fails (copy on write); delete frees everything, also after a reboot |
| `overwrite_copy_on_write` | Overwriting 100 bytes in the middle: other fds see the old file until close, one cluster is taken and the old one freed, a reader opened before the commit continues in the new file |
| `trunc_frees_clusters` | Truncating a 3-cluster file to 10 bytes leaves one cluster used |
| `read_at_eof_returns_zero` | Reading past end-of-file returns 0, not an error code |
| `delete_removes_file_from_directory` | `fs_delete` removes the file; directory listing is empty |
| `delete_reclaims_directory_slot` | Creating a file with a previously deleted name succeeds |
| `max_files_limit` | Creating `FS_MAX_FILES` files all succeed; creating one more returns -1 |
| `file_name_at_max_length_boundary` | A name of `FS_NAME_MAX - 1` characters stores and is found correctly |
| `file_name_too_long_rejected` | A name of `FS_NAME_MAX` characters (or empty, or `/`) fails to open, creates nothing, and does not alias its 15-char prefix; `fs_delete` of it reports not found (#7) |
| `trunc_clears_file_content` | Write data; reopen with `O_TRUNC` and close without writing; file size is 0, and still 0 after `fs_init()` re-reads flash (#18) |
| `append_extends_file` | Write N bytes, close; reopen with `O_APPEND`; write M bytes; total size is N+M and content is contiguous |
| `append_across_cluster_boundary` | Appending past a part-full last cluster keeps the first cluster (not copied), grows the chain, leaks nothing |
| `write_to_rdonly_fd_fails` | `fs_write` on a read-only fd returns -1 |
| `open_missing_file_without_creat_fails` | Opening a missing file read-only, or for writing without `O_CREAT` (also with `O_TRUNC` or `O_APPEND`), or a NULL name fails and creates nothing; the write buffer stays free |
| `delete_missing_file_fails` | `fs_delete` of a missing, empty, NULL or prefix name returns -1 and leaves other files alone; a second delete of a file returns -1 |
| `bad_fd_read_write_close_fail` | read, write and close on -1, `FS_MAX_OPEN_FDS`, 1000, a never-opened and a closed fd return -1 |
| `fd_table_full_refuses_then_recovers` | `FS_MAX_OPEN_FDS` opens succeed; one more (or a create) fails and leaves no file; closing one makes room |
| `scratch_owner_single_writer_enforcement` | A second write-mode open while the first is still open returns -1; after the first is closed (even with nothing written) the next write open succeeds |
| `reopen_resets_position_to_zero` | Closing and reopening a file for read starts at byte 0 regardless of how far the previous fd read |
| `metadata_change_keeps_pending_write` | While one file is open for writing, creating another file and deleting a third (both commit the directory) must not disturb its unsaved data |
| `v2_filesystem_converted` | A version-2 filesystem (one sector per file) keeps every file, size and data: in place with 4 KB clusters, copied past the old files with 8 KB ones; the new directory goes to copy B, so sector 0 keeps the old one until the next commit; no second conversion |
| `v1_and_other_max_files_converted` | A version-1 table converts; a version-2 table from a build with fewer slots drops the entries past its end, one with more slots keeps the valid ones (#31) |
| `v3_other_max_files_converted` | A version-3 directory with fewer slots drops the entries past its end and frees their clusters |
| `other_cluster_size_formats` | A directory recording another cluster size is formatted, and the format is what mounts next |
| `broken_chain_dropped` | A chain that loops is dropped at mount and its clusters freed, the other file kept; a table copy whose CRC fails is not used |
| `power_cut_during_write` | A power cut after every possible number of flash writes during an overwrite-and-grow, then a reboot: the file is the old or the new one, whole, another file is untouched, and no cluster leaks; both outcomes occur |
| `power_cut_during_delete` | After a cut during a delete the file is whole or gone |
| `reader_sees_committed_file_during_write` | While an append is pending, `fs_list` and another fd see the committed 3 bytes, not the writer's new size; after close all 12 are visible (#31) |
| `deleted_file_fd_goes_stale` | fds open on a deleted file keep their slots (a new file gets another), fail reads and writes, and close cleanly; the same after `fs_format` (#8) |
| `close_programs_only_used_pages` | A 10-byte file programs one page; the rest of its sector stays erased (#39) |

> **Note on single-writer behaviour**: `fs.c` uses a single 4 KB write buffer and one set of writer state, so only one file can be open for writing at a time (a documented teaching imperfection).  `fs_close()` on the writer's fd always releases them, whether or not anything was written.  Until that close commits the data, every other fd and `fs_list()` see the file as it is on flash.

---

### 4 — `test_vfs` (17 tests) — VFS routing layer

**Source**: `tests/vfs/test_vfs.c`  
**Module under test**: `src/kernel/vfs.c`  
**Mocks**: `tests/vfs/mock_dev.c`, `tests/vfs/mock_fs.c`

The device mock (`mock_dev.c`) returns success for all operations (`dev_open` fails while `mock_dev_fail_open` is set) and exposes `mock_dev_open_calls`, `mock_dev_close_calls`, and `mock_last_dev_opened` counters so tests can verify VFS dispatching.  The filesystem mock (`mock_fs.c`) returns incrementing fd values from `fs_open` (-1 while `mock_fs_fail_open` is set) and exposes `mock_fs_open_calls` and `mock_fs_close_calls`.

Each test calls `vfs_reset()` (helper in the test file) which calls `vfs_init()` to re-register the four standard device mounts (`/dev/console`, `/dev/timer`, `/dev/flash`, `/dev/gpio`) and resets both mock call counters.

| Test | What it verifies |
|---|---|
| `dev_open_calls_device_layer` | Opening `/dev/console` invokes `dev_open` with `DEV_CONSOLE` |
| `file_open_calls_fs_layer` | Opening a non-device path invokes `fs_open` |
| `fd_table_exhaustion` | Opening `VFS_MAX_OPEN` fds all succeed; the next returns -1 |
| `close_reclaims_fd_slot` | Closing one of a full table of fds allows another open to succeed |
| `invalid_fd_read_write_close_return_minus_one` | `fd = -1` and `fd = VFS_MAX_OPEN` all return -1 for read, write, and close |
| `null_path_open_returns_minus_one` | `vfs_open(NULL, …)` returns -1 |
| `double_close_second_returns_minus_one` | Closing the same fd twice: second close returns -1 |
| `dev_close_calls_device_layer` | `vfs_close` on a device fd increments `mock_dev_close_calls` |
| `file_close_calls_fs_layer` | `vfs_close` on a file fd increments `mock_fs_close_calls` |
| `mount_table_exhaustion` | Adding mounts up to `VFS_MAX_DEV_MOUNTS` succeeds; one more returns -1 |
| `live_owner_fds_are_kept` | `vfs_reap_orphans()` leaves fds of a live process alone |
| `dead_owner_fds_are_reaped` | Once the owner is gone, its file and device fds are closed through `fs_close`/`dev_close` and become invalid |
| `reused_pid_fds_are_reaped` | Same PID with a new serial (the PID was reused) counts as gone |
| `open_reaps_orphans_first` | A full table owned by a dead process does not block `vfs_open()` |
| `failed_open_returns_minus_one_and_keeps_no_fd` | When `fs_open` or `dev_open` fails, `vfs_open` returns -1 and all `VFS_MAX_OPEN` slots stay free |
| `device_path_must_match_exactly` | `/dev/con`, `/dev/console2`, `/DEV/console`, `dev/console`, `/dev/` and `""` go to the filesystem, never to a device |
| `mount_null_path_returns_minus_one` | `vfs_mount_dev(NULL, …)` returns -1; a new path mounts and opens its device |

---

### 5 — `test_task` (11 tests) — TIDs and the thread table

**Source**: `tests/task/test_task.c`  
**Module under test**: `src/kernel/task.c`, which the test includes, so that it can set `next_tid`  
**Mocks**: in the test file: a counting `kmalloc`/`kfree`, and locks and a scheduler that do nothing

Threads are created and freed but never run. Built with the address and undefined-behaviour sanitizers.

The suite is built and run twice: `test_task` with the default 32 slots, and `test_task_24` with 24. When the table size is not a power of two, the slot order jumps where the TIDs wrap.

| Test | What it verifies |
|---|---|
| `first_tids_count_up_from_1` | TIDs are 1, 2, 3, … |
| `tids_nobody_has_are_not_found` | 0, a TID not given out yet, another TID of a used slot and -1 find nothing and kill nothing |
| `tid_of_an_ended_thread_never_means_another` | An old TID finds nothing once its slot holds another thread |
| `tids_of_busy_slots_are_skipped` | The next TID is the first one whose slot is free |
| `full_table` | `MAX_THREADS` threads fit, the next fails without leaking its stack, and the one slot then freed is found |
| `tids_wrap` | After 2³¹ − 1 the numbers start again at 1, never 0 or negative and never that of a live thread |
| `the_last_free_slot_is_found_across_the_wrap` | The same with one free slot, for every slot and every distance from the wrap |
| `process_ends_with_its_last_thread` | The PCB is freed with the last thread |
| `process_creation_refusals` | `task_create_process` refuses PID 0, a PID in use and a full table; unknown PIDs are not found and `task_kill_process` of one returns false |
| `alloc_pid_ranges` | `task_alloc_pid` gives 0 for an unknown range, stays inside its range, and never hands out a live PID |
| `thread_creation_refusals` | A stack under `MIN_STACK_SIZE` and a process being killed are refused without writing `tid_out` or leaking the stack; `MIN_STACK_SIZE` itself is accepted |

---

### 6 — `test_bt` (8 tests) — names of Classic Bluetooth devices

**Source**: `tests/bt/test_bt.c`  
**Module under test**: `src/kernel/bluetooth.c`, which the test includes, so that a fake BTstack and clock can replace the stubs of `bluetooth.h`

The fake radio accepts one name request at a time, like the real one. The tests send the events and move the clock.

| Test | What it verifies |
|---|---|
| `devices_found_while_one_is_asked_get_names_too` | Each device is asked once, in turn, and gets its own name (#9) |
| `nothing_to_ask_means_no_extra_wait` | A name in the inquiry response needs no request, and the scan ends with the inquiry |
| `scan_waits_for_the_last_name` | The scan is not done while names are missing |
| `scan_does_not_wait_for_ever` | It ends after `BT_NAME_WAIT_US`, and then nobody else is asked |
| `a_device_that_does_not_answer_holds_up_nobody` | The next device is asked, and the first not again |
| `request_left_over_from_the_last_scan` | A new scan waits its turn behind it |
| `scan_right_after_one_that_was_cut_short` | It gets an inquiry of its own, and the end of the old one does not end it |
| `continuous_scan_asks_one_by_one_too` | The same queue in continuous mode, until the scan stops |

---

### 7 — `test_scanbuf` (5 tests) — the scan triple buffer

**Source**: `tests/scanbuf/test_scanbuf.c`  
**Module under test**: `src/kernel/scanbuf.c` (no mocks: it only rotates three indexes)

| Test | What it verifies |
|---|---|
| `init_roles` | After init, fill, ready and held are three different lists and nothing is ready |
| `take_with_nothing_ready` | A take before any publish hands over nothing |
| `publish_then_take_hands_over_filled_list` | The list filled before a publish is the one the next take hands to the reader |
| `slow_consumer_counts_dropped_windows` | Publishing over a window nobody took counts it in `dropped` |
| `roles_stay_distinct_over_random_sequence` | Over a long random mix of publishes and takes, fill, ready and held never name the same list |

---

### 8 — `test_dhcpd` (6 tests) — the access point's DHCP server

**Source**: `tests/dhcpd/test_dhcpd.c`  
**Module under test**: `src/kernel/dhcpd.c`, the packet half of the server (no lwIP, locks or clock, so no mocks). Built with the address and undefined-behaviour sanitizers.

The test builds DHCP packets for made-up computers and passes the list of computers that have joined, as `wifi_ap.c` does.

| Test | What it verifies |
|---|---|
| `a_computer_joins` | DISCOVER/OFFER/REQUEST/ACK gives .10, with server id, mask and lease time but no gateway or DNS; each computer keeps its own address |
| `a_remembered_address` | A REQUEST for a free address is granted; one that is taken, on another network, the server's own or outside the range is refused; a request for another server is ignored |
| `more_computers_than_addresses` | No address for a ninth computer while all 8 are joined; the lease of the computer that left and has been quiet longest is reused first; a released one is reused (#52) |
| `who_joined_is_not_known` | Before the list of joined computers is known, no lease is taken from another computer, but a computer still gets its own |
| `a_declined_address` | A declined address is offered again only when it is the last one left, and nobody can request it (#52) |
| `damaged_packets` | 200 000 cut or garbled packets, with and without a joined list, never read outside the packet |

---

### 9 — `tools` — the Python tools

**Source**: `tests/tools/test_tools.py` (Python `unittest`, 15 tests). Run by `./build tests` when pyserial is installed.

It tests what needs no board: `console.py` (finding the port, TCP keepalive for `--host`, sending keys, logging, uploads, a board lost mid-session), `mkimage.py` (output names) and `mem_report.py` (sizes, the end of flash, refusing a file that is not a map, finding the newest map).

---

## Test file layout

```
tests/
├── CMakeLists.txt          Standalone host CMake project
├── compile_flags.txt       clangd include-path hint (editor LSP only)
├── framework.h             Minimal BEGIN_TEST / CHECK / END_TEST / SUMMARY macros
├── mem/
│   └── test_mem.c          Heap allocator tests
├── sync/
│   ├── mock_sched.c        Scheduler stubs (current_tcb, sched_block/unblock/yield,
│   │                       mock_yield_hook, lock_deadlock_panic for PICOOS_LOCK_DEBUG)
│   └── test_sync.c         Sync primitive tests + deadlock detection tests
├── task/
│   └── test_task.c         TID and thread table tests
├── bt/
│   └── test_bt.c           Bluetooth name tests, with a fake BTstack
├── scanbuf/
│   └── test_scanbuf.c      Scan triple-buffer tests
├── dhcpd/
│   └── test_dhcpd.c        DHCP server tests
├── tools/
│   └── test_tools.py       Tests of the Python tools (unittest)
├── fs/
│   ├── mock_flash.h        RAM-backed flash interface
│   ├── mock_flash.c        malloc buffer + flash_range_erase/program implementations
│   └── test_fs.c           Filesystem tests
└── vfs/
    ├── mock_dev.h / .c     Device-layer call-counting stubs
    ├── mock_fs.h / .c      Filesystem-layer call-counting stubs
    └── test_vfs.c          VFS routing tests
```

---

## Hardware test suite (`hwtest/`)

`python3 hwtest/run.py` flashes a kit (`picotool load <kit> --force`, newest
`kits/picowos_D-v*.uf2` by default) onto an attached board and runs the tests
in `hwtest/test_*.py` through the USB shell. The device side is the `hwtest`
app (`src/apps/hwtest.c`, `run hwtest <mode>`), which runs sequences too
tight to time from the host. `test_30_stacks.py` runs the apps and reports
each thread's peak stack use with a suggested `app_table[]` `stack_size`.
`hwtest/README.md` explains how the host stays in step with the shell, and
how to add tests.

---

## On-device tests (pico_w / pico2_w)

The access point's DHCP server and the WiFi console are tested over the radio by hand:
see [wifi-ap-testing.md](wifi-ap-testing.md).

Some bugs only show up with real hardware: two cores and real radio interrupts.
These tests are built-in apps that you run from the shell on a board with a CYW43 chip.

### `scantest` — WiFi/BT scan-result buffers

Scan results are written by the CYW43 async context, a low-priority IRQ on core 0.
Threads on either core read them with `wifi_copy_scan_results()` /
`bt_copy_scan_results()`. `scantest` checks that those reads never see a torn entry
(see `docs/imperfections.md` §10).

**Build and flash.** `./build wifi` builds the six WiFi-enabled variants (`picow` and
`pico2w`, each with ND / D / D2 display options) into `kits/`. It also builds two
fault-injection test images, `picowos_INJ-v<ver>.uf2` and `pico2wos_INJ-v<ver>.uf2`
(see below):

```bash
./build wifi
# flash the image for your board, e.g. kits/picowos-v<ver>.uf2 or kits/pico2wos_D-v<ver>.uf2
```

`scantest` is in every WiFi build (`PICOOS_HAS_WIFI` and `PICOOS_INCLUDE_DEMO_APPS`).
The BT phase is compiled in only when `PICOOS_BT_ENABLE` is on, which is the default.

**Run it**, either from the shell:

```
run scantest          test the copy-out API
run scantest raw      run the same checks against the deprecated pointer getters
```

or from the host, which exits 0 on PASS and 1 on FAIL or timeout:

```bash
python3 tools/scantest.py              # auto-detects the Pico
python3 tools/scantest.py --raw --log scantest.log
```

Close any other console on the port first. Don't run other scans while it runs
(`wifi scan`, `bt scan`, netmon): readers can't tell another scan's reset from a race.

**What it does.** It runs 5 WiFi scans, then 3 BT scans, then the continuous-mode checks (about 75 s in all). During
each phase, one reader thread is pinned to each core. Each reader snapshots the results
in a tight loop and counts:

| Counter | Meaning |
|---|---|
| `bad` | An entry is malformed: unterminated SSID/name, WiFi channel outside 1–14, RSSI outside −127..0, all-zero BT address, unknown type/class |
| `regressed` | The result count went down within one scan |
| `changed` | An entry already seen changed within one scan. RSSI is ignored, since repeat reports refresh it in place, and a BT name may go from empty to set, once |
| `skipped` | Snapshot discarded because a scan start overlapped it. Not an error |

The coordinator also checks the API contract. A second `wifi_scan()` while one is running
must return `WIFI_ERR_BUSY`, and a second `bt_scan()` must return -1; if either wiped the
buffer, the readers' `regressed` count goes up. The copy functions must reject a NULL
buffer or a negative `max` and must truncate to `max`.

**Continuous mode.** In copy mode (not `raw`), a last phase per radio runs
`wifi_scan_start()` / `bt_scan_start()` for 10 windows. It checks that window numbers
increase, that every entry is well formed, that no window is longer than
`WIFI_WINDOW_MAX_MS` / `BT_WINDOW_MS` plus 50 ms, that a second start and a one-shot scan
are refused, that `*_scan_wait(NULL)` returns ARG and `*_scan_wait()` after stop returns
STOPPED, and that callback mode delivers windows for 3 s on its own thread. It prints the
longest window and the average count, which is the number to watch when tuning the WiFi
dwell times in `wifi.c`. These checks add a `cont:` line to the summary. On `_INJ` images
they still pass: a slot that is poisoned mid-fill sits in the fill list, which no reader
can see until it is published.

**Reading the result.** It ends with one line, `[scantest] RESULT: PASS` or `FAIL`.
A `WARNING: a phase saw no results` line means there were no APs or BT devices in range,
so that phase couldn't exercise the race. Run it somewhere with radio traffic, or with a
phone advertising over BLE nearby.

**Proving the test can fail (`_INJ` images).** On normal firmware, `raw` mode usually
passes too. Writers fill a slot before publishing it, which removes most tearing even
without the lock, so a clean `raw` run doesn't show that the checks work. The `_INJ`
images are built with `-DPICOOS_SCAN_RACE_INJECT=ON`. That restores the old bug: each
slot is published first, then filled with `0xFF` (so its string is unterminated and its
fields are out of range), held for 50 µs, and only then filled with real data. On an
`_INJ` image:

| Command | Expected |
|---|---|
| `run scantest raw` | `RESULT: FAIL`, with `bad` counts, mostly on the core 1 reader |
| `run scantest` | `RESULT: PASS`. The copy runs under the lock, so it never sees a slot mid-fill |

Getting both results shows that the checks catch the race and that the lock prevents it.
Never use an `_INJ` image for anything else. The app prints a `TEST BUILD` line when it
runs on one.

**Reader duty cycle.** Readers call `sys_yield()` every 32 snapshots rather than
sleeping. The first version slept, so its readers were idle more than 99% of the time and
barely overlapped the radio IRQ. (Before v0.5.4 a sleeper also ran again only at the next
10 ms slice boundary.)

---

## Lock deadlock detection (`PICOOS_LOCK_DEBUG`)

The `PICOOS_LOCK_DEBUG` build option adds timeout-based deadlock detection to every blocking lock primitive.  It is **off by default** in firmware builds and **on** in the `test_sync` host build.

### Enabling in a firmware build

```bash
# Build the pico_w + Display Pack variant with deadlock detection:
cmake -B builds/picow_D \
      -DPICO_BOARD=pico_w \
      -DPICOOS_DISPLAY_ENABLE=ON \
      -DPICOOS_LOCK_DEBUG=ON \
      -DPICOOS_LOCK_TIMEOUT_MS=5000   # optional — default is 5000 ms
make -j$(nproc) -C builds/picow_D
```

When any lock wait exceeds `PICOOS_LOCK_TIMEOUT_MS`, the system prints:

```
!!! DEADLOCK DETECTED !!!
  Lock     : mutex
  Waiting  : TID 3 "shell"  at shell/shell.c:156  (> 5000 ms)
  Holder   : TID 1 "wifi-poll"  at kernel/sync.c:142
System halted. Reboot required.
```

and repeats it every 3 seconds (see "When the system stops" in `docs/picoOS_API.md`).

A debug build adds a line to `info`: `Lock debug: on, 5000 ms timeout`.

### On hardware

`hwtest/run.py --kit <debug kit> --slow` runs the whole hardware suite on a debug build: it shows that normal waits do not trip the detector. The runner sees `Lock debug: on` in `info` and adds the `lockdebug` feature, which enables `test_90_panic.test_deadlock_report`. That test runs `run hwtest deadlock`, a mode built only into debug builds: one thread keeps a mutex, a second blocks on it, and the test checks that the report names the waiter, the holder and the line of each `kmutex_lock()`. Build the kit in its own directory, for example:

```bash
cmake -B builds/pico2w_LOCKDBG -DPICO_BOARD=pico2_w -DPICOOS_DISPLAY_ENABLE=OFF -DPICOOS_LOCK_DEBUG=ON
make -j$(nproc) -C builds/pico2w_LOCKDBG
python3 hwtest/run.py --kit builds/pico2w_LOCKDBG/src/pico2wos-v<ver>.uf2 --slow
```

### How it works

| Mechanism | Covers |
|---|---|
| **Spinlock spin-loop timeout** | `spinlock_irq_acquire()` on a lock whose state is a word in RAM (all primitives, and spinlocks without a hardware lock of their own) has a `time_us_64()` deadline and calls `lock_deadlock_panic()` if it expires. On a lock that owns a hardware spinlock a core spins without a timeout |
| **SysTick BLOCKED-thread scanner** | Every 1 ms SysTick checks all `THREAD_BLOCKED` threads; if any has `blk_time_us` set and has waited longer than the threshold, it sets a victim pointer and pends PendSV |
| **`sched_next_thread()` check** | Called from PendSV with PRIMASK set (same environment as `stack_overflow_panic`); reads the victim pointer and calls `lock_deadlock_panic()` before returning |

### Per-call-site information

When `PICOOS_LOCK_DEBUG` is defined, the public lock API is replaced by macros that inject `__FILE__` and `__LINE__` at each call site:

```c
// sync.h (debug build only):
#define kmutex_lock(m)   kmutex_lock_dbg(m, __FILE__, __LINE__)
// etc. for ksemaphore_wait, event_flags_wait, mqueue_send, mqueue_recv
```

Each `_dbg` variant runs the same wait loop as its plain function (`mutex_lock_at()`, `semaphore_wait_at()`, … in `sync.c`), passing the caller's file and line. Before the thread blocks, `note_block()` records on its TCB:

| Field | Contents |
|---|---|
| `blk_time_us` | Absolute timestamp when blocking began (`time_us_64()`) |
| `blk_file` / `blk_line` | Source location of the blocking lock call |
| `blk_what` | Lock type tag: `"mutex"`, `"semaphore"`, `"event_flags"`, `"mqueue_send"`, `"mqueue_recv"` |
| `blk_holder_tid` | TID of the current lock holder at block time |
| `blk_holder_file` / `blk_holder_line` | Where the holder acquired the lock |

`blk_holder_*` is set only for a mutex (-1/NULL/0 otherwise). `note_unblock()` clears `blk_time_us` each time the thread is woken.

---

## Python checks

```bash
./build lint
```

This runs pylint and mypy on all Python code (`tools/`, `hwtest/`, `docs/book/`
and `tests/tools/`), and fails if either reports anything. The settings are in
`pyproject.toml`: mypy runs in strict mode, so every function needs types.

To install what it needs:

```bash
sudo apt install pylint mypy python3-serial python3-pil      # Debian, Raspberry Pi OS
pip install pylint mypy pyserial types-pyserial pillow       # or in a virtual environment
```

### Exceptions to pylint

Code should pass without exceptions. These are the only ones, and each has a
reason. The first is a rule in `pyproject.toml`. The others are `# pylint: disable`
comments that cover only the lines that need them. pylint also reports a comment
that is no longer needed (`useless-suppression`).

| Message | Where | Why |
|---|---|---|
| `missing-function-docstring` | every `test_*` function | The name says what is checked. Tests that need more explanation have a docstring anyway. Private names (`_name`) are exempt by pylint's own default |
| `wrong-import-position` | `hwtest/pico.py`, `tests/tools/test_tools.py` | They use modules from `tools/`, which is not a package, so they must add it to `sys.path` before the import. In `pico.py`, `serial` is imported after `console`, which prints how to install pyserial if it is missing |
| `too-many-instance-attributes` | `Pico` in `hwtest/pico.py` | One object stands for one board: its settings, its port, and the state it shares with the reader thread. Splitting it would only move the attributes |
| `consider-using-with` | `Tee` in `tools/console.py`, the log in `hwtest/pico.py`, both `setUp()` in `tests/tools/test_tools.py` | The file or directory must stay open after the function returns. `close()`, `shutdown()` and `addCleanup()` close them |
| `broad-exception-caught` | `run_test()` in `hwtest/run.py` | A mistake in one test must be reported as ERROR and not stop the other tests, whatever it raises |
| `protected-access` | `tests/tools/test_tools.py` | It tests `_wait_for_connection()` and `_forward_keys()`, which have no public function around them that runs without a board |
| `super-init-not-called` | `FakePort` in `tests/tools/test_tools.py` | It stands in for `TcpSerial`, whose constructor would open a network connection |

To add an exception, put the comment on the line that needs it, say why there,
and add a row here.

---

## Adding a new test

### Adding a test case to an existing suite

1. Write a `static void test_<name>(void)` function in the relevant `test_*.c` file.
2. Use `BEGIN_TEST(<name>)` at the top and `END_TEST()` at the bottom.
3. Assert conditions with `CHECK(condition, "failure message")`.
4. Add the function call to `main()` before `SUMMARY()`.

```c
static void test_my_new_case(void)
{
    BEGIN_TEST(my_new_case);
    kmem_init();

    void *p = kmalloc(128);
    CHECK(p != NULL, "128-byte alloc must succeed");
    kfree(p);

    END_TEST();
}
```

### Adding a new test suite

1. Create a `tests/<subsystem>/` directory.
2. Write a `test_<subsystem>.c` file following the pattern above.
3. Write any mock/stub files needed to satisfy hardware or scheduler dependencies.
4. Add a new `add_executable` + `add_test` block to `tests/CMakeLists.txt` following the existing pattern.

When `HOST_TEST` compile-time dependencies are needed (e.g., redirecting XIP reads to a RAM buffer), add them via `target_compile_definitions` in `CMakeLists.txt` rather than modifying production source files.
