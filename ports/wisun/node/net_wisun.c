// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Wi-SUN adapter: joining, keeping the node joined, and the link-state side
 * of net_port.
 *
 * Joins with a runtime-configurable network name (NVM3-backed), the device
 * certificate and the regulatory PHY from the generated Wi-SUN config, and
 * runs a watchdog that forces a rejoin when the stack stalls mid-join. The
 * watchdog's decisions are pure functions in net_mon_policy.h, host-tested by
 * tests/. Link-state changes are reported to the node in the application task.
 *
 * The stack's join-state and connection-lost events arrive in the SDK's event
 * task (ws_evt), a small stack (the SDK's 1000 bytes, raised to 2 KiB by
 * ws_evt_stack.h) where the SDK's own handlers (sl_wisun_app_core.c)
 * print first. Ours only post the event to the application task
 * (net_wisun_post), where the logging, the rejoin and the watchdog run, so all
 * of this adapter's state has one thread.
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "net_port.h"
#include "net_wisun.h"
#include "net_wisun_udp.h"
#include "net_wisun_priv.h"
#include "net_mon_policy.h"
#include "core_port.h"
#include "sl_wisun_api.h"
#include "sl_wisun_app_core_util.h"
#include "sl_wisun_types.h"
#include "sl_wisun_config.h"
#if defined(NODESCALE_SECURE_BUILD)
#include "net_wisun_cred.h"
#include "reset.h"
#else
#include "wisun_creds.h"
#endif
#include "sl_wisun_connection_params_api.h"
#include "sl_wisun_trace_util.h"
#include "sl_wisun_event_mgr.h"
#include "cmsis_os2.h"
#include "nvm3_default.h"
#include "app_log.h"
#include "log_ring.h"

_Static_assert(NET_WISUN_NAME_MAX == SL_WISUN_NETWORK_NAME_SIZE, "net_wisun.h's name length");
_Static_assert(NET_WISUN_SIZE_SMALL == SL_WISUN_NETWORK_SIZE_SMALL
               && NET_WISUN_SIZE_MEDIUM == SL_WISUN_NETWORK_SIZE_MEDIUM
               && NET_WISUN_SIZE_LARGE == SL_WISUN_NETWORK_SIZE_LARGE,
               "net_wisun.h's size profiles");

// The policy header carries the join-state values so it compiles on the host;
// pin them to the SDK here so the two cannot drift.
_Static_assert(NET_WISUN_NEIGHBOR_PRIMARY_PARENT == SL_WISUN_NEIGHBOR_TYPE_PRIMARY_PARENT
               && NET_WISUN_NEIGHBOR_SECONDARY_PARENT == SL_WISUN_NEIGHBOR_TYPE_SECONDARY_PARENT
               && NET_WISUN_NEIGHBOR_CHILD == SL_WISUN_NEIGHBOR_TYPE_CHILD,
               "net_wisun.h's neighbor types");

_Static_assert(NET_JOIN_DISCONNECTED == SL_WISUN_JOIN_STATE_DISCONNECTED, "join state enum drift");
_Static_assert(NET_JOIN_SELECT_PAN == SL_WISUN_JOIN_STATE_SELECT_PAN, "join state enum drift");
_Static_assert(NET_JOIN_AUTHENTICATE == SL_WISUN_JOIN_STATE_AUTHENTICATE, "join state enum drift");
_Static_assert(NET_JOIN_ACQUIRE_PAN_CONFIG == SL_WISUN_JOIN_STATE_ACQUIRE_PAN_CONFIG, "join state enum drift");
_Static_assert(NET_JOIN_CONFIGURE_ROUTING == SL_WISUN_JOIN_STATE_CONFIGURE_ROUTING, "join state enum drift");
_Static_assert(NET_JOIN_OPERATIONAL == SL_WISUN_JOIN_STATE_OPERATIONAL, "join state enum drift");
_Static_assert(NET_JOIN_DISCONNECTING == SL_WISUN_JOIN_STATE_DISCONNECTING, "join state enum drift");
_Static_assert(NET_JOIN_PARENT_SELECT == SL_WISUN_JOIN_STATE_PARENT_SELECT, "join state enum drift");
_Static_assert(NET_JOIN_DHCP == SL_WISUN_JOIN_STATE_DHCP, "join state enum drift");
_Static_assert(NET_JOIN_EARO == SL_WISUN_JOIN_STATE_EARO, "join state enum drift");
_Static_assert(NET_JOIN_DAO == SL_WISUN_JOIN_STATE_DAO, "join state enum drift");

// -----------------------------------------------------------------------------
//                          Static Function Declarations
// -----------------------------------------------------------------------------
static void wisun_connect(void);
static void wisun_phy_config(sl_wisun_phy_config_t *phy);
static void wisun_join_network(const char *who);
static bool wisun_has_route(void);
static void connection_lost_cb(sl_wisun_evt_t *evt);
static void join_state_cb(sl_wisun_evt_t *evt);
static void join_state_handle(void *arg);
static void join_watchdog_timer_cb(void *arg);
static void join_watchdog_fired(void *arg);
static void join_watchdog_reconnect(void *arg);
static uint32_t join_watchdog_compute_window_ms(uint32_t retry_count);
static void join_watchdog_arm(void);

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------

static net_wisun_config_t s_cfg;

// Wi-SUN network identity - loaded from NVM3 or the configured default
static char s_network_name[SL_WISUN_NETWORK_NAME_SIZE + 1];
static sl_wisun_phy_config_t s_phy_config;

static net_link_cb_t s_link_cb = NULL;
static void *s_link_ctx = NULL;

// Set on disconnect/connection-loss, consumed on the next OPERATIONAL, which
// is then reported as a rejoin. Application task only.
static bool s_rejoin_pending = false;

// The RF test holds the node off the mesh until a reboot (net_wisun_rf.c):
// no join, no watchdog. Application task only.
static bool s_join_held = false;

