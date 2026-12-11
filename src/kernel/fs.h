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

#ifndef KERNEL_FS_H
#define KERNEL_FS_H

#include <stdint.h>
#include <stdbool.h>

/* -------------------------------------------------------------------------
 * Filesystem constants
 * ------------------------------------------------------------------------- */
#ifndef FS_MAX_FILES
#define FS_MAX_FILES      32u        /* override via CMake for board-specific sizing */
#endif
#define FS_NAME_MAX       16u        /* name buffer incl. NUL: names are 1-15 chars */
#define FS_BLOCK_SIZE     4096u              /* flash erase sector = write buffer */
#ifndef FS_FLASH_OFFSET
#define FS_FLASH_OFFSET   0x100000u          /* 1 MB into flash; CMakeLists.txt sets it */
#endif
#ifndef FS_FLASH_SIZE
#define FS_FLASH_SIZE     (512u * 1024u)    /* override via CMake for board-specific sizing */
#endif
#ifndef FS_CLUSTER_SECTORS
#define FS_CLUSTER_SECTORS 1u               /* sectors per cluster; 2 on the Plus 2 W */
#endif
#define FS_SUPERBLOCK_MAGIC 0x50494353u     /* "PICS" in little-endian hex   */
#define FS_TABLE_MAGIC      0x54414650u     /* "PFAT" in little-endian hex   */
#define FS_VERSION          3u              /* on-flash format: 1 had no max_files,
                                             * 2 had one sector per file      */

/* Flash layout, format version 3 (each row = one 4 KB sector):
 *
 *   sector 0                    directory, copy A  (fs_superblock_t)
 *   sectors 1 .. C*S            data: cluster c is sectors 1+c*S .. c*S+S
 *   sector  1 + C*S             directory, copy B
 *   sectors 2 + C*S, 3 + C*S    allocation table, copies A and B
 *
 * S = FS_CLUSTER_SECTORS, C = FS_CLUSTERS.  A file is a chain of clusters:
 * its directory entry names the first, and the allocation table (one
 * uint16_t per cluster, kept in one sector) names the next one, or
 * FS_FAT_EOC at the end.  The table holds at most FS_TABLE_MAX clusters, so
 * a big region uses bigger clusters:
 *   RP2040   1 MB - 12 KB region, S=1:  249 clusters of 4 KB
 *   RP2350   3 MB - 12 KB region, S=1:  761 clusters of 4 KB
 *   Plus 2 W 15 MB - 12 KB region, S=2: 1916 clusters of 8 KB
 * (The last 12 KB of flash are BTstack's: see src/CMakeLists.txt.)
 *
 * Both the directory and the table are written to the copy that is NOT the
 * current one, and each copy carries a sequence number and a CRC.  The
 * directory also names the table copy it goes with (table_seq), so writing
 * the directory is the single commit point: a crash before it leaves the old
 * directory and the old table on flash, untouched (see fs.c).
 */
#define FS_CLUSTER_SIZE   (FS_CLUSTER_SECTORS * FS_BLOCK_SIZE)
#define FS_SECTORS        (FS_FLASH_SIZE / FS_BLOCK_SIZE)
#define FS_META_SECTORS   4u        /* directory A and B, table A and B      */
#define FS_CLUSTERS       ((FS_SECTORS - FS_META_SECTORS) / FS_CLUSTER_SECTORS)
#define FS_TABLE_HDR_SIZE 16u       /* magic, seq, crc, clusters             */
#define FS_TABLE_MAX      ((FS_BLOCK_SIZE - FS_TABLE_HDR_SIZE) / 2u)   /* 2040 */

#define FS_FAT_FREE       0xFFFFu   /* = erased flash: a cluster nobody uses */
#define FS_FAT_EOC        0xFFFEu   /* last cluster of a chain               */

_Static_assert(FS_CLUSTERS >= 1u, "FS_FLASH_SIZE too small");
_Static_assert(FS_CLUSTERS <= FS_TABLE_MAX,
               "the allocation table must fit in one sector: raise FS_CLUSTER_SECTORS");

/* RAM: directory mirror (2.3 KB RP2040 / 4 KB RP2350), table mirror
 * (2 x FS_CLUSTERS bytes), the 4 KB write buffer, and the writer's cluster
 * list (another 2 x FS_CLUSTERS bytes).  docs/picoOS_API.md has the table. */

/* -------------------------------------------------------------------------
 * Open file-descriptor limit for the filesystem layer.
 * (Separate from the VFS fd table — these are internal FS fds.)
 * ------------------------------------------------------------------------- */
#define FS_MAX_OPEN_FDS   8u

/* -------------------------------------------------------------------------
 * Directory entry (file metadata)
 * ------------------------------------------------------------------------- */
typedef struct {
    bool     used;
    char     name[FS_NAME_MAX];
    uint32_t size;          /* current file size in bytes                    */
    uint32_t start_block;   /* first cluster, or FS_FAT_EOC for an empty file */
    uint32_t block_count;   /* clusters in the chain: size rounded up        */
} fs_entry_t;

