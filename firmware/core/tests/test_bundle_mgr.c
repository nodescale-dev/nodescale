// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// bundle_mgr.c's trial and its nodescale.nv staging, the file itself built for the
// host over the real nv_stage.c, bundle parser and SHA-256: NVM3 in memory,
// the event loop and the VM driven by hand, and the bundle a real one
// (python/tools/bundle.py's envsensor, pack "demo", argv[1]) staged in a slot
// in memory. Each test runs in a child process: bundle_mgr.c's state is its
// statics. The NV staging's hard cases, in the order the VM and
// the core take them (modnodescale_bundle.c, _boot.py): an install refused in the
// VM task is retried, not latched, and while the refusal lasts restarts the
// application once an hour at most, whose start tries the move again; a
// trial that fails, even after its mark, unmarks its records; a pass lost to
// a reset stays marked, not known renamed: an application's start settles
// it, and an install, under a hold and across a reboot too, keeps the old
// pack's records; a late VM on a lost pass starts as the trial it chose; a
// pass ended after a reset adopts its own pack, its move made or not; a pass
// the hold ran moves the trial's records in; the VM task moves a waiting
// pass in before any install, whichever application ran since; and the
// records' own pack's upgrade stages nothing. Each case fails on the code before its
// fix, and each that crosses a reset runs its boots as separate processes.
// Throughout, bundle_mgr's own lock is checked: every hold released, the
// data model's lock taken only inside it, and AppMain coming back, never
// waiting, while the VM task holds it.

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app.h"
#include "bundle.h"
#include "app_area.h"
#include "bundle_mgr.h"
#include "cmsis_os2.h"
#include "em_device.h"
#include "features.h"
#include "fw_fetch.h"
#include "mfota_asm.h"
#include "net_core.h"
#include "nv_keys.h"
#include "nv_stage.h"
#include "nvm3_default.h"
#include "nvm3_default_config.h"
#include "vm.h"

static int s_checks;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); _exit(2); } s_checks++; } while (0)

// ------------------------------------------------------------ NVM3 in memory

#define MAX_OBJ 600
typedef struct {
  uint32_t key;
  size_t len;
  uint8_t data[NVM3_DEFAULT_MAX_OBJECT_SIZE];
} obj_t;
// In memory shared across the boots of one test, each boot a process of its
// own: a reset keeps NVM3 and loses every static, as on the node.
typedef struct {
  obj_t obj[MAX_OBJ];
  size_t n;
  // The file system as _boot.py sees it: /apps/next there, and whose image
  // /apps/active is.
  bool next;
  char active[24];
  size_t cap;   // the bytes NVM3 holds, 0 for no limit: a full store
  // The last pack's sets as the purge found them: purged before any move
  // record was written (purges, and commit_unpurged for a move record
  // written with none before it, in any boot).
  int purges;
  bool commit_unpurged;
  bool uncut;   // a test's sweep of resets ran past its last step
} store_t;
static store_t *s_store;
#define s_obj (s_store->obj)
#define s_n (s_store->n)
static bool s_refuse_move;    // NVM3 refuses the move record: the fault that leaves a pass waiting
static bool s_refuse_trial;   // the trial's record, its pass's write
static bool s_refuse_stage;   // and the stage record, as a full store would both
// NVM3 refusing writes to keys in [lo, hi) with room to spare (a fault, not a
// full store), and the delete of one key.
static uint32_t s_refuse_lo, s_refuse_hi;
static uint32_t s_refuse_delete;
// The write or delete at which the node resets (the process ends as a reset
// does, mid-call), counted from the boot's start; 0 for none.
static long s_ops, s_cut_at;
static void op(void)
{
  if (++s_ops == s_cut_at) {
    _exit(1);
  }
}
static nvm3_Handle_t s_handle;
nvm3_Handle_t *nvm3_defaultHandle = &s_handle;

static obj_t *find(uint32_t key)
{
  for (size_t i = 0; i < s_n; i++) {
    if (s_obj[i].key == key) {
      return &s_obj[i];
    }
  }
  return NULL;
}

