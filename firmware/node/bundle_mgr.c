// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Installing an application bundle (bundle_mgr.h).

#include "bundle_mgr.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_area.h"
#include "app_log.h"
#include "bundle_sig.h"
#include "cmsis_os2.h"
#include "crc32.h"
#include "data_model.h"
#include "dm_core.h"
#include "features.h"
#include "fw_fetch.h"
#include "fw_slot_owner.h"
#include "mfota_asm.h"
#include "mfota_rx.h"
#include "modnodescale.h"
#include "net_core.h"
#include "nv_keys.h"
#include "nv_mgr.h"
#include "nvm3_default.h"
#include "nv_stage.h"
#include "em_device.h"
#include "reset.h"
#include "trial_plan.h"
#include "ota_mgr.h"
#include "sha256.h"
#include "site_key.h"
#include "tftp_get.h"
#include "vm.h"
#include "log_ring.h"

#define TICK_MS              1000
#define HASH_SLICE_BYTES     16384   // about 5 ms of SHA-256 per AppMain event
#define INSTALL_TIMEOUT_MS  120000   // for the VM's installer to report
#define GOAL_ATTEMPTS            3   // downloads of a goal before it fails
#define GOAL_RETRY_MS         5000   // after a failed download, before the next
#define GOAL_HOLDOFF_MS     300000   // a goal that could not be fetched, before it is tried again
#define GOAL_RESET_INSTALLS      3   // installs of a goal a reset cut short, with no application, before it stays failed
#define LOCK_RETRY_MS           10   // an AppMain handler that found the lock held, before it runs again

#define LOCK_BUSY_REPLY "busy: an application is starting; try again"

// The lock (bundle_mgr.h): this file's state and its NV records, shared by
// AppMain and the VM task. The VM task's calls take it and wait; AppMain's
// only try it and come back, so AppMain never waits for the VM task. With no
// lock (osMutexNew() failed, logged at init) every call runs unguarded.
static osMutexId_t s_lock;

static void lock(void)
{
  (void)osMutexAcquire(s_lock, osWaitForever);
}

static bool try_lock(void)
{
  return s_lock == NULL || osMutexAcquire(s_lock, 0) == osOK;
}

static void unlock(void)
{
  (void)osMutexRelease(s_lock);
}

// An AppMain handler's lock: held by the VM task, the handler runs again
// shortly instead, waiting in its own place.
static bool handler_lock(app_sure_t *later, AppEventHandler_t again)
{
  if (try_lock()) {
    return true;
  }
  post_event_sure_delayed(later, again, NULL, LOCK_RETRY_MS);
  return false;
}

typedef enum {
  ST_IDLE,
  ST_FETCHING,    // the bundle is downloading into the slot
  ST_VERIFYING,   // its header and hash, over the slot
  ST_INSTALLING,  // the VM is unpacking it
  ST_TRIAL,       // the VM runs the new directory until ready() and its quiet window (trial_plan.h)
} state_t;

static state_t s_state;
static bundle_info_t s_info;
static char s_hash_hex[2 * BUNDLE_HASH_LEN + 1];
static const uint8_t *s_slot;
static sha256_ctx_t s_sha;
static uint32_t s_hashed;
static uint64_t s_since_ms;           // when the current state began

static volatile bool s_install_pending;   // read by the VM task
static volatile bool s_trial;             // read by the VM task
static volatile bool s_ready;             // set by the VM task
static uint64_t s_ready_ms;               // when the tick first saw s_ready, 0 before
static bool s_passing;                    // the VM was asked to rename /apps/next (vm_post_trial_passed())
static volatile int8_t s_passed;          // the VM's answer: 1 renamed, -1 not, 0 none yet; PASS_UNMARKED
#define PASS_UNMARKED (-2)                 // no rename: NVM3 refused the pass's first mark
static volatile bool s_heap_failed;       // a heap-low restart in the window (bundle_mgr_trial_heap_low())
static volatile bool s_heap_low;          // the heap guard counts a low heap in the window (bundle_mgr_trial_heap_watch())
static volatile bool s_pass_due;          // a reset came after the rename and before the trial's end
static volatile bool s_other;             // on trial, another image runs: the check failed it, the copy returned
static volatile uint8_t s_claim;          // who ends the trial: the VM's pass or the core's failure (trial_claim())
// When the VM task last refused an install with the NV records unsettled
// after trying to move them in, 0 for none: until they settle, an install is
// refused on the event loop, with no restart of the application for nothing,
// but for one an hour, whose VM start tries the move again.
#define UNSETTLED_RETRY_MS 3600000u
static uint64_t s_unsettled_since;   // 64 bits: read and written under the lock only
// This VM start's answer to _boot.py's trial(), -1 before it asks: the start
// runs as it chose, so running() reads the same answer, though a lost pass
// may end the trial between them (bundle_mgr_start_trial()).
static volatile int8_t s_start_trial = -1;

// The trial in progress, in NV from its start to its end (trial_plan.h): a
// power loss restarts it at the next boot, as this record says it was, and
// counts it.
typedef struct {
  char app[BUNDLE_APP_MAX];
  char version[BUNDLE_VERSION_MAX];
  char hash[17];
  char goal[APP_ID_CHARS];   // "" unless the install was the goal's
  char pack[BUNDLE_PACK_MAX];   // the trial's pack, as every reader takes it (trial_pack())
  uint8_t powers;            // power losses it started again after
  uint8_t passed;            // written just before the rename: a reset after it ends the trial passed
  uint32_t trial_s;
} trial_rec_t;
static trial_rec_t s_rec;
_Static_assert(sizeof(trial_rec_t) <= NV_STAGE_TRIAL_REC_MAX, "the trial record as the pass's NV reserve counts it");

// The last outcome, for `app`.
static char s_last[96];

// The application the node lost at a VM start, and why (bundle_mgr_lost()).
typedef struct {
  app_err_t err;
  char why[64];
  char goal[APP_ID_CHARS];
} lost_msg_t;
static lost_msg_t s_lost_msg;   // written by the caller, then posted
static lost_msg_t s_lost;       // AppMain's

// The goal (app.set). An install is the goal's when it started from it; the
// CLI's are not, and never latch a failure. A goal that failed is latched:
// one whose bundle failed (it is bad, or this core cannot run it) in NV until
// app.set changes, since installing it again would fail again, after every
// reboot, or for a secure node's NO_SITE_KEY, until the site key is stored;
// one that could not be fetched in RAM, for GOAL_HOLDOFF_MS. Before
// the VM restarts to install a goal, the latch is written as TRIAL_RESET, so
// a reset during the install or the trial is a failure the next boot knows;
// in this boot it is armed, not a failure, until the install ends. A reset is
// no fault of the bundle's: when no application runs in its place (none was
// installed, or there was no copy to return to), the goal is installed again
// after GOAL_HOLDOFF_MS, GOAL_RESET_INSTALLS installs in all (reset_retry()).
typedef struct {
  char goal[APP_ID_CHARS];
  uint8_t err;     // app_err_t
  uint8_t tries;   // TRIAL_RESET: the goal's installs a reset cut short, this one included
} failed_rec_t;

static failed_rec_t s_failed;          // goal "" when none
static bool s_failed_nv;
static bool s_failed_armed;            // the latch is start_install()'s, for a reset: nothing failed yet
static uint64_t s_failed_ms;
static bool s_failed_loaded;
static bool s_for_goal;
static char s_goal[APP_ID_CHARS];      // the goal the attempts count toward
static uint32_t s_goal_attempts;
static uint8_t s_reset_tries;          // the goal's installs a reset cut short, carried from latch to latch
static uint64_t s_goal_end_ms;         // the last attempt's end
static char s_want_app[BUNDLE_APP_MAX];
static char s_want_version[BUNDLE_VERSION_MAX];

// What the running directory holds, as _boot.py reported it.
static char s_run_app[BUNDLE_APP_MAX];
static char s_run_version[BUNDLE_VERSION_MAX];
static char s_run_hash[17];
static bool s_run_dev;
static bool s_run_wrong_net;
static volatile bool s_run_hold;
static volatile bool s_hold_wanted;
static bool s_crash_loop;

// The rollback copy's bundle, as _boot.py found it: what `app rollback`
// returns to. Empty when there is none (one install or none, a copy given up
// to a download, or a rollback already made).
static char s_prev_app[BUNDLE_APP_MAX];
static char s_prev_version[BUNDLE_VERSION_MAX];

// `app rollback` asked _boot.py to restore the rollback copy at this VM
// restart; cleared when it reports (bundle_mgr_rolled_back()).
static volatile bool s_rollback;
static struct {
  bool ok;
  char why[64];
  char app[BUNDLE_APP_MAX];
  char version[BUNDLE_VERSION_MAX];
} s_rolled;

static void set_state(state_t st)
{
  static const app_state_t sta[] = {
    [ST_FETCHING] = APP_STA_DOWNLOADING,
    [ST_VERIFYING] = APP_STA_VERIFYING,
    [ST_INSTALLING] = APP_STA_INSTALLING,
    [ST_TRIAL] = APP_STA_TRIAL,
  };
  s_state = st;
  s_since_ms = get_system_time_ms();
  if (st != ST_IDLE) {
    features_get_app()->sta = sta[st];
    features_get_app()->err = APP_ERR_NONE;
  }
}

static void outcome(const char *fmt, const char *a, const char *b)
{
  (void)snprintf(s_last, sizeof s_last, fmt, a, b);
}

// ------------------------------------------------------------------ goal

static void forget_failed(void)
{
  if (s_failed_nv) {
    (void)nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_APP_FAILED);
  }
  memset(&s_failed, 0, sizeof s_failed);
  s_failed_nv = false;
  s_failed_armed = false;
}

