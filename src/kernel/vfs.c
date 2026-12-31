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

#include "vfs.h"
#include "dev.h"
#include "fs.h"
#include "sync.h"
#include "task.h"   /* CURRENT_TCB, task_process_serial */

#include <string.h>
#include <stddef.h>

/* -------------------------------------------------------------------------
 * Device-path mapping table
 *
 * Populated by vfs_mount_dev().  The VFS checks this table first when
 * opening a path; paths not found here are forwarded to the filesystem.
 * ------------------------------------------------------------------------- */
#define VFS_MAX_DEV_MOUNTS 12u   /* picoOS uses up to 8 */

typedef struct {
    bool     used;
    char     path[VFS_PATH_MAX];
    dev_id_t id;
} dev_mount_t;

static dev_mount_t dev_mounts[VFS_MAX_DEV_MOUNTS];

/* -------------------------------------------------------------------------
 * Open file descriptor table
 * ------------------------------------------------------------------------- */
static vfs_fd_t fd_table[VFS_MAX_OPEN];

/* Mutex protecting fd_table and fs scratch_owner across both cores. */
static kmutex_t vfs_lock;

/* -------------------------------------------------------------------------
 * Internal: add a device path.  The caller holds vfs_lock, or is vfs_init().
 * ------------------------------------------------------------------------- */
static int mount_dev(const char *path, dev_id_t id)
{
    for (uint32_t i = 0u; i < VFS_MAX_DEV_MOUNTS; i++) {
        if (!dev_mounts[i].used) {
            dev_mounts[i].used = true;
            dev_mounts[i].id   = id;
            strncpy(dev_mounts[i].path, path, VFS_PATH_MAX - 1u);
            dev_mounts[i].path[VFS_PATH_MAX - 1u] = '\0';
            return 0;
        }
    }
    return -1;   /* mount table full */
}

/* -------------------------------------------------------------------------
 * vfs_init
 * ------------------------------------------------------------------------- */
void vfs_init(void)
{
    kmutex_init(&vfs_lock);

    memset(fd_table, 0, sizeof(fd_table));
    for (uint32_t i = 0u; i < VFS_MAX_OPEN; i++) {
        fd_table[i].used = false;
    }

    memset(dev_mounts, 0, sizeof(dev_mounts));
    for (uint32_t i = 0u; i < VFS_MAX_DEV_MOUNTS; i++) {
        dev_mounts[i].used = false;
    }

    /* Register standard device paths.  No lock: no thread exists yet. */
    mount_dev("/dev/console", DEV_CONSOLE);
    mount_dev("/dev/timer",   DEV_TIMER);
    mount_dev("/dev/flash",   DEV_FLASH);
    mount_dev("/dev/gpio",    DEV_GPIO);
#ifdef PICOOS_DISPLAY_ENABLE
    mount_dev("/dev/display", DEV_DISPLAY);
#endif
#ifdef PICOOS_LED_ENABLE
    mount_dev("/dev/led", DEV_LED);
#endif
#ifdef PICOOS_WIFI_ENABLE
    mount_dev("/dev/network", DEV_NETWORK);
#endif
#ifdef PICOOS_BT_ENABLE
    mount_dev("/dev/bluetooth", DEV_BLUETOOTH);
#endif
}

/* -------------------------------------------------------------------------
 * vfs_mount_dev
 * ------------------------------------------------------------------------- */
int vfs_mount_dev(const char *path, dev_id_t id)
{
    if (path == NULL) {
        return -1;
    }
    kmutex_lock(&vfs_lock);
    int rc = mount_dev(path, id);
    kmutex_unlock(&vfs_lock);
    return rc;
}

/* -------------------------------------------------------------------------
 * Internal: find a free fd slot
 * ------------------------------------------------------------------------- */
/* fd_alloc — find and return the index of the first free slot in fd_table.
 * Returns -1 if all VFS_MAX_OPEN slots are currently in use.  The caller is
 * responsible for marking the returned slot as used before releasing any lock
 * that prevents concurrent allocation. */
