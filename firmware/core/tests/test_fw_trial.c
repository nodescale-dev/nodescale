// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The self-recovery policy (ota/fw_trial.h) in a simulated node, with a reset
// injected after every step of every path.
//
// The simulation is the node around the policy, modelled after a bootloader
// simulator: NVM holding the trial record; the slot as fw_slot.c keeps it, an
// image armed with a staged record that a reboot arms again only after the
// boot's restore and its check (RESTORE_MS, CHECK_MS), no fetch while an image
// is armed, a check is pending or a USB session holds it; a bootloader that
// installs only at the commit's own reboot (as the node's single-slot
// bootloader does: setting an image to bootload writes nothing, so any other
// reset boots the running core again) and may refuse the image; a core that is
// good (it confirms once the gateway hears it) or bad (it never does, and may
// crash); and a gateway whose fetches succeed or fail by the scenario's script.
// A scenario's new core may itself commit a third, bad core while it is on
// trial or putting the previous core back, and an operator may arm a good core
// over USB on a node awaiting the previous one, leaving it for the gateway to
// commit. The port's loop is the firmware's (firmware/node/fw_trial_port.c): at
// boot, fw_trial_boot_steps() (drop the staged image of a commit the core took
// its trial back from, then save), the policy's one copy of that order, a step
// each, which host/trial_port_order.py holds the port to calling; each second,
// confirm if the core can, then do what fw_trial_next() asks. Ahead of that,
// the OTA manager's tick (firmware/node/ota_mgr.c) disarms an armed image the
// goal does not name, unless fw_trial_keeps_armed() holds it; the goal names the
// third once the gateway rolls it out, or the new core where a scenario keeps it
// through the revert. As in the port, whichever core runs confirms
// once it is registered, the old core included, and a commit's reboot waits a
// moment (fw_slot.c's COMMIT_DELAY_MS) in which the outgoing core's whole tick
// still runs, at that core's own uptime: the old core commits long after its
// boot.
//
// A step is anything the node does that outlives a reset: a record written, a
// fetch started or ended, an install. A commit has two: the image set to
// bootload, before the trial's record is saved, and the record saved, before
// the reboot's delay ends. Each scenario runs once to count its steps, then
// again with a reset after step k for every k, then with resets after every
// pair of steps. Every run must end with the new core confirmed, the old core
// reinstalled, the node awaiting the old core, or the USB core running, as the
// scenario allows; an image armed over USB is never dropped before its commit; the
// policy may never reboot the node more than once per revert plus once per
// injected reset; fetches are spaced by the backoff and name the previous core.
// Every state and every action of the policy must be reached by some run, so a
// new one is not left untested.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ota/fw_trial.h"

#define OLD 1.1f
#define NEW 1.2f
#define THIRD 1.3f                   // a bad core the new one commits while on trial
#define FIX 1.4f                     // a good core an operator arms over USB
#define TICK_MS 1000u
#define SIM_MS (4u * 3600u * 1000u)  // four hours of node time in all
#define PAIR_STEPS 40                // resets after every pair among the first steps
#define FETCH_MS 20000u              // a fetch's duration
#define CONFIRM_MS 45000u            // a good core's join and registration
#define THIRD_MS 30000u              // the new core's uptime when it commits the third
#define RESTORE_MS 5000u             // the boot's staged-record restore starts (ota_mgr.c)
#define CHECK_MS 3000u               // ... and its check, in slices, arms the image again
#define REARM_MS 60000u              // a refused commit's image, before the slot arms it again (fw_slot.c)
#define USB_WRITE_MS 60000u          // a USB session's write and verify, holding the slot
#define USB_COMMIT_MS 60000u         // after it, the gateway's commit of the armed USB core
#define RECOMMIT_MS 240000u          // the gateway's rollout commits again a node it finds armed with its goal,
                                     // this long after its last commit (rollout_state_sync.py, _may_re_arm())

#define FAIL(...)                                                                                                  \
  do {                                                                                                             \
    printf("test_fw_trial: %s: ", g_run);                                                                          \
    printf(__VA_ARGS__);                                                                                           \
    printf("\n");                                                                                                  \
    exit(1);                                                                                                       \
  } while (0)

static char g_run[256];

typedef enum {
  END_CONFIRMED = 1,
  END_REINSTALLED = 2,
  END_AWAITING = 4,
  END_UNCHANGED = 8,
  END_RESCUED = 16,
  END_GOAL_ARMED = 32,  // awaiting behind the third the goal armed again: a known limit, where a scenario names it
} end_t;

typedef struct {
  const char *name;
  bool good;               // the new core confirms once the gateway hears it
  uint32_t crash_ms;       // the new core resets itself after this uptime (0: never)
  int fetch_fail_first;    // fetches that fail before the gateway serves the file (-1: all)
  uint32_t gateway_down_ms;  // the gateway answers nothing until this node time
  float refused;           // the core whose image the bootloader refuses (0: none)
  int third;               // the new core's trial state in which it commits THIRD, which never registers
                           // (FW_TRIAL_ON_TRIAL, FW_TRIAL_REVERTING, FW_TRIAL_AWAITING; 0: never)
  unsigned ends;           // end_t: the end states this scenario may reach
  bool usb;                // an operator arms FIX over USB once the node awaits, for the gateway to commit
  bool goal_new;           // the goal still names the new core through the revert
} scenario_t;