static void latch_failed(const char *goal, app_err_t err, bool nv)
{
  memset(&s_failed, 0, sizeof s_failed);
  strncpy(s_failed.goal, goal, sizeof s_failed.goal - 1);
  s_failed.err = err;
  s_failed.tries = s_reset_tries + (err == APP_ERR_TRIAL_RESET);   // a download's failure keeps the count
  s_failed_nv = nv;
  s_failed_armed = false;
  s_failed_ms = get_system_time_ms();
  if (nv && nvm3_writeData(nvm3_defaultHandle, NV_KEY_APP_FAILED, &s_failed, sizeof s_failed) != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: the failed goal was not recorded\n");
  }
}

// The failure of the goal's install. One that a download again may cure
// waits GOAL_RETRY_MS, GOAL_ATTEMPTS times.
static void goal_failed(app_err_t err)
{
  bool fetch = err == APP_ERR_NOT_FOUND || err == APP_ERR_NET || err == APP_ERR_SLOT;
  s_goal_end_ms = get_system_time_ms();
  if (fetch && err != APP_ERR_NOT_FOUND && s_goal_attempts < GOAL_ATTEMPTS) {
    features_get_app()->sta = APP_STA_DOWNLOADING;
    return;
  }
  latch_failed(s_goal, err, !fetch);
  features_get_app()->sta = APP_STA_FAILED;
  features_get_app()->err = err;
}

static void fail(app_err_t err, const char *why)
{
  if (s_state == ST_INSTALLING || s_install_pending) {
    s_install_pending = false;
    (void)fw_slot_lease(false);
  }
  outcome("%s %s failed: ", s_info.app[0] ? s_info.app : "bundle", s_info.version);
  strncat(s_last, why, sizeof s_last - strlen(s_last) - 1);
  core_log(APP_LOG_LEVEL_WARNING, "Bundle: %s\n", s_last);
  set_state(ST_IDLE);
  if (s_for_goal) {
    s_for_goal = false;
    goal_failed(err);
  }
}

// ---------------------------------------------------------------- verify

static void verify_step(void *arg);
static bool s_rebuilt;   // the bundle being checked was rebuilt from a delta or a transit file
static bool refetch_signed(const char *why);

static void verify_next(void)
{
  static app_sure_t s_post;
  post_event_sure(&s_post, verify_step, NULL);
}

static bool unsettled(void);

static void start_install(void)
{
  if (s_unsettled_since != 0) {
    if (!unsettled()) {
      s_unsettled_since = 0;
    } else if (get_system_time_ms() - s_unsettled_since < UNSETTLED_RETRY_MS) {
      fail(APP_ERR_SLOT, "the last pass's NV records have not all moved in");
      return;
    }
  }
  if (!fw_slot_lease(true)) {
    fail(APP_ERR_SLOT, "the slot is busy");
    return;
  }
  if (s_for_goal) {
    latch_failed(s_goal, APP_ERR_TRIAL_RESET, true);
    s_failed_armed = true;
  }
  s_install_pending = true;
  s_trial = false;
  s_ready = false;
  s_hold_wanted = false;   // an install ends a crash loop: the restart below runs the bundle, not the hold
  set_state(ST_INSTALLING);
  app_log_info("Bundle: installing %s %s (%lu files); restarting the VM\n", s_info.app, s_info.version,
               (unsigned long)s_info.nfiles);
  vm_restart();
}

static void verify_step_locked(void)
{
  if (s_state != ST_VERIFYING) {
    return;
  }
  uint32_t body = s_info.hash_at;
  uint32_t n = body - s_hashed;
  if (n > HASH_SLICE_BYTES) {
    n = HASH_SLICE_BYTES;
  }
  sha256_update(&s_sha, s_slot + s_hashed, n);
  s_hashed += n;
  if (s_hashed < body) {
    verify_next();
    return;
  }
  uint8_t digest[SHA256_LEN];
  sha256_final(&s_sha, digest);
  if (memcmp(digest, s_slot + body, SHA256_LEN) != 0) {
    fw_slot_forget_staged();
    if (!refetch_signed("hash mismatch")) {
      fail(APP_ERR_BAD_BUNDLE, "hash mismatch");
    }
    return;
  }
  bundle_sig_verdict_t sig = bundle_sig_check(&s_info, s_slot, site_key_get());
  if (sig != BUNDLE_SIG_ACCEPT) {
    fw_slot_forget_staged();
    // A node holding no site key refuses every form alike.
    if (sig != BUNDLE_SIG_NO_KEY && refetch_signed(bundle_sig_verdict_name(sig))) {
      return;
    }
    fail(sig == BUNDLE_SIG_NO_KEY ? APP_ERR_NO_SITE_KEY : sig == BUNDLE_SIG_UNSIGNED ? APP_ERR_UNSIGNED : APP_ERR_BAD_SIGNATURE,
         bundle_sig_verdict_name(sig));
    return;
  }
  for (int i = 0; i < SHA256_LEN; i++) {
    (void)snprintf(s_hash_hex + 2 * i, 3, "%02x", digest[i]);
  }
  start_install();
}

static void verify_step(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (handler_lock(&s_later, verify_step)) {
    verify_step_locked();
    unlock();
  }
}

bool bundle_mgr_incompatible(uint32_t api, uint32_t mpy, char *why, size_t why_size)
{
  if (api > NODESCALE_API_VERSION) {
    (void)snprintf(why, why_size, "needs nodescale API %lu, this core has %u", (unsigned long)api,
                   (unsigned)NODESCALE_API_VERSION);
    return true;
  }
  if (mpy != 0 && !modnodescale_mpy_loads(mpy)) {
    (void)snprintf(why, why_size, ".mpy 0x%lx, this core loads 0x%lx", (unsigned long)mpy,
                   (unsigned long)modnodescale_mpy_version());
    return true;
  }
  return false;
}

// Check the staged bundle's header against this core, then hash it. @p rebuilt:
// it was rebuilt from a delta or a transit file just fetched, so a failed check
// fetches it signed and whole (refetch_signed()).
static void verify(bool rebuilt)
{
  s_rebuilt = rebuilt;
  uint32_t size = fw_slot_app_staged_size();
  s_slot = fw_slot_mapped();
  memset(&s_info, 0, sizeof s_info);
  if (size == 0 || s_slot == NULL) {
    if (!refetch_signed("the slot holds no bundle")) {
      fail(APP_ERR_BAD_BUNDLE, "the slot holds no bundle");
    }
    return;
  }
  uint32_t h = bundle_header_len(s_slot);
  bundle_err_t err = h == 0 || (uint64_t)BUNDLE_PREFIX_LEN + h > size
                         ? BUNDLE_E_MAGIC
                         : bundle_parse(s_slot + BUNDLE_PREFIX_LEN, h, size, &s_info);
  if (err != BUNDLE_OK) {
    fw_slot_forget_staged();
    if (!refetch_signed(bundle_err_name(err))) {
      fail(APP_ERR_BAD_BUNDLE, bundle_err_name(err));
    }
    return;
  }
  char why[64];
  if (s_for_goal && (strcmp(s_info.app, s_want_app) != 0 || strcmp(s_info.version, s_want_version) != 0)) {
    (void)snprintf(why, sizeof why, "it holds %s %s", s_info.app, s_info.version);
    fw_slot_forget_staged();
    if (!refetch_signed(why)) {
      fail(APP_ERR_BAD_BUNDLE, why);
    }
    return;
  }
  const char *core[BUNDLE_CORE_MAX];
  for (uint32_t i = 0; i < s_info.ncore; i++) {
    core[i] = s_info.core[i];
  }
  uint32_t required;
  if (bundle_mgr_incompatible(s_info.api, s_info.mpy, why, sizeof why) ||
      !dm_core_required_mask(core, s_info.ncore, &required, why, sizeof why)) {
    fail(APP_ERR_INCOMPATIBLE, why);
    return;
  }
  sha256_init(&s_sha);
  s_hashed = 0;
  set_state(ST_VERIFYING);
  verify_next();
}

// ----------------------------------------------------------------- fetch

static net_addr_t s_fetch_gateway;
static fw_fetch_result_t s_fetch_result;   // fetch_done()'s, while the lock was held

// The bundle is fetched in the first form the gateway serves: as a delta from
// the bundle that runs, <app>-<version>.<hash>.fpd; then in transit, .fpz;
// then signed and whole, .sfpk, which a gateway with a site key writes; then
// whole, .fpk (bundle.h). A gateway that signs makes its delta and transit
// file from the signed form, so either rebuilds the .sfpk byte for byte. A
// form that did not serve is followed by the next (not found, the image
// refused by the slot, a delta whose base is not the application's image, a
// stream that did not expand; the signed form only when not found),
// at once, in the same attempt, and from then on until the goal changes. A
// secure build installs only a signed bundle, so it never fetches the .fpk:
// with no signed form on the gateway the attempt ends, and the next, after
// the hold-off, starts again from the delta or the transit file, which the
// gateway makes once it has signed; or, when one of those was there and
// served nothing this node installs, from the signed form alone. A bundle rebuilt from a delta or
// a transit file that then fails its check (its hash, its signature, another
// application) is fetched signed and whole in the same way: only forward, so
// the signed form failing its own check ends the attempt. So is one a goal
// finds staged (multicast's, or a download a reset cut short in its check);
// one that fails before any gateway is heard (a goal's first tick after a
// boot) ends the attempt as NET, retried, never latched in NV. On a secure
// node holding no site key, any of these ends it at once as NO_SITE_KEY,
// gateway or none, latched until a key is stored, as start_fetch() does.
// A transfer that failed is tried again as it was. The bundle that runs is
// the same in every form, and every form is checked the same way once staged
// (verify()).
typedef enum {
  FETCH_DELTA,
  FETCH_TRANSIT,
  FETCH_SIGNED,
  FETCH_WHOLE,
  FETCH_STAGED,   // never fetched: the bundle a goal found in the slot
} fetch_form_t;

#if defined(NODESCALE_SECURE_BUILD)
#define FETCH_LAST FETCH_SIGNED
#else
#define FETCH_LAST FETCH_WHOLE
#endif