Ecode_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key, uint32_t *type, size_t *len)
{
  (void)h;
  obj_t *o = find(key);
  if (o == NULL) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  *type = NVM3_OBJECTTYPE_DATA;
  *len = o->len;
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
  (void)h;
  obj_t *o = find(key);
  if (o == NULL || len != o->len) {   // the SDK's nvm3_readData() reads the record's length only
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  memcpy(value, o->data, len);
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len)
{
  (void)h;
  op();
  if (key >= s_refuse_lo && key < s_refuse_hi) {
    return ECODE_NVM3_ERR_STORAGE_FULL;
  }
  if ((s_refuse_trial && key == NV_KEY_APP_TRIAL) || (s_refuse_move && key == NV_KEY_APP_MOVE) ||
      (s_refuse_stage && key == NV_KEY_APP_STAGE)) {
    return ECODE_NVM3_ERR_STORAGE_FULL;
  }
  if (s_store->cap != 0) {
    size_t used = 0;
    for (size_t i = 0; i < s_n; i++) {
      used += s_obj[i].len;
    }
    if (used + len > s_store->cap) {   // the new copy beside the old, as NVM3 writes it
      return ECODE_NVM3_ERR_STORAGE_FULL;
    }
  }
  if (key == NV_KEY_APP_MOVE && s_store->purges == 0) {
    s_store->commit_unpurged = true;
  }
  obj_t *o = find(key);
  if (o == NULL) {
    assert(s_n < MAX_OBJ);
    o = &s_obj[s_n++];
    o->key = key;
  }
  memcpy(o->data, value, len);
  o->len = len;
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
  (void)h;
  op();
  if (s_refuse_delete != 0 && key == s_refuse_delete) {
    return ECODE_NVM3_ERR_STORAGE_FULL;
  }
  obj_t *o = find(key);
  if (o == NULL) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  *o = s_obj[--s_n];
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_getMemInfo(nvm3_Handle_t *h, nvm3_MemInfo_t *mem)
{
  (void)h;
  mem->availableMemory = 1u << 20;
  mem->isMemoryLow = 0;
  s_handle.unusedNvmSize = 1u << 20;
  return ECODE_NVM3_OK;
}

int nvm3_repackNeeded(nvm3_Handle_t *h)
{
  (void)h;
  return 0;
}

Ecode_t nvm3_repack(nvm3_Handle_t *h)
{
  (void)h;
  return ECODE_NVM3_OK;
}

size_t nvm3_enumObjects(nvm3_Handle_t *h, nvm3_ObjectKey_t *keys, size_t n, nvm3_ObjectKey_t min,
                        nvm3_ObjectKey_t max)
{
  (void)h;
  size_t got = 0;
  for (size_t i = 0; i < s_n && got < n; i++) {
    if (s_obj[i].key >= min && s_obj[i].key <= max) {
      keys[got++] = s_obj[i].key;
    }
  }
  return got;
}

static void put(uint32_t key, const void *v, size_t len)
{
  CHECK(nvm3_writeData(NULL, key, v, len) == ECODE_NVM3_OK);
}

static bool has(uint32_t key)
{
  return find(key) != NULL;
}

static bool pack_is(const char *pack)
{
  obj_t *o = find(NV_KEY_APP_PACK);
  return o && o->len == strlen(pack) && memcmp(o->data, pack, o->len) == 0;
}

static int staged_count(void)
{
  int n = 0;
  for (size_t i = 0; i < s_n; i++) {
    n += s_obj[i].key >= NV_KEY_APP_STAGE_MIN && s_obj[i].key < NV_KEY_APP_STAGE_MIN + NV_KEY_APP_COUNT;
  }
  return n;
}

// --------------------------------------------------- the platform, stubbed

static uint64_t s_now = 1000;
uint64_t get_system_time_ms(void) { return s_now; }
uint64_t core_uptime_ms(void) { return s_now; }

// The event loop: what is posted runs when the test runs it.
#define QMAX 64
static AppEventHandler_t s_q[QMAX];
static void *s_qarg[QMAX];
static int s_qn;
bool post_event_handler(AppEventHandler_t f, void *arg)
{
  assert(s_qn < QMAX);
  s_q[s_qn] = f;
  s_qarg[s_qn++] = arg;
  return true;
}
void post_event_sure(app_sure_t *place, AppEventHandler_t func, void *arg)
{
  (void)place;
  (void)post_event_handler(func, arg);
}

void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t f, void *arg, uint32_t ms)
{
  (void)place;
  (void)ms;
  (void)post_event_handler(f, arg);
}
// bundle_mgr's lock. One thread plays both tasks here: a case sets
// s_vm_holds_lock to stand for the VM task inside one of its calls, and
// AppMain's try of the lock then fails as it would on the node. A wait for
// the lock while the VM task holds it is AppMain stopping.
static int s_lock_obj;
static int s_lock_depth;          // holds by the calls the test makes, released or not
static bool s_vm_holds_lock;
static int s_appmain_lock_waits;
osMutexId_t osMutexNew(const osMutexAttr_t *attr)
{
  (void)attr;
  return &s_lock_obj;
}
osStatus_t osMutexAcquire(osMutexId_t mutex, uint32_t timeout)
{
  (void)mutex;
  if (s_vm_holds_lock) {
    if (timeout != 0) {
      s_appmain_lock_waits++;
    }
    return osErrorTimeout;
  }
  s_lock_depth++;
  return osOK;
}
osStatus_t osMutexRelease(osMutexId_t mutex)
{
  (void)mutex;
  CHECK(s_lock_depth > 0);
  s_lock_depth--;
  return osOK;
}

static void run_events(void)
{
  for (int guard = 0; s_qn > 0 && guard < 10000; guard++) {
    AppEventHandler_t f = s_q[0];
    void *a = s_qarg[0];
    memmove(s_q, s_q + 1, (size_t)(s_qn - 1) * sizeof s_q[0]);
    memmove(s_qarg, s_qarg + 1, (size_t)(s_qn - 1) * sizeof s_qarg[0]);
    s_qn--;
    f(a);
  }
  CHECK(s_lock_depth == 0);   // every handler released what it took
}
static PeriodicEventHandler_t s_tick;
app_timer_t register_periodic_event(PeriodicEventHandler_t h, uint32_t ms)
{
  (void)ms;
  s_tick = h;
  return (app_timer_t)1;
}
static void tick_for(uint32_t ms)
{
  for (uint32_t t = 0; t < ms; t += 1000) {
    s_now += 1000;
    s_tick(NULL);
    run_events();
  }
}

// The VM.
static int s_restarts, s_pass_posts;
static vm_app_state_t s_vm_app = VM_APP_RUNNING;
void vm_restart(void) { s_restarts++; }
void vm_post_trial_passed(void) { s_pass_posts++; }
void vm_status(vm_status_t *out)
{
  memset(out, 0, sizeof *out);
  out->app = s_vm_app;
}

// The slot, holding the bundle.
static uint8_t *s_bundle;
static uint32_t s_bundle_len;
static bool s_staged = true;
uint32_t fw_slot_app_staged_size(void) { return s_staged ? s_bundle_len : 0; }
const uint8_t *fw_slot_mapped(void) { return s_bundle; }
void fw_slot_forget_staged(void) { s_staged = false; }
bool fw_slot_lease(bool leased) { (void)leased; return true; }

// The data model and NV sets.
static app_properties_t s_app;
app_properties_t *features_get_app(void) { return &s_app; }
static bool s_kept;
static int s_purges;
void nv_set_app_sets_kept(bool kept) { s_kept = kept; }
uint32_t nv_purge_app_sets(void)
{
  s_purges++;
  s_store->purges++;
  return 0;
}
sl_status_t commit_nv(void) { return SL_STATUS_OK; }
// The lock order: the data model's lock only ever inside bundle_mgr's.
bool data_model_lock(uint32_t ms)
{
  (void)ms;
  CHECK(s_lock_depth > 0);
  return true;
}
void data_model_unlock(void) {}
void data_model_clear_registered(void) {}
size_t data_model_set_count(void) { return 0; }
void dm_core_require(uint32_t required) { (void)required; }
bool dm_core_required_mask(const char *const *names, size_t n, uint32_t *mask, char *why, size_t why_size)
{
  (void)names; (void)n; (void)why; (void)why_size;
  *mask = 0;
  return true;
}

// The rest: nothing in these tests reaches them, or they answer "none".
bool core_log_host_seen(const char *text);   // host/core_log_host.c

// The slot's application area: a rollback copy kept unless a case has none.
static uint16_t s_copy_pages = 4;
void app_area_get(slot_area_t *out)
{
  out->image = 4;
  out->copy = s_copy_pages;
  out->copy_top = 0;
}

static uint32_t s_reset_cause;
uint32_t reset_cause(void) { return s_reset_cause; }
bool ota_mgr_busy(void) { return false; }
// A gateway to fetch from only when a case wants one; each fetch it starts is
// recorded, and finished by the case through s_fetch_done.
static bool s_gateway;
bool net_core_gateway(net_addr_t *out) { memset(out, 0, sizeof *out); return s_gateway; }
const char *net_core_name(void) { return "wisun"; }
int32_t fw_fetch_app_pct(void) { return 0; }
const char *fw_fetch_result_name(fw_fetch_result_t r) { (void)r; return "?"; }
static char s_fetch_name[8][64];
static fw_image_target_t s_fetch_target[8];
static int s_fetches;
static fw_fetch_done_fn s_fetch_done;
bool fw_fetch_start_file(fw_image_target_t target, const char *filename, float version, const net_addr_t *gateway,
                         fw_fetch_done_fn done)
{
  (void)version; (void)gateway;
  if (!s_gateway || s_fetch_done != NULL || s_fetches == 8) {
    return false;
  }
  (void)snprintf(s_fetch_name[s_fetches], sizeof s_fetch_name[0], "%s", filename);
  s_fetch_target[s_fetches++] = target;
  s_fetch_done = done;
  return true;
}

static void fetch_ends(fw_fetch_result_t r)
{
  fw_fetch_done_fn done = s_fetch_done;
  s_fetch_done = NULL;
  done(r);
}
void mfota_asm_get_status(mfota_asm_status_t *st) { memset(st, 0, sizeof *st); }
void mfota_rx_set_app_tag(uint32_t tag) { (void)tag; }
bool modnodescale_mpy_loads(uint32_t mpy) { (void)mpy; return true; }
uint32_t modnodescale_mpy_version(void) { return 6; }

// ------------------------------------------------------------- the steps

// A node whose records are @p owner's (with one record of its), and an
// application of @p running started by the boot (not installed: a boot).
static void boot(const char *owner, const char *running)
{
  put(NV_KEY_APP_PACK, owner, strlen(owner));
  put(NV_KEY_APP_MIN + 1, "own", 3);
  bundle_mgr_init();
  bundle_mgr_vm_starts();
  bundle_mgr_app_started(running, 0, false);
  run_events();
}

// A VM start as modnodescale_bundle.c's running() reports it: installed unless
// _boot.py's trial() said trial, or a hold runs.
static void vm_runs(const char *pack, bool hold)
{
  bundle_mgr_app_started(pack, 0, !bundle_mgr_start_trial() && !hold);
  run_events();
}

// A pass known renamed, its move refused: what waits for the next try.
static void a_pass_waits(const char *pack)
{
  nv_stage_mark_passed(pack);
  nv_stage_mark_renamed(pack);
}

// The VM's side of an install, as _boot.py takes it up: whether it went on.
static bool vm_installs(void)
{
  bundle_mgr_vm_starts();
  if (!bundle_mgr_install_starts()) {
    run_events();
    return false;
  }
  bundle_mgr_installed(true, "");
  run_events();
  bundle_mgr_app_started("demo", 0, false);   // the trial's start: not installed yet
  run_events();
  return true;
}

// The staged bundle installed outside a goal, to its trial.
static bool install(void)
{
  CHECK(bundle_mgr_install_staged());
  run_events();   // verify, then start_install()
  CHECK(s_restarts > 0);
  return vm_installs();
}

// The trial written into: a staged record, as nodescale.nv would.
static void trial_writes(void)
{
  CHECK(nv_stage_put(true, 5, "trial", 5) == ECODE_NVM3_OK);
}

// The trial's ready() and its window, to the VM's rename.
static void trial_to_pass(void)
{
  bundle_mgr_trial_ready();
  for (int i = 0; i < 600 && s_pass_posts == 0; i++) {
    tick_for(1000);
  }
  CHECK(s_pass_posts > 0);
}

// What @p run prints, captured from stdout.
static const char *capture(void (*run)(void))
{
  static char out[1024];
  fflush(stdout);
  FILE *tmp = tmpfile();
  CHECK(tmp != NULL);
  int saved = dup(STDOUT_FILENO);
  dup2(fileno(tmp), STDOUT_FILENO);
  run();
  fflush(stdout);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  rewind(tmp);
  size_t n = fread(out, 1, sizeof out - 1, tmp);
  out[n] = '\0';
  fclose(tmp);
  return out;
}

// What `app` prints (bundle_mgr_show()).
static const char *show(void)
{
  return capture(bundle_mgr_show);
}

// ------------------------------------------------------------------ tests

// An install refused in the VM task (a pass's records waiting, NVM3 refusing
// their move) fails with a slot error and is retried after the holdoff: the
// goal's latch for a reset in the install is forgotten, not kept in NV.
static void a_refusal_in_the_vm_is_retried_not_latched(void)
{
  boot("meter", "meter");
  nv_stage_start_trial("x", "meter");
  a_pass_waits("x");   // pack x passed; its move refused
  s_refuse_move = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(1000);   // the goal finds the bundle staged and installs it
  CHECK(s_restarts > 0);
  CHECK(!vm_installs());
  CHECK(!has(NV_KEY_APP_FAILED));
  CHECK(s_app.sta != APP_STA_FAILED);
}

// While the fault lasts, the goal's retries fail on the event loop: one an
// hour at most restarts the application, and its VM start tries the move
// again, so once the fault clears the install goes on within the hour
// (neither a restart at each retry, every five minutes, nor none at all, which
// leaves the move untried until a reboot).
static void a_lasting_refusal_restarts_once_an_hour(void)
{
  boot("meter", "meter");
  nv_stage_start_trial("x", "meter");
  a_pass_waits("x");
  s_refuse_move = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(1000);
  CHECK(!vm_installs());
  int restarts = s_restarts;
  tick_for(50u * 60u * 1000u);   // ten of the goal's retries
  CHECK(s_restarts == restarts && nv_stage_unsettled());
  s_refuse_move = false;          // the fault clears
  int waited = 0;
  while (s_restarts == restarts && waited < 20) {   // to the goal's first retry past the hour
    tick_for(60000u);
    waited++;
  }
  CHECK(s_restarts == restarts + 1);
  CHECK(vm_installs());
  CHECK(pack_is("x") && !has(NV_KEY_APP_MIN + 1));
}

// A trial that fails after its mark (its rename failed) unmarks its records:
// the old pack's hold, which never clears them, holds no install up.
static void a_trial_failed_after_its_mark_is_unmarked(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());   // marked
  bundle_mgr_trial_passed(false);       // the rename failed
  tick_for(1000);
  CHECK(!bundle_mgr_trial());
  CHECK(!nv_stage_unsettled());
}

// A trial that the boot after a reset fails (not a power loss, the trial not
// yet passed) unmarks its records too. The mark is written, then a reset
// comes before the trial record says passed.
static bool a_trial_failed_at_boot_is_unmarked(int boot_no)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    nv_stage_mark_passed("demo");
    return true;   // the reset
  }
  s_reset_cause = 1u << 31;   // a cause other than power
  bundle_mgr_init();
  run_events();
  CHECK(!nv_stage_unsettled());
  return false;
}

// A pass lost after its rename (the VM does not report it after the reset)
// keeps its records marked: its image is the pass's.
static bool a_pass_lost_after_its_rename_stays_marked(int boot_no)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());   // marked, the trial record passed
    return true;                          // the reset, before the move
  }
  bundle_mgr_init();   // TRIAL_PASSED_BEFORE: the pass is due from the VM
  run_events();
  tick_for(120000);    // it never comes: the pass is lost
  CHECK(!bundle_mgr_trial());
  CHECK(nv_stage_unsure());
  // Renamed: the pass's application starts and moves its records in.
  bundle_mgr_vm_starts();
  vm_runs("demo", false);
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !nv_stage_unsettled());
  return false;
}

// A pass lost to a reset that came before its rename: an install moves its
// records in to no pack (the next VM start may be an install, before
// _boot.py rolls /apps/next back); it drops them and keeps the old pack's,
// and goes on. The old pack's application, rolled back, would drop them too.
static bool a_pass_lost_before_its_rename_moves_nothing_in(int boot_no)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());   // marked; the reset comes before the rename
    return true;
  }
  bundle_mgr_init();
  run_events();
  tick_for(120000);   // the VM never reports: the pass is lost
  CHECK(!bundle_mgr_trial());
  s_staged = true;    // another bundle downloaded
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(vm_installs());
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && !has(NV_KEY_APP_STAGE_MIN + 5));
  return false;
}

// The same, rolled back to no application (the hold runs, as with no copy
// to restore), then a reboot: the
// lost pass is still not known renamed, so the install after the reboot
// keeps the old pack's records (a flag in RAM would block installs until the
// reboot, which would then move the pass in).
static bool a_lost_pass_under_a_hold_survives_a_reboot(int boot_no)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());
    return true;
  }
  if (boot_no == 1) {
    bundle_mgr_init();
    run_events();
    tick_for(120000);   // lost
    bundle_mgr_vm_starts();
    vm_runs("meter", true);   // no copy to roll back to: the hold
    return true;              // a reboot
  }
  bundle_mgr_init();
  run_events();
  bundle_mgr_vm_starts();
  vm_runs("meter", true);
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(vm_installs());
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && !has(NV_KEY_APP_STAGE_MIN + 5));
  return false;
}

// A pass lost before its rename, the VM late: _boot.py asked trial() inside
// the 60 s and ran /apps/next, and running() came after the pass was lost.
// That start is the trial's image, not installed: it moves nothing in, and
// the old pack's records stay.
static bool a_late_vm_on_a_lost_pass_moves_nothing_in(int boot_no)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());
    return true;
  }
  bundle_mgr_init();
  run_events();
  bundle_mgr_vm_starts();
  CHECK(bundle_mgr_start_trial());   // _boot.py: /apps/next on trial
  tick_for(120000);                  // lost before running()
  CHECK(!bundle_mgr_trial());
  vm_runs("demo", false);
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1));
  return false;
}