static const scenario_t SCENARIOS[] = {
    {"a good core confirms", true, 0, 0, 0, 0.0f, 0, END_CONFIRMED, false, false},
    {"a core that never registers is replaced", false, 0, 0, 0, 0.0f, 0, END_REINSTALLED, false, false},
    {"a crash-looping core is replaced", false, 50000, 0, 0, 0.0f, 0, END_REINSTALLED, false, false},
    {"a fetch that keeps failing awaits", false, 0, -1, 0, 0.0f, 0, END_AWAITING, false, false},
    {"a crash-looping core whose fetch keeps failing awaits", false, 50000, -1, 0, 0.0f, 0, END_AWAITING, false,
     false},
    {"the old core comes back when the gateway does", false, 0, 5, 0, 0.0f, 0, END_REINSTALLED, false, false},
    {"a TFTP failure is retried", false, 0, 1, 0, 0.0f, 0, END_REINSTALLED, false, false},
    {"a good core behind a gateway outage", true, 0, 0, 20u * 60u * 1000u, 0.0f, 0,
     END_CONFIRMED | END_REINSTALLED, false, false},
    {"a refused install leaves the old core", true, 0, 0, 0, NEW, 0, END_UNCHANGED, false, false},
    {"a core whose goal still names it is replaced", false, 0, 0, 0, 0.0f, 0, END_REINSTALLED, false, true},
    {"a crash-looping core whose goal still names it is replaced", false, 50000, 0, 0, 0.0f, 0, END_REINSTALLED,
     false, true},
    {"a bad core on trial that commits a bad third is replaced", false, 0, 0, 0, 0.0f, FW_TRIAL_ON_TRIAL,
     END_REINSTALLED, false, false},
    // A known limit (FirmwareUpdate.md §2.3): the goal arms the dropped third
    // again, and once the node awaits, the gateway no longer commits it.
    {"a bad core on trial whose third is refused is replaced, or awaits behind the third the goal arms again", false,
     0, 0, 0, THIRD, FW_TRIAL_ON_TRIAL, END_REINSTALLED | END_GOAL_ARMED, false, false},
    {"a good core on trial that commits a bad third", true, 0, 0, 0, 0.0f, FW_TRIAL_ON_TRIAL,
     END_CONFIRMED | END_REINSTALLED, false, false},
    {"a reverting core that commits a bad third is replaced", false, 0, 2, 0, 0.0f, FW_TRIAL_REVERTING,
     END_REINSTALLED, false, false},
    {"an awaiting core that commits a bad third is replaced", false, 0, 5, 0, 0.0f, FW_TRIAL_AWAITING,
     END_REINSTALLED, false, false},
    {"a reverting core whose third is refused is replaced", false, 0, 2, 0, THIRD, FW_TRIAL_REVERTING,
     END_REINSTALLED, false, false},
    {"a bad third behind a failing gateway awaits", false, 0, -1, 0, 0.0f, FW_TRIAL_ON_TRIAL, END_AWAITING, false,
     false},
    // The bootloader refuses the previous core: after its installs are spent the node stays put.
    {"a refused previous core is given up", false, 0, 0, 0, OLD, 0, END_AWAITING, false, false},
    {"a refused previous core is given up with the goal naming the new", false, 0, 0, 0, OLD, 0, END_AWAITING, false,
     true},
    {"a crash-looping core gives a refused previous one up", false, 50000, 0, 0, OLD, 0, END_AWAITING, false, false},
    {"a refused previous core after failed fetches is given up", false, 0, 5, 0, OLD, 0, END_AWAITING, false, false},
    {"a core armed over USB rescues a node that gave up", false, 0, 0, 0, OLD, 0, END_RESCUED, true, false},
    // The goal is 0 here: a goal naming another version would disarm the core
    // armed over USB, as it disarms any image but the previous core a revert
    // holds (FirmwareUpdate.md §2.3).
    {"an awaiting node keeps a core armed over USB for its commit", false, 0, -1, 0, 0.0f, 0, END_RESCUED, true,
     false},
};

// ------------------------------------------------------------------ the node

typedef struct {
  // Persistent: survives a reset.
  bool nv_present;
  fw_trial_record_t nv;
  float running;
  float slot_staged;       // the slot's image with its staged record: armed again after a reboot's restore
  float to_bootload;       // installed at the commit's reboot (cleared by any reset)
  bool goal_third;         // the goal names the third, until a core it does not name runs (the stale goal dropped)
  bool third_from_goal;    // the staged third is the goal's download, not a commit's
  // This boot's.
  fw_trial_t t;
  float slot_armed;        // armed this boot: by a check that passed, or the restore's
  bool slot_checking;      // the restore's check is pending: no writer, no fetch
  bool staged_since_boot;  // a writer staged an image this boot (arm())
  bool usb_held;           // a USB session holds the slot
  uint32_t usb_end_ms;     // ... until this uptime, when its write and verify end
  bool goal_fetching;      // the update manager downloads the goal's core into the slot
  uint32_t goal_end_ms;    // ... until this uptime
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
  bool third_committed;    // the new core's commit of the third recorded its trial (the gateway sends it till then)
  uint32_t usb_armed_ms;   // node time the USB core was armed (0: not yet); the gateway commits it later
  uint32_t gw_commit_ms;   // node time of the gateway's last commit of the third
  float confirmed;         // the core running when a confirm last cleared a record (0: none)
  int commits;             // commits that reached the trial's record
  float rearm;             // the image of a commit refused this boot, armed again at rearm_ms (0: none)
  uint32_t rearm_ms;
  bool drop_failed;        // this boot's drop of a staged commit failed once (g_drop_fails)
  int steps;
  int reset_after[2];      // inject a reset after these steps (-1: none)
  int injected;
} node_t;

static unsigned g_states_seen, g_actions_seen;
static long g_commits_refused;   // commits whose trial record did not write (g_commit_fails)
static long g_known_limit_runs;  // runs that ended behind the third the goal armed again (run())

static void see_state(const node_t *n)
{
  g_states_seen |= 1u << n->t.rec.state;
}

static bool step(node_t *n, const scenario_t *sc);
static void save(node_t *n);

static bool g_drop_fails;  // the runs in which each boot's first drop of a staged commit fails
static bool g_drop_late;   // the runs in which it fails until the boot's restore would have armed that commit
static int g_commit_fails;  // the runs in which this commit's trial record does not write (1: the first; 0: none)

// The port's drop (fw_slot_drop_staged()): the staged image gone, as NV keeps
// it, if it is still the take-back's, of its version and nothing staged since
// the boot; another writer's is kept. In the drop-fails runs the boot's first
// attempt leaves it, and the tick asks again.
static bool drop(node_t *n)
{
  if (g_drop_fails && !n->drop_failed) {
    n->drop_failed = true;
    return false;
  }
  if (g_drop_late && n->uptime_ms < RESTORE_MS + CHECK_MS + 2u * TICK_MS) {
    return false;
  }
  if (n->staged_since_boot || n->slot_staged != n->t.drop_version) {
    return true;  // none of the take-back's commit is staged
  }
  // An operator's core committed over USB is dropped too: once the node awaits
  // again, the operator writes it again.
  if (n->slot_staged == FIX) {
    n->usb_armed_ms = 0;
  }
  n->slot_staged = 0.0f;
  n->slot_checking = false;  // the restore then finds nothing staged
  return true;
}

typedef struct {
  node_t *n;
  const scenario_t *sc;
  bool reset;  // a reset came after a step: the node booted again
} boot_ctx_t;

static bool boot_drop(void *p)
{
  boot_ctx_t *c = p;
  g_actions_seen |= 1u << FW_TRIAL_DO_DROP_STAGED;
  if (!drop(c->n)) {
    return false;
  }
  c->reset = step(c->n, c->sc);
  return !c->reset;
}