/* -------------------------------------------------------------------------
 * Superblock (the directory) — sector 0 and its second copy
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t   magic;       /* FS_SUPERBLOCK_MAGIC                   */
    uint32_t   version;     /* filesystem format version             */
    uint32_t   file_count;  /* number of used entries in files[]     */
    uint32_t   max_files;   /* FS_MAX_FILES of the build that wrote it */
    uint32_t   seq;         /* bigger = newer copy (version 3 on)    */
    uint32_t   crc;         /* CRC-32 of the sector, this field as 0 */
    uint32_t   table_seq;   /* seq of the table copy that goes with it */
    uint16_t   clusters;    /* geometry of the build that wrote it:  */
    uint16_t   cluster_sectors;   /* where its copy B and tables are */
    fs_entry_t files[FS_MAX_FILES];
} fs_superblock_t;

_Static_assert(sizeof(fs_superblock_t) <= FS_BLOCK_SIZE,
               "the directory must fit in one sector (FS_MAX_FILES too large)");

/* -------------------------------------------------------------------------
 * Filesystem API
 * ------------------------------------------------------------------------- */

/*
 * fs_init — initialise the filesystem.
 *           Reads the superblock from flash; if the magic is valid the
 *           existing filesystem is mounted.  A version-1 table, or one
 *           written with a different FS_MAX_FILES, is converted in place
 *           (files kept).  Otherwise a fresh empty filesystem is created.
 */
void fs_init(void);

/*
 * fs_open — open a file by name.
 *   mode uses the same VFS_O_* flags defined in vfs.h.
 *   name is 1 to FS_NAME_MAX - 1 characters after an optional leading '/';
 *   a longer or empty name fails rather than being stored cut short.
 *   Also fails if the file does not exist (without VFS_O_CREAT), if the file
 *   or fd table is full, or if another fd is open for writing.
 *   VFS_O_TRUNC and VFS_O_APPEND count only when opening for writing.
 *   Returns an internal FS fd on success, or -1 on failure.
 */
int fs_open(const char *name, int mode);

/*
 * fs_read — read up to n bytes from an open FS fd.
 *           Reads directly from XIP-mapped flash (zero RAM overhead).
 *           Every fd but the writer's sees the file as last committed by
 *           fs_close(); the writer's fd reads its own pending data.
 *           Returns the number of bytes read, 0 at the end of the file, or
 *           -1 for an fd whose file was deleted or formatted away.
 */
int fs_read(int fd, uint8_t *buf, uint32_t n);

/*
 * fs_write — write n bytes to an open FS fd.
 *            Data goes to clusters the file does not use yet (copy on
 *            write), 4 KB at a time through the write buffer; fs_close()
 *            makes them the file.  The new data and size are not visible to
 *            other fds (or ls) until then.
 *            Returns the number of bytes taken: fewer than n when the
 *            filesystem fills up, and -1 if nothing could be written, the
 *            fd was not opened for writing, or a flash write failed.
 */
int fs_write(int fd, const uint8_t *buf, uint32_t n);

/*
 * fs_close — close an open FS fd.
 *            If the fd was opened for writing and the file changed (data
 *            written, or opened with VFS_O_TRUNC), the last buffered sector
 *            is written, then the table and the directory: the new file
 *            replaces the old one all at once.  The write buffer is released
 *            either way.  Returns -1 if the commit failed (the old file stays).
 */
int fs_close(int fd);

/*
 * fs_delete — delete a file by name.
 *   Returns 0 on success, -1 if the file is not found (always the case for
 *   a name longer than FS_NAME_MAX - 1 characters).  fds still open on the
 *   file stay allocated but stale: reads and writes fail, and fs_close()
 *   frees them.  Pending writes to it are discarded.
 */
int fs_delete(const char *name);

/*
 * fs_list — iterate over all files.
 *   The callback is called once per existing file with its fs_entry_t.
 *   Iteration stops early if the callback returns a non-zero value.
 *   The filesystem is locked meanwhile: the callback must not call any fs_*
 *   or vfs_* function, or it waits for itself for ever.
 */
void fs_list(int (*callback)(const fs_entry_t *entry));

/*
 * fs_format — erase all files and reset the superblock on flash.
 *             Writes an empty directory and an all-free table; data sectors
 *             are erased when they are next used.  Open fds become stale,
 *             as after fs_delete().
 */
void fs_format(void);

/*
 * fs_free_bytes — free space: the number of free clusters times
 *                 FS_CLUSTER_SIZE.  Clusters held by a write still open
 *                 count as used.
 */
uint32_t fs_free_bytes(void);

/*
 * fs_total_bytes — the data area: FS_CLUSTERS times FS_CLUSTER_SIZE.
 */
uint32_t fs_total_bytes(void);

#endif /* KERNEL_FS_H */
