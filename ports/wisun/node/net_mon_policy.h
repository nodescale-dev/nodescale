// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Pure decision rules behind net_mon's join watchdog, rejoin escalation and
// registration gate.
//
// Nothing here touches the SDK, the RTOS or any state: every function is a
// total function of its arguments, so tests/test_net_mon_policy.c compiles
// this header on the host with no stubs. The Wi-SUN adapter (net_wisun.c) owns
// the join watchdog's state, timers and SDK calls and applies the watchdog and
// registration rules; it pins the join-state constants below to the SDK's
// sl_wisun_join_state_t with _Static_assert so the two cannot drift. The
// node's net_mon module applies the escalation rules.
#ifndef NET_MON_POLICY_H
#define NET_MON_POLICY_H

#include <stdbool.h>
#include <stdint.h>

// sl_wisun_join_state_t, by value. PARENT_SELECT..DAO are sub-states of
// CONFIGURE_ROUTING that the stack numbers ABOVE OPERATIONAL, so no ordering
// comparison against these is meaningful — fold to a major state first.
#define NET_JOIN_DISCONNECTED       0U
#define NET_JOIN_SELECT_PAN         1U
#define NET_JOIN_AUTHENTICATE       2U
#define NET_JOIN_ACQUIRE_PAN_CONFIG 3U
#define NET_JOIN_CONFIGURE_ROUTING  4U
#define NET_JOIN_OPERATIONAL        5U
#define NET_JOIN_DISCONNECTING      6U
#define NET_JOIN_PARENT_SELECT      41U
#define NET_JOIN_DHCP               42U
#define NET_JOIN_EARO               43U
#define NET_JOIN_DAO                44U

// Rejoin escalation: out of gateway contact this long while not
// OPERATIONAL and with the join idle, the node resets itself. The join
// watchdog's longest cycle is a 20 min window plus a 5 min (+25 %) backoff, so
// 3 h is seven or eight of its own attempts before the reset takes over.
// "Contact" is the more recent of an advertisement and an inbound request: a
// node the gateway is polling is in contact whatever its join state says.
//
// Every node's contact clock is stamped by the same gateway, so after a border
// router outage the whole fleet crosses the threshold within seconds of each
// other; a per-node offset of up to REJOIN_ESCALATE_JITTER_MAX_S, derived from
// the MAC so it is stable across boots, spreads the resets over half an hour
// instead of one rejoin storm.
#define REJOIN_ESCALATE_AFTER_S      (3U * 60U * 60U)
#define REJOIN_ESCALATE_JITTER_MAX_S (30U * 60U)

typedef enum {
  NET_WD_KEEP,   // leave the timer as it is — activity, not progress
  NET_WD_STOP,   // joined: stop the timer, reset the retry count
  NET_WD_ARM,    // (re)start the no-progress window
} net_wd_action_t;

// The major join state: the RPL sub-states fold into CONFIGURE_ROUTING;
// everything else is its own major state.
static inline uint32_t net_policy_major_state(uint32_t join_state)
{
  return (join_state >= NET_JOIN_PARENT_SELECT && join_state <= NET_JOIN_DAO)
             ? NET_JOIN_CONFIGURE_ROUTING
             : join_state;
}

// What the join watchdog does on a join-state event, given the major state it
// last saw. Progress is a change of MAJOR state: sub-state churn inside
// CONFIGURE_ROUTING re-arms nothing, so a node that never leaves it is kicked
// after one window. DISCONNECTED arms like any other state: it is the
// one state no further event will ever leave on its own. DISCONNECTING is the
// half-step before DISCONNECTED and keeps whatever is running.
static inline net_wd_action_t net_policy_watchdog_action(uint32_t prev_major, uint32_t join_state)
{
  uint32_t major = net_policy_major_state(join_state);
  if (major == NET_JOIN_OPERATIONAL) {
    return NET_WD_STOP;
  }
  if (major == NET_JOIN_DISCONNECTING) {
    return NET_WD_KEEP;
  }
  return (major != prev_major) ? NET_WD_ARM : NET_WD_KEEP;
}