static bool boot_save(void *p)
{
  boot_ctx_t *c = p;
  save(c->n);
  c->reset = step(c->n, c->sc);
  return !c->reset;
}

static const fw_trial_steps_t BOOT_STEPS = {.drop_staged = boot_drop, .save = boot_save};

static void boot(node_t *n, const scenario_t *sc)
{
  n->resets++;
  if (n->to_bootload > 0.0f) {
    if (n->to_bootload != sc->refused) {
      n->running = n->to_bootload;
      n->slot_staged = 0.0f;  // the installed image's staged record retires
    }
    n->to_bootload = 0.0f;
  }
  if (n->running == NEW && !n->installed_old) {
    n->new_boots++;
  }
  n->uptime_ms = 0;
  n->fetch_running = false;
  n->started_this_boot = false;
  n->slot_armed = 0.0f;
  n->rearm = 0.0f;
  n->staged_since_boot = false;
  n->usb_held = false;  // a session a reset cuts short wrote nothing that stays staged
  n->goal_fetching = false;
  if (n->running != NEW && n->running != THIRD) {
    n->goal_third = false;  // a core the goal does not name runs: the goal is dropped (ota_mgr.c)
  }
  fw_trial_boot(&n->t, n->nv_present ? &n->nv : NULL, n->running);
  see_state(n);
  n->drop_failed = false;
  // The port's boot steps, run by the policy in its order (as the port's init
  // does), a reset possible after each; the restore comes after them.
  boot_ctx_t ctx = {n, sc, false};
  fw_trial_boot_steps(&n->t, &BOOT_STEPS, &ctx);
  if (ctx.reset) {
    return;  // the node has booted again
  }
  n->slot_checking = n->slot_staged > 0.0f;
}

// Whether the slot takes a writer: nothing armed, no check pending, no session holding it.
static bool slot_free(const node_t *n)
{
  return n->slot_armed == 0.0f && !n->slot_checking && !n->usb_held && !n->fetch_running && !n->goal_fetching;
}

// A writer begins: whatever a refused commit left staged is gone (fw_slot.c's begin()).
static void begin(node_t *n)
{
  if (n->slot_staged == FIX) {
    n->usb_armed_ms = 0;  // the operator writes it again
  }
  n->slot_staged = 0.0f;
  n->rearm = 0.0f;
}

