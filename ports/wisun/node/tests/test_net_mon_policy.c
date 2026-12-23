// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Host unit test for net_mon_policy.h — the pure decision rules behind the
// join watchdog, the rejoin escalation and the registration gate.
//
//   make -C ports/wisun/node/tests          (or: cc -std=c11 -Wall -Wextra
//   -Werror test_net_mon_policy.c && ./a.out)
//
// Table-driven: each row is one case or one boundary, named so a failure
// reads as a sentence. No stubs — the header has no dependencies.
#include <stdio.h>
#include <string.h>

#include "../net_mon_policy.h"  // by path: no -I, so no device header can shadow a system one

static int g_failed = 0;
static int g_ran = 0;

#define CHECK(cond, name)                                        \
  do {                                                           \
    g_ran++;                                                     \
    if (!(cond)) {                                               \
      g_failed++;                                                \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (name));    \
    }                                                            \
  } while (0)

// --- major state ------------------------------------------------------------

static void test_major_state(void)
{
  static const struct { uint32_t state; uint32_t major; const char *name; } rows[] = {
    { NET_JOIN_DISCONNECTED,       NET_JOIN_DISCONNECTED,       "DISCONNECTED is its own major state" },
    { NET_JOIN_SELECT_PAN,         NET_JOIN_SELECT_PAN,         "SELECT_PAN is its own major state" },
    { NET_JOIN_AUTHENTICATE,       NET_JOIN_AUTHENTICATE,       "AUTHENTICATE is its own major state" },
    { NET_JOIN_ACQUIRE_PAN_CONFIG, NET_JOIN_ACQUIRE_PAN_CONFIG, "ACQUIRE_PAN_CONFIG is its own major state" },
    { NET_JOIN_CONFIGURE_ROUTING,  NET_JOIN_CONFIGURE_ROUTING,  "CONFIGURE_ROUTING is its own major state" },
    { NET_JOIN_OPERATIONAL,        NET_JOIN_OPERATIONAL,        "OPERATIONAL is its own major state" },
    { NET_JOIN_DISCONNECTING,      NET_JOIN_DISCONNECTING,      "DISCONNECTING is its own major state" },
    { NET_JOIN_PARENT_SELECT,      NET_JOIN_CONFIGURE_ROUTING,  "PARENT_SELECT folds into CONFIGURE_ROUTING" },
    { NET_JOIN_DHCP,               NET_JOIN_CONFIGURE_ROUTING,  "DHCP folds into CONFIGURE_ROUTING" },
    { NET_JOIN_EARO,               NET_JOIN_CONFIGURE_ROUTING,  "EARO folds into CONFIGURE_ROUTING" },
    { NET_JOIN_DAO,                NET_JOIN_CONFIGURE_ROUTING,  "DAO folds into CONFIGURE_ROUTING" },
    { 40U,                         40U,                         "an unknown value below the sub-state range passes through" },
    { 45U,                         45U,                         "an unknown value above the sub-state range passes through" },
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    CHECK(net_policy_major_state(rows[i].state) == rows[i].major, rows[i].name);
  }
  // The trap: the sub-states are numerically ABOVE OPERATIONAL.
  CHECK(NET_JOIN_PARENT_SELECT > NET_JOIN_OPERATIONAL, "sub-states sit above OPERATIONAL, so >= is meaningless");
}

// --- watchdog action ----------------------------------------------------------

