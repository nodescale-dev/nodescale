// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The node's firmware goals (ota_mgr.h). */

#include "ota_mgr.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "features.h"
#include "fw_fetch.h"
#include "fw_target.h"
#include "tftp_get.h"
#include "fw_slot_owner.h"
#include "fw_trial_port.h"
#include "mfota_asm.h"
#include "mfota_rx.h"
#include "coproc_dfu.h"
#include "net_core.h"
#include "nv_keys.h"
#include "nv_mgr.h"
#include "nvm3_default.h"
#include "log_ring.h"

#define TICK_MS                1000
#define RESTORE_DELAY_MS       5000   /* the staged record's boot check, off the init path */
#define HOLDOFF_MS             5000   /* after an attempt ends, before the next */
#define ERROR_HOLDOFF_MS     300000   /* after a terminal error, before the same goal again */
#define FED_COMMIT_GRACE_MS  120000   /* for the coprocessor's new image to answer the link's hello */
#define FED_ATTEMPTS              3   /* DFU attempts per goal before ERROR */
#define FETCH_ATTEMPTS            3   /* unicast downloads per goal before ERROR */

// The chip this core runs on (FW_APPLY_SELF) and the coprocessor it feeds from
// the slot (FW_APPLY_FED, through coproc_dfu): the port's table's (fw_target.h).
// This manager drives one of each.
static const fw_target_t *s_self;
static const fw_target_t *s_fed;

// The last version seen running on each chip, so a goal can tell an image
// change it caused from one it did not (drop_stale_goal).
typedef struct {
  uint32_t key;
  const char *name;
  bool loaded;
  bool present;
  float version;
} boot_record_t;

static boot_record_t s_self_boot = { .key = NV_KEY_LAST_MAIN_FW };   // .name from the table
static boot_record_t s_fed_boot = { .key = NV_KEY_LAST_COPROC_FW };

// Read once, before the first call that needs them (ota_mgr_busy() may come
// before ota_mgr_init()).
static void resolve_targets(void)
{
  if (s_self == NULL) {
    s_self = fw_target_applied(FW_APPLY_SELF);
    s_fed = fw_target_applied(FW_APPLY_FED);
    s_self_boot.name = s_self->name;
    s_fed_boot.name = s_fed->name;
  }
}

// The waits here are minutes: 32 bits of milliseconds hold them, and at a wrap
// (49 days) one long past may be waited out once more. Never 0, which is no time
// (s_last_end_ms).
static uint32_t now_ms(void)
{
  return (uint32_t)get_system_time_ms() | 1u;
}

// A terminal error latched against one goal (fw*set): the same goal waits out
// ERROR_HOLDOFF_MS; another goal releases it at once. Each error waits from its
// own start: a tick that finds no error, and a download begun, end the last one's.
typedef struct {
  float goal;
  uint32_t at_ms;
} holdoff_t;

static uint32_t s_last_end_ms;      // the last fed DFU attempt's or download's end

static bool ended_within(uint32_t ms)
{
  return s_last_end_ms != 0 && now_ms() - s_last_end_ms < ms;
}

static uint32_t s_fed_attempts;     // DFU attempts toward s_fed_goal
static float s_fed_goal;

// The unicast download (fw_fetch.h): what it is fetching, and the attempts
// toward each chip's goal, with its error's wait.
typedef struct {
  float goal;
  uint32_t attempts;
  holdoff_t error;
} fetch_goal_t;

static fetch_goal_t s_self_fetch;
static fetch_goal_t s_fed_fetch;
static fw_image_target_t s_fetch_target;
static float s_fetch_version;
static bool s_fetch_delta;                 // the fetch running is the self target's core delta
static bool s_fetch_mine;     // the running download is this manager's, not a bundle's
static bool s_no_gateway_logged;

// A coprocessor image the USB update session asked to apply (ota_mgr_apply_coproc()),
// with no goal behind it; 0 for none.
static float s_local_fed;
static uint32_t s_local_attempts;

