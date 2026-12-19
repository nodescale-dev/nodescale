// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The self-recovery policy (ota/fw_trial.h) in a simulated node, with a reset
// injected after every step of every path.
//
// The simulation is the node around the policy, modelled after a bootloader
// simulator: NVM holding the trial record, the slot holding an armed image
// across resets, the bootloader installing the image set to bootload at the
// next reset, a core that is good (it confirms once the gateway hears it) or
// bad (it never does, and may crash), and a gateway whose fetches succeed or
// fail by the scenario's script. The port's loop is the firmware's
// (firmware/node/fw_trial_port.c): each second, confirm if the core can, then
// do what fw_trial_next() asks. Where a scenario's goal still names the new core,
// the OTA manager's tick disarms an armed image the goal does not name, unless
// fw_trial_keeps_armed() holds it. As in the port, whichever core runs confirms once
// it is registered, the old core included, and a commit's reboot waits a moment
// (fw_slot.c's COMMIT_DELAY_MS) in which the outgoing core's whole tick still runs,
// at that core's own uptime: the old core commits long after its boot.
//
// A step is anything the node does that outlives a reset: a record written,
// a fetch started or ended, an install. Each scenario runs once to count its
// steps, then again with a reset after step k for every k, then with resets
// after every pair of steps. Every run must end with the new core confirmed,
// the old core reinstalled, or the node awaiting the old core, as the
// scenario allows; the policy may never reboot the node more than once per
// revert plus once per injected reset; fetches are spaced by the backoff and
// name the previous core. Every state and every action of the policy must be
// reached by some run, so a new one is not left untested.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ota/fw_trial.h"

#define OLD 1.1f
#define NEW 1.2f
#define TICK_MS 1000u
#define SIM_MS (4u * 3600u * 1000u)  // four hours of node time in all
#define PAIR_STEPS 40                // resets after every pair among the first steps
#define FETCH_MS 20000u              // a fetch's duration
#define CONFIRM_MS 45000u            // a good core's join and registration

#define FAIL(...)                                                                                                  \
  do {                                                                                                             \
    printf("test_fw_trial: %s: ", g_run);                                                                          \
    printf(__VA_ARGS__);                                                                                           \
    printf("\n");                                                                                                  \
    exit(1);                                                                                                       \
  } while (0)

static char g_run[160];

typedef enum { END_CONFIRMED = 1, END_REINSTALLED = 2, END_AWAITING = 4, END_UNCHANGED = 8 } end_t;

typedef struct {
  const char *name;
  bool good;               // the new core confirms once the gateway hears it
  uint32_t crash_ms;       // the new core resets itself after this uptime (0: never)
  int fetch_fail_first;    // fetches that fail before the gateway serves the file (-1: all)
  uint32_t gateway_down_ms;  // the gateway answers nothing until this node time
  bool install_refused;    // the bootloader refuses the new image
  unsigned ends;           // end_t: the end states this scenario may reach
  bool goal_new;           // the goal still names the new core through the revert
} scenario_t;

static const scenario_t SCENARIOS[] = {
    {"a good core confirms", true, 0, 0, 0, false, END_CONFIRMED, false},
    {"a core that never registers is replaced", false, 0, 0, 0, false, END_REINSTALLED, false},
    {"a crash-looping core is replaced", false, 50000, 0, 0, false, END_REINSTALLED, false},
    {"a fetch that keeps failing awaits", false, 0, -1, 0, false, END_AWAITING, false},
    {"a crash-looping core whose fetch keeps failing awaits", false, 50000, -1, 0, false, END_AWAITING, false},
    {"the old core comes back when the gateway does", false, 0, 5, 0, false, END_REINSTALLED, false},
    {"a TFTP failure is retried", false, 0, 1, 0, false, END_REINSTALLED, false},
    {"a good core behind a gateway outage", true, 0, 0, 20u * 60u * 1000u, false, END_CONFIRMED | END_REINSTALLED,
     false},
    {"a refused install leaves the old core", true, 0, 0, 0, true, END_UNCHANGED, false},
    {"a core whose goal still names it is replaced", false, 0, 0, 0, false, END_REINSTALLED, true},
    {"a crash-looping core whose goal still names it is replaced", false, 50000, 0, 0, false, END_REINSTALLED, true},
};