#if defined(NODESCALE_SECURE_BUILD)
// A secure node joins only with the credential it was enrolled with over USB
// (net_wisun_cred.h). While it holds none: no join and no watchdog, until a
// `cred apply` installs one. Application task only.
static bool s_no_credential = false;
#define JOIN_HELD() (s_join_held || s_no_credential)
#else
#define JOIN_HELD() (s_join_held)
#endif

// Join state watchdog
//
// The Wi-SUN join process can stall indefinitely in intermediate states
// (SELECT_PAN, AUTHENTICATE, etc.) with no timeout or recovery built into
// the stack. The watchdog uses a one-shot RTOS timer that is (re)started on
// every change of MAJOR join state (net_mon_policy.h). If the timer fires (no
// progress for ~1/3 of pan_timeout), the callback bounces into the
// application task via core_post, where join_watchdog_fired disconnects and
// join_watchdog_reconnect re-joins.
//
// Three rules keep it honest:
//
//   * DISCONNECTED arms the watchdog like any other non-OPERATIONAL state. It
//     is the one state that emits no further event, so a watchdog stopped
//     there is never restarted, and a node parks in it indefinitely while the
//     border router is healthy.
//   * Progress is a change of major state. PARENT_SELECT/DHCP/EARO/DAO are
//     sub-states of CONFIGURE_ROUTING that ordinary RPL churn emits forever;
//     they are activity, not progress, and do not re-arm. Each one used to
//     restart the clock, so a node could churn forever and never be kicked.
//   * A node the gateway is polling is not stuck, whatever the join state
//     says. join_watchdog_fired holds its kick while an inbound request has
//     landed inside the window (net_policy_watchdog_hold): a routable
//     CONFIGURE_ROUTING node registers and is polled (net_is_routable), and
//     disconnecting it every window for making no major-state change would
//     drop the children it relays for, once every window. An advertisement is
//     not enough to hold: a stuck relay still hears every one.
//
// Every join -- connect, connection loss, watchdog reconnect -- goes through
// wisun_join_network, which arms the watchdog whether or not sl_wisun_join
// accepted the call: a rejected join emits no join-state event, so on failure
// the watchdog IS the retry. Above all of it the node's net_mon module runs a
// symptom-driven check: this node's 3 h (+ MAC jitter) without gateway contact
// on either path, not OPERATIONAL and the join idle for a whole window,
// reboots the node (net_mon_policy.h, net_policy_should_escalate), because
// the event-driven layer is exactly what goes missing.
//
// Per-attempt progress window: starts at s_join_watchdog_win_base_ms and grows
// with retry count up to s_join_watchdog_timeout_ms (~20 min for MEDIUM). The
// base must exceed the legitimate worst-case time the stack can spend in a
// single join state (notably AUTHENTICATE/ACQUIRE_PAN_CONFIG, which emit no
// intermediate callback) on a slow network -- kicking sooner forces a
// disconnect that discards real in-state progress and can prevent a join that
// would otherwise complete. The watchdog targets *indefinite* hangs, not slow
// progress, so we tolerate a long quiet stretch before forcing a reconnect.
// The worst-case quiet stretch scales with the network-size profile (PA/PC
// trickle imax is 60 s for SMALL but 960 s for MEDIUM), so the base is derived
// from the connection params at join setup, floored at
// JOIN_WATCHDOG_WIN_BASE_MS.
//
//   window = min(win_base << min(retry_count, WIN_SHIFT_CAP), pan_window)
//
// Post-disconnect reconnect gap: exponential backoff with +/-25% jitter,
// capped at JOIN_BACKOFF_MAX_MS, so we never hammer the radio:
//
//   delay = min(BACKOFF_BASE << min(n-1, BACKOFF_SHIFT_CAP), MAX) +/- 25%
//
// s_watchdog_retry_count is reset to 0 on SL_WISUN_JOIN_STATE_OPERATIONAL
// and saturates (never wraps) at BACKOFF_SHIFT_CAP+1 attempts and beyond,
// so both the window and the delay plateau; the ~25 min plateau cycle is what
// net_mon's 3 h rejoin escalation is sized against.
static osTimerId_t s_join_watchdog_timer = NULL;
static uint32_t s_join_watchdog_timeout_ms = 30UL * 60 * 1000 / 3;  // default: pan_timeout_m/3 for SMALL
static uint32_t s_watchdog_retry_count = 0;
#define JOIN_WATCHDOG_WIN_BASE_MS   240000U // floor for the 1st window (4 min); raised per network-size params
#define JOIN_WATCHDOG_WIN_MARGIN_MS 60000U  // headroom added to the profile's trickle imax
#define JOIN_WATCHDOG_WIN_SHIFT_CAP 4U      // window doubles per retry, clamped to s_join_watchdog_timeout_ms
static uint32_t s_join_watchdog_win_base_ms = JOIN_WATCHDOG_WIN_BASE_MS;
// Kernel tick (== ms; configTICK_RATE_HZ is 1000, same assumption osTimerStart
// relies on) of the last watchdog (re)arm: every major join-state change plus
// each connect/rejoin. join_watchdog_fired measures real idle time against
// this so a state change racing the timer expiry can't force a false disconnect.
static uint32_t s_last_join_progress_ms = 0;
// Major join state at the last join-state event, for the progress test.
// Application task only.
static uint32_t s_major_state = NET_JOIN_DISCONNECTED;
// Watchdog kicks since the gateway was last heard advertising
// (net_wisun_gateway_advertised). Not a gate for the rejoin escalation -- a
// watchdog that has stopped firing is the failure the escalation exists for,
// and a signal the failure suppresses cannot gate the recovery -- but logged
// with each kick and at escalation, so the rate of terminal disconnects is
// countable fleet-wide. Application task only.
static uint32_t s_watchdog_fires_since_contact = 0;
#define JOIN_BACKOFF_BASE_MS        2000U   // 1st retry gap = 2 s
#define JOIN_BACKOFF_MAX_MS         300000U // 5 min ceiling on reconnect gap
#define JOIN_BACKOFF_SHIFT_CAP      8U      // bounds the shift width; MAX still clamps

