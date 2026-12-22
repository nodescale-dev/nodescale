// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The coprocessor as the core sees it (coproc_core.h).

#include "coproc_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "core_port.h"
#include "data_model.h"
#include "features.h"
#include "coproc_link_client.h"
#include "node_proto.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "reset.h"
#include "tx_power.h"

_Static_assert(COPROC_LINK_TX_POWER_LEAST == NODE_TX_POWER_LEAST,
               "the coprocessor's least transmit power is the node's");
_Static_assert(COPROC_LINK_TX_POWER_DEFAULT == NODE_TX_POWER_COPROC_DEFAULT,
               "the coprocessor's default transmit power is the node's Thread default");
_Static_assert(COPROC_LINK_TX_POWER_DEFAULT == NODE_TX_POWER_COPROC_MOST,
               "the node sends Thread no more than the coprocessor runs");

// How often a change to node.txPwrCoproc, and the fallback, is looked for.
#define TX_POWER_TICK_MS 1000

static uint8_t s_antenna;   // the stored choice, replayed each session
static tx_power_replay_t s_tx_power;
static bool s_tx_power_fallback;   // the default until the next restart or a new setting (tx_power.h)
static int8_t s_tx_power_at_fallback;   // the setting when the fallback began
static const char *s_tx_power_boot_cause;   // the reset cause, until the first tick reads it

// node.fwCoprocCur: the coprocessor's version, from each session's hello. Retried
// while the application holds the data model.
static void report_coproc_version(void *arg)
{
  (void)arg;
  if (!data_model_lock(0)) {
    static app_sure_t s_later;
    post_event_sure_delayed(&s_later, report_coproc_version, NULL, 100);
    return;
  }
  features_get_node()->fwCoprocCur = coproc_link_client_peer()->version;
  data_model_unlock();
}

static bool send_antenna(void)
{
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_ANTENNA, NULL, NULL, 0);
  if (e == NULL) {
    return false;
  }
  QCBOREncode_AddInt64(e, s_antenna);
  return coproc_link_client_send() == 0;
}

static void tx_power_reply(int64_t status, QCBORDecodeContext *results, void *ctx)
{
  if (status == COPROC_LINK_E_TIMEOUT || status == COPROC_LINK_E_STATE) {
    // No answer from the coprocessor, which may never have had the power:
    // the next tick sends it again.
    tx_power_lost(&s_tx_power, (int8_t)(intptr_t)ctx);
    core_log(APP_LOG_LEVEL_WARNING, "Coprocessor transmit power %d dBm not answered (%ld); sending again\n",
             (int)(intptr_t)ctx, (long)status);
    return;
  }
  tx_power_answered(&s_tx_power, (int8_t)(intptr_t)ctx, status == COPROC_LINK_OK);
  if (status == COPROC_LINK_OK) {
    // What the radio runs, when the coprocessor says (coproc_link.h); one
    // that does not leaves "sent and accepted".
    int64_t radio = coproc_link_get_int(results);
    if (QCBORDecode_GetAndResetError(results) == QCBOR_SUCCESS && radio >= INT8_MIN && radio <= INT8_MAX) {
      tx_power_radio(&s_tx_power, (int8_t)(intptr_t)ctx, (int8_t)radio);
    }
  }
  if (status != COPROC_LINK_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Coprocessor transmit power %d dBm refused (%ld)\n",
             (int)(intptr_t)ctx, (long)status);
  }
}

// The fallback: out of gateway contact, a power below the default gives way
// to it until the next restart or a new setting. Decided on gateway contact
// alone: Thread reports its link up inside a partition of turned-down nodes
// that hear each other but not the border router (tx_power.h).
static void tx_power_fallback_check(int8_t in_use)
{
  node_proto_stats_t st;
  node_proto_get_stats(&st);
  uint32_t age_ms = st.last_update_ms < st.last_request_ms ? st.last_update_ms : st.last_request_ms;
  if (tx_power_fallback_due(in_use, NODE_TX_POWER_COPROC_DEFAULT, false, age_ms / 1000U,
                            TX_POWER_FALLBACK_AFTER_S)) {
    s_tx_power_fallback = true;
    s_tx_power_at_fallback = in_use;
    core_log(APP_LOG_LEVEL_WARNING, "Transmit power fallback: Thread at %d dBm until the next restart or a new setting\n",
             NODE_TX_POWER_COPROC_DEFAULT);
  }
}