// ------------------------------------------------------------------ the node

typedef struct {
  // Persistent: survives a reset.
  bool nv_present;
  fw_trial_record_t nv;
  float running;
  float slot_armed;        // re-armed after a reset by the staged record
  float to_bootload;       // installed at the next reset
  // This boot's.
  fw_trial_t t;
  uint32_t uptime_ms;
  bool fetch_running;
  uint32_t fetch_end_ms;
  float fetch_version;
  uint32_t last_fetch_end_ms;
  bool started_this_boot;
  // The run's.
  uint32_t now_ms;         // node time
  int fetches;             // fetch attempts in all
  int policy_reboots;      // installs the policy asked for
  int resets;              // resets of any kind
  int new_boots;           // boots of the new core before the first revert install
  bool installed_old;
  int steps;
  int reset_after[2];      // inject a reset after these steps (-1: none)
  int injected;
} node_t;

static unsigned g_states_seen, g_actions_seen;

static void see_state(const node_t *n)
{
  g_states_seen |= 1u << n->t.rec.state;
}

static void boot(node_t *n, const scenario_t *sc)
{
  n->resets++;
  if (n->to_bootload > 0.0f) {
    if (!sc->install_refused || n->to_bootload != NEW) {
      n->running = n->to_bootload;
      n->slot_armed = 0.0f;  // the installed image's staged record retires
    }
    n->to_bootload = 0.0f;
  }
  if (n->running == NEW && !n->installed_old) {
    n->new_boots++;
  }
  n->uptime_ms = 0;
  n->fetch_running = false;
  n->started_this_boot = false;
  fw_trial_boot(&n->t, n->nv_present ? &n->nv : NULL, n->running);
  see_state(n);
}

// One step done: inject a reset after it if the run asks. True if it did.
static bool step(node_t *n, const scenario_t *sc)
{
  int k = n->steps++;
  if (k == n->reset_after[0] || k == n->reset_after[1]) {
    n->injected++;
    boot(n, sc);
    return true;
  }
  return false;
}

static void save(node_t *n)
{
  n->nv_present = n->t.rec.state != FW_TRIAL_NONE;
  n->nv = n->t.rec;
  fw_trial_saved(&n->t);
}

static bool gateway_up(const node_t *n, const scenario_t *sc)
{
  return n->now_ms >= sc->gateway_down_ms;
}

// The running core has heard the coprocessor link and the gateway has acknowledged its
// registration: the port's confirm condition, which says nothing of which core runs.
static bool registered(const node_t *n, const scenario_t *sc)
{
  bool good = n->running == OLD || sc->good;
  return good && gateway_up(n, sc) && (n->running == OLD || n->uptime_ms >= CONFIRM_MS);
}

// The port's tick: confirm if the running core is registered.
static void confirm_if_registered(node_t *n, const scenario_t *sc)
{
  if (registered(n, sc)) {
    fw_trial_confirm(&n->t);
    see_state(n);
  }
}

// The port's tick in a commit's reboot delay, on the outgoing core: it may save,
// and must do nothing else. The slot holds the accepted image, so nothing is armed.
static void delay_tick(node_t *n, const scenario_t *sc)
{
  confirm_if_registered(n, sc);
  for (;;) {
    fw_trial_do_t act = fw_trial_next(&n->t, n->uptime_ms, !n->fetch_running, false);
    see_state(n);
    if (act == FW_TRIAL_DO_NOTHING) {
      return;
    }
    if (act != FW_TRIAL_DO_SAVE) {
      FAIL("the outgoing core's tick in the reboot delay asked for action %d", (int)act);
    }
    save(n);
  }
}