// A goal is aimed from the image that was running when the gateway set it. An
// image change the goal did not cause (an SWD flash, a board swap) leaves it
// naming a version nobody asked for any more, so when the running version
// changes to anything but the goal, the goal is dropped to 0. A missing record
// counts as a change. This is the one place firmware writes fw*set. cur <= 0
// is not a version (0: not reported yet; negative: a coprocessor in its bootloader).
static void drop_stale_goal(boot_record_t *rec, float cur, float *goal)
{
  if (cur <= 0.0f) {
    return;
  }
  if (!rec->loaded) {
    rec->loaded = true;
    uint32_t type;
    size_t len;
    rec->present = nvm3_getObjectInfo(nvm3_defaultHandle, rec->key, &type, &len) == ECODE_NVM3_OK &&
                   len == sizeof rec->version &&
                   nvm3_readData(nvm3_defaultHandle, rec->key, &rec->version, sizeof rec->version) == ECODE_NVM3_OK;
  }
  if (rec->present && fw_version_eq(rec->version, cur)) {
    return;
  }
  if (*goal != 0.0f && !fw_version_eq(cur, *goal)) {
    if (*goal < 0.0f && fw_version_eq(cur, -*goal)) {
      // The image an enrollment named was applied (a rollout that found it
      // armed sends only the commit): the enrollment is met.
      app_log_info("OTA: %s runs %.1f, the enrolled image; enrollment cleared\n", rec->name, (double)cur);
    } else if (rec->present) {
      core_log(APP_LOG_LEVEL_WARNING, "OTA: %s changed %.1f -> %.1f outside an OTA; dropping goal %.1f\n",
                    rec->name, (double)rec->version, (double)cur, (double)*goal);
    } else {
      core_log(APP_LOG_LEVEL_WARNING, "OTA: %s runs %.1f with no version record; dropping goal %.1f\n",
                    rec->name, (double)cur, (double)*goal);
    }
    *goal = 0.0f;
    // The cleared goal before the record: a reset between the two must leave
    // the check pending, not a record saying it was done.
    if (commit_nv() != SL_STATUS_OK) {
      return;
    }
  }
  if (nvm3_writeData(nvm3_defaultHandle, rec->key, &cur, sizeof cur) != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: OTA: the %s version record did not write\n", rec->name);
  }
  rec->present = true;
  rec->version = cur;
}

// Asked each tick, so a state that is no longer an error ends its wait.
static bool holdoff_active(holdoff_t *h, fw_ota_state_t sta, float goal)
{
  if (sta != FW_OTA_ERROR) {
    h->goal = 0.0f;
    return false;
  }
  if (h->goal == 0.0f || !fw_version_eq(h->goal, goal)) {
    h->goal = goal;
    h->at_ms = now_ms();
    return true;
  }
  return now_ms() - h->at_ms < ERROR_HOLDOFF_MS;
}

static void fed_dfu_done(coproc_dfu_result_t result)
{
  node_properties_t *w = features_get_node();
  fw_target_props_t fed = fw_target_props(s_fed, w);
  s_last_end_ms = now_ms();
  if (result == COPROC_DFU_OK) {
    // Not presumed: the link's hello reports the new version (coproc_core.c).
    *fed.pct = 100;
    *fed.sta = FW_OTA_COMMITTING;
    *fed.err = FW_OTA_ERR_NONE;
    return;
  }
  if (s_fed_attempts >= FED_ATTEMPTS) {
    *fed.pct = 0;
    *fed.sta = FW_OTA_ERROR;
    *fed.err = FW_OTA_ERR_COPROC_RPC;
  }
  // Otherwise its state stays DOWNLOADING and the unchanged goal tries again:
  // from the slot, or, if the coprocessor's bootloader rejected the image and the
  // slot forgot it, by downloading it first.
}

// ------------------------------------------------------------- local apply

