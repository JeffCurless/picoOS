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
 * tests/vfs/test_vfs.c — host-native tests for the picoOS VFS routing layer.
 *
 * The device layer (dev.c) and filesystem layer (fs.c) are replaced by the
 * stubs in mock_dev.c and mock_fs.c.  Each test calls vfs_reset() which
 * re-initialises the VFS tables and the mock call counters.
 *
 * Build (from tests/):
 *   cmake -B build && make -C build
 *   ./build/test_vfs
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "vfs.h"
#include "mock_dev.h"
#include "mock_fs.h"
#include "../framework.h"

extern uint32_t mock_proc_serial;   /* mock_sched.c: task_process_serial() */

/* Per-test reset: re-initialise the VFS and zero the mock counters. */
static void vfs_reset(void)
{
    mock_dev_reset();
    mock_fs_reset();
    mock_proc_serial = 1u;
    vfs_init();          /* re-registers the 4 standard device mounts */
    /* Re-initialising resets mock call counters; clear again after vfs_init
     * because vfs_init calls dev_open implicitly via vfs_mount_dev calls. */
    mock_dev_reset();
    mock_fs_reset();
}

/* -------------------------------------------------------------------------
 * test_dev_open_routes_to_device_layer
 * Opening a registered device path must invoke the device layer.
 * ------------------------------------------------------------------------- */