// The node's commit of @p version: the port records the trial, the slot sets
// it to bootload, and the node reboots after a moment in which the outgoing
// core's tick may still run. One step.
static bool commit(node_t *n, const scenario_t *sc, float version)
{
  fw_trial_commit(&n->t, version, n->running);
  see_state(n);
  if (n->t.dirty) {
    save(n);
  }
  delay_tick(n, sc);  // the reboot's delay: the outgoing core's tick still runs
  n->to_bootload = version;
  n->steps++;  // the record and the bootload flag are written before the reset either way
  boot(n, sc);
  return true;
}

// One second of the node. True if it reset.
static bool tick(node_t *n, const scenario_t *sc)
{
  n->now_ms += TICK_MS;
  n->uptime_ms += TICK_MS;

  bool on_new = n->running == NEW;
  if (on_new && sc->crash_ms != 0 && n->uptime_ms >= sc->crash_ms) {
    boot(n, sc);  // the bad core's crash
    return true;
  }
  if (n->fetch_running && n->uptime_ms >= n->fetch_end_ms) {
    n->fetch_running = false;
    n->last_fetch_end_ms = n->uptime_ms;
    int attempt = n->fetches;  // 1-based count of the attempt that ended
    bool ok = gateway_up(n, sc) && (sc->fetch_fail_first < 0 ? false : attempt > sc->fetch_fail_first);
    if (ok) {
      n->slot_armed = n->fetch_version;
    }
    fw_trial_fetched(&n->t, ok, n->uptime_ms);
    see_state(n);
    if (step(n, sc)) {
      return true;
    }
  }
  // The OTA manager's tick (firmware/node/ota_mgr.c), ahead of the trial's: a
  // goal that does not name the armed image disarms it, unless the trial keeps
  // it, the previous core held for the revert's install.
  if (sc->goal_new && n->running == NEW && n->slot_armed > 0.0f && n->slot_armed != NEW &&
      !fw_trial_keeps_armed(&n->t, n->slot_armed)) {
    n->slot_armed = 0.0f;
  }
  confirm_if_registered(n, sc);

  // The node knows a gateway's address whether or not it answers; only a running fetch stops another.
  fw_trial_do_t act = fw_trial_next(&n->t, n->uptime_ms, !n->fetch_running,
                                    n->slot_armed > 0.0f && n->slot_armed == n->t.rec.prev_version);
  g_actions_seen |= 1u << act;
  see_state(n);
  switch (act) {
    case FW_TRIAL_DO_NOTHING:
      return false;
    case FW_TRIAL_DO_SAVE:
      save(n);
      return step(n, sc);
    case FW_TRIAL_DO_FETCH:
      if (n->t.rec.prev_version != OLD) {
        FAIL("the fetch names v%.1f, not the previous core v%.1f", (double)n->t.rec.prev_version, (double)OLD);
      }
      // Within a boot, fetches are spaced by at least the first backoff after the last one's end.
      if (n->started_this_boot && n->uptime_ms - n->last_fetch_end_ms < FW_TRIAL_BACKOFF_MS) {
        FAIL("a fetch %lu ms after the last ended", (unsigned long)(n->uptime_ms - n->last_fetch_end_ms));
      }
      n->started_this_boot = true;
      n->fetches++;
      n->fetch_running = true;
      n->fetch_end_ms = n->uptime_ms + FETCH_MS;
      n->fetch_version = n->t.rec.prev_version;
      return step(n, sc);
    case FW_TRIAL_DO_INSTALL:
      n->policy_reboots++;
      n->installed_old = true;
      return commit(n, sc, n->t.rec.prev_version);
  }
  FAIL("unknown action %d", (int)act);
}