static void local_dfu_done(coproc_dfu_result_t result)
{
  node_properties_t *w = features_get_node();
  fw_target_props_t fed = fw_target_props(s_fed, w);
  s_last_end_ms = now_ms();
  if (result == COPROC_DFU_OK) {
    // As for a goal: the link's hello reports the new version, and the goal
    // that version does not meet is dropped (drop_stale_goal()).
    s_local_fed = 0.0f;
    *fed.pct = 100;
    *fed.sta = FW_OTA_COMMITTING;
    *fed.err = FW_OTA_ERR_NONE;
    return;
  }
  if (s_local_attempts >= FED_ATTEMPTS) {
    core_log(APP_LOG_LEVEL_WARNING, "OTA: coprocessor %.1f from USB failed %lu times; giving up\n",
                  (double)s_local_fed, (unsigned long)s_local_attempts);
    s_local_fed = 0.0f;
    *fed.pct = 0;
    *fed.sta = FW_OTA_ERROR;
    *fed.err = FW_OTA_ERR_COPROC_RPC;
  }
}

// Each tick while a local apply stands: the next attempt, from the slot.
static void local_apply(node_properties_t *w)
{
  fw_target_props_t fed = fw_target_props(s_fed, w);
  if (!fw_version_eq(fw_slot_coproc_staged_version(), s_local_fed)) {
    // The coprocessor's bootloader rejected the image, and the slot forgot it.
    core_log(APP_LOG_LEVEL_WARNING, "OTA: the coprocessor image %.1f from USB is no longer staged\n",
                  (double)s_local_fed);
    s_local_fed = 0.0f;
    *fed.pct = 0;
    *fed.sta = FW_OTA_ERROR;
    *fed.err = FW_OTA_ERR_VERIFY;
    return;
  }
  if (coproc_dfu_start(local_dfu_done)) {
    s_local_attempts++;
    app_log_info("OTA: %s %.1f -> %.1f from USB (attempt %lu)\n", s_fed->name, (double)*fed.cur, (double)s_local_fed,
                 (unsigned long)s_local_attempts);
    *fed.pct = 1;
    *fed.sta = FW_OTA_DOWNLOADING;
    *fed.err = FW_OTA_ERR_NONE;
  }
}

bool ota_mgr_apply_coproc(float version)
{
  resolve_targets();
  if (s_local_fed > 0.0f || coproc_dfu_active() || fw_fetch_active() ||
      !fw_version_eq(fw_slot_coproc_staged_version(), version)) {
    return false;
  }
  s_local_fed = version;
  s_local_attempts = 0;
  local_apply(features_get_node());
  return true;
}

// ------------------------------------------------------------- download

static fetch_goal_t *fetch_goal_of(fw_image_target_t target)
{
  return target == s_fed->target ? &s_fed_fetch : &s_self_fetch;
}

static void fetch_done(fw_fetch_result_t result)
{
  node_properties_t *w = features_get_node();
  fw_target_props_t p = fw_target_props(fw_target_find(s_fetch_target), w);
  fetch_goal_t *g = fetch_goal_of(s_fetch_target);
  s_fetch_mine = false;
  s_last_end_ms = now_ms();
  // A slot busy or taken, or one that reads back wrong, says nothing of the
  // delta: it is tried again while its attempts last, unless its check has
  // refused it (one that stalled after the base). A slot that does not write or
  // erase has reported ERROR: the whole image lies on other pages.
  bool again = (result == FW_FETCH_SLOT || result == FW_FETCH_CRC) && *p.sta != FW_OTA_ERROR &&
               g->attempts < FETCH_ATTEMPTS && fw_slot_delta_wanted(s_fetch_version);
  if (s_fetch_delta && result != FW_FETCH_OK && result != FW_FETCH_NET && !again) {
    // Not on the gateway, refused at its first block, not rebuilt, or out of
    // attempts: the goal is fetched whole, with the GBL's own attempts.
    fw_slot_delta_refuse(s_fetch_version);
    g->attempts = 0;
    return;
  }
  if (result == FW_FETCH_OK) {
    // Checked and staged: the slot has reported ARMED (the core's own image
    // held for its commit, the coprocessor's for the DFU the next tick starts).
    g->attempts = 0;
    return;
  }
  if (result == FW_FETCH_VERIFY) {
    return;  // the slot has reported ERROR/VERIFY; the error holdoff applies
  }
  // Not on the gateway, or no size: trying again will not help. A transfer,
  // a slot busy or taken, an image it refused, or one that reads back wrong
  // gets its attempts.
  bool terminal = result == FW_FETCH_NOT_FOUND || result == FW_FETCH_NO_SIZE;
  if (!terminal && g->attempts < FETCH_ATTEMPTS) {
    return;  // the state stays DOWNLOADING and the unchanged goal tries again
  }
  fw_ota_err_t err = result == FW_FETCH_SLOT || result == FW_FETCH_REFUSED ? FW_OTA_ERR_SLOT_BUSY : FW_OTA_ERR_TFTP;
  *p.pct = 0;
  *p.sta = FW_OTA_ERROR;
  *p.err = err;
}