static void test_watchdog_action(void)
{
  static const struct { uint32_t prev_major; uint32_t state; net_wd_action_t want; const char *name; } rows[] = {
    // Ordinary forward join: every major step re-arms.
    { NET_JOIN_DISCONNECTED,      NET_JOIN_SELECT_PAN,         NET_WD_ARM,  "DISCONNECTED -> SELECT_PAN arms" },
    { NET_JOIN_SELECT_PAN,        NET_JOIN_AUTHENTICATE,       NET_WD_ARM,  "SELECT_PAN -> AUTHENTICATE arms" },
    { NET_JOIN_AUTHENTICATE,      NET_JOIN_ACQUIRE_PAN_CONFIG, NET_WD_ARM,  "AUTHENTICATE -> ACQUIRE_PAN_CONFIG arms" },
    { NET_JOIN_ACQUIRE_PAN_CONFIG, NET_JOIN_CONFIGURE_ROUTING, NET_WD_ARM,  "ACQUIRE_PAN_CONFIG -> CONFIGURE_ROUTING arms" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_OPERATIONAL,        NET_WD_STOP, "reaching OPERATIONAL stops" },
    { NET_JOIN_OPERATIONAL,       NET_JOIN_OPERATIONAL,        NET_WD_STOP, "a repeated OPERATIONAL still stops" },

    // DISCONNECTED arms, from wherever it was entered.
    { NET_JOIN_OPERATIONAL,       NET_JOIN_DISCONNECTED,       NET_WD_ARM,  "OPERATIONAL -> DISCONNECTED arms" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_DISCONNECTED,       NET_WD_ARM,  "CONFIGURE_ROUTING -> DISCONNECTED arms" },
    { NET_JOIN_AUTHENTICATE,      NET_JOIN_DISCONNECTED,       NET_WD_ARM,  "AUTHENTICATE -> DISCONNECTED arms" },
    { NET_JOIN_DISCONNECTING,     NET_JOIN_DISCONNECTED,       NET_WD_ARM,  "DISCONNECTING -> DISCONNECTED arms" },
    { NET_JOIN_DISCONNECTED,      NET_JOIN_DISCONNECTED,       NET_WD_KEEP, "a repeated DISCONNECTED does not push the deadline out" },

    // DISCONNECTING is the half-step; it neither arms nor stops.
    { NET_JOIN_OPERATIONAL,       NET_JOIN_DISCONNECTING,      NET_WD_KEEP, "OPERATIONAL -> DISCONNECTING keeps" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_DISCONNECTING,      NET_WD_KEEP, "CONFIGURE_ROUTING -> DISCONNECTING keeps" },

    // RPL sub-state churn inside CONFIGURE_ROUTING is activity, not progress.
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_PARENT_SELECT,      NET_WD_KEEP, "CONFIGURE_ROUTING -> PARENT_SELECT keeps" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_DHCP,               NET_WD_KEEP, "CONFIGURE_ROUTING -> DHCP keeps" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_EARO,               NET_WD_KEEP, "CONFIGURE_ROUTING -> EARO keeps" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_DAO,                NET_WD_KEEP, "CONFIGURE_ROUTING -> DAO keeps" },
    { NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_CONFIGURE_ROUTING,  NET_WD_KEEP, "CONFIGURE_ROUTING -> CONFIGURE_ROUTING keeps" },
    // ...but arriving in CONFIGURE_ROUTING by a sub-state event IS progress.
    { NET_JOIN_ACQUIRE_PAN_CONFIG, NET_JOIN_PARENT_SELECT,     NET_WD_ARM,  "ACQUIRE_PAN_CONFIG -> PARENT_SELECT arms (entering the major state)" },

    // A relay's regression: OPERATIONAL back to CONFIGURE_ROUTING must be watched.
    { NET_JOIN_OPERATIONAL,       NET_JOIN_CONFIGURE_ROUTING,  NET_WD_ARM,  "OPERATIONAL -> CONFIGURE_ROUTING arms (a relay that regressed)" },
    { NET_JOIN_OPERATIONAL,       NET_JOIN_DAO,                NET_WD_ARM,  "OPERATIONAL -> DAO arms (the regressed relay, via a sub-state)" },
    // A backward major step is still a change, so it is still watched.
    { NET_JOIN_AUTHENTICATE,      NET_JOIN_SELECT_PAN,         NET_WD_ARM,  "AUTHENTICATE -> SELECT_PAN arms (a step back is a change)" },
    { NET_JOIN_SELECT_PAN,        NET_JOIN_SELECT_PAN,         NET_WD_KEEP, "SELECT_PAN -> SELECT_PAN keeps" },
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    CHECK(net_policy_watchdog_action(rows[i].prev_major, rows[i].state) == rows[i].want, rows[i].name);
  }
}

// Walk a relay's life through the policy: a join, a regression, then
// sub-state churn forever. The invariant is that the timer is running
// (armed and never stopped) from the regression onward — so it fires.
static void test_watchdog_relay_walk(void)
{
  static const uint32_t events[] = {
    NET_JOIN_SELECT_PAN, NET_JOIN_AUTHENTICATE, NET_JOIN_ACQUIRE_PAN_CONFIG,
    NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_PARENT_SELECT, NET_JOIN_DHCP, NET_JOIN_EARO, NET_JOIN_DAO,
    NET_JOIN_OPERATIONAL,
    // regression, then churn
    NET_JOIN_CONFIGURE_ROUTING, NET_JOIN_PARENT_SELECT, NET_JOIN_DHCP, NET_JOIN_PARENT_SELECT,
    NET_JOIN_DAO, NET_JOIN_EARO, NET_JOIN_DAO, NET_JOIN_PARENT_SELECT,
  };
  uint32_t prev = NET_JOIN_DISCONNECTED;
  bool armed = true;  // armed at connect
  int arms_after_regression = 0;
  for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
    net_wd_action_t a = net_policy_watchdog_action(prev, events[i]);
    if (a == NET_WD_STOP) armed = false;
    if (a == NET_WD_ARM) { armed = true; if (i > 9) arms_after_regression++; }
    prev = net_policy_major_state(events[i]);
  }
  CHECK(armed, "relay walk: the watchdog is armed after the regression");
  CHECK(arms_after_regression == 0, "relay walk: churn after the regression never re-arms, so one window bounds it");
}

