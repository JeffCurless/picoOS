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
 * in a product or service without prior written permission from the copyright holder.
 */

/*
 * tests/fs/test_fs.c — host-native tests for the picoOS flash filesystem.
 *
 * Flash hardware (XIP reads, erase, program, multicore lockout) is replaced
 * by the RAM-backed mock in mock_flash.c.  Each test calls fs_reset() which
 * re-initialises the mock buffer and formats a fresh filesystem.
 *
 * Build (from tests/):
 *   cmake -B build && make -C build
 *   ./build/test_fs
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stddef.h>

#include "fs.h"
#include "arch.h"   /* FLASH_PAGE_SIZE (host stubs) */
#include "vfs.h"    /* VFS_O_* flags */
#include "mock_flash.h"
#include "../framework.h"

/* -------------------------------------------------------------------------
 * Per-test setup: reset mock flash and format a clean filesystem.
 * ------------------------------------------------------------------------- */
static void fs_reset(void)
{
    mock_flash_init();
    fs_init();     /* initialises fs_mutex; formats the blank (0xFF) flash */
    fs_format();
}

/* -------------------------------------------------------------------------
 * Helper: count files via fs_list()
 * ------------------------------------------------------------------------- */
static int file_count;
static int count_files_cb(const fs_entry_t *e) { (void)e; file_count++; return 0; }

static int count_files(void)
{
    file_count = 0;
    fs_list(count_files_cb);
    return file_count;
}

/* -------------------------------------------------------------------------
 * Helper: find a file's size via fs_list()
 * ------------------------------------------------------------------------- */
static const char *find_name;
static uint32_t   found_size;
static int find_file_cb(const fs_entry_t *e)
{
    if (strncmp(e->name, find_name, FS_NAME_MAX) == 0) {
        found_size = e->size;
        return 1;   /* stop iteration */
    }
    return 0;
}

static int file_size(const char *name)
{
    find_name  = name;
    found_size = (uint32_t)-1;
    fs_list(find_file_cb);
    return (found_size == (uint32_t)-1) ? -1 : (int)found_size;
}

/* -------------------------------------------------------------------------
 * Helpers for the raw flash layout (fs.h): directory copies A and B, table
 * copies A and B.
 * ------------------------------------------------------------------------- */
#define SECTOR(s)   (mock_flash_buf + (size_t)(s) * FS_BLOCK_SIZE)
#define META(k)     (1u + FS_CLUSTERS * FS_CLUSTER_SECTORS + (k))

typedef struct {
    uint32_t magic, seq, crc, clusters;
    uint16_t next[FS_CLUSTERS];
} raw_table_t;

static fs_superblock_t *dir_copy(int slot)
{
    return (fs_superblock_t *)(void *)SECTOR(slot == 0 ? 0u : META(0u));
}

static raw_table_t *table_copy(int slot)
{
    return (raw_table_t *)(void *)SECTOR(META(1u + (uint32_t)slot));
}

/* The newest version-3 directory copy (no CRC check: the tests break it). */
static fs_superblock_t *cur_dir(void)
{
    fs_superblock_t *best = NULL;
    for (int i = 0; i < 2; i++) {
        fs_superblock_t *d = dir_copy(i);
        if (d->magic == FS_SUPERBLOCK_MAGIC && d->version == FS_VERSION &&
            (best == NULL || d->seq > best->seq)) {
            best = d;
        }
    }
    return best;
}