// Download the image a positive goal names into the slot. The caller has
// checked the error holdoff.
static void fetch(node_properties_t *w, fw_image_target_t target, float version, fw_ota_state_t sta)
{
  fetch_goal_t *g = fetch_goal_of(target);
  if (!fw_version_eq(g->goal, version) || sta == FW_OTA_ERROR) {
    g->goal = version;
    g->attempts = 0;
  }
  net_addr_t gateway;
  if (!net_core_gateway(&gateway)) {
    if (!s_no_gateway_logged) {
      s_no_gateway_logged = true;
      app_log_info("OTA: waiting for a gateway to download from\n");
    }
    return;
  }
  s_no_gateway_logged = false;
  char name[TFTP_GET_FILENAME_MAX];
  fw_fetch_filename(name, sizeof name, target, version);
  // The core's own update comes as a delta from the running core while one
  // may: <prefix>-v<goal>.v<cur>.gbd (core_delta.h).
  float cur = *fw_target_props(fw_target_find(target), w).cur;
  size_t stem = strlen(name);
  bool delta = target == s_self->target && cur > 0.0f && fw_slot_delta_wanted(version) && stem > 4u &&
               strcmp(name + stem - 4u, ".gbl") == 0;
  if (delta) {
    int tenths = (int)lroundf(cur * 10.0f);
    (void)snprintf(name + stem - 4u, sizeof name - (stem - 4u), ".v%d_%d.gbd", tenths / 10, tenths % 10);
  }
  s_fetch_target = target;
  s_fetch_version = version;
  s_fetch_delta = delta;
  if (!fw_fetch_start_file(delta ? FW_IMAGE_CORE_D : target, name, version, &gateway, fetch_done)) {
    return;
  }
  s_fetch_mine = true;
  g->attempts++;
  app_log_info("OTA: downloading %s (attempt %lu)\n", name, (unsigned long)g->attempts);
  fw_target_props_t p = fw_target_props(fw_target_find(target), w);
  *p.pct = 0;
  *p.sta = FW_OTA_DOWNLOADING;
  *p.err = FW_OTA_ERR_NONE;
  g->error.goal = 0.0f;   // one that fails before the next tick waits from its own start
}

// A download whose goal was withdrawn or changed is ended.
static void fetch_watch(node_properties_t *w)
{
  float goal = *fw_target_props(fw_target_find(s_fetch_target), w).goal;
  if (!fw_version_eq(goal, s_fetch_version)) {
    app_log_info("OTA: the goal moved to %.1f; ending the download of %.1f\n", (double)goal,
                 (double)s_fetch_version);
    fw_fetch_abort();
  }
}