static fetch_form_t s_fetch_form;          // the form the download running asks for
static char s_fetch_app[BUNDLE_APP_MAX];   // the bundle the download is for, as asked
static char s_fetch_version[BUNDLE_VERSION_MAX];
static char s_fallback_for[APP_ID_CHARS];  // "<app>@<version>" whose fetch starts at s_fallback
static fetch_form_t s_fallback;
static bool s_fallback_checked;            // s_fallback came from a rebuilt bundle that failed its check

static void fetch_done(fw_fetch_result_t result);

static bool fetch_form(fetch_form_t form)
{
  static const char *const ext[] = { BUNDLE_DELTA_EXT, BUNDLE_Z_EXT, BUNDLE_SIGNED_EXT, BUNDLE_EXT };
  char name[TFTP_GET_FILENAME_MAX];
  const char *app = s_fetch_app;
  const char *version = s_fetch_version;
  int n = form == FETCH_DELTA
              ? snprintf(name, sizeof name, "%s-%s.%s.%s", app, version, features_get_app()->hash, ext[form])
              : snprintf(name, sizeof name, "%s-%s.%s", app, version, ext[form]);
  bool z = form == FETCH_DELTA || form == FETCH_TRANSIT;
  if (n >= (int)sizeof name ||
      !fw_fetch_start_file(z ? FW_IMAGE_APP_Z : FW_IMAGE_APP, name, 0.0f, &s_fetch_gateway, fetch_done)) {
    return false;
  }
  s_fetch_form = form;
  app_log_info("Bundle: downloading %s\n", name);
  return true;
}

// The form an attempt starts from: the one fallen back to for this bundle,
// else the delta while a bundle runs (app.hash), else the transit file: a node
// running no bundle has no base for a delta.
static fetch_form_t first_form(void)
{
  char id[APP_ID_CHARS];
  (void)snprintf(id, sizeof id, "%s@%s", s_fetch_app, s_fetch_version);
  return strcmp(id, s_fallback_for) == 0           ? s_fallback
         : strlen(features_get_app()->hash) == 16 ? FETCH_DELTA
                                                  : FETCH_TRANSIT;
}

static void fetch_next(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (!handler_lock(&s_later, fetch_next)) {
    return;
  }
  if (s_state == ST_FETCHING && !fetch_form(first_form())) {
    fail(APP_ERR_NET, "the download did not start");
  }
  unlock();
}

// From now on, this bundle is fetched as @p form, starting at once.
// @p checked: a form before @p form was there but served nothing this node
// installs (it did not stage, or what it rebuilt failed its check); once so
// for a bundle, so for the rest of its fallbacks.
static void fall_back(fetch_form_t form, bool checked, const char *what, const char *why)
{
  static const char *const as[] = { "as a delta", "in transit", "signed", "whole", "staged" };
  char id[APP_ID_CHARS];
  (void)snprintf(id, sizeof id, "%s@%s", s_fetch_app, s_fetch_version);
  checked = checked || (s_fallback_checked && strcmp(id, s_fallback_for) == 0);
  (void)snprintf(s_fallback_for, sizeof s_fallback_for, "%s", id);
  s_fallback = form;
  s_fallback_checked = checked;
  app_log_info("Bundle: %s %s %s %s; fetching it %s\n", s_fallback_for, as[s_fetch_form], what, why, as[form]);
  static app_sure_t s_post;
  post_event_sure(&s_post, fetch_next, NULL);
}

// A form that did not serve: fetch the next at once, in the same attempt. The
// signed form is followed only when the gateway has none (it holds no site
// key): one it has and that did not serve would not serve unsigned either.
// A secure build follows it with nothing (FETCH_LAST). A failure that says
// nothing about the form (no answer, the slot busy or taken by another
// writer, a write that failed, a read-back that does not match what arrived)
// ends the attempt instead, so the next one asks for the same form again; the
// slot refusing the form itself (FW_FETCH_REFUSED: too big, no room, a first
// block it does not take) falls back like a form that is not there.
static bool fetch_next_instead(fw_fetch_result_t result)
{
  if (s_fetch_form == FETCH_LAST || result == FW_FETCH_NET || result == FW_FETCH_SLOT || result == FW_FETCH_CRC ||
      (s_fetch_form == FETCH_SIGNED && result != FW_FETCH_NOT_FOUND)) {
    return false;
  }
  fall_back((fetch_form_t)(s_fetch_form + 1), result != FW_FETCH_NOT_FOUND, result == FW_FETCH_NOT_FOUND ? "is not" : "did not stage",
            result == FW_FETCH_NOT_FOUND ? "on the gateway" : fw_fetch_result_name(result));
  return true;
}

// A bundle rebuilt from a delta or a transit file, or found staged, that failed
// its check (verify()): fetch it signed and whole, in the same attempt. The
// gateway made that form from a bundle this node does not install (unsigned,
// signed by another key, another build); the signed form is the one it would
// install.
static bool refetch_signed(const char *why)
{
  if (!s_rebuilt) {
    return false;
  }
  s_rebuilt = false;
  // The bundle asked for, which is what a failure from here names.
  memset(&s_info, 0, sizeof s_info);
  strncpy(s_info.app, s_fetch_app, sizeof s_info.app - 1);
  strncpy(s_info.version, s_fetch_version, sizeof s_info.version - 1);
#if defined(NODESCALE_SECURE_BUILD)
  // A node holding no site key refuses the signed form too, so it fails as
  // NO_SITE_KEY without the download, as start_fetch() does, gateway or none.
  if (site_key_get() == NULL) {
    char reason[96];   // the verdict, then why the slot's bundle failed
    (void)snprintf(reason, sizeof reason, "%s (%s)", bundle_sig_verdict_name(BUNDLE_SIG_NO_KEY), why);
    fail(APP_ERR_NO_SITE_KEY, reason);
    return true;
  }
#endif
  if (!net_core_gateway(&s_fetch_gateway)) {
    char reason[96];   // why it is not fetched signed, then why the slot's bundle failed
    (void)snprintf(reason, sizeof reason, "no gateway heard to fetch it signed (%s)", why);
    fail(APP_ERR_NET, reason);
    return true;
  }
  set_state(ST_FETCHING);
  fall_back(FETCH_SIGNED, true, "failed its check:", why);
  return true;
}

static void fetch_again(void *arg)
{
  (void)arg;
  fetch_done(s_fetch_result);
}

static void fetch_done_locked(fw_fetch_result_t result)
{
  if (s_state != ST_FETCHING || s_fetch_form == FETCH_STAGED) {
    return;
  }
  if (result != FW_FETCH_OK && fetch_next_instead(result)) {
    return;
  }
#if defined(NODESCALE_SECURE_BUILD)
  if (result == FW_FETCH_NOT_FOUND && s_fetch_form == FETCH_SIGNED) {
    // Reached because no other form was there: the gateway, once it signs,
    // makes the delta and the transit file too, so the next attempt starts
    // from them. Reached because one was there and served nothing this node
    // installs: the next asks for the signed form alone, not that one again.
    if (!s_fallback_checked) {
      s_fallback_for[0] = '\0';
    }
    fail(APP_ERR_NOT_FOUND, "no signed form on the gateway");   // the .fpk would not install
    return;
  }
#endif
  if (result != FW_FETCH_OK) {
    app_err_t err = result == FW_FETCH_NOT_FOUND ? APP_ERR_NOT_FOUND
                    : result == FW_FETCH_SLOT || result == FW_FETCH_REFUSED ? APP_ERR_SLOT
                    : result == FW_FETCH_VERIFY  ? APP_ERR_BAD_BUNDLE
                                                 : APP_ERR_NET;
    fail(err, fw_fetch_result_name(result));
    return;
  }
  verify(s_fetch_form == FETCH_DELTA || s_fetch_form == FETCH_TRANSIT);
}

static void fetch_done(fw_fetch_result_t result)
{
  s_fetch_result = result;
  static app_sure_t s_later;
  if (handler_lock(&s_later, fetch_again)) {
    fetch_done_locked(result);
    unlock();
  }
}

// --------------------------------------------------------- from the VM

static void on_install_refused(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (!handler_lock(&s_later, on_install_refused)) {
    return;
  }
  if (s_state == ST_INSTALLING) {
    if (s_for_goal) {
      forget_failed();   // start_install()'s latch for a reset in the install: none came
    }
    fail(APP_ERR_SLOT, "the last pass's NV records have not all moved in");
  }
  unlock();
}

static void adopt_pack_of(const char *pack);
static void load_nv_pack(void);
static char s_nv_pack[APP_PACK_CHARS];   // defined below, by load_nv_pack()
static bool s_nv_pack_loaded;

// A pass known renamed whose mark NVM3 refused (adopt_pack_of()): it waits
// in this boot as a marked one would. After a reset its application's own
// start, installed, settles it before any install.
static volatile bool s_rename_held;
static char s_rename_pack[NV_STAGE_PACK_MAX];

// The pack of the trial, or of the pass it left: the one answer every reader
// takes, from NV (a reader of another copy, the trial's RAM, would find it
// emptied by a reset). The trial's record while there is one
// (its pack written at its start, from the bundle); else a committed move's;
// else the staging range's; false, with the records' owner in @p out, when
// none names one.
static bool trial_pack(char out[NV_STAGE_PACK_MAX])
{
  trial_rec_t r;
  size_t len;
  uint32_t type;
  memset(out, 0, NV_STAGE_PACK_MAX);
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_APP_TRIAL, &type, &len) == ECODE_NVM3_OK &&
      len == sizeof r && nvm3_readData(nvm3_defaultHandle, NV_KEY_APP_TRIAL, &r, sizeof r) == ECODE_NVM3_OK) {
    memcpy(out, r.pack, sizeof r.pack);
    out[sizeof r.pack - 1u] = '\0';
    return true;
  }
  if (nv_stage_moving_pack(out) || nv_stage_staged_pack(out)) {
    return true;
  }
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  (void)snprintf(out, NV_STAGE_PACK_MAX, "%s", s_nv_pack);
  return false;
}

