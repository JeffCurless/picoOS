/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 */

#pragma once
#include <stdbool.h>

extern int mock_fs_open_calls;
extern int mock_fs_close_calls;
extern int mock_fs_next_fd;
extern bool mock_fs_fail_open;   /* fs_open() returns -1 while set */

void mock_fs_reset(void);
