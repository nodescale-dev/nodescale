// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Wi-SUN RF test (net_wisun_rf.h): a check of the node's sub-GHz radio against
 * another node.
 *
 * The SDK's RF test plugin (wisun/plugin/sl_wisun_rf_test.c) does the radio
 * work on the stack's own RAIL handle: a fixed channel of the node's PHY,
 * repeated frames out, continuous receive in. It refuses unless the stack is
 * DISCONNECTED, so the node leaves the mesh first and stays off until a
 * reboot (net_wisun_hold_for_rf_test).
 *
 * The plugin reports each RAIL event as a logger event, which the SDK's event
 * manager does not know and would print as "Unknown event", so the link wraps
 * its entry point (-Wl,--wrap=sl_wisun_on_event, wp2_fg25_app_cmake). The
 * wrap counts frames and RSSI here and hands the plugin the rest: TX completion and calibration. It
 * runs in the Wi-SUN event task; the counts are read under a critical section.
 */

#include <stdint.h>
#include <string.h>

#include "net_wisun_rf.h"
#include "net_wisun_priv.h"
#include "core_port.h"
#include "app_log.h"
#include "em_core.h"
#include "sl_rail.h"
#include "sl_wisun_api.h"
#include "sl_wisun_types.h"
#include "sl_wisun_rf_test.h"

// How often, and how long, the start waits for the stack to disconnect.
#define LEAVE_POLL_MS  100U
#define LEAVE_POLLS    100U

static net_wisun_rf_stats_t s_rf;  // counts written in the event task
static sl_wisun_phy_config_t s_phy;
static uint32_t s_leave_polls;

static void rf_record_status(sl_status_t status)
{
  s_rf.status = (uint32_t)status;
  if (status != SL_STATUS_OK) {
    s_rf.mode = NET_WISUN_RF_FAILED;
  }
}

static void rf_clear_rx(void)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  s_rf.rx_frames = 0;
  s_rf.rssi_sum = 0;
  s_rf.rssi_min = INT8_MAX;
  s_rf.rssi_max = INT8_MIN;
  s_rf.rssi_first = 0;
  s_rf.rssi_last = 0;
  CORE_EXIT_CRITICAL();
}

// Application task: wait for DISCONNECTED, then set the PHY and receive.
static void rf_leave_poll(void *arg)
{
  (void)arg;
  if (s_rf.mode != NET_WISUN_RF_LEAVING) {
    return;
  }
  sl_wisun_join_state_t state = SL_WISUN_JOIN_STATE_DISCONNECTING;
  (void)sl_wisun_get_join_state(&state);
  if (state != SL_WISUN_JOIN_STATE_DISCONNECTED) {
    if (++s_leave_polls >= LEAVE_POLLS) {
      rf_record_status(SL_STATUS_NETWORK_UP);
      app_log_level(APP_LOG_LEVEL_ERROR, "RF test: the stack did not disconnect (state %u)\n",
                    (unsigned)state);
      return;
    }
    static core_place_t s_later;
    core_post_delayed(&s_later, rf_leave_poll, NULL, LEAVE_POLL_MS);
    return;
  }
  s_rf.mode = NET_WISUN_RF_IDLE;
  sl_status_t status = sl_wisun_rf_test_set_phy_config(&s_phy);
  if (status != SL_STATUS_OK) {
    rf_record_status(status);
    return;
  }
  (void)net_wisun_rf_rx();
}

void net_wisun_rf_start(uint16_t channel)
{
  if (s_rf.mode == NET_WISUN_RF_TX) {
    return;  // a send runs to its end (rf_ready)
  }
  net_wisun_rf_stop();
  s_rf.channel = channel;
  s_rf.status = 0;
  if (s_rf.mode == NET_WISUN_RF_OFF || s_rf.mode == NET_WISUN_RF_LEAVING
      || s_rf.mode == NET_WISUN_RF_FAILED) {
    // From the top: off the mesh (again, harmlessly), PHY set once disconnected.
    net_wisun_hold_for_rf_test(&s_phy);
    s_rf.mode = NET_WISUN_RF_LEAVING;
    s_leave_polls = 0;
    rf_leave_poll(NULL);
    return;
  }
  (void)net_wisun_rf_rx();
}

