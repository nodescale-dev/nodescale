// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The Wi-SUN stack for test_wisun_cred_reset: the calls net_wisun_cred.c
// makes, defined by the test.
#pragma once
#include <stdint.h>
#include "sl_status.h"

#define SL_WISUN_CERTIFICATE_OPTION_NONE 0u
typedef struct {
  uint8_t address[8];
} sl_wisun_mac_address_t;

sl_status_t sl_wisun_get_mac_address(sl_wisun_mac_address_t *mac);
sl_status_t sl_wisun_set_trusted_certificate(uint16_t options, uint16_t len, const uint8_t *pem);
sl_status_t sl_wisun_set_device_certificate(uint16_t options, uint16_t len, const uint8_t *pem);
sl_status_t sl_wisun_set_device_private_key_id(uint32_t key_id);
sl_status_t sl_wisun_clear_credential_cache(void);
