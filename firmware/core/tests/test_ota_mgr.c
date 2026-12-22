// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The OTA manager's tick (node/ota_mgr.c) with the trial's real port
// (node/fw_trial_port.c) and policy (ota/fw_trial.c), and the slot
// (fw_slot_owner.h) stubbed: a goal that does not name the armed image disarms
// it, except the previous core a revert fetched, which the trial holds for its
// install. Then a core delta's fetch: what gives the delta up for the whole
// image, and what tries it again.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../node/ota_mgr.c"
#include "device_config.h"
#include "fw_trial.h"

// The core that runs is the one a trial names as new.
#define NEW FW_MAIN_VERSION
#define OLD (FW_MAIN_VERSION - 0.1f)
#define THIRD (FW_MAIN_VERSION + 0.1f)

static int s_failures;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("test_ota_mgr: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      s_failures++;                                                    \
    }                                                                  \
  } while (0)

// ------------------------------------------------------------- the stubs

// The slot: the image armed, and what disarmed it.
static float s_armed;
static int s_disarms;

float fw_slot_armed_version(void) { return s_armed; }
void fw_slot_disarm_for(float goal)
{
  goal = fabsf(goal);
  if (goal == 0.0f || s_armed <= 0.0f || fw_version_eq(goal, s_armed)) {
    return;
  }
  s_armed = 0.0f;
  s_disarms++;
}
static int s_polls;
void fw_slot_poll(void) { s_polls++; }
bool fw_slot_committing(void) { return false; }
bool fw_slot_held(void) { return false; }
bool fw_slot_check_pending(void) { return false; }
bool fw_slot_commit_if_armed(float version) { (void)version; return false; }
void fw_slot_delta_goal_seen(float goal, float cur) { (void)goal; (void)cur; }
void fw_slot_retire_coproc_if_running(float cur, float goal) { (void)cur; (void)goal; }
float fw_slot_coproc_staged_version(void) { return 0.0f; }
static bool s_delta_refused = true;   // the slot's refusal of the goal's delta
bool fw_slot_delta_wanted(float version) { (void)version; return !s_delta_refused; }
void fw_slot_delta_refuse(float version) { (void)version; s_delta_refused = true; }
void fw_slot_restore_staged(void) {}
void fw_slot_claim_commit_reset(void) {}
uint32_t fw_slot_staged_image_id(void) { return 0; }
fw_image_target_t fw_slot_staged_target(void) { return (fw_image_target_t)0; }
float fw_slot_staged_version(void) { return 0.0f; }
static bool s_drop_fails;
bool fw_slot_drop_staged(float version) { (void)version; return !s_drop_fails; }
void fw_slot_get_stats(fw_slot_stats_t *out) { memset(out, 0, sizeof *out); }

// Nothing else runs: no DFU, no multicast; a fetch only where a case knows a
// gateway, ended by hand (fetch_ends()).
static bool s_gateway;
static fw_fetch_done_fn s_fetch_done;
static fw_image_target_t s_fetching;
bool fw_fetch_active(void) { return s_fetch_done != NULL; }
void fw_fetch_abort(void) {}
void fw_fetch_filename(char *buf, size_t len, fw_image_target_t target, float version)
{
  (void)target;
  (void)snprintf(buf, len, "main-v%.1f.gbl", (double)version);
}
bool fw_fetch_start_file(fw_image_target_t target, const char *name, float version, const net_addr_t *gateway,
                         fw_fetch_done_fn done)
{
  (void)name, (void)version, (void)gateway;
  s_fetching = target;
  s_fetch_done = done;
  return true;
}
bool coproc_dfu_active(void) { return false; }
bool coproc_dfu_start(coproc_dfu_done_fn done) { (void)done; return false; }
void coproc_dfu_get_status(coproc_dfu_status_t *out) { memset(out, 0, sizeof *out); }
const char *coproc_dfu_result_name(coproc_dfu_result_t r) { (void)r; return "?"; }
void mfota_rx_tick(void) {}
void mfota_rx_get_status(mfota_rx_status_t *out) { memset(out, 0, sizeof *out); }
void mfota_asm_get_status(mfota_asm_status_t *out) { memset(out, 0, sizeof *out); }
static mfota_asm_stats_t s_asm_stats;
const mfota_asm_stats_t *mfota_asm_get_stats(void) { return &s_asm_stats; }
bool net_core_gateway(net_addr_t *out) { memset(out, 0, sizeof *out); return s_gateway; }
bool net_core_registered(void) { return false; }
bool fw_fetch_start(fw_image_target_t target, float version, const net_addr_t *gateway, fw_fetch_done_fn done)
{
  (void)target, (void)version, (void)gateway, (void)done;
  return false;
}
const char *fw_fetch_result_name(fw_fetch_result_t r) { (void)r; return "?"; }
void tftp_get_get_status(tftp_get_status_t *out) { memset(out, 0, sizeof *out); }
const char *tftp_get_result_name(tftp_get_result_t r) { (void)r; return "?"; }

// The runtime: the last tick registered is captured to be run by hand; time
// moves only by hand.
static uint64_t s_now_ms = 1000000u;
static PeriodicEventHandler_t s_tick;
app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  (void)period_ms;
  s_tick = handler;
  return (app_timer_t)1;
}
void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)place, (void)func, (void)arg, (void)delay_ms;
}
uint64_t get_system_time_ms(void) { return s_now_ms; }
uint64_t core_uptime_ms(void) { return 1000000u; }   // the log's timestamps
void cli_register(const char *name, void (*fn)(int, char **), const char *help) { (void)name, (void)fn, (void)help; }
sl_status_t commit_nv(void) { return SL_STATUS_OK; }
// NV holds the version record of the core that runs (NV_KEY_LAST_MAIN_FW), so
// no goal is dropped as stale, and the trial's record (NV_KEY_FW_TRIAL) when
// there is one.
static float s_last_main = NEW;
static fw_trial_record_t s_trial_rec;
static bool s_have_trial;
static bool s_trial_writes_fail;
static int s_trial_read_fails;   // reads of the trial's record that fail before one lands
nvm3_Handle_t *nvm3_defaultHandle;