// This node's escalation threshold: the base plus a MAC-derived offset in
// [0, REJOIN_ESCALATE_JITTER_MAX_S].
static inline uint32_t net_policy_escalate_after_s(uint32_t node_seed)
{
  return REJOIN_ESCALATE_AFTER_S + node_seed % (REJOIN_ESCALATE_JITTER_MAX_S + 1U);
}

// Whether to reset the node: no gateway contact for this node's threshold, not
// OPERATIONAL, and the join idle — no watchdog (re)arm for at least one window,
// so a join that is still moving through its states (the fleet re-joining
// after a border router outage, with deep nodes waiting on their parents) is
// never reset seconds from success. The watchdog's own fire count is
// deliberately NOT a condition — a watchdog that has stopped firing is the
// failure this exists to cover, and a signal the failure suppresses cannot
// gate the recovery; the idle test reads the other way, a stale progress
// stamp is what a dead watchdog leaves behind. The OPERATIONAL exemption keeps
// a node whose mesh is fine but whose gateway is silent (advertiser down,
// socket being rebuilt) from rebooting for it, and keeps a node that has just
// rejoined from being reset in the seconds before its first advertisement.
static inline bool net_policy_should_escalate(uint32_t contact_age_s, uint32_t escalate_after_s,
                                              bool operational, bool join_idle)
{
  return !operational && join_idle && contact_age_s >= escalate_after_s;
}

// Whether the join watchdog, its window having expired with no major-state
// change, should hold its kick and re-arm instead: an inbound request from the
// gateway inside the window is stronger evidence of a working uplink than any
// join-state event, because the gateway only unicasts to a node whose
// registration reached it. A node that registered from CONFIGURE_ROUTING
// (net_policy_may_register) and that the gateway is polling (a relay can do
// so for its children) is carrying traffic, not stuck. An advertisement
// is not enough: it is multicast a node can hear with no uplink at all, and
// holding on it would re-create the hang of a node stuck in CONFIGURE_ROUTING. The kick stays for the genuinely stuck case — a whole window with
// no state change and nothing from the gateway.
static inline bool net_policy_watchdog_hold(uint32_t window_ms, uint32_t request_age_ms)
{
  return request_age_ms < window_ms;
}

typedef enum {
  NET_WD_WAIT,        // the state moved since the timer was set: wait out the rest of the window
  NET_WD_UP,          // the node is up: act on that, and never disconnect
  NET_WD_HOLD,        // the gateway is talking to it: watch another window
  NET_WD_DISCONNECT,  // stuck: disconnect and join again
} net_wd_expiry_t;

// What the join watchdog does when its timer has expired: @p idle_ms since the
// last progress, @p join_state as the stack gives it now, and not as last
// handled, since the event that says the node is up may still be on its way, or
// lost to a full queue in the SDK. @p request_age_ms: the gateway's last
// request, UINT32_MAX for none.
static inline net_wd_expiry_t net_policy_watchdog_expiry(uint32_t idle_ms, uint32_t window_ms, uint32_t join_state,
                                                         uint32_t request_age_ms)
{
  if (idle_ms < window_ms) {
    return NET_WD_WAIT;
  }
  if (net_policy_major_state(join_state) == NET_JOIN_OPERATIONAL) {
    return NET_WD_UP;
  }
  return net_policy_watchdog_hold(window_ms, request_age_ms) ? NET_WD_HOLD : NET_WD_DISCONNECT;
}

// Whether registration may be sent: from
// OPERATIONAL always; from CONFIGURE_ROUTING (or its sub-states) once the node
// holds a global address and a parent, i.e. is routable. Registration is a
// UDP datagram the gateway answers with a poll, so a premature one costs one
// datagram and is re-sent on the next unconfirmed advertisement.
static inline bool net_policy_may_register(uint32_t join_state, bool routable)
{
  uint32_t major = net_policy_major_state(join_state);
  if (major == NET_JOIN_OPERATIONAL) {
    return true;
  }
  return major == NET_JOIN_CONFIGURE_ROUTING && routable;
}

#endif  // NET_MON_POLICY_H