static end_t end_of(const node_t *n)
{
  if (n->running == NEW && !n->nv_present) {
    return END_CONFIRMED;
  }
  if (n->running == OLD && n->nv_present && n->nv.state == FW_TRIAL_REVERTED) {
    return END_REINSTALLED;
  }
  if (n->running == NEW && n->nv_present && n->nv.state == FW_TRIAL_AWAITING) {
    return END_AWAITING;
  }
  if (n->running == OLD && !n->nv_present) {
    return END_UNCHANGED;
  }
  return 0;
}

static const char *end_name(end_t e)
{
  switch (e) {
    case END_CONFIRMED: return "confirmed-new";
    case END_REINSTALLED: return "reinstalled-old";
    case END_AWAITING: return "awaiting-previous";
    case END_UNCHANGED: return "unchanged";
    default: return "none";
  }
}

// Run a scenario with resets after steps r0 and r1; return its step count.
static int run(const scenario_t *sc, int r0, int r1)
{
  node_t n;
  memset(&n, 0, sizeof n);
  n.reset_after[0] = r0;
  n.reset_after[1] = r1;
  snprintf(g_run, sizeof g_run, "%s, resets after steps %d and %d", sc->name, r0, r1);
  n.running = OLD;
  boot(&n, sc);
  n.resets = 0;
  n.uptime_ms = 2u * FW_TRIAL_WINDOW_MS;  // the old core has run a while before the rollout reaches it
  // The gateway's rollout: the new core staged, armed, committed.
  n.slot_armed = NEW;
  commit(&n, sc, NEW);
  n.resets = 0;

  while (n.now_ms < SIM_MS) {
    (void)tick(&n, sc);
    // A trial that has settled stays settled: stop once the end state holds and nothing runs.
    end_t e = end_of(&n);
    if ((e == END_CONFIRMED || e == END_REINSTALLED || e == END_UNCHANGED) && !n.fetch_running && !n.t.dirty &&
        n.now_ms > 2u * FW_TRIAL_WINDOW_MS) {
      break;
    }
  }
  end_t e = end_of(&n);
  if ((sc->ends & e) == 0) {
    FAIL("ended %s (running v%.1f, record %s)", end_name(e), (double)n.running,
         n.nv_present ? fw_trial_state_name((fw_trial_state_t)n.nv.state) : "none");
  }
  // A crash-looping core gets its boots and no more before the revert starts; its fetch then
  // runs in the next boot.
  if (sc->crash_ms != 0 && e == END_REINSTALLED && n.new_boots > (int)FW_TRIAL_MAX_BOOTS + 2 + n.injected) {
    FAIL("the new core booted %d times before it was replaced", n.new_boots);
  }
  if (n.policy_reboots > 1 + n.injected) {
    FAIL("the policy rebooted the node %d times with %d resets injected", n.policy_reboots, n.injected);
  }
  if (e == END_AWAITING) {
    if (n.policy_reboots != 0) {
      FAIL("an awaiting node was rebooted by the policy");
    }
    // Over four hours: 30 s doubling to the hour's cap within a boot, and one boot in
    // up to 64 across a crash loop's boots.
    if (n.fetches > 16 + n.resets / 32 + n.injected) {
      FAIL("%d fetches in four hours over %d boots", n.fetches, n.resets);
    }
    if (fw_trial_report(&n.t) != FW_TRIAL_REPORT_REVERT_PENDING) {
      FAIL("an awaiting node does not report REVERT_PENDING");
    }
  }
  if (e == END_REINSTALLED && fw_trial_report(&n.t) != FW_TRIAL_REPORT_REVERTED) {
    FAIL("a reinstalled node does not report REVERTED");
  }
  return n.steps;
}

// ------------------------------------------------------------------ direct cases