// node.txPwrFallback's Thread bit: whether Thread runs its fallback. A tick
// that finds the application holding the data model tries again at the next.
static void publish_tx_power_fallback(void)
{
  static bool written;
  static bool written_value;
  if (written && written_value == s_tx_power_fallback) {
    return;
  }
  if (data_model_lock(0)) {
    node_properties_t *w = features_get_node();
    w->txPwrFallback = (uint8_t)((w->txPwrFallback & ~NODE_TX_POWER_FALLBACK_COPROC) |
                                 (s_tx_power_fallback ? NODE_TX_POWER_FALLBACK_COPROC : 0));
    data_model_unlock();
    written = true;
    written_value = s_tx_power_fallback;
  }
}

// node.txPwrCoproc (or the default, in a fallback) to the coprocessor, when
// this session has not had it yet.
static void tx_power_tick(void *arg)
{
  (void)arg;
  publish_tx_power_fallback();
  int8_t stored = tx_power_dbm(features_get_node()->txPwrCoproc, (int8_t)NODE_TX_POWER_COPROC_MOST);
  if (s_tx_power_boot_cause != NULL) {
    // Decided once, at the first tick: the boot's own setting, not a later one.
    s_tx_power_fallback = tx_power_boot_falls_back(s_tx_power_boot_cause, stored, NODE_TX_POWER_COPROC_DEFAULT);
    s_tx_power_at_fallback = stored;
    s_tx_power_boot_cause = NULL;
    if (s_tx_power_fallback) {
      core_log(APP_LOG_LEVEL_WARNING, "Transmit power fallback: Thread at %d dBm this boot\n",
               NODE_TX_POWER_COPROC_DEFAULT);
    }
  }
  if (s_tx_power_fallback && !tx_power_fallback_holds(s_tx_power_at_fallback, stored)) {
    s_tx_power_fallback = false;
    core_log(APP_LOG_LEVEL_INFO, "Transmit power fallback ended: Thread set to %d dBm\n", (int)stored);
  }
  if (!s_tx_power_fallback) {
    tx_power_fallback_check(stored);
  }
  int32_t setting = s_tx_power_fallback ? NODE_TX_POWER_COPROC_DEFAULT : stored;
  int8_t dbm;
  if (!coproc_link_client_up() || !tx_power_due(&s_tx_power, setting, &dbm)) {
    return;
  }
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_TX_POWER, tx_power_reply, (void *)(intptr_t)dbm, 0);
  if (e == NULL) {
    return;   // the link is busy: the next tick tries again
  }
  QCBOREncode_AddInt64(e, dbm);
  if (coproc_link_client_send() == 0) {
    tx_power_sent(&s_tx_power, dbm);
  }
}

static void coproc_session(bool up)
{
  if (up) {
    report_coproc_version(NULL);
    if (s_antenna != 0) {   // the coprocessor boots on port 0
      (void)send_antenna();
    }
    tx_power_session(&s_tx_power);
    tx_power_tick(NULL);
  }
}

static void cmd_antenna(int argc, char *argv[])
{
  if (argc < 3) {
    printf("\r\nantenna: port %u stored, port %u in use at the last ping (0 the board's own, 1 the U.FL)",
           (unsigned)s_antenna, (unsigned)coproc_link_client_peer()->antenna);
    return;
  }
  if (strcmp(argv[2], "0") != 0 && strcmp(argv[2], "1") != 0) {
    printf("\r\ncoproc antenna [0 | 1]");
    return;
  }
  s_antenna = (uint8_t)atoi(argv[2]);
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_ANTENNA, &s_antenna, sizeof s_antenna);
  if (ec != ECODE_NVM3_OK) {
    printf("\r\nNVM3 write failed (0x%lx); port %u until the next reboot", (unsigned long)ec, (unsigned)s_antenna);
  }
  if (!coproc_link_client_up() || !send_antenna()) {
    printf("\r\nport %u stored; the coprocessor gets it when it next answers", (unsigned)s_antenna);
    return;
  }
  printf("\r\nantenna port %u", (unsigned)s_antenna);
}

