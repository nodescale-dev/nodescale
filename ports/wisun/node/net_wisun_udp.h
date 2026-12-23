// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The Wi-SUN adapter's UDP endpoints (net_wisun_udp.c), for its net_port_ops_t
 * in net_wisun.c. Private to the adapter. */
#pragma once

#include "net_port.h"
#include "core_port.h"

// Before the join starts (net_wisun.c's port_init()). Not 0: no socket would hear.
int net_wisun_udp_init(void);
net_udp_t net_wisun_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx);
int net_wisun_udp_reopen(net_udp_t udp);
void net_wisun_udp_close(net_udp_t udp);
int net_wisun_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t dst_port,
                         const uint8_t *data, size_t len);

// From the SDK's Wi-SUN event task: post fn(arg) to the application task,
// waiting for room in its queue (net_wisun.c).
void net_wisun_post(core_fn_t fn, void *arg);
