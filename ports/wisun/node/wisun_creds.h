// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The Wi-SUN credentials a dev build joins with: the CA it trusts, its device
 * certificate and its private key, as NUL-terminated PEM text.
 *
 * They are the vendor SDK's demonstration chain the project's generated
 * sl_wisun_config.c carries. That chain is public: any border router set up
 * with its CA admits the node, and any device holding it is admitted by such
 * a border router. So a secure build never uses it, and carries no Wi-SUN
 * credential at all: each node makes its own key and is enrolled over USB
 * (net_wisun_cred.h).
 */

#ifndef WISUN_CREDS_H
#define WISUN_CREDS_H

#include <stdint.h>

#if defined(NODESCALE_SECURE_BUILD)
#error "a secure build carries no compiled-in Wi-SUN credential: net_wisun_cred.h"
#else
#include "sl_wisun_config.h"
#define WISUN_CREDS_CA           wisun_config_ca_certificate
#define WISUN_CREDS_DEVICE_CERT  wisun_config_device_certificate
#define WISUN_CREDS_DEVICE_KEY   wisun_config_device_private_key
#endif

#endif /* WISUN_CREDS_H */
