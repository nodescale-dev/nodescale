// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Wi-SUN as net_core runs it (net_mesh.h): its start and 1 Hz tick, the
 * rejoin escalation and the transmit power fallback, its lines in `net` and
 * `nb`, `net deny`, and the `wisun` and `rf` commands (and, in a secure build,
 * `cred`: net_wisun_cred.h). */

#include "net_wisun.h"
#include "console_contract.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "data_model.h"
#include "features.h"
#include "hex_decode.h"
#include "log_ring.h"
#include "net_core.h"
#include "net_mesh.h"
#include "net_mon_policy.h"
#include "node_proto.h"
#include "nv_keys.h"
#include "nv_text.h"
#include "nvm3_default.h"
#include "reset.h"
#include "tx_power.h"
#if NET_WISUN_RF_TEST
#include "net_wisun_rf.h"
#endif
#if defined(NODESCALE_SECURE_BUILD)
#include "net_wisun_cred.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WISUN_NETWORK_SIZE   NET_WISUN_SIZE_MEDIUM

// Whether Wi-SUN is the network this boot runs (wisun_start()).
static bool s_chosen;
// The transmit power this boot's network started with (node.txPwrMain then,
// or the default in a fallback boot, tx_power.h).
static int8_t s_tx_power_dbm;
static bool s_tx_power_fallback;

// The rejoin escalation: this node's threshold (0 until the MAC is readable),
// and the advertisement age the last tick read (a younger one means the
// gateway advertised in between).
static uint32_t s_escalate_after_s;
static uint32_t s_last_adv_age_ms = UINT32_MAX;

// A MAC as `net deny` takes it: eight groups of one or two hex digits, split
// by ':'. By hand, not sscanf, which would link the C library's scanf
// (about 2 KB) for this one test command.
static bool parse_mac(const char *text, uint8_t mac[8])
{
  const char *p = text;
  for (int i = 0; i < 8; i++) {
    if (i > 0 && *p++ != ':') {
      return false;
    }
    int hi = hex_nibble(*p);
    if (hi < 0) {
      return false;
    }
    p++;
    int lo = hex_nibble(*p);
    if (lo >= 0) {
      mac[i] = (uint8_t)(hi << 4 | lo);
      p++;
    } else {
      mac[i] = (uint8_t)hi;
    }
  }
  return *p == '\0';
}

// The join watchdog's hold (net_wisun_config_t.gateway_request_age_ms).
static uint32_t gateway_request_age_ms(void)
{
  node_proto_stats_t stats;
  node_proto_get_stats(&stats);
  return stats.last_request_ms;
}

// --------------------------------------------------------- rejoin escalation

// This node's threshold, jittered by its MAC so a field of nodes whose contact
// clocks all stopped in one border-router outage does not reboot together.
static uint32_t escalate_after_s(void)
{
  if (s_escalate_after_s == 0) {
    uint8_t eui64[8];
    net_get_eui64(eui64);
    uint32_t seed = 0;
    bool readable = false;
    for (size_t i = 0; i < sizeof eui64; i++) {
      seed = seed * 31U + eui64[i];
      readable = readable || eui64[i] != 0U;
    }
    if (!readable) {
      return REJOIN_ESCALATE_AFTER_S;
    }
    s_escalate_after_s = net_policy_escalate_after_s(seed);
  }
  return s_escalate_after_s;
}

// 1 Hz on Wi-SUN. The symptom-driven layer over the Wi-SUN join watchdog: it
// reads the gateway's two contact clocks, which no Wi-SUN event
// maintains, so it still acts when the stack's events stop
// (net_mon_policy.h). Past this node's threshold (3 h plus up to 30 min of
// jitter) with no gateway contact on either clock, not OPERATIONAL and the
// join idle for a whole watchdog window, it reboots the node. A node whose
// network started at a power below the default reboots sooner, past
// 30 min plus the same jitter with its link down, into a fallback boot.
static void escalation_check(void)
{
  node_proto_stats_t stats;
  node_proto_get_stats(&stats);
  if (stats.last_update_ms < s_last_adv_age_ms) {
    net_wisun_gateway_advertised();
  }
  s_last_adv_age_ms = stats.last_update_ms;
  uint32_t age_ms = stats.last_update_ms < stats.last_request_ms ? stats.last_update_ms
                                                                 : stats.last_request_ms;
  uint32_t age_s = age_ms / 1000U;
  char reason[RESET_REASON_LEN];
  // The transmit power fallback (tx_power.h), offset by this node's
  // escalation jitter so a site does not restart together.
  if (age_s >= TX_POWER_FALLBACK_AFTER_S &&
      tx_power_fallback_due(s_tx_power_dbm, NODE_TX_POWER_MAIN_DEFAULT, net_link_state() == NET_LINK_UP, age_s,
                            TX_POWER_FALLBACK_AFTER_S + (escalate_after_s() - REJOIN_ESCALATE_AFTER_S))) {
    snprintf(reason, sizeof reason, TX_POWER_FALLBACK_REASON ": %lu s without gateway contact at %d dBm",
             (unsigned long)age_s, (int)s_tx_power_dbm);
    core_log(APP_LOG_LEVEL_ERROR, "%s\n", reason);
    reset_reboot(reason);
  }
  if (age_s < REJOIN_ESCALATE_AFTER_S) {
    return;
  }
  net_wisun_join_status_t join;
  net_wisun_get_join_status(&join);   // an IPC into the stack, so only now
  if (!net_policy_should_escalate(age_s, escalate_after_s(), join.operational, join.join_idle)) {
    return;
  }
  snprintf(reason, sizeof reason,
           TX_POWER_ESCALATION_REASON ": %lu s without gateway contact, join state %lu, attempt %lu",
           (unsigned long)age_s, (unsigned long)join.join_state, (unsigned long)join.attempt);
  core_log(APP_LOG_LEVEL_ERROR, "%s\n", reason);
  reset_reboot(reason);
}

