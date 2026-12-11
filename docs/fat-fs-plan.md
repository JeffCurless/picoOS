# Plan: FAT-style filesystem (files larger than 4 KB) — picoOS 0.8.0

**Status:** implemented in 0.8.0 (2026-12-10), with the changes below. The rest of this
file is the original draft, kept as history; `src/kernel/fs.h`/`fs.c`, `docs/picoOS_API.md`
§7 and book chapter 12 describe what was built.

## As built (changes from the draft)

- **The table is one 4 KB sector** (at most 2040 clusters). Big regions use bigger
  clusters: `FS_CLUSTER_SECTORS` is computed by CMake, 1 on Pico/Pico 2, 2 on the
  Pico Plus 2 W (15 MB, 1916 clusters of 8 KB). The region ends 12 KB before the end
  of flash: BTstack's flash bank is there (found on hardware; it wiped the table copies). New board `pico2pw` (`./build plus`).
- **Two copies of the directory and of the table**, each with a sequence number and a
  CRC-32. Layout: directory A in sector 0, data, then directory B, table A, table B.
  A commit writes the table to its spare copy, then the directory to its spare copy;
  the directory names its table (`table_seq`), so the directory write is the single
  commit point. The draft's step 4 (a second FAT write to free old blocks) is gone:
  the new table already has them free, and it only counts with the new directory.
  So a commit is 2 metadata erases, not 3, and a crash leaks nothing.
- Mount still runs the fsck (drops broken chains, frees orphans in RAM). Orphans
  now come only from a crash while a write is open and another file is deleted.
- v1/v2 conversion: in place with 4 KB clusters; with 8 KB clusters each file is
  copied into a cluster past the old ones. Another cluster size formats.
- RAM (static): ~7.7 KB RP2040, ~11.5 KB RP2350, ~16 KB Plus 2 W (API doc table).

## Context

Today every file owns exactly one 4 KB sector: file *i* lives in sector *i*+1 of
the FS region (`FILE_FLASH_OFFSET(n)` in `src/kernel/fs.c`), so `FS_MAX_FILE_DATA`
is 4096 and most of the 1 MB / 3 MB region is never used (only 64/127 sectors).
With the Pico Plus 2 W (16 MB flash) in hand, the user wants a FAT-like design:
an allocation table whose entries link each data sector to the next, a
directory whose entry points at the first sector of a chain, and a data area.

Decisions made with the user:
- **All boards** get the new FS (one code path). A Plus 2 W build variant with a
  bigger `FS_FLASH_SIZE` is separate, later work.
- **Convert existing filesystems in place** (config.txt etc. survive).
- **Copy-on-write commits**: readers keep seeing the old file until close; a
  crash leaves the old file intact.

## On-flash layout (format version 3)

```
sector 0                : header + directory   (fs_superblock_t, as now)
sectors 1 .. D          : data blocks 0 .. D-1
last FAT_SECTORS sectors: allocation table, one uint16_t per data block
```

- Data block *d* is at sector *d*+1. **Old file *i* already sits in data block
  *i*,** so v1/v2 → v3 conversion is metadata only. The FAT goes at the *end*
  of the region for exactly this reason: the old FS never touched those sectors.
- `D = FS_SECTORS - 1 - FAT_SECTORS`, `FAT_SECTORS = ceil(D*2/4096)`, computed as
  macros from `FS_FLASH_SIZE`. RP2040: D=254, FAT 508 B. RP2350: D=766, FAT
  1.5 KB. A 15 MB Plus 2 W region: D≈3836, 2 FAT sectors, ~7.5 KB.
- FAT values: `FS_FAT_FREE 0xFFFF` (= erased flash, so an erased FAT is all
  free), `FS_FAT_EOC 0xFFFE` (end of chain), anything else = next block.
  `_Static_assert(D < 0xFFF0)`.