static void cmd_coproc(int argc, char *argv[])
{
  bool reboot = argc >= 2 && strcmp(argv[1], "reboot") == 0;
  bool bootloader = argc >= 2 && strcmp(argv[1], "bootloader") == 0;
  if (argc >= 2 && strcmp(argv[1], "antenna") == 0) {
    cmd_antenna(argc, argv);
    return;
  }
  if (reboot || bootloader) {
    QCBOREncodeContext *e = coproc_link_client_request(reboot ? COPROC_LINK_REBOOT : COPROC_LINK_BOOTLOADER, NULL, NULL, 0);
    if (e == NULL) {
      printf("\r\nthe coprocessor link is busy");
      return;
    }
    (void)coproc_link_client_send();
    printf("\r\nthe coprocessor was told to %s", reboot ? "reboot" : "start its serial bootloader");
    return;
  }
  if (argc >= 2) {
    printf("\r\ncoproc [reboot | bootloader | antenna [0 | 1]]");
    return;
  }
  const coproc_link_peer_t *peer = coproc_link_client_peer();
  coproc_link_stats_t st;
  coproc_link_client_get_stats(&st);
  printf("\r\nCoproc:  %s", coproc_link_client_up() ? "answering" : "not answering");
  if (st.sessions > 0) {
    printf(", version %.1f, EUI-64 %02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X, up %lu s at the last ping",
           (double)peer->version, peer->eui64[0], peer->eui64[1], peer->eui64[2], peer->eui64[3],
           peer->eui64[4], peer->eui64[5], peer->eui64[6], peer->eui64[7], (unsigned long)peer->uptime_s);
    printf("\r\nBoot:    reset cause 0x%08lx", (unsigned long)peer->reset_cause);
    if (peer->heap_size > 0) {
      printf("\r\nHeap:    total %lu, used %lu, peak used %lu, at the last ping",
             (unsigned long)peer->heap_size, (unsigned long)peer->heap_used, (unsigned long)peer->heap_peak);
      printf("\r\nAntenna: port %u", (unsigned)peer->antenna);
    }
    if (s_tx_power.sent && s_tx_power.radio_known) {
      // The radio's own reading: a part that delivers less runs less than was sent.
      printf("\r\nTX power: %d dBm in use", (int)s_tx_power.radio_dbm);
      if (s_tx_power.radio_dbm < s_tx_power.dbm) {
        printf(" (%d dBm sent, more than this radio delivers)", (int)s_tx_power.dbm);
      } else if (s_tx_power.radio_dbm > s_tx_power.dbm) {
        printf(" (%d dBm sent, less than this radio transmits)", (int)s_tx_power.dbm);
      }
    } else if (s_tx_power.sent) {
      static const char *const answers[] = { "sent, no reply yet", "sent and accepted", "refused" };
      printf("\r\nTX power: %d dBm %s", (int)s_tx_power.dbm, answers[s_tx_power.answer]);
    }
  }
  if (s_tx_power_fallback) {
    printf("\r\nTX power fallback: the default until the next restart or a new setting, %d dBm stored",
           (int)tx_power_dbm(features_get_node()->txPwrCoproc, (int8_t)NODE_TX_POWER_COPROC_MOST));
  }
  printf("\r\nLink:    %lu sessions, %lu coprocessor starts seen, %lu timeouts, %lu events, %lu messages too large",
         (unsigned long)st.sessions, (unsigned long)st.coproc_boots, (unsigned long)st.timeouts,
         (unsigned long)st.rx_events, (unsigned long)st.tx_errors);
}

void coproc_core_init(void)
{
  uint8_t port;
  if (nvm3_readData(nvm3_defaultHandle, NV_KEY_ANTENNA, &port, sizeof port) == ECODE_NVM3_OK && port <= 1) {
    s_antenna = port;
  }
  static char cause[RESET_REASON_LEN + 32];
  reset_cause_str(cause, sizeof cause);
  s_tx_power_boot_cause = cause;
  coproc_link_client_on_session(coproc_session);
  if (register_periodic_event(tx_power_tick, TX_POWER_TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the transmit power tick did not start\n");
  }
  cli_register("coproc", cmd_coproc, "coproc [reboot|bootloader|antenna]");
}
