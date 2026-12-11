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

#include "fs.h"
#include "vfs.h"    /* VFS_O_* flags */
#include "arch.h"   /* XIP_BASE, flash_safe_execute, multicore helpers */
#include "sync.h"   /* kmutex_t */
#include "sched.h"  /* sched_yield — move to core 0 for flash writes */
#include "../shell/shell.h"   /* shell_print */

#include <stdio.h>

#include <stddef.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

/* =========================================================================
 * Flash layout (format version 3; the diagram is in fs.h)
 *
 * The filesystem occupies FS_FLASH_SIZE bytes of the external QSPI flash,
 * from FS_FLASH_OFFSET (1 MB from the start of flash).  Sectors are counted
 * from there.  A file is a chain of clusters (FS_CLUSTER_SECTORS sectors
 * each): its directory entry names the first, and the allocation table
 * names each one's successor.
 *
 * Reading is zero-copy: flash is memory-mapped via XIP, and the sectors of
 * one cluster are adjacent, so a read copies straight from XIP_BASE +
 * offset, up to a cluster at a time.
 *
 * Writing is copy-on-write.  New data never goes into a cluster that the
 * file on flash uses: the writer takes a free cluster (copying the parts of
 * the old one it does not change), fills it through the 4 KB fs_buffer one
 * sector at a time (erase, then program the pages that hold data), and
 * fs_close() then commits:
 *   1. the last buffered sector;
 *   2. the table, into the copy that is NOT the current one: the new chain
 *      linked, the clusters only the old file used freed;
 *   3. the directory, into its other copy, naming the table of step 2.
 * Step 3 is the commit point.  Mount takes the newest valid directory and
 * the table copy it names, so a crash before step 3 finds the old
 * directory with the old table (the copy step 2 did not touch): the old
 * file, whole, and the new clusters still free.  A crash during a sector
 * write leaves a copy whose CRC fails, and the other copy is used.
 *
 * CRITICAL: During any flash_range_erase / flash_range_program call the
 * CPU must not fetch instructions from XIP.  Core 1 is paused via the
 * multicore lockout mechanism before every flash operation.
 * ========================================================================= */

/* Flash offset of FS sector s, and an XIP pointer to it. */
#define SECTOR_OFFSET(s)  (FS_FLASH_OFFSET + (uint32_t)(s) * FS_BLOCK_SIZE)
#define SECTOR_XIP(s)     ((const uint8_t *)(XIP_BASE + SECTOR_OFFSET(s)))

/* Sector sec (0 .. FS_CLUSTER_SECTORS-1) of cluster c. */
#define CLUSTER_SECTOR(c, sec) \
    (1u + (uint32_t)(c) * FS_CLUSTER_SECTORS + (uint32_t)(sec))

/* The metadata sectors after the data area of a geometry (clusters,
 * sectors per cluster): k = 0 directory copy B, 1 and 2 table copies A, B.
 * A build with another geometry wrote them elsewhere; mount() finds them
 * from the geometry recorded in the directory. */
static uint32_t meta_sector(uint32_t clusters, uint32_t cs, uint32_t k)
{
    return 1u + clusters * cs + k;
}

static uint32_t dir_sector(int slot)
{
    return slot == 0 ? 0u : meta_sector(FS_CLUSTERS, FS_CLUSTER_SECTORS, 0u);
}

static uint32_t table_sector(int slot)
{
    return meta_sector(FS_CLUSTERS, FS_CLUSTER_SECTORS, 1u + (uint32_t)slot);
}

#define NO_CLUSTER    0xFFFFFFFFu
#define NO_CACHE      0xFFFFu
#define DIR_HDR_SIZE  offsetof(fs_superblock_t, files)
#define DIR_MAX_SLOTS ((FS_BLOCK_SIZE - DIR_HDR_SIZE) / sizeof(fs_entry_t))   /* 127 */

_Static_assert(DIR_HDR_SIZE == 32u, "directory header is 32 bytes");

/* Versions 1 and 2 of the superblock: one sector per file, file i in
 * sector i + 1.  Read only, to convert an old filesystem (mount_old()). */
typedef struct {
    uint32_t   magic;
    uint32_t   version;
    uint32_t   file_count;
    fs_entry_t files[];
} fs_superblock_v1_t;

typedef struct {
    uint32_t   magic;
    uint32_t   version;
    uint32_t   file_count;
    uint32_t   max_files;
    fs_entry_t files[];
} fs_superblock_v2_t;

/* The allocation table, as stored in its sector. */
typedef struct {
    uint32_t magic;               /* FS_TABLE_MAGIC                        */
    uint32_t seq;                 /* the directory names it by this        */
    uint32_t crc;                 /* CRC-32 of header + next[], this as 0  */
    uint32_t clusters;            /* entries in next[]                     */
    uint16_t next[FS_CLUSTERS];   /* successor, FS_FAT_EOC or FS_FAT_FREE  */
} fs_table_t;

_Static_assert(offsetof(fs_table_t, next) == FS_TABLE_HDR_SIZE, "table header");

/* =========================================================================
 * Module state
 * ========================================================================= */

/* Mutex protecting all shared filesystem state: open_fds[], the directory
 * and table mirrors, the writer's state and fs_buffer.  Initialized in
 * fs_init().
 *
 * fs_take_lock / fs_give_lock skip locking before the scheduler is running
 * (CURRENT_TCB == NULL) so that fs_init() and fs_format() can be called from
 * main() before sched_start() without accessing scheduler state. */
static kmutex_t fs_mutex;

static inline void fs_take_lock(void)
{
    if (CURRENT_TCB != NULL) { kmutex_lock(&fs_mutex); }
}

static inline void fs_give_lock(void)
{
    if (CURRENT_TCB != NULL) { kmutex_unlock(&fs_mutex); }
}

/* In-RAM mirrors of the directory and the allocation table.
 *
 * The directory mirror holds the committed state only: a file's entry
 * changes when fs_close() commits it, never while a write is pending.  The
 * table mirror is the committed table plus the clusters the writer has
 * taken (marked FS_FAT_EOC, linked from nothing yet); no committed chain
 * changes before the commit.  So readers can walk it at any time, and
 * another file can be created or deleted during a write.
 *
 * flash_range_program() writes whole 256-byte pages from RAM, so both are
 * padded to a page multiple and programmed straight from here.  Neither
 * goes through fs_buffer, which holds the writer's data. */
#define PAGE_ROUND(n)  (((n) + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE * FLASH_PAGE_SIZE)
#define SUPERBLOCK_PROG_SIZE  PAGE_ROUND(sizeof(fs_superblock_t))
#define TABLE_PROG_SIZE       PAGE_ROUND(sizeof(fs_table_t))

_Static_assert(TABLE_PROG_SIZE <= FS_BLOCK_SIZE, "table must fit in one sector");