// -----------------------------------------------------------------------------
//                          Link-state reporting
// -----------------------------------------------------------------------------

// Application task: the join-state handler reports a link change in order.
static void link_report(net_link_state_t state, bool rejoined)
{
    if (s_link_cb != NULL) {
        s_link_cb(state, rejoined, s_link_ctx);
    }
}

// -----------------------------------------------------------------------------
//                     From the Wi-SUN event task
// -----------------------------------------------------------------------------

// How long the event task waits for room in the application task's queue. A
// lost event is not harmless: a DISCONNECTED never handled leaves the join
// watchdog stopped, and nothing else re-arms it: the node parks in
// DISCONNECTED (the first rule above).
// The queue drains in milliseconds unless AppMain is stuck, which its own
// watchdog answers.
#define POST_RETRY_MS 10U
#define POST_RETRIES  100U

bool net_wisun_post(core_fn_t fn, void *arg)
{
    for (uint32_t i = 0; i < POST_RETRIES; i++) {
        if (core_post(fn, arg)) {
            return true;
        }
        osDelay(POST_RETRY_MS);
    }
    return false;
}

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

void net_wisun_configure(const net_wisun_config_t *config)
{
  s_cfg = *config;
  strncpy(s_network_name, s_cfg.default_network_name, SL_WISUN_NETWORK_NAME_SIZE);
  s_network_name[SL_WISUN_NETWORK_NAME_SIZE] = '\0';
}

static int port_init(net_link_cb_t link_cb, void *ctx)
{
  s_link_cb = link_cb;
  s_link_ctx = ctx;

  // Register Wi-SUN callbacks
  app_wisun_em_custom_callback_register(SL_WISUN_MSG_JOIN_STATE_IND_ID, join_state_cb);
  app_wisun_em_custom_callback_register(SL_WISUN_MSG_CONNECTION_LOST_IND_ID, connection_lost_cb);

  // Initiate connection to Wi-SUN network (custom connect with configurable network name)
  wisun_connect();
  return 0;
}

static net_link_state_t port_link_state(void)
{
  sl_wisun_join_state_t join_state;
  if (sl_wisun_get_join_state(&join_state) != SL_STATUS_OK) {
    return NET_LINK_DOWN;
  }
  switch (join_state) {
    case SL_WISUN_JOIN_STATE_OPERATIONAL:
      return NET_LINK_UP;
    case SL_WISUN_JOIN_STATE_CONFIGURE_ROUTING:
      return NET_LINK_ROUTING;
    case SL_WISUN_JOIN_STATE_DISCONNECTED:
    case SL_WISUN_JOIN_STATE_DISCONNECTING:
      return NET_LINK_DOWN;
    default:
      return NET_LINK_JOINING;
  }
}

// Registration waits for this (net_port.h). OPERATIONAL, or CONFIGURE_ROUTING
// (any of its RPL sub-states) once the node holds a global address and a
// primary parent. A relay can regress from OPERATIONAL to CONFIGURE_ROUTING
// without its radio faltering and stay there, relaying for its children with
// a global address and a parent; a registration gated on OPERATIONAL would be
// deferred indefinitely, and the gateway would show the node offline.
// OPERATIONAL remains the bar for "healthy" in `wisun` and for NET_LINK_UP;
// this is the bar for "reachable". A premature registration costs one
// datagram, and the next unconfirmed advertisement re-sends it.
static bool port_is_routable(void)
{
  sl_wisun_join_state_t join_state;
  if (sl_wisun_get_join_state(&join_state) != SL_STATUS_OK) {
    return false;
  }
  bool has_route = join_state != SL_WISUN_JOIN_STATE_OPERATIONAL && wisun_has_route();
  return net_policy_may_register((uint32_t)join_state, has_route);
}

static void port_get_eui64(uint8_t eui64[8])
{
  sl_wisun_mac_address_t mac;
  if (sl_wisun_get_mac_address(&mac) != SL_STATUS_OK) {
    memset(eui64, 0, 8);  // unreadable: all zeros, never stack garbage
    return;
  }
  memcpy(eui64, mac.address, 8);
}

void net_wisun_get_join_status(net_wisun_join_status_t *status)
{
  sl_wisun_join_state_t join_state = SL_WISUN_JOIN_STATE_DISCONNECTED;
  (void)sl_wisun_get_join_state(&join_state);
  uint32_t idle_ms = osKernelGetTickCount() - s_last_join_progress_ms;
  status->join_state = (uint32_t)join_state;
  status->operational = join_state == SL_WISUN_JOIN_STATE_OPERATIONAL;
  status->join_idle = idle_ms >= join_watchdog_compute_window_ms(s_watchdog_retry_count);
#if defined(NODESCALE_SECURE_BUILD)
  // A node with no credential waits for its enrolment: a restart would not help.
  status->join_idle = status->join_idle && !s_no_credential;
#endif
  status->attempt = s_watchdog_retry_count;
  status->fires_since_advertisement = s_watchdog_fires_since_contact;
}

void net_wisun_gateway_advertised(void)
{
  s_watchdog_fires_since_contact = 0;
}

static const char *join_state_name(sl_wisun_join_state_t state)
{
  switch (state) {
    case SL_WISUN_JOIN_STATE_DISCONNECTED:       return "Disconnected";
    case SL_WISUN_JOIN_STATE_SELECT_PAN:         return "Select PAN";
    case SL_WISUN_JOIN_STATE_AUTHENTICATE:       return "Authenticate";
    case SL_WISUN_JOIN_STATE_ACQUIRE_PAN_CONFIG: return "Acquire PAN Config";
    case SL_WISUN_JOIN_STATE_CONFIGURE_ROUTING:  return "Configure Routing";
    case SL_WISUN_JOIN_STATE_OPERATIONAL:        return "Operational";
    case SL_WISUN_JOIN_STATE_DISCONNECTING:      return "Disconnecting";
    case SL_WISUN_JOIN_STATE_PARENT_SELECT:      return "Parent Select";
    case SL_WISUN_JOIN_STATE_DHCP:               return "DHCP";
    case SL_WISUN_JOIN_STATE_EARO:               return "EARO";
    case SL_WISUN_JOIN_STATE_DAO:                return "DAO";
    default:                                     return "Unknown";
  }
}