- `fs_entry_t` keeps its 32 bytes and fields: `start_block` = first block
  (`FS_FAT_EOC` for an empty file), `block_count` = chain length, `size`.
  `ls` and other `fs_list` users don't change.
- Header gains `data_blocks` (uint32): 20 + 127×32 = 4084 ≤ 4096. It records the
  geometry, so a build with a different `FS_FLASH_SIZE` (the future Plus 2 W
  variant) knows where the old FAT was.

## RAM state (`src/kernel/fs.c`)

| Item | RP2040 | RP2350 |
|---|---|---|
| Directory mirror (unchanged) | 2 KB | 4 KB |
| `fat_ram[D]` mirror | 0.5 KB | 1.5 KB |
| `fs_buffer` one-block write buffer (unchanged) | 4 KB | 4 KB |
| Writer's `wchain[D]` (logical → physical block) + `wnew` bitmap | 0.5 KB | 1.6 KB |
| Mount reachability bitmap | 32 B | 96 B |

The total cost is about +1 KB on RP2040 and +3 KB on RP2350. Still one writer at a
time: that teaching point stays.

## Operations

- **Allocate**: `fat_alloc()` does a first-fit linear scan for `FS_FAT_FREE` and
  marks the block `FS_FAT_EOC` in RAM (the O(n) scan is a new imperfection).
- **Open for write**: walk the file's chain into `wchain[]` (or leave it empty
  with `O_TRUNC`), and set `scratch_size`. No flash I/O.
- **Write**: if `pos` is outside the buffered block, flush the buffer first
  (below). Then load logical block *k* into `fs_buffer`: from XIP if
  *k* < `wblocks`, otherwise fill it with 0xFF. The first time a buffered block
  becomes dirty, **reserve its new sector at once** (`fat_alloc`). If the FS is
  full, return a short count or -1, so "disk full" shows at `write()`, not at
  `close()`. COW means even overwriting needs one free block.
- **Flush buffer** (block change, or close): erase the reserved sector, program
  the pages that hold data, and set `wchain[k]` = new sector. If `wchain[k]`
  was itself new in this session (`wnew`), free it at once.
- **Close (commit)**, in an order that is safe after a crash:
  1. Flush the buffer.
  2. Link `wchain[0..n-1]` in `fat_ram`; the old chain is still marked in use.
     Flush the FAT.
  3. Set the entry's `start_block`, `block_count` and `size`, then flush the
     directory. ← **commit point**
  4. Free the old blocks that are no longer in `wchain`, then flush the FAT.

  A crash before step 3 leaves the old file plus orphaned blocks. A crash
  before step 4 leaves the new file plus orphans. Mount reclaims the orphans in
  both cases.
  After the commit, every reader fd on that file drops its cached block, so it
  re-walks from its `pos` and never reads a freed sector. This keeps today's
  semantics: readers see the new data after close.
- **Read**: each fd caches `(blk_idx, phys)`, so a sequential read follows one
  link per 4 KB. A random position walks from `start_block`. That is O(n),
  like real FAT, and becomes another imperfection. The writer's fd reads
  through `wchain`/`fs_buffer`.
- **Delete**: free the chain in RAM, then flush the directory first and the FAT
  second. Unlike today, there is no data-sector erase: a sector is erased when
  it is next allocated.
- **Abort** (a stale writer, or `fds_go_stale`): free the blocks marked in
  `wnew`.
- **Format**: erase the directory sector and the FAT sectors only.
- **Mount** (`mount()`, extended):
  - **v1/v2**: keep the existing entry checks (`entry_valid`: `start_block ==
    idx`, `block_count == 1`). Build an all-FREE FAT with `FAT[i] = EOC` for
    each kept file, then write FAT, then the v3 header. Print the conversion
    line, as now.
  - **v3, same `data_blocks`**: load the FAT into RAM.
  - **v3, different `data_blocks`**: read the old FAT at its old location. Keep
    files whose chains fit the new range and drop the rest, with a message.
  - **Always** run a consistency pass. Walk each entry's chain with a loop
    guard of ≤ D steps, and mark the blocks reached. A broken chain or a
    `block_count`/`size` mismatch drops the file. Every non-free block that was
    not reached becomes FREE. Flush if anything changed. This is the "fsck" that
    makes copy-on-write safe, and it is worth a teaching paragraph.