static union {
    fs_superblock_t sb;
    uint8_t         pages[SUPERBLOCK_PROG_SIZE];   /* tail is don't-care */
} superblock_store;

static union {
    fs_table_t t;
    uint8_t    pages[TABLE_PROG_SIZE];
} table_store;

static fs_superblock_t *const superblock_ram = &superblock_store.sb;
static fs_table_t      *const fat            = &table_store.t;

/* The committed copies: the directory in slot dir_slot with sequence
 * number dir_seq, which names the table in slot tab_slot with tab_seq.  The
 * next write of each goes to the other slot. */
static uint32_t dir_seq;
static int      dir_slot;
static uint32_t tab_seq;
static int      tab_slot;
static uint32_t free_clusters;

/* Single shared write buffer: one sector of the file being written.
 *
 * Teaching simplification: only one file can be open for writing at a time.
 * The writer's state is the file's cluster list as it will be after the
 * commit, wchain[0 .. wcount-1]: a cluster of the committed file until the
 * writer changes it, then a new one (wnew bit set).  scratch_size is the
 * size the file will have.  Until the commit every other fd sees the file
 * as it is on flash.
 */
static uint8_t  fs_buffer[FS_BLOCK_SIZE];
static int      scratch_owner = -1;   /* file_idx of the writing file, or -1 */
static uint32_t scratch_size  = 0u;   /* the file's size once committed      */
static uint16_t wchain[FS_CLUSTERS];  /* logical cluster -> physical         */
static uint32_t wcount;
static uint8_t  wnew[(FS_CLUSTERS + 7u) / 8u];   /* wchain[k] taken by this write */
static bool     buf_valid;            /* fs_buffer holds (buf_k, buf_sec)    */
static bool     buf_dirty;            /* ... and differs from flash          */
static uint32_t buf_k;                /* logical cluster                     */
static uint32_t buf_sec;              /* sector within it                    */

/* Open FS file-descriptor table (internal to fs.c).
 *
 * A file deleted (or formatted away) while open leaves its fds allocated
 * but stale, rather than freeing them: the VFS still holds the fd number,
 * and a freed slot could be handed to another file, which that VFS fd would
 * then read and write.  A stale fd fails every read and write; fs_close()
 * frees it.
 *
 * A reader caches where it is in the chain (c_idx, c_phys), so reading a
 * file in order follows one link per cluster.  A commit drops the cache of
 * every fd on that file: the old clusters may be free and reused. */
typedef struct {
    bool     used;
    bool     stale;      /* its file is gone: I/O fails, close frees it   */
    bool     writer;     /* holds fs_buffer (opened with VFS_O_WRONLY)    */
    bool     dirty;      /* writer only: the file differs from flash      */
    uint32_t file_idx;   /* index into superblock_ram->files[]            */
    uint32_t pos;        /* current read/write position in bytes          */
    uint16_t c_idx;      /* reader: logical cluster cached, or NO_CACHE   */
    uint16_t c_phys;     /* ... and its physical cluster                  */
} fs_open_fd_t;

static fs_open_fd_t open_fds[FS_MAX_OPEN_FDS];

/* =========================================================================
 * Flash write helpers — using flash_safe_execute() (pico_flash library)
 *
 * flash_safe_execute() is the SDK-provided thread-safe wrapper for flash
 * erase/program operations.  Internally it:
 *   1. Pauses Core 1 via multicore_lockout_start_blocking() (Core 1 must
 *      have called multicore_lockout_victim_init() at boot — see main.c).
 *   2. Disables interrupts on the calling core.
 *   3. Invokes the callback (which calls flash_range_erase/program).
 *   4. Restores interrupts, then releases Core 1.
 *
 * Using the SDK API rather than the manual lockout sequence ensures picoOS
 * stays compatible as the SDK evolves and centralises the safety protocol
 * in one well-tested place.
 *
 * UINT32_MAX as the timeout gives effectively "wait forever" behaviour,
 * matching the original multicore_lockout_start_blocking() semantics.
 *
 * Core 0 only: multicore lockout is one-way.  flash_safe_execute() can only
 * pause the *other* core if that core called multicore_lockout_victim_init(),
 * and only Core 1 does (main.c).  Called from Core 1 it returns
 * PICO_ERROR_NOT_PERMITTED without running the callback.  The scheduler may
 * run the calling thread on either core, and may move it between two flash
 * operations, so fs_flash_safe() pins the thread to Core 0 for the call.
 * ========================================================================= */

typedef struct { uint32_t offset; }                         fs_erase_cb_t;
typedef struct { uint32_t offset; const uint8_t *src; uint32_t len; } fs_program_cb_t;

static void do_flash_erase(void *param)
{
    const fs_erase_cb_t *a = (const fs_erase_cb_t *)param;
    flash_range_erase(a->offset, FS_BLOCK_SIZE);
}

static void do_flash_program(void *param)
{
    const fs_program_cb_t *a = (const fs_program_cb_t *)param;
    flash_range_program(a->offset, a->src, a->len);
}

/* Run fn(param) through flash_safe_execute() on Core 0.  Returns PICO_OK
 * (0) or the SDK error code.  Before the scheduler starts (fs_init from
 * main) there is no current thread and main already runs on Core 0.
 *
 * The SDK turns Core 0's interrupts back on before it releases Core 1.  The
 * tick that fell due during an erase fires in that gap and wakes every
 * sleeper whose time has passed.  If one preempted us there, Core 1 would
 * stay halted until we ran again (#43).  So hold preemption off, and yield
 * first: that tick also uses up 1 ms of our slice, and a fresh slice cannot
 * end on it. */
static int fs_flash_safe(void (*fn)(void *), void *param)
{
    tcb_t  *self  = CURRENT_TCB;
    int8_t  saved = THREAD_AFFINITY_ANY;

    if (self != NULL) {
        saved = self->affinity;
        self->affinity = THREAD_AFFINITY_C0;
        while (get_core_num() != 0u) {
            sched_yield();          /* Core 0 picks us up at its next switch */
        }
        sched_hold_preempt(true);
        sched_yield();              /* come back with a full slice */
    }

    int rc = flash_safe_execute(fn, param, UINT32_MAX);

    if (self != NULL) {
        sched_hold_preempt(false);
        self->affinity = saved;
    }
    if (rc != 0) {
        shell_print("[fs] flash operation failed (rc %d)\r\n", rc);
    }
    return rc;
}

static int flash_erase_sector(uint32_t flash_offset)
{
    fs_erase_cb_t args = { flash_offset };
    return fs_flash_safe(do_flash_erase, &args);
}

/* flash_program — program the first len bytes of src, rounded up to whole
 * pages (the unit flash_range_program() needs).  The sector must have been
 * erased.  A 10-byte file costs one 256-byte page, not the whole 4 KB
 * sector; an empty one costs nothing. */