_Static_assert(NV_STAGE_PACK_MAX == 32, "bundle_mgr_trial_pack()'s buffer");
_Static_assert(BUNDLE_PACK_MAX <= NV_STAGE_PACK_MAX, "a pack's name in the staging's records");
bool bundle_mgr_trial_pack(char out[32])
{
  lock();
  bool named = trial_pack(out);
  unlock();
  return named;
}

// A pass known renamed whose mark NVM3 refused, waiting in this boot: its
// staging this pack's, marked once, never, or not recorded at all.
static bool rename_held(void)
{
  char p[NV_STAGE_PACK_MAX];
  if (!s_rename_held || nv_stage_moving()) {
    return false;
  }
  if (!nv_stage_staged_pack(p)) {
    return true;
  }
  return strcmp(p, s_rename_pack) == 0 && !nv_stage_waiting(p);
}

// The staging dropped, and with it a held pass's claim: whoever clears it
// (an install, the owner started installed, a committed move finished)
// settles what it named (otherwise a rollback that clears the stage record
// leaves the hold, and the next install adopts the dead pack over the running
// one's records).
static uint32_t stage_clear(void)
{
  s_rename_held = false;
  return nv_stage_clear();
}

// Whether an install must wait (nv_stage_unsettled()), or the held pass.
static bool unsettled(void)
{
  return nv_stage_unsettled() || rename_held();
}

// The VM task, as _boot.py asks, before anything of the install is written:
// the check start_install() made on the event loop, made again here, where no
// adopt can run beside it, so a move or a pass's unmoved records that came
// since are never dropped by the trial's start.
bool bundle_mgr_install_starts(void)
{
  lock();
  char due[NV_STAGE_PACK_MAX];
  if (s_install_pending && nv_stage_moving()) {
    (void)stage_clear();   // a committed move: finished, its records the moving pack's
  }
  if (s_install_pending && nv_stage_moving()) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: the NV records' move did not finish; no install until it does\n");
  }
  bool held = s_install_pending && rename_held();
  if (s_install_pending && !held && nv_stage_unsure()) {
    // A pass lost to a reset that may have come before its rename: its
    // records are not known to be the application's, so they go and the
    // installed pack's stay. An application's
    // start would have settled them (bundle_mgr_app_started()).
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: a lost pass's NV records were dropped; its rename is unknown\n");
    (void)stage_clear();
  }
  if (s_install_pending && (held || nv_stage_waiting(due))) {
    // A pass's records not yet moved in, whichever application ran since
    // (its own, its hold, or another pack's hold, its image lost): the pass
    // took effect, so its pack owns them, and the move is made now. A trial
    // would otherwise drop them, or write into them.
    if (held) {
      (void)snprintf(due, sizeof due, "%s", s_rename_pack);
    } else {
      (void)trial_pack(due);
    }
    adopt_pack_of(due);
  }
  if (s_install_pending && unsettled()) {
    s_install_pending = false;
    s_unsettled_since = get_system_time_ms();
    s_unsettled_since += s_unsettled_since == 0;
    static app_sure_t s_post;
    post_event_sure(&s_post, on_install_refused, NULL);
    unlock();
    return false;
  }
  bool pending = s_install_pending;
  unlock();
  return pending;
}

bool bundle_mgr_install_pending(void)
{
  return s_install_pending;
}

const bundle_info_t *bundle_mgr_info(void)
{
  return &s_info;
}

const char *bundle_mgr_hash_hex(void)
{
  return s_hash_hex;
}

const uint8_t *bundle_mgr_slot(void)
{
  return s_slot;
}

bool bundle_mgr_trial(void)
{
  return s_trial;
}

void bundle_mgr_vm_starts(void)
{
  s_start_trial = -1;
}

bool bundle_mgr_start_trial(void)
{
  if (s_start_trial < 0) {
    s_start_trial = s_trial ? 1 : 0;
  }
  return s_start_trial == 1;
}

typedef struct {
  bool ok;
  char why[64];
} installed_msg_t;
static installed_msg_t s_installed;

// The record's strings and the live ones, either way: @p to_rec copies the
// live into the record.
static void trial_rec_copy(bool to_rec)
{
  static const struct {
    char *live, *rec;
    uint8_t n;
  } k[] = {
      {s_info.app, s_rec.app, sizeof s_rec.app},
      {s_info.version, s_rec.version, sizeof s_rec.version},
      {s_hash_hex, s_rec.hash, sizeof s_rec.hash},
      {s_goal, s_rec.goal, sizeof s_rec.goal},
      {s_info.pack, s_rec.pack, sizeof s_rec.pack},
  };
  for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
    char *d = to_rec ? k[i].rec : k[i].live;
    strncpy(d, to_rec ? k[i].live : k[i].rec, k[i].n - 1u);
    d[k[i].n - 1u] = '\0';
  }
}

// A trial starts, or starts again after a power loss: its record in NV.
static void start_trial(void)
{
  if (nvm3_writeData(nvm3_defaultHandle, NV_KEY_APP_TRIAL, &s_rec, sizeof s_rec) != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: the trial was not recorded\n");
  }
  set_state(ST_TRIAL);
}

static void on_installed_locked(void)
{
  if (s_state != ST_INSTALLING) {
    return;
  }
  (void)fw_slot_lease(false);
  if (!s_installed.ok) {
    fw_slot_forget_staged();
    fail(APP_ERR_UNPACK, s_installed.why);
    return;
  }
  // A why on success is what the install gave up for it, to append as it
  // stands (_install.py: "; the rollback copy was given up for room").
  app_log_info("Bundle: %s %s installed%s; trial of %lu s\n", s_info.app, s_info.version, s_installed.why,
               (unsigned long)s_info.trial_s);
  memset(&s_rec, 0, sizeof s_rec);
  trial_rec_copy(true);
  if (!s_for_goal) {
    s_rec.goal[0] = '\0';
  }
  s_rec.trial_s = s_info.trial_s;
  start_trial();
}

static void on_installed(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (handler_lock(&s_later, on_installed)) {
    on_installed_locked();
    unlock();
  }
}

void bundle_mgr_installed(bool ok, const char *why)
{
  lock();
  // The VM goes on to start the trial in the same start, so the trial is
  // set up here, before _boot.py asks for it and main.py calls ready(): its
  // flags, and an empty staging range for an application of another pack to
  // write nodescale.nv into (nv_stage.h).
  s_ready = false;
  s_ready_ms = 0;
  s_passing = false;
  s_passed = 0;
  s_heap_failed = false;
  s_heap_low = false;
  s_pass_due = false;
  s_other = false;
  s_claim = TRIAL_CLAIM_NONE;
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  if (ok) {
    s_rename_held = false;   // the staging cleared below (stage_clear())
    nv_stage_start_trial(s_info.pack, s_nv_pack);
  }
  s_installed.ok = ok;
  strncpy(s_installed.why, why != NULL ? why : "", sizeof s_installed.why - 1);
  s_trial = ok;
  s_install_pending = false;
  static app_sure_t s_post;
  post_event_sure(&s_post, on_installed, NULL);
  unlock();
}

// In the VM task, as ready() returns: the quiet window starts.
void bundle_mgr_trial_ready(void)
{
  lock();
  s_ready = true;
  unlock();
}

// In the VM task, just before /apps/next becomes /apps/active: a reset from
// here on ends the trial passed at the next boot (resume_trial()). False to
// leave it be: the trial ended, or another image runs.
static bool trial_renaming_locked(void)
{
  if (!s_trial || s_other || !trial_claim(&s_claim, TRIAL_CLAIM_PASS, false)) {
    return false;   // ended, or the core is failing it
  }
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  char pack[NV_STAGE_PACK_MAX];
  if (trial_pack(pack) && strcmp(pack, s_nv_pack) != 0 && !nv_stage_mark_passed(pack)) {
    // No mark, no rename: a store the core has filled past the trial's
    // reserve fails the trial, and the old application keeps its records
    // (renamed unmarked, a second refusal and a reset would drop the passed
    // pack's records, that boot logging nothing). With no rollback copy (a node's first bundle, or an install
    // over an application that was not a clean /apps/active) a failure
    // leaves no application, a site visit: the healthy trial renames
    // unmarked instead. A copy given up for room is not
    // this: the install keeps the application that ran as the new copy.
    slot_area_t area;
    app_area_get(&area);
    if (area.copy != 0) {
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: NVM3 refused the pass's mark; the trial fails and rolls back\n");
      s_passed = PASS_UNMARKED;
      return false;
    }
    core_log(APP_LOG_LEVEL_ERROR,
             "ERROR: Bundle: NVM3 refused the pass's mark; with no copy the trial passes unmarked\n");
  }
  s_rec.passed = 1;
  if (nvm3_writeData(nvm3_defaultHandle, NV_KEY_APP_TRIAL, &s_rec, sizeof s_rec) != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: the trial's pass was not recorded\n");
  }
  return true;
}

bool bundle_mgr_trial_renaming(void)
{
  lock();
  bool renaming = trial_renaming_locked();
  unlock();
  return renaming;
}

bool bundle_mgr_trial_pass_due(void)
{
  return s_trial && s_pass_due && !s_other;
}

// In the VM task, once /apps/next is /apps/active: the pack owns NV only now,
// so a trial that fails in its window returns to an application whose
// records another pack's never purged.
void bundle_mgr_trial_passed(bool renamed)
{
  lock();
  if (renamed) {
    // The trial's pack, whichever ran the pass (its application or a hold),
    // after a reset too; the owner when nothing names one (the records' own
    // pack's upgrade, which stages nothing).
    char pack[NV_STAGE_PACK_MAX];
    (void)trial_pack(pack);
    adopt_pack_of(pack);
  }
  s_passed = renamed ? 1 : -1;
  unlock();
}

bool bundle_mgr_trial_window(void)
{
  return s_trial && s_ready;
}

void bundle_mgr_trial_heap_low(void)
{
  s_heap_failed = true;
}

void bundle_mgr_trial_heap_watch(bool low)
{
  s_heap_low = low;
}