void net_wisun_get_info(net_wisun_info_t *info)
{
  memset(info, 0, sizeof *info);
  sl_wisun_join_state_t join_state;
  if (sl_wisun_get_join_state(&join_state) == SL_STATUS_OK) {
    info->have_join_state = true;
    info->join_state = join_state_name(join_state);
  }
  sl_wisun_mac_address_t mac;
  if (sl_wisun_get_mac_address(&mac) == SL_STATUS_OK) {
    info->have_mac = true;
    memcpy(info->mac, mac.address, sizeof info->mac);
  }
  in6_addr_t addr;
  if (sl_wisun_get_ip_address(SL_WISUN_IP_ADDRESS_TYPE_GLOBAL, &addr) == SL_STATUS_OK) {
    info->have_global = true;
    memcpy(info->global, addr.address, 16);
  }
  if (sl_wisun_get_ip_address(SL_WISUN_IP_ADDRESS_TYPE_LINK_LOCAL, &addr) == SL_STATUS_OK) {
    info->have_link_local = true;
    memcpy(info->link_local, addr.address, 16);
  }
  if (sl_wisun_get_ip_address(SL_WISUN_IP_ADDRESS_TYPE_BORDER_ROUTER, &addr) == SL_STATUS_OK) {
    info->have_border_router = true;
    memcpy(info->border_router, addr.address, 16);
  }
  sl_wisun_network_info_t net;
  if (sl_wisun_get_network_info(&net) == SL_STATUS_OK) {
    info->have_network = true;
    info->pan_id = net.pan_id;
    info->hop_count = net.hop_count;
  }
}

const char *net_wisun_get_network_name(void)
{
  return s_network_name;
}

void net_wisun_set_network_name(const char *name)
{
  strncpy(s_network_name, name, SL_WISUN_NETWORK_NAME_SIZE);
  s_network_name[SL_WISUN_NETWORK_NAME_SIZE] = '\0';

  // Persist to NVM3
  size_t len = strlen(s_network_name) + 1;
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, s_cfg.nv_key_network_name, s_network_name, len);
  if (ec != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Failed to save network name to NVM3 (ec=%lu)\n", ec);
  }
}

// The stack's RSL encoding: 0 is -174 dBm, 0xFF unknown.
static int16_t rsl_dbm(uint8_t rsl)
{
  return rsl == 0xFF ? NET_WISUN_RSSI_NONE : (int16_t)((int16_t)rsl - 174);
}

size_t net_wisun_get_neighbors(net_wisun_neighbor_t *out, size_t max)
{
  sl_wisun_mac_address_t macs[NET_WISUN_MAX_NEIGHBORS];
  uint8_t count = 0;
  if (sl_wisun_get_neighbor_count(&count) != SL_STATUS_OK || count == 0) {
    return 0;
  }
  if (count > NET_WISUN_MAX_NEIGHBORS) {
    count = NET_WISUN_MAX_NEIGHBORS;
  }
  if (sl_wisun_get_neighbors(&count, macs) != SL_STATUS_OK) {
    return 0;
  }
  size_t n = 0;
  for (uint8_t i = 0; i < count && n < max; i++) {
    sl_wisun_neighbor_info_t info;
    if (sl_wisun_get_neighbor_info(&macs[i], &info) != SL_STATUS_OK) {
      continue;
    }
    net_wisun_neighbor_t *nb = &out[n++];
    memcpy(nb->mac, macs[i].address, sizeof nb->mac);
    nb->type = (uint8_t)info.type;
    nb->rpl_rank = info.rpl_rank;
    nb->etx = info.etx;
    nb->rsl_in_dbm = rsl_dbm(info.rsl_in);
    nb->rsl_out_dbm = rsl_dbm(info.rsl_out);
    nb->rssi_dbm = info.rssi;
    nb->lifetime_s = info.lifetime;
  }
  return n;
}

bool net_wisun_deny_mac(const uint8_t *mac)
{
  sl_status_t ret;
  if (mac == NULL) {
    ret = sl_wisun_allow_mac_address(&sl_wisun_broadcast_mac);
  } else {
    sl_wisun_mac_address_t addr;
    memcpy(addr.address, mac, sizeof addr.address);
    ret = sl_wisun_deny_mac_address(&addr);
  }
  return ret == SL_STATUS_OK;
}

int32_t net_wisun_parent_rssi(void)
{
  net_wisun_neighbor_t nbs[NET_WISUN_MAX_NEIGHBORS];
  size_t n = net_wisun_get_neighbors(nbs, NET_WISUN_MAX_NEIGHBORS);
  for (size_t i = 0; i < n; i++) {
    const net_wisun_neighbor_t *nb = &nbs[i];
    if (nb->type != NET_WISUN_NEIGHBOR_PRIMARY_PARENT) {
      continue;
    }
    if (nb->rsl_in_dbm != NET_WISUN_RSSI_NONE && nb->rsl_out_dbm != NET_WISUN_RSSI_NONE) {
      return (nb->rsl_in_dbm + nb->rsl_out_dbm) / 2;
    }
    if (nb->rsl_in_dbm != NET_WISUN_RSSI_NONE) {
      return nb->rsl_in_dbm;
    }
    if (nb->rsl_out_dbm != NET_WISUN_RSSI_NONE) {
      return nb->rsl_out_dbm;
    }
    return nb->rssi_dbm != 0 ? nb->rssi_dbm : NET_WISUN_RSSI_NONE;
  }
  return NET_WISUN_RSSI_NONE;
}

