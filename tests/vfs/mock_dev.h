/*
 * MIT License with Commons Clause
 *
 * Copyright (c) 2026 Jeff Curless
 *
 * Required Notice: Copyright (c) 2026 Jeff Curless.
 */

#pragma once
#include <stdbool.h>
#include "dev.h"

extern int      mock_dev_open_calls;
extern int      mock_dev_close_calls;
extern dev_id_t mock_last_dev_opened;
extern bool     mock_dev_fail_open;    /* dev_open() returns -1 while set */

void mock_dev_reset(void);