// app.cur and app.hash: the bundle running, but not one on trial, which is
// reported once it passes.
static void report_cur(const char *app, const char *version, const char *hash)
{
  app_properties_t *a = features_get_app();
  if (app[0] == '\0') {
    a->cur[0] = '\0';
  } else {
    (void)snprintf(a->cur, sizeof a->cur, "%s@%s", app, version);
  }
  (void)snprintf(a->hash, sizeof a->hash, "%.16s", hash);
}

static void on_running(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (!handler_lock(&s_later, on_running)) {
    return;
  }
  if (!s_trial) {
    report_cur(s_run_app, s_run_version, s_run_hash);
  }
  app_properties_t *a = features_get_app();
  a->dev = s_run_dev;
  a->wrongNet = s_run_wrong_net;
  if (s_run_app[0] != '\0') {
    s_lost.err = APP_ERR_NONE;   // a bundle runs again
  }
  if (s_state == ST_TRIAL) {
    s_since_ms = get_system_time_ms();   // the trial's clock runs from its VM start, not the boot
  }
  unlock();
}

void bundle_mgr_running(const char *app, const char *version, const char *hash, bool dev, bool wrong_net,
                        bool hold)
{
  lock();
  s_run_hold = hold;
  strncpy(s_run_app, app, sizeof s_run_app - 1);
  s_run_app[sizeof s_run_app - 1] = '\0';
  strncpy(s_run_version, version, sizeof s_run_version - 1);
  s_run_version[sizeof s_run_version - 1] = '\0';
  strncpy(s_run_hash, hash, sizeof s_run_hash - 1);
  s_run_hash[sizeof s_run_hash - 1] = '\0';
  s_run_dev = dev;
  s_run_wrong_net = wrong_net;
  // On trial, the image failed its check and the copy came back
  // (_install.start()): the trial has nothing to pass.
  s_other = s_trial && !hold && strncmp(s_run_hash, s_hash_hex, 16) != 0;
  static app_sure_t s_post;
  post_event_sure(&s_post, on_running, NULL);
  unlock();
}

bool bundle_mgr_holding(void)
{
  return s_run_hold;
}

void bundle_mgr_crash_loop(bool wanted, bool looping)
{
  s_hold_wanted = wanted;
  s_crash_loop = looping;
}

bool bundle_mgr_hold_wanted(void)
{
  return s_hold_wanted;
}

static void load_failed(void);

static void on_lost(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (!handler_lock(&s_later, on_lost)) {
    return;
  }
  s_lost = s_lost_msg;
  core_log(APP_LOG_LEVEL_WARNING, "Bundle: %s is not run: %s\n", s_lost.goal[0] ? s_lost.goal : "the application",
                s_lost.why);
  const app_properties_t *a = features_get_app();
  if (s_lost.err == APP_ERR_INCOMPATIBLE && s_lost.goal[0] != '\0' && strcmp(s_lost.goal, a->set) == 0) {
    if (!s_failed_loaded) {
      load_failed();
    }
    latch_failed(s_lost.goal, APP_ERR_INCOMPATIBLE, true);
  }
  unlock();
}

void bundle_mgr_lost(app_err_t err, const char *why, const char *app, const char *version)
{
  memset(&s_lost_msg, 0, sizeof s_lost_msg);
  s_lost_msg.err = err;
  strncpy(s_lost_msg.why, why != NULL ? why : "", sizeof s_lost_msg.why - 1);
  if (app != NULL && app[0] != '\0') {
    (void)snprintf(s_lost_msg.goal, sizeof s_lost_msg.goal, "%s@%s", app, version != NULL ? version : "");
  }
  static app_sure_t s_post;
  post_event_sure(&s_post, on_lost, NULL);
}

bool bundle_mgr_busy(void)
{
  return s_state != ST_IDLE || s_install_pending || s_rollback;
}

// ------------------------------------------------- the application's pack
//
// An application's feature-set keys are unique within the core and its pack
// (TheoryOfOps.md 5.3): another pack's may mean other sets. So the sets an application
// of another pack registered go when one starts, and NV keeps the registered
// sets' records for one pack only: the one installed last. nodescale.nv's records
// are the same pack's.

static char s_nv_pack[APP_PACK_CHARS];   // whose application-set records NV holds
_Static_assert(APP_PACK_CHARS <= NV_STAGE_PACK_MAX, "a pack fits the move's record");
static bool s_nv_pack_loaded;

static void load_nv_pack(void)
{
  uint32_t type;
  size_t len;
  memset(s_nv_pack, 0, sizeof s_nv_pack);
  // A committed move's pack owns the records already, NV_KEY_APP_PACK still
  // naming the one before until the move finishes (nv_stage.h).
  char moving[NV_STAGE_PACK_MAX];
  if (nv_stage_moving_pack(moving)) {
    // A pack's name is 23 characters at most (bundle.py), the move record's
    // room more.
    (void)snprintf(s_nv_pack, sizeof s_nv_pack, "%.*s", (int)(sizeof s_nv_pack - 1u), moving);
    s_nv_pack_loaded = true;
    return;
  }
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_APP_PACK, &type, &len) == ECODE_NVM3_OK &&
      len < sizeof s_nv_pack) {
    (void)nvm3_readData(nvm3_defaultHandle, NV_KEY_APP_PACK, s_nv_pack, len);
  }
  s_nv_pack_loaded = true;
}

// The running pack owns the application-set records from now. The caller
// holds this file's lock; the data model's is taken here, across the whole
// adopt, since the purge and the commit read the sets and a gateway write's
// commit between them would write the dead pack's records back.
// nodescale.nv's records go first: the old pack's are deleted and what the
// application wrote on trial moves in (nv_stage.c). The trial kept the
// move's room (NV_STAGE_RESERVE); if NVM3 refuses the move anyway, nothing
// changes: the records stay staged and its pack's (NV_KEY_APP_STAGE), the
// application on them, no install of another pack starts (start_install()),
// and the next start of it adopts again.
static void adopt_pack_of(const char *pack)
{
  (void)data_model_lock(UINT32_MAX);
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  if (strcmp(pack, s_nv_pack) != 0) {
    // Each caller knows the pack's image took effect: marked so first, before
    // the staged records could be lost, a move NVM3 refuses waits for its
    // next try, before any install (bundle_mgr_install_starts()). A full
    // store that refuses the mark gets the room of the old pack's records,
    // dead now, and the mark again (held only in RAM, a reset and a crash
    // loop would lose the pass). Refused even then,
    // an NVM3 fault: held in this boot.
    if (!nv_stage_mark_renamed(pack)) {
      (void)nv_purge_app_sets();
      uint32_t n = nv_stage_drop_owners();
      if (n != 0) {
        app_log_info("Bundle: %lu nodescale.nv records of the last pack deleted for the pass's mark\n", (unsigned long)n);
      }
    }
    if (!nv_stage_mark_renamed(pack)) {
      s_rename_held = true;
      (void)snprintf(s_rename_pack, sizeof s_rename_pack, "%s", pack);
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: NVM3 refused the trial's NV records' move; the next start tries again\n");
      data_model_unlock();
      return;
    }
    s_rename_held = false;
    // The last pack's sets go first: it is dead either way (this pack
    // passed its trial, or a rollback passed it by), and a reset once the
    // move below commits leaves this pack the owner, never adopting again.
    (void)nv_purge_app_sets();
    nv_stage_adopt_t moved = nv_stage_adopt(pack);
    if (moved == NV_STAGE_NOT_MOVED) {
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: NVM3 refused the trial's NV records' move; the next start tries again\n");
      data_model_unlock();
      return;
    }
    if (moved == NV_STAGE_MOVING) {
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: the NV records did not all move in; the next boot finishes it\n");
    }
    (void)snprintf(s_nv_pack, sizeof s_nv_pack, "%s", pack);
    app_log_info("Bundle: NV keeps pack \"%s\"'s application sets now\n", pack);
  }
  nv_set_app_sets_kept(strcmp(features_get_app()->pack, s_nv_pack) == 0);
  (void)commit_nv();
  data_model_unlock();
}

static void adopt_pack(void)
{
  adopt_pack_of(features_get_app()->pack);
}

void bundle_mgr_app_started(const char *pack, uint32_t required, bool installed)
{
  lock();
  (void)data_model_lock(UINT32_MAX);   // the sets: the last pack's dropped, the required enabled
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  app_properties_t *a = features_get_app();
  if (strcmp(a->pack, pack) != 0) {
    if (data_model_set_count() > FEATURE_SET_COUNT) {
      app_log_info("Bundle: pack \"%s\" follows \"%s\"; the last pack's sets are dropped\n", pack, a->pack);
    }
    data_model_clear_registered();
    (void)snprintf(a->pack, sizeof a->pack, "%s", pack);
  }
  dm_core_require(required);
  bool owner = strcmp(pack, s_nv_pack) == 0;
  nv_set_app_sets_kept(owner);
  if (!owner && installed) {
    adopt_pack();
  } else if (owner && (installed || nv_stage_moving())) {
    // What an application of another pack wrote on a trial that failed; or,
    // the owner's move unfinished, the move finished, the safe hold's start
    // too, since no install starts until it is (start_install()).
    (void)stage_clear();
  }
  data_model_unlock();
  unlock();
}

static const char *dev_pack_locked(const char *pack)
{
  if (!s_nv_pack_loaded) {
    load_nv_pack();
  }
  if (s_nv_pack[0] == '\0' || strcmp(pack, s_nv_pack) == 0) {
    return pack;   // no installed pack's records to keep or drop
  }
  if (pack[0] == '\0') {
    // Adopting "" would delete the installed pack's records and sets with no
    // trial.
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: /apps/dev's app.json names no pack; it runs as the installed pack \"%s\"\n",
             s_nv_pack);
    return s_nv_pack;
  }
  core_log(APP_LOG_LEVEL_WARNING, "Bundle: /apps/dev's app.json names pack \"%s\", not the installed \"%s\": \"%s\"'s records go\n",
           pack, s_nv_pack, s_nv_pack);
  return pack;
}

