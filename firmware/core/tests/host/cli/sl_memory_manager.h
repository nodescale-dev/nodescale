// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The SDK's memory manager for test_cli_vm: `mem`'s heap figures. The test defines the calls.
#pragma once
#include <stddef.h>
#include "sl_status.h"

typedef struct {
  size_t total_size;
  size_t used_size;
  size_t free_size;
  size_t free_block_count;
  size_t free_block_largest_size;
  size_t free_block_smallest_size;
} sl_memory_heap_info_t;

sl_status_t sl_memory_get_heap_info(sl_memory_heap_info_t *info);
size_t sl_memory_get_heap_high_watermark(void);
