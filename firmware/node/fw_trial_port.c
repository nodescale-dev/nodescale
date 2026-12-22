// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The self-recovery policy on the chip the core runs on (fw_trial_port.h). */

#include "fw_trial_port.h"

#include <stdio.h>

#include "app.h"
#include "app_log.h"
#include "device_config.h"
#include "features.h"
#include "fw_fetch.h"
#include "fw_slot_owner.h"
#include "fw_target.h"
#include "fw_trial.h"
#include "log_ring.h"
#include "net_core.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "tftp_get.h"

#define TICK_MS 1000
#define READ_TRIES 3   /* reads of the record at boot before it is left for the next one */

static fw_trial_t s_trial;

// True when the record in NVM is the one in RAM.
static bool save(void)
{
  Ecode_t err;
  if (s_trial.rec.state == FW_TRIAL_NONE) {
    err = nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_FW_TRIAL);
    if (err == ECODE_NVM3_ERR_KEY_NOT_FOUND) {
      err = ECODE_NVM3_OK;
    }
  } else {
    err = nvm3_writeData(nvm3_defaultHandle, NV_KEY_FW_TRIAL, &s_trial.rec, sizeof s_trial.rec);
  }
  if (err != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the core's trial record did not write (0x%lx)\n", (unsigned long)err);
    return false;  // still dirty: the next tick tries again
  }
  fw_trial_saved(&s_trial);
  return true;
}

static uint32_t uptime_ms(void)
{
  return (uint32_t)get_system_time_ms();
}

static void fetched(fw_fetch_result_t result)
{
  app_log_info("Self-recovery: fetching v%.1f %s\n", (double)s_trial.rec.prev_version, fw_fetch_result_name(result));
  fw_trial_fetched(&s_trial, result == FW_FETCH_OK, uptime_ms());
}

static void report(node_properties_t *w)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), w);
  switch (fw_trial_report(&s_trial)) {
    case FW_TRIAL_REPORT_REVERTED:
      *self.sta = FW_OTA_ERROR;
      *self.err = FW_OTA_ERR_REVERTED;
      break;
    case FW_TRIAL_REPORT_REVERT_PENDING:
      if (!s_trial.fetching) {
        *self.sta = FW_OTA_ERROR;
        *self.err = FW_OTA_ERR_REVERT_PENDING;
      }
      break;
    default:
      break;
  }
}

// The drop of a take-back, or of a revert given up: the commit this core made never installed, and its
// image, still staged, goes before the boot's restore arms it again, so a
// revert can fetch the previous core. True once there is nothing of that
// commit's to drop (a record that is not its, or one staged since the boot, is
// kept); false while a read or the delete fails.
static bool drop_staged(void *ctx)
{
  (void)ctx;
  if (!fw_slot_drop_staged(s_trial.drop_version)) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: trial take-back drop failed\n");
    return false;
  }
  if (!fw_trial_gave_up(&s_trial)) {  // the boot says that a revert was given up
    core_log(APP_LOG_LEVEL_WARNING, "Self-recovery: core v%.1f took its trial back\n",
             (double)FW_MAIN_VERSION);
  }
  return true;
}

static bool save_step(void *ctx)
{
  (void)ctx;
  save();
  return !s_trial.dirty;
}

// The steps the policy runs in its order (fw_trial_boot_steps()), at boot and
// when the tick is asked for the drop again.
static const fw_trial_steps_t s_steps = {
  .drop_staged = drop_staged,
  .save = save_step,
};

static void tick(void *arg)
{
  (void)arg;
  node_properties_t *w = features_get_node();
  fw_image_target_t self = fw_target_applied(FW_APPLY_SELF)->target;
  float fed_cur = *fw_target_props(fw_target_applied(FW_APPLY_FED), w).cur;
  fw_trial_state_t before = (fw_trial_state_t)s_trial.rec.state;

  // The confirm: the radio chip answered on the coprocessor link (its version came in
  // the link's hello) and the gateway acknowledged the registration. The tick also runs
  // in a commit's reboot delay, on the core being replaced: the policy then does nothing.
  if ((before == FW_TRIAL_ON_TRIAL || before == FW_TRIAL_REVERTING || before == FW_TRIAL_AWAITING) &&
      fed_cur != 0.0f && net_core_registered()) {
    fw_trial_confirm(&s_trial);
    if ((fw_trial_state_t)s_trial.rec.state == FW_TRIAL_NONE) {
      app_log_info("Self-recovery: core v%.1f confirmed\n", (double)FW_MAIN_VERSION);
    }
  }

  net_addr_t gateway;
  bool have_gateway = net_core_gateway(&gateway);
  bool can_fetch = have_gateway && !fw_fetch_active() && !fw_slot_held() && !fw_slot_check_pending();
  float prev = s_trial.rec.prev_version;
  bool prev_armed = prev > 0.0f && fw_version_eq(fw_slot_armed_version(), prev);

  switch (fw_trial_next(&s_trial, uptime_ms(), can_fetch, prev_armed)) {
    case FW_TRIAL_DO_NOTHING:
      break;
    case FW_TRIAL_DO_DROP_STAGED:
      fw_trial_boot_steps(&s_trial, &s_steps, NULL);  // the boot's drop failed: the same steps again
      break;
    case FW_TRIAL_DO_SAVE:
      save();
      break;
    case FW_TRIAL_DO_FETCH: {
      char name[TFTP_GET_FILENAME_MAX];
      fw_fetch_filename(name, sizeof name, self, prev);
      app_log_info("Self-recovery: fetching the previous core %s (attempt %u)\n", name,
                   (unsigned)s_trial.rec.fetch_fails);
      if (!fw_fetch_start(self, prev, &gateway, fetched)) {
        fw_trial_fetched(&s_trial, false, uptime_ms());
      }
      break;
    }
    case FW_TRIAL_DO_INSTALL:
      app_log_info("Self-recovery: reinstalling the previous core v%.1f\n", (double)prev);
      (void)fw_slot_commit_if_armed(prev);  // refused now (a check pending), asked again next tick
      break;
  }
  if ((fw_trial_state_t)s_trial.rec.state != before) {
    log_ring_put(APP_LOG_LEVEL_WARNING, LOG_SRC_CORE, "self-recovery: %s -> %s\n", fw_trial_state_name(before),
                 fw_trial_state_name((fw_trial_state_t)s_trial.rec.state));
  }
  report(w);
}