static void test_goal_after_revert(void)
{
  snprintf(g_run, sizeof g_run, "a goal after the revert");
  fw_trial_t t;
  fw_trial_record_t rec = {FW_TRIAL_MAGIC, FW_TRIAL_REVERTING, 4, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &rec, OLD);
  if (t.rec.state != FW_TRIAL_REVERTED || !t.dirty) {
    FAIL("the old core running after a revert is not REVERTED");
  }
  fw_trial_saved(&t);
  if (!fw_trial_owns_goal(&t, 0.0f) || !fw_trial_owns_goal(&t, NEW) || !fw_trial_owns_goal(&t, -NEW)) {
    FAIL("the reverted version is not refused");
  }
  if (fw_trial_owns_goal(&t, 1.3f) || t.rec.state != FW_TRIAL_NONE || !t.dirty) {
    FAIL("a goal for another version does not release the record");
  }
  printf("  ok: the reverted version is refused until the goal names another\n");
}

// The previous core a revert holds armed is the trial's: kept while reverting
// or awaiting, and only that image; with no revert, nothing is.
static void test_keeps_armed(void)
{
  snprintf(g_run, sizeof g_run, "the image a revert keeps armed");
  const struct {
    uint8_t state;
    float armed;
    bool kept;
  } cases[] = {
      {FW_TRIAL_REVERTING, OLD, true},   {FW_TRIAL_AWAITING, OLD, true},  {FW_TRIAL_REVERTING, NEW, false},
      {FW_TRIAL_AWAITING, 1.3f, false},  {FW_TRIAL_REVERTING, 0.0f, false}, {FW_TRIAL_ON_TRIAL, OLD, false},
      {FW_TRIAL_REVERTED, OLD, false},   {FW_TRIAL_NONE, OLD, false},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    fw_trial_t t;
    memset(&t, 0, sizeof t);
    t.rec = (fw_trial_record_t){FW_TRIAL_MAGIC, cases[i].state, 0, 0, 0, NEW, OLD};
    if (fw_trial_keeps_armed(&t, cases[i].armed) != cases[i].kept) {
      FAIL("%s with v%.1f armed: kept %d, not %d", fw_trial_state_name((fw_trial_state_t)cases[i].state),
           (double)cases[i].armed, !cases[i].kept, cases[i].kept);
    }
  }
  printf("  ok: a revert keeps the previous core armed, and nothing else\n");
}

static void test_records(void)
{
  snprintf(g_run, sizeof g_run, "records");
  fw_trial_t t;
  fw_trial_record_t bad = {0x12345678u, FW_TRIAL_ON_TRIAL, 0, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &bad, NEW);
  if (t.rec.state != FW_TRIAL_NONE || !t.dirty) {
    FAIL("a record of another layout is kept");
  }
  fw_trial_record_t other = {FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, 1, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &other, 1.5f);
  if (t.rec.state != FW_TRIAL_NONE) {
    FAIL("a record naming neither running core is kept");
  }
  fw_trial_boot(&t, NULL, OLD);
  fw_trial_commit(&t, OLD, OLD);
  if (t.rec.state != FW_TRIAL_NONE || t.dirty) {
    FAIL("committing the running version starts a trial");
  }
  fw_trial_commit(&t, NEW, 0.0f);
  if (t.rec.state != FW_TRIAL_NONE) {
    FAIL("a trial with no previous version to name");
  }
  // A core on trial that commits another keeps the last good core as the previous.
  fw_trial_commit(&t, NEW, OLD);
  fw_trial_saved(&t);
  fw_trial_record_t r = t.rec;
  fw_trial_boot(&t, &r, NEW);
  fw_trial_commit(&t, 1.3f, NEW);
  if (t.rec.prev_version != OLD || t.rec.new_version != 1.3f || t.rec.boots != 0) {
    FAIL("a second commit on trial lost the last good core");
  }
  if (sizeof(fw_trial_record_t) != 16) {
    FAIL("the record is %zu bytes, not 16", sizeof(fw_trial_record_t));
  }
  printf("  ok: torn and foreign records are dropped; a second commit keeps the last good core\n");
}