static int flash_program(uint32_t flash_offset, const uint8_t *src, uint32_t len)
{
    len = (len + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE * FLASH_PAGE_SIZE;
    if (len == 0u) {
        return 0;
    }
    fs_program_cb_t args = { flash_offset, src, len };
    return fs_flash_safe(do_flash_program, &args);
}

/* write_sector — erase FS sector s, then program the first len bytes of src
 * (rounded up to whole pages; len 0 just erases). */
static int write_sector(uint32_t s, const uint8_t *src, uint32_t len)
{
    if (flash_erase_sector(SECTOR_OFFSET(s)) != 0) return -1;
    return flash_program(SECTOR_OFFSET(s), src, len) != 0 ? -1 : 0;
}

/* =========================================================================
 * CRC-32 (the zlib one), bit by bit: small and slow, about a millisecond
 * for a 4 KB sector.  It is computed when a copy is written and when mount
 * reads one, never on the data path.
 * ========================================================================= */
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, uint32_t n)
{
    crc = ~crc;
    while (n-- > 0u) {
        crc ^= *p++;
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

/* CRC of a header whose crc field sits at byte crc_at, over len bytes, with
 * that field taken as 0. */
static uint32_t crc_with_hole(const uint8_t *p, uint32_t crc_at, uint32_t len)
{
    static const uint8_t zero[4] = { 0u, 0u, 0u, 0u };
    uint32_t crc = crc32_update(0u, p, crc_at);
    crc = crc32_update(crc, zero, 4u);
    return crc32_update(crc, p + crc_at + 4u, len - crc_at - 4u);
}

/* A directory covers its header and max_files entries. */
static uint32_t dir_crc(const uint8_t *p, uint32_t max_files)
{
    return crc_with_hole(p, (uint32_t)offsetof(fs_superblock_t, crc),
                         (uint32_t)(DIR_HDR_SIZE + max_files * sizeof(fs_entry_t)));
}

static uint32_t table_crc(const uint8_t *p, uint32_t clusters)
{
    return crc_with_hole(p, (uint32_t)offsetof(fs_table_t, crc),
                         FS_TABLE_HDR_SIZE + clusters * 2u);
}

/* =========================================================================
 * Allocation table helpers
 * ========================================================================= */

static void count_free(void)
{
    free_clusters = 0u;
    for (uint32_t c = 0u; c < FS_CLUSTERS; c++) {
        if (fat->next[c] == FS_FAT_FREE) {
            free_clusters++;
        }
    }
}

/* fat_alloc — first-fit: the lowest free cluster, marked as the end of a
 * chain (taken) in RAM only.  NO_CLUSTER if the filesystem is full.  The
 * linear scan is one of the teaching imperfections. */
static uint32_t fat_alloc(void)
{
    for (uint32_t c = 0u; c < FS_CLUSTERS; c++) {
        if (fat->next[c] == FS_FAT_FREE) {
            fat->next[c] = FS_FAT_EOC;
            free_clusters--;
            return c;
        }
    }
    return NO_CLUSTER;
}

static void fat_release(uint32_t c)
{
    fat->next[c] = FS_FAT_FREE;
    free_clusters++;
}

static bool wnew_get(uint32_t k) { return (wnew[k / 8u] >> (k % 8u)) & 1u; }
static void wnew_set(uint32_t k) { wnew[k / 8u] |= (uint8_t)(1u << (k % 8u)); }

/* commit — write the table (if with_table) and then the directory, each to
 * its other copy.  Returns 0, or -1 if a flash write failed; the committed
 * copies on flash are then the old ones, and the caller puts RAM back. */
static int commit(bool with_table)
{
    uint32_t tseq  = tab_seq;
    int      tslot = tab_slot;

    if (with_table) {
        tseq  = tab_seq + 1u;
        tslot = 1 - tab_slot;
        fat->magic    = FS_TABLE_MAGIC;
        fat->seq      = tseq;
        fat->clusters = FS_CLUSTERS;
        fat->crc      = table_crc(table_store.pages, FS_CLUSTERS);
        if (write_sector(table_sector(tslot), table_store.pages, TABLE_PROG_SIZE) != 0) {
            return -1;
        }
    }

    int dslot = 1 - dir_slot;
    superblock_ram->magic           = FS_SUPERBLOCK_MAGIC;
    superblock_ram->version         = FS_VERSION;
    superblock_ram->max_files       = FS_MAX_FILES;
    superblock_ram->seq             = dir_seq + 1u;
    superblock_ram->table_seq       = tseq;
    superblock_ram->clusters        = (uint16_t)FS_CLUSTERS;
    superblock_ram->cluster_sectors = (uint16_t)FS_CLUSTER_SECTORS;
    superblock_ram->crc             = dir_crc(superblock_store.pages, FS_MAX_FILES);
    if (write_sector(dir_sector(dslot), superblock_store.pages, SUPERBLOCK_PROG_SIZE) != 0) {
        return -1;
    }

    dir_seq++;
    dir_slot = dslot;
    tab_seq  = tseq;
    tab_slot = tslot;
    return 0;
}

/* table_reload — after a failed commit, make the table mirror the committed
 * table on flash again, plus the clusters a still-open writer has taken. */
static void table_reload(void)
{
    const fs_table_t *t = (const fs_table_t *)SECTOR_XIP(table_sector(tab_slot));
    if (t->magic == FS_TABLE_MAGIC && t->seq == tab_seq && t->clusters == FS_CLUSTERS &&
        t->crc == table_crc((const uint8_t *)t, FS_CLUSTERS)) {
        memcpy(fat->next, t->next, sizeof(fat->next));
    }
    if (scratch_owner >= 0) {
        for (uint32_t k = 0u; k < wcount; k++) {
            if (wnew_get(k)) {
                fat->next[wchain[k]] = FS_FAT_EOC;
            }
        }
    }
    count_free();
}

/* =========================================================================
 * Internal helpers
 * ========================================================================= */

/* name_valid — a name must fit in fs_entry_t.name with its NUL: 1 to
 * FS_NAME_MAX - 1 characters.  A longer name used to be stored cut short,
 * which find_file() then never matched: every create made another
 * duplicate, and rm with the full name could not delete any of them. */
static bool name_valid(const char *name)
{
    return name[0] != '\0' && memchr(name, '\0', FS_NAME_MAX) != NULL;
}

/* find_file — search superblock_ram for a file with the given name.
 * Compares up to FS_NAME_MAX characters (names are NUL-padded, not NUL-
 * terminated beyond the actual length).
 * Returns the file index (0-based) on success, or -1 if not found. */
static int find_file(const char *name)
{
    for (uint32_t i = 0u; i < FS_MAX_FILES; i++) {
        if (superblock_ram->files[i].used &&
            strncmp(superblock_ram->files[i].name, name, FS_NAME_MAX) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* alloc_file_entry — find the first unused slot in superblock_ram->files[].
 * Returns the slot index on success, or -1 if the directory is full
 * (FS_MAX_FILES files already exist). */
static int alloc_file_entry(void)
{
    for (uint32_t i = 0u; i < FS_MAX_FILES; i++) {
        if (!superblock_ram->files[i].used) {
            return (int)i;
        }
    }
    return -1;
}

/* alloc_open_fd — find the first unused slot in the internal open_fds table.
 * Returns the fd index on success, or -1 if all FS_MAX_OPEN_FDS slots are
 * occupied.  The caller must set open_fds[fd].used = true before releasing
 * fs_mutex to prevent double-allocation. */
static int alloc_open_fd(void)
{
    for (int i = 0; i < (int)FS_MAX_OPEN_FDS; i++) {
        if (!open_fds[i].used) {
            return i;
        }
    }
    return -1;
}

/* fd_get — the open fd for an fd number, or NULL.  Caller holds fs_mutex:
 * checked outside it, the slot could be closed (or reused) in between. */
static fs_open_fd_t *fd_get(int fd)
{
    if (fd < 0 || fd >= (int)FS_MAX_OPEN_FDS || !open_fds[fd].used) {
        return NULL;
    }
    return &open_fds[fd];
}

/* drop_caches — the chain of file_idx changed: every fd on it forgets
 * where it was in the chain. */
static void drop_caches(uint32_t file_idx)
{
    for (int i = 0; i < (int)FS_MAX_OPEN_FDS; i++) {
        if (open_fds[i].used && open_fds[i].file_idx == file_idx) {
            open_fds[i].c_idx = NO_CACHE;
        }
    }
}

/* writer_start — the writer's cluster list starts as the file's chain (or
 * empty, to truncate).  No flash I/O. */
static void writer_start(uint32_t file_idx, bool trunc)
{
    const fs_entry_t *e = &superblock_ram->files[file_idx];
    uint32_t c = e->start_block;

    for (uint32_t k = 0u; k < e->block_count && c < FS_CLUSTERS; k++) {
        wchain[k] = (uint16_t)c;
        c = fat->next[c];
    }
    wcount        = trunc ? 0u : e->block_count;
    scratch_owner = (int)file_idx;
    scratch_size  = trunc ? 0u : e->size;
    memset(wnew, 0, sizeof(wnew));
    buf_valid = false;
    buf_dirty = false;
}

/* writer_abort — drop a write: the clusters it took are free again. */
static void writer_abort(void)
{
    if (scratch_owner >= 0) {
        for (uint32_t k = 0u; k < wcount; k++) {
            if (wnew_get(k)) {
                fat_release(wchain[k]);
            }
        }
    }
    scratch_owner = -1;
    scratch_size  = 0u;
    wcount        = 0u;
    buf_valid     = false;
    buf_dirty     = false;
}

/* fds_go_stale — the file at file_idx is going away (idx < 0: every file).
 * Its fds stay allocated but stale, and a pending write to it is dropped.
 * Caller holds fs_mutex. */
static void fds_go_stale(int file_idx)
{
    for (int i = 0; i < (int)FS_MAX_OPEN_FDS; i++) {
        fs_open_fd_t *f = &open_fds[i];
        if (f->used && (file_idx < 0 || f->file_idx == (uint32_t)file_idx)) {
            f->stale  = true;
            f->writer = false;
            f->dirty  = false;
        }
    }
    if (file_idx < 0 || scratch_owner == file_idx) {
        writer_abort();
    }
}

/* =========================================================================
 * The writer's data path
 * ========================================================================= */

/* Bytes of the file (size bytes long) that lie in sector sec of logical
 * cluster k: 0 to FS_BLOCK_SIZE. */
static uint32_t sector_fill(uint32_t size, uint32_t k, uint32_t sec)
{
    uint32_t start = k * FS_CLUSTER_SIZE + sec * FS_BLOCK_SIZE;
    if (size <= start) return 0u;
    return (size - start < FS_BLOCK_SIZE) ? size - start : FS_BLOCK_SIZE;
}

/* wbuf_flush — write the buffered sector to its cluster.  That cluster is
 * always one this write took (wbuf_load made sure), never the old file's. */
static int wbuf_flush(void)
{
    uint32_t len = sector_fill(scratch_size, buf_k, buf_sec);
    if (write_sector(CLUSTER_SECTOR(wchain[buf_k], buf_sec), fs_buffer, len) != 0) {
        return -1;
    }
    buf_dirty = false;
    return 0;
}

/* wbuf_load — get sector sec of logical cluster k into fs_buffer, ready to
 * be changed.  The cluster becomes one this write owns:
 *   - past the end of the file: a new cluster is taken;
 *   - one of the committed file's: a new cluster is taken, and the sectors
 *     of the old one that hold data, other than sec, are copied into it
 *     (only when FS_CLUSTER_SECTORS > 1).
 * Taking the cluster now, not at close, makes a full filesystem show up as
 * a short write.  Returns 0, or -1 if the filesystem is full or flash
 * failed.  Caller has flushed fs_buffer. */
static int wbuf_load(uint32_t k, uint32_t sec)
{
    uint32_t src = NO_CLUSTER;   /* where the sector's current data is */

    if (k < wcount && wnew_get(k)) {
        src = wchain[k];
    } else {
        uint32_t n = fat_alloc();
        if (n == NO_CLUSTER) {
            return -1;
        }
        if (k < wcount) {
            src = wchain[k];
            for (uint32_t j = 0u; j < FS_CLUSTER_SECTORS; j++) {
                uint32_t len = sector_fill(scratch_size, k, j);
                if (j == sec || len == 0u) {
                    continue;
                }
                memcpy(fs_buffer, SECTOR_XIP(CLUSTER_SECTOR(src, j)), len);
                if (write_sector(CLUSTER_SECTOR(n, j), fs_buffer, len) != 0) {
                    fat_release(n);
                    return -1;
                }
            }
        } else {
            wcount++;            /* k == wcount: writes are sequential */
        }
        wchain[k] = (uint16_t)n;
        wnew_set(k);
    }

    uint32_t len = sector_fill(scratch_size, k, sec);
    if (src != NO_CLUSTER && len > 0u) {
        memcpy(fs_buffer, SECTOR_XIP(CLUSTER_SECTOR(src, sec)), len);
    }
    memset(fs_buffer + len, 0xFF, FS_BLOCK_SIZE - len);
    buf_k     = k;
    buf_sec   = sec;
    buf_valid = true;
    buf_dirty = false;
    return 0;
}

/* writer_commit — make the written clusters the file (fs_close()).
 * The old chain is walked before any link changes: a cluster is freed
 * unless the new list still has it at the same position.  Then the new
 * list is linked, and commit() writes the table and the directory.  On a
 * flash error the old entry and table come back. */
static int writer_commit(uint32_t file_idx)
{
    fs_entry_t *e = &superblock_ram->files[file_idx];

    if (buf_dirty && wbuf_flush() != 0) {
        return -1;
    }

    fs_entry_t saved = *e;
    uint32_t   c     = saved.start_block;
    for (uint32_t k = 0u; k < saved.block_count && c < FS_CLUSTERS; k++) {
        uint32_t next = fat->next[c];
        if (k >= wcount || wnew_get(k)) {
            fat_release(c);
        }
        c = next;
    }
    for (uint32_t k = 0u; k < wcount; k++) {
        fat->next[wchain[k]] = (k + 1u < wcount) ? wchain[k + 1u] : FS_FAT_EOC;
    }
    e->size        = scratch_size;
    e->start_block = wcount > 0u ? wchain[0] : FS_FAT_EOC;
    e->block_count = wcount;

    scratch_owner = -1;          /* its clusters are in the table now */
    if (commit(true) != 0) {
        *e = saved;
        table_reload();          /* the new clusters are free again */
        return -1;
    }
    drop_caches(file_idx);
    return 0;
}

/* chain_lookup — physical cluster of logical cluster k of the committed
 * file, from the fd's cache where it can; NO_CLUSTER if the chain is short. */
static uint32_t chain_lookup(fs_open_fd_t *f, const fs_entry_t *e, uint32_t k)
{
    uint32_t i = 0u;
    uint32_t c = e->start_block;

    if (f->c_idx != NO_CACHE && f->c_idx <= k) {
        i = f->c_idx;
        c = f->c_phys;
    }
    while (i < k && c < FS_CLUSTERS) {
        c = fat->next[c];
        i++;
    }
    if (c >= FS_CLUSTERS) {
        return NO_CLUSTER;
    }
    f->c_idx  = (uint16_t)k;
    f->c_phys = (uint16_t)c;
    return c;
}

/* =========================================================================
 * Mount
 * ========================================================================= */

/* entry_ok — is e an entry as this format writes it?  Erased flash (0xFF),
 * the tail of a table from a build with fewer FS_MAX_FILES, or a corrupt
 * entry is not.  The chain itself is checked by fsck(). */
static bool entry_ok(const fs_entry_t *e)
{
    uint8_t used;
    memcpy(&used, &e->used, 1u);   /* raw byte: erased flash is 0xFF, not a bool */
    if (used != 1u || !name_valid(e->name) ||
        e->size > FS_CLUSTERS * FS_CLUSTER_SIZE) {
        return false;
    }
    uint32_t count = (e->size + FS_CLUSTER_SIZE - 1u) / FS_CLUSTER_SIZE;
    return e->block_count == count &&
           (count == 0u) == (e->start_block == FS_FAT_EOC);
}

/* fsck — check every file's chain, and free what no file reaches.
 *
 * A chain must run block_count clusters, each in range and used by no other
 * file, and end in FS_FAT_EOC.  A file that fails is dropped.  Any cluster
 * no file reaches is marked free: in RAM only, since the table on flash
 * goes with a directory that does not use it either.  Such orphans come from
 * a crash while a write was open and another file was deleted, or from
 * entries a conversion dropped.  fs_buffer is the bitmap (nobody writes
 * during mount).  Returns the number of files dropped. */
static uint32_t fsck(void)
{
    uint8_t *seen    = fs_buffer;
    uint32_t dropped = 0u;

    _Static_assert(FS_CLUSTERS <= FS_BLOCK_SIZE * 8u, "fsck bitmap fits in fs_buffer");
    memset(seen, 0, (FS_CLUSTERS + 7u) / 8u);

    superblock_ram->file_count = 0u;
    for (uint32_t i = 0u; i < FS_MAX_FILES; i++) {
        fs_entry_t *e = &superblock_ram->files[i];
        if (!e->used) {
            continue;
        }
        uint32_t c  = e->start_block;
        bool     ok = true;
        for (uint32_t k = 0u; k < e->block_count; k++) {
            if (c >= FS_CLUSTERS || ((seen[c / 8u] >> (c % 8u)) & 1u)) {
                ok = false;
                break;
            }
            c = fat->next[c];
        }
        if (!ok || c != FS_FAT_EOC) {
            printf("[fs] %s: broken chain, file dropped\r\n", e->name);
            memset(e, 0, sizeof(*e));
            dropped++;
            continue;
        }
        c = e->start_block;
        for (uint32_t k = 0u; k < e->block_count; k++) {
            seen[c / 8u] |= (uint8_t)(1u << (c % 8u));
            c = fat->next[c];
        }
        superblock_ram->file_count++;
    }

    for (uint32_t c = 0u; c < FS_CLUSTERS; c++) {
        if (!((seen[c / 8u] >> (c % 8u)) & 1u)) {
            fat->next[c] = FS_FAT_FREE;
        }
    }
    count_free();
    return dropped;
}

/* dir_valid — is p a version-3 directory copy that passes its CRC? */
static bool dir_valid(const uint8_t *p)
{
    const fs_superblock_t *d = (const fs_superblock_t *)p;
    if (d->magic != FS_SUPERBLOCK_MAGIC || d->version != FS_VERSION ||
        d->max_files == 0u || d->max_files > DIR_MAX_SLOTS ||
        d->clusters == 0u || d->clusters > FS_TABLE_MAX || d->cluster_sectors == 0u) {
        return false;
    }
    return d->crc == dir_crc(p, d->max_files);
}

/* Is geometry (clusters, cs)'s metadata inside our region? */
static bool geometry_fits(uint32_t clusters, uint32_t cs)
{
    return meta_sector(clusters, cs, 2u) < FS_SECTORS;
}

/* mount_v3 — load directory d (copy slot, or -1: another geometry's copy B)
 * and the table copy it names, then fsck.  A directory from another region
 * size or FS_MAX_FILES is converted: the files that fit are kept and the
 * result written in this build's layout.  Returns false to format: the
 * cluster size differs (the clusters do not line up) or the table cannot
 * be read. */
static bool mount_v3(const fs_superblock_t *d, int slot)
{
    uint32_t clusters = d->clusters;
    uint32_t cs       = d->cluster_sectors;
    bool     same     = clusters == FS_CLUSTERS && cs == FS_CLUSTER_SECTORS && slot >= 0;

    dir_seq = d->seq;            /* a format must still outrank this copy */
    if (cs != FS_CLUSTER_SECTORS || !geometry_fits(clusters, cs)) {
        printf("[fs] filesystem has %u-sector clusters (%u of them), this build "
               "%u (%u): formatting\r\n", (unsigned)cs, (unsigned)clusters,
               (unsigned)FS_CLUSTER_SECTORS, (unsigned)FS_CLUSTERS);
        return false;
    }

    /* The table copy this directory names. */
    const fs_table_t *t    = NULL;
    int               tsl  = 0;
    for (int i = 0; i < 2; i++) {
        const fs_table_t *c =
            (const fs_table_t *)SECTOR_XIP(meta_sector(clusters, cs, 1u + (uint32_t)i));
        if (c->magic == FS_TABLE_MAGIC && c->seq == d->table_seq &&
            c->clusters == clusters && c->crc == table_crc((const uint8_t *)c, clusters)) {
            t   = c;
            tsl = i;
        }
    }

    memset(fat->next, 0xFF, sizeof(fat->next));   /* all FS_FAT_FREE */
    if (t != NULL) {
        memcpy(fat->next, t->next,
               (clusters < FS_CLUSTERS ? clusters : FS_CLUSTERS) * sizeof(uint16_t));
    } else {
        printf("[fs] the allocation table is missing or corrupt\r\n");
    }

    memset(superblock_ram, 0, sizeof(*superblock_ram));
    uint32_t keep   = d->max_files < FS_MAX_FILES ? d->max_files : FS_MAX_FILES;
    uint32_t stored = d->file_count;
    for (uint32_t i = 0u; i < keep; i++) {
        if (entry_ok(&d->files[i])) {
            superblock_ram->files[i] = d->files[i];
        }
    }

    tab_seq = d->table_seq;
    if (same && t != NULL) {
        dir_slot = slot;
        tab_slot = tsl;
    } else {
        dir_slot = 0;            /* next directory goes to our copy B ...   */
        tab_slot = 1;            /* ... and the table to our copy A         */
    }

    uint32_t dropped = fsck();
    if (!same || d->max_files != FS_MAX_FILES) {
        printf("[fs] converting (%u slots, %u clusters) to %u slots, %u clusters: "
               "%u of %u file(s) kept\r\n",
               (unsigned)d->max_files, (unsigned)clusters, (unsigned)FS_MAX_FILES,
               (unsigned)FS_CLUSTERS, (unsigned)superblock_ram->file_count,
               (unsigned)stored);
    } else if (t == NULL || dropped > 0u || superblock_ram->file_count != stored) {
        printf("[fs] check: %u of %u file(s) kept\r\n",
               (unsigned)superblock_ram->file_count, (unsigned)stored);
    } else {
        return true;             /* nothing to write */
    }
    commit(true);
    return true;
}

/* entry_valid_v2 — an entry as versions 1 and 2 wrote it: file i in
 * sector i + 1, at most one sector long. */
static bool entry_valid_v2(const fs_entry_t *e, uint32_t idx)
{
    uint8_t used;
    memcpy(&used, &e->used, 1u);
    return used == 1u && name_valid(e->name) &&
           e->start_block == idx && e->block_count == 1u &&
           e->size <= FS_BLOCK_SIZE;
}

/* mount_old — convert a version-1 or -2 filesystem (one sector per file,
 * file i in sector i + 1) to version 3.
 *
 * With one-sector clusters, file i's sector IS cluster i: the conversion
 * only writes the table (cluster i = end of chain) and the directory.  With
 * bigger clusters the sectors do not line up, so each file is copied into a
 * cluster past every sector the old filesystem used.  The old directory in
 * sector 0 stays until the new one is committed (to copy B), so a crash
 * here converts again at the next boot.  Returns false if sector 0 holds no
 * old filesystem. */
static bool mount_old(void)
{
    const fs_superblock_v2_t *sb = (const fs_superblock_v2_t *)SECTOR_XIP(0u);
    const fs_entry_t         *files;
    uint32_t                  n;

    if (sb->magic != FS_SUPERBLOCK_MAGIC) {
        return false;
    }
    if (sb->version == 2u) {
        files = sb->files;
        n     = sb->max_files;
    } else if (sb->version == 1u) {
        files = ((const fs_superblock_v1_t *)(const void *)sb)->files;
        n     = FS_MAX_FILES;   /* not recorded: entries are checked instead */
    } else {
        return false;
    }
    if (n > DIR_MAX_SLOTS) {
        n = DIR_MAX_SLOTS;
    }

    uint32_t stored = sb->file_count;
    uint32_t keep   = n < FS_MAX_FILES ? n : FS_MAX_FILES;
    /* Files 0 .. keep-1 are in sectors 1 .. keep: copies go to clusters
     * that start past them, so no file is overwritten before it is copied. */
    uint32_t next_copy = (keep + FS_CLUSTER_SECTORS - 1u) / FS_CLUSTER_SECTORS;

    memset(fat->next, 0xFF, sizeof(fat->next));
    memset(superblock_ram, 0, sizeof(*superblock_ram));

    for (uint32_t i = 0u; i < keep; i++) {
        if (!entry_valid_v2(&files[i], i)) {
            continue;
        }
        fs_entry_t e = files[i];
        if (e.size == 0u) {
            e.start_block = FS_FAT_EOC;
            e.block_count = 0u;
        } else if (FS_CLUSTER_SECTORS == 1u && i < FS_CLUSTERS) {
            fat->next[i] = FS_FAT_EOC;            /* in place */
        } else {
            while (next_copy < FS_CLUSTERS && fat->next[next_copy] != FS_FAT_FREE) {
                next_copy++;
            }
            if (next_copy >= FS_CLUSTERS) {
                continue;                          /* no room: dropped */
            }
            memcpy(fs_buffer, SECTOR_XIP(1u + i), e.size);
            if (write_sector(CLUSTER_SECTOR(next_copy, 0u), fs_buffer, e.size) != 0) {
                continue;
            }
            fat->next[next_copy] = FS_FAT_EOC;
            e.start_block = next_copy++;
        }
        superblock_ram->files[i] = e;
    }

    dir_seq  = 0u;
    dir_slot = 0;                /* the new directory goes to copy B */
    tab_seq  = 0u;
    tab_slot = 1;
    fsck();                      /* counts files and free clusters */

    printf("[fs] converting v%u (%u slots, a sector per file) to v%u, %u slots, "
           "%u clusters of %u KB: %u of %u file(s) kept\r\n",
           (unsigned)sb->version, (unsigned)n, (unsigned)FS_VERSION,
           (unsigned)FS_MAX_FILES, (unsigned)FS_CLUSTERS,
           (unsigned)(FS_CLUSTER_SIZE / 1024u),
           (unsigned)superblock_ram->file_count, (unsigned)stored);
    commit(true);
    return true;
}

/* mount — load the newest valid directory copy and its table.
 *
 * Copy A is sector 0; copy B follows the data area, so where it is depends
 * on the geometry.  If copy A was written with another geometry, its copy B
 * is looked for where that geometry put it as well.  Without any version-3
 * copy, sector 0 may hold a version-1 or -2 filesystem to convert.  Returns
 * false (format) if there is nothing to mount. */
static bool mount(void)
{
    const uint8_t *cand[3];
    int            slot[3];
    int            n = 0;

    dir_seq  = 0u;
    dir_slot = 0;
    tab_seq  = 0u;
    tab_slot = 1;

    const uint8_t *a = SECTOR_XIP(0u);
    if (dir_valid(a)) {
        const fs_superblock_t *da = (const fs_superblock_t *)a;
        cand[n] = a; slot[n] = 0; n++;
        if ((da->clusters != FS_CLUSTERS || da->cluster_sectors != FS_CLUSTER_SECTORS) &&
            geometry_fits(da->clusters, da->cluster_sectors)) {
            uint32_t s = meta_sector(da->clusters, da->cluster_sectors, 0u);
            if (s != dir_sector(1) && dir_valid(SECTOR_XIP(s))) {
                cand[n] = SECTOR_XIP(s); slot[n] = -1; n++;
            }
        }
    }
    if (dir_valid(SECTOR_XIP(dir_sector(1)))) {
        cand[n] = SECTOR_XIP(dir_sector(1)); slot[n] = 1; n++;
    }

    const fs_superblock_t *best      = NULL;
    int                    best_slot = 0;
    for (int i = 0; i < n; i++) {
        const fs_superblock_t *d = (const fs_superblock_t *)cand[i];
        if (best == NULL || (int32_t)(d->seq - best->seq) > 0) {
            best      = d;
            best_slot = slot[i];
        }
    }

    if (best != NULL) {
        return mount_v3(best, best_slot);
    }
    return mount_old();
}

/* =========================================================================
 * fs_init
 *
 * Mount the filesystem from flash, or format a fresh one if there is none
 * (first boot, or after a flash erase).
 * ========================================================================= */
void fs_init(void)
{
    kmutex_init(&fs_mutex);   /* must be first; subsequent ops may acquire it */
    memset(open_fds, 0, sizeof(open_fds));
    scratch_owner = -1;
    scratch_size  = 0u;
    wcount        = 0u;
    buf_valid     = false;
    buf_dirty     = false;

    if (mount()) {
        printf("[fs] mounted: %u file(s), %u KB free of %u KB\r\n",
               (unsigned)superblock_ram->file_count,
               (unsigned)(free_clusters * FS_CLUSTER_SIZE / 1024u),
               (unsigned)(FS_CLUSTERS * FS_CLUSTER_SIZE / 1024u));
    } else {
        printf("[fs] no valid FS found, formatting flash...\r\n");
        fs_format();
    }
}

/* =========================================================================
 * fs_format
 *
 * Writes an all-free table and an empty directory, to their other copies,
 * like any commit.  Data sectors are left as they are: a cluster is erased
 * when it is next used, and nothing reads a file past its size.
 * ========================================================================= */
void fs_format(void)
{
    fs_take_lock();

    fds_go_stale(-1);

    memset(superblock_ram, 0, sizeof(*superblock_ram));
    memset(fat->next, 0xFF, sizeof(fat->next));   /* all FS_FAT_FREE */
    count_free();

    commit(true);

    shell_print("[fs] format complete\r\n");
    fs_give_lock();
}

/* =========================================================================
 * fs_open
 * ========================================================================= */
int fs_open(const char *name, int mode)
{
    if (name == NULL) {
        return -1;
    }

    /* Strip any leading '/' for comparison. */
    if (name[0] == '/') {
        name++;
    }
    if (!name_valid(name)) {
        return -1;
    }

    /* VFS_O_WRONLY (0x02) is bit 1; VFS_O_RDWR (0x03) also has bit 1 set.
     * VFS_O_RDONLY (0x01) does NOT have bit 1, so this correctly excludes
     * read-only opens.  Using (mode & VFS_O_RDWR) would be wrong because
     * VFS_O_RDONLY shares bit 0 with VFS_O_RDWR (0x01 & 0x03 = 0x01 != 0). */
    bool writing = (mode & VFS_O_WRONLY) != 0;

    fs_take_lock();

    /* Check everything that can fail before creating the file, so a failed
     * open leaves no new entry behind. */
    int fd = alloc_open_fd();
    if (fd < 0 || (writing && scratch_owner != -1)) {
        fd = -1;   /* no fd free, or another file holds the write buffer */
        goto out;
    }

    int file_idx = find_file(name);
    if (file_idx < 0) {
        /* File does not exist. */
        if (!(mode & VFS_O_CREAT)) {
            fd = -1;
            goto out;
        }

        /* Create a new entry. */
        file_idx = alloc_file_entry();
        if (file_idx < 0) {
            fd = -1;
            goto out;   /* directory full */
        }

        fs_entry_t *entry  = &superblock_ram->files[file_idx];
        entry->used        = true;
        entry->size        = 0u;
        entry->start_block = FS_FAT_EOC;   /* empty: no cluster yet */
        entry->block_count = 0u;

        strncpy(entry->name, name, FS_NAME_MAX - 1u);
        entry->name[FS_NAME_MAX - 1u] = '\0';

        superblock_ram->file_count++;

        /* Persist the new entry at once, so that even if the caller never
         * writes any data, the file shows up after a reboot.  No table
         * change: an empty file has no clusters. */
        if (commit(false) != 0) {
            memset(entry, 0, sizeof(*entry));
            superblock_ram->file_count--;
            fd = -1;
            goto out;
        }
    }

    fs_open_fd_t *ofd = &open_fds[fd];
    memset(ofd, 0, sizeof(*ofd));
    ofd->used     = true;
    ofd->writer   = writing;
    ofd->file_idx = (uint32_t)file_idx;
    ofd->c_idx    = NO_CACHE;

    if (writing) {
        bool trunc = (mode & VFS_O_TRUNC) != 0;
        /* Truncating is a change to commit if the file had data: setting
         * only the size here would show 0 bytes until the next reboot
         * brought the old data back (#18). */
        ofd->dirty = trunc && superblock_ram->files[file_idx].size != 0u;
        writer_start((uint32_t)file_idx, trunc);
        /* When appending, start the write cursor at the current end of
         * file so new data is placed after existing content. */
        if (mode & VFS_O_APPEND) {
            ofd->pos = scratch_size;
        }
    }

out:
    fs_give_lock();
    return fd;
}

/* =========================================================================
 * fs_read
 *
 * The writer's fd reads its own pending copy (fs_buffer and the clusters it
 * took); any other fd reads the committed chain, up to the committed size,
 * so it never sees half a write.  A read copies at most one cluster (the
 * writer's: one sector) at a time, straight from XIP.
 * ========================================================================= */
int fs_read(int fd, uint8_t *buf, uint32_t n)
{
    fs_take_lock();

    fs_open_fd_t *ofd    = fd_get(fd);
    int           result = 0;

    if (ofd == NULL || ofd->stale) {
        result = -1;
    } else if (buf != NULL && n > 0u) {
        const fs_entry_t *e    = &superblock_ram->files[ofd->file_idx];
        uint32_t          size = ofd->writer ? scratch_size : e->size;
        uint32_t          done = 0u;

        while (done < n && ofd->pos < size) {
            uint32_t k     = ofd->pos / FS_CLUSTER_SIZE;
            uint32_t in    = ofd->pos % FS_CLUSTER_SIZE;
            uint32_t chunk = FS_CLUSTER_SIZE - in;
            const uint8_t *src;

            if (ofd->writer) {
                uint32_t sec = in / FS_BLOCK_SIZE;
                chunk = FS_BLOCK_SIZE - in % FS_BLOCK_SIZE;
                if (buf_valid && buf_k == k && buf_sec == sec) {
                    src = fs_buffer + in % FS_BLOCK_SIZE;
                } else {
                    src = SECTOR_XIP(CLUSTER_SECTOR(wchain[k], 0u)) + in;
                }
            } else {
                uint32_t c = chain_lookup(ofd, e, k);
                if (c == NO_CLUSTER) {
                    break;       /* cannot happen after fsck; stop short */
                }
                src = SECTOR_XIP(CLUSTER_SECTOR(c, 0u)) + in;
            }
            if (chunk > n - done)         chunk = n - done;
            if (chunk > size - ofd->pos)  chunk = size - ofd->pos;
            memcpy(buf + done, src, chunk);
            done     += chunk;
            ofd->pos += chunk;
        }
        result = (int)done;
    }

    fs_give_lock();
    return result;
}

/* =========================================================================
 * fs_write
 *
 * Data goes into fs_buffer, one sector at a time.  Moving on to another
 * sector writes the buffered one to its (new) cluster first; fs_close()
 * writes the last one and commits.
 * ========================================================================= */
int fs_write(int fd, const uint8_t *buf, uint32_t n)
{
    fs_take_lock();

    fs_open_fd_t *ofd    = fd_get(fd);
    int           result = -1;

    /* Only the writer's fd can write; a stale fd never can. */
    if (ofd != NULL && ofd->writer) {
        uint32_t done = 0u;
        while (done < n && buf != NULL) {
            uint32_t k   = ofd->pos / FS_CLUSTER_SIZE;
            uint32_t sec = (ofd->pos % FS_CLUSTER_SIZE) / FS_BLOCK_SIZE;
            uint32_t off = ofd->pos % FS_BLOCK_SIZE;

            if (!(buf_valid && buf_k == k && buf_sec == sec)) {
                if (buf_dirty && wbuf_flush() != 0) break;
                if (wbuf_load(k, sec) != 0)         break;   /* full, or flash */
            }
            uint32_t chunk = FS_BLOCK_SIZE - off;
            if (chunk > n - done) chunk = n - done;
            memcpy(fs_buffer + off, buf + done, chunk);
            buf_dirty  = true;
            ofd->dirty = true;
            done      += chunk;
            ofd->pos  += chunk;
            if (ofd->pos > scratch_size) {
                scratch_size = ofd->pos;
            }
        }
        result = (done > 0u || n == 0u || buf == NULL) ? (int)done : -1;
    }

    fs_give_lock();
    return result;
}

/* =========================================================================
 * fs_close
 *
 * For the writer's fd, if the file changed, writer_commit() writes the last
 * sector, the table and the directory.  If any of that fails the old file
 * stays, whole.  The write buffer is released either way.  A stale fd is
 * just freed.
 * ========================================================================= */
int fs_close(int fd)
{
    fs_take_lock();

    fs_open_fd_t *ofd = fd_get(fd);
    if (ofd == NULL) {
        fs_give_lock();
        return -1;
    }

    int rc = 0;
    if (ofd->writer) {
        if (ofd->dirty) {
            rc = writer_commit(ofd->file_idx);
        }
        writer_abort();          /* after a commit there is nothing to free */
    }

    memset(ofd, 0, sizeof(*ofd));   /* used = false */

    fs_give_lock();
    return rc;
}

/* =========================================================================
 * fs_delete
 *
 * Frees the file's chain and commits the table and directory.  Its data
 * sectors are not erased: a cluster is erased when it is next used.
 * ========================================================================= */
int fs_delete(const char *name)
{
    if (name == NULL) {
        return -1;
    }
    if (name[0] == '/') {
        name++;
    }
    if (!name_valid(name)) {
        return -1;   /* no such name can be stored, so it is not there */
    }

    fs_take_lock();

    int idx = find_file(name);
    if (idx < 0) {
        fs_give_lock();
        return -1;
    }

    /* Open fds on it go stale (see fs_open_fd_t); a pending write is lost. */
    fds_go_stale(idx);

    fs_entry_t *e     = &superblock_ram->files[idx];
    fs_entry_t  saved = *e;
    uint32_t    c     = e->start_block;
    for (uint32_t k = 0u; k < e->block_count && c < FS_CLUSTERS; k++) {
        uint32_t next = fat->next[c];
        fat_release(c);
        c = next;
    }
    memset(e, 0, sizeof(*e));
    if (superblock_ram->file_count > 0u) {
        superblock_ram->file_count--;
    }

    int rc = 0;
    if (commit(saved.block_count > 0u) != 0) {
        *e = saved;
        superblock_ram->file_count++;
        table_reload();
        rc = -1;
    }

    fs_give_lock();
    return rc;
}

/* =========================================================================
 * fs_list
 *
 * Sizes are the committed ones: a file being written shows its old size
 * until fs_close() commits the new data.
 * ========================================================================= */
void fs_list(int (*callback)(const fs_entry_t *entry))
{
    if (callback == NULL) {
        return;
    }

    fs_take_lock();

    for (uint32_t i = 0u; i < FS_MAX_FILES; i++) {
        if (superblock_ram->files[i].used) {
            int rc = callback(&superblock_ram->files[i]);
            if (rc != 0) {
                break;
            }
        }
    }

    fs_give_lock();
}

/* =========================================================================
 * fs_free_bytes / fs_total_bytes
 * ========================================================================= */
uint32_t fs_free_bytes(void)
{
    fs_take_lock();
    uint32_t n = free_clusters;
    fs_give_lock();
    return n * FS_CLUSTER_SIZE;
}

uint32_t fs_total_bytes(void)
{
    return FS_CLUSTERS * FS_CLUSTER_SIZE;
}