// A node that disconnects: OPERATIONAL, then DISCONNECTED, then silence.
static void test_watchdog_disconnect_walk(void)
{
  uint32_t prev = NET_JOIN_OPERATIONAL;
  CHECK(net_policy_watchdog_action(prev, NET_JOIN_DISCONNECTED) == NET_WD_ARM,
        "Disconnect walk: the DISCONNECTED that once stopped the watchdog now arms it");
}

// --- escalation ---------------------------------------------------------------

static void test_should_escalate(void)
{
  const uint32_t T = REJOIN_ESCALATE_AFTER_S;
  const struct { uint32_t age_s; uint32_t after_s; bool operational; bool idle; bool want; const char *name; } rows[] = {
    { 0,           T, false, true,  false, "fresh contact never escalates" },
    { T - 1,       T, false, true,  false, "one second short of the threshold does not escalate" },
    { T,           T, false, true,  true,  "at the threshold, not OPERATIONAL, join idle, escalates" },
    { T + 1,       T, false, true,  true,  "past the threshold, not OPERATIONAL, join idle, escalates" },
    { 72U * 3600U, T, false, true,  true,  "three days off the air escalates" },
    { T,           T, true,  true,  false, "at the threshold but OPERATIONAL does not escalate (mesh fine, gateway silent)" },
    { 72U * 3600U, T, true,  true,  false, "even 72 h without an advertisement does not reboot an OPERATIONAL node" },
    { T,           T, false, false, false, "a join still moving through its states is never reset (fleet rejoin after a BR outage)" },
    { 72U * 3600U, T, false, false, false, "however old the contact, a progressing join is not reset" },
    { T,           T + 1799U, false, true, false, "this node's jittered threshold, not the base, is the bar" },
    { T + 1799U,   T + 1799U, false, true, true,  "at the jittered threshold it escalates" },
    { UINT32_MAX,  T, false, true,  true,  "a saturated age escalates" },
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    CHECK(net_policy_should_escalate(rows[i].age_s, rows[i].after_s, rows[i].operational, rows[i].idle) == rows[i].want,
          rows[i].name);
  }
  // Sizing: the threshold must exceed the 90 min an application may take to
  // reach its own comms-loss safe state, so that always precedes the reset, and
  // must give the watchdog's ~25 min plateau cycle several turns first.
  CHECK(T > 90U * 60U, "escalation comes after a 90 min application comms-loss safe state");
  CHECK(T >= 6U * 25U * 60U, "escalation gives the watchdog at least six plateau cycles first");
}

// The per-node threshold: base plus a MAC-derived offset, bounded, and a
// function of the seed alone so it is the same on every boot.
static void test_escalate_after_s(void)
{
  const uint32_t T = REJOIN_ESCALATE_AFTER_S;
  const uint32_t J = REJOIN_ESCALATE_JITTER_MAX_S;
  CHECK(J == 30U * 60U, "jitter spreads the fleet over half an hour");
  CHECK(net_policy_escalate_after_s(0) == T, "seed 0 sits at the base");
  CHECK(net_policy_escalate_after_s(J) == T + J, "the largest offset is the jitter maximum");
  CHECK(net_policy_escalate_after_s(J + 1U) == T, "the offset wraps, never exceeding the maximum");
  CHECK(net_policy_escalate_after_s(0xDEADBEEFU) == net_policy_escalate_after_s(0xDEADBEEFU),
        "the same seed gives the same threshold (stable across boots)");
  bool in_range = true;
  for (uint32_t seed = 0; seed < 5000U; seed += 7U) {
    uint32_t after = net_policy_escalate_after_s(seed * 2654435761U);
    if (after < T || after > T + J) in_range = false;
  }
  CHECK(in_range, "every seed lands in [base, base + jitter]");
  CHECK(net_policy_escalate_after_s(1U) != net_policy_escalate_after_s(2U),
        "neighbouring seeds get different thresholds");
}