// node.meshRssi: the primary parent's signal. A tick that finds the
// application holding the data model skips it.
static void rssi_update(void)
{
  int32_t rssi = net_wisun_parent_rssi();
  if (data_model_lock(0)) {
    features_get_node()->meshRssi = rssi;
    data_model_unlock();
  }
}

// node.txPwrFallback's Wi-SUN bit, set for a fallback boot. Written until a
// tick finds the data model free.
static void tx_power_fallback_update(void)
{
  static bool written;
  if (!s_tx_power_fallback || written) {
    return;
  }
  if (data_model_lock(0)) {
    features_get_node()->txPwrFallback |= NODE_TX_POWER_FALLBACK_MAIN;
    data_model_unlock();
    written = true;
  }
}

static void wisun_tick(void *arg)
{
  (void)arg;
  rssi_update();
  tx_power_fallback_update();
  escalation_check();
  net_core_publish();
}

static void wisun_start(void)
{
  s_chosen = true;
  char cause[RESET_REASON_LEN + 32];
  reset_cause_str(cause, sizeof cause);
  int8_t stored = tx_power_dbm(features_get_node()->txPwrMain, (int8_t)NODE_TX_POWER_MAIN_MOST);
  s_tx_power_fallback = tx_power_boot_falls_back(cause, stored, NODE_TX_POWER_MAIN_DEFAULT);
  s_tx_power_dbm = s_tx_power_fallback ? (int8_t)NODE_TX_POWER_MAIN_DEFAULT : stored;
  if (s_tx_power_fallback) {
    core_log(APP_LOG_LEVEL_WARNING, "Transmit power fallback: Wi-SUN at %d dBm this boot\n", (int)s_tx_power_dbm);
  }
  const net_wisun_config_t cfg = {
    .default_network_name = WISUN_DEFAULT_NAME,
    .network_size = (uint8_t)WISUN_NETWORK_SIZE,
    .nv_key_network_name = NV_KEY_WISUN_NAME,
    .tx_power_dbm = s_tx_power_dbm,
    .gateway_request_age_ms = gateway_request_age_ms,
  };
  net_wisun_configure(&cfg);
  if (net_core_attach() != 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Wi-SUN did not start\n");
    return;
  }
  if (net_core_start_gateway_protocol() == 0 && register_periodic_event(wisun_tick, 1000) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the network tick did not start\n");
  }
}

// ----------------------------------------------------------- `net` and `nb`

static void wisun_status(void)
{
  net_wisun_join_status_t join;
  net_wisun_get_join_status(&join);
  printf("\r\nName:    %s", net_wisun_get_network_name());
  printf("\r\nLink:    %s, join state %lu, routable %s", net_core_state_name(net_link_state()),
         (unsigned long)join.join_state, net_is_routable() ? "yes" : "no");
}

// For tests: `net deny <MAC>` refuses a Wi-SUN neighbour so the node routes
// round it (`net deny <border router MAC>` puts it a hop deeper). Cleared by a
// reset.
static bool wisun_net_command(int argc, char *argv[])
{
  if (argc < 3 || strcmp(argv[1], "deny") != 0) {
    return false;
  }
  if (!s_chosen) {
    printf("\r\nnet deny: Wi-SUN only");
    return true;
  }
  if (strcmp(argv[2], "clear") == 0) {
    printf(net_wisun_deny_mac(NULL) ? "\r\nevery neighbour allowed" : "\r\nrefused");
    return true;
  }
  uint8_t mac[8];
  if (!parse_mac(argv[2], mac)) {
    printf("\r\nnet deny <AA:BB:CC:DD:EE:FF:00:11>|clear");
    return true;
  }
  printf(net_wisun_deny_mac(mac) ? "\r\ndenied until a reset (net deny clear)" : "\r\nrefused");
  return true;
}

