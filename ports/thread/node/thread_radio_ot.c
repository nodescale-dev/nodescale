// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Thread's radio settings on a one-chip node: node.txPwrCoproc with its
 * fallback, and the antenna port. On a board with a coprocessor,
 * firmware/node/coproc_core.c sends both over the link; here they go to
 * OpenThread and the antenna switch on this chip. The rules are the same
 * (firmware/node/tx_power.h): a setting turns the radio down from its
 * default, never above it, and a node out of gateway contact with the radio
 * below its default runs it at the default until the next restart or a new
 * setting. The `radio` console command shows both.
 *
 * Application task only. */

#include "thread_radio_ot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "antenna.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "core_port.h"
#include "data_model.h"
#include "features.h"
#include "net_thread_ot.h"
#include "node_proto.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "openthread-core-config.h"
#include "reset.h"
#include "tx_power.h"

_Static_assert(OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER == NODE_TX_POWER_COPROC_DEFAULT,
               "Thread's default transmit power is the node's Thread default");
_Static_assert(NODE_TX_POWER_COPROC_DEFAULT == NODE_TX_POWER_COPROC_MOST,
               "the node runs Thread at no more than its default");

// How often a change to node.txPwrCoproc, and the fallback, is looked for.
#define TX_POWER_TICK_MS 1000

static uint8_t s_antenna;               // the stored port
static bool s_applied;                  // a power has been applied this boot
static int8_t s_applied_dbm;            // the power last applied
static int8_t s_radio_dbm;              // what the radio runs since
static bool s_fallback;                 // the default until the next restart or a new setting
static int8_t s_at_fallback;            // the setting when the fallback began
static const char *s_boot_cause;        // the reset cause, until the first tick reads it

// The fallback: out of gateway contact, a power below the default gives way
// to it. Decided on gateway contact alone: Thread reports its link up inside
// a partition of turned-down nodes that hear each other but not the border
// router (tx_power.h).
static void fallback_check(int8_t in_use)
{
  node_proto_stats_t st;
  node_proto_get_stats(&st);
  uint32_t age_ms = st.last_update_ms < st.last_request_ms ? st.last_update_ms : st.last_request_ms;
  if (tx_power_fallback_due(in_use, NODE_TX_POWER_COPROC_DEFAULT, false, age_ms / 1000U,
                            TX_POWER_FALLBACK_AFTER_S)) {
    s_fallback = true;
    s_at_fallback = in_use;
    core_log(APP_LOG_LEVEL_WARNING, "Transmit power fallback: Thread at %d dBm until the next restart or a new setting\n",
             NODE_TX_POWER_COPROC_DEFAULT);
  }
}

// node.txPwrFallback's Thread bit. A tick that finds the application holding
// the data model tries again at the next.
static void publish_fallback(void)
{
  static bool written;
  static bool written_value;
  if (written && written_value == s_fallback) {
    return;
  }
  if (data_model_lock(0)) {
    node_properties_t *w = features_get_node();
    w->txPwrFallback = (uint8_t)((w->txPwrFallback & ~NODE_TX_POWER_FALLBACK_COPROC) |
                                 (s_fallback ? NODE_TX_POWER_FALLBACK_COPROC : 0));
    data_model_unlock();
    written = true;
    written_value = s_fallback;
  }
}

static bool s_refused;        // the last power tried was refused, and said so
static int8_t s_refused_dbm;

// node.txPwrCoproc (or the default, in a fallback) to the radio, when it
// changes.
static void tx_power_tick(void *arg)
{
  (void)arg;
  publish_fallback();
  int8_t stored = tx_power_dbm(features_get_node()->txPwrCoproc, (int8_t)NODE_TX_POWER_COPROC_MOST);
  if (s_boot_cause != NULL) {
    // Decided once, at the first tick: the boot's own setting, not a later one.
    s_fallback = tx_power_boot_falls_back(s_boot_cause, stored, NODE_TX_POWER_COPROC_DEFAULT);
    s_at_fallback = stored;
    s_boot_cause = NULL;
    if (s_fallback) {
      core_log(APP_LOG_LEVEL_WARNING, "Transmit power fallback: Thread at %d dBm this boot\n",
               NODE_TX_POWER_COPROC_DEFAULT);
    }
  }
  if (s_fallback && !tx_power_fallback_holds(s_at_fallback, stored)) {
    s_fallback = false;
    core_log(APP_LOG_LEVEL_INFO, "Transmit power fallback ended: Thread set to %d dBm\n", (int)stored);
  }
  if (!s_fallback) {
    fallback_check(stored);
  }
  int8_t want = s_fallback ? (int8_t)NODE_TX_POWER_COPROC_DEFAULT : stored;
  if (s_applied && want == s_applied_dbm) {
    return;
  }
  int8_t radio;
  if (!net_thread_ot_set_tx_power(want, &radio)) {
    // Tried each tick; said once until a power is applied or another refused.
    if (!s_refused || s_refused_dbm != want) {
      core_log(APP_LOG_LEVEL_WARNING, "Thread transmit power %d dBm refused; trying again\n", (int)want);
      s_refused = true;
      s_refused_dbm = want;
    }
    return;
  }
  s_refused = false;
  s_applied = true;
  s_applied_dbm = want;
  s_radio_dbm = radio;
}

static void cmd_antenna(int argc, char *argv[])
{
  if (argc < 3) {
    printf("\r\nantenna: port %u stored, port %u in use (0 the board's own, 1 the U.FL)", (unsigned)s_antenna,
           (unsigned)antenna_port());
    return;
  }
  if (strcmp(argv[2], "0") != 0 && strcmp(argv[2], "1") != 0) {
    printf("\r\nradio antenna [0 | 1]");
    return;
  }
  s_antenna = (uint8_t)atoi(argv[2]);
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_ANTENNA, &s_antenna, sizeof s_antenna);
  if (ec != ECODE_NVM3_OK) {
    printf("\r\nNVM3 write failed (0x%lx); port %u until the next reboot", (unsigned long)ec, (unsigned)s_antenna);
  }
  antenna_select(s_antenna);
  printf("\r\nantenna port %u", (unsigned)s_antenna);
}

static void cmd_radio(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "antenna") == 0) {
    cmd_antenna(argc, argv);
    return;
  }
  if (argc >= 2) {
    printf("\r\nradio [antenna [0 | 1]]");
    return;
  }
  if (s_applied) {
    printf("\r\nTX power: %d dBm in use", (int)s_radio_dbm);
    if (s_radio_dbm < s_applied_dbm) {
      printf(" (%d dBm set, more than this radio delivers)", (int)s_applied_dbm);
    }
  } else {
    printf("\r\nTX power: none applied yet");
  }
  if (s_fallback) {
    printf("\r\nTX power fallback: the default until the next restart or a new setting, %d dBm stored",
           (int)tx_power_dbm(features_get_node()->txPwrCoproc, (int8_t)NODE_TX_POWER_COPROC_MOST));
  }
  printf("\r\nAntenna: port %u", (unsigned)antenna_port());
}

void thread_radio_ot_init(void)
{
  uint8_t port;
  if (nvm3_readData(nvm3_defaultHandle, NV_KEY_ANTENNA, &port, sizeof port) == ECODE_NVM3_OK && port <= 1) {
    s_antenna = port;
  }
  antenna_select(s_antenna);
  static char cause[RESET_REASON_LEN + 32];
  reset_cause_str(cause, sizeof cause);
  s_boot_cause = cause;
  if (register_periodic_event(tx_power_tick, TX_POWER_TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the transmit power tick did not start\n");
  }
  cli_register("radio", cmd_radio, "radio [antenna [0|1]]");
}