// -----------------------------------------------------------------------------
//                          Private Function Definitions
// -----------------------------------------------------------------------------

// Whether the node can carry unicast to the gateway right now: a global
// address (DHCP done) and a primary parent (a next hop). The gateway
// advertisement that prompts registration proves the downlink; this is the
// uplink half.
static bool wisun_has_route(void)
{
  static const in6_addr_t zero = { 0 };
  in6_addr_t addr;

  if (sl_wisun_get_ip_address(SL_WISUN_IP_ADDRESS_TYPE_GLOBAL, &addr) != SL_STATUS_OK
      || memcmp(&addr, &zero, sizeof(addr)) == 0) {
    return false;
  }
  if (sl_wisun_get_ip_address(SL_WISUN_IP_ADDRESS_TYPE_PRIMARY_PARENT, &addr) != SL_STATUS_OK
      || memcmp(&addr, &zero, sizeof(addr)) == 0) {
    return false;
  }
  return true;
}

#if !defined(NODESCALE_SECURE_BUILD)
/**
 * @brief Get the length of a PEM certificate string
 */
static uint16_t cert_strlen(const uint8_t *cert, uint16_t max_len)
{
  uint16_t n = 0;
  if (cert == NULL) return 0;
  for (n = 0; n < max_len && *cert; n++, cert++) ;
  return n;
}
#endif

// The PHY the node joins on, from the generated Wi-SUN config.
static void wisun_phy_config(sl_wisun_phy_config_t *phy)
{
  memset(phy, 0, sizeof *phy);
#if defined(WISUN_CONFIG_DEFAULT_PHY_FAN11)
  phy->type = SL_WISUN_PHY_CONFIG_FAN11;
  phy->config.fan11.reg_domain = WISUN_CONFIG_REGULATORY_DOMAIN;
  phy->config.fan11.chan_plan_id = WISUN_CONFIG_CHANNEL_PLAN_ID;
  phy->config.fan11.phy_mode_id = WISUN_CONFIG_PHY_MODE_ID;
#elif defined(WISUN_CONFIG_DEFAULT_PHY_FAN10)
  phy->type = SL_WISUN_PHY_CONFIG_FAN10;
  phy->config.fan10.reg_domain = WISUN_CONFIG_REGULATORY_DOMAIN;
  phy->config.fan10.op_class = WISUN_CONFIG_OPERATING_CLASS;
  phy->config.fan10.op_mode = WISUN_CONFIG_OPERATING_MODE;
#endif
}

void net_wisun_hold_for_rf_test(sl_wisun_phy_config_t *phy)
{
  if (!s_join_held) {
    s_join_held = true;
    if (s_join_watchdog_timer != NULL) {
      osTimerStop(s_join_watchdog_timer);
    }
    // Idempotent on a node that never joined (Thread, or no network).
    (void)sl_wisun_disconnect();
    app_log_level(APP_LOG_LEVEL_INFO, "RF test: off the mesh until a reboot\n");
  }
  wisun_phy_config(phy);
}

/**
 * @brief Custom Wi-SUN connect with configurable network name
 *
 * Replaces sl_wisun_app_core_network_connect() to allow runtime-configurable
 * network name (from NVM3) while keeping the same setup sequence.
 */
static void wisun_connect(void)
{
  sl_status_t ret;

  // Load network name from NVM3, fall back to the device's default
  strncpy(s_network_name, s_cfg.default_network_name, SL_WISUN_NETWORK_NAME_SIZE);
  s_network_name[SL_WISUN_NETWORK_NAME_SIZE] = '\0';
  uint32_t obj_type;
  size_t obj_len;
  Ecode_t ec = nvm3_getObjectInfo(nvm3_defaultHandle, s_cfg.nv_key_network_name, &obj_type, &obj_len);
  if (ec == ECODE_NVM3_OK && obj_len > 0 && obj_len <= SL_WISUN_NETWORK_NAME_SIZE + 1) {
    ec = nvm3_readData(nvm3_defaultHandle, s_cfg.nv_key_network_name, s_network_name, obj_len);
    if (ec != ECODE_NVM3_OK) {
      strncpy(s_network_name, s_cfg.default_network_name, SL_WISUN_NETWORK_NAME_SIZE);
    }
    s_network_name[SL_WISUN_NETWORK_NAME_SIZE] = '\0';
  }

  wisun_phy_config(&s_phy_config);

  // Set device type
  ret = sl_wisun_set_device_type(SL_WISUN_ROUTER);
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set device type: %lu]\n", ret);
    return;
  }

  // Set connection parameters (network size + broadcast retries)
  const sl_wisun_connection_params_t *conn_param =
      sl_wisun_get_conn_param_by_nw_size((sl_wisun_network_size_t)s_cfg.network_size);
  if (conn_param != NULL) {
    sl_wisun_connection_params_t params;
    memcpy(&params, conn_param, sizeof(params));
#if defined(WISUN_CONFIG_BROADCAST_RETRIES)
    params.mpl.trickle_expirations = WISUN_CONFIG_BROADCAST_RETRIES;
#endif
    // Faster rejoin: shrink the node's own RPL join delays
    params.rpl.dis_max_delay_first_s = 2;
    params.rpl.init_parent_selection_s = 1;
    ret = sl_wisun_set_connection_parameters(&params);
    if (ret != SL_STATUS_OK) {
      printf("[Failed: unable to set connection parameters: %lu]\n", ret);
    }
  }

  // Compute join watchdog timeout and progress window base from connection params
  if (conn_param != NULL) {
    s_join_watchdog_timeout_ms = (uint32_t)conn_param->misc.pan_timeout_m * 60UL * 1000UL / 3;

    // Longest legitimate quiet stretch in one join state: a full PA/PC trickle
    // imax (the BR may stay silent that long), plus margin.
    uint32_t imax_s = conn_param->discovery.trickle_pa.imax_s;
    if (conn_param->configuration.trickle_pc.imax_s > imax_s) {
      imax_s = conn_param->configuration.trickle_pc.imax_s;
    }
    uint32_t base_ms = imax_s * 1000UL + JOIN_WATCHDOG_WIN_MARGIN_MS;
    if (base_ms < JOIN_WATCHDOG_WIN_BASE_MS) base_ms = JOIN_WATCHDOG_WIN_BASE_MS;
    if (base_ms > s_join_watchdog_timeout_ms) base_ms = s_join_watchdog_timeout_ms;
    s_join_watchdog_win_base_ms = base_ms;
  }

  // Create watchdog timer (once) and start it
  if (s_join_watchdog_timer == NULL) {
    osTimerAttr_t attr = { .name = "JoinWD" };
    s_join_watchdog_timer = osTimerNew(join_watchdog_timer_cb, osTimerOnce, NULL, &attr);
  }
  s_watchdog_retry_count = 0;
  join_watchdog_arm();

  // TX power: the stack takes it only before a connection starts.
  ret = sl_wisun_set_tx_power_ddbm((int16_t)(s_cfg.tx_power_dbm * 10));
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set TX power: %lu]\n", ret);
  }

  // Set allowed channel mask