const char *bundle_mgr_dev_pack(const char *pack)
{
  lock();
  const char *runs_as = dev_pack_locked(pack);
  unlock();
  return runs_as;
}

// ------------------------------------------------------------------ goal

// The state between installs: the safe hold running in the application's
// place, with why; else the goal's latched failure; else what the VM says of
// the application. A crash loop names itself while it is held or retried.
static void report_idle(void)
{
  app_properties_t *a = features_get_app();
  bool failed = s_failed.goal[0] != '\0' && strcmp(s_failed.goal, a->set) == 0;
  vm_status_t vm;
  vm_status(&vm);
  if (s_run_hold && vm.app == VM_APP_RUNNING) {
    a->sta = APP_STA_HOLD;
    a->err = s_crash_loop ? APP_ERR_CRASH_LOOP : failed ? s_failed.err : s_lost.err;
    return;
  }
  if (failed) {
    a->sta = APP_STA_FAILED;
    a->err = s_failed.err;
    return;
  }
  a->err = s_crash_loop ? APP_ERR_CRASH_LOOP : s_lost.err;
  switch (vm.app) {
    case VM_APP_RUNNING: a->sta = APP_STA_ACTIVE; break;
    case VM_APP_CRASHED:
    case VM_APP_HUNG:    a->sta = APP_STA_CRASHED; break;
    case VM_APP_EXITED:
    case VM_APP_STOPPED: a->sta = APP_STA_STOPPED; break;
    default:             a->sta = APP_STA_IDLE; break;
  }
}

// "<app>@<version>" into its parts, each a name the bundle format allows.
static bool parse_goal(const char *goal, char *app, size_t app_size, char *version, size_t version_size)
{
  const char *at = strchr(goal, '@');
  if (at == NULL || at == goal || at[1] == '\0' || (size_t)(at - goal) >= app_size || strlen(at + 1) >= version_size) {
    return false;
  }
  memcpy(app, goal, (size_t)(at - goal));
  app[at - goal] = '\0';
  strcpy(version, at + 1);
  for (const char *c = app; *c; c++) {
    if (!(islower((unsigned char)*c) || isdigit((unsigned char)*c) || *c == '_')) {
      return false;
    }
  }
  for (const char *c = version; *c; c++) {
    if (!(isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '+')) {
      return false;
    }
  }
  return true;
}

// Whether the slot holds a staged bundle, checked when it was staged, that
// names itself @p app @p version: one a campaign delivered, or a download
// not yet installed. AppMain (the console's `app` too), so one static parse
// serves every call: a bundle_info_t is 3.7 KB, too big for a task's stack.
static bool staged_is(const char *app, const char *version)
{
  static bundle_info_t info;
  uint32_t size = fw_slot_app_staged_size();
  const uint8_t *slot = fw_slot_mapped();
  if (size == 0 || slot == NULL) {
    return false;
  }
  uint32_t h = bundle_header_len(slot);
  memset(&info, 0, sizeof info);
  if (h == 0 || (uint64_t)BUNDLE_PREFIX_LEN + h > size ||
      bundle_parse(slot + BUNDLE_PREFIX_LEN, h, size, &info) != BUNDLE_OK) {
    return false;
  }
  return strcmp(info.app, app) == 0 && strcmp(info.version, version) == 0;
}

// ------------------------------------------------------------ enrollment
//
// app.set "-<app>@<version>" enrolls the node for that bundle by multicast,
// as a negative firmware goal does for an image (MulticastUpdate.md): the
// receiver takes the campaign whose tag is the CRC-32 of "<app>@<version>"
// and stages the bundle in the slot; nothing is installed. A goal naming the
// staged bundle (an ordinary app rollout) then installs it with no download.

static char s_enr_app[BUNDLE_APP_MAX];
static char s_enr_version[BUNDLE_VERSION_MAX];

static bool enrolled(const app_properties_t *a)
{
  return a->set[0] == '-';
}

// Every tick: hand the receiver the enrollment app.set holds, or none.
static void enrollment_tick(void)
{
  const app_properties_t *a = features_get_app();
  uint32_t tag = 0;
  if (enrolled(a) && parse_goal(a->set + 1, s_enr_app, sizeof s_enr_app, s_enr_version, sizeof s_enr_version)) {
    tag = crc32_update(0, a->set + 1, strlen(a->set + 1));
  }
  mfota_rx_set_app_tag(tag);
}

// The state of an enrollment, over report_idle()'s: STAGED once the bundle is
// in the slot, DOWNLOADING while the receiver assembles it, FAILED while its
// last image failed (the next pass begins it again); otherwise the running
// application's state stands.
static void report_enrolled(app_properties_t *a)
{
  if (!parse_goal(a->set + 1, s_enr_app, sizeof s_enr_app, s_enr_version, sizeof s_enr_version)) {
    a->sta = APP_STA_FAILED;
    a->err = APP_ERR_BAD_GOAL;
    a->pct = 0;
    return;
  }
  mfota_asm_status_t img;
  mfota_asm_get_status(&img);
  if (staged_is(s_enr_app, s_enr_version)) {
    a->sta = APP_STA_STAGED;
    a->err = APP_ERR_NONE;
    a->pct = 100;
  } else if (img.in_progress && (img.target == FW_IMAGE_APP || img.target == FW_IMAGE_APP_Z)) {
    a->sta = APP_STA_DOWNLOADING;
    a->err = APP_ERR_NONE;
    a->pct = img.app_pct;
  } else if (img.app_err != FW_OTA_ERR_NONE) {
    a->sta = APP_STA_FAILED;
    a->err = img.app_err == FW_OTA_ERR_SLOT_BUSY ? APP_ERR_SLOT : APP_ERR_BAD_BUNDLE;
    a->pct = 0;
  } else {
    a->pct = 0;
  }
}

// Fetch the bundle, for the goal or not. False when no download could start
// (one runs, or the name is too long). A secure node holding no site key
// refuses every form alike, so it fails the attempt as NO_SITE_KEY without
// a download, and returns true with the state left idle.
static bool start_fetch(const char *app, const char *version, const net_addr_t *gateway, bool for_goal)
{
  memset(&s_info, 0, sizeof s_info);
  strncpy(s_info.app, app, sizeof s_info.app - 1);
  strncpy(s_info.version, version, sizeof s_info.version - 1);
  (void)snprintf(s_fetch_app, sizeof s_fetch_app, "%s", app);
  (void)snprintf(s_fetch_version, sizeof s_fetch_version, "%s", version);
  s_last[0] = '\0';
  s_fetch_gateway = *gateway;
#if defined(NODESCALE_SECURE_BUILD)
  if (site_key_get() == NULL) {
    s_for_goal = for_goal;
    fail(APP_ERR_NO_SITE_KEY, bundle_sig_verdict_name(BUNDLE_SIG_NO_KEY));
    return true;
  }
#endif
  if (!fetch_form(first_form())) {
    return false;
  }
  s_for_goal = for_goal;
  set_state(ST_FETCHING);
  return true;
}

static void load_failed(void)
{
  s_failed_loaded = true;
  failed_rec_t rec;
  uint32_t type;
  size_t len;
  memset(&rec, 0, sizeof rec);
  // A record written before tries was kept counts none.
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_APP_FAILED, &type, &len) != ECODE_NVM3_OK ||
      (len != sizeof rec && len != offsetof(failed_rec_t, tries)) ||
      nvm3_readData(nvm3_defaultHandle, NV_KEY_APP_FAILED, &rec, len) != ECODE_NVM3_OK) {
    return;
  }
  rec.goal[sizeof rec.goal - 1] = '\0';
  s_failed = rec;
  s_failed_nv = true;
  app_log_info("Bundle: %s failed before this boot (error %u)\n", rec.goal, (unsigned)rec.err);
}

// The latched goal's failure is a reset's in its install or trial, with no
// application running in its place: it is tried again after GOAL_HOLDOFF_MS,
// until GOAL_RESET_INSTALLS installs of it were cut short.
static bool reset_retry(const app_properties_t *a)
{
  return s_failed.err == APP_ERR_TRIAL_RESET && s_failed.tries < GOAL_RESET_INSTALLS && a->cur[0] == '\0';
}

bool bundle_mgr_goal_pending(void)
{
  const app_properties_t *a = features_get_app();
  if (bundle_mgr_busy() || enrolled(a)) {
    return true;
  }
  if (a->set[0] == '\0' || strcmp(a->set, a->cur) == 0) {
    return false;
  }
  if (!s_failed_loaded) {
    load_failed();   // a goal that failed before this boot is not waiting
  }
  // Nor is one goal_tick() can never install (APP_ERR_BAD_GOAL).
  char app[sizeof s_want_app];
  char version[sizeof s_want_version];
  return strcmp(s_failed.goal, a->set) != 0 && parse_goal(a->set, app, sizeof app, version, sizeof version);
}

