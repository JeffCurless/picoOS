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

#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H

#include <stdint.h>
#include <stdbool.h>
#include "dev.h"

/* -------------------------------------------------------------------------
 * VFS constants
 * ------------------------------------------------------------------------- */
#define VFS_MAX_OPEN  16u
#define VFS_PATH_MAX  64u

/* Open-mode flags (may be OR'd together). */
#define VFS_O_RDONLY  0x01
#define VFS_O_WRONLY  0x02
#define VFS_O_RDWR    0x03
#define VFS_O_CREAT   0x04
#define VFS_O_TRUNC   0x08
#define VFS_O_APPEND  0x10  /* start write position at end of file */

/* -------------------------------------------------------------------------
 * File types
 * ------------------------------------------------------------------------- */
typedef enum {
    VFS_TYPE_FILE,   /* backed by the flash filesystem, fs.c  */
    VFS_TYPE_DEV     /* backed by a device_t in the dev table */
} vfs_type_t;

/* -------------------------------------------------------------------------
 * Open file descriptor entry
 * ------------------------------------------------------------------------- */
typedef struct {
    bool     used;
    vfs_type_t type;
    dev_id_t dev_id;       /* valid when type == VFS_TYPE_DEV  */
    uint32_t fs_file_id;   /* valid when type == VFS_TYPE_FILE; fs.c keeps
                            * the position and enforces the open mode    */
    uint32_t owner_pid;    /* process that opened it (0 = no thread, e.g.
                            * before the scheduler starts: never reaped)  */
    uint32_t owner_serial; /* that process's pcb_t.serial when it opened  */
} vfs_fd_t;

/* -------------------------------------------------------------------------
 * VFS API
 * ------------------------------------------------------------------------- */

/* Empty the tables and mount the standard devices.  Called once by main(). */
void vfs_init(void);

/*
 * vfs_open — open a file or device by path.
 *   Returns a non-negative fd on success, or -1 on failure.
 *   Device paths: /dev/console, /dev/timer, /dev/flash, /dev/gpio, and on
 *   builds with that hardware /dev/display, /dev/led, /dev/network and
 *   /dev/bluetooth, plus what a project mounts.  The mode is ignored for them.
 *   All other paths are forwarded to the filesystem layer: see fs_open().
 *   This and the calls below may sleep: thread context only.
 */
int vfs_open(const char *path, int mode);

/*
 * vfs_read — read up to n bytes from fd into buf.
 *   Returns the number of bytes read, or -1 on error.  0 means the end of a
 *   file, or that a device has no data now: reading never waits for data.
 */
int vfs_read(int fd, uint8_t *buf, uint32_t n);

/*
 * vfs_write — write n bytes from buf to fd.
 *   Returns the number of bytes written, or -1 on error.  That is fewer than
 *   n if the file reaches its 4 KB limit, and -1 once it is full.  File data
 *   reaches the flash in vfs_close().
 */
int vfs_write(int fd, const uint8_t *buf, uint32_t n);

/*
 * vfs_ioctl — send a device a command: dev_ioctl() for a descriptor.
 *   Returns what the driver returns, or -1 if fd is not open or is a file.
 *   Other descriptors stay usable meanwhile, so the command may take long.
 */
int vfs_ioctl(int fd, uint32_t cmd, void *arg);

/*
 * vfs_close — close an open file descriptor.
 *   Returns 0 on success, or -1 if fd is not open or the data could not be
 *   written to flash (the fd is closed all the same).
 */
int vfs_close(int fd);

/*
 * vfs_reap_orphans — close every fd whose owning process no longer exists
 *                    (it exited without closing, or was killed).  A file
 *                    open for writing is committed to flash, as a normal
 *                    close would, and its write buffer is released.
 *                    vfs_open() does this first, so a dead process's files
 *                    never block a new open; call it after a kill to free
 *                    them at once.  Thread context only (flash writes).
 *                    Returns the number of fds closed.
 */
int vfs_reap_orphans(void);

/*
 * vfs_mount_dev — register a device so it can be opened by path.
 *   e.g. vfs_mount_dev("/dev/console", DEV_CONSOLE)
 *   Returns 0, or -1 if path is NULL or all 12 mounts are taken.  May sleep;
 *   a project calls it from picoos_project_init(), after dev_register().
 */
int vfs_mount_dev(const char *path, dev_id_t id);

#endif /* KERNEL_VFS_H */
