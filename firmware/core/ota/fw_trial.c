// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A new core on trial, and the previous one put back (fw_trial.h). */

#include "fw_trial.h"

#include <string.h>

#include "fw_slot.h"

static void set_state(fw_trial_t *t, fw_trial_state_t state)
{
  t->rec.state = (uint8_t)state;
  t->dirty = true;
}

static void clear(fw_trial_t *t)
{
  memset(&t->rec, 0, sizeof t->rec);
  set_state(t, FW_TRIAL_NONE);
}

static bool reverting(const fw_trial_t *t)
{
  return t->rec.state == FW_TRIAL_REVERTING || t->rec.state == FW_TRIAL_AWAITING;
}

// A reverting record's installs of the previous core, without its mark.
static uint8_t installs(const fw_trial_t *t)
{
  return (uint8_t)(t->rec.from_boots & ~FW_TRIAL_COMMIT_MARK);
}

bool fw_trial_gave_up(const fw_trial_t *t)
{
  return reverting(t) && installs(t) > FW_TRIAL_MAX_INSTALLS;
}

// An awaiting node's boots per fetch made at once after boot: 1 at first,
// doubling with each failure past the ones that made it wait, up to 64.
static uint8_t boots_between(uint8_t fails)
{
  uint8_t over = fails > FW_TRIAL_FETCH_FAILS ? (uint8_t)(fails - FW_TRIAL_FETCH_FAILS) : 0;
  return (uint8_t)(1u << (over < 6 ? over : 6));
}

uint32_t fw_trial_backoff_ms(uint8_t fails)
{
  uint32_t ms = FW_TRIAL_BACKOFF_MS;
  for (uint8_t i = 0; i < fails && ms < FW_TRIAL_BACKOFF_MAX_MS; i++) {
    ms *= 2u;
  }
  return ms < FW_TRIAL_BACKOFF_MAX_MS ? ms : FW_TRIAL_BACKOFF_MAX_MS;
}

void fw_trial_boot(fw_trial_t *t, const fw_trial_record_t *saved, float running)
{
  memset(t, 0, sizeof *t);
  if (saved == NULL) {
    return;
  }
  if (saved->magic != FW_TRIAL_MAGIC || saved->state == FW_TRIAL_NONE || saved->state >= FW_TRIAL_STATE_COUNT) {
    clear(t);  // a record from another layout, or a torn one: nothing to act on
    return;
  }
  t->rec = *saved;
  // A boot's first fetch starts as soon as it can: a core that crashes soon
  // after boot must still get a whole fetch in. Within a boot the backoff
  // spaces fetches; across the boots of an awaiting node, a fetch is made on
  // one boot in 1, 2, 4 ... up to 64 (boots_between()).
  t->next_fetch_ms = 0;

  bool on_new = fw_version_eq(running, t->rec.new_version);
  bool on_prev = fw_version_eq(running, t->rec.prev_version);
  switch ((fw_trial_state_t)t->rec.state) {
    case FW_TRIAL_ON_TRIAL:
      if (!on_new && t->rec.from_boots != 0 && !on_prev && running > 0.0f) {
        // The core on trial that committed the new one, booting again before
        // the new one ran (a reset before the commit's reboot, or an install
        // refused): its own trial goes on, this boot counted after its others.
        // The record does not name the committing core, so a third core
        // flashed by other means in that moment takes this trial over.
        t->drop_version = t->rec.new_version;
        t->rec.new_version = running;
        t->rec.boots = t->rec.from_boots;
        t->drop_staged = true;
      } else if (!on_new) {
        clear(t);  // the new core never ran (its install failed), or another was flashed over it
        return;
      }
      t->rec.from_boots = 0;
      if (t->rec.boots < UINT8_MAX) {
        t->rec.boots++;
      }
      if (t->rec.boots > FW_TRIAL_MAX_BOOTS) {
        t->rec.fetch_fails = 0;
        set_state(t, FW_TRIAL_REVERTING);
      } else {
        t->dirty = true;
      }
      return;
    case FW_TRIAL_REVERTING:
    case FW_TRIAL_AWAITING:
      if (on_prev) {
        t->rec.boots = 0;
        t->rec.fetch_fails = 0;
        t->rec.from_boots = 0;
        set_state(t, FW_TRIAL_REVERTED);
      } else if (!on_new) {
        clear(t);
      } else if (fw_trial_gave_up(t)) {
        return;  // nothing to count: no fetch and no install follows
      } else if (installs(t) == FW_TRIAL_MAX_INSTALLS) {
        // Every install booted this core again: the bootloader refuses the
        // previous one. Its staged image would be armed and installed again at
        // each boot, for good, so it goes, and the node stays as it is.
        t->drop_version = t->rec.prev_version;
        t->drop_staged = true;
        t->rec.from_boots++;
        t->rec.boots = 0;
        set_state(t, FW_TRIAL_AWAITING);
      } else if (t->rec.state == FW_TRIAL_REVERTING && t->rec.fetch_fails >= FW_TRIAL_FETCH_FAILS) {
        t->rec.boots = 0;
        set_state(t, FW_TRIAL_AWAITING);  // its fetches were cut short by resets
      } else if (t->rec.state == FW_TRIAL_AWAITING) {
        if (t->rec.boots < UINT8_MAX) {
          t->rec.boots++;  // boots since its last fetch
        }
        t->dirty = true;
        if (t->rec.boots < boots_between(t->rec.fetch_fails)) {
          t->next_fetch_ms = fw_trial_backoff_ms(t->rec.fetch_fails);
        }
      }
      // On the new core still: no boot is counted, so the trial never resets the node.
      return;
    case FW_TRIAL_REVERTED:
      if (!on_prev) {
        clear(t);
      }
      return;
    default:
      clear(t);
      return;
  }
}