// Once a second when no install runs: install app.set when it is not what
// runs, has not failed, and no firmware goal holds the slot.
static void goal_tick(void)
{
  if (s_rollback) {
    return;   // what runs is about to change: the goal is weighed once it has
  }
  app_properties_t *a = features_get_app();
  if (!s_failed_loaded) {
    load_failed();
  }
  if (s_failed.goal[0] != '\0' && (strcmp(s_failed.goal, a->set) != 0 || strcmp(a->set, a->cur) == 0)) {
    forget_failed();   // another goal, none, or this one met after all: the latch is spent
  }
#if defined(NODESCALE_SECURE_BUILD)
  if (s_failed.goal[0] != '\0' && s_failed.err == APP_ERR_NO_SITE_KEY && site_key_get() != NULL) {
    forget_failed();   // the site key it lacked is stored now: the goal is tried afresh
    s_goal[0] = '\0';
  }
#endif
  if (s_failed.goal[0] != '\0' && (!s_failed_nv || reset_retry(a)) &&
      get_system_time_ms() - s_failed_ms >= GOAL_HOLDOFF_MS) {
    s_reset_tries = s_failed.tries;
    forget_failed();   // could not be fetched, or cut short by a reset with nothing running: try again
    strncpy(s_goal, a->set, sizeof s_goal - 1);   // the same goal: its count stands
    s_goal_attempts = 0;
  }
  report_idle();
  if (enrolled(a)) {
    s_goal[0] = '\0';
    report_enrolled(a);
    return;
  }
  a->pct = 0;
  if (a->set[0] == '\0' || strcmp(a->set, a->cur) == 0) {
    s_goal[0] = '\0';   // a goal set again later starts its attempts afresh
    return;
  }
  if (s_failed.goal[0] != '\0') {
    return;
  }
  if (!parse_goal(a->set, s_want_app, sizeof s_want_app, s_want_version, sizeof s_want_version)) {
    a->sta = APP_STA_FAILED;
    a->err = APP_ERR_BAD_GOAL;
    return;
  }
  if (strcmp(s_goal, a->set) != 0) {
    strncpy(s_goal, a->set, sizeof s_goal - 1);
    s_fallback_for[0] = '\0';   // its fetch starts at the first form again
    s_goal_attempts = 0;
    s_goal_end_ms = 0;
    s_reset_tries = 0;
  }
  if (s_goal_attempts > 0) {
    a->sta = APP_STA_DOWNLOADING;   // between attempts
  }
  if (ota_mgr_busy() || (s_goal_end_ms != 0 && get_system_time_ms() - s_goal_end_ms < GOAL_RETRY_MS)) {
    return;
  }
  // Staged by a campaign, or by a download a reset cut short in its check:
  // install it as it is. One that fails its check is fetched signed, as a
  // rebuilt one is (refetch_signed()).
  if (staged_is(s_want_app, s_want_version)) {
    app_log_info("Bundle: %s is staged; installing it without a download\n", a->set);
    s_last[0] = '\0';
    s_for_goal = true;
    s_goal_attempts++;
    (void)snprintf(s_fetch_app, sizeof s_fetch_app, "%s", s_want_app);
    (void)snprintf(s_fetch_version, sizeof s_fetch_version, "%s", s_want_version);
    s_fetch_form = FETCH_STAGED;
    verify(true);
    return;
  }
  net_addr_t gateway;
  if (!net_core_gateway(&gateway)) {
    return;
  }
  if (start_fetch(s_want_app, s_want_version, &gateway, true)) {
    s_goal_attempts++;
  }
}

// ------------------------------------------------------------------ trial

// A bundle installed outside the goal (over USB, or `app install`) passed its
// trial, or `app rollback` returned to one: a goal naming another bundle would
// install that one straight back, so it is dropped, as ota_mgr drops a
// firmware goal after an image change outside an OTA. An enrollment
// ("-<app>@<version>") stands. A rollout still aimed at the node can set the
// goal again.
static void drop_stale_goal(const char *app, const char *version, bool rolled_back)
{
  app_properties_t *a = features_get_app();
  char now[sizeof a->cur];
  (void)snprintf(now, sizeof now, "%s@%s", app, version);
  if (a->set[0] == '\0' || a->set[0] == '-' || strcmp(a->set, now) == 0) {
    return;
  }
  core_log(APP_LOG_LEVEL_WARNING, "Bundle: %s %s; dropping goal %s\n",
                rolled_back ? "rolled back to" : now, rolled_back ? now : "installed outside the goal", a->set);
  a->set[0] = '\0'; /* NV-WRITE-OK: app.set is orchestration-owned, not a Twin Wins goal; a rollout still aimed here sets it again */
  forget_failed();
  if (commit_nv() != SL_STATUS_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Bundle: the cleared goal was not committed\n");
  }
}

// The trial's end: its record goes, whatever the outcome.
static void end_trial(void)
{
  s_trial = false;
  fw_slot_forget_staged();
  (void)nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_APP_TRIAL);
}

// A trial that failed, even one marked passed (a rename that failed, a reset
// before the trial record said so): its staged records are no pass's, so
// the next trial drops them. Not a pass lost after its rename, whose image
// stays the pass's.
static void end_failed_trial(void)
{
  char pack[NV_STAGE_PACK_MAX];
  (void)trial_pack(pack);   // before end_trial() deletes the trial's record
  end_trial();
  nv_stage_unmark(pack);
}

// Not trial any more: the restart's _boot.py removes /apps/next and starts
// the previous directory.
// The core claims the trial to fail it, unless the VM is renaming its pass,
// whose answer then ends it (bundle_mgr_trial_passed()).
static bool claim_failure(void)
{
  return trial_claim(&s_claim, TRIAL_CLAIM_FAIL, s_passed < 0);
}

static void trial_failed(app_err_t err, const char *why)
{
  if (!claim_failure()) {
    return;
  }
  end_failed_trial();
  fail(err, why);
  app_log_info("Bundle: rolling back to the previous application\n");
  vm_restart();
}

static void trial_passed(uint64_t age)
{
  end_trial();   // its pack owns the NV records already (bundle_mgr_trial_passed())
  report_cur(s_info.app, s_info.version, s_hash_hex);
  if (s_for_goal) {
    s_for_goal = false;
    forget_failed();
  } else {
    drop_stale_goal(s_info.app, s_info.version, false);
  }
  s_lost.err = APP_ERR_NONE;
  features_get_app()->sta = APP_STA_ACTIVE;
  outcome("%s %s installed", s_info.app, s_info.version);
  strncat(s_last, s_installed.why, sizeof s_last - strlen(s_last) - 1);
  app_log_info("Bundle: %s %s passed its trial in %lu s; it is active\n", s_info.app,
               s_info.version, (unsigned long)(age / 1000u));
  set_state(ST_IDLE);
}

// Once a second on trial (trial_plan.h): ready(), then the trial's seconds
// again with no failure, and the VM renames /apps/next to /apps/active.
static void trial_tick(uint64_t age)
{
  uint64_t now = get_system_time_ms();
  if (s_ready && s_ready_ms == 0) {
    s_ready_ms = now;
    app_log_info("Bundle: ready() in %lu s\n", (unsigned long)(age / 1000u));
  }
  if (s_passed > 0) {
    trial_passed(age);
    return;
  }
  if (s_passed < 0) {
    trial_failed(APP_ERR_TRIAL_EXIT, s_passed == PASS_UNMARKED ? "NVM3 had no room to mark the pass"
                                                               : "/apps/next could not become /apps/active");
    return;
  }
  switch (trial_gate(s_other, s_pass_due, age)) {
    case TRIAL_GATE_OTHER:
      // No restart: the copy runs, and is what a rollback returns to anyway.
      if (!claim_failure()) {
        return;
      }
      end_failed_trial();
      fail(APP_ERR_DAMAGED, "the copy runs: the image failed its check");
      return;
    case TRIAL_GATE_PASS_LOST:
      if (!claim_failure()) {
        return;
      }
      // A reset after the pass was recorded: the rename too, or not. Its
      // records stay marked, not known renamed (nv_stage_unsure()), and the
      // next application's start settles them: the pass's pack, renamed,
      // moves them in; the old pack, rolled back, drops them
      // (bundle_mgr_app_started()). An install before that drops them
      // (bundle_mgr_install_starts()).
      end_trial();
      fail(APP_ERR_TRIAL_EXIT, "the trial's pass was not reported after a reset");
      return;
    case TRIAL_GATE_WAIT:
      return;   // passed before a reset: the VM ends it as it starts (modnodescale_bundle.c)
    case TRIAL_GATE_CHECK:
      break;
  }
  vm_status_t vm;
  vm_status(&vm);
  bool ended = s_heap_failed || vm.app >= VM_APP_EXITED;
  trial_t t = trial_check(age, s_ready_ms ? now - s_ready_ms : 0, s_ready_ms != 0, vm.app != VM_APP_NONE, ended,
                          s_heap_low, s_info.trial_s);
  if (t == TRIAL_PASSES && !s_passing) {
    s_passing = true;
    vm_post_trial_passed();
  }
  if (t == TRIAL_RUNS || t == TRIAL_PASSES) {
    return;
  }
  // An ended main.py, by vm.app from VM_APP_EXITED on: the last two crashed.
  _Static_assert(VM_APP_STOPPED == VM_APP_EXITED + 1 && VM_APP_CRASHED == VM_APP_EXITED + 2 &&
                     VM_APP_HUNG == VM_APP_EXITED + 3,
                 "the ended states' order");
  static const char *const k_ended[] = {"main.py ended", "the application was stopped", "main.py crashed",
                                        "main.py stopped responding"};
  app_err_t err = APP_ERR_TRIAL_EXIT;
  const char *what = "main.py did not start";
  if (t == TRIAL_NO_READY) {
    what = "no ready() within the trial";
    err = APP_ERR_TRIAL_TIMEOUT;
  } else if (s_heap_failed) {
    what = "the GC heap stayed low";
    err = APP_ERR_TRIAL_CRASH;
  } else if (t == TRIAL_ENDED) {
    what = k_ended[vm.app - VM_APP_EXITED];
    if (vm.app >= VM_APP_CRASHED) {
      err = APP_ERR_TRIAL_CRASH;
    }
  }
  char why[64];
  (void)snprintf(why, sizeof why, "%s%s", what,
                 t != TRIAL_ENDED ? "" : s_ready_ms ? " after ready()" : " before ready()");
  trial_failed(err, why);
}

static void tick_locked(void)
{
  enrollment_tick();
  if (s_state == ST_FETCHING) {
    features_get_app()->pct = (uint8_t)fw_fetch_app_pct();
  } else if (s_state != ST_IDLE) {
    features_get_app()->pct = 100;
  }
  uint64_t age = get_system_time_ms() - s_since_ms;
  if (s_state == ST_INSTALLING && age > INSTALL_TIMEOUT_MS) {
    fail(APP_ERR_UNPACK, "the installer did not report");
    vm_restart();
    return;
  }
  if (s_state == ST_IDLE) {
    goal_tick();
    return;
  }
  if (s_state != ST_TRIAL) {
    return;
  }
  trial_tick(age);
}

// Once a second. A second in which the VM task holds the lock is skipped.
static void tick(void *arg)
{
  (void)arg;
  if (try_lock()) {
    tick_locked();
    unlock();
  }
}