// --- watchdog hold ------------------------------------------------------------

static void test_watchdog_hold(void)
{
  const uint32_t W = 20U * 60U * 1000U;  // the MEDIUM plateau window
  CHECK(net_policy_watchdog_hold(W, 0), "polled this instant: hold");
  CHECK(net_policy_watchdog_hold(W, W - 1U), "polled just inside the window: hold (a relay registered from CONFIGURE_ROUTING and polled)");
  CHECK(!net_policy_watchdog_hold(W, W), "last poll a whole window ago: kick");
  CHECK(!net_policy_watchdog_hold(W, 72U * 3600U * 1000U), "never polled in 72 h: kick");
  CHECK(!net_policy_watchdog_hold(W, UINT32_MAX), "no request since boot (saturated age): kick");
}

// The expired watchdog's decision (net_wisun.c's join_watchdog_fired()).
static void test_watchdog_expiry(void)
{
  const uint32_t W = 4U * 60U * 1000U;
  static const struct { uint32_t idle; uint32_t state; uint32_t age; net_wd_expiry_t want; const char *name; } rows[] = {
    { 4U * 60U * 1000U - 1U, NET_JOIN_DISCONNECTED,       UINT32_MAX, NET_WD_WAIT,       "expiry: progress since the timer was set: wait" },
    { 4U * 60U * 1000U,      NET_JOIN_OPERATIONAL,        UINT32_MAX, NET_WD_UP,         "expiry: up, its event not handled yet: never disconnect" },
    { 4U * 60U * 1000U,      NET_JOIN_OPERATIONAL,        0,          NET_WD_UP,         "expiry: up and polled: up, not a hold" },
    { 4U * 60U * 1000U,      NET_JOIN_CONFIGURE_ROUTING,  1000,       NET_WD_HOLD,       "expiry: a relay the gateway polls: hold" },
    { 4U * 60U * 1000U,      NET_JOIN_DAO,                UINT32_MAX, NET_WD_DISCONNECT, "expiry: a sub-state is not up: disconnect" },
    { 4U * 60U * 1000U,      NET_JOIN_DISCONNECTED,       UINT32_MAX, NET_WD_DISCONNECT, "expiry: down and silent: disconnect" },
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    CHECK(net_policy_watchdog_expiry(rows[i].idle, W, rows[i].state, rows[i].age) == rows[i].want, rows[i].name);
  }
}

// --- registration gate ----------------------------------------------------------

static void test_may_register(void)
{
  static const struct { uint32_t state; bool routable; bool want; const char *name; } rows[] = {
    { NET_JOIN_OPERATIONAL,        false, true,  "OPERATIONAL registers regardless of the route probe" },
    { NET_JOIN_OPERATIONAL,        true,  true,  "OPERATIONAL and routable registers" },
    { NET_JOIN_CONFIGURE_ROUTING,  true,  true,  "CONFIGURE_ROUTING with a route registers (the regressed relay)" },
    { NET_JOIN_CONFIGURE_ROUTING,  false, false, "CONFIGURE_ROUTING without a route defers" },
    { NET_JOIN_DAO,                true,  true,  "a sub-state with a route registers" },
    { NET_JOIN_PARENT_SELECT,      false, false, "a sub-state without a route defers" },
    { NET_JOIN_ACQUIRE_PAN_CONFIG, true,  false, "before CONFIGURE_ROUTING never registers, whatever the probe says" },
    { NET_JOIN_AUTHENTICATE,       true,  false, "AUTHENTICATE never registers" },
    { NET_JOIN_DISCONNECTED,       true,  false, "DISCONNECTED never registers" },
    { NET_JOIN_DISCONNECTING,      true,  false, "DISCONNECTING never registers" },
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    CHECK(net_policy_may_register(rows[i].state, rows[i].routable) == rows[i].want, rows[i].name);
  }
}

int main(void)
{
  test_major_state();
  test_watchdog_action();
  test_watchdog_relay_walk();
  test_watchdog_disconnect_walk();
  test_should_escalate();
  test_escalate_after_s();
  test_watchdog_hold();
  test_watchdog_expiry();
  test_may_register();

  printf("%s: %d checks, %d failed\n", g_failed ? "FAIL" : "PASS", g_ran, g_failed);
  return g_failed ? 1 : 0;
}