static void *nv_object(nvm3_ObjectKey_t key, size_t *len)
{
  if (key == NV_KEY_LAST_MAIN_FW) {
    *len = sizeof s_last_main;
    return &s_last_main;
  }
  if (key == NV_KEY_FW_TRIAL && s_have_trial) {
    *len = sizeof s_trial_rec;
    return &s_trial_rec;
  }
  return NULL;
}
Ecode_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key, uint32_t *type, size_t *len)
{
  (void)h, (void)type;
  return nv_object(key, len) != NULL ? ECODE_NVM3_OK : ECODE_NVM3_ERR_KEY_NOT_FOUND;
}
Ecode_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
  (void)h;
  size_t have;
  void *obj = nv_object(key, &have);
  if (obj == NULL || len != have) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  if (key == NV_KEY_FW_TRIAL && s_trial_read_fails > 0) {
    s_trial_read_fails--;
    return 0xF0FFu;   // any error but "no such object"
  }
  memcpy(value, obj, len);
  return ECODE_NVM3_OK;
}
Ecode_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len)
{
  (void)h;
  if (key == NV_KEY_FW_TRIAL && s_trial_writes_fail) {
    // As NVM3: a write of the bytes the object holds touches no flash, so it cannot fail.
    bool same = s_have_trial && len == sizeof s_trial_rec && memcmp(value, &s_trial_rec, len) == 0;
    return same ? ECODE_NVM3_OK : 0xF0FFu;
  }
  if (key == NV_KEY_FW_TRIAL && len == sizeof s_trial_rec) {
    s_have_trial = true;
  }
  size_t have;
  void *obj = nv_object(key, &have);
  if (obj != NULL && len == have) {
    memcpy(obj, value, len);
  }
  return ECODE_NVM3_OK;
}
Ecode_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
  (void)h;
  if (key == NV_KEY_FW_TRIAL) {
    s_have_trial = false;
  }
  return ECODE_NVM3_OK;
}