static int fd_alloc(void)
{
    for (int i = 0; i < (int)VFS_MAX_OPEN; i++) {
        if (!fd_table[i].used) {
            return i;
        }
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Internal: look up a device mount by path
 * ------------------------------------------------------------------------- */
/* dev_mount_find — search the device mount table for an entry whose path
 * matches path exactly (up to VFS_PATH_MAX characters).
 * Returns the table index on success, or -1 if no matching mount is found.
 * A return value of -1 means the path should be forwarded to the filesystem
 * layer rather than dispatched to a device driver. */
static int dev_mount_find(const char *path)
{
    for (uint32_t i = 0u; i < VFS_MAX_DEV_MOUNTS; i++) {
        if (dev_mounts[i].used &&
            strncmp(dev_mounts[i].path, path, VFS_PATH_MAX) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Orphaned fds
 *
 * fd_table[] is global, so nothing used to close a process's files when
 * it went away.  A killed (or careless) app kept its fds forever, and if
 * one was open for writing it kept fs.c's only write buffer too: no file
 * could be written again until reboot.
 *
 * Each fd now records its owner as (pid, serial).  The process is gone
 * when no live process has that PID — or one does, but with another
 * serial, because the PID was handed out again.  Closing is left to here,
 * in thread context, rather than done when the process dies: the last
 * thread may be freed inside PendSV or an IRQ (sched_next_thread,
 * sched_unblock), where neither vfs_lock nor a flash write is allowed.
 * ------------------------------------------------------------------------- */

/* Caller holds vfs_lock. */
static void set_owner(vfs_fd_t *f)
{
    const tcb_t *self = CURRENT_TCB;
    f->owner_pid    = (self != NULL) ? self->pid : 0u;
    f->owner_serial = (f->owner_pid != 0u) ? task_process_serial(f->owner_pid) : 0u;
}

/* Caller holds vfs_lock. */
static int reap_orphans_locked(void)
{
    int closed = 0;
    for (uint32_t i = 0u; i < VFS_MAX_OPEN; i++) {
        vfs_fd_t *f = &fd_table[i];
        if (!f->used || f->owner_pid == 0u ||
            task_process_serial(f->owner_pid) == f->owner_serial) {
            continue;
        }
        if (f->type == VFS_TYPE_DEV) {
            dev_close(f->dev_id);
        } else {
            (void)fs_close((int)f->fs_file_id);   /* commits pending writes */
        }
        f->used = false;
        closed++;
    }
    return closed;
}

int vfs_reap_orphans(void)
{
    kmutex_lock(&vfs_lock);
    int closed = reap_orphans_locked();
    kmutex_unlock(&vfs_lock);
    return closed;
}

/* -------------------------------------------------------------------------
 * vfs_open
 * ------------------------------------------------------------------------- */
int vfs_open(const char *path, int mode)
{
    if (path == NULL) {
        return -1;
    }

    kmutex_lock(&vfs_lock);

    /* Free what dead processes left open first: their slots, and the fs
     * write buffer, which this open may need. */
    reap_orphans_locked();

    int fd = fd_alloc();
    if (fd < 0) {
        kmutex_unlock(&vfs_lock);
        return -1;
    }

    vfs_fd_t *f = &fd_table[fd];

    /* Check if this path maps to a registered device. */
    int mount_idx = dev_mount_find(path);
    if (mount_idx >= 0) {
        dev_id_t did = dev_mounts[mount_idx].id;

        if (dev_open(did) < 0) {
            kmutex_unlock(&vfs_lock);
            return -1;
        }

        f->used       = true;
        f->type       = VFS_TYPE_DEV;
        f->dev_id     = did;
        f->fs_file_id = 0u;
        set_owner(f);

        kmutex_unlock(&vfs_lock);
        return fd;
    }

    /* Otherwise delegate to the filesystem layer. */
    int fs_fd = fs_open(path, mode);
    if (fs_fd < 0) {
        kmutex_unlock(&vfs_lock);
        return -1;
    }

    f->used       = true;
    f->type       = VFS_TYPE_FILE;
    f->dev_id     = DEV_COUNT;   /* invalid / unused */
    f->fs_file_id = (uint32_t)fs_fd;
    set_owner(f);

    kmutex_unlock(&vfs_lock);
    return fd;
}

/* -------------------------------------------------------------------------
 * vfs_read
 * ------------------------------------------------------------------------- */
int vfs_read(int fd, uint8_t *buf, uint32_t n)
{
    kmutex_lock(&vfs_lock);

    if (fd < 0 || fd >= (int)VFS_MAX_OPEN || !fd_table[fd].used) {
        kmutex_unlock(&vfs_lock);
        return -1;
    }

    vfs_fd_t *f = &fd_table[fd];

    if (f->type == VFS_TYPE_DEV) {
        int r = dev_read(f->dev_id, buf, n);
        kmutex_unlock(&vfs_lock);
        return r;
    }

    /* Filesystem file: delegate with position tracking. */
    int result = fs_read((int)f->fs_file_id, buf, n);
    kmutex_unlock(&vfs_lock);
    return result;
}

/* -------------------------------------------------------------------------
 * vfs_write
 * ------------------------------------------------------------------------- */
int vfs_write(int fd, const uint8_t *buf, uint32_t n)
{
    kmutex_lock(&vfs_lock);

    if (fd < 0 || fd >= (int)VFS_MAX_OPEN || !fd_table[fd].used) {
        kmutex_unlock(&vfs_lock);
        return -1;
    }

    vfs_fd_t *f = &fd_table[fd];

    if (f->type == VFS_TYPE_DEV) {
        int r = dev_write(f->dev_id, buf, n);
        kmutex_unlock(&vfs_lock);
        return r;
    }

    int result = fs_write((int)f->fs_file_id, buf, n);
    kmutex_unlock(&vfs_lock);
    return result;
}

/* -------------------------------------------------------------------------
 * vfs_ioctl
 *
 * Unlike read and write, the driver runs without vfs_lock: joining a WiFi
 * network can take 30 s, and every open, read and write would wait.
 * ------------------------------------------------------------------------- */
int vfs_ioctl(int fd, uint32_t cmd, void *arg)
{
    kmutex_lock(&vfs_lock);
    bool ok = fd >= 0 && fd < (int)VFS_MAX_OPEN && fd_table[fd].used &&
              fd_table[fd].type == VFS_TYPE_DEV;
    dev_id_t id = ok ? fd_table[fd].dev_id : DEV_COUNT;
    kmutex_unlock(&vfs_lock);

    return ok ? dev_ioctl(id, cmd, arg) : -1;
}

/* -------------------------------------------------------------------------
 * vfs_close
 * ------------------------------------------------------------------------- */
int vfs_close(int fd)
{
    kmutex_lock(&vfs_lock);

    if (fd < 0 || fd >= (int)VFS_MAX_OPEN || !fd_table[fd].used) {
        kmutex_unlock(&vfs_lock);
        return -1;
    }

    vfs_fd_t *f  = &fd_table[fd];
    int       rc = 0;

    if (f->type == VFS_TYPE_DEV) {
        dev_close(f->dev_id);
    } else {
        rc = fs_close((int)f->fs_file_id);   /* -1 if the flash commit failed */
    }

    f->used = false;
    kmutex_unlock(&vfs_lock);
    return rc;
}