static const char *neighbor_type(uint8_t type)
{
  switch (type) {
    case NET_WISUN_NEIGHBOR_PRIMARY_PARENT:   return "parent";
    case NET_WISUN_NEIGHBOR_SECONDARY_PARENT: return "alt";
    case NET_WISUN_NEIGHBOR_CHILD:            return "child";
    default:                                  return "?";
  }
}

static void print_dbm(int16_t dbm)
{
  if (dbm == NET_WISUN_RSSI_NONE) {
    printf(" %6s", "-");
  } else {
    printf(" %6d", dbm);
  }
}

static void wisun_neighbors(void)
{
  net_wisun_neighbor_t nbs[NET_WISUN_MAX_NEIGHBORS];
  size_t n = net_wisun_get_neighbors(nbs, NET_WISUN_MAX_NEIGHBORS);
  printf("\r\nNeighbors: %u; dBm: rsl in/out smoothed, rssi last packet", (unsigned)n);
  if (n == 0) {
    return;
  }
  printf("\r\n  %-6s  %-23s %6s %5s %6s %6s %6s %7s", "type", "MAC", "rank", "etx", "rslIn", "rslOut",
         "rssi", "life s");
  for (size_t i = 0; i < n; i++) {
    const net_wisun_neighbor_t *nb = &nbs[i];
    printf("\r\n  %-6s  ", neighbor_type(nb->type));
    net_core_print_eui64(nb->mac);
    if (nb->rpl_rank == 0xFFFF) {
      printf(" %6s", "-");
    } else {
      printf(" %6u", nb->rpl_rank);
    }
    if (nb->etx == 0xFFFF) {
      printf(" %5s", "-");
    } else {
      printf(" %5u", nb->etx);
    }
    print_dbm(nb->rsl_in_dbm);
    print_dbm(nb->rsl_out_dbm);
    print_dbm(nb->rssi_dbm);
    printf(" %7lu", (unsigned long)nb->lifetime_s);
  }
}

// ------------------------------------------------------------------ `wisun`

static void print_ipv6(const char *label, bool have, const uint8_t a[16])
{
  if (have) {
    printf("\r\n  %-11s %02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x", label,
           a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
  }
}

// `wisun`: the first-generation node's replies word for word, since the
// gateway's network rename reads `wisun name <name>`'s (node_name_reply.py)
// and the flasher reads bare `wisun name`'s.
static void cmd_wisun(int argc, char *argv[])
{
  // The name the next join uses: the stored one, else the default, as
  // net_wisun.c loads it.
  char name[NET_WISUN_NAME_MAX + 1];
  if (!nv_read_text(NV_KEY_WISUN_NAME, name, sizeof name)) {
    strcpy(name, WISUN_DEFAULT_NAME);
  }
  if (argc >= 2 && strcasecmp(argv[1], "name") == 0) {
    if (argc < 3) {
      printf("\r\n" CONSOLE_NETWORK_NAME "%s", name);
      return;
    }
    size_t len = strlen(argv[2]);
    if (len > NET_WISUN_NAME_MAX) {
      printf("\r\na name of 1 to %u characters", NET_WISUN_NAME_MAX);
      return;
    }
    Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_WISUN_NAME, argv[2], len + 1);
    if (ec != ECODE_NVM3_OK) {
      printf("\r\nNVM3 write failed (0x%lx)", (unsigned long)ec);
      return;
    }
    printf("\r\nNetwork name set to \"%s\" (saved to NVM3, reboot to apply)", argv[2]);
    return;
  }
  if (argc >= 2) {
    printf("\r\nwisun [name [<name>]]");
    return;
  }
  printf("\r\nWi-SUN Network Info:");
  if (!s_chosen) {
    printf("\r\n  Network:    %s (stored; this node is on %s)", name, net_core_name());
    return;
  }
  net_wisun_info_t info;
  net_wisun_get_info(&info);
  printf("\r\n  Join State: %s", info.have_join_state ? info.join_state : "(not connected)");
  if (info.have_mac) {
    printf("\r\n  MAC:        %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x", info.mac[0], info.mac[1], info.mac[2],
           info.mac[3], info.mac[4], info.mac[5], info.mac[6], info.mac[7]);
  }
  print_ipv6("Global IP:", info.have_global, info.global);
  print_ipv6("Link-Local:", info.have_link_local, info.link_local);
  print_ipv6("Border Rtr:", info.have_border_router, info.border_router);
  printf("\r\n  Network:    %s", name);
  int8_t stored = tx_power_dbm(features_get_node()->txPwrMain, (int8_t)NODE_TX_POWER_MAIN_MOST);
  printf("\r\n  TX Power:   %d dBm", (int)s_tx_power_dbm);
  if (s_tx_power_fallback) {
    printf(" (fallback: the default until the next restart, %d dBm stored)", (int)stored);
  } else if (stored != s_tx_power_dbm) {
    printf(" (%d dBm stored, applied at the next restart)", (int)stored);
  }
  if (info.have_network) {
    printf("\r\n  PAN ID:     0x%04x", info.pan_id);
    printf("\r\n  Hop Count:  %d", info.hop_count);
  }
}