// The trial's port boots from NV: with no record, or reverting from the NEW
// core that runs toward OLD.
static void boot_trial(bool reverting)
{
  s_have_trial = reverting;
  s_trial_rec = (fw_trial_record_t){.magic = FW_TRIAL_MAGIC, .state = FW_TRIAL_REVERTING,
                                    .new_version = NEW, .prev_version = OLD};
  fw_trial_port_init();
}

// ------------------------------------------------------------- the cases

static PeriodicEventHandler_t s_ota_tick;  // the manager's, not the trial's

// One tick of the manager with the core running @p cur, its goal @p goal, and
// @p armed in the slot.
static void tick_with(float cur, float goal, float armed)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node());
  *self.cur = cur;
  *self.goal = goal;
  *self.arm = armed;
  s_armed = armed;
  s_disarms = 0;
  s_polls = 0;
  s_ota_tick(NULL);
  CHECK(s_polls == 1);   // each tick: a commit's reboot comes from nowhere else
}

// The next fetch the manager starts for the goal, past the wait between
// attempts: what it asks for.
static fw_image_target_t next_fetch(void)
{
  s_now_ms += HOLDOFF_MS;
  s_fetching = (fw_image_target_t)0;
  s_ota_tick(NULL);
  CHECK(s_fetch_done != NULL);
  return s_fetching;
}

static void fetch_ends(fw_fetch_result_t result)
{
  fw_fetch_done_fn done = s_fetch_done;
  s_fetch_done = NULL;
  if (done != NULL) {
    done(result);
  }
}

// A delta's fetch that ends for what says nothing of the delta (the slot, or
// an image that reads back wrong) is tried again as a delta while its attempts
// last, then the goal is fetched whole, with all of the GBL's attempts.
static void a_delta_outlives_a_passing_failure(fw_fetch_result_t result)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node());
  fw_image_target_t whole = fw_target_applied(FW_APPLY_SELF)->target;
  s_self_fetch = (fetch_goal_t){0};
  *self.sta = FW_OTA_IDLE;
  s_gateway = true;
  s_delta_refused = false;
  for (int i = 0; i < FETCH_ATTEMPTS; i++) {
    CHECK(next_fetch() == FW_IMAGE_CORE_D);
    fetch_ends(result);
  }
  CHECK(s_delta_refused);
  for (int i = 0; i < FETCH_ATTEMPTS; i++) {
    CHECK(*self.sta == FW_OTA_DOWNLOADING);
    CHECK(next_fetch() == whole);
    fetch_ends(result);
  }
  CHECK(*self.sta == FW_OTA_ERROR);
}

// One the slot refused, or a check that ended with the delta refused, is
// given up at once.
static void a_delta_refused_is_given_up(fw_fetch_result_t result)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node());
  fw_image_target_t whole = fw_target_applied(FW_APPLY_SELF)->target;
  s_self_fetch = (fetch_goal_t){0};
  *self.sta = FW_OTA_IDLE;
  s_delta_refused = false;
  CHECK(next_fetch() == FW_IMAGE_CORE_D);
  s_delta_refused = result == FW_FETCH_SLOT;   // as the check that stalled left it
  fetch_ends(result);
  CHECK(s_delta_refused && s_self_fetch.attempts == 0);
  CHECK(next_fetch() == whole);
  fetch_ends(FW_FETCH_OK);
}

// A slot page that does not erase or write is the slot's own ERROR: the delta
// is given up at once, and the whole image is fetched once an error has waited,
// each time from its own start.
static void a_slot_that_does_not_write(void)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node());
  fw_image_target_t whole = fw_target_applied(FW_APPLY_SELF)->target;
  s_self_fetch = (fetch_goal_t){0};
  *self.sta = FW_OTA_IDLE;
  s_delta_refused = false;
  CHECK(next_fetch() == FW_IMAGE_CORE_D);
  for (int i = 0; i < 3; i++) {
    *self.sta = FW_OTA_ERROR;
    fetch_ends(FW_FETCH_SLOT);
    CHECK(s_delta_refused);
    s_now_ms += HOLDOFF_MS;
    s_ota_tick(NULL);   // the error's wait begins
    s_now_ms += ERROR_HOLDOFF_MS - 1u;
    s_ota_tick(NULL);
    CHECK(s_fetch_done == NULL);
    s_now_ms += 1u;
    s_fetching = (fw_image_target_t)0;
    s_ota_tick(NULL);
    CHECK(s_fetch_done != NULL && s_fetching == whole);
  }
  fetch_ends(FW_FETCH_OK);
}