// A pass a reset cut short after its record said passed, ended by the VM at
// the next boot: the trial's pack is adopted, though the trial's record,
// all that came back, names no pack (adopting pack "" would delete the
// records of both packs). The reset before the
// move, and after it.
static bool pass_ended_after_a_reset(int boot_no, bool moved)
{
  if (boot_no == 0) {
    boot("meter", "meter");
    CHECK(install());
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());
    if (moved) {
      bundle_mgr_trial_passed(true);   // renamed and moved; the reset before the trial's end
      CHECK(pack_is("demo"));
    }
    return true;
  }
  bundle_mgr_init();
  run_events();
  bundle_mgr_vm_starts();
  CHECK(bundle_mgr_start_trial());
  vm_runs("demo", false);
  CHECK(bundle_mgr_trial_pass_due());
  CHECK(bundle_mgr_trial_renaming());
  bundle_mgr_trial_passed(true);   // the rename found done, or made now
  tick_for(2000);
  CHECK(!bundle_mgr_trial());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1) && !nv_stage_unsettled());
  return false;
}
static bool a_pass_ended_after_a_reset_adopts_its_pack(int boot_no)
{
  return pass_ended_after_a_reset(boot_no, false);
}
static bool a_pass_moved_before_a_reset_keeps_its_records(int boot_no)
{
  return pass_ended_after_a_reset(boot_no, true);
}

// A pass the hold ran (the trial's application crashed into it before the
// rename) moves the trial's pack's records in, not the hold's.
static void a_pass_the_hold_ran_moves_the_trials_records_in(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  (void)snprintf(s_app.pack, sizeof s_app.pack, "meter");   // the hold's pack runs
  bundle_mgr_trial_passed(true);
  run_events();
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1));
}

// The VM task moves a waiting pass in before any install, whichever
// application ran since: here another pack's hold, the pass's image lost.
static void the_vm_moves_a_waiting_pass_in_before_an_install(void)
{
  boot("meter", "meter");
  nv_stage_start_trial("x", "meter");
  CHECK(nv_stage_put(true, 7, "x's", 3) == ECODE_NVM3_OK);
  a_pass_waits("x");
  bundle_mgr_app_started("meter", 0, false);   // meter's hold runs: x's image lost
  run_events();
  CHECK(install());
  CHECK(pack_is("x") && has(NV_KEY_APP_MIN + 7) && !has(NV_KEY_APP_MIN + 1));
}

// The records' own pack's upgrade stages nothing, so its pass leaves nothing
// marked: another pack's install after it goes on.
static void the_owners_upgrade_stages_nothing(void)
{
  boot("demo", "demo");
  CHECK(install());
  CHECK(!has(NV_KEY_APP_STAGE) && staged_count() == 0);
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  bundle_mgr_trial_passed(true);
  tick_for(1000);
  CHECK(!nv_stage_unsettled());
}

// NVM3 refuses the move and the renamed mark too, a fault that outlasts the
// old pack's records: those, dead now, are dropped for the mark's room, but
// the passed pack's never; the pass waits in this boot, no install drops
// it, and once the fault clears the hourly retry moves it in (a mark made
// after the old pack's records are deleted, and refused, would let the next
// install drop the passed pack's too).
static void a_refused_mark_keeps_the_pass(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  s_refuse_move = s_refuse_stage = true;
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(pack_is("meter") && !has(NV_KEY_APP_MIN + 1) && has(NV_KEY_APP_STAGE_MIN + 5));
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(!vm_installs());
  CHECK(pack_is("meter") && !has(NV_KEY_APP_MIN + 1) && has(NV_KEY_APP_STAGE_MIN + 5));
  s_refuse_move = s_refuse_stage = false;
  int restarts = s_restarts;
  for (int m = 0; m < 70 && s_restarts == restarts; m++) {
    (void)bundle_mgr_install_staged();
    tick_for(60000u);
  }
  CHECK(s_restarts == restarts + 1);
  CHECK(vm_installs());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1));
}

static void rename_next(void);

// The full store refuses the first mark at the rename: no mark, no rename.
// The trial fails and rolls back, the old pack keeps its records, and the
// next install goes on (renamed unmarked, a second refusal and a reset would
// drop the passed pack's records, that boot logging nothing).
static void a_refused_first_mark_fails_the_trial(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  s_refuse_stage = true;
  int restarts = s_restarts;
  CHECK(!bundle_mgr_trial_renaming());   // no rename
  s_refuse_stage = false;
  tick_for(2000);
  CHECK(s_restarts == restarts + 1);     // the rollback
  CHECK(!bundle_mgr_trial());
  CHECK(strstr(bundle_mgr_last(), "NVM3 had no room to mark the pass") != NULL);
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("meter", 0, true);
  run_events();
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && !nv_stage_unsettled());
  CHECK(staged_count() == 0 && !has(NV_KEY_APP_STAGE));   // the failed trial's records, dropped
  s_staged = true;
  CHECK(install());
}

// The same refusal with no rollback copy (given up for room): a failure
// would leave no application, so the healthy trial renames unmarked, its
// records moved in at its pass (a node with no application needs someone
// to visit it).
static void a_refused_first_mark_with_no_copy_passes(void)
{
  boot("meter", "meter");
  CHECK(install());
  s_copy_pages = 0;
  trial_writes();
  trial_to_pass();
  s_refuse_stage = true;
  CHECK(bundle_mgr_trial_renaming());   // renamed, unmarked
  s_refuse_stage = false;
  CHECK(core_log_host_seen("ERROR: Bundle: NVM3 refused the pass's mark; with no copy the trial passes unmarked"));
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(!bundle_mgr_trial());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1));
  CHECK(!nv_stage_unsettled());
}

// The stage record refused at the trial's start, the move at its pass: the
// renamed mark makes the record, so the pass waits (with no record nothing
// would wait, and the next install would drop it).
static void a_pass_with_no_stage_record_still_waits(void)
{
  boot("meter", "meter");
  s_refuse_stage = true;
  CHECK(install());
  s_refuse_stage = false;
  CHECK(!has(NV_KEY_APP_STAGE));
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  s_refuse_move = true;
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(has(NV_KEY_APP_STAGE_MIN + 5) && nv_stage_unsettled());
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(!vm_installs());
  CHECK(has(NV_KEY_APP_STAGE_MIN + 5));
}

// A store full at the pass, with no room for its renamed mark: the old
// pack's records, dead now, make the room, so the mark is in NV before the
// reset that follows; then only the pass's hold runs, a crash loop, and an
// install keeps the passed pack's records (a mark held only in RAM would
// become a lost pass at the reset, and the install would drop it).
static bool a_full_store_at_the_pass_survives_a_reset(int boot_no)
{
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    uint8_t big[200];
    memset(big, 0x5A, sizeof big);
    put(NV_KEY_APP_MIN + 2, big, sizeof big);   // the old pack's records
    put(NV_KEY_APP_MIN + 3, big, sizeof big);
    CHECK(install());
    s_store->next = true;
    trial_writes();
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());
    rename_next();
    size_t used = 0;
    for (size_t i = 0; i < s_n; i++) {
      used += s_obj[i].len;
    }
    s_store->cap = used + 8;   // full: room for nothing the size of a stage record
    s_refuse_move = true;      // and the move refused, so the pass waits across the reset
    bundle_mgr_trial_passed(true);
    CHECK(!has(NV_KEY_APP_MIN + 2) && !has(NV_KEY_APP_MIN + 3));   // dropped for the mark
    char w[NV_STAGE_PACK_MAX];
    CHECK(nv_stage_waiting(w) && strcmp(w, "demo") == 0 && has(NV_KEY_APP_STAGE_MIN + 5));
    return true;   // the reset, before the trial's end
  }
  s_reset_cause = 1u << 31;   // not a power loss
  bundle_mgr_init();
  run_events();
  tick_for(120000);           // the pass, lost to the reset
  bundle_mgr_vm_starts();
  vm_runs("demo", true);      // the pass's hold, a crash loop
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  (void)vm_installs();
  CHECK(has(NV_KEY_APP_MIN + 5) || has(NV_KEY_APP_STAGE_MIN + 5));   // the passed pack's, kept
  CHECK(!has(NV_KEY_APP_MIN + 2) && !has(NV_KEY_APP_MIN + 3));       // the old pack's, dead
  return false;
}

// A trial whose pass NVM3 refused to record (only a warning), its renamed
// mark written and its move refused: the reset after reads the trial as
// failed, but the pass took effect, so it stays marked and moves in before
// the next install (a reset that unmarks it would let the install drop the
// passed pack's records, that boot logging nothing).
static bool a_renamed_pass_outlives_a_failed_trial_record(int boot_no)
{
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    CHECK(install());
    s_store->next = true;
    trial_writes();
    trial_to_pass();
    s_refuse_trial = true;
    CHECK(bundle_mgr_trial_renaming());
    rename_next();
    s_refuse_move = true;
    bundle_mgr_trial_passed(true);
    char w[NV_STAGE_PACK_MAX];
    CHECK(nv_stage_waiting(w));
    return true;   // a reset, not a power loss
  }
  s_reset_cause = 1u << 31;
  bundle_mgr_init();
  run_events();
  char w[NV_STAGE_PACK_MAX];
  CHECK(nv_stage_waiting(w) && strcmp(w, "demo") == 0);
  bundle_mgr_vm_starts();
  vm_runs("demo", true);   // the hold, a crash loop
  tick_for(120000);
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  (void)vm_installs();
  CHECK(has(NV_KEY_APP_MIN + 5) || has(NV_KEY_APP_STAGE_MIN + 5));   // the passed pack's, kept
  return false;
}

// A pass held in this boot (its mark refused even after the drop), then a
// rollback: the old pack starts installed and clears the staging, so the
// hold ends with it, and an install keeps what the running pack wrote since
// (a hold that stays would let the install adopt the dead pack over the
// running one's records).
static void a_rollback_ends_a_held_pass(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  s_refuse_move = s_refuse_stage = true;
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  s_refuse_move = s_refuse_stage = false;     // the fault clears
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("meter", 0, true);   // the rollback: the owner, installed
  run_events();
  CHECK(!has(NV_KEY_APP_STAGE) && !nv_stage_unsettled());
  CHECK(nv_stage_put(false, 7, "new", 3) == ECODE_NVM3_OK);   // the running pack's write
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(vm_installs());
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 7));
}

// _boot.py's part of a VM start, on the file system the store keeps: a
// trial of /apps/next runs, and passes; /apps/next with no trial rolls back
// to /apps/active, installed; else /apps/active runs, installed, and ends a
// pass a reset cut short (modnodescale_bundle_passed()).
static void rename_next(void)
{
  s_store->next = false;
  (void)snprintf(s_store->active, sizeof s_store->active, "demo");
}
static void vm_boots(void)
{
  bundle_mgr_vm_starts();
  if (s_store->next && bundle_mgr_start_trial()) {
    vm_runs("demo", false);
    if (!bundle_mgr_trial_pass_due()) {
      trial_to_pass();
    }
    CHECK(bundle_mgr_trial_renaming());
    rename_next();
    bundle_mgr_trial_passed(true);
  } else {
    if (s_store->next) {
      s_store->next = false;   // rolled back: /apps/active as it was
    }
    vm_runs(s_store->active, false);
    if (bundle_mgr_trial_pass_due() && bundle_mgr_trial_renaming()) {
      bundle_mgr_trial_passed(!s_store->next);   // renamed already
    }
  }
  tick_for(2000);
}