void fw_trial_boot_steps(fw_trial_t *t, const fw_trial_steps_t *steps, void *ctx)
{
  if (t->drop_staged) {
    if (!steps->drop_staged(ctx)) {
      return;  // still staged: no save until it is gone (fw_trial_next())
    }
    t->drop_staged = false;
  }
  if (t->dirty) {
    (void)steps->save(ctx);  // not written: the tick saves it
  }
}

void fw_trial_commit(fw_trial_t *t, float version, float running)
{
  t->committed = true;
  t->drop_staged = false;  // the slot's image now is the one committed: nothing of the take-back's to drop
  if (reverting(t) && fw_version_eq(version, t->rec.prev_version)) {
    // The revert's own install: its record stands until the previous core
    // runs. Its mark changes at each commit, so that the save writes (NVM
    // skips a write of the bytes it holds) and an NVM that takes no write
    // refuses the commit: the install could not be counted either.
    t->installing = true;
    t->rec.from_boots ^= FW_TRIAL_COMMIT_MARK;
    t->dirty = true;
    return;
  }
  if ((t->rec.state == FW_TRIAL_ON_TRIAL || reverting(t)) && fw_version_eq(version, running)) {
    return;  // the same core again: its trial, with the boots it has had, or its revert goes on when it boots
  }
  if (t->rec.state == FW_TRIAL_ON_TRIAL || reverting(t)) {
    // A core on trial, or one putting the previous core back, that commits
    // another keeps the last good one as the previous, and its own boots
    // until the new one runs: booting again before that, it takes its own
    // trial back (fw_trial_boot()). A reverting core's are its full count,
    // so it reverts again at once.
    t->rec.from_boots = t->rec.state == FW_TRIAL_ON_TRIAL ? t->rec.boots : FW_TRIAL_MAX_BOOTS;
    set_state(t, FW_TRIAL_ON_TRIAL);
    t->rec.new_version = version;
    t->rec.boots = 0;
    t->rec.fetch_fails = 0;
    t->dirty = true;
    return;
  }
  if (running <= 0.0f || fw_version_eq(version, running)) {
    if (t->rec.state != FW_TRIAL_NONE) {
      clear(t);
    }
    return;  // no previous core to name, or nothing would change
  }
  memset(&t->rec, 0, sizeof t->rec);
  t->rec.magic = FW_TRIAL_MAGIC;
  t->rec.new_version = version;
  t->rec.prev_version = running;
  set_state(t, FW_TRIAL_ON_TRIAL);
}

void fw_trial_rebooting(fw_trial_t *t)
{
  if (t->installing && reverting(t) && installs(t) < FW_TRIAL_MAX_INSTALLS) {
    t->rec.from_boots++;
    t->dirty = true;
  }
}

void fw_trial_confirm(fw_trial_t *t)
{
  if (t->committed) {
    return;  // the core being replaced, waiting for its reboot: not the one the record names
  }
  // A late confirm also cancels a revert: a core that reaches the gateway is good.
  if (t->rec.state == FW_TRIAL_ON_TRIAL || reverting(t)) {
    clear(t);
    t->drop_staged = false;  // a good core needs no take-back: its cleared record is saved first
  }
}