#if defined(WISUN_CONFIG_ALLOWED_CHANNELS)
  ret = sl_wisun_set_channel_mask(&wisun_config_allowed_channels_mask);
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set allowed channels: %lu]\n", ret);
  }
#endif

#if defined(NODESCALE_SECURE_BUILD)
  // Security: the credential this node was enrolled with. With none it stays
  // off the mesh, and says so once (net_wisun_cred.c).
  s_no_credential = !net_wisun_cred_install();
  if (s_no_credential) {
    osTimerStop(s_join_watchdog_timer);
    return;
  }
#else
  // Security: trusted CA certificate
  ret = sl_wisun_set_trusted_certificate(
      SL_WISUN_CERTIFICATE_OPTION_IS_REF,
      cert_strlen(WISUN_CREDS_CA, 2048) + 1,
      WISUN_CREDS_CA);
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set trusted certificate: %lu]\n", ret);
    return;
  }

  // Security: device certificate
  ret = sl_wisun_set_device_certificate(
      SL_WISUN_CERTIFICATE_OPTION_IS_REF | SL_WISUN_CERTIFICATE_OPTION_HAS_KEY,
      cert_strlen(WISUN_CREDS_DEVICE_CERT, 2048) + 1,
      WISUN_CREDS_DEVICE_CERT);
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set device certificate: %lu]\n", ret);
    return;
  }

  // Security: device private key
  ret = sl_wisun_set_device_private_key(
      SL_WISUN_PRIVATE_KEY_OPTION_IS_REF,
      cert_strlen(WISUN_CREDS_DEVICE_KEY, 2048) + 1,
      WISUN_CREDS_DEVICE_KEY);
  if (ret != SL_STATUS_OK) {
    printf("[Failed: unable to set device private key: %lu]\n", ret);
    return;
  }
#endif

  wisun_join_network("Connect");
}

// The one join path -- first connect, connection loss, watchdog reconnect. The
// watchdog is armed whichever way sl_wisun_join goes: on success it times the
// new attempt; on failure it IS the retry, because a rejected join emits no
// join-state event that could arm anything else. Called from the application
// task only: wisun_connect, connection_lost_handle and join_watchdog_reconnect.
static void wisun_join_network(const char *who)
{
  if (JOIN_HELD()) {
    return;  // the RF test owns the radio until a reboot, or no credential
  }
  sl_status_t ret = sl_wisun_join((const uint8_t *)s_network_name, &s_phy_config);
  if (ret == SL_STATUS_OK) {
    app_log_level(APP_LOG_LEVEL_INFO, "%s: joining \"%s\"\n", who, s_network_name);
  } else {
    core_log(APP_LOG_LEVEL_ERROR, "%s: join failed: %lu (join watchdog will retry)\n",
                  who, (unsigned long)ret);
  }
  join_watchdog_arm();
}

/**
 * @brief Connection lost - reconnect with our configured network name
 *
 * NOTE: The event manager dispatches CONNECTION_LOST to the SDK's built-in
 * sl_wisun_connection_lost_event_hnd() (from sl_wisun_app_core.c) BEFORE our
 * callback, which posts this. Since we bypass sl_wisun_app_core_network_connect(),
 * the SDK's internal _setting struct is zeroed, so its sl_wisun_join() call fails
 * harmlessly. Our call here then succeeds with the correct NVM-backed name.
 * If this dual-call ever causes issues, consider removing the sl_wisun_app_core
 * component entirely.
 */
static void connection_lost_handle(void *arg)
{
  (void)arg;
  // Sockets do not survive a reconnect; the link-up that follows is reported
  // as a rejoin so their owners rebuild them.
  s_rejoin_pending = true;
  // The node is off the mesh until the rejoin completes: report the link
  // down, which also clears the node's registration with the gateway — a
  // confirmation from before the loss is no longer a fact.
  link_report(NET_LINK_DOWN, false);
  wisun_join_network("Connection lost");
}

// Wi-SUN event task: hand the loss to the application task.
static void connection_lost_cb(sl_wisun_evt_t *evt)
{
  (void)evt;
  if (!net_wisun_post(connection_lost_handle, NULL)) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Event queue full, connection loss not handled\n");
  }
}

// Timer callback runs in RTOS timer-service context — bounce to the
// application task so all Wi-SUN API calls happen in a single thread.
static void join_watchdog_timer_cb(void *arg)
{
    (void)arg;
    core_post(join_watchdog_fired, NULL);
}