// A power cut at each step of a trial, from its install to after its move,
// each step its own boot: the trial's pack, and both packs' records, as the
// rule says. Cut before the trial's record, the install rolls back and the
// old pack keeps its records; after it, the trial starts again on power and
// passes, the trial's pack owns what it wrote, and the old pack's records
// are gone; and the next install keeps them (a trial resumed after a power
// loss must not mark pack "", or its pass never moves in).
#define CUT_STEPS 9
static bool a_power_cut_at_step(int boot_no, int step)
{
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    if (step == 0) {
      return true;
    }
    CHECK(bundle_mgr_install_staged());
    run_events();
    bundle_mgr_vm_starts();
    CHECK(bundle_mgr_install_starts());
    s_store->next = true;   // _install.py wrote /apps/next
    bundle_mgr_installed(true, "");
    if (step == 1) {
      return true;   // before the trial's record
    }
    run_events();
    CHECK(bundle_mgr_start_trial());
    vm_runs("demo", false);
    if (step == 2) {
      return true;
    }
    trial_writes();
    if (step == 3) {
      return true;
    }
    trial_to_pass();
    if (step == 4) {
      return true;
    }
    CHECK(bundle_mgr_trial_renaming());
    if (step == 5) {
      return true;   // marked, not renamed
    }
    rename_next();
    if (step == 6) {
      return true;   // renamed, not moved
    }
    bundle_mgr_trial_passed(true);
    if (step == 7) {
      return true;   // moved, the trial not ended
    }
    tick_for(2000);
    return true;     // ended
  }
  s_reset_cause = EMU_RSTCAUSE_POR;
  bundle_mgr_init();
  run_events();
  vm_boots();
  CHECK(!bundle_mgr_trial() && !nv_stage_unsettled() && !nv_stage_unsure());
  if (step <= 1) {
    CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && staged_count() == 0);
    return false;
  }
  CHECK(pack_is("demo") && !has(NV_KEY_APP_MIN + 1) && staged_count() == 0);
  CHECK(has(NV_KEY_APP_MIN + 5) == (step >= 3));
  s_staged = true;   // the next install: demo's own upgrade keeps them
  CHECK(install());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) == (step >= 3));
  return false;
}
#define CUT(n) \
  static bool a_power_cut_at_step_##n(int boot_no) { return a_power_cut_at_step(boot_no, n); }
CUT(0) CUT(1) CUT(2) CUT(3) CUT(4) CUT(5) CUT(6) CUT(7) CUT(8)

// No rollback copy, a full store refusing the first mark and the trial
// record's pass, so the trial renames unmarked; then a reset or a power cut
// at each step after (0 before the rename, 1 renamed, 2 adopted, 3 the
// trial ended), each its own boot: the passed pack ends the owner, its
// records moved in, except a reset before the rename, which rolls back with
// the old pack's records kept.
static bool an_unmarked_pass_cut(int boot_no, int step, bool power)
{
  s_copy_pages = 0;
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    CHECK(install());
    s_store->next = true;
    trial_writes();
    trial_to_pass();
    s_refuse_stage = s_refuse_trial = true;
    CHECK(bundle_mgr_trial_renaming());
    s_refuse_stage = s_refuse_trial = false;
    if (step == 0) {
      return true;
    }
    rename_next();
    if (step == 1) {
      return true;
    }
    bundle_mgr_trial_passed(true);
    if (step == 2) {
      return true;
    }
    tick_for(2000);
    return true;
  }
  s_reset_cause = power ? EMU_RSTCAUSE_POR : (1u << 31);
  bundle_mgr_init();
  run_events();
  vm_boots();
  if (bundle_mgr_trial()) {   // a power loss started the trial again
    trial_to_pass();
    CHECK(bundle_mgr_trial_renaming());
    bundle_mgr_trial_passed(true);   // renamed already: /apps/active is there
    tick_for(2000);
  }
  if (step == 0 && !power) {
    CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1));   // rolled back, the old pack's kept
    return false;
  }
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !nv_stage_unsettled());
  return false;
}
#define UNMARKED(n, pw) \
  static bool an_unmarked_pass_cut_##n##_##pw(int boot_no) { return an_unmarked_pass_cut(boot_no, n, pw); }
UNMARKED(0, 0) UNMARKED(1, 0) UNMARKED(2, 0) UNMARKED(3, 0) UNMARKED(0, 1) UNMARKED(1, 1) UNMARKED(2, 1) UNMARKED(3, 1)

// The heap guard counts a low heap as the trial's window ends: its
// HEAP_LOW_S is longer than the window, so the pass waits for its verdict
// (no rename asked of the VM), here a restart, which fails the trial and
// rolls back, the old pack's records kept. The pass never comes first and
// installs an application whose heap stays low.
static void a_low_heap_at_the_windows_end_fails_the_trial(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  bundle_mgr_trial_ready();
  bundle_mgr_trial_heap_watch(true);
  tick_for(120000);
  CHECK(s_pass_posts == 0 && bundle_mgr_trial());
  int restarts = s_restarts;
  bundle_mgr_trial_heap_low();   // the guard's restart, which ends its count
  bundle_mgr_trial_heap_watch(false);
  tick_for(1000);
  CHECK(!bundle_mgr_trial() && s_restarts == restarts + 1 && s_pass_posts == 0);
  CHECK(strstr(bundle_mgr_last(), "the GC heap stayed low") != NULL);
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("meter", 0, true);
  run_events();
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && staged_count() == 0);
}

// The same, and a collection shows the heap recovered: the pass goes on.
static void a_heap_that_recovers_lets_the_trial_pass(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  bundle_mgr_trial_heap_watch(true);
  bundle_mgr_trial_ready();
  tick_for(120000);
  CHECK(s_pass_posts == 0);
  bundle_mgr_trial_heap_watch(false);
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(!bundle_mgr_trial() && pack_is("demo") && has(NV_KEY_APP_MIN + 5));
}

// NVM3 refuses the trial's record from its start (only a warning): the trial
// runs on what RAM holds, takes its pack from the stage record, and passes
// in its boot, its records moved in and the old pack's gone.
static void a_trial_with_no_record_passes_in_its_boot(void)
{
  boot("meter", "meter");
  s_refuse_trial = true;
  CHECK(install());
  CHECK(!has(NV_KEY_APP_TRIAL) && core_log_host_seen("Bundle: the trial was not recorded"));
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(!bundle_mgr_trial());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1) && !nv_stage_unsettled());
}

// The same trial cut by a power loss: with no record the next boot knows no
// trial to start again, so _boot.py rolls back and the old pack starts
// installed, its records as they were, the trial's dropped. The power-loss
// rule is lost with the record (the trial fails where it would have gone
// on), nothing of either pack's records.
static bool a_trial_with_no_record_rolls_back_at_a_power_cut(int boot_no)
{
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    s_refuse_trial = true;
    CHECK(install());
    s_store->next = true;
    trial_writes();
    return true;
  }
  s_reset_cause = EMU_RSTCAUSE_POR;
  bundle_mgr_init();
  run_events();
  CHECK(!bundle_mgr_trial());
  vm_boots();
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && staged_count() == 0 && !has(NV_KEY_APP_STAGE));
  CHECK(!nv_stage_unsettled() && !nv_stage_unsure());
  s_staged = true;
  CHECK(install());
  return false;
}

// NVM3 refuses both the trial's record and the stage record at the start:
// nothing names the trial's pack, so the application on trial sees no
// records (nodescale.nv refuses its writes), its pass marks nothing and renames
// as the owner's own upgrade would, and the adopt changes nothing. Its next
// start, installed, adopts it: the old pack's records go, which its pass
// made dead, and nothing of the new pack's was ever written.
static void a_trial_with_no_record_and_no_stage_record_loses_nothing(void)
{
  boot("meter", "meter");
  s_refuse_trial = s_refuse_stage = true;
  CHECK(install());
  char staged[NV_STAGE_PACK_MAX];
  bool any = bundle_mgr_trial_pack(staged);
  CHECK(!any && nv_stage_view(s_kept, "demo", any ? staged : NULL) == NV_VIEW_NONE);
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(!bundle_mgr_trial() && pack_is("meter") && has(NV_KEY_APP_MIN + 1) && !nv_stage_unsettled());
  s_refuse_trial = s_refuse_stage = false;
  bundle_mgr_vm_starts();
  vm_runs("demo", false);
  CHECK(pack_is("demo") && !has(NV_KEY_APP_MIN + 1) && staged_count() == 0 && !nv_stage_unsettled());
}

// A pass's move of pack "x" committed in an earlier boot and not finished,
// NVM3 refusing the pack's name with room to spare: the old pack's records
// are deleted, x's moved in.
static void x_left_moving(void)
{
  boot("meter", "meter");
  nv_stage_start_trial("x", "meter");
  CHECK(nv_stage_put(true, 7, "x's", 3) == ECODE_NVM3_OK);
  a_pass_waits("x");
  s_refuse_lo = NV_KEY_APP_PACK;
  s_refuse_hi = NV_KEY_APP_PACK + 1;
  CHECK(nv_stage_adopt("x") == NV_STAGE_MOVING);
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 7) && !has(NV_KEY_APP_MIN + 1));
}

// The owner is the pending move's pack, not the one NV_KEY_APP_PACK still
// names (load_nv_pack()): the boot cannot finish the move while NVM3 refuses
// it, and x's start, installed, is the owner's, which purges nothing and
// adopts nothing. Its hold's start, the owner's too, finishes the move once
// NVM3 takes it.
static bool the_owner_is_a_pending_moves_pack(int boot_no)
{
  if (boot_no == 0) {
    x_left_moving();
    return true;
  }
  s_refuse_lo = NV_KEY_APP_PACK;
  s_refuse_hi = NV_KEY_APP_PACK + 1;
  bundle_mgr_init();
  run_events();
  CHECK(nv_stage_moving() && core_log_host_seen("ERROR: NV: the move of the trial's records did not finish"));
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("x", 0, true);
  run_events();
  CHECK(s_kept && s_purges == 0 && nv_stage_moving() && has(NV_KEY_APP_MIN + 7));
  s_refuse_lo = s_refuse_hi = 0;   // the fault clears
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("x", 0, false);   // x's hold
  run_events();
  CHECK(!nv_stage_moving() && pack_is("x") && has(NV_KEY_APP_MIN + 7) && s_purges == 0);
  return false;
}

// An install of another pack while that move cannot finish: the VM task
// tries to finish it and is refused, so the install is refused too, and the
// trial never starts on x's records (they are x's, moved in or not). Once
// the fault clears, the hourly retry finishes the move and the install goes
// on: its trial starts on an empty staging range, x's records kept as the
// owner's until the trial passes.
static bool an_install_waits_for_a_move_that_cannot_finish(int boot_no)
{
  if (boot_no == 0) {
    x_left_moving();
    return true;
  }
  s_refuse_lo = NV_KEY_APP_PACK;
  s_refuse_hi = NV_KEY_APP_PACK + 1;
  bundle_mgr_init();
  run_events();
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("x", 0, true);
  run_events();
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(!vm_installs());
  CHECK(core_log_host_seen("ERROR: Bundle: the NV records' move did not finish; no install until it does"));
  CHECK(nv_stage_moving() && has(NV_KEY_APP_MIN + 7) && !bundle_mgr_trial());
  s_refuse_lo = s_refuse_hi = 0;
  int restarts = s_restarts;
  for (int m = 0; m < 70 && s_restarts == restarts; m++) {
    (void)bundle_mgr_install_staged();
    tick_for(60000u);
  }
  CHECK(s_restarts == restarts + 1);
  CHECK(vm_installs());
  char staged[NV_STAGE_PACK_MAX];
  CHECK(pack_is("x") && has(NV_KEY_APP_MIN + 7) && !nv_stage_moving() && staged_count() == 0);
  CHECK(nv_stage_staged_pack(staged) && strcmp(staged, "demo") == 0);
  return false;
}