// --------------------------------------------------------------------- `rf`

#if NET_WISUN_RF_TEST
// A check of the sub-GHz radio on the node's own PHY: `rf start` takes the
// node off the mesh until a reboot. A tester puts one node in receive and has
// another send, then reads the receiver's counts, as `ot diag` does for
// 2.4 GHz.
static const char *rf_mode_name(net_wisun_rf_mode_t mode)
{
  switch (mode) {
    case NET_WISUN_RF_OFF:     return "off";
    case NET_WISUN_RF_LEAVING: return "leaving";
    case NET_WISUN_RF_IDLE:    return "idle";
    case NET_WISUN_RF_RX:      return "rx";
    case NET_WISUN_RF_TX:      return "tx";
    case NET_WISUN_RF_FAILED:  return "failed";
    default:                   return "?";
  }
}

static void rf_status(uint32_t status)
{
  printf(status == 0 ? "\r\nok" : "\r\nrefused: status 0x%lx", (unsigned long)status);
}

static void cmd_rf(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "start") == 0) {
    net_wisun_rf_start(argc >= 3 ? (uint16_t)atoi(argv[2]) : 0);
    printf("\r\noff the mesh until a reboot; receiving once disconnected (rf)");
    return;
  }
  if (argc >= 2 && strcmp(argv[1], "rx") == 0) {
    rf_status(net_wisun_rf_rx());
    return;
  }
  if (argc >= 3 && strcmp(argv[1], "send") == 0) {
    int count = atoi(argv[2]);
    int len = argc >= 4 ? atoi(argv[3]) : 20;
    int interval = argc >= 5 ? atoi(argv[4]) : 20;
    if (count < 1 || count > 1000 || len < 1 || len > 2000 || interval < 1) {
      printf("\r\nrf send <1..1000 frames> [<bytes, 20>] [<ms apart, 20>]");
      return;
    }
    rf_status(net_wisun_rf_send((uint16_t)count, (uint16_t)len, (uint32_t)interval));
    return;
  }
  if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
    net_wisun_rf_stop();
    printf("\r\nok");
    return;
  }
  if (argc >= 3 && strcmp(argv[1], "power") == 0) {
    net_wisun_rf_power((int8_t)atoi(argv[2]));
    printf("\r\nok");
    return;
  }
  if (argc >= 2) {
    printf("\r\nrf [start [<channel>]|rx|send <n> [<bytes>] [<ms>]|stop|power <dBm>]");
    return;
  }
  net_wisun_rf_stats_t st;
  net_wisun_rf_stats(&st);
  printf("\r\nmode %s, channel %u, power %d dBm, status 0x%lx", rf_mode_name(st.mode),
         (unsigned)st.channel, st.tx_dbm, (unsigned long)st.status);
  printf("\r\nrx %lu frames", (unsigned long)st.rx_frames);
  if (st.rx_frames > 0) {
    printf(", rssi first %d last %d min %d max %d mean %ld dBm", st.rssi_first, st.rssi_last,
           st.rssi_min, st.rssi_max, (long)(st.rssi_sum / (int32_t)st.rx_frames));
  }
  printf("\r\ntx %u/%u sent, %lu failed", (unsigned)st.tx_sent, (unsigned)st.tx_asked,
         (unsigned long)st.tx_failed);
}
#endif  // NET_WISUN_RF_TEST (release builds only)

static void wisun_commands(void)
{
  cli_register("wisun", cmd_wisun, "wisun [name [<name>]]");
#if defined(NODESCALE_SECURE_BUILD)
  net_wisun_cred_commands();   // enrolment over USB, whichever mesh this boot runs
#endif
}

static void wisun_commands_last(void)
{
#if NET_WISUN_RF_TEST
  cli_register("rf", cmd_rf, "RF test, off the mesh: rf start|rx|send|stop|power");
#endif
}

const net_mesh_t net_wisun_mesh = {
  .ops = &net_wisun_port,
  .nv_kind = 1,
  .sets = 0,
  .start = wisun_start,
  .status = wisun_status,
  .link_mac = "Wi-SUN",
  .neighbors = wisun_neighbors,
  .net_command = wisun_net_command,
  .net_usage = "deny <mac>|clear",
  .commands = wisun_commands,
  .commands_last = wisun_commands_last,
};