// A send runs to its end: the plugin has no TX stop that leaves its state
// clean (a stream stop fails when no stream runs, and keeps the test marked
// running). A send takes count x interval, a couple of seconds.
static sl_status_t rf_ready(void)
{
  if (s_rf.mode == NET_WISUN_RF_OFF || s_rf.mode == NET_WISUN_RF_LEAVING) {
    return SL_STATUS_NOT_READY;
  }
  return s_rf.mode == NET_WISUN_RF_TX ? SL_STATUS_BUSY : SL_STATUS_OK;
}

uint32_t net_wisun_rf_rx(void)
{
  sl_status_t ready = rf_ready();
  if (ready != SL_STATUS_OK) {
    return (uint32_t)ready;
  }
  net_wisun_rf_stop();
  rf_clear_rx();
  sl_status_t status = sl_wisun_rf_test_start_rx(s_rf.channel, 0);
  rf_record_status(status);
  if (status == SL_STATUS_OK) {
    s_rf.mode = NET_WISUN_RF_RX;
  }
  return (uint32_t)status;
}

uint32_t net_wisun_rf_send(uint16_t count, uint16_t len, uint32_t interval_ms)
{
  sl_status_t ready = rf_ready();
  if (ready != SL_STATUS_OK) {
    return (uint32_t)ready;
  }
  net_wisun_rf_stop();
  s_rf.tx_asked = count;
  s_rf.tx_sent = 0;
  s_rf.tx_failed = 0;
  s_rf.mode = NET_WISUN_RF_TX;  // before the start: the first frame's event may beat its return
  sl_status_t status = sl_wisun_rf_test_start_tx(s_rf.channel, count, len, NULL, interval_ms, false);
  rf_record_status(status);
  return (uint32_t)status;
}

void net_wisun_rf_stop(void)
{
  if (s_rf.mode == NET_WISUN_RF_RX) {
    (void)sl_wisun_rf_test_rx_stop();
    s_rf.mode = NET_WISUN_RF_IDLE;
  }
}

void net_wisun_rf_power(int8_t dbm)
{
  s_rf.tx_dbm = dbm;
  (void)sl_wisun_set_test_tx_power(dbm);
}

void net_wisun_rf_stats(net_wisun_rf_stats_t *stats)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  *stats = s_rf;
  CORE_EXIT_CRITICAL();
}

// --------------------------------------------------- from the Wi-SUN event task

void __real_sl_wisun_on_event(sl_wisun_evt_t *evt);

void __wrap_sl_wisun_on_event(sl_wisun_evt_t *evt)
{
  if (evt->header.id != SL_WISUN_MSG_LOGGER_EVENT_IND_ID) {
    __real_sl_wisun_on_event(evt);
    return;
  }
  const sl_wisun_logger_event_t *ev = &evt->evt.logger_event.logger_event;
  if (ev->type != SL_WISUN_LOGGER_EVENT_TYPE_RF_TEST) {
    return;  // no other logger event is enabled
  }
  uint64_t events = ev->u.rf_test.events;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  if (events & SL_RAIL_EVENT_RX_PACKET_RECEIVED) {
    int8_t rssi = ev->u.rf_test.u.rx.rssi;
    if (s_rf.rx_frames == 0) {
      s_rf.rssi_first = rssi;
    }
    s_rf.rssi_last = rssi;
    if (rssi < s_rf.rssi_min) {
      s_rf.rssi_min = rssi;
    }
    if (rssi > s_rf.rssi_max) {
      s_rf.rssi_max = rssi;
    }
    s_rf.rssi_sum += rssi;
    s_rf.rx_frames++;
  }
  if (events & SL_RAIL_EVENT_TX_PACKET_SENT) {
    s_rf.tx_sent++;
    if (s_rf.tx_sent >= s_rf.tx_asked && s_rf.mode == NET_WISUN_RF_TX) {
      s_rf.mode = NET_WISUN_RF_IDLE;
    }
  }
  if (events & (SL_RAIL_EVENT_TX_UNDERFLOW | SL_RAIL_EVENT_TX_CHANNEL_BUSY)) {
    s_rf.tx_failed++;
    if (s_rf.mode == NET_WISUN_RF_TX) {
      s_rf.mode = NET_WISUN_RF_IDLE;  // the plugin stops the sequence on a failure
    }
  }
  CORE_EXIT_CRITICAL();
  // The plugin's own receive handler only prints a line per frame: keep it
  // off the console the fixture reads.
  sl_wisun_rf_test_event_callback(events & ~(uint64_t)SL_RAIL_EVENT_RX_PACKET_RECEIVED,
                                  SL_WISUN_RF_TEST_RSSI_NOT_AVAILABLE);
}