// A pass whose move commits and cannot finish (NVM3 refusing the pack's name
// with room to spare), then a hold of another pack (the pass's image lost):
// the hold settles nothing, so installs wait on the move; but the VM task
// finishes it at the next install's try once NVM3 takes it, the hourly retry
// within this boot, with no reboot needed.
static void a_hold_of_another_pack_over_a_pending_move_waits_one_retry(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  s_refuse_lo = NV_KEY_APP_PACK;
  s_refuse_hi = NV_KEY_APP_PACK + 1;
  bundle_mgr_trial_passed(true);
  tick_for(2000);
  CHECK(nv_stage_moving() && !bundle_mgr_trial());
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("meter", 0, false);   // meter's hold: not the owner, not installed
  run_events();
  CHECK(nv_stage_moving());
  s_staged = true;
  CHECK(bundle_mgr_install_staged());
  run_events();
  CHECK(!vm_installs() && nv_stage_moving());
  s_refuse_lo = s_refuse_hi = 0;
  int restarts = s_restarts;
  for (int m = 0; m < 70 && s_restarts == restarts; m++) {
    (void)bundle_mgr_install_staged();
    tick_for(60000u);
  }
  CHECK(s_restarts == restarts + 1);
  CHECK(vm_installs());
  CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1) && !nv_stage_moving());
}

// A rollback past x's unfinished move to "demo": the give-up writes x's name
// and NVM3 refuses the move record's delete (a store full to its last
// record): not moved, the owner still x. demo's application then sees no
// records, so nothing it writes lands in the staging range for the next
// boot's finish to name x's. That boot finishes x's move, and demo's
// installed start adopts demo afresh: x's records go, dead since the
// rollback, and demo's were deleted when x's move committed.
static bool a_give_up_whose_delete_fails_leaves_the_app_no_records(int boot_no)
{
  if (boot_no == 0) {
    boot("demo", "demo");
    nv_stage_start_trial("x", "demo");
    CHECK(nv_stage_put(true, 7, "x's", 3) == ECODE_NVM3_OK);
    a_pass_waits("x");
    s_refuse_lo = NV_KEY_APP_PACK;
    s_refuse_hi = NV_KEY_APP_PACK + 1;
    CHECK(nv_stage_adopt("x") == NV_STAGE_MOVING);
    return true;
  }
  if (boot_no == 1) {
    s_refuse_lo = NV_KEY_APP_PACK;
    s_refuse_hi = NV_KEY_APP_PACK + 1;
    bundle_mgr_init();
    run_events();
    CHECK(nv_stage_moving());
    s_refuse_lo = s_refuse_hi = 0;
    s_refuse_delete = NV_KEY_APP_MOVE;
    bundle_mgr_vm_starts();
    bundle_mgr_app_started("demo", 0, true);   // the rollback: demo, installed
    run_events();
    CHECK(core_log_host_seen("ERROR: Bundle: NVM3 refused the trial's NV records' move"));
    char moving[NV_STAGE_PACK_MAX];
    CHECK(nv_stage_moving_pack(moving) && strcmp(moving, "x") == 0 && pack_is("x"));
    char staged[NV_STAGE_PACK_MAX];
    bool any = bundle_mgr_trial_pack(staged);
    CHECK(nv_stage_view(s_kept, "demo", any ? staged : NULL) == NV_VIEW_NONE);
    CHECK(staged_count() == 0);
    return true;
  }
  bundle_mgr_init();
  run_events();
  CHECK(!nv_stage_moving() && pack_is("x"));
  bundle_mgr_vm_starts();
  bundle_mgr_app_started("demo", 0, true);
  run_events();
  CHECK(pack_is("demo") && !has(NV_KEY_APP_MIN + 7) && !has(NV_KEY_APP_MIN + 1) && staged_count() == 0);
  CHECK(s_kept && !nv_stage_unsettled());
  return false;
}

// A pass purges the last pack's sets before its move record commits, so a
// reset after the commit never leaves the new owner with the old pack's
// sets (adopt_pack_of()'s order).
static void a_pass_purges_the_last_packs_sets_before_its_move_commits(void)
{
  boot("meter", "meter");
  CHECK(install());
  trial_writes();
  trial_to_pass();
  CHECK(bundle_mgr_trial_renaming());
  CHECK(s_store->purges == 0);
  bundle_mgr_trial_passed(true);
  CHECK(s_store->purges == 1 && !s_store->commit_unpurged);
  CHECK(pack_is("demo") && s_kept);
}

// ------------------------------------------------------------------- main

static void load_bundle(const char *path)
{
  FILE *f = fopen(path, "rb");
  assert(f != NULL);
  fseek(f, 0, SEEK_END);
  s_bundle_len = (uint32_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  s_bundle = malloc(s_bundle_len);
  assert(fread(s_bundle, 1, s_bundle_len, f) == s_bundle_len);
  fclose(f);
}

typedef struct {
  const char *name;
  void (*fn)(void);
  bool (*boots)(int boot_no);   // a test across resets: true to reset and boot again
} test_t;

// One boot of a test in a process of its own: 0 done, 1 reset, else failed
// (a CHECK exits 2).
static int run_boot(const test_t *t, int boot_no)
{
  fflush(stdout);
  pid_t p = fork();
  if (p == 0) {
    if (t->fn != NULL) {
      t->fn();
      _exit(0);
    }
    _exit(t->boots(boot_no) ? 1 : 0);
  }
  int st;
  waitpid(p, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}


// A reset at each NVM3 write or delete of a pass, from its mark before the
// rename to the trial's end (a reset of any cause but a power loss), each
// with the next boot after it: the old pack keeps its records if the rename
// had not happened, else the passed pack owns its own, moved in, the old
// pack's gone; nothing waits, and in every boot the last pack's sets were
// purged before a move record was written (a reset between the purge and the
// commit purges again at the next adopt).
static int s_cut_case;
static bool a_reset_in_the_pass(int boot_no)
{
  if (boot_no == 0) {
    (void)snprintf(s_store->active, sizeof s_store->active, "meter");
    boot("meter", "meter");
    CHECK(install());
    s_store->next = true;
    trial_writes();
    trial_to_pass();
    s_cut_at = s_ops + s_cut_case;
    CHECK(bundle_mgr_trial_renaming());
    rename_next();
    bundle_mgr_trial_passed(true);
    tick_for(2000);
    s_store->uncut = true;   // the whole pass ran before the cut
    return false;
  }
  s_reset_cause = 1u << 31;
  bundle_mgr_init();
  run_events();
  vm_boots();
  CHECK(!bundle_mgr_trial() && !nv_stage_unsettled() && !nv_stage_unsure() && staged_count() == 0);
  if (strcmp(s_store->active, "demo") == 0) {
    CHECK(pack_is("demo") && has(NV_KEY_APP_MIN + 5) && !has(NV_KEY_APP_MIN + 1));
  } else {
    CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1) && !has(NV_KEY_APP_MIN + 5));
  }
  CHECK(!s_store->commit_unpurged);
  return false;
}

static void a_reset_at_each_step_of_a_pass_resolves(void)
{
  static const test_t t = {"a reset in the pass", NULL, a_reset_in_the_pass};
  int renamed = 0;
  for (s_cut_case = 1; s_cut_case < 100; s_cut_case++) {
    memset(s_store, 0, sizeof *s_store);
    int r = 1;
    for (int boot_no = 0; r == 1 && boot_no < 4; boot_no++) {
      r = run_boot(&t, boot_no);
    }
    if (r != 0) {
      fprintf(stderr, "    a reset at the pass's step %d\n", s_cut_case);
    }
    CHECK(r == 0);
    if (s_store->uncut) {
      break;
    }
    renamed += strcmp(s_store->active, "demo") == 0;
  }
  CHECK(s_cut_case > 8 && renamed > 4);
}

// /apps/dev on a node whose installed pack is meter. An app.json naming no
// pack must not adopt "", which would delete meter's nodescale.nv records and
// sets with no trial. Naming none, it runs as meter: nothing adopted, nothing
// deleted, one WARNING. Naming another pack, it switches, as a developer
// means, with a WARNING naming both.
static void a_dev_app_with_no_pack_keeps_the_installed_pack(void)
{
  boot("meter", "meter");
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1));
  const char *pack = bundle_mgr_dev_pack("");
  CHECK(strcmp(pack, "meter") == 0);
  CHECK(core_log_host_seen("Bundle: /apps/dev's app.json names no pack; it runs as the installed pack \"meter\""));
  vm_runs(pack, false);
  CHECK(pack_is("meter") && has(NV_KEY_APP_MIN + 1));
  CHECK(strcmp(features_get_app()->pack, "meter") == 0);
  CHECK(strcmp(bundle_mgr_dev_pack("meter"), "meter") == 0);   // its own pack: as before
  pack = bundle_mgr_dev_pack("demo");
  CHECK(strcmp(pack, "demo") == 0);
  CHECK(core_log_host_seen("Bundle: /apps/dev's app.json names pack \"demo\", not the installed \"meter\": \"meter\"'s records go"));
  vm_runs(pack, false);
  CHECK(pack_is("demo") && !has(NV_KEY_APP_MIN + 1));
}

// A goal's install and its trial show the goal being installed, not failed
// (error 10, TRIAL_RESET, the latch start_install() writes), though the
// latch for a reset in the install is in NV all the while, so a reset still
// fails the goal.
static void a_goal_in_its_install_is_not_shown_failed(void)
{
  boot("meter", "meter");
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(1000);   // the goal finds the bundle staged and installs it
  CHECK(s_restarts > 0);
  CHECK(has(NV_KEY_APP_FAILED));
  CHECK(strstr(show(), "failed (error") == NULL);
  CHECK(vm_installs());   // to the trial
  CHECK(bundle_mgr_trial());
  CHECK(has(NV_KEY_APP_FAILED));
  CHECK(strstr(show(), "failed (error") == NULL);
  CHECK(s_app.sta != APP_STA_FAILED && s_app.err == APP_ERR_NONE);
}

