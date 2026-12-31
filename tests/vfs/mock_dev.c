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
 * tests/vfs/mock_dev.c — device-layer stub for host-native vfs tests.
 *
 * All functions succeed (return 0 / bytes requested), except dev_open()
 * while mock_dev_fail_open is set.  Call counters let
 * tests verify that vfs.c dispatches to the device layer correctly.
 */

#include "mock_dev.h"
#include "vfs.h"
#include "dev.h"
#include <stddef.h>

int      mock_dev_open_calls  = 0;
int      mock_dev_close_calls = 0;
dev_id_t mock_last_dev_opened = DEV_COUNT;
bool     mock_dev_fail_open   = false;
dev_id_t mock_last_ioctl_dev  = DEV_COUNT;
uint32_t mock_last_ioctl_cmd  = 0u;
int      mock_ioctl_result    = 0;
bool     mock_ioctl_uses_vfs  = false;
bool     mock_ioctl_vfs_ok    = false;

void mock_dev_reset(void)
{
    mock_dev_open_calls  = 0;
    mock_dev_close_calls = 0;
    mock_last_dev_opened = DEV_COUNT;
    mock_dev_fail_open   = false;
    mock_last_ioctl_dev  = DEV_COUNT;
    mock_last_ioctl_cmd  = 0u;
    mock_ioctl_result    = 0;
    mock_ioctl_uses_vfs  = false;
    mock_ioctl_vfs_ok    = false;
}

void      dev_init(void)          {}
device_t *dev_get(dev_id_t id)    { (void)id; return NULL; }

int dev_open(dev_id_t id)
{
    mock_dev_open_calls++;
    mock_last_dev_opened = id;
    return mock_dev_fail_open ? -1 : 0;
}

int dev_read(dev_id_t id, uint8_t *buf, uint32_t len)
{
    (void)id; (void)buf;
    return (int)len;
}

int dev_write(dev_id_t id, const uint8_t *buf, uint32_t len)
{
    (void)id; (void)buf;
    return (int)len;
}

int dev_ioctl(dev_id_t id, uint32_t cmd, void *arg)
{
    (void)arg;
    mock_last_ioctl_dev = id;
    mock_last_ioctl_cmd = cmd;
    /* A driver that uses the VFS itself: this would find vfs_lock taken. */
    if (mock_ioctl_uses_vfs) {
        int fd = vfs_open("/dev/timer", VFS_O_RDONLY);
        mock_ioctl_vfs_ok = fd >= 0 && vfs_close(fd) == 0;
    }
    return mock_ioctl_result;
}

void dev_close(dev_id_t id)
{
    mock_dev_close_calls++;
    (void)id;
}
