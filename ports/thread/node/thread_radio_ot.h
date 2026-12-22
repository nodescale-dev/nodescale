// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Thread's radio settings on a one-chip node (thread_radio_ot.c). */

#ifndef THREAD_RADIO_OT_H
#define THREAD_RADIO_OT_H

#ifdef __cplusplus
extern "C" {
#endif

/** Select the stored antenna, start applying node.txPwrCoproc and register
 *  the `radio` command. Call from app_start() after net_core_init(). */
void thread_radio_ot_init(void);

#ifdef __cplusplus
}
#endif

#endif