// A commit's reboot waits a moment, and the trial's tick that runs in it is the outgoing
// core's: registered, and up longer than the trial's window. The record must reach the new
// core's first boot as the commit wrote it: not confirmed, not reverting. So must a revert's.
static void test_outgoing_core(void)
{
  snprintf(g_run, sizeof g_run, "the outgoing core");
  const uint32_t long_up = 2u * FW_TRIAL_WINDOW_MS;
  fw_trial_t t;
  fw_trial_boot(&t, NULL, OLD);
  fw_trial_commit(&t, NEW, OLD);
  fw_trial_saved(&t);
  fw_trial_confirm(&t);
  if (t.rec.state != FW_TRIAL_ON_TRIAL) {
    FAIL("the core being replaced confirmed the new core's trial");
  }
  if (fw_trial_next(&t, long_up, true, false) != FW_TRIAL_DO_NOTHING || t.rec.state != FW_TRIAL_ON_TRIAL) {
    FAIL("the core being replaced acted on the new core's trial at its own uptime");
  }
  fw_trial_record_t r = t.rec;
  fw_trial_boot(&t, &r, NEW);
  if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.boots != 1) {
    FAIL("the new core did not boot on trial");
  }
  fw_trial_saved(&t);
  fw_trial_confirm(&t);
  if (t.rec.state != FW_TRIAL_NONE) {
    FAIL("the new core's own confirm did not end its trial");
  }

  // The revert's own install: the new core, reverting, commits the previous one. Its late
  // confirm in the reboot's delay must not drop the record the previous core boots into.
  fw_trial_record_t rev = {FW_TRIAL_MAGIC, FW_TRIAL_REVERTING, 4, 1, 0, NEW, OLD};
  fw_trial_boot(&t, &rev, NEW);
  fw_trial_saved(&t);
  fw_trial_commit(&t, OLD, NEW);
  fw_trial_confirm(&t);
  if (t.rec.state != FW_TRIAL_REVERTING || fw_trial_next(&t, long_up, true, false) != FW_TRIAL_DO_NOTHING) {
    FAIL("the reverting core's tick in the revert's reboot delay changed its record");
  }
  r = t.rec;
  fw_trial_boot(&t, &r, OLD);
  if (t.rec.state != FW_TRIAL_REVERTED) {
    FAIL("the previous core did not boot REVERTED");
  }
  printf("  ok: in a commit's reboot delay, the outgoing core's tick leaves the trial as committed\n");
}

int main(void)
{
  printf("fw_trial:\n");
  long runs = 0;
  for (size_t s = 0; s < sizeof SCENARIOS / sizeof SCENARIOS[0]; s++) {
    const scenario_t *sc = &SCENARIOS[s];
    int steps = run(sc, -1, -1);
    runs++;
    for (int k = 0; k < steps + 2; k++) {
      run(sc, k, -1);
      runs++;
    }
    int pairs = steps + 3 < PAIR_STEPS ? steps + 3 : PAIR_STEPS;
    for (int k = 0; k < pairs - 1; k++) {
      for (int j = k + 1; j < pairs; j++) {
        run(sc, k, j);
        runs++;
      }
    }
    printf("  ok: %s (%d steps; a reset after each, and after each pair of the first %d)\n", sc->name, steps, pairs);
  }
  test_goal_after_revert();
  test_keeps_armed();
  test_records();
  test_outgoing_core();
  for (unsigned st = 0; st < FW_TRIAL_STATE_COUNT; st++) {
    if ((g_states_seen & (1u << st)) == 0) {
      snprintf(g_run, sizeof g_run, "coverage");
      FAIL("no run reached state %s", fw_trial_state_name((fw_trial_state_t)st));
    }
  }
  for (unsigned a = FW_TRIAL_DO_NOTHING; a <= FW_TRIAL_DO_INSTALL; a++) {
    if ((g_actions_seen & (1u << a)) == 0) {
      snprintf(g_run, sizeof g_run, "coverage");
      FAIL("no run asked for action %u", a);
    }
  }
  printf("  ok: %ld runs reached every state and every action\n", runs);
  return 0;
}
