// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* core_port on an EFR32 image running the NodeScale runtime: the AppMain event
 * loop, PSA random, the sleeptimer clock. With core_port_lock.c, the device
 * seam of the EFR32 series 2 chip family (ports/README.md).
 *
 * Compiled by the images that run the core (wp2_fg25_app and the dev kit
 * apps), which all carry a radio stack and so PSA Crypto. */

#include "core_port.h"
#include "app.h"
#include "app_log.h"
#include "psa/crypto.h"
#include "log_ring.h"

bool core_post(core_fn_t fn, void *arg)
{
  return post_event_handler(fn, arg);
}

_Static_assert(sizeof(app_sure_t) <= sizeof(core_place_t), "core_place_t holds the runtime's");

void core_post_delayed(core_place_t *place, core_fn_t fn, void *arg, uint32_t delay_ms)
{
  post_event_sure_delayed((app_sure_t *)place, fn, arg, delay_ms);
}

uint32_t core_random32(void)
{
  uint32_t value;

  psa_status_t status = psa_generate_random((uint8_t *)&value, sizeof(value));
  if (status != PSA_SUCCESS) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Failed to generate random bytes (PSA status: %d)\n", (int)status);
    return UINT32_MAX;
  }
  return value;
}

uint64_t core_uptime_ms(void)
{
  return get_system_time_ms();
}
