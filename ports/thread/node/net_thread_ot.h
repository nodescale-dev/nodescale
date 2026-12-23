// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* What net_thread_ot.c offers a one-chip image beyond net_port.h: Thread's
 * radio and OpenThread's neighbours, which on a board with a coprocessor the
 * link reaches instead. */

#ifndef NET_THREAD_OT_H
#define NET_THREAD_OT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Run Thread's radio at @p dbm, held to NODE_TX_POWER_LEAST up to
 *  OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER, the most the device runs Thread
 *  at. @return true when OpenThread took it, with @p *radio_dbm what the
 *  radio then runs (the part holds a request to what it delivers). */
bool net_thread_ot_set_tx_power(int8_t dbm, int8_t *radio_dbm);

/** Print `nb`: OpenThread's neighbours, in the form its CLI's `neighbor
 *  table` prints them, which is what the console's Mesh neighbors card reads
 *  from a node with a coprocessor. Application task only. */
void net_thread_ot_neighbors(void);

#ifdef __cplusplus
}
#endif

#endif