/* The table copy the newest directory names. */
static raw_table_t *cur_table(void)
{
    fs_superblock_t *d = cur_dir();
    for (int i = 0; i < 2; i++) {
        if (d != NULL && table_copy(i)->magic == FS_TABLE_MAGIC &&
            table_copy(i)->seq == d->table_seq) {
            return table_copy(i);
        }
    }
    return NULL;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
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

static uint32_t crc_hole(const uint8_t *p, size_t at, size_t len)
{
    static const uint8_t zero[4] = { 0u, 0u, 0u, 0u };
    uint32_t crc = crc32_update(0u, p, at);
    crc = crc32_update(crc, zero, 4u);
    return crc32_update(crc, p + at + 4u, len - at - 4u);
}

/* Re-sign a directory or table copy a test has edited. */
static void fix_dir_crc(fs_superblock_t *d)
{
    d->crc = crc_hole((const uint8_t *)d, offsetof(fs_superblock_t, crc),
                      offsetof(fs_superblock_t, files) + d->max_files * sizeof(fs_entry_t));
}

static void fix_table_crc(raw_table_t *t)
{
    t->crc = crc_hole((const uint8_t *)t, offsetof(raw_table_t, crc),
                      offsetof(raw_table_t, next) + t->clusters * 2u);
}

/* Entry of a file, by name, from fs_list(). */
static fs_entry_t found_entry;
static int entry_cb(const fs_entry_t *e)
{
    if (strncmp(e->name, find_name, FS_NAME_MAX) == 0) {
        found_entry = *e;
        return 1;
    }
    return 0;
}

static bool get_entry(const char *name, fs_entry_t *out)
{
    find_name = name;
    memset(&found_entry, 0, sizeof(found_entry));
    fs_list(entry_cb);
    *out = found_entry;
    return found_entry.used;
}

/* Fill buf with a pattern that differs per seed and per position. */
static void pattern(uint8_t *buf, uint32_t n, uint32_t seed)
{
    for (uint32_t i = 0u; i < n; i++) {
        buf[i] = (uint8_t)((i * 7u + seed * 31u + (i >> 8)) & 0xFFu);
    }
}

/* Write a whole file (create + truncate) in pieces of chunk bytes. */
static int write_file(const char *name, const uint8_t *data, uint32_t n, uint32_t chunk)
{
    int fd = fs_open(name, VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    if (fd < 0) return -1;
    uint32_t done = 0u;
    while (done < n) {
        uint32_t c = (n - done < chunk) ? n - done : chunk;
        int w = fs_write(fd, data + done, c);
        if (w <= 0) break;
        done += (uint32_t)w;
    }
    int rc = fs_close(fd);
    return (rc == 0) ? (int)done : -1;
}

/* Does the file hold exactly data[0..n)? */
static bool file_is(const char *name, const uint8_t *data, uint32_t n)
{
    static uint8_t rbuf[FS_CLUSTERS * FS_CLUSTER_SIZE + 1u];
    int fd = fs_open(name, VFS_O_RDONLY);
    if (fd < 0) return false;
    uint32_t got = 0u;
    int r;
    while ((r = fs_read(fd, rbuf + got, 1000u)) > 0) {
        got += (uint32_t)r;
    }
    fs_close(fd);
    return got == n && memcmp(rbuf, data, n) == 0;
}

/* Clusters a file of n bytes needs. */
static uint32_t clusters_for(uint32_t n)
{
    return (n + FS_CLUSTER_SIZE - 1u) / FS_CLUSTER_SIZE;
}

/* -------------------------------------------------------------------------
 * test_format_creates_valid_superblock
 * After fs_format(), the on-flash superblock must have the correct magic,
 * version, and a file_count of zero.
 * ------------------------------------------------------------------------- */
static void test_format_creates_valid_superblock(void)
{
    BEGIN_TEST(format_creates_valid_superblock);
    mock_flash_init();
    fs_init();     /* initialises fs_mutex before fs_format() takes it */
    fs_format();

    /* Re-read the superblock through fs_init to confirm flash contents. */
    fs_init();
    CHECK(count_files() == 0, "file_count must be 0 after fresh format");

    /* Verify the newest raw directory copy and its table. */
    const fs_superblock_t *d = cur_dir();
    CHECK(d != NULL, "a version-3 directory copy must be on flash");
    CHECK(d->file_count == 0u,            "file_count must be 0 on flash");
    CHECK(d->max_files == FS_MAX_FILES,   "max_files must be this build's FS_MAX_FILES");
    CHECK(d->clusters == FS_CLUSTERS && d->cluster_sectors == FS_CLUSTER_SECTORS,
          "the directory records this build's geometry");
    const raw_table_t *t = cur_table();
    CHECK(t != NULL && t->clusters == FS_CLUSTERS, "the table it names is on flash");
    CHECK(fs_free_bytes() == fs_total_bytes() &&
          fs_total_bytes() == FS_CLUSTERS * FS_CLUSTER_SIZE, "everything is free");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_format_idempotent
 * Calling fs_format() twice must leave a valid empty filesystem.
 * ------------------------------------------------------------------------- */
static void test_format_idempotent(void)
{
    BEGIN_TEST(format_idempotent);
    fs_reset();
    fs_format();   /* second format */
    fs_init();
    CHECK(count_files() == 0, "file_count must still be 0 after double format");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_corrupt_superblock_triggers_reformat
 * Writing bad magic to the flash superblock, then calling fs_init(), must
 * trigger a reformat (the corrupted data cannot be mounted).
 * ------------------------------------------------------------------------- */
static void test_corrupt_superblock_triggers_reformat(void)
{
    BEGIN_TEST(corrupt_superblock_triggers_reformat);
    fs_reset();

    /* Create a file so we can confirm the reformat wiped it. */
    int fd = fs_open("keep.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "file creation must succeed before corruption test");
    fs_close(fd);
    CHECK(count_files() == 1, "one file must exist before corruption");

    /* Corrupt the magic word of both directory copies. */
    dir_copy(0)->magic = 0xDEADBEEFu;
    dir_copy(1)->magic = 0xDEADBEEFu;

    /* fs_init must detect the invalid magic and reformat. */
    fs_init();
    CHECK(count_files() == 0,
          "reformat on bad magic must result in empty filesystem");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_create_file_persists_metadata
 * Creating and closing a file must persist its metadata to flash.  After a
 * simulated reboot (fs_init() re-reading the flash), the file must still
 * appear in the directory listing.
 * ------------------------------------------------------------------------- */
static void test_create_file_persists_metadata(void)
{
    BEGIN_TEST(create_file_persists_metadata_across_reinit);
    fs_reset();

    int fd = fs_open("persist.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "file creation must succeed");
    fs_close(fd);

    /* Simulate reboot: re-read superblock from mock flash. */
    fs_init();
    CHECK(count_files() == 1, "file must still exist after fs_init re-reads flash");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_write_read_small
 * Write 32 bytes, close, reopen for read, verify the exact bytes come back.
 * ------------------------------------------------------------------------- */
static void test_write_read_small(void)
{
    BEGIN_TEST(write_read_small);
    fs_reset();

    const uint8_t payload[32] = {
        0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,
        0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F,0x10,
        0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,
        0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F,0x20,
    };

    int wfd = fs_open("small.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    CHECK(wfd >= 0, "write open must succeed");
    int written = fs_write(wfd, payload, 32u);
    CHECK(written == 32, "write must report 32 bytes written");
    fs_close(wfd);

    int rfd = fs_open("small.txt", VFS_O_RDONLY);
    CHECK(rfd >= 0, "read open must succeed");

    uint8_t buf[32] = {0};
    int read_n = fs_read(rfd, buf, 32u);
    CHECK(read_n == 32, "read must return 32 bytes");
    CHECK(memcmp(buf, payload, 32) == 0, "read data must exactly match written data");
    fs_close(rfd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_write_read_multi_cluster
 * A file of several clusters, written in odd-sized pieces that straddle
 * sector and cluster boundaries, reads back whole before and after a reboot.
 * ------------------------------------------------------------------------- */
static void test_write_read_multi_cluster(void)
{
    BEGIN_TEST(write_read_multi_cluster);
    fs_reset();

    static uint8_t wbuf[3u * FS_CLUSTER_SIZE + 123u];
    uint32_t n = (uint32_t)sizeof(wbuf);
    pattern(wbuf, n, 1u);

    CHECK(write_file("big.bin", wbuf, n, 1000u) == (int)n, "all bytes are taken");
    CHECK(file_size("big.bin") == (int)n, "the size is published");
    CHECK(file_is("big.bin", wbuf, n), "the data reads back");
    fs_entry_t e;
    CHECK(get_entry("big.bin", &e) && e.block_count == 4u, "four clusters in the chain");
    CHECK(fs_free_bytes() == fs_total_bytes() - 4u * FS_CLUSTER_SIZE, "four clusters used");

    fs_init();
    CHECK(file_is("big.bin", wbuf, n), "and again after a reboot");
    CHECK(fs_free_bytes() == fs_total_bytes() - 4u * FS_CLUSTER_SIZE,
          "free space is the same after a reboot");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_fill_until_full
 * Writing past the free space is a short write, then -1.  The bytes taken
 * are committed, and deleting the file gives every cluster back.
 * ------------------------------------------------------------------------- */
static void test_fill_until_full(void)
{
    BEGIN_TEST(fill_until_full_then_delete);
    fs_reset();

    static uint8_t fill[FS_CLUSTERS * FS_CLUSTER_SIZE + 4096u];
    uint32_t total = fs_total_bytes();
    pattern(fill, (uint32_t)sizeof(fill), 2u);

    int fd = fs_open("fill.bin", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    int w  = fs_write(fd, fill, (uint32_t)sizeof(fill));
    CHECK(w == (int)total, "the write stops at the size of the filesystem");
    CHECK(fs_free_bytes() == 0u, "nothing is free while it is open");
    CHECK(fs_write(fd, fill, 1u) == -1, "the next write takes nothing");
    CHECK(fs_close(fd) == 0, "close commits what was taken");
    CHECK(file_is("fill.bin", fill, total), "and it reads back");

    /* Copy on write: with no free cluster even overwriting one byte fails. */
    fd = fs_open("fill.bin", VFS_O_WRONLY);
    CHECK(fs_write(fd, fill, 1u) == -1, "an overwrite needs a free cluster");
    CHECK(fs_close(fd) == 0, "a close with nothing written is fine");

    CHECK(fs_delete("fill.bin") == 0, "delete");
    CHECK(fs_free_bytes() == total, "every cluster is free again");
    fs_init();
    CHECK(fs_free_bytes() == total, "also after a reboot");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_overwrite_copy_on_write
 * Overwriting the start of a file (no truncate, no append) changes those
 * bytes only.  Readers see the old file until close, and the clusters the
 * old file alone used come back afterwards.
 * ------------------------------------------------------------------------- */
static void test_overwrite_copy_on_write(void)
{
    BEGIN_TEST(overwrite_copy_on_write);
    fs_reset();

    static uint8_t old_data[2u * FS_CLUSTER_SIZE + 500u];
    static uint8_t new_data[sizeof(old_data)];
    uint32_t n = (uint32_t)sizeof(old_data);
    pattern(old_data, n, 3u);
    write_file("cow.bin", old_data, n, n);
    fs_entry_t before;
    get_entry("cow.bin", &before);
    uint32_t free0 = fs_free_bytes();

    /* Change 100 bytes in the second sector of the file. */
    memcpy(new_data, old_data, n);
    for (uint32_t i = 0u; i < 100u; i++) new_data[FS_BLOCK_SIZE + 10u + i] ^= 0x5Au;

    int r = fs_open("cow.bin", VFS_O_RDONLY);
    uint8_t first[16];
    CHECK(fs_read(r, first, sizeof(first)) == 16, "a reader is part way in");

    int w = fs_open("cow.bin", VFS_O_RDWR);
    uint8_t skip[FS_BLOCK_SIZE + 10u];
    CHECK(fs_read(w, skip, sizeof(skip)) == (int)sizeof(skip), "the writer reads up to the change");
    CHECK(fs_write(w, new_data + FS_BLOCK_SIZE + 10u, 100u) == 100, "and overwrites 100 bytes");
    CHECK(fs_free_bytes() == free0 - FS_CLUSTER_SIZE, "one new cluster is taken");
    CHECK(file_is("cow.bin", old_data, n), "other fds still see the old file");
    CHECK(fs_close(w) == 0, "close commits");

    CHECK(file_is("cow.bin", new_data, n), "a new reader sees the change");
    CHECK(file_size("cow.bin") == (int)n, "the size is unchanged");
    CHECK(fs_free_bytes() == free0, "the old cluster was freed");
    fs_entry_t after;
    get_entry("cow.bin", &after);
    CHECK(after.block_count == before.block_count, "same number of clusters");

    /* The reader opened before the commit goes on in the new file. */
    uint8_t rest[sizeof(old_data)];
    uint32_t got = 0u;
    int k;
    while ((k = fs_read(r, rest + got, 777u)) > 0) got += (uint32_t)k;
    CHECK(got == n - 16u && memcmp(rest, new_data + 16, n - 16u) == 0,
          "an older reader continues in the committed file");
    fs_close(r);

    fs_init();
    CHECK(file_is("cow.bin", new_data, n), "the change survives a reboot");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_trunc_frees_clusters
 * Truncating a big file to a small one frees the clusters it no longer uses.
 * ------------------------------------------------------------------------- */
static void test_trunc_frees_clusters(void)
{
    BEGIN_TEST(trunc_frees_clusters);
    fs_reset();

    static uint8_t data[3u * FS_CLUSTER_SIZE];
    pattern(data, (uint32_t)sizeof(data), 4u);
    write_file("t.bin", data, (uint32_t)sizeof(data), 4096u);
    CHECK(fs_free_bytes() == fs_total_bytes() - 3u * FS_CLUSTER_SIZE, "three clusters used");

    write_file("t.bin", data, 10u, 10u);
    CHECK(file_is("t.bin", data, 10u), "the short file reads back");
    CHECK(fs_free_bytes() == fs_total_bytes() - FS_CLUSTER_SIZE, "one cluster used");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_read_eof_returns_zero
 * Reading past end-of-file must return 0 (not an error).
 * ------------------------------------------------------------------------- */
static void test_read_eof_returns_zero(void)
{
    BEGIN_TEST(read_at_eof_returns_zero);
    fs_reset();

    uint8_t data[10] = {1,2,3,4,5,6,7,8,9,10};
    int wfd = fs_open("eof.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(wfd, data, 10u);
    fs_close(wfd);

    int rfd = fs_open("eof.txt", VFS_O_RDONLY);
    uint8_t buf[20];
    int r = fs_read(rfd, buf, 10u);
    CHECK(r == 10, "first read must return 10 bytes");
    int r2 = fs_read(rfd, buf, 10u);
    CHECK(r2 == 0, "read past EOF must return 0");
    fs_close(rfd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_delete_removes_file
 * After fs_delete(), the file must no longer appear in the listing.
 * ------------------------------------------------------------------------- */
static void test_delete_removes_file(void)
{
    BEGIN_TEST(delete_removes_file_from_directory);
    fs_reset();

    int fd = fs_open("gone.txt", VFS_O_CREAT | VFS_O_WRONLY);
    fs_close(fd);
    CHECK(count_files() == 1, "file must exist before delete");

    int rc = fs_delete("gone.txt");
    CHECK(rc == 0, "fs_delete must return 0 on success");
    CHECK(count_files() == 0, "directory must be empty after delete");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_delete_reclaims_slot
 * After deleting a file, creating a new file with the same name must succeed.
 * ------------------------------------------------------------------------- */
static void test_delete_reclaims_slot(void)
{
    BEGIN_TEST(delete_reclaims_directory_slot);
    fs_reset();

    int fd = fs_open("reuse.txt", VFS_O_CREAT | VFS_O_WRONLY);
    fs_close(fd);
    fs_delete("reuse.txt");

    int fd2 = fs_open("reuse.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd2 >= 0, "creating a file with a previously deleted name must succeed");
    fs_close(fd2);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_max_files_limit
 * Creating FS_MAX_FILES files must succeed; the next creation must fail.
 * ------------------------------------------------------------------------- */
static void test_max_files_limit(void)
{
    BEGIN_TEST(max_files_limit);
    fs_reset();

    char name[16];
    bool all_ok = true;
    uint8_t dummy = 0xAA;
    for (int i = 0; i < (int)FS_MAX_FILES; i++) {
        /* Use short names to stay within FS_NAME_MAX. */
        snprintf(name, sizeof(name), "f%d", i);
        int fd = fs_open(name, VFS_O_CREAT | VFS_O_WRONLY);
        if (fd < 0) { all_ok = false; break; }
        /* Write one byte so dirty=true; fs_close will then flush and release
         * the scratch buffer, allowing the next file to be opened for write. */
        fs_write(fd, &dummy, 1u);
        fs_close(fd);
    }
    CHECK(all_ok, "creating FS_MAX_FILES files must all succeed");

    /* One more must fail — directory is full. */
    int overflow = fs_open("extra", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(overflow < 0, "creating a file beyond FS_MAX_FILES must return -1");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_file_name_boundary
 * A name of exactly FS_NAME_MAX - 1 characters must be stored and found.
 * ------------------------------------------------------------------------- */
static void test_file_name_boundary(void)
{
    BEGIN_TEST(file_name_at_max_length_boundary);
    fs_reset();

    /* FS_NAME_MAX includes the NUL terminator; max usable chars = 15. */
    char long_name[FS_NAME_MAX];
    memset(long_name, 'x', FS_NAME_MAX - 1u);
    long_name[FS_NAME_MAX - 1u] = '\0';

    int wfd = fs_open(long_name, VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(wfd >= 0, "open with max-length name must succeed");
    fs_close(wfd);

    int rfd = fs_open(long_name, VFS_O_RDONLY);
    CHECK(rfd >= 0, "re-opening max-length named file must succeed");
    fs_close(rfd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_file_name_too_long_rejected  (issue #7)
 * A name of FS_NAME_MAX or more characters cannot be stored whole.  It used
 * to be stored cut to FS_NAME_MAX - 1, which the lookup never matched: each
 * create made a duplicate, and fs_delete() with the full name found none.
 * Now open fails and nothing is created.  Empty names fail too.
 * ------------------------------------------------------------------------- */
static void test_file_name_too_long_rejected(void)
{
    BEGIN_TEST(file_name_too_long_rejected);
    fs_reset();

    char long_name[FS_NAME_MAX + 1u];
    memset(long_name, 'y', FS_NAME_MAX);
    long_name[FS_NAME_MAX] = '\0';   /* FS_NAME_MAX chars: one too many */

    for (int i = 0; i < 2; i++) {
        int fd = fs_open(long_name, VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
        CHECK(fd < 0, "create with an over-long name must fail");
        if (fd >= 0) { fs_close(fd); }
    }
    CHECK(count_files() == 0, "no entry (truncated or not) is created");
    CHECK(fs_delete(long_name) == -1, "delete of an over-long name reports not found");

    /* The cut-down name is an ordinary file, unrelated to the long one. */
    char short_name[FS_NAME_MAX];
    memcpy(short_name, long_name, FS_NAME_MAX - 1u);
    short_name[FS_NAME_MAX - 1u] = '\0';
    int fd = fs_open(short_name, VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "the 15-char prefix is still a valid name");
    fs_close(fd);
    CHECK(fs_open(long_name, VFS_O_RDONLY) < 0, "long name does not alias its prefix");
    CHECK(count_files() == 1, "exactly one file exists");

    CHECK(fs_open("", VFS_O_CREAT | VFS_O_WRONLY) < 0, "empty name must fail");
    CHECK(fs_open("/", VFS_O_CREAT | VFS_O_WRONLY) < 0, "\"/\" alone must fail");
    CHECK(count_files() == 1, "failed opens created nothing");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_trunc_zeroes_content
 * Writing data, closing, reopening with VFS_O_TRUNC, then closing without
 * writing must produce a zero-length file.
 * ------------------------------------------------------------------------- */
static void test_trunc_zeroes_content(void)
{
    BEGIN_TEST(trunc_clears_file_content);
    fs_reset();

    /* Write 64 bytes of data. */
    uint8_t data[64];
    memset(data, 0xAB, 64);
    int w = fs_open("trunc.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w, data, 64u);
    fs_close(w);
    CHECK(file_size("trunc.txt") == 64, "file must be 64 bytes after first write");

    /* Reopen with TRUNC and close without writing. */
    int t = fs_open("trunc.txt", VFS_O_WRONLY | VFS_O_TRUNC);
    CHECK(t >= 0, "truncate re-open must succeed");
    fs_close(t);

    CHECK(file_size("trunc.txt") == 0, "file must be 0 bytes after truncate close");

    /* #18: the truncation used to live in RAM only; a reboot (fs_init)
     * brought the 64 bytes back. */
    fs_init();
    CHECK(file_size("trunc.txt") == 0, "file must still be 0 bytes after re-init");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_append_adds_to_end
 * Write N bytes, close, reopen with VFS_O_APPEND, write M bytes.  The total
 * size must be N + M and reading from the start must yield N + M bytes.
 * ------------------------------------------------------------------------- */
static void test_append_adds_to_end(void)
{
    BEGIN_TEST(append_extends_file);
    fs_reset();

    uint8_t part1[32], part2[16];
    memset(part1, 0x11, 32);
    memset(part2, 0x22, 16);

    int w1 = fs_open("app.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w1, part1, 32u);
    fs_close(w1);

    int w2 = fs_open("app.txt", VFS_O_WRONLY | VFS_O_APPEND);
    CHECK(w2 >= 0, "append open must succeed");
    fs_write(w2, part2, 16u);
    fs_close(w2);

    CHECK(file_size("app.txt") == 48, "file size must be 32 + 16 = 48 after append");

    uint8_t rbuf[48] = {0};
    int rfd = fs_open("app.txt", VFS_O_RDONLY);
    int r = fs_read(rfd, rbuf, 48u);
    fs_close(rfd);
    CHECK(r == 48, "read must return all 48 bytes");
    CHECK(memcmp(rbuf, part1, 32) == 0, "first 32 bytes must match part1");
    CHECK(memcmp(rbuf + 32, part2, 16) == 0, "last 16 bytes must match part2");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_append_across_cluster
 * Appending to a file whose last cluster is part full fills it and goes on
 * into a new one; the earlier clusters are not copied.
 * ------------------------------------------------------------------------- */
static void test_append_across_cluster(void)
{
    BEGIN_TEST(append_across_cluster_boundary);
    fs_reset();

    static uint8_t data[2u * FS_CLUSTER_SIZE + 300u];
    uint32_t n1 = FS_CLUSTER_SIZE + FS_CLUSTER_SIZE / 2u;
    uint32_t n  = (uint32_t)sizeof(data);
    pattern(data, n, 5u);
    write_file("log.txt", data, n1, n1);
    fs_entry_t before;
    get_entry("log.txt", &before);

    int w = fs_open("log.txt", VFS_O_WRONLY | VFS_O_APPEND);
    CHECK(fs_write(w, data + n1, n - n1) == (int)(n - n1), "append takes all of it");
    CHECK(fs_close(w) == 0, "close commits");
    CHECK(file_is("log.txt", data, n), "the file is both parts");

    fs_entry_t after;
    get_entry("log.txt", &after);
    CHECK(after.start_block == before.start_block, "the first cluster is kept, not copied");
    CHECK(after.block_count == clusters_for(n), "the chain has grown");
    CHECK(fs_free_bytes() == fs_total_bytes() - clusters_for(n) * FS_CLUSTER_SIZE,
          "no cluster leaked");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_open_rdonly_write_fails
 * fs_write on a read-only fd must return -1.
 * ------------------------------------------------------------------------- */
static void test_open_rdonly_write_fails(void)
{
    BEGIN_TEST(write_to_rdonly_fd_fails);
    fs_reset();

    /* Create and populate a file. */
    int w = fs_open("ro.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    uint8_t d[4] = {1,2,3,4};
    fs_write(w, d, 4u);
    fs_close(w);

    /* Open read-only and try to write. */
    int r = fs_open("ro.txt", VFS_O_RDONLY);
    CHECK(r >= 0, "read-only open must succeed");
    int rc = fs_write(r, d, 4u);
    CHECK(rc == -1, "fs_write on a read-only fd must return -1");
    fs_close(r);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_scratch_owner_enforces_single_writer
 * Opening a second file for writing while the first is still open must fail.
 * ------------------------------------------------------------------------- */
static void test_scratch_owner_enforces_single_writer(void)
{
    BEGIN_TEST(scratch_owner_single_writer_enforcement);
    fs_reset();

    int fd_a = fs_open("a.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd_a >= 0, "first write open must succeed");

    int fd_b = fs_open("b.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd_b < 0,
          "second write open while first is active must fail (scratch buffer busy)");

    /* Close without writing: fs_close releases the write buffer anyway. */
    uint8_t d = 0x55;
    fs_close(fd_a);

    /* Scratch buffer is now free; opening b.txt for write must succeed. */
    int fd_c = fs_open("b.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd_c >= 0, "write open must succeed once scratch buffer is released");
    fs_write(fd_c, &d, 1u);
    fs_close(fd_c);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_metadata_change_keeps_pending_write
 * Creating and deleting files rewrites the superblock.  That must not touch
 * the write buffer of a file that is still open for writing.
 * ------------------------------------------------------------------------- */
static void test_metadata_change_keeps_pending_write(void)
{
    BEGIN_TEST(metadata_change_keeps_pending_write);
    fs_reset();

    int old = fs_open("old.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    uint8_t x = 0x11;
    fs_write(old, &x, 1u);
    fs_close(old);

    const uint8_t payload[8] = { 'p','e','n','d','i','n','g','!' };
    int wfd = fs_open("w.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    CHECK(wfd >= 0, "write open must succeed");
    CHECK(fs_write(wfd, payload, 8u) == 8, "write must report 8 bytes");

    /* Create a new file (read-only open) and delete another while w.txt
     * still holds the write buffer. */
    int nfd = fs_open("new.txt", VFS_O_CREAT | VFS_O_RDONLY);
    CHECK(nfd >= 0, "creating another file must succeed");
    fs_close(nfd);
    CHECK(fs_delete("old.txt") == 0, "deleting another file must succeed");

    CHECK(fs_close(wfd) == 0, "close must commit");

    int rfd = fs_open("w.txt", VFS_O_RDONLY);
    uint8_t buf[8] = {0};
    CHECK(fs_read(rfd, buf, 8u) == 8, "read must return 8 bytes");
    CHECK(memcmp(buf, payload, 8) == 0,
          "pending data must survive superblock rewrites");
    fs_close(rfd);

    CHECK(fs_open("new.txt", VFS_O_RDONLY) >= 0, "new.txt must exist");

    END_TEST();
}


/* -------------------------------------------------------------------------
 * make_old_fs — write a version-1 or -2 filesystem straight into blank mock
 * flash: file i (named "o<i>", contents pattern i, sizes[i] bytes) in
 * sector i + 1.  max_files is recorded in version 2 only.
 * ------------------------------------------------------------------------- */
static void make_old_fs(uint32_t version, uint32_t max_files, uint32_t n, const uint32_t *sizes)
{
    mock_flash_init();
    uint8_t *sb = mock_flash_buf;
    uint32_t hdr = (version == 1u) ? 12u : 16u;
    ((uint32_t *)(void *)sb)[0] = FS_SUPERBLOCK_MAGIC;
    ((uint32_t *)(void *)sb)[1] = version;
    ((uint32_t *)(void *)sb)[2] = n;
    if (version == 2u) ((uint32_t *)(void *)sb)[3] = max_files;
    for (uint32_t i = 0u; i < n; i++) {
        fs_entry_t e;
        memset(&e, 0, sizeof(e));
        e.used = true;
        snprintf(e.name, sizeof(e.name), "o%u", (unsigned)i);
        e.size        = sizes[i];
        e.start_block = i;
        e.block_count = 1u;
        memcpy(sb + hdr + i * sizeof(fs_entry_t), &e, sizeof(e));
        pattern(SECTOR(1u + i), sizes[i], 10u + i);
    }
}

static bool old_file_ok(uint32_t i, uint32_t size)
{
    static uint8_t want[FS_BLOCK_SIZE];
    char name[FS_NAME_MAX];
    snprintf(name, sizeof(name), "o%u", (unsigned)i);
    pattern(want, size, 10u + i);
    return file_is(name, want, size);
}

/* -------------------------------------------------------------------------
 * test_v2_converted  (format version 3)
 * A version-2 filesystem keeps every file.  With one-sector clusters each
 * stays where it is; with bigger ones it is copied.  The old directory in
 * sector 0 stays until the new one is committed to copy B.
 * ------------------------------------------------------------------------- */
static void test_v2_converted(void)
{
    BEGIN_TEST(v2_filesystem_converted);
    const uint32_t sizes[5] = { 5u, 0u, 4096u, 1000u, 1u };
    make_old_fs(2u, FS_MAX_FILES, 5u, sizes);

    fs_init();
    CHECK(count_files() == 5, "all five files are kept");
    bool ok = true;
    for (uint32_t i = 0u; i < 5u; i++) ok = ok && old_file_ok(i, sizes[i]);
    CHECK(ok, "with their sizes and data");
    CHECK(dir_copy(1)->magic == FS_SUPERBLOCK_MAGIC && dir_copy(1)->version == FS_VERSION,
          "the new directory is in copy B");
    CHECK(((uint32_t *)(void *)SECTOR(0u))[1] == 2u, "sector 0 still holds the old one");
    fs_entry_t e;
    get_entry("o2", &e);
    if (FS_CLUSTER_SECTORS == 1u) {
        CHECK(e.start_block == 2u, "one-sector clusters: converted in place");
    } else {
        CHECK(1u + e.start_block * FS_CLUSTER_SECTORS > FS_MAX_FILES,
              "bigger clusters: copied past the old files");
    }
    CHECK(fs_free_bytes() == fs_total_bytes() - 4u * FS_CLUSTER_SIZE,
          "four clusters used (the empty file has none)");

    fs_init();
    CHECK(count_files() == 5, "the next boot mounts it without converting again");

    /* The next directory write goes to copy A, over the old superblock. */
    fs_close(fs_open("new", VFS_O_CREAT | VFS_O_WRONLY));
    CHECK(dir_copy(0)->version == FS_VERSION, "copy A is version 3 now");
    fs_init();
    CHECK(count_files() == 6 && old_file_ok(3u, sizes[3]), "and everything mounts");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_v1_and_other_max_files_converted  (#31)
 * A version-1 table (no max_files) converts with its files.  A version-2
 * table from a build with fewer slots drops the entries past its end, and
 * one with more slots keeps only valid entries.
 * ------------------------------------------------------------------------- */
static void test_v1_and_other_max_files_converted(void)
{
    BEGIN_TEST(v1_and_other_max_files_converted);
    const uint32_t sizes[3] = { 5u, 6u, 7u };

    make_old_fs(1u, 0u, 3u, sizes);
    fs_init();
    CHECK(count_files() == 3 && old_file_ok(1u, 6u), "a v1 table converts with its files");

    make_old_fs(2u, 2u, 3u, sizes);
    fs_init();
    CHECK(count_files() == 2, "entries past the old table end are dropped");
    CHECK(file_size("o2") == -1, "o2 is gone");
    CHECK(cur_dir()->max_files == FS_MAX_FILES, "the table is written back with our size");

    make_old_fs(2u, FS_MAX_FILES + 16u, 3u, sizes);
    fs_init();
    CHECK(count_files() == 3, "a larger table keeps the valid entries only");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_v3_other_max_files_converted
 * A version-3 directory written with fewer slots drops the entries past
 * its end; their clusters are freed.
 * ------------------------------------------------------------------------- */
static void test_v3_other_max_files_converted(void)
{
    BEGIN_TEST(v3_other_max_files_converted);
    fs_reset();
    uint8_t d[10];
    pattern(d, 10u, 6u);
    write_file("f0", d, 10u, 10u);
    write_file("f1", d, 10u, 10u);
    write_file("f2", d, 10u, 10u);

    fs_superblock_t *cd = cur_dir();
    cd->max_files = 2u;
    fix_dir_crc(cd);
    fs_init();
    CHECK(count_files() == 2 && file_size("f2") == -1, "f2 (slot 2) is dropped");
    CHECK(file_is("f1", d, 10u), "f1 is kept");
    CHECK(fs_free_bytes() == fs_total_bytes() - 2u * FS_CLUSTER_SIZE, "f2's cluster is free");
    CHECK(cur_dir()->max_files == FS_MAX_FILES, "written back with our size");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_other_cluster_size_formats
 * Clusters of another size do not line up with ours: mount formats.
 * ------------------------------------------------------------------------- */
static void test_other_cluster_size_formats(void)
{
    BEGIN_TEST(other_cluster_size_formats);
    fs_reset();
    write_file("x", (const uint8_t *)"x", 1u, 1u);

    fs_superblock_t *cd = cur_dir();
    cd->cluster_sectors = (uint16_t)(FS_CLUSTER_SECTORS + 1u);
    fix_dir_crc(cd);
    fs_init();
    CHECK(count_files() == 0, "the filesystem is formatted");
    fs_init();
    CHECK(count_files() == 0 && fs_free_bytes() == fs_total_bytes(),
          "and the format is what mounts next");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_broken_chain_dropped
 * Mount checks every chain.  A loop (or a chain shared with another file)
 * drops that file only, and its clusters come back.
 * ------------------------------------------------------------------------- */
static void test_broken_chain_dropped(void)
{
    BEGIN_TEST(broken_chain_dropped);
    fs_reset();
    static uint8_t data[2u * FS_CLUSTER_SIZE];
    pattern(data, (uint32_t)sizeof(data), 7u);
    write_file("good", data, 10u, 10u);
    write_file("loop", data, (uint32_t)sizeof(data), 4096u);
    fs_entry_t e;
    get_entry("loop", &e);

    raw_table_t *t = cur_table();
    t->next[t->next[e.start_block]] = (uint16_t)e.start_block;   /* 2nd -> 1st */
    fix_table_crc(t);
    fs_init();
    CHECK(file_size("loop") == -1, "the looping file is dropped");
    CHECK(file_is("good", data, 10u), "the other file is kept");
    CHECK(fs_free_bytes() == fs_total_bytes() - FS_CLUSTER_SIZE, "its clusters are free");

    /* A table copy whose CRC fails is not used. */
    write_file("loop", data, (uint32_t)sizeof(data), 4096u);
    t = cur_table();
    t->next[0] ^= 1u;            /* no fix_table_crc() */
    fs_init();
    CHECK(file_size("loop") == -1 && file_size("good") == -1,
          "with no valid table no chain can be followed");
    CHECK(fs_free_bytes() == fs_total_bytes(), "and nothing leaks");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_power_cut_during_write
 * Cut the power after every possible number of flash writes during an
 * overwrite of a multi-cluster file, then reboot.  The file must be the old
 * one or the new one, whole, and no cluster may leak.
 * ------------------------------------------------------------------------- */
static void test_power_cut_during_write(void)
{
    BEGIN_TEST(power_cut_during_write);

    static uint8_t old_data[2u * FS_CLUSTER_SIZE + 700u];
    static uint8_t new_data[2u * FS_CLUSTER_SIZE + 1700u];
    pattern(old_data, (uint32_t)sizeof(old_data), 8u);
    pattern(new_data, (uint32_t)sizeof(new_data), 9u);

    bool all_ok = true, saw_old = false, saw_new = false;
    for (long cut = 0; cut < 200 && !saw_new; cut++) {
        mock_flash_init();
        fs_init();
        write_file("keep", (const uint8_t *)"keep", 4u, 4u);
        write_file("f", old_data, (uint32_t)sizeof(old_data), 3000u);

        mock_flash_power_cut(cut);
        int fd = fs_open("f", VFS_O_WRONLY);   /* overwrite and grow */
        fs_write(fd, new_data, (uint32_t)sizeof(new_data));
        fs_close(fd);
        mock_flash_power_cut(-1);

        fs_init();                             /* reboot */
        bool is_old = file_is("f", old_data, (uint32_t)sizeof(old_data));
        bool is_new = file_is("f", new_data, (uint32_t)sizeof(new_data));
        uint32_t used = clusters_for(is_new ? (uint32_t)sizeof(new_data)
                                            : (uint32_t)sizeof(old_data)) + 1u;
        if (!(is_old || is_new) || !file_is("keep", (const uint8_t *)"keep", 4u) ||
            fs_free_bytes() != fs_total_bytes() - used * FS_CLUSTER_SIZE) {
            printf("    power cut after %ld writes: old %d new %d free %u\n",
                   cut, is_old, is_new, (unsigned)fs_free_bytes());
            all_ok = false;
        }
        saw_old = saw_old || is_old;
        saw_new = saw_new || is_new;
    }
    CHECK(all_ok, "every power cut leaves the old or the new file, and no leak");
    CHECK(saw_old && saw_new, "both outcomes were reached");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_power_cut_during_delete
 * A delete is one commit too: after a cut the file is there or gone.
 * ------------------------------------------------------------------------- */
static void test_power_cut_during_delete(void)
{
    BEGIN_TEST(power_cut_during_delete);
    static uint8_t data[FS_CLUSTER_SIZE + 10u];
    pattern(data, (uint32_t)sizeof(data), 11u);

    bool all_ok = true;
    for (long cut = 0; cut < 6; cut++) {
        mock_flash_init();
        fs_init();
        write_file("d", data, (uint32_t)sizeof(data), 4096u);
        mock_flash_power_cut(cut);
        fs_delete("d");
        mock_flash_power_cut(-1);
        fs_init();
        bool there = file_is("d", data, (uint32_t)sizeof(data));
        bool gone  = file_size("d") == -1 && fs_free_bytes() == fs_total_bytes();
        if (!(there || gone)) {
            all_ok = false;
        }
    }
    CHECK(all_ok, "the file is whole or gone");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_reader_sees_committed_file  (#31)
 * While a write is pending, other fds and fs_list see the file as it is on
 * flash; the writer's own fd sees its pending data.
 * ------------------------------------------------------------------------- */
static void test_reader_sees_committed_file(void)
{
    BEGIN_TEST(reader_sees_committed_file_during_write);
    fs_reset();

    int w0 = fs_open("rw.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w0, (const uint8_t *)"old", 3u);
    fs_close(w0);

    int w = fs_open("rw.txt", VFS_O_RDWR | VFS_O_APPEND);
    CHECK(w >= 0, "append open must succeed");
    CHECK(fs_write(w, (const uint8_t *)"-new-data", 9u) == 9, "pending write of 9 bytes");

    CHECK(file_size("rw.txt") == 3, "fs_list must still show the committed 3 bytes");
    int r = fs_open("rw.txt", VFS_O_RDONLY);
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));
    CHECK(fs_read(r, buf, sizeof(buf)) == 3 && memcmp(buf, "old", 3) == 0,
          "another fd must read the committed 3 bytes, not 0xFF past them");
    fs_close(r);

    CHECK(fs_close(w) == 0, "close must commit");
    CHECK(file_size("rw.txt") == 12, "the new size is published by close");
    r = fs_open("rw.txt", VFS_O_RDONLY);
    memset(buf, 0, sizeof(buf));
    CHECK(fs_read(r, buf, sizeof(buf)) == 12 && memcmp(buf, "old-new-data", 12) == 0,
          "a reader opened after the commit sees all of it");
    fs_close(r);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_deleted_file_fd_goes_stale  (#8)
 * An fd open on a deleted file stays allocated but fails I/O, so it cannot
 * be handed to (and then read or write) another file.
 * ------------------------------------------------------------------------- */
static void test_deleted_file_fd_goes_stale(void)
{
    BEGIN_TEST(deleted_file_fd_goes_stale);
    fs_reset();

    int w = fs_open("victim.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w, (const uint8_t *)"victim", 6u);
    fs_close(w);

    int r = fs_open("victim.txt", VFS_O_RDONLY);
    int p = fs_open("victim.txt", VFS_O_WRONLY | VFS_O_APPEND);
    CHECK(r >= 0 && p >= 0, "reader and writer open");
    CHECK(fs_delete("victim.txt") == 0, "delete while open must succeed");

    /* A new file: it must not get r's or p's fd slot. */
    int n = fs_open("other.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    CHECK(n >= 0, "a new writer can start: the deleted file's buffer was freed");
    CHECK(n != r && n != p, "the stale fds' slots are not reused");
    fs_write(n, (const uint8_t *)"other", 5u);
    fs_close(n);

    uint8_t buf[8];
    CHECK(fs_read(r, buf, sizeof(buf)) == -1, "read on a stale fd fails");
    CHECK(fs_write(p, (const uint8_t *)"x", 1u) == -1, "write on a stale fd fails");
    CHECK(fs_close(p) == 0 && fs_close(r) == 0, "close frees stale fds");
    CHECK(file_size("other.txt") == 5, "the other file is untouched");
    CHECK(file_size("victim.txt") == -1, "the pending write did not resurrect it");

    /* fs_format does the same to every open fd. */
    int f = fs_open("other.txt", VFS_O_RDONLY);
    fs_format();
    CHECK(fs_read(f, buf, sizeof(buf)) == -1, "an fd open across fs_format is stale");
    CHECK(fs_close(f) == 0, "and closes cleanly");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_close_programs_only_used_pages  (#39)
 * A small file programs one 256-byte page, not the whole 4 KB sector.
 * ------------------------------------------------------------------------- */
static void test_close_programs_only_used_pages(void)
{
    BEGIN_TEST(close_programs_only_used_pages);
    fs_reset();

    int w = fs_open("tiny.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w, (const uint8_t *)"ten bytes!", 10u);
    fs_close(w);

    fs_entry_t e;
    get_entry("tiny.txt", &e);
    const uint8_t *sector = SECTOR(1u + e.start_block * FS_CLUSTER_SECTORS);
    CHECK(memcmp(sector, "ten bytes!", 10) == 0, "the data is on flash");
    bool erased = true;
    for (uint32_t i = FLASH_PAGE_SIZE; i < FS_BLOCK_SIZE; i++) {
        if (sector[i] != 0xFFu) { erased = false; break; }
    }
    CHECK(erased, "pages past the first are left erased");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_reopen_after_close_starts_at_zero
 * After closing a file, reopening it for read must start at position 0.
 * ------------------------------------------------------------------------- */
static void test_reopen_after_close_starts_at_zero(void)
{
    BEGIN_TEST(reopen_resets_position_to_zero);
    fs_reset();

    uint8_t data[20];
    for (int i = 0; i < 20; i++) data[i] = (uint8_t)i;

    int w = fs_open("pos.txt", VFS_O_CREAT | VFS_O_WRONLY | VFS_O_TRUNC);
    fs_write(w, data, 20u);
    fs_close(w);

    /* First open: read 10 bytes. */
    int r1 = fs_open("pos.txt", VFS_O_RDONLY);
    uint8_t buf[10];
    fs_read(r1, buf, 10u);
    fs_close(r1);

    /* Second open: must start back at 0 and read all 20 bytes. */
    int r2 = fs_open("pos.txt", VFS_O_RDONLY);
    uint8_t buf2[20] = {0};
    int n = fs_read(r2, buf2, 20u);
    fs_close(r2);

    CHECK(n == 20, "read after reopen must return all 20 bytes from position 0");
    CHECK(buf2[0] == 0u && buf2[19] == 19u, "content must start from byte 0");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_open_missing_without_creat_fails
 * Opening a name that does not exist without VFS_O_CREAT fails and creates
 * nothing; NULL is refused too.
 * ------------------------------------------------------------------------- */
static void test_open_missing_without_creat_fails(void)
{
    BEGIN_TEST(open_missing_file_without_creat_fails);
    fs_reset();

    CHECK(fs_open("nope.txt", VFS_O_RDONLY) < 0, "read-only open of a missing file must fail");
    CHECK(fs_open("nope.txt", VFS_O_WRONLY) < 0, "write open without O_CREAT must fail");
    CHECK(fs_open("nope.txt", VFS_O_WRONLY | VFS_O_TRUNC) < 0, "O_TRUNC alone does not create");
    CHECK(fs_open("nope.txt", VFS_O_WRONLY | VFS_O_APPEND) < 0, "nor does O_APPEND");
    CHECK(fs_open(NULL, VFS_O_CREAT | VFS_O_WRONLY) < 0, "a NULL name must fail");
    CHECK(count_files() == 0, "no file was created");

    /* A failed write open must not keep the single write buffer. */
    int w = fs_open("yes.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(w >= 0, "a real create still works afterwards");
    CHECK(fs_close(w) == 0, "and commits");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_delete_missing_fails
 * ------------------------------------------------------------------------- */
static void test_delete_missing_fails(void)
{
    BEGIN_TEST(delete_missing_file_fails);
    fs_reset();

    int fd = fs_open("keep.txt", VFS_O_CREAT | VFS_O_WRONLY);
    fs_close(fd);
    CHECK(fs_delete("nope.txt") == -1, "deleting a missing file must return -1");
    CHECK(fs_delete("") == -1, "deleting an empty name must return -1");
    CHECK(fs_delete(NULL) == -1, "deleting NULL must return -1");
    CHECK(fs_delete("keep.tx") == -1, "a prefix of a name is not that name");
    CHECK(count_files() == 1, "the existing file is untouched");
    CHECK(fs_delete("keep.txt") == 0, "the real name deletes");
    CHECK(fs_delete("keep.txt") == -1, "deleting it again must return -1");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_bad_fd_ops_fail
 * read/write/close on an fd that was never opened, is out of range, or is
 * already closed all return -1.
 * ------------------------------------------------------------------------- */
static void test_bad_fd_ops_fail(void)
{
    BEGIN_TEST(bad_fd_read_write_close_fail);
    fs_reset();

    uint8_t b[4] = {1, 2, 3, 4};
    const int bad[] = { -1, (int)FS_MAX_OPEN_FDS, 1000, 0 /* nothing open yet */ };
    bool all_fail = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        all_fail = all_fail && fs_read(bad[i], b, 4u) == -1
                            && fs_write(bad[i], b, 4u) == -1
                            && fs_close(bad[i]) == -1;
    }
    CHECK(all_fail, "every call on a bad fd must return -1");

    int fd = fs_open("x.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0 && fs_write(fd, b, 4u) == 4, "a real fd works");
    CHECK(fs_close(fd) == 0, "and closes once");
    CHECK(fs_close(fd) == -1, "a second close must return -1");
    CHECK(fs_read(fd, b, 4u) == -1, "a closed fd cannot be read");
    CHECK(fs_write(fd, b, 4u) == -1, "nor written");
    CHECK(file_is("x.txt", b, 4u), "and the file holds what was written before");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_fd_table_full
 * FS_MAX_OPEN_FDS opens succeed; one more fails until one is closed.
 * ------------------------------------------------------------------------- */
static void test_fd_table_full(void)
{
    BEGIN_TEST(fd_table_full_refuses_then_recovers);
    fs_reset();

    int w = fs_open("f.txt", VFS_O_CREAT | VFS_O_WRONLY);
    fs_close(w);

    int fds[FS_MAX_OPEN_FDS];
    bool all_ok = true;
    for (uint32_t i = 0u; i < FS_MAX_OPEN_FDS; i++) {
        fds[i] = fs_open("f.txt", VFS_O_RDONLY);
        all_ok = all_ok && fds[i] >= 0;
    }
    CHECK(all_ok, "FS_MAX_OPEN_FDS opens must succeed");
    CHECK(fs_open("f.txt", VFS_O_RDONLY) < 0, "one more must fail");
    CHECK(fs_open("g.txt", VFS_O_CREAT | VFS_O_WRONLY) < 0, "a create must fail too");
    CHECK(count_files() == 1, "and leave no half-made file");

    CHECK(fs_close(fds[0]) == 0, "close one");
    int again = fs_open("f.txt", VFS_O_RDONLY);
    CHECK(again >= 0, "then an open succeeds");
    fs_close(again);
    for (uint32_t i = 1u; i < FS_MAX_OPEN_FDS; i++) {
        fs_close(fds[i]);
    }
    END_TEST();
}

/* -------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------- */
int main(void)
{
    printf("picoOS filesystem — unit tests (%u clusters of %u KB)\n",
           (unsigned)FS_CLUSTERS, (unsigned)(FS_CLUSTER_SIZE / 1024u));
    printf("================================\n\n");

    test_format_creates_valid_superblock();
    test_format_idempotent();
    test_corrupt_superblock_triggers_reformat();
    test_create_file_persists_metadata();
    test_write_read_small();
    test_write_read_multi_cluster();
    test_fill_until_full();
    test_overwrite_copy_on_write();
    test_trunc_frees_clusters();
    test_read_eof_returns_zero();
    test_delete_removes_file();
    test_delete_reclaims_slot();
    test_max_files_limit();
    test_file_name_boundary();
    test_file_name_too_long_rejected();
    test_trunc_zeroes_content();
    test_append_adds_to_end();
    test_append_across_cluster();
    test_open_rdonly_write_fails();
    test_open_missing_without_creat_fails();
    test_delete_missing_fails();
    test_bad_fd_ops_fail();
    test_fd_table_full();
    test_scratch_owner_enforces_single_writer();
    test_reopen_after_close_starts_at_zero();
    test_metadata_change_keeps_pending_write();
    test_v2_converted();
    test_v1_and_other_max_files_converted();
    test_v3_other_max_files_converted();
    test_other_cluster_size_formats();
    test_broken_chain_dropped();
    test_power_cut_during_write();
    test_power_cut_during_delete();
    test_reader_sees_committed_file();
    test_deleted_file_fd_goes_stale();
    test_close_programs_only_used_pages();

    mock_flash_teardown();
    SUMMARY();
}