- **New API**: `uint32_t fs_free_bytes(void)`. `ls` prints a footer with the
  used and free totals.
- Remove `FS_MAX_FILE_DATA`. A file is limited by free space. `size` stays
  `uint32_t`.

## Files to change

- `src/kernel/fs.h`:
  - layout comment, FAT constants and geometry macros
  - `fs_superblock_t.data_blocks`, `FS_VERSION 3`
  - `fs_free_bytes()`, updated API comments (write limits, delete)
- `src/kernel/fs.c`: most of the work.
  - Reuse `fs_flash_safe`, `flash_erase_sector`, `flash_program`,
    `superblock_flush`, `fds_go_stale`, `entry_valid`, `name_valid` and
    `find_file`.
  - Add `fat_alloc`, `fat_free_chain`, `fat_flush`, `block_xip_ptr(blk, off)`,
    `wbuf_flush` and `fd_seek_block`.
- `src/shell/shell.c`: `ls` footer with the free space.
- `tools/console.py`: drop `FILE_MAX = 4096`. Fail on the device's short-write
  or error reply instead.
- `hwtest/test_15_upload.py`:
  - "a file over 4096 bytes" now succeeds
  - add a large-file round trip, for example 20 KB with a checksum via `cat`
  - add a fill-until-full case, then `rm`, and check the space comes back
- `tests/fs/mock_flash.c`: the buffer covers the whole `FS_FLASH_SIZE`.
- `tests/CMakeLists.txt`: a small test `FS_FLASH_SIZE`, for example 32 sectors,
  so the "FS full" cases run fast.
- `tests/fs/test_fs.c`: replace the 4 KB-limit tests. New cases:
  - multi-block write/read across block boundaries
  - append across a boundary
  - overwrite keeps the old data visible to a reader until close
  - O_TRUNC frees blocks
  - delete returns blocks
  - FS-full short write
  - v2 → v3 conversion keeps files
  - crash simulation: snapshot the mock flash after step 2 and after step 3 of
    close, then remount; there must be no lost file and no leaked block
  - geometry change
  - a corrupt chain (a loop) is dropped
- `src/CMakeLists.txt`: version 0.8.0.

## Docs (release routine)

- `docs/picoOS_API.md` (FS section and constants tables)
- `docs/design.md`
- `docs/application.md`
- `docs/imperfections.md`:
  - rewrite #5
  - add first-fit sector scan, O(n) chain walk to seek, no wear levelling, and
    metadata erased on every close
  - fix the SRAM table
- `docs/testing.md`
- CLAUDE.md fs bullet and SRAM table
- Book chapter 12 "The Flash Filesystem": new layout diagram, chains, COW
  commit order, mount fsck. Then `build_toc_index.py` and all three PDFs.
- `commit.txt` with "Tested:" and "Not tested:"

## Verification

1. `./build tests`: the new `test_fs` cases pass under ASan/UBSan.
2. `./build && ./build wifi` gives 14 kits; `./build lint` passes.
3. Conversion on hardware: on a board running 0.7.4 with config.txt plus a few
   files, flash 0.8.0. Check the conversion message, that `ls` and `cat` show
   the files unchanged, and that a reboot mounts cleanly with no second
   conversion.
4. `console.py --upload` a file of about 100 KB, `cat` it back and compare;
   reboot and compare again.
5. Pull USB power during a large upload. After reboot, the old version of the
   file (or no file) is there, and the `ls` free space matches the files
   present (no leak).
6. `hwtest/run.py --slow` on the Pico W + Display Pack (RP2040) and the Pico 2 W
   / Plus 2 W (RP2350).