// A commit refused leaves ERROR and an arm property of 0, its image in the slot
// to be armed again: its goal does not fetch it meanwhile, however long ago the
// last refusal was.
static void a_refused_commit_is_not_fetched_again(void)
{
  fw_target_props_t self = fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node());
  s_now_ms += HOLDOFF_MS;
  for (int i = 0; i < 3; i++) {
    *self.arm = 0.0f;
    *self.sta = FW_OTA_ERROR;
    for (int s = 0; s < 60; s++) {
      s_now_ms += 1000u;
      s_ota_tick(NULL);
      CHECK(s_fetch_done == NULL);
    }
    *self.arm = *self.goal;   // armed again
    *self.sta = FW_OTA_ARMED;
    s_now_ms += 2u * ERROR_HOLDOFF_MS;
    s_ota_tick(NULL);
    CHECK(s_fetch_done == NULL);
  }
  *self.arm = 0.0f;
  *self.sta = FW_OTA_IDLE;
}

// The coprocessor's error waits as the core's own does, each from its own start.
static void a_coprocessors_error_waits(void)
{
  fw_target_props_t fed = fw_target_props(fw_target_applied(FW_APPLY_FED), features_get_node());
  fw_image_target_t target = fw_target_applied(FW_APPLY_FED)->target;
  *fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node()).goal = 0.0f;
  *fed.cur = OLD;
  *fed.goal = NEW;
  *fed.sta = FW_OTA_IDLE;
  s_ota_tick(NULL);   // its version recorded, the goal kept
  *fed.goal = NEW;
  CHECK(next_fetch() == target);
  for (int i = 0; i < 2; i++) {
    *fed.sta = FW_OTA_ERROR;
    fetch_ends(FW_FETCH_VERIFY);
    for (uint32_t ms = 0; ms < ERROR_HOLDOFF_MS; ms += 1000u) {
      s_ota_tick(NULL);
      CHECK(s_fetch_done == NULL);
      s_now_ms += 1000u;
    }
    s_fetching = (fw_image_target_t)0;
    s_ota_tick(NULL);
    CHECK(s_fetch_done != NULL && s_fetching == target);
  }
  fetch_ends(FW_FETCH_OK);
  // An error that ends with no download ends its wait too.
  *fed.sta = FW_OTA_ERROR;
  s_now_ms += HOLDOFF_MS;
  s_ota_tick(NULL);
  float goal = *fed.goal;
  *fed.goal = 0.0f;
  *fed.sta = FW_OTA_IDLE;
  s_ota_tick(NULL);
  s_now_ms += 2u * ERROR_HOLDOFF_MS;
  *fed.goal = goal;
  *fed.sta = FW_OTA_ERROR;
  s_ota_tick(NULL);
  CHECK(s_fetch_done == NULL);
  *fed.goal = 0.0f;
}

