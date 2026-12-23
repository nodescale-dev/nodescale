// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The SDK's sleeptimer for test_app_loop: declared here, defined by the test,
// one tick a millisecond.
#pragma once
#include <stdint.h>
#include "sl_status.h"

typedef struct sl_sleeptimer_timer_handle sl_sleeptimer_timer_handle_t;
typedef void (*sl_sleeptimer_timer_callback_t)(sl_sleeptimer_timer_handle_t *handle, void *data);
struct sl_sleeptimer_timer_handle { int unused; };

uint64_t sl_sleeptimer_get_tick_count64(void);
uint32_t sl_sleeptimer_get_timer_frequency(void);
sl_status_t sl_sleeptimer_start_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                         sl_sleeptimer_timer_callback_t callback, void *data,
                                         uint8_t priority, uint16_t flags);
sl_status_t sl_sleeptimer_start_periodic_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                                  sl_sleeptimer_timer_callback_t callback, void *data,
                                                  uint8_t priority, uint16_t flags);
sl_status_t sl_sleeptimer_stop_timer(sl_sleeptimer_timer_handle_t *handle);