// A reset in a goal's install, on a node with no application to return to
// (none installed, or no rollback copy, as after a core delta), leaves
// nothing running: the goal is installed again after the holdoff, three
// installs in all, then stays failed until app.set changes. With an
// application running in its place, it stays failed at once. Each install is
// cut short by a reset, each its own boot.
#define GOAL_HOLDOFF_MS 300000   // bundle_mgr.c's
#define GOAL_RESET_INSTALLS 3    // bundle_mgr.c's
static bool a_goal_cut_by_resets(int boot_no, bool app_runs)
{
  s_copy_pages = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  if (app_runs) {
    (void)snprintf(s_app.cur, sizeof s_app.cur, "meter@1.0.0");
  }
  boot("meter", "meter");
  if (boot_no == 0) {
    tick_for(1000);   // the goal finds the bundle staged and installs it
    CHECK(s_restarts > 0 && has(NV_KEY_APP_FAILED));
    return true;      // a reset before the installer reports
  }
  tick_for(1000);
  CHECK(s_restarts == 0 && s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_TRIAL_RESET);
  if (!app_runs && boot_no == 1) {
    // The first retry's downloads all fail on a poor mesh: the count stands
    // through that failure's holdoff.
    s_staged = false;
    s_gateway = true;
    tick_for(GOAL_HOLDOFF_MS + 2000);
    for (int i = 0; i < 3; i++) {
      CHECK(s_fetch_done != NULL);
      fetch_ends(FW_FETCH_NET);
      tick_for(6000);
    }
    CHECK(s_fetch_done == NULL && s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NET);
    s_staged = true;
  }
  tick_for(GOAL_HOLDOFF_MS + 2000);
  if (s_fetch_done != NULL) {
    fetch_ends(FW_FETCH_OK);
    tick_for(1000);
  }
  if (!app_runs && boot_no < GOAL_RESET_INSTALLS) {
    obj_t *o = find(NV_KEY_APP_FAILED);
    CHECK(s_restarts > 0 && o != NULL && o->data[o->len - 1] == boot_no + 1);   // installed again, counted
    return s_restarts > 0;
  }
  CHECK(s_restarts == 0 && s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_TRIAL_RESET);
  CHECK(strstr(show(), "held until app.set changes") != NULL);
  return false;
}
static bool a_goal_cut_by_resets_with_no_app(int boot_no) { return a_goal_cut_by_resets(boot_no, false); }
static bool a_goal_cut_by_a_reset_with_an_app(int boot_no) { return a_goal_cut_by_resets(boot_no, true); }

static bool fetched(int i, const char *name, fw_image_target_t target)
{
  return s_fetches == i + 1 && strcmp(s_fetch_name[i], name) == 0 && s_fetch_target[i] == target;
}