// The coprocessor's goal: positive, reported, and not met.
static void fed_apply(node_properties_t *w, bool error_waits)
{
  fw_target_props_t fed = fw_target_props(s_fed, w);
  if (*fed.sta == FW_OTA_COMMITTING && ended_within(FED_COMMIT_GRACE_MS)) {
    return;
  }
  if (error_waits) {
    return;
  }
  if (!fw_version_eq(s_fed_goal, *fed.goal) || *fed.sta == FW_OTA_ERROR || *fed.sta == FW_OTA_COMMITTING) {
    s_fed_goal = *fed.goal;
    s_fed_attempts = 0;
  }
  if (!fw_version_eq(fw_slot_coproc_staged_version(), *fed.goal)) {
    if (!fw_slot_check_pending()) {
      fetch(w, s_fed->target, *fed.goal, (fw_ota_state_t)*fed.sta);
    }
    return;
  }
  if (coproc_dfu_start(fed_dfu_done)) {
    s_fed_attempts++;
    app_log_info("OTA: %s %.1f -> %.1f from the staged image (attempt %lu)\n", s_fed->name, (double)*fed.cur,
                 (double)*fed.goal, (unsigned long)s_fed_attempts);
    *fed.pct = 1;
    *fed.sta = FW_OTA_DOWNLOADING;
    *fed.err = FW_OTA_ERR_NONE;
  }
}

static uint8_t s_restore_in = RESTORE_DELAY_MS / TICK_MS;   /* ticks to the boot check */

static void tick(void *arg)
{
  (void)arg;
  node_properties_t *w = features_get_node();
  fw_target_props_t self = fw_target_props(s_self, w);
  fw_target_props_t fed = fw_target_props(s_fed, w);

  // The staged record's boot check, off the init path. A tick the queue drops
  // only delays it.
  if (s_restore_in > 0 && --s_restore_in == 0) {
    fw_slot_restore_staged();
  }
  // Its restore may finish a check, whose outcome moves the words and the
  // slot: nothing below may rest on what was read of either before it.
  fw_slot_poll();
  bool self_waits = holdoff_active(&s_self_fetch.error, *self.sta, *self.goal);
  bool fed_waits = holdoff_active(&s_fed_fetch.error, *fed.sta, *fed.goal);
  mfota_rx_tick();
  if (coproc_dfu_active()) {
    return;
  }
  if (fw_fetch_active()) {
    if (s_fetch_mine) {
      fetch_watch(w);
    }
    return;
  }
  // A core rebuilt from its delta installs, or falls back, before any goal
  // moves.
  if (fw_slot_committing()) {
    return;
  }
  // The USB update session holds the slot: no goal may take it.
  if (fw_slot_held()) {
    return;
  }
  if (s_local_fed > 0.0f) {
    if (!ended_within(HOLDOFF_MS)) {
      local_apply(w);
    }
    return;
  }

  drop_stale_goal(&s_self_boot, *self.cur, self.goal);
  drop_stale_goal(&s_fed_boot, *fed.cur, fed.goal);
  fw_slot_delta_goal_seen(*self.goal, *self.cur);
  fw_slot_retire_coproc_if_running(*fed.cur, *fed.goal);

  if (ended_within(HOLDOFF_MS)) {
    return;
  }

  // A goal that no longer names the armed image disarms it: nothing writes
  // the slot while an image is armed. The previous core a revert fetched is
  // the trial's, held for its install whatever the goal names (often still
  // the core that failed).
  if (!fw_trial_port_keeps_armed(fw_slot_armed_version())) {
    fw_slot_disarm_for(*self.goal);
  }

  // The core's own commit first: it wins over anything else pending. Its
  // commit property is not NV, so it is 0 again in the image it boots.
  if (*self.cmt > 0.0f && fw_slot_commit_if_armed(*self.cmt)) {
    return;
  }

  // The coprocessor before the core's own image, whose commit reboots the
  // node. The coprocessor's cur is 0 until the link's first hello.
  if (*fed.goal > 0.0f && *fed.cur != 0.0f && !fw_version_eq(*fed.goal, *fed.cur)) {
    fed_apply(w, fed_waits);
    return;
  }
  // The coprocessor's goal met or withdrawn: COMMITTING or ERROR goes back to
  // IDLE. A negative goal is an enrollment, whose words the receiver and the
  // slot own.
  if ((*fed.goal == 0.0f || fw_version_eq(*fed.goal, *fed.cur)) && *fed.sta != FW_OTA_IDLE) {
    *fed.sta = FW_OTA_IDLE;
    *fed.err = FW_OTA_ERR_NONE;
  }

  // A core that never confirmed is being replaced, or was: no goal of its own is acted on.
  if (fw_trial_port_owns_goal(*self.goal)) {
    return;
  }
  // A positive goal for the core's own image the slot does not hold armed or checking.
  if (*self.goal > 0.0f && !fw_version_eq(*self.goal, *self.cur) && !fw_version_eq(*self.arm, *self.goal) &&
      !fw_slot_check_pending()) {
    if (!self_waits) {
      fetch(w, s_self->target, *self.goal, (fw_ota_state_t)*self.sta);
    }
    return;
  }
  // The core's own goal met or withdrawn: DOWNLOADING or ERROR goes back to IDLE.
  // ARMED and COMMITTING are live holds.
  if ((*self.goal == 0.0f || fw_version_eq(*self.goal, *self.cur)) &&
      (*self.sta == FW_OTA_DOWNLOADING || *self.sta == FW_OTA_ERROR) && !fw_slot_check_pending()) {
    *self.sta = FW_OTA_IDLE;
    *self.err = FW_OTA_ERR_NONE;
  }
}