fw_trial_do_t fw_trial_next(fw_trial_t *t, uint32_t now_ms, bool can_fetch, bool prev_armed)
{
  if (t->drop_staged) {
    return FW_TRIAL_DO_DROP_STAGED;  // the boot's drop failed: before any save (fw_trial_boot_steps())
  }
  if (t->dirty) {
    return FW_TRIAL_DO_SAVE;
  }
  if (t->committed) {
    return FW_TRIAL_DO_NOTHING;  // the reboot comes next; the outgoing core's uptime is not the trial's
  }
  if (t->rec.state == FW_TRIAL_ON_TRIAL && now_ms >= FW_TRIAL_WINDOW_MS) {
    t->rec.fetch_fails = 0;
    set_state(t, FW_TRIAL_REVERTING);
    return FW_TRIAL_DO_SAVE;
  }
  if (!reverting(t) || fw_trial_gave_up(t)) {
    return FW_TRIAL_DO_NOTHING;
  }
  if (prev_armed && !t->fetching) {
    return FW_TRIAL_DO_INSTALL;
  }
  if (t->fetch_counted) {
    // The attempt is in NVM before it starts, so one a reset cuts short still counts.
    t->fetch_counted = false;
    t->fetching = true;
    t->fetches++;
    return FW_TRIAL_DO_FETCH;
  }
  if (!t->fetching && can_fetch && now_ms >= t->next_fetch_ms) {
    if (t->rec.fetch_fails < UINT8_MAX) {
      t->rec.fetch_fails++;
    }
    if (t->rec.state == FW_TRIAL_AWAITING) {
      t->rec.boots = 0;
    }
    t->fetch_counted = true;
    t->dirty = true;
    return FW_TRIAL_DO_SAVE;
  }
  return FW_TRIAL_DO_NOTHING;
}

void fw_trial_saved(fw_trial_t *t)
{
  t->dirty = false;
}

void fw_trial_fetched(fw_trial_t *t, bool ok, uint32_t now_ms)
{
  if (!t->fetching) {
    return;
  }
  t->fetching = false;
  if (!reverting(t)) {
    return;  // confirmed while it ran
  }
  if (ok) {
    // The slot now holds it armed (prev_armed) and its install reboots the
    // node. Should the slot not, or refuse the commit, the next fetch waits the
    // backoff that the fetches so far have earned.
    t->next_fetch_ms = now_ms + fw_trial_backoff_ms(t->rec.fetch_fails);
    return;
  }
  // Counted when it started; the next waits the backoff that count has earned.
  t->next_fetch_ms = now_ms + fw_trial_backoff_ms(t->rec.fetch_fails);
  if (t->rec.state == FW_TRIAL_REVERTING && t->rec.fetch_fails >= FW_TRIAL_FETCH_FAILS) {
    t->rec.boots = 0;
    set_state(t, FW_TRIAL_AWAITING);
  }
}

bool fw_trial_owns_goal(fw_trial_t *t, float goal)
{
  if (reverting(t)) {
    return true;
  }
  if (t->rec.state != FW_TRIAL_REVERTED) {
    return false;
  }
  if (goal == 0.0f || fw_version_eq(goal, t->rec.new_version) || fw_version_eq(-goal, t->rec.new_version)) {
    return true;  // refused while the goal names the version that was reverted
  }
  clear(t);  // a goal for another version: the operator has moved on
  return false;
}

bool fw_trial_keeps_armed(const fw_trial_t *t, float armed)
{
  return reverting(t) && !fw_trial_gave_up(t) && armed > 0.0f && fw_version_eq(armed, t->rec.prev_version);
}

fw_trial_report_t fw_trial_report(const fw_trial_t *t)
{
  switch ((fw_trial_state_t)t->rec.state) {
    case FW_TRIAL_REVERTED:
      return FW_TRIAL_REPORT_REVERTED;
    case FW_TRIAL_AWAITING:
      return FW_TRIAL_REPORT_REVERT_PENDING;
    default:
      return FW_TRIAL_REPORT_NONE;
  }
}

const char *fw_trial_state_name(fw_trial_state_t state)
{
  static const char *const names[FW_TRIAL_STATE_COUNT] = {
      "none", "on-trial", "reverting", "awaiting-previous", "reverted",
  };
  return state < FW_TRIAL_STATE_COUNT ? names[state] : "?";
}