// ------------------------------------------------------------------- CLI

const char *bundle_mgr_last(void)
{
  return s_last;
}

bool bundle_mgr_install_staged(void)
{
  if (!try_lock()) {
    return false;
  }
  bool started = s_state == ST_IDLE && fw_slot_app_staged_size() != 0;
  if (started) {
    s_last[0] = '\0';
    s_for_goal = false;
    verify(false);
  }
  unlock();
  return started;
}

static void cli_install_locked(int argc, char *argv[])
{
  if (s_state != ST_IDLE) {
    printf("\r\nbusy: a bundle is being installed");
    return;
  }
  if (argc < 3) {
    if (fw_slot_app_staged_size() == 0) {
      printf("\r\nno bundle in the slot; app install <app> <version> fetches one");
      return;
    }
    printf("\r\ninstalling the staged bundle");
    s_last[0] = '\0';
    s_for_goal = false;
    verify(false);
    return;
  }
  net_addr_t gateway;
  if (!net_core_gateway(&gateway)) {
    printf("\r\nno gateway heard yet");
    return;
  }
  if (!start_fetch(argv[1], argv[2], &gateway, false)) {
    printf("\r\nbusy, or the name is too long");
    return;
  }
  if (s_state != ST_FETCHING) {
    printf("\r\n%s", s_last);
    return;
  }
  printf("\r\ndownloading %s %s", argv[1], argv[2]);
}

void bundle_mgr_cli_install(int argc, char *argv[])
{
  if (!try_lock()) {
    printf("\r\n" LOCK_BUSY_REPLY);
    return;
  }
  cli_install_locked(argc, argv);
  unlock();
}

// ------------------------------------------------------------- rollback

void bundle_mgr_previous(const char *app, const char *version)
{
  lock();
  strncpy(s_prev_app, app, sizeof s_prev_app - 1);
  s_prev_app[sizeof s_prev_app - 1] = '\0';
  strncpy(s_prev_version, version, sizeof s_prev_version - 1);
  s_prev_version[sizeof s_prev_version - 1] = '\0';
  unlock();
}

bool bundle_mgr_rollback_pending(void)
{
  return s_rollback;
}

static void on_rolled_back(void *arg)
{
  (void)arg;
  static app_sure_t s_later;
  if (!handler_lock(&s_later, on_rolled_back)) {
    return;
  }
  if (s_rolled.ok) {
    outcome("rolled back to %s %s", s_rolled.app, s_rolled.version);
    app_log_info("Bundle: rolled back to %s %s\n", s_rolled.app, s_rolled.version);
    drop_stale_goal(s_rolled.app, s_rolled.version, true);
    forget_failed();
  } else {
    (void)snprintf(s_last, sizeof s_last, "rollback refused: %s", s_rolled.why);
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: rollback refused: %s\n", s_rolled.why);
  }
  s_rollback = false;
  unlock();
}

void bundle_mgr_rolled_back(bool ok, const char *why, const char *app, const char *version)
{
  lock();
  s_rolled.ok = ok;
  (void)snprintf(s_rolled.why, sizeof s_rolled.why, "%s", why);
  (void)snprintf(s_rolled.app, sizeof s_rolled.app, "%s", app);
  (void)snprintf(s_rolled.version, sizeof s_rolled.version, "%s", version);
  static app_sure_t s_post;
  post_event_sure(&s_post, on_rolled_back, NULL);
  unlock();
}

static void cli_rollback_locked(void)
{
  if (bundle_mgr_busy()) {
    printf("\r\nbusy: a bundle is being installed");
    return;
  }
  if (s_prev_app[0] == '\0') {
    printf("\r\nno previous bundle to return to");
    return;
  }
  printf("\r\nrolling back to %s %s; restarting the application", s_prev_app, s_prev_version);
  fflush(stdout);   // before the VM's soft-reboot line
  s_last[0] = '\0';
  s_rollback = true;
  vm_restart();
}

void bundle_mgr_cli_rollback(void)
{
  if (!try_lock()) {
    printf("\r\n" LOCK_BUSY_REPLY);
    return;
  }
  cli_rollback_locked();
  unlock();
}

static void show_locked(void)
{
  static const char *const names[] = { "idle", "downloading", "verifying", "installing", "trial" };
  if (s_run_app[0] != '\0') {
    printf("\r\nbundle: %s %s, hash %s%s", s_run_app, s_run_version, s_run_hash, s_run_dev ? "; /apps/dev too" : "");
  } else {
    printf("\r\nbundle: none%s", s_run_dev ? "; running /apps/dev" : "");
  }
  if (s_prev_app[0] != '\0') {
    printf("\r\nprevious: %s %s (app rollback returns to it)", s_prev_app, s_prev_version);
  }
  printf("\r\npack: %s", features_get_app()->pack[0] != '\0' ? features_get_app()->pack : "none");
  if (s_run_wrong_net) {
    printf("\r\nnetworks: this node's (%s) is not in app.json's (app.wrongNet)", net_core_name());
  }
  if (s_lost.err != APP_ERR_NONE) {
    printf("\r\nlost: %s, %s (app.err %u)", s_lost.goal[0] ? s_lost.goal : "the application", s_lost.why,
           (unsigned)s_lost.err);
  }
  printf("\r\ninstall: %s", names[s_state]);
  if (s_state != ST_IDLE && s_info.app[0] != '\0') {
    printf(" %s %s, %lu s", s_info.app, s_info.version,
           (unsigned long)((get_system_time_ms() - s_since_ms) / 1000u));
  }
  if (s_last[0] != '\0') {
    printf("; last: %s", s_last);
  }
  const app_properties_t *a = features_get_app();
  if (enrolled(a)) {
    printf("\r\ngoal: none; enrolled for %s by multicast%s", a->set + 1,
           staged_is(s_enr_app, s_enr_version) ? ", staged" : "");
    printf("; app.sta %u, err %u, pct %u", (unsigned)a->sta, (unsigned)a->err, (unsigned)a->pct);
    return;
  }
  printf("\r\ngoal: %s", a->set[0] != '\0' ? a->set : "none");
  if (s_failed.goal[0] != '\0' && !(s_failed_armed && bundle_mgr_busy())) {
    printf("; %s failed (error %u)%s", s_failed.goal, (unsigned)s_failed.err,
           s_failed_nv && !reset_retry(a) ? ", held until app.set changes" : ", tried again later");
  } else if (s_goal_attempts > 0 && a->set[0] != '\0' && strcmp(s_goal, a->set) == 0 && strcmp(a->set, a->cur) != 0) {
    printf("; %lu attempts", (unsigned long)s_goal_attempts);
  }
  printf("; app.sta %u, err %u, pct %u", (unsigned)a->sta, (unsigned)a->err, (unsigned)a->pct);
}

void bundle_mgr_show(void)
{
  if (!try_lock()) {
    printf("\r\nbundle: " LOCK_BUSY_REPLY);
    return;
  }
  show_locked();
  unlock();
}

// A power-on or brownout reset, and nothing else latched with it.
static bool power_lost(void)
{
  uint32_t power = EMU_RSTCAUSE_POR | EMU_RSTCAUSE_DVDDBOD | EMU_RSTCAUSE_DVDDLEBOD | EMU_RSTCAUSE_DECBOD |
                   EMU_RSTCAUSE_AVDDBOD | EMU_RSTCAUSE_IOVDD0BOD | EMU_RSTCAUSE_VREGIN
#if defined(EMU_RSTCAUSE_IOVDD1BOD)
                   | EMU_RSTCAUSE_IOVDD1BOD
#endif
#if defined(EMU_RSTCAUSE_IOVDD2BOD)
                   | EMU_RSTCAUSE_IOVDD2BOD
#endif
      ;
  uint32_t cause = reset_cause();
  return (cause & power) != 0 && (cause & ~power) == 0;
}

// A trial a reset cut short (its record in NV), before the VM starts: a
// power loss starts it again, TRIAL_POWER_RESTARTS times at most; then, or
// after any other reset, it has failed and _boot.py rolls back.
static void resume_trial(void)
{
  if (nvm3_readData(nvm3_defaultHandle, NV_KEY_APP_TRIAL, &s_rec, sizeof s_rec) != ECODE_NVM3_OK) {
    return;
  }
  memset(&s_info, 0, sizeof s_info);
  trial_rec_copy(false);
  s_info.trial_s = s_rec.trial_s;
  s_for_goal = s_goal[0] != '\0';
  trial_boot_t b = trial_at_boot(power_lost(), s_rec.powers, s_rec.passed != 0);
  if (b == TRIAL_PASSED_BEFORE) {
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: a reset came as %s %s passed its trial; it ends passed\n", s_info.app,
             s_info.version);
    s_pass_due = true;
    s_trial = true;
    set_state(ST_TRIAL);
    return;
  }
  if (b == TRIAL_GOES_ON) {
    s_rec.powers++;
    core_log(APP_LOG_LEVEL_WARNING, "Bundle: power lost on trial (%u of 3); it starts again\n", (unsigned)s_rec.powers);
    s_trial = true;
    start_trial();
    return;
  }
  char pack[NV_STAGE_PACK_MAX];
  (void)trial_pack(pack);
  (void)nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_APP_TRIAL);
  nv_stage_unmark(pack);
  if (b == TRIAL_POWER_OUT) {
    char why[64];
    (void)snprintf(why, sizeof why, "power lost %u times on trial", (unsigned)s_rec.powers + 1u);
    fail(APP_ERR_TRIAL_RESET, why);
  }
}

void bundle_mgr_init(void)
{
  const osMutexAttr_t attr = { .name = "bundle_mgr", .attr_bits = osMutexRecursive | osMutexPrioInherit };
  s_lock = osMutexNew(&attr);
  if (s_lock == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the bundle manager's lock was not made\n");
  }
  (void)nv_stage_resume();
  resume_trial();
  if (register_periodic_event(tick, TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the bundle tick did not start\n");
  }
}