bool ota_mgr_busy(void)
{
  return fw_slot_held() || ota_mgr_updating();
}

bool ota_mgr_updating(void)
{
  resolve_targets();
  node_properties_t *w = features_get_node();
  fw_target_props_t self = fw_target_props(s_self, w);
  fw_target_props_t fed = fw_target_props(s_fed, w);
  mfota_asm_status_t img;
  mfota_asm_get_status(&img);
  if (fw_fetch_active() || coproc_dfu_active() || fw_slot_check_pending() || img.in_progress || s_local_fed > 0.0f) {
    return true;
  }
  if (*self.sta == FW_OTA_ARMED || *self.sta == FW_OTA_COMMITTING || *fed.sta == FW_OTA_COMMITTING) {
    return true;
  }
  bool self_wanted = *self.goal > 0.0f && !fw_version_eq(*self.goal, *self.cur);
  bool fed_wanted = *fed.goal > 0.0f && *fed.cur != 0.0f && !fw_version_eq(*fed.goal, *fed.cur);
  return (self_wanted && *self.sta != FW_OTA_ERROR) || (fed_wanted && *fed.sta != FW_OTA_ERROR);
}

// ------------------------------------------------------------------ mfota

static const char *target_name(uint8_t target)
{
  const fw_target_t *t = fw_target_find((fw_image_target_t)target);
  return t != NULL ? t->name : target == FW_IMAGE_APP || target == FW_IMAGE_APP_Z ? "bundle" : "?";
}