// A writer arms @p version with its staged record (a check that passed).
static void arm(node_t *n, float version)
{
  n->slot_armed = version;
  n->slot_staged = version;
  n->rearm = 0.0f;
  n->staged_since_boot = true;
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

// The goal the node holds for its own core (ota_mgr.c's): the third once the
// gateway rolls it out, else the new core while it runs where the scenario keeps
// the goal naming it through the revert; 0 once a core the goal does not name
// runs (drop_stale_goal()).
static float goal_of(const node_t *n, const scenario_t *sc)
{
  if (n->goal_third) {
    return THIRD;
  }
  return sc->goal_new && n->running == NEW ? NEW : 0.0f;
}

// The running core has heard the coprocessor link and the gateway has acknowledged its
// registration: the port's confirm condition, which says nothing of which core runs.
// The core a revert must put back: the last one a confirm proved, or the one
// the run starts on.
static float last_good(const node_t *n)
{
  return n->confirmed != 0.0f ? n->confirmed : OLD;
}

static bool registered(const node_t *n, const scenario_t *sc)
{
  bool good = n->running == OLD || n->running == FIX || (n->running == NEW && sc->good);
  return good && gateway_up(n, sc) && (n->running == OLD || n->uptime_ms >= CONFIRM_MS);
}

// The port's tick: confirm if the running core is registered.
static void confirm_if_registered(node_t *n, const scenario_t *sc)
{
  if (registered(n, sc)) {
    bool had = n->t.rec.state != FW_TRIAL_NONE;
    fw_trial_confirm(&n->t);
    see_state(n);
    if (had && n->t.rec.state == FW_TRIAL_NONE) {
      n->confirmed = n->running;
    }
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

// The node's commit of @p version (fw_slot.c's commit()): the slot sets it to
// bootload, the port records the trial, and the node reboots into the
// bootloader after a moment in which the outgoing core's tick may still run.
// The bootloader installs only at that reboot: a reset before it (after either
// step) boots the running core again. Two steps. True if the reboot was reached.
// A record that does not write refuses the commit (fw_trial_port_committing()):
// the trial is as it was, an owed drop included, and the slot checks the image
// and arms it again later. The slot here is a model of that, for the policy to
// recover beside: the slot's own is test_app_area's.
static bool commit(node_t *n, const scenario_t *sc, float version)
{
  if (step(n, sc)) {
    return false;  // set to bootload, which writes nothing: the running core again, its record as it was
  }
  fw_trial_t before = n->t;
  fw_trial_commit(&n->t, version, n->running);
  if (n->t.dirty && ++n->commits == g_commit_fails) {
    n->t = before;
    n->slot_armed = 0.0f;
    n->rearm = version;
    n->rearm_ms = n->uptime_ms + REARM_MS;
    g_commits_refused++;
    (void)step(n, sc);
    return false;
  }
  see_state(n);
  if (n->t.dirty) {
    save(n);
  }
  if (version == THIRD) {
    n->third_committed = true;
  }
  delay_tick(n, sc);  // the reboot's delay: the outgoing core's tick still runs
  if (step(n, sc)) {
    return false;  // a reset in the reboot's delay: the running core again, with the commit's record
  }
  fw_trial_rebooting(&n->t);
  if (n->t.dirty) {
    save(n);
    if (step(n, sc)) {
      return false;  // a reset between the install's count and the reboot: a try used up
    }
  }
  n->to_bootload = version;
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
  // The boot's restore: the staged image armed again once its check passes. It waits for the trial's drop.
  if (n->slot_checking && !n->t.drop_staged && n->uptime_ms >= RESTORE_MS + CHECK_MS) {
    n->slot_checking = false;
    n->slot_armed = n->slot_staged;
  }
  if (n->rearm > 0.0f && n->uptime_ms >= n->rearm_ms && slot_free(n)) {
    n->slot_armed = n->rearm;
    n->rearm = 0.0f;
  }
  if (n->fetch_running && n->uptime_ms >= n->fetch_end_ms) {
    n->fetch_running = false;
    n->last_fetch_end_ms = n->uptime_ms;
    int attempt = n->fetches;  // 1-based count of the attempt that ended
    bool ok = gateway_up(n, sc) && (sc->fetch_fail_first < 0 ? false : attempt > sc->fetch_fail_first);
    if (ok) {
      arm(n, n->fetch_version);
    }
    fw_trial_fetched(&n->t, ok, n->uptime_ms);
    see_state(n);
    if (step(n, sc)) {
      return true;
    }
  }
  // The OTA manager's tick (firmware/node/ota_mgr.c), ahead of the trial's: a
  // goal that does not name the armed image disarms it and forgets its staged
  // record (fw_slot_disarm_for()), unless the trial keeps it, the previous core
  // held for the revert's install.
  float goal = goal_of(n, sc);
  if (goal != 0.0f && n->slot_armed > 0.0f && n->slot_armed != goal && !fw_trial_keeps_armed(&n->t, n->slot_armed)) {
    n->slot_armed = 0.0f;
    n->slot_staged = 0.0f;
  }
  confirm_if_registered(n, sc);

  // The gateway's next rollout reaches the new core in the scenario's trial
  // state (sc->third): it stages the third (or finds it armed still) and commits it.
  if (sc->third != 0 && !n->third_committed && n->running == NEW && n->uptime_ms >= THIRD_MS &&
      n->t.rec.state == sc->third && (slot_free(n) || n->slot_armed == THIRD)) {
    n->goal_third = true;
    n->third_from_goal = false;
    arm(n, THIRD);
    n->gw_commit_ms = n->now_ms;
    (void)commit(n, sc, THIRD);
    return true;
  }

  // The goal still names the third once a take-back has dropped it: the update
  // manager (ota_mgr.c) downloads it again whenever the trial does not own the
  // goal, and the gateway's rollout commits again a node that reports it armed
  // (on trial or reverting; an awaiting node reports its revert pending) once
  // its last commit is RECOMMIT_MS old, with no cap.
  if (n->goal_fetching && n->uptime_ms >= n->goal_end_ms) {
    n->goal_fetching = false;
    arm(n, THIRD);
    n->third_from_goal = true;
    if (step(n, sc)) {
      return true;
    }
  }
  if (n->goal_third && n->third_committed && n->running == NEW && gateway_up(n, sc) && slot_free(n) &&
      !fw_trial_owns_goal(&n->t, THIRD)) {
    see_state(n);
    begin(n);
    n->goal_fetching = true;
    n->goal_end_ms = n->uptime_ms + FETCH_MS;
  }
  if (n->goal_third && n->third_committed && n->running == NEW && n->slot_armed == THIRD && gateway_up(n, sc) &&
      n->t.rec.state != FW_TRIAL_AWAITING && n->now_ms - n->gw_commit_ms >= RECOMMIT_MS) {
    n->gw_commit_ms = n->now_ms;
    (void)commit(n, sc, THIRD);
    return true;
  }

  // An operator's USB session on a node awaiting the previous core: it writes
  // and verifies FIX, holding the slot, and leaves it armed for the gateway to
  // commit a minute later. Nothing may drop it meanwhile.
  if (sc->usb && n->usb_armed_ms == 0 && !n->usb_held && n->t.rec.state == FW_TRIAL_AWAITING && slot_free(n)) {
    begin(n);
    n->usb_held = true;
    n->usb_end_ms = n->uptime_ms + USB_WRITE_MS;
  }
  if (n->usb_held && n->uptime_ms >= n->usb_end_ms) {
    n->usb_held = false;
    arm(n, FIX);
    n->usb_armed_ms = n->now_ms;
    if (step(n, sc)) {
      return true;
    }
  }
  if (n->usb_armed_ms != 0 && n->running != FIX) {
    if (n->slot_armed != FIX && n->rearm != FIX && !n->slot_checking) {
      FAIL("the core armed over USB was dropped (v%.1f armed)", (double)n->slot_armed);
    }
    if (n->slot_armed == FIX && n->now_ms - n->usb_armed_ms >= USB_COMMIT_MS) {
      (void)commit(n, sc, FIX);
      return true;
    }
  }

  // The port's can_fetch: a gateway known (whether or not it answers), no
  // fetch running, no session holding the slot, no check pending.
  bool can_fetch = !n->fetch_running && !n->goal_fetching && !n->usb_held && !n->slot_checking;
  bool prev_armed = n->slot_armed > 0.0f && n->slot_armed == n->t.rec.prev_version;
  fw_trial_do_t act = fw_trial_next(&n->t, n->uptime_ms, can_fetch, prev_armed);
  g_actions_seen |= 1u << act;
  see_state(n);
  switch (act) {
    case FW_TRIAL_DO_NOTHING:
      return false;
    case FW_TRIAL_DO_SAVE:
      save(n);
      return step(n, sc);
    case FW_TRIAL_DO_FETCH:
      if (n->t.rec.prev_version != last_good(n)) {
        FAIL("the fetch names v%.1f, not the previous core v%.1f", (double)n->t.rec.prev_version,
             (double)last_good(n));
      }
      // Within a boot, fetches are spaced by at least the first backoff after the last one's end.
      if (n->started_this_boot && n->uptime_ms - n->last_fetch_end_ms < FW_TRIAL_BACKOFF_MS) {
        FAIL("a fetch %lu ms after the last ended", (unsigned long)(n->uptime_ms - n->last_fetch_end_ms));
      }
      n->started_this_boot = true;
      n->fetches++;
      if (n->slot_armed > 0.0f || n->slot_checking || n->usb_held || n->goal_fetching) {
        // The slot takes no writer while an image is armed, a check is pending or a
        // session holds it (fw_slot.c's begin()): the fetch fails to start, as the port
        // reports it.
        n->last_fetch_end_ms = n->uptime_ms;
        fw_trial_fetched(&n->t, false, n->uptime_ms);
        see_state(n);
        return false;
      }
      begin(n);
      n->fetch_running = true;
      n->fetch_end_ms = n->uptime_ms + FETCH_MS;
      n->fetch_version = n->t.rec.prev_version;
      return step(n, sc);
    case FW_TRIAL_DO_INSTALL:
      if (n->slot_armed != n->t.rec.prev_version) {
        FAIL("an install with v%.1f armed, not the previous core", (double)n->slot_armed);
      }
      n->policy_reboots++;
      n->installed_old = true;
      (void)commit(n, sc, n->t.rec.prev_version);
      return true;
    case FW_TRIAL_DO_DROP_STAGED: {  // the boot's drop failed: the port's tick runs the steps again
      boot_ctx_t ctx = {n, sc, false};
      fw_trial_boot_steps(&n->t, &BOOT_STEPS, &ctx);
      if (!ctx.reset && n->t.drop_staged && !g_drop_late) {
        FAIL("the drop failed twice in one boot");
      }
      return ctx.reset;
    }
  }
  FAIL("unknown action %d", (int)act);
}

// A core running with no record ended its trial only if a confirm cleared it:
// one whose record was dropped runs with no trial at all.
static end_t end_of(const node_t *n)
{
  if (n->running == NEW && !n->nv_present && n->confirmed == NEW) {
    return END_CONFIRMED;
  }
  if (n->running == last_good(n) && n->nv_present && n->nv.state == FW_TRIAL_REVERTED) {
    return END_REINSTALLED;
  }
  if (n->nv_present && n->nv.state == FW_TRIAL_AWAITING && n->running == NEW && n->slot_staged == THIRD &&
      n->third_from_goal) {
    return END_GOAL_ARMED;
  }
  // Awaiting on the core whose trial failed: the new one, or the third it committed.
  if (n->nv_present && n->nv.state == FW_TRIAL_AWAITING && n->running == n->nv.new_version &&
      (n->running == NEW || n->running == THIRD)) {
    return END_AWAITING;
  }
  if (n->running == OLD && !n->nv_present) {
    return END_UNCHANGED;
  }
  if (n->running == FIX && !n->nv_present && n->confirmed == FIX) {
    return END_RESCUED;
  }
  return 0;
}

static const char *end_name(end_t e)
{
  switch (e) {
    case END_CONFIRMED: return "confirmed-new";
    case END_REINSTALLED: return "reinstalled-previous";
    case END_AWAITING: return "awaiting-previous";
    case END_UNCHANGED: return "unchanged";
    case END_RESCUED: return "rescued-over-usb";
    case END_GOAL_ARMED: return "awaiting-behind-the-goal's-third";
    default: return "none";
  }
}

// What fails in this pass over the scenarios.
static const char *mode_name(void)
{
  static char name[48];
  if (g_commit_fails != 0) {
    snprintf(name, sizeof name, ", commit %d's trial record not writing", g_commit_fails);
    return name;
  }
  if (g_drop_late) {
    return ", each boot's drop failing past its restore";
  }
  return g_drop_fails ? ", each boot's first drop failing" : "";
}

// Run a scenario with resets after steps r0 and r1; return its step count.
static int run(const scenario_t *sc, int r0, int r1)
{
  node_t n;
  memset(&n, 0, sizeof n);
  n.reset_after[0] = r0;
  n.reset_after[1] = r1;
  snprintf(g_run, sizeof g_run, "%s, resets after steps %d and %d%s", sc->name, r0, r1, mode_name());
  n.running = OLD;
  boot(&n, sc);
  n.resets = 0;
  n.uptime_ms = 2u * FW_TRIAL_WINDOW_MS;  // the old core has run a while before the rollout reaches it
  // The gateway's rollout: the new core staged, armed, committed.
  arm(&n, NEW);
  while (!commit(&n, sc, NEW)) {
    // a reset before the commit's reboot: the rollout commits again
  }
  n.resets = 0;

  while (n.now_ms < SIM_MS) {
    (void)tick(&n, sc);
    // A trial that has settled stays settled: stop once the end state holds and nothing runs.
    end_t e = end_of(&n);
    if ((e == END_CONFIRMED || e == END_REINSTALLED || e == END_UNCHANGED || e == END_RESCUED) && !n.fetch_running &&
        !n.t.dirty &&
        n.now_ms > 2u * FW_TRIAL_WINDOW_MS) {
      break;
    }
  }
  end_t e = end_of(&n);
  // A third-core scenario tests the third core only if the commit of it happened.
  if (sc->third && !n.third_committed) {
    FAIL("the new core never committed the third");
  }
  // The known limit a scenario names in its ends (END_GOAL_ARMED): counted.
  g_known_limit_runs += e == END_GOAL_ARMED;
  if ((sc->ends & e) == 0) {
    FAIL("ended %s (running v%.1f, record %s)", end_name(e), (double)n.running,
         n.nv_present ? fw_trial_state_name((fw_trial_state_t)n.nv.state) : "none");
  }
  // A crash-looping core gets its boots and no more before the revert starts; its fetch then
  // runs in the next boot.
  if (sc->crash_ms != 0 && e == END_REINSTALLED && n.new_boots > (int)FW_TRIAL_MAX_BOOTS + 2 + n.injected) {
    FAIL("the new core booted %d times before it was replaced", n.new_boots);
  }
  // An install refused at its record is asked again: no reboot came of it.
  int refused = g_commit_fails != 0 && n.commits >= g_commit_fails;
  // One install, or as many as a bootloader that refuses the previous core is given: again after
  // each commit of the operator's core that a reset cut short, whose take-back reverts anew.
  int installs = sc->refused == OLD ? (int)FW_TRIAL_MAX_INSTALLS * (1 + (sc->usb ? n.injected : 0)) : 1;
  if (n.policy_reboots > installs + n.injected + refused) {
    FAIL("the policy rebooted the node %d times with %d resets injected", n.policy_reboots, n.injected);
  }
  if (e == END_AWAITING) {
    if (sc->refused != OLD && n.policy_reboots != 0) {
      FAIL("an awaiting node was rebooted by the policy");
    }
    if (sc->refused == OLD &&
        (!fw_trial_gave_up(&n.t) || n.fetch_running || n.slot_staged != 0.0f || n.slot_armed != 0.0f)) {
      FAIL("a node refused the previous core did not give up and free the slot (v%.1f staged)",
           (double)n.slot_staged);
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
      {FW_TRIAL_AWAITING, THIRD, false}, {FW_TRIAL_REVERTING, 0.0f, false}, {FW_TRIAL_ON_TRIAL, OLD, false},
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
  // One that commits itself again gets no new trial out of it: its boots count on.
  fw_trial_record_t twice = {FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, 1, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &twice, NEW);
  fw_trial_saved(&t);
  fw_trial_commit(&t, NEW, NEW);
  if (t.dirty || t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.boots != 2 || t.rec.from_boots != 0 ||
      t.rec.prev_version != OLD) {
    FAIL("a core on trial that commits itself started its trial over (boot %u)", (unsigned)t.rec.boots);
  }
  if (sizeof(fw_trial_record_t) != 16) {
    FAIL("the record is %zu bytes, not 16", sizeof(fw_trial_record_t));
  }
  printf("  ok: torn and foreign records are dropped; a second commit keeps the last good core\n");
}

// The boot steps fw_trial_boot_steps() asks for, in order: 'd' a drop, 's' a save.
typedef struct {
  fw_trial_t *t;
  char order[4];
  int n;
  bool drop_ok;
} steps_log_t;

static bool log_drop(void *p)
{
  steps_log_t *l = p;
  if (l->n < 3) {
    l->order[l->n++] = 'd';
  }
  return l->drop_ok;
}

static bool log_save(void *p)
{
  steps_log_t *l = p;
  if (l->n < 3) {
    l->order[l->n++] = 's';
  }
  fw_trial_saved(l->t);
  return true;
}

static const fw_trial_steps_t LOG_STEPS = {.drop_staged = log_drop, .save = log_save};

// A commit's reboot is not the install: the bootloader installs only at the
// reset the commit asks for, and may refuse the image then. A reset before it
// (in the reboot's delay), or a refused install, boots the running core again
// with the record the commit saved. That core drops a record naming a core
// that never ran, or, if it was itself on trial, takes its own trial back.
static void test_reset_before_install(void)
{
  snprintf(g_run, sizeof g_run, "a reset before the install");
  fw_trial_t t;

  // From no trial: the old core boots again and drops the record.
  fw_trial_boot(&t, NULL, OLD);
  fw_trial_commit(&t, NEW, OLD);
  fw_trial_saved(&t);
  fw_trial_record_t saved = t.rec;
  fw_trial_boot(&t, &saved, OLD);
  if (t.rec.state != FW_TRIAL_NONE) {
    FAIL("the old core kept a trial for a core that never ran");
  }

  // A core itself on trial that commits a third: it boots again and takes its
  // own trial back, its boots as they were plus this one, and the last
  // confirmed core still the previous.
  fw_trial_record_t first = {FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, 0, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &first, NEW);   // NEW on trial, its first boot
  fw_trial_saved(&t);
  fw_trial_commit(&t, THIRD, NEW);
  fw_trial_saved(&t);
  saved = t.rec;
  fw_trial_boot(&t, &saved, NEW);
  if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.new_version != NEW || t.rec.prev_version != OLD ||
      t.rec.boots != 2 || !t.dirty) {
    FAIL("a core on trial lost its own trial to a reset before the third core's install");
  }
  if (!t.drop_staged || t.drop_version != THIRD) {
    FAIL("a take-back did not ask for the drop of the third core's staged image (v%.1f)", (double)t.drop_version);
  }
  // The boot drops the third core's staged image, then saves the record.
  steps_log_t l = {&t, "", 0, true};
  fw_trial_boot_steps(&t, &LOG_STEPS, &l);
  if (strcmp(l.order, "ds") != 0 || t.drop_staged || t.dirty) {
    FAIL("a take-back's boot steps were \"%s\", not the drop, then the save", l.order);
  }
  // Its own trial runs on: past its window it reverts to the last confirmed core.
  if (fw_trial_next(&t, FW_TRIAL_WINDOW_MS, true, false) != FW_TRIAL_DO_SAVE || t.rec.state != FW_TRIAL_REVERTING ||
      t.rec.prev_version != OLD) {
    FAIL("a core on trial that took its trial back did not revert past its window");
  }
  // A drop that fails: no save, and the tick asks for the drop before anything else.
  fw_trial_boot(&t, &saved, NEW);
  steps_log_t f = {&t, "", 0, false};
  fw_trial_boot_steps(&t, &LOG_STEPS, &f);
  if (strcmp(f.order, "d") != 0 || !t.drop_staged || !t.dirty ||
      fw_trial_next(&t, FW_TRIAL_WINDOW_MS, true, false) != FW_TRIAL_DO_DROP_STAGED) {
    FAIL("a take-back whose drop failed did \"%s\", or its tick did not ask for the drop first", f.order);
  }
  // The tick runs the same steps again: the drop, then the save.
  steps_log_t r = {&t, "", 0, true};
  fw_trial_boot_steps(&t, &LOG_STEPS, &r);
  if (strcmp(r.order, "ds") != 0 || t.drop_staged || t.dirty) {
    FAIL("a take-back whose drop landed on the tick did \"%s\", not the drop, then the save", r.order);
  }
  // A commit while the drop is still owed gives it up: the slot's image is the one committed.
  fw_trial_boot(&t, &saved, NEW);
  steps_log_t c = {&t, "", 0, false};
  fw_trial_boot_steps(&t, &LOG_STEPS, &c);
  fw_trial_commit(&t, FIX, NEW);
  if (t.drop_staged || fw_trial_next(&t, 0, true, false) != FW_TRIAL_DO_SAVE || t.rec.new_version != FIX) {
    FAIL("a commit while a take-back's drop was owed left the drop owed");
  }
  // A confirm while the drop is still owed gives it up too: the core is good,
  // and its cleared record is saved at once, so a reset takes nothing back.
  fw_trial_boot(&t, &saved, NEW);
  steps_log_t k = {&t, "", 0, false};
  fw_trial_boot_steps(&t, &LOG_STEPS, &k);
  fw_trial_confirm(&t);
  if (t.drop_staged || t.rec.state != FW_TRIAL_NONE || fw_trial_next(&t, 0, true, false) != FW_TRIAL_DO_SAVE) {
    FAIL("a confirm while a take-back's drop was owed left the drop owed ahead of its save");
  }
  // ... and on its last boot, a reset before the install takes it past its boots.
  fw_trial_record_t last = {FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, FW_TRIAL_MAX_BOOTS - 1, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &last, NEW);
  fw_trial_saved(&t);
  fw_trial_commit(&t, THIRD, NEW);
  fw_trial_saved(&t);
  saved = t.rec;
  fw_trial_boot(&t, &saved, NEW);
  if (t.rec.state != FW_TRIAL_REVERTING || t.rec.new_version != NEW || t.rec.prev_version != OLD) {
    FAIL("a core on trial that took its trial back did not revert past its boots");
  }
  // The previous core booting before the third ran (flashed by other means) is
  // not the committing core: no trial to take back, nothing to drop.
  fw_trial_boot(&t, &saved, OLD);
  if (t.rec.state != FW_TRIAL_NONE || t.drop_staged) {
    FAIL("the previous core, booting before the third core ran, took a trial back");
  }

  // Once the third core runs, its trial is its own: the committing core's
  // boots are dropped, and a later boot of another core does not revive them.
  fw_trial_record_t on = {FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, 2, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &on, NEW);
  fw_trial_saved(&t);
  fw_trial_commit(&t, THIRD, NEW);
  fw_trial_saved(&t);
  saved = t.rec;
  fw_trial_boot(&t, &saved, THIRD);
  if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.new_version != THIRD || t.rec.boots != 1 || t.drop_staged) {
    FAIL("the third core did not boot on its own trial");
  }
  fw_trial_saved(&t);
  saved = t.rec;
  fw_trial_boot(&t, &saved, NEW);
  if (t.rec.state != FW_TRIAL_NONE) {
    FAIL("a core flashed over the third core's trial kept a trial");
  }
  printf("  ok: a reset before the install drops a trial for a core that never ran, or gives back a core's "
         "own trial\n");
}

// The tick's retry of a take-back's drop that failed at boot deletes the staged
// record only while it is still the take-back's: a record of another core, or
// an image another writer staged since the boot, even of the same core, is
// kept, and the drop is given up.
static void test_drop_retry(void)
{
  snprintf(g_run, sizeof g_run, "a take-back's drop retried on the tick");
  const scenario_t sc = {0};
  const struct {
    float at_boot;  // staged when NEW boots again: the cut-short commit's THIRD, or another core's
    float since;    // staged since the boot (0: nothing)
    float kept;     // staged after the retry
  } cases[] = {{THIRD, 0.0f, 0.0f}, {FIX, 0.0f, FIX}, {THIRD, FIX, FIX}, {THIRD, THIRD, THIRD}};
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    node_t n = {0};
    n.reset_after[0] = n.reset_after[1] = -1;
    n.running = NEW;
    n.nv_present = true;
    n.nv = (fw_trial_record_t){FW_TRIAL_MAGIC, FW_TRIAL_ON_TRIAL, 0, 0, 1, THIRD, OLD};  // NEW committed THIRD
    n.slot_staged = cases[i].at_boot;  // ... whose install was cut short
    g_drop_fails = true;
    boot(&n, &sc);  // NEW takes its trial back; the boot's drop fails
    g_drop_fails = false;
    if (!n.t.drop_staged || n.slot_staged != cases[i].at_boot || n.nv.new_version != THIRD) {
      FAIL("the boot's failed drop did not leave the drop owed and the record unsaved");
    }
    n.slot_checking = false;
    if (cases[i].since != 0.0f) {
      arm(&n, cases[i].since);
    }
    if (fw_trial_next(&n.t, TICK_MS, false, false) != FW_TRIAL_DO_DROP_STAGED) {
      FAIL("the tick did not ask for the drop again");
    }
    boot_ctx_t ctx = {&n, &sc, false};
    fw_trial_boot_steps(&n.t, &BOOT_STEPS, &ctx);
    if (n.t.drop_staged || n.slot_staged != cases[i].kept || n.nv.new_version != NEW || n.t.dirty) {
      FAIL("with v%.1f staged at the boot and v%.1f since, the retry left v%.1f (want v%.1f), drop %s, record v%.1f",
           (double)cases[i].at_boot, (double)cases[i].since, (double)n.slot_staged, (double)cases[i].kept,
           n.t.drop_staged ? "owed" : "done", (double)n.nv.new_version);
    }
  }
  printf("  ok: a take-back's drop retried on the tick deletes only its own staged commit\n");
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
  fw_trial_saved(&t);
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

// A core putting the previous core back that commits a third keeps the last
// good core as the previous: the third goes on trial against it, and the
// committing core, booting again before the third runs, reverts at once.
static void test_commit_while_reverting(void)
{
  snprintf(g_run, sizeof g_run, "a commit while reverting");
  const uint8_t states[] = {FW_TRIAL_REVERTING, FW_TRIAL_AWAITING};
  for (size_t i = 0; i < sizeof states; i++) {
    fw_trial_t t;
    fw_trial_record_t rec = {FW_TRIAL_MAGIC, states[i], 1, 2, 0, NEW, OLD};
    fw_trial_boot(&t, &rec, NEW);
    fw_trial_saved(&t);
    fw_trial_commit(&t, THIRD, NEW);
    if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.new_version != THIRD || t.rec.prev_version != OLD ||
        t.rec.boots != 0 || !t.dirty) {
      FAIL("a %s core's commit of a third lost the last good core", fw_trial_state_name((fw_trial_state_t)states[i]));
    }
    fw_trial_saved(&t);
    fw_trial_record_t saved = t.rec;
    fw_trial_boot(&t, &saved, THIRD);
    if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.new_version != THIRD || t.rec.prev_version != OLD ||
        t.rec.boots != 1) {
      FAIL("the third core committed while reverting did not boot on trial against the last good core");
    }
    fw_trial_boot(&t, &saved, NEW);
    if (t.rec.state != FW_TRIAL_REVERTING || t.rec.new_version != NEW || t.rec.prev_version != OLD ||
        !t.drop_staged || fw_trial_next(&t, 0, true, false) != FW_TRIAL_DO_DROP_STAGED) {
      FAIL("a %s core booting again before its third ran did not take its trial back and revert",
           fw_trial_state_name((fw_trial_state_t)states[i]));
    }
    // Committing the running core again changes nothing: the revert goes on.
    fw_trial_boot(&t, &rec, NEW);
    fw_trial_saved(&t);
    fw_trial_record_t before = t.rec;
    fw_trial_commit(&t, NEW, NEW);
    fw_trial_rebooting(&t);  // not an install of the previous core: none counted
    if (memcmp(&t.rec, &before, sizeof before) != 0 || t.dirty) {
      FAIL("a %s core's commit of itself changed its record", fw_trial_state_name((fw_trial_state_t)states[i]));
    }
  }
  printf("  ok: a commit while reverting keeps the last good core as the previous\n");
}

static unsigned installs(const fw_trial_t *t)
{
  return t->rec.from_boots & ~FW_TRIAL_COMMIT_MARK;
}

// The previous core's installs are counted as the node reboots into each; the boot after the last one gives
// up, and every other end of the revert starts the next one's count at 0.
static void test_install_count(void)
{
  snprintf(g_run, sizeof g_run, "the previous core's installs");
  const uint8_t states[] = {FW_TRIAL_REVERTING, FW_TRIAL_AWAITING};
  for (size_t i = 0; i < sizeof states; i++) {
    fw_trial_t t;
    fw_trial_record_t rec = {FW_TRIAL_MAGIC, states[i], 0, 1, 0, NEW, OLD};
    for (unsigned k = 1; k <= FW_TRIAL_MAX_INSTALLS; k++) {
      fw_trial_boot(&t, &rec, NEW);
      fw_trial_saved(&t);
      if (fw_trial_gave_up(&t) || t.drop_staged || fw_trial_next(&t, 0, true, true) != FW_TRIAL_DO_INSTALL) {
        FAIL("install %u of %u was not asked for", k, FW_TRIAL_MAX_INSTALLS);
      }
      fw_trial_record_t held = t.rec;
      fw_trial_commit(&t, OLD, NEW);
      if (memcmp(&t.rec, &held, sizeof held) == 0) {
        FAIL("install %u's record is the one NVM holds, so its save writes nothing", k);
      }
      if (!t.dirty || installs(&t) != k - 1u) {
        FAIL("install %u was not written before its reboot, or counted before it", k);
      }
      fw_trial_saved(&t);
      // Resets in that wait, however many, use up no install.
      for (int cut = 0; cut < 10; cut++) {
        rec = t.rec;
        fw_trial_boot(&t, &rec, NEW);
        fw_trial_saved(&t);
        fw_trial_commit(&t, OLD, NEW);
        fw_trial_saved(&t);
      }
      fw_trial_rebooting(&t);
      if (!t.dirty || installs(&t) != k) {
        FAIL("install %u was not counted as the node rebooted into it", k);
      }
      rec = t.rec;
    }
    // The last install may be the one that lands.
    fw_trial_boot(&t, &rec, OLD);
    if (t.rec.state != FW_TRIAL_REVERTED || t.rec.from_boots != 0) {
      FAIL("the previous core, installed on the last try, is not REVERTED with no count left");
    }
    fw_trial_boot(&t, &rec, NEW);
    steps_log_t l = {&t, "", 0, true};
    if (!fw_trial_gave_up(&t) || t.drop_version != OLD) {
      FAIL("a revert past its installs did not give up its staged image (v%.1f)", (double)t.drop_version);
    }
    fw_trial_boot_steps(&t, &LOG_STEPS, &l);
    if (strcmp(l.order, "ds") != 0) {
      FAIL("a give-up's boot steps were \"%s\", not the drop, then the save", l.order);
    }
    rec = t.rec;
    fw_trial_boot(&t, &rec, NEW);
    if (!fw_trial_gave_up(&t) || t.drop_staged || t.dirty ||
        fw_trial_next(&t, FW_TRIAL_WINDOW_MS, true, true) != FW_TRIAL_DO_NOTHING ||
        fw_trial_report(&t) != FW_TRIAL_REPORT_REVERT_PENDING) {
      FAIL("a node that gave up acts again at its next boot");
    }
    // It acts on no goal, as any node awaiting; but the refused core, armed again by other means,
    // follows the goal as any image does.
    if (!fw_trial_owns_goal(&t, NEW) || !fw_trial_owns_goal(&t, THIRD) || fw_trial_keeps_armed(&t, OLD)) {
      FAIL("a node that gave up acts on a goal, or holds the refused image armed");
    }
    // A third core an operator commits goes on trial against the last good one.
    fw_trial_commit(&t, THIRD, NEW);
    fw_trial_rebooting(&t);
    if (t.rec.state != FW_TRIAL_ON_TRIAL || t.rec.new_version != THIRD || t.rec.prev_version != OLD) {
      FAIL("a third core committed after the give-up is not on trial against the last good core");
    }
    fw_trial_boot(&t, &rec, NEW);
    // An operator's own commit of the previous core is not the policy's: the record stands.
    fw_trial_commit(&t, OLD, NEW);
    fw_trial_rebooting(&t);
    if (!fw_trial_gave_up(&t)) {
      FAIL("a commit after the give-up started the installs over");
    }
    fw_trial_boot(&t, &rec, NEW);
    fw_trial_confirm(&t);
    if (t.rec.state != FW_TRIAL_NONE) {
      FAIL("a node that gave up does not confirm");
    }
  }
  // A fetch that arrives but whose install the slot refuses, with no reboot: each next one waits longer.
  fw_trial_t t;
  fw_trial_record_t rec = {FW_TRIAL_MAGIC, FW_TRIAL_REVERTING, 0, 0, 0, NEW, OLD};
  fw_trial_boot(&t, &rec, NEW);
  uint32_t now = 0;
  for (uint8_t k = 1; k <= 4; k++) {
    if (fw_trial_next(&t, now, true, false) != FW_TRIAL_DO_SAVE) {
      FAIL("fetch %u was not counted when its wait ended", (unsigned)k);
    }
    fw_trial_saved(&t);
    if (fw_trial_next(&t, now, true, false) != FW_TRIAL_DO_FETCH) {
      FAIL("fetch %u did not start", (unsigned)k);
    }
    fw_trial_fetched(&t, true, now);
    now += fw_trial_backoff_ms(k);
    if (fw_trial_next(&t, now - 1u, true, false) != FW_TRIAL_DO_NOTHING) {
      FAIL("the fetch after %u that never installed did not wait its backoff", (unsigned)k);
    }
  }
  printf("  ok: the previous core's installs are counted, and given up when the bootloader refuses them\n");
}

int main(void)
{
  printf("fw_trial:\n");
  long runs = 0;
  for (int fails = 0; fails < 6; fails++) {
    g_drop_fails = fails == 1;
    g_drop_late = fails == 5;
    g_commit_fails = fails > 1 && fails < 5 ? fails - 1 : 0;   // the rollout's commit, the next, the one after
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
      printf("  ok: %s (%d steps; a reset after each, and after each pair of the first %d)%s\n", sc->name, steps,
             pairs, mode_name());
    }
  }
  g_drop_late = false;
  test_goal_after_revert();
  test_keeps_armed();
  test_records();
  test_outgoing_core();
  test_reset_before_install();
  test_drop_retry();
  test_commit_while_reverting();
  test_install_count();
  for (unsigned st = 0; st < FW_TRIAL_STATE_COUNT; st++) {
    if ((g_states_seen & (1u << st)) == 0) {
      snprintf(g_run, sizeof g_run, "coverage");
      FAIL("no run reached state %s", fw_trial_state_name((fw_trial_state_t)st));
    }
  }
  for (unsigned a = FW_TRIAL_DO_NOTHING; a <= FW_TRIAL_DO_DROP_STAGED; a++) {
    if ((g_actions_seen & (1u << a)) == 0) {
      snprintf(g_run, sizeof g_run, "coverage");
      FAIL("no run asked for action %u", a);
    }
  }
  if (g_commits_refused == 0) {
    snprintf(g_run, sizeof g_run, "coverage");
    FAIL("no run refused a commit");
  }
  printf("  ok: %ld runs reached every state and every action; %ld commits refused at their record; %ld ended behind "
         "the third the goal armed again, a known limit\n",
         runs, g_commits_refused, g_known_limit_runs);
  return 0;
}