// Reads the record NV holds: true with it in @p rec, one of another length
// with no magic, for the policy to drop. False with none, or with one that
// does not read: that says nothing of the trial, so the record stays for the
// next boot to act on, and this one runs with no trial (a core committed in it
// goes on trial in that record's place).
static bool load(fw_trial_record_t *rec)
{
  uint32_t type;
  size_t len;
  Ecode_t err = ECODE_NVM3_OK;
  for (int i = 0; i < READ_TRIES; i++) {
    err = nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_TRIAL, &type, &len);
    if (err == ECODE_NVM3_ERR_KEY_NOT_FOUND) {
      return false;
    }
    if (err == ECODE_NVM3_OK && len != sizeof *rec) {
      rec->magic = 0;
      return true;
    }
    if (err == ECODE_NVM3_OK) {
      err = nvm3_readData(nvm3_defaultHandle, NV_KEY_FW_TRIAL, rec, sizeof *rec);
    }
    if (err == ECODE_NVM3_OK) {
      return true;
    }
  }
  core_log(APP_LOG_LEVEL_ERROR, "ERROR: trial record not read (0x%lx)\n", (unsigned long)err);
  return false;
}

void fw_trial_port_init(void)
{
  fw_trial_record_t rec;
  bool present = load(&rec);
  fw_trial_boot(&s_trial, present ? &rec : NULL, FW_MAIN_VERSION);
  fw_trial_boot_steps(&s_trial, &s_steps, NULL);  // the policy's order, host-tested
  switch ((fw_trial_state_t)s_trial.rec.state) {
    case FW_TRIAL_ON_TRIAL:
      app_log_info("Self-recovery: core v%.1f on trial, boot %u of %u\n", (double)FW_MAIN_VERSION,
                   (unsigned)s_trial.rec.boots, (unsigned)FW_TRIAL_MAX_BOOTS);
      break;
    case FW_TRIAL_REVERTING:
    case FW_TRIAL_AWAITING:
      if (fw_trial_gave_up(&s_trial)) {
        core_log(APP_LOG_LEVEL_ERROR, "ERROR: v%.1f stays: v%.1f not installed in %u tries\n",
                 (double)FW_MAIN_VERSION, (double)s_trial.rec.prev_version, (unsigned)FW_TRIAL_MAX_INSTALLS);
        break;
      }
      core_log(APP_LOG_LEVEL_WARNING, "Self-recovery: core v%.1f never confirmed; putting back v%.1f\n",
               (double)FW_MAIN_VERSION, (double)s_trial.rec.prev_version);
      break;
    case FW_TRIAL_REVERTED:
      core_log(APP_LOG_LEVEL_WARNING, "Self-recovery: v%.1f reinstalled; v%.1f is refused while the goal names it\n",
               (double)FW_MAIN_VERSION, (double)s_trial.rec.new_version);
      break;
    default:
      break;
  }
  if (register_periodic_event(tick, TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the self-recovery tick did not start\n");
  }
}

bool fw_trial_port_committing(float version)
{
  fw_trial_t before = s_trial;
  fw_trial_commit(&s_trial, version, FW_MAIN_VERSION);
  if (s_trial.dirty && !save()) {
    // The new core's first boot must find the record, so there is no reboot.
    // A failed write leaves the object in NVM as it was: so is the trial.
    s_trial = before;
    return false;
  }
  return true;
}

void fw_trial_port_rebooting(void)
{
  fw_trial_rebooting(&s_trial);
  if (s_trial.dirty) {
    (void)save();
  }
}

void fw_trial_port_show(void)
{
  const fw_trial_record_t *r = &s_trial.rec;
  if (r->state == FW_TRIAL_NONE) {
    printf("\r\ntrial: none");
    return;
  }
  printf("\r\ntrial: %s, v%.1f (previous v%.1f), boot %u, %u fetches (%lu this boot)%s",
         fw_trial_state_name((fw_trial_state_t)r->state), (double)r->new_version, (double)r->prev_version,
         (unsigned)r->boots, (unsigned)r->fetch_fails, (unsigned long)s_trial.fetches,
         s_trial.fetching ? ", fetching" : fw_trial_gave_up(&s_trial) ? ", given up" : "");
}

bool fw_trial_port_owns_goal(float goal)
{
  return fw_trial_owns_goal(&s_trial, goal);
}

bool fw_trial_port_keeps_armed(float armed)
{
  return fw_trial_keeps_armed(&s_trial, armed);
}

bool fw_trial_port_drop_owed(void)
{
  return s_trial.drop_staged;
}