static void test_dev_open_routes_to_device_layer(void)
{
    BEGIN_TEST(dev_open_calls_device_layer);
    vfs_reset();

    int fd = vfs_open("/dev/console", VFS_O_RDWR);
    CHECK(fd >= 0,                    "vfs_open of /dev/console must succeed");
    CHECK(mock_dev_open_calls == 1,   "dev_open must have been called once");
    CHECK(mock_last_dev_opened == DEV_CONSOLE,
          "dev_open must have been called with DEV_CONSOLE");
    if (fd >= 0) vfs_close(fd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_file_open_routes_to_fs_layer
 * Opening a non-device path must delegate to the filesystem layer.
 * ------------------------------------------------------------------------- */
static void test_file_open_routes_to_fs_layer(void)
{
    BEGIN_TEST(file_open_calls_fs_layer);
    vfs_reset();

    int fd = vfs_open("/myfile.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0,                  "vfs_open of a file path must succeed");
    CHECK(mock_fs_open_calls == 1,  "fs_open must have been called once");
    if (fd >= 0) vfs_close(fd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_fd_table_exhaustion
 * Opening VFS_MAX_OPEN file descriptors must succeed; the next must fail.
 * ------------------------------------------------------------------------- */
static void test_fd_table_exhaustion(void)
{
    BEGIN_TEST(fd_table_exhaustion);
    vfs_reset();

    int fds[VFS_MAX_OPEN];
    bool all_ok = true;
    for (int i = 0; i < (int)VFS_MAX_OPEN; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/file%d.txt", i);
        fds[i] = vfs_open(path, VFS_O_CREAT | VFS_O_WRONLY);
        if (fds[i] < 0) { all_ok = false; break; }
    }
    CHECK(all_ok, "opening VFS_MAX_OPEN fds must all succeed");

    int overflow = vfs_open("/extra.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(overflow < 0, "opening beyond VFS_MAX_OPEN must return -1");

    for (int i = 0; i < (int)VFS_MAX_OPEN; i++) {
        if (fds[i] >= 0) vfs_close(fds[i]);
    }

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_close_reclaims_fd
 * After filling the table and closing one fd, another open must succeed.
 * ------------------------------------------------------------------------- */
static void test_close_reclaims_fd(void)
{
    BEGIN_TEST(close_reclaims_fd_slot);
    vfs_reset();

    int fds[VFS_MAX_OPEN];
    for (int i = 0; i < (int)VFS_MAX_OPEN; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/reclaim%d.txt", i);
        fds[i] = vfs_open(path, VFS_O_CREAT | VFS_O_WRONLY);
    }

    /* Close the first fd. */
    vfs_close(fds[0]);
    fds[0] = -1;

    /* The freed slot must now be available. */
    int new_fd = vfs_open("/new.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(new_fd >= 0, "opening after closing one fd must succeed");

    if (new_fd >= 0) vfs_close(new_fd);
    for (int i = 1; i < (int)VFS_MAX_OPEN; i++) {
        if (fds[i] >= 0) vfs_close(fds[i]);
    }

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_invalid_fd_ops
 * Operations on invalid fds (-1, too-large) must return -1 and not crash.
 * ------------------------------------------------------------------------- */
static void test_invalid_fd_ops(void)
{
    BEGIN_TEST(invalid_fd_read_write_close_return_minus_one);
    vfs_reset();

    uint8_t buf[8] = {0};

    CHECK(vfs_read(-1, buf, 8u)  == -1, "vfs_read(-1) must return -1");
    CHECK(vfs_write(-1, buf, 8u) == -1, "vfs_write(-1) must return -1");
    CHECK(vfs_close(-1)          == -1, "vfs_close(-1) must return -1");

    int too_large = (int)VFS_MAX_OPEN;
    CHECK(vfs_read(too_large, buf, 8u)  == -1, "vfs_read(VFS_MAX_OPEN) must return -1");
    CHECK(vfs_write(too_large, buf, 8u) == -1, "vfs_write(VFS_MAX_OPEN) must return -1");
    CHECK(vfs_close(too_large)          == -1, "vfs_close(VFS_MAX_OPEN) must return -1");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_null_path_fails
 * vfs_open(NULL, ...) must return -1.
 * ------------------------------------------------------------------------- */
static void test_null_path_fails(void)
{
    BEGIN_TEST(null_path_open_returns_minus_one);
    vfs_reset();

    int fd = vfs_open(NULL, VFS_O_RDONLY);
    CHECK(fd < 0, "vfs_open(NULL) must return -1");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_double_close_fails
 * Closing the same fd twice: the second close must return -1.
 * ------------------------------------------------------------------------- */
static void test_double_close_fails(void)
{
    BEGIN_TEST(double_close_second_returns_minus_one);
    vfs_reset();

    int fd = vfs_open("/dbl.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "open must succeed");

    int r1 = vfs_close(fd);
    CHECK(r1 == 0, "first close must return 0");

    int r2 = vfs_close(fd);
    CHECK(r2 == -1, "second close of the same fd must return -1");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_dev_close_routes_to_device_layer
 * Closing a device fd must invoke the device layer's close.
 * ------------------------------------------------------------------------- */
static void test_dev_close_routes_to_device_layer(void)
{
    BEGIN_TEST(dev_close_calls_device_layer);
    vfs_reset();

    int fd = vfs_open("/dev/timer", VFS_O_RDONLY);
    CHECK(fd >= 0, "open must succeed");
    int before = mock_dev_close_calls;

    vfs_close(fd);
    CHECK(mock_dev_close_calls == before + 1,
          "dev_close must be called once on vfs_close of a device fd");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_file_close_routes_to_fs_layer
 * Closing a filesystem fd must invoke the fs layer's close.
 * ------------------------------------------------------------------------- */
static void test_file_close_routes_to_fs_layer(void)
{
    BEGIN_TEST(file_close_calls_fs_layer);
    vfs_reset();

    int fd = vfs_open("/close_me.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "open must succeed");
    int before = mock_fs_close_calls;

    vfs_close(fd);
    CHECK(mock_fs_close_calls == before + 1,
          "fs_close must be called once on vfs_close of a file fd");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_mount_table_exhaustion
 * vfs_init() registers 4 devices.  Adding VFS_MAX_DEV_MOUNTS - 4 more must
 * succeed; adding one beyond the limit must fail.
 * ------------------------------------------------------------------------- */
static void test_mount_table_exhaustion(void)
{
    BEGIN_TEST(mount_table_exhaustion);
    vfs_reset();   /* 4 slots already used by vfs_init's standard mounts */

    /* VFS_MAX_DEV_MOUNTS is 12; 4 are already taken.  Mount 8 more. */
    bool extra_ok = true;
    for (int i = 0; i < 8; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/extra%d", i);
        int rc = vfs_mount_dev(path, DEV_CONSOLE);
        if (rc != 0) { extra_ok = false; break; }
    }
    CHECK(extra_ok, "filling mount table to VFS_MAX_DEV_MOUNTS must succeed");

    /* One more must fail. */
    int overflow = vfs_mount_dev("/dev/toomany", DEV_CONSOLE);
    CHECK(overflow < 0, "mounting beyond VFS_MAX_DEV_MOUNTS must return -1");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * vfs_ioctl
 * ------------------------------------------------------------------------- */
static void test_ioctl_goes_to_the_device(void)
{
    BEGIN_TEST(ioctl_goes_to_the_device);
    vfs_reset();

    int fd = vfs_open("/dev/timer", VFS_O_RDONLY);
    mock_ioctl_result = -7;
    uint32_t arg = 0u;
    CHECK(vfs_ioctl(fd, 0x1234u, &arg) == -7, "the driver's own result must come back");
    CHECK(mock_last_ioctl_dev == DEV_TIMER && mock_last_ioctl_cmd == 0x1234u,
          "the driver must get the device and the command");
    vfs_close(fd);
    mock_last_ioctl_cmd = 0u;
    CHECK(vfs_ioctl(fd, 0x1234u, &arg) == -1, "a closed fd must give -1");
    CHECK(vfs_ioctl(-1, 0x1234u, &arg) == -1 &&
          vfs_ioctl((int)VFS_MAX_OPEN, 0x1234u, &arg) == -1, "so must a bad one");

    int file = vfs_open("/a.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(vfs_ioctl(file, 0x1234u, &arg) == -1, "so must a file");
    CHECK(mock_last_ioctl_cmd == 0u, "and no driver must be called");
    vfs_close(file);

    END_TEST();
}

static void test_ioctl_does_not_hold_the_vfs(void)
{
    BEGIN_TEST(ioctl_does_not_hold_the_vfs);
    vfs_reset();

    int fd = vfs_open("/dev/console", VFS_O_RDWR);
    mock_ioctl_uses_vfs = true;
    CHECK(vfs_ioctl(fd, 1u, NULL) == 0, "ioctl must return");
    CHECK(mock_ioctl_vfs_ok, "the VFS must be usable while a driver runs an ioctl");
    vfs_close(fd);

    END_TEST();
}

/* -------------------------------------------------------------------------
 * Orphaned fds (#26): files a dead process left open are closed for it.
 * ------------------------------------------------------------------------- */
static void test_live_owner_fds_are_kept(void)
{
    BEGIN_TEST(live_owner_fds_are_kept);
    vfs_reset();

    int fd = vfs_open("/a.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "open must succeed");
    CHECK(vfs_reap_orphans() == 0, "a live owner's fd must not be reaped");
    CHECK(mock_fs_close_calls == 0, "fs_close must not be called");
    if (fd >= 0) vfs_close(fd);

    END_TEST();
}

static void test_dead_owner_fds_are_reaped(void)
{
    BEGIN_TEST(dead_owner_fds_are_reaped);
    vfs_reset();

    int f1 = vfs_open("/a.txt", VFS_O_CREAT | VFS_O_WRONLY);
    int f2 = vfs_open("/dev/console", VFS_O_RDWR);
    CHECK(f1 >= 0 && f2 >= 0, "opens must succeed");

    mock_proc_serial = 0u;   /* the owning process is gone */
    CHECK(vfs_reap_orphans() == 2, "both fds must be reaped");
    CHECK(mock_fs_close_calls == 1, "the file must go through fs_close");
    CHECK(mock_dev_close_calls == 1, "the device must go through dev_close");
    uint8_t b;
    CHECK(vfs_read(f1, &b, 1u) == -1, "a reaped fd must be invalid");
    CHECK(vfs_close(f2) == -1, "a reaped fd cannot be closed again");

    END_TEST();
}

static void test_reused_pid_fds_are_reaped(void)
{
    BEGIN_TEST(reused_pid_fds_are_reaped);
    vfs_reset();

    int fd = vfs_open("/a.txt", VFS_O_CREAT | VFS_O_WRONLY);
    CHECK(fd >= 0, "open must succeed");

    mock_proc_serial = 2u;   /* same PID, but a different process now */
    CHECK(vfs_reap_orphans() == 1, "the old process's fd must be reaped");

    END_TEST();
}

static void test_open_reaps_orphans_first(void)
{
    BEGIN_TEST(open_reaps_orphans_first);
    vfs_reset();

    /* Fill the table as one process, which then dies. */
    for (uint32_t i = 0u; i < VFS_MAX_OPEN; i++) {
        CHECK(vfs_open("/f.txt", VFS_O_RDONLY) >= 0, "fill open must succeed");
    }
    CHECK(vfs_open("/f.txt", VFS_O_RDONLY) == -1, "table must be full");

    mock_proc_serial = 2u;   /* owner gone; we are a new process */
    int fd = vfs_open("/g.txt", VFS_O_RDONLY);
    CHECK(fd >= 0, "open must succeed once the dead owner's fds are reaped");
    CHECK(mock_fs_close_calls == (int)VFS_MAX_OPEN,
          "every orphan must have been closed");

    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_failed_open_keeps_no_fd
 * When the device or fs layer refuses an open, vfs_open() returns -1 and the
 * fd slot it picked stays free.
 * ------------------------------------------------------------------------- */
static void test_failed_open_keeps_no_fd(void)
{
    BEGIN_TEST(failed_open_returns_minus_one_and_keeps_no_fd);
    vfs_reset();

    mock_fs_fail_open = true;
    CHECK(vfs_open("/missing.txt", VFS_O_RDONLY) == -1, "a refused fs_open must give -1");
    mock_fs_fail_open = false;

    mock_dev_fail_open = true;
    CHECK(vfs_open("/dev/console", VFS_O_RDWR) == -1, "a refused dev_open must give -1");
    mock_dev_fail_open = false;

    /* Every one of the VFS_MAX_OPEN slots is still free. */
    bool all_ok = true;
    for (uint32_t i = 0u; i < VFS_MAX_OPEN; i++) {
        all_ok = all_ok && vfs_open("/f.txt", VFS_O_RDONLY) >= 0;
    }
    CHECK(all_ok, "failed opens must not use up fd slots");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_device_path_must_match_exactly
 * Only a whole mount path is a device: a prefix, a longer path or another
 * case goes to the filesystem.
 * ------------------------------------------------------------------------- */
static void test_device_path_must_match_exactly(void)
{
    BEGIN_TEST(device_path_must_match_exactly);
    vfs_reset();

    static const char *const not_devices[] = {
        "/dev/con", "/dev/console2", "/DEV/console", "dev/console", "/dev/", "",
    };
    bool to_fs = true;
    for (size_t i = 0; i < sizeof(not_devices) / sizeof(not_devices[0]); i++) {
        int before = mock_fs_open_calls;
        int fd = vfs_open(not_devices[i], VFS_O_RDONLY);
        to_fs = to_fs && fd >= 0 && mock_fs_open_calls == before + 1;
        vfs_close(fd);
    }
    CHECK(to_fs, "paths that are not exactly a mount must go to the filesystem");
    CHECK(mock_dev_open_calls == 0, "and never to the device layer");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * test_mount_null_path_fails
 * ------------------------------------------------------------------------- */
static void test_mount_null_path_fails(void)
{
    BEGIN_TEST(mount_null_path_returns_minus_one);
    vfs_reset();
    CHECK(vfs_mount_dev(NULL, DEV_CONSOLE) == -1, "vfs_mount_dev(NULL) must return -1");
    CHECK(vfs_mount_dev("/dev/extra", DEV_CONSOLE) == 0, "a new path mounts");
    int fd = vfs_open("/dev/extra", VFS_O_RDWR);
    CHECK(fd >= 0 && mock_last_dev_opened == DEV_CONSOLE, "and opens its device");
    END_TEST();
}

/* -------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------- */
int main(void)
{
    printf("picoOS VFS routing layer — unit tests\n");
    printf("=======================================\n\n");

    test_dev_open_routes_to_device_layer();
    test_file_open_routes_to_fs_layer();
    test_fd_table_exhaustion();
    test_close_reclaims_fd();
    test_invalid_fd_ops();
    test_null_path_fails();
    test_double_close_fails();
    test_dev_close_routes_to_device_layer();
    test_file_close_routes_to_fs_layer();
    test_mount_table_exhaustion();
    test_ioctl_goes_to_the_device();
    test_ioctl_does_not_hold_the_vfs();
    test_live_owner_fds_are_kept();
    test_dead_owner_fds_are_reaped();
    test_reused_pid_fds_are_reaped();
    test_open_reaps_orphans_first();
    test_failed_open_keeps_no_fd();
    test_device_path_must_match_exactly();
    test_mount_null_path_fails();

    SUMMARY();
}