static void cmd_mfota(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  node_properties_t *w = features_get_node();
  fw_target_props_t self = fw_target_props(s_self, w);
  fw_target_props_t fed = fw_target_props(s_fed, w);
  mfota_rx_status_t rx;
  mfota_asm_status_t img;
  const mfota_asm_stats_t *st = mfota_asm_get_stats();
  fw_slot_stats_t slot;
  coproc_dfu_status_t dfu;
  mfota_rx_get_status(&rx);
  mfota_asm_get_status(&img);
  fw_slot_get_stats(&slot);
  coproc_dfu_get_status(&dfu);

  printf("\r\nenrolled: ");
  for (uint8_t i = 0; i < fw_target_count; i++) {
    printf("%s %.1f, ", fw_targets[i].tag, (double)rx.version[i]);
  }
  printf("bundle tag %08lX; port %u %s, %lu datagrams, %lu reopens", (unsigned long)rx.app_tag,
         (unsigned)MFOTA_UDP_PORT, rx.open ? "open" : "closed", (unsigned long)rx.rx_count, (unsigned long)rx.reopens);
  if (rx.first_ms != 0) {
    printf("; first %lu s ago, last %lu s ago", (unsigned long)((get_system_time_ms() - rx.first_ms) / 1000U),
           (unsigned long)((get_system_time_ms() - rx.last_ms) / 1000U));
  }
  if (img.in_progress) {
    printf("\r\nimage: %s 0x%08lX v%.1f, %lu B in %lu x %u, held %lu (%lu %%)", target_name(img.target),
           (unsigned long)img.image_id, (double)img.version, (unsigned long)img.image_size,
           (unsigned long)img.frag_count, (unsigned)img.frag_size, (unsigned long)img.held,
           (unsigned long)(img.held * 100U / img.frag_count));
  } else {
    printf("\r\nimage: none in progress");
  }
  if (fw_slot_staged_image_id() != 0) {
    printf("\r\nstaged: %s 0x%08lX v%.1f", target_name(fw_slot_staged_target()),
           (unsigned long)fw_slot_staged_image_id(), (double)fw_slot_staged_version());
  } else {
    printf("\r\nstaged: none");
  }
  printf("; main armed %.1f, sta %u err %u pct %ld; coproc sta %u err %u pct %ld", (double)fw_slot_armed_version(),
         (unsigned)*self.sta, (unsigned)*self.err, (long)*self.pct, (unsigned)*fed.sta, (unsigned)*fed.err,
         (long)*fed.pct);
  printf("; bundle pct %u err %u", (unsigned)img.app_pct, (unsigned)img.app_err);
  printf("\r\ndatagrams %lu: rejected %lu, staged dup %lu, written %lu, dup %lu", (unsigned long)st->datagrams,
         (unsigned long)st->rejected, (unsigned long)st->staged_dup, (unsigned long)st->data_written,
         (unsigned long)st->data_dup);
  printf("\r\nparity %lu: repaired %lu, dropped %lu", (unsigned long)st->parity_rx, (unsigned long)st->parity_repaired,
         (unsigned long)st->parity_dropped);
  printf("\r\nslot: begins %lu, busy %lu, write fail %lu, complete %lu, CRC fail %lu, verify fail %lu, "
         "other board %lu; last check %lu slices, longest %lu ms",
         (unsigned long)st->begins, (unsigned long)st->slot_busy, (unsigned long)st->write_fail,
         (unsigned long)st->completes, (unsigned long)st->crc_fail, (unsigned long)st->verify_fail,
         (unsigned long)slot.product_refused, (unsigned long)slot.slices, (unsigned long)slot.longest_ms);
  fw_trial_port_show();
  tftp_get_status_t dl;
  tftp_get_get_status(&dl);
  if (dl.start_ms != 0) {
    uint64_t end = dl.active ? get_system_time_ms() : dl.end_ms;
    printf("\r\ndownload: %s, %lu of %lu B in %lu ms, %u B blocks, %lu requests, %lu blocks again, %lu stray; %s",
           dl.filename, (unsigned long)dl.received, (unsigned long)dl.size, (unsigned long)(end - dl.start_ms),
           (unsigned)dl.blksize, (unsigned long)dl.requests, (unsigned long)dl.dup_blocks, (unsigned long)dl.stray,
           dl.active ? "running" : tftp_get_result_name(dl.last));
    printf("; attempts main %lu, coproc %lu", (unsigned long)s_self_fetch.attempts, (unsigned long)s_fed_fetch.attempts);
  }
  if (dfu.attempts > 0) {
    printf("\r\nCoprocessor DFU: %s, %lu of %lu B in %lu ms, %lu attempts, last %s", dfu.step, (unsigned long)dfu.sent,
           (unsigned long)dfu.size, (unsigned long)dfu.elapsed_ms, (unsigned long)dfu.attempts,
           dfu.active ? "running" : coproc_dfu_result_name(dfu.last));
  }
}

void ota_mgr_init(void)
{
  resolve_targets();
  fw_slot_claim_commit_reset();
  cli_register("mfota", cmd_mfota, "firmware OTA status");
  if (register_periodic_event(tick, TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the OTA tick did not start\n");
  }
}