// Returns the no-progress watchdog window for a given retry count.
// Starts at the params-derived s_join_watchdog_win_base_ms, doubles each
// retry, and is clamped to s_join_watchdog_timeout_ms (the pan_timeout-derived
// ceiling).
static uint32_t join_watchdog_compute_window_ms(uint32_t retry_count)
{
    uint32_t shift = (retry_count > JOIN_WATCHDOG_WIN_SHIFT_CAP) ? JOIN_WATCHDOG_WIN_SHIFT_CAP : retry_count;
    uint64_t window = (uint64_t)s_join_watchdog_win_base_ms << shift;
    if (window > s_join_watchdog_timeout_ms) window = s_join_watchdog_timeout_ms;
    return (uint32_t)window;
}

// Returns a delay in [base*0.75, base*1.25], capped at JOIN_BACKOFF_MAX_MS.
// Uses osKernelGetTickCount() as the jitter source -- quality doesn't matter,
// we just want neighboring nodes to desync.
static uint32_t join_watchdog_compute_backoff_ms(uint32_t attempt)
{
    uint32_t shift = (attempt == 0U) ? 0U : (attempt - 1U);
    if (shift > JOIN_BACKOFF_SHIFT_CAP) shift = JOIN_BACKOFF_SHIFT_CAP;
    uint32_t base = (uint32_t)JOIN_BACKOFF_BASE_MS << shift;
    if (base > JOIN_BACKOFF_MAX_MS) base = JOIN_BACKOFF_MAX_MS;
    uint32_t quarter = base / 4U;
    uint32_t half = quarter * 2U;
    uint32_t r = (uint32_t)osKernelGetTickCount();
    uint32_t jitter = (half == 0U) ? 0U : (r % (half + 1U));   // [0, half]
    return (base - quarter) + jitter;                          // [base*0.75, base*1.25]
}

// (Re)arm the no-progress watchdog for the current retry_count's window and
// stamp the progress time. Called on connect, on every rejoin, and on every
// change of major join state -- the points where real progress (or a fresh
// attempt) resets the no-progress clock.
static void join_watchdog_arm(void)
{
    if (s_join_watchdog_timer == NULL || JOIN_HELD()) {
        return;
    }
    s_last_join_progress_ms = osKernelGetTickCount();
    osTimerStart(s_join_watchdog_timer, join_watchdog_compute_window_ms(s_watchdog_retry_count));
}

// Runs in the application task. Forces a disconnect and posts
// join_watchdog_reconnect after the backoff; the reconnect re-arms the
// watchdog. The DISCONNECTED event the disconnect produces also arms it
// (join_state_handle), which is harmless -- its window is longer than any backoff,
// so the reconnect always re-arms first. If the stack is already disconnected
// (a rejected rejoin brought us here) the disconnect is a no-op and the
// reconnect is the retry. Never gives up: exponential backoff with jitter,
// capped at JOIN_BACKOFF_MAX_MS.
static void join_watchdog_fired(void *arg)
{
    (void)arg;
    if (JOIN_HELD()) {
        return;  // a timer that fired as the RF test took the radio
    }
    // The window that just expired was sized from the *current* retry_count
    // (pre-increment) -- capture it before bumping the counter.
    uint32_t window_ms = join_watchdog_compute_window_ms(s_watchdog_retry_count);

    // Real idle time since the last (re)arm. A forward join-state event can be
    // handled between the timer firing and this handler running; in that case
    // join_state_handle restarted the timer, so the progress is real and we must not
    // disconnect. Re-arm for whatever remains and bail.
    uint32_t idle_ms = osKernelGetTickCount() - s_last_join_progress_ms;
    if (idle_ms < window_ms) {
        osTimerStart(s_join_watchdog_timer, window_ms - idle_ms);
        return;
    }

    // No major-state change all window -- but has the gateway been talking to
    // us? An inbound request inside the window means our registration reached
    // it and unicast works both ways: a routable CONFIGURE_ROUTING relay is
    // carrying traffic, not stuck, and kicking it would drop its children every
    // window. Hold, and watch another.
    if (s_cfg.gateway_request_age_ms != NULL) {
        uint32_t request_age = s_cfg.gateway_request_age_ms();
        if (net_policy_watchdog_hold(window_ms, request_age)) {
            app_log_level(APP_LOG_LEVEL_INFO,
                "Join watchdog: no state progress for %lu s, but the gateway polled us %lu s ago "
                "- holding, next window %lu s\n",
                (unsigned long)(idle_ms / 1000U), (unsigned long)(request_age / 1000U),
                (unsigned long)(window_ms / 1000U));
            join_watchdog_arm();
            return;
        }
    }

    // Saturate the counter at SHIFT_CAP + 1 so it doesn't grow without bound
    // over a multi-day outage. Backoff is already clamped by JOIN_BACKOFF_MAX_MS,
    // and the counter is reset on OPERATIONAL.
    if (s_watchdog_retry_count < (JOIN_BACKOFF_SHIFT_CAP + 1U)) {
        s_watchdog_retry_count++;
    }
    s_watchdog_fires_since_contact++;
    uint32_t delay_ms = join_watchdog_compute_backoff_ms(s_watchdog_retry_count);
    core_log(APP_LOG_LEVEL_WARNING,
        "Join watchdog: no state progress for %lu s (window %lu s), forcing "
        "disconnect (attempt %lu, reconnect in %lu ms, %lu fires since contact)\n",
        (unsigned long)(idle_ms / 1000U),
        (unsigned long)(window_ms / 1000U),
        (unsigned long)s_watchdog_retry_count,
        (unsigned long)delay_ms,
        (unsigned long)s_watchdog_fires_since_contact);
    sl_wisun_disconnect();
    // Schedule reconnect directly instead of relying on DISCONNECTED callback
    // (the callback may never fire if the stack is already disconnected).
    core_post_delayed(join_watchdog_reconnect, NULL, delay_ms);
}

// Runs in the application task. Re-joins, which restarts the watchdog timer for
// the next attempt whether or not the stack accepts the join.
static void join_watchdog_reconnect(void *arg)
{
    (void)arg;
    wisun_join_network("Join watchdog");
}

