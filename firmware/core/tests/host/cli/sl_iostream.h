// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// sl_iostream for test_cli_vm: the stream type cli.c captures a command's
// output with, and the default stream it swaps. The test defines the calls.
#pragma once
#include <stddef.h>
#include "sl_status.h"

typedef struct sl_iostream {
  void *context;
  sl_status_t (*write)(void *context, const void *buffer, size_t buffer_length);
} sl_iostream_t;

sl_iostream_t *sl_iostream_get_default(void);
sl_status_t sl_iostream_set_default(sl_iostream_t *stream);