// With no bundle running, a goal fetches the bundle in transit (.fpz) first,
// then signed (.sfpk), then whole (.fpk): each the gateway has not is
// followed by the next at once, in the same attempt, and from then on for that
// goal. A transfer that failed is tried again as it was.
static void a_goal_fetches_in_transit_then_signed_then_whole(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.0-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NET);   // a transfer that failed: tried again
  CHECK(s_fetches == 1);
  tick_for(6000);
  CHECK(fetched(1, "envsensor-0.0.0-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NOT_FOUND);   // no transit file on the gateway: signed, at once
  run_events();
  CHECK(fetched(2, "envsensor-0.0.0-test.sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);   // no site key on the gateway: whole, at once
  run_events();
  CHECK(fetched(3, "envsensor-0.0.0-test.fpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NET);
  tick_for(6000);
  CHECK(fetched(4, "envsensor-0.0.0-test.fpk", FW_IMAGE_APP));
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  tick_for(1000);
  CHECK(s_restarts > 0 && vm_installs());
  s_gateway = false;
}

// One in transit that did not stage (it did not expand) is fetched signed at
// once, and with no signed form, whole; whole again after a transfer that
// failed.
static void a_goal_that_did_not_expand_is_fetched_signed(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.1-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.1-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_VERIFY);
  run_events();
  CHECK(fetched(1, "envsensor-0.0.1-test.sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(fetched(2, "envsensor-0.0.1-test.fpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NET);
  tick_for(6000);
  CHECK(fetched(3, "envsensor-0.0.1-test.fpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NET);
  s_gateway = false;
  s_staged = true;
}

// A fallback lasts as long as its goal: once the goal changes, the bundle is
// fetched from the first form again, here from a gateway that has since made
// its transit file.
static void a_fallback_ends_when_the_goal_changes(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.3-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.3-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(fetched(1, "envsensor-0.0.3-test.sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(fetched(2, "envsensor-0.0.3-test.fpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);   // in no form at all: the attempt ends
  run_events();
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NOT_FOUND);
  s_app.set[0] = '\0';
  tick_for(1000);
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.3-test");
  tick_for(1000);
  CHECK(fetched(3, "envsensor-0.0.3-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NET);
  s_gateway = false;
}

static const char *last_fetch(void)
{
  return s_fetches > 0 ? s_fetch_name[s_fetches - 1] : "";
}

// With a bundle running (app.hash), a goal fetches the delta from it first,
// <app>-<version>.<hash>.fpd, then in transit, signed and whole: the forms a
// gateway that signs makes from its signed form come before the signed form
// itself. A signed form the gateway has and that did not stage is not
// followed by the bundle unsigned. A new goal starts from the delta again.
static void a_goal_fetches_the_delta_first(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.hash, sizeof s_app.hash, "0123456789abcdef");
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.2-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.2-test.0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NET);   // a transfer that failed: tried again, the delta first
  tick_for(6000);
  CHECK(fetched(1, "envsensor-0.0.2-test.0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NOT_FOUND);   // the gateway has no delta from this bundle
  run_events();
  CHECK(fetched(2, "envsensor-0.0.2-test.fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_VERIFY);   // did not expand
  run_events();
  CHECK(fetched(3, "envsensor-0.0.2-test.sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_SLOT);   // the gateway has it, and it did not stage: the attempt ends
  run_events();
  CHECK(s_fetches == 4 && s_fetch_done == NULL);
  tick_for(6000);
  CHECK(fetched(4, "envsensor-0.0.2-test.sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NET);
  // A delta that did not make the bundle (its base was not the image) is
  // fetched in transit for a new goal, from the delta first again.
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.3-test");
  tick_for(400000);
  CHECK(strcmp(last_fetch(), "envsensor-0.0.3-test.0123456789abcdef.fpd") == 0);
  fetch_ends(FW_FETCH_VERIFY);
  run_events();
  CHECK(strcmp(last_fetch(), "envsensor-0.0.3-test.fpz") == 0);
  fetch_ends(FW_FETCH_NET);
  s_gateway = false;
  s_staged = true;
  s_app.hash[0] = '\0';
}

// A bundle rebuilt from a delta or a transit file that stages but fails its
// check (another build, its hash) is fetched signed and whole in the same
// attempt, and installs from that. Only forward: a signed form that fails its
// own check ends the attempt, and the bundle is never then fetched unsigned.
static void a_rebuilt_bundle_that_fails_its_check_is_fetched_signed(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.hash, sizeof s_app.hash, "0123456789abcdef");
  // The delta rebuilds another build than the goal's: fetched signed.
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.4-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.4-test.0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  s_staged = true;   // envsensor 0.0.0-test
  fetch_ends(FW_FETCH_OK);
  run_events();
  CHECK(!s_staged && s_restarts == 0);
  CHECK(fetched(1, "envsensor-0.0.4-test.sfpk", FW_IMAGE_APP));
  CHECK(s_app.sta == APP_STA_DOWNLOADING && s_app.err == APP_ERR_NONE);
  fetch_ends(FW_FETCH_NET);
  s_app.hash[0] = '\0';
  // The goal's own build, its transit file rebuilding a bundle whose hash
  // fails: fetched signed, which installs.
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(400000);
  CHECK(fetched(0, "envsensor-0.0.0-test.fpz", FW_IMAGE_APP_Z));
  s_bundle[s_bundle_len / 2] ^= 0x01;
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  for (int i = 0; i < 400 && s_fetches == 1; i++) {
    run_events();
  }
  CHECK(fetched(1, "envsensor-0.0.0-test.sfpk", FW_IMAGE_APP));
  s_bundle[s_bundle_len / 2] ^= 0x01;
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  tick_for(1000);
  CHECK(s_restarts > 0 && vm_installs());
  s_gateway = false;
}

static void a_signed_form_that_fails_its_check_ends_the_attempt(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  tick_for(1000);
  CHECK(fetched(0, "envsensor-0.0.0-test.fpz", FW_IMAGE_APP_Z));
  s_bundle[s_bundle_len / 2] ^= 0x01;
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  for (int i = 0; i < 400 && s_fetches == 1; i++) {
    run_events();
  }
  CHECK(fetched(1, "envsensor-0.0.0-test.sfpk", FW_IMAGE_APP));
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  tick_for(10000);
  CHECK(s_fetches == 2 && s_fetch_done == NULL && s_restarts == 0);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_BAD_BUNDLE);
  s_bundle[s_bundle_len / 2] ^= 0x01;
  s_gateway = false;
}

// While the VM task holds bundle_mgr's lock (a call of its moving NV records,
// say), AppMain never waits for it: the tick skips its second, the console
// answers busy, and a handler the VM task posted runs again once the lock is
// free. The goal's install, held back through three seconds of the VM task's
// hold, starts in the first second after it; the installer's report, taken
// up during a hold, starts the trial once the hold ends.
static void appmain_never_waits_for_the_vm_tasks_lock(void)
{
  boot("meter", "meter");
  (void)snprintf(s_app.set, sizeof s_app.set, "envsensor@0.0.0-test");
  s_vm_holds_lock = true;
  tick_for(3000);
  CHECK(s_restarts == 0);
  CHECK(strstr(show(), "busy: an application is starting") != NULL);
  s_vm_holds_lock = false;
  tick_for(1000);   // the goal finds the bundle staged, verifies and installs it
  CHECK(s_restarts > 0);
  bundle_mgr_vm_starts();
  CHECK(bundle_mgr_install_starts());
  bundle_mgr_installed(true, "");   // posts the report to AppMain
  s_vm_holds_lock = true;
  run_events();
  CHECK(strstr(show(), "busy") != NULL);
  s_vm_holds_lock = false;
  CHECK(strstr(show(), "install: installing") != NULL);
  run_events();
  CHECK(strstr(show(), "install: trial") != NULL);
  CHECK(s_appmain_lock_waits == 0);
}


#if defined(NODESCALE_SECURE_BUILD)
// ------------------------------------------------------- the secure build

// A secure build holding the site key of shared/bundle/vectors, and that
// folder's bundles (one application, one version, in each form a gateway may
// serve) to put in the slot as each download ends.
#include "site_key.h"
static uint8_t s_site_key[64];
static bool s_no_site_key;   // the node holds no site key, as before `site key`
const uint8_t *site_key_get(void) { return s_no_site_key ? NULL : s_site_key; }
static uint8_t *s_signed, *s_unsigned, *s_wrong_key;
static uint32_t s_signed_len, s_unsigned_len, s_wrong_key_len;
static char s_vec_goal[APP_ID_CHARS], s_vec_name[64];

static uint8_t *read_file(const char *dir, const char *name, uint32_t *len)
{
  char path[512];
  (void)snprintf(path, sizeof path, "%s/%s", dir, name);
  load_bundle(path);
  *len = s_bundle_len;
  return s_bundle;
}

// The download running ends with @p bundle staged.
static void stage(uint8_t *bundle, uint32_t len)
{
  s_bundle = bundle;
  s_bundle_len = len;
  s_staged = true;
  fetch_ends(FW_FETCH_OK);
  for (int i = 0; i < 400 && s_fetch_done == NULL && s_restarts == 0 && s_app.sta != APP_STA_FAILED; i++) {
    run_events();
  }
}

static bool fetched_as(int i, const char *ext, fw_image_target_t target)
{
  char name[96];
  (void)snprintf(name, sizeof name, "%s%s", s_vec_name, ext);
  return fetched(i, name, target);
}

// A gateway that made its transit file from the bundle unsigned: the node
// refuses what it expands to, fetches the signed form in the same attempt and
// installs it.
static void an_unsigned_bundle_in_transit_is_refused_then_fetched_signed(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_unsigned, s_unsigned_len);
  CHECK(s_restarts == 0 && fetched_as(1, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 2);
  s_gateway = false;
}

// A delta and the signed form both signed by another key: each is refused,
// the attempt ends as a bad signature after the signed form, and no other
// form is fetched (no loop). Then a transit file that rebuilds the signed
// form installs.
static void a_bundle_signed_by_another_key_ends_at_the_signed_form(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.hash, sizeof s_app.hash, "0123456789abcdef");
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  stage(s_wrong_key, s_wrong_key_len);
  CHECK(s_restarts == 0 && fetched_as(1, ".sfpk", FW_IMAGE_APP));
  stage(s_wrong_key, s_wrong_key_len);
  tick_for(10000);
  CHECK(s_restarts == 0 && s_fetches == 2 && s_fetch_done == NULL);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_BAD_SIGNATURE);
  s_app.hash[0] = '\0';
  s_gateway = false;
}

static void a_signed_bundle_in_transit_installs(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 1);
  s_gateway = false;
}

// A gateway briefly with no signed form, as in a re-upload: the attempt ends
// there, and the .fpk, which this build would refuse, is never fetched, then
// or later. The next attempt, after the hold-off, starts from the transit
// file again, which the gateway makes once it signs, and installs.
static void a_missing_signed_form_ends_the_attempt(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(fetched_as(1, ".sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  tick_for(10000);
  CHECK(s_fetches == 2 && s_fetch_done == NULL);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NOT_FOUND);
  tick_for(GOAL_HOLDOFF_MS + 2000);
  CHECK(fetched_as(2, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 3);
  s_gateway = false;
}

// A bundle a goal finds staged that fails its check (one multicast sent
// unsigned, or one rebuilt from a transit file whose check a reset cut short)
// is fetched signed, as a rebuilt one is, and the signed form installs.
static void a_staged_bundle_that_fails_its_check_is_fetched_signed(void)
{
  boot("meter", "meter");
  s_gateway = true;
  s_fetches = 0;
  s_bundle = s_unsigned;
  s_bundle_len = s_unsigned_len;
  s_staged = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(s_restarts == 0 && fetched_as(0, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 1);
  s_gateway = false;
}

// A gateway that does not sign: its transit file, made from the .fpk, is
// refused, and there is no signed form. Each later attempt asks for the
// signed form alone, never the transit file again; once the gateway signs,
// it installs.
static void a_refused_transit_file_is_not_fetched_again(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_unsigned, s_unsigned_len);
  CHECK(fetched_as(1, ".sfpk", FW_IMAGE_APP));
  s_staged = false;
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NOT_FOUND && s_fetches == 2);
  tick_for(GOAL_HOLDOFF_MS + 2000);
  CHECK(fetched_as(2, ".sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  tick_for(GOAL_HOLDOFF_MS + 2000);
  CHECK(fetched_as(3, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 4);
  s_gateway = false;
}

// The same for a transit file that does not stage (here, it does not
// expand): later attempts ask for the signed form alone.
static void a_transit_file_that_did_not_stage_is_not_fetched_again(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_VERIFY);
  run_events();
  CHECK(fetched_as(1, ".sfpk", FW_IMAGE_APP));
  fetch_ends(FW_FETCH_NOT_FOUND);
  run_events();
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NOT_FOUND && s_fetches == 2);
  tick_for(GOAL_HOLDOFF_MS + 2000);
  CHECK(fetched_as(2, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 3);
  s_gateway = false;
}

// The same after a boot, before any gateway is heard (a goal's first tick):
// the attempt ends as NET, retried, not latched as a bad bundle; once a
// gateway is heard the bundle is fetched again and installs.
static void a_staged_bundle_that_fails_before_a_gateway_is_heard_is_fetched_later(void)
{
  boot("meter", "meter");
  s_gateway = false;
  s_fetches = 0;
  s_bundle = s_unsigned;
  s_bundle_len = s_unsigned_len;
  s_staged = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(s_restarts == 0 && s_fetches == 0 && !s_staged);
  CHECK(s_app.err != APP_ERR_UNSIGNED && s_app.err != APP_ERR_BAD_SIGNATURE);
  CHECK(!has(NV_KEY_APP_FAILED));   // nothing latched in NV
  s_gateway = true;
  tick_for(6000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 1);
  s_gateway = false;
}

// A transit file that rebuilds a bundle whose header does not read, with the
// gateway gone by its check: the failure names the bundle the goal asked for,
// and why what the slot held failed.
static void a_rebuilt_bundle_that_does_not_read_is_named_as_the_goal(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  uint8_t *bad = malloc(s_unsigned_len);
  CHECK(bad != NULL);
  memcpy(bad, s_unsigned, s_unsigned_len);
  bad[0] ^= 0xff;   // the magic
  s_gateway = false;
  stage(bad, s_unsigned_len);
  CHECK(s_restarts == 0 && s_fetches == 1);
  char want[160];
  (void)snprintf(want, sizeof want, "%.*s %s failed: no gateway heard to fetch it signed (%s)",
                 (int)(strchr(s_vec_goal, '@') - s_vec_goal), s_vec_goal, strchr(s_vec_goal, '@') + 1,
                 bundle_err_name(BUNDLE_E_MAGIC));
  CHECK(strstr(show(), want) != NULL);
  free(bad);
}

// A node holding no site key would refuse every form, so the goal fails as
// NO_SITE_KEY, naming the bundle, without a download, and is latched: no form
// is fetched however long it waits, until the site key is stored.
static void a_node_with_no_site_key_fails_the_goal_without_a_download(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  s_no_site_key = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(10000);
  CHECK(s_fetches == 0 && s_fetch_done == NULL && s_restarts == 0);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NO_SITE_KEY);
  char want[160];
  (void)snprintf(want, sizeof want, "%.*s %s failed: no site key stored", (int)(strchr(s_vec_goal, '@') - s_vec_goal),
                 s_vec_goal, strchr(s_vec_goal, '@') + 1);
  CHECK(strstr(show(), want) != NULL);
  CHECK(has(NV_KEY_APP_FAILED));   // latched across a reset
  // Once the site key is stored, the goal is fetched and installs.
  s_no_site_key = false;
  tick_for(1000);
  CHECK(!has(NV_KEY_APP_FAILED));
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 1);
  s_gateway = false;
}

// A bundle a goal finds staged that fails its hash, on a node holding no site
// key: the signed form would be refused too, so the goal fails as
// NO_SITE_KEY, naming the bundle, without fetching it. Once the site key is
// stored, the goal is fetched and installs.
static void a_staged_bundle_that_fails_with_no_site_key_downloads_nothing(void)
{
  uint8_t *bad = malloc(s_signed_len);
  CHECK(bad != NULL);
  memcpy(bad, s_signed, s_signed_len);
  bad[s_signed_len / 2] ^= 0x01;   // in the hashed body
  boot("meter", "meter");
  s_gateway = true;
  s_fetches = 0;
  s_no_site_key = true;
  s_bundle = bad;
  s_bundle_len = s_signed_len;
  s_staged = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(10000);
  CHECK(s_fetches == 0 && s_fetch_done == NULL && s_restarts == 0);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NO_SITE_KEY);
  char want[160];
  (void)snprintf(want, sizeof want, "%.*s %s failed: no site key stored (hash mismatch)",
                 (int)(strchr(s_vec_goal, '@') - s_vec_goal), s_vec_goal, strchr(s_vec_goal, '@') + 1);
  CHECK(strstr(show(), want) != NULL);
  s_no_site_key = false;
  s_staged = false;
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 1);
  s_gateway = false;
  free(bad);
}

// The same before any gateway is heard: NO_SITE_KEY, not NET, since a
// gateway heard later would not make the signed form installable.
static void a_staged_bundle_that_fails_with_no_site_key_and_no_gateway_fails_as_no_site_key(void)
{
  uint8_t *bad = malloc(s_signed_len);
  CHECK(bad != NULL);
  memcpy(bad, s_signed, s_signed_len);
  bad[s_signed_len / 2] ^= 0x01;   // in the hashed body
  boot("meter", "meter");
  s_gateway = false;
  s_fetches = 0;
  s_no_site_key = true;
  s_bundle = bad;
  s_bundle_len = s_signed_len;
  s_staged = true;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(10000);
  CHECK(s_fetches == 0 && s_fetch_done == NULL && s_restarts == 0);
  CHECK(s_app.sta == APP_STA_FAILED && s_app.err == APP_ERR_NO_SITE_KEY);
  CHECK(strstr(show(), "failed: no site key stored (hash mismatch)") != NULL);
  s_no_site_key = false;
  s_staged = false;
  free(bad);
}

static char *s_cli_argv[3];

static void cli_install(void)
{
  bundle_mgr_cli_install(3, s_cli_argv);
}

// `app install <app> <version>` on a node holding no site key says so at
// once, and downloads nothing.
static void app_install_with_no_site_key_downloads_nothing(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  s_no_site_key = true;
  char app[64], version[64];
  (void)snprintf(app, sizeof app, "%s", s_vec_goal);
  *strchr(app, '@') = '\0';
  (void)snprintf(version, sizeof version, "%s", strchr(s_vec_goal, '@') + 1);
  s_cli_argv[0] = "install";
  s_cli_argv[1] = app;
  s_cli_argv[2] = version;
  const char *out = capture(cli_install);
  CHECK(strstr(out, "no site key stored") != NULL && strstr(out, "downloading") == NULL);
  tick_for(1000);
  CHECK(s_fetches == 0 && s_fetch_done == NULL);
  s_no_site_key = false;
  s_gateway = false;
}

// A failure that says nothing about the form (here, the slot taken by
// another writer) ends the attempt, and the next asks for the same form: the
// transit file is not given up for the signed form.
static void a_slot_taken_does_not_give_up_the_transit_file(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_SLOT);
  run_events();
  CHECK(s_fetches == 1 && s_app.sta == APP_STA_DOWNLOADING);
  tick_for(6000);
  CHECK(fetched_as(1, ".fpz", FW_IMAGE_APP_Z));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 2);
  s_gateway = false;
}

// The slot refusing a transit file itself (no room beneath it for its
// bundle, a first block it does not take) says the form will not serve: the
// signed form is fetched at once, in the same attempt, and installed.
static void a_transit_file_the_slot_refuses_is_fetched_signed(void)
{
  boot("meter", "meter");
  int restarts = s_restarts;
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_REFUSED);
  run_events();
  CHECK(fetched_as(1, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > restarts && s_fetches == 2);
  s_gateway = false;
}

// A delta the slot refuses falls back the same way, through the transit
// file, which the slot refuses too, to the signed form.
static void a_delta_the_slot_refuses_is_fetched_signed(void)
{
  boot("meter", "meter");
  int restarts = s_restarts;
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.hash, sizeof s_app.hash, "0123456789abcdef");
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_REFUSED);
  run_events();
  CHECK(fetched_as(1, ".fpz", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_REFUSED);
  run_events();
  CHECK(fetched_as(2, ".sfpk", FW_IMAGE_APP));
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > restarts && s_fetches == 3);
  s_app.hash[0] = '\0';
  s_gateway = false;
}

// The same for a delta whose slot does not read back what arrived.
static void a_read_back_mismatch_does_not_give_up_the_delta(void)
{
  boot("meter", "meter");
  s_staged = false;
  s_gateway = true;
  s_fetches = 0;
  (void)snprintf(s_app.hash, sizeof s_app.hash, "0123456789abcdef");
  (void)snprintf(s_app.set, sizeof s_app.set, "%s", s_vec_goal);
  tick_for(1000);
  CHECK(fetched_as(0, ".0123456789abcdef.fpd", FW_IMAGE_APP_Z));
  fetch_ends(FW_FETCH_CRC);
  run_events();
  CHECK(s_fetches == 1 && s_app.sta == APP_STA_DOWNLOADING);
  tick_for(6000);
  CHECK(s_fetches == 2 && strcmp(s_fetch_name[1], s_fetch_name[0]) == 0);
  stage(s_signed, s_signed_len);
  tick_for(1000);
  CHECK(s_restarts > 0 && s_fetches == 2);
  s_app.hash[0] = '\0';
  s_gateway = false;
}

int main(int argc, char **argv)
{
  assert(argc == 2);   // shared/bundle/vectors
  s_signed = read_file(argv[1], "signed.fpk", &s_signed_len);
  s_unsigned = read_file(argv[1], "unsigned.fpk", &s_unsigned_len);
  s_wrong_key = read_file(argv[1], "wrong-key.fpk", &s_wrong_key_len);
  char hex[129] = {0};
  char path[512];
  (void)snprintf(path, sizeof path, "%s/site-key.hex", argv[1]);
  FILE *f = fopen(path, "r");
  assert(f != NULL && fread(hex, 1, 128, f) == 128);
  fclose(f);
  for (int i = 0; i < 64; i++) {
    unsigned b;
    assert(sscanf(hex + 2 * i, "%2x", &b) == 1);
    s_site_key[i] = (uint8_t)b;
  }
  bundle_info_t info;
  uint32_t h = bundle_header_len(s_signed);
  assert(bundle_parse(s_signed + BUNDLE_PREFIX_LEN, h, s_signed_len, &info) == BUNDLE_OK);
  (void)snprintf(s_vec_goal, sizeof s_vec_goal, "%s@%s", info.app, info.version);
  (void)snprintf(s_vec_name, sizeof s_vec_name, "%s-%s", info.app, info.version);
  s_store = mmap(NULL, sizeof *s_store, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(s_store != MAP_FAILED);
  static const test_t k_tests[] = {
      {"an unsigned bundle in transit is refused, then fetched signed",
       an_unsigned_bundle_in_transit_is_refused_then_fetched_signed, NULL},
      {"a bundle signed by another key ends at the signed form", a_bundle_signed_by_another_key_ends_at_the_signed_form,
       NULL},
      {"a signed bundle in transit installs", a_signed_bundle_in_transit_installs, NULL},
      {"a missing signed form ends the attempt", a_missing_signed_form_ends_the_attempt, NULL},
      {"a staged bundle that fails its check is fetched signed", a_staged_bundle_that_fails_its_check_is_fetched_signed,
       NULL},
      {"a refused transit file is not fetched again", a_refused_transit_file_is_not_fetched_again, NULL},
      {"a transit file that did not stage is not fetched again", a_transit_file_that_did_not_stage_is_not_fetched_again,
       NULL},
      {"a staged bundle that fails before a gateway is heard is fetched later",
       a_staged_bundle_that_fails_before_a_gateway_is_heard_is_fetched_later, NULL},
      {"a rebuilt bundle that does not read is named as the goal",
       a_rebuilt_bundle_that_does_not_read_is_named_as_the_goal, NULL},
      {"a node with no site key fails the goal without a download",
       a_node_with_no_site_key_fails_the_goal_without_a_download, NULL},
      {"a staged bundle that fails with no site key downloads nothing",
       a_staged_bundle_that_fails_with_no_site_key_downloads_nothing, NULL},
      {"a staged bundle that fails with no site key and no gateway fails as no site key",
       a_staged_bundle_that_fails_with_no_site_key_and_no_gateway_fails_as_no_site_key, NULL},
      {"app install with no site key downloads nothing", app_install_with_no_site_key_downloads_nothing, NULL},
      {"a slot taken does not give up the transit file", a_slot_taken_does_not_give_up_the_transit_file, NULL},
      {"a read-back mismatch does not give up the delta", a_read_back_mismatch_does_not_give_up_the_delta, NULL},
      {"a transit file the slot refuses is fetched signed", a_transit_file_the_slot_refuses_is_fetched_signed, NULL},
      {"a delta the slot refuses is fetched signed", a_delta_the_slot_refuses_is_fetched_signed, NULL},
  };
#else
int main(int argc, char **argv)
{
  assert(argc == 2);
  load_bundle(argv[1]);
  s_store = mmap(NULL, sizeof *s_store, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(s_store != MAP_FAILED);
  static const test_t k_tests[] = {
      {"a refusal in the VM is retried, not latched", a_refusal_in_the_vm_is_retried_not_latched, NULL},
      {"a trial failed after its mark is unmarked", a_trial_failed_after_its_mark_is_unmarked, NULL},
      {"a trial failed at boot is unmarked", NULL, a_trial_failed_at_boot_is_unmarked},
      {"a lasting refusal restarts once an hour", a_lasting_refusal_restarts_once_an_hour, NULL},
      {"a pass lost after its rename stays marked, then moves in", NULL, a_pass_lost_after_its_rename_stays_marked},
      {"a pass lost before its rename moves nothing in", NULL, a_pass_lost_before_its_rename_moves_nothing_in},
      {"a lost pass under a hold survives a reboot", NULL, a_lost_pass_under_a_hold_survives_a_reboot},
      {"a late VM on a lost pass moves nothing in", NULL, a_late_vm_on_a_lost_pass_moves_nothing_in},
      {"a pass ended after a reset adopts its pack", NULL, a_pass_ended_after_a_reset_adopts_its_pack},
      {"a pass moved before a reset keeps its records", NULL, a_pass_moved_before_a_reset_keeps_its_records},
      {"a pass the hold ran moves the trial's records in", a_pass_the_hold_ran_moves_the_trials_records_in, NULL},
      {"the VM moves a waiting pass in before an install", the_vm_moves_a_waiting_pass_in_before_an_install, NULL},
      {"the owner's upgrade stages nothing", the_owners_upgrade_stages_nothing, NULL},
      {"a refused mark keeps the pass", a_refused_mark_keeps_the_pass, NULL},
      {"a refused first mark fails the trial", a_refused_first_mark_fails_the_trial, NULL},
      {"a refused first mark with no copy passes", a_refused_first_mark_with_no_copy_passes, NULL},
      {"a pass with no stage record still waits", a_pass_with_no_stage_record_still_waits, NULL},
      {"a full store at the pass survives a reset", NULL, a_full_store_at_the_pass_survives_a_reset},
      {"a renamed pass outlives a failed trial record", NULL, a_renamed_pass_outlives_a_failed_trial_record},
      {"a rollback ends a held pass", a_rollback_ends_a_held_pass, NULL},
      {"an unmarked pass: a reset before its rename", NULL, an_unmarked_pass_cut_0_0},
      {"an unmarked pass: a reset after its rename", NULL, an_unmarked_pass_cut_1_0},
      {"an unmarked pass: a reset after its adopt", NULL, an_unmarked_pass_cut_2_0},
      {"an unmarked pass: a reset after its end", NULL, an_unmarked_pass_cut_3_0},
      {"an unmarked pass: a power cut before its rename", NULL, an_unmarked_pass_cut_0_1},
      {"an unmarked pass: a power cut after its rename", NULL, an_unmarked_pass_cut_1_1},
      {"an unmarked pass: a power cut after its adopt", NULL, an_unmarked_pass_cut_2_1},
      {"an unmarked pass: a power cut after its end", NULL, an_unmarked_pass_cut_3_1},
      {"a power cut before the install", NULL, a_power_cut_at_step_0},
      {"a power cut before the trial's record", NULL, a_power_cut_at_step_1},
      {"a power cut at the trial's start", NULL, a_power_cut_at_step_2},
      {"a power cut after the trial wrote", NULL, a_power_cut_at_step_3},
      {"a power cut in the quiet window", NULL, a_power_cut_at_step_4},
      {"a power cut after the mark", NULL, a_power_cut_at_step_5},
      {"a power cut after the rename", NULL, a_power_cut_at_step_6},
      {"a power cut after the move", NULL, a_power_cut_at_step_7},
      {"a power cut after the trial's end", NULL, a_power_cut_at_step_8},
      {"a low heap at the window's end fails the trial", a_low_heap_at_the_windows_end_fails_the_trial, NULL},
      {"a heap that recovers lets the trial pass", a_heap_that_recovers_lets_the_trial_pass, NULL},
      {"a trial with no record passes in its boot", a_trial_with_no_record_passes_in_its_boot, NULL},
      {"a trial with no record rolls back at a power cut", NULL, a_trial_with_no_record_rolls_back_at_a_power_cut},
      {"a trial with no record and no stage record loses nothing", a_trial_with_no_record_and_no_stage_record_loses_nothing, NULL},
      {"the owner is a pending move's pack", NULL, the_owner_is_a_pending_moves_pack},
      {"an install waits for a move that cannot finish", NULL, an_install_waits_for_a_move_that_cannot_finish},
      {"a hold of another pack over a pending move waits one retry", a_hold_of_another_pack_over_a_pending_move_waits_one_retry, NULL},
      {"a give-up whose delete fails leaves the app no records", NULL, a_give_up_whose_delete_fails_leaves_the_app_no_records},
      {"a pass purges the last pack's sets before its move commits", a_pass_purges_the_last_packs_sets_before_its_move_commits, NULL},
      {"a reset at each step of a pass resolves", a_reset_at_each_step_of_a_pass_resolves, NULL},
      {"a dev app with no pack keeps the installed pack", a_dev_app_with_no_pack_keeps_the_installed_pack, NULL},
      {"a goal in its install is not shown failed", a_goal_in_its_install_is_not_shown_failed, NULL},
      {"a goal fetches in transit, then signed, then whole", a_goal_fetches_in_transit_then_signed_then_whole, NULL},
      {"a goal that did not expand is fetched signed", a_goal_that_did_not_expand_is_fetched_signed, NULL},
      {"a fallback ends when the goal changes", a_fallback_ends_when_the_goal_changes, NULL},
      {"a goal fetches the delta first", a_goal_fetches_the_delta_first, NULL},
      {"a rebuilt bundle that fails its check is fetched signed", a_rebuilt_bundle_that_fails_its_check_is_fetched_signed, NULL},
      {"a signed form that fails its check ends the attempt", a_signed_form_that_fails_its_check_ends_the_attempt, NULL},
      {"a goal cut by resets with no application is installed again", NULL, a_goal_cut_by_resets_with_no_app},
      {"a goal cut by a reset with an application stays failed", NULL, a_goal_cut_by_a_reset_with_an_app},
      {"AppMain never waits for the VM task's lock", appmain_never_waits_for_the_vm_tasks_lock, NULL},
  };
#endif
  int failed = 0;
  for (size_t i = 0; i < sizeof k_tests / sizeof k_tests[0]; i++) {
    memset(s_store, 0, sizeof *s_store);
    int r = 1;
    for (int boot_no = 0; r == 1 && boot_no < 6; boot_no++) {
      r = run_boot(&k_tests[i], boot_no);
    }
    if (r != 0) {
      fprintf(stderr, "  FAILED: %s\n", k_tests[i].name);
      failed++;
    } else {
      fprintf(stderr, "  ok: %s\n", k_tests[i].name);
    }
  }
#if defined(NODESCALE_SECURE_BUILD)
  printf("test_bundle_mgr_secure: %zu cases, %d failed\n", sizeof k_tests / sizeof k_tests[0], failed);
#else
  printf("test_bundle_mgr: %zu cases, %d failed\n", sizeof k_tests / sizeof k_tests[0], failed);
#endif
  return failed != 0;
}