// Application task: one join-state event, in the order the stack sent them.
static void join_state_handle(void *arg)
{
    sl_wisun_join_state_t join_state = (sl_wisun_join_state_t)(uintptr_t)arg;
    switch (join_state) {
      case SL_WISUN_JOIN_STATE_DISCONNECTED:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: DISCONNECTED\n");
        // Sockets won't survive the rejoin; report the next OPERATIONAL as a
        // rejoin. This covers the watchdog-forced disconnect path, which
        // produces DISCONNECTED without a CONNECTION_LOST event.
        s_rejoin_pending = true;
        link_report(NET_LINK_DOWN, false);
        break;
      case SL_WISUN_JOIN_STATE_SELECT_PAN:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: SELECT_PAN\n");
        break;
      case SL_WISUN_JOIN_STATE_AUTHENTICATE:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: AUTHENTICATE\n");
        break;
      case SL_WISUN_JOIN_STATE_ACQUIRE_PAN_CONFIG:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: ACQUIRE_PAN_CONFIG\n");
        break;
      case SL_WISUN_JOIN_STATE_CONFIGURE_ROUTING:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: CONFIGURE_ROUTING\n");
        link_report(NET_LINK_ROUTING, false);
        break;
      case SL_WISUN_JOIN_STATE_OPERATIONAL:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: OPERATIONAL\n");
        // A reconnect makes this a rejoin, so socket owners rebuild. The
        // boot-time join (no prior disconnect) leaves sockets untouched.
        link_report(NET_LINK_UP, s_rejoin_pending);
        s_rejoin_pending = false;
        break;
      case SL_WISUN_JOIN_STATE_PARENT_SELECT:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: PARENT_SELECT\n");
        break;
      case SL_WISUN_JOIN_STATE_DHCP:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: DHCP\n");
        break;
      case SL_WISUN_JOIN_STATE_EARO:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: EARO\n");
        break;
      case SL_WISUN_JOIN_STATE_DAO:
        app_log_level(APP_LOG_LEVEL_INFO, "=>Wi-SUN Join State: DAO\n");
        break;
      default:
        break;
    }

    // Join state watchdog: progress is a change of MAJOR state (see the policy
    // header for the rules and the reasons behind them).
    if (s_join_watchdog_timer != NULL) {
        switch (net_policy_watchdog_action(s_major_state, (uint32_t)join_state)) {
          case NET_WD_STOP:
            osTimerStop(s_join_watchdog_timer);
            s_watchdog_retry_count = 0;
            break;
          case NET_WD_ARM:
            join_watchdog_arm();
            break;
          case NET_WD_KEEP:
            break;
        }
    }
    s_major_state = net_policy_major_state((uint32_t)join_state);
}

// Wi-SUN event task: hand the state to the application task.
static void join_state_cb(sl_wisun_evt_t *evt)
{
    uint32_t state = evt->evt.join_state.join_state;
    if (!net_wisun_post(join_state_handle, (void *)(uintptr_t)state)) {
        core_log(APP_LOG_LEVEL_ERROR, "ERROR: Event queue full, join state %lu lost\n",
                      (unsigned long)state);
    }
}

#if defined(NODESCALE_SECURE_BUILD)
// A credential change (`cred apply`, `cred wipe`). The stack takes a
// credential only while disconnected, so: disconnect, wait for it to land,
// install what is stored now, and join if that is a credential. The join
// watchdog stands down meanwhile; the join re-arms it. A disconnect that never
// lands restarts the node, whose start installs the change. One loop runs at
// a time: a change while it runs restarts its count, and its install reads
// whatever is stored by then.
#define CRED_POLL_MS  500U
#define CRED_TRIES    20U
static uint32_t s_cred_tries;
static bool s_cred_rejoining;

static void cred_rejoin(void *arg)
{
  (void)arg;
  sl_wisun_join_state_t state = SL_WISUN_JOIN_STATE_DISCONNECTED;
  (void)sl_wisun_get_join_state(&state);
  if (state != SL_WISUN_JOIN_STATE_DISCONNECTED) {
    if (++s_cred_tries >= CRED_TRIES) {
      core_log(APP_LOG_LEVEL_ERROR, "cred: the disconnect never landed (join state %lu); restarting\n",
               (unsigned long)state);
      reset_reboot("cred: a new credential");
    }
    if (state != SL_WISUN_JOIN_STATE_DISCONNECTING) {
      (void)sl_wisun_disconnect();
    }
    core_post_delayed(cred_rejoin, NULL, CRED_POLL_MS);
    return;
  }
  s_cred_rejoining = false;
  s_no_credential = !net_wisun_cred_install();
  if (s_no_credential) {
    osTimerStop(s_join_watchdog_timer);
    return;
  }
  s_watchdog_retry_count = 0;
  wisun_join_network("Credential");
}

void net_wisun_cred_rejoin(void)
{
  if (s_link_cb == NULL || s_join_held) {
    return;  // not on Wi-SUN this boot, or the RF test's until a reboot: a start installs it
  }
  s_cred_tries = 0;
  s_no_credential = true;  // no join, no watchdog, until the install
  osTimerStop(s_join_watchdog_timer);
  (void)sl_wisun_disconnect();
  if (!s_cred_rejoining) {
    s_cred_rejoining = true;
    core_post_delayed(cred_rejoin, NULL, CRED_POLL_MS);
  }
}
#endif

const net_port_ops_t net_wisun_port = {
  .name = "wisun",
  .init = port_init,
  .link_state = port_link_state,
  .is_routable = port_is_routable,
  .get_eui64 = port_get_eui64,
  .udp_open = net_wisun_udp_open,
  .udp_reopen = net_wisun_udp_reopen,
  .udp_close = net_wisun_udp_close,
  .udp_sendto = net_wisun_udp_sendto,
};