int main(void)
{
  ota_mgr_init();
  s_ota_tick = s_tick;
  if (s_ota_tick == NULL) {
    printf("test_ota_mgr: the OTA tick was not registered\n");
    return 1;
  }

  // No trial: a goal that does not name the armed image disarms it.
  boot_trial(false);
  tick_with(NEW, THIRD, OLD);
  CHECK(s_armed == 0.0f && s_disarms == 1);

  // A revert toward OLD, the goal still naming the failed NEW core: the
  // previous core the revert fetched stays armed for its install.
  boot_trial(true);
  CHECK(fw_trial_port_owns_goal(NEW));  // the port booted reverting
  tick_with(NEW, NEW, OLD);
  CHECK(s_armed == OLD && s_disarms == 0);
  // ... and with the goal naming a third core.
  tick_with(NEW, THIRD, OLD);
  CHECK(s_armed == OLD && s_disarms == 0);
  // ... and a multicast enrollment for the failed core.
  tick_with(NEW, -NEW, OLD);
  CHECK(s_armed == OLD && s_disarms == 0);

  // During a revert, an image other than the previous core still follows the goal.
  tick_with(NEW, NEW, THIRD);
  CHECK(s_armed == 0.0f && s_disarms == 1);

  // A trial's record that does not read at once is read again; one that never
  // reads is kept for the next boot, not taken for a torn one and deleted.
  s_trial_read_fails = 2;
  boot_trial(true);
  CHECK(fw_trial_port_owns_goal(NEW));
  s_trial_read_fails = 3;
  boot_trial(true);
  CHECK(!fw_trial_port_owns_goal(NEW));
  CHECK(s_have_trial && s_trial_rec.state == FW_TRIAL_REVERTING && s_trial_read_fails == 0);
  fw_trial_port_init();
  CHECK(fw_trial_port_owns_goal(NEW));

  // The port keeps the revert's installs in NV: written as each is committed,
  // counted as the node reboots into it. A commit whose record does not write
  // is refused, so no install goes uncounted.
  boot_trial(true);
  s_trial_writes_fail = true;
  CHECK(!fw_trial_port_committing(OLD) && !fw_trial_port_committing(OLD));
  s_trial_writes_fail = false;
  CHECK(fw_trial_port_committing(OLD) && (s_trial_rec.from_boots & ~FW_TRIAL_COMMIT_MARK) == 0);
  fw_trial_port_rebooting();
  CHECK((s_trial_rec.from_boots & ~FW_TRIAL_COMMIT_MARK) == 1);
  // The next boot's too, and the one after a reset cut that commit short.
  for (int i = 0; i < 2; i++) {
    fw_trial_port_init();
    s_trial_writes_fail = true;
    CHECK(!fw_trial_port_committing(OLD));
    s_trial_writes_fail = false;
    CHECK(fw_trial_port_committing(OLD) && (s_trial_rec.from_boots & ~FW_TRIAL_COMMIT_MARK) == 1);
  }
  // A boot whose drop fails says so to the slot's restore, until the tick's lands.
  s_trial_rec.from_boots = FW_TRIAL_MAX_INSTALLS;
  s_drop_fails = true;
  fw_trial_port_init();
  CHECK(fw_trial_port_drop_owed());
  s_tick(NULL);
  CHECK(fw_trial_port_drop_owed());
  s_drop_fails = false;
  s_tick(NULL);
  CHECK(!fw_trial_port_drop_owed());
  // Given up, the node reports the revert pending, and the previous core armed
  // again by other means follows the goal.
  s_trial_rec.from_boots = FW_TRIAL_MAX_INSTALLS;
  fw_trial_port_init();
  CHECK(s_trial_rec.from_boots == FW_TRIAL_MAX_INSTALLS + 1u && s_trial_rec.state == FW_TRIAL_AWAITING);
  s_tick(NULL);
  CHECK(features_get_node()->fwMainErr == FW_OTA_ERR_REVERT_PENDING);
  tick_with(NEW, NEW, OLD);
  CHECK(s_armed == 0.0f);

  boot_trial(false);
  s_gateway = true;
  tick_with(NEW, 0.0f, 0.0f);
  *fw_target_props(fw_target_applied(FW_APPLY_SELF), features_get_node()).goal = THIRD;
  a_delta_outlives_a_passing_failure(FW_FETCH_SLOT);
  a_delta_outlives_a_passing_failure(FW_FETCH_CRC);
  a_delta_refused_is_given_up(FW_FETCH_REFUSED);
  a_delta_refused_is_given_up(FW_FETCH_NOT_FOUND);
  a_delta_refused_is_given_up(FW_FETCH_SLOT);
  a_slot_that_does_not_write();
  a_refused_commit_is_not_fetched_again();
  a_coprocessors_error_waits();

  if (s_failures != 0) {
    printf("test_ota_mgr: %d failed\n", s_failures);
    return 1;
  }
  printf("test_ota_mgr: ok\n");
  return 0;
}
