// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The image slot's writers on the host: the application's area at the slot's
// top (firmware/node/app_area.c) and the slot's owner every download writes
// through (fw_slot.c: a core image by unicast, multicast or USB, a
// coprocessor image, a bundle), with NVM3, the kernel lock, the flash controller, the
// bootloader and the VM stubbed, and the slot mapped at its real address so
// the code's own reads of flash are real.
//
// It checks what a reset at any point would find (the record in NV while the
// rollback copy and a restore are written), that a download is admitted only
// below the area or the pages an install in progress spans, that a core
// download taking the application's place stops it before its pages are
// written, that nothing writes the image while it runs, that no writer begins
// while a core image is armed or committing, and, over random sequences of
// every writer, that a download is never let write a page the area holds and
// the record always keeps slot_plan.h's rules. A core delta (core_z.c) is
// checked by a dry run and committed into an LZMA GBL the SDK's decoder
// expands to the target core, and a reset or failure at any commit phase
// leaves nothing to install.

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sanitizer/common_interface_defs.h>
#include <sys/mman.h>

// The running core a core delta is rebuilt from: the case's own base.
#include <stdint.h>
static const uint8_t *s_core_image;
#define FW_SLOT_CORE_IMAGE s_core_image

// app_log's lines from the modules, counted as the log ring's records are.
#include "app_log.h"
static int s_info_lines;
#undef app_log_level
#define app_log_level(level, ...)            \
  do {                                       \
    (void)(level);                           \
    s_info_lines++;                          \
    if (getenv("DM_TEST_VERBOSE") != NULL) { \
      printf(__VA_ARGS__);                   \
    }                                        \
  } while (0)

// The modules themselves, so each case starts them from their power-on state.
#include "../../node/app_area.c"
#include "../../node/fw_slot.c"
#include "../../node/data_fetch.c"
#include "../../node/bundle_z.c"
#include "ota/lzma_enc.h"

static int s_failures;
static int s_checks;

#define CHECK(cond)                                                     \
  do {                                                                  \
    s_checks++;                                                         \
    if (!(cond)) {                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

#define PAGE   LAYOUT_PAGE_SIZE
#define P      (LAYOUT_SLOT_SIZE / LAYOUT_PAGE_SIZE)
#define TOP    (LAYOUT_SLOT_BASE + LAYOUT_SLOT_SIZE)
#define SLOT   ((uint8_t *)(uintptr_t)LAYOUT_SLOT_BASE)

// ------------------------------------------------------------- the stubs

static int s_lock_depth;

int32_t osKernelLock(void)
{
  if (s_lock_depth != 0) {
    s_failures++;   // never nested: the area's lock is taken whole
    printf("FAIL: the kernel lock nested\n");
  }
  s_lock_depth++;
  return 0;
}

int32_t osKernelRestoreLock(int32_t lock)
{
  (void)lock;
  s_lock_depth--;
  return 0;
}

nvm3_Handle_t *nvm3_defaultHandle;
static slot_area_t s_nv;
static bool s_nv_set;
static int s_nv_writes;

// fw_slot.c's staged record and its core delta's latch, the other keys.
static uint8_t s_staged_nv[32];
static size_t s_staged_len;
static bool s_staged_delete_fails;
static float s_fg_delta;
static bool s_core_delta_set;
static bool s_fg_delta_write_fails;

Ecode_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key, uint32_t *type, size_t *len)
{
  (void)h;
  *type = 0;
  if (key == NV_KEY_FW_STAGED_IMAGE && s_staged_len != 0) {
    *len = s_staged_len;
    return ECODE_NVM3_OK;
  }
  if (key == NV_KEY_CORE_DELTA && s_core_delta_set) {
    *len = sizeof s_fg_delta;
    return ECODE_NVM3_OK;
  }
  if (key != NV_KEY_APP_AREA || !s_nv_set) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  *len = sizeof s_nv;
  return ECODE_NVM3_OK;
}

static bool s_staged_unreadable;
Ecode_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
  (void)h;
  if (key == NV_KEY_FW_STAGED_IMAGE && s_staged_unreadable) {
    return 0xF0FFu;   // any error but "no such object"
  }
  if (key == NV_KEY_FW_STAGED_IMAGE && s_staged_len == len) {
    memcpy(value, s_staged_nv, len);
    return ECODE_NVM3_OK;
  }
  if (key == NV_KEY_CORE_DELTA && s_core_delta_set && len == sizeof s_fg_delta) {
    memcpy(value, &s_fg_delta, len);
    return ECODE_NVM3_OK;
  }
  if (key != NV_KEY_APP_AREA || !s_nv_set || len != sizeof s_nv) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  memcpy(value, &s_nv, len);
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len)
{
  (void)h;
  if (key == NV_KEY_FW_STAGED_IMAGE && len <= sizeof s_staged_nv) {
    memcpy(s_staged_nv, value, len);
    s_staged_len = len;
    return ECODE_NVM3_OK;
  }
  if (key == NV_KEY_CORE_DELTA && s_fg_delta_write_fails) {
    return ECODE_NVM3_ERR_STORAGE_FULL;
  }
  if (key == NV_KEY_CORE_DELTA && len == sizeof s_fg_delta) {
    memcpy(&s_fg_delta, value, len);
    s_core_delta_set = true;
    return ECODE_NVM3_OK;
  }
  CHECK(key == NV_KEY_APP_AREA && len == sizeof s_nv);
  CHECK(s_lock_depth == 0);   // NV is written outside the lock
  memcpy(&s_nv, value, sizeof s_nv);
  s_nv_set = true;
  s_nv_writes++;
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
  (void)h;
  if (key == NV_KEY_FW_STAGED_IMAGE) {
    if (s_staged_delete_fails) {
      return ECODE_NVM3_ERR_STORAGE_FULL;
    }
    s_staged_len = 0;
  }
  if (key == NV_KEY_CORE_DELTA) {
    s_core_delta_set = false;
  }
  return ECODE_NVM3_OK;
}

// The flash controller. A hook sees each first program of an operation: what
// a reset at that moment would find in NV.
static void (*s_on_prog)(uint32_t addr);
static bool s_flash_fail;

bool fs_layout_erase_page(uint32_t addr)
{
  CHECK(addr >= LAYOUT_SLOT_BASE && addr < TOP && (addr - LAYOUT_SLOT_BASE) % PAGE == 0);
  if (s_flash_fail) {
    return false;
  }
  memset((void *)(uintptr_t)addr, 0xFF, PAGE);
  return true;
}

bool fs_layout_prog_words(uint32_t addr, const void *data, uint32_t len)
{
  CHECK(addr >= LAYOUT_SLOT_BASE && addr + len <= TOP && addr % 4 == 0 && len % 4 == 0);
  const uint8_t *at = (const uint8_t *)(uintptr_t)addr;
  for (uint32_t i = 0; i < len; i++) {
    if (at[i] != 0xFF) {
      printf("FAIL: a program of unerased flash at 0x%08x\n", (unsigned)(addr + i));
      s_failures++;
      return false;
    }
  }
  if (s_on_prog != NULL) {
    void (*hook)(uint32_t) = s_on_prog;
    s_on_prog = NULL;
    hook(addr);
  }
  if (s_flash_fail) {
    return false;
  }
  memcpy((void *)(uintptr_t)addr, data, len);
  return true;
}

// What the slot's own content holds from page 0, as fw_slot.c keeps it: a
// staged image of @p pages pages (the bundle being installed).
static uint32_t s_low_pages;

static void set_low(uint32_t pages)
{
  s_low_pages = pages;
  s_staged.image_id = pages != 0 ? 1u : 0u;
  s_image_size = pages * PAGE;
}

// ------------------------------------------- the bootloader and the SDK

static uint8_t s_node_obj[sizeof(node_properties_t)];
node_properties_t *features_get_node(void)
{
  return (node_properties_t *)s_node_obj;
}

// app.hash: the running bundle's, which a delta must name as its base.
static uint8_t s_app_obj[sizeof(app_properties_t)];
app_properties_t *features_get_app(void)
{
  return (app_properties_t *)s_app_obj;
}

const ApplicationProperties_t sl_app_properties = { .app = { .productId = FW_PRODUCT_ID_MAIN } };

static uint32_t s_btl_capabilities;
void bootloader_getInfo(BootloaderInformation_t *info)
{
  memset(info, 0, sizeof *info);
  info->capabilities = s_btl_capabilities;
}

int32_t bootloader_init(void)
{
  return BOOTLOADER_OK;
}

// The bootloader's install: each call is one reboot into it.
static int s_reboots;

static int s_rebootings;   // the trial's port told of a reboot (fw_trial_port_rebooting())

void bootloader_rebootAndInstall(void)
{
  s_reboots++;
  CHECK(s_rebootings == s_reboots);   // told of each, before it
}

void fw_trial_port_rebooting(void)
{
  s_rebootings++;
}

int32_t bootloader_getStorageSlotInfo(uint32_t slotId, BootloaderStorageSlot_t *slot)
{
  (void)slotId;
  slot->address = LAYOUT_SLOT_BASE;
  slot->length = LAYOUT_SLOT_SIZE;
  return BOOTLOADER_OK;
}

int32_t bootloader_readStorage(uint32_t slotId, uint32_t offset, uint8_t *buffer, size_t length)
{
  (void)slotId;
  memcpy(buffer, SLOT + offset, length);
  return BOOTLOADER_OK;
}

// Every page a download erases or writes, for the cases to hold to the area.
static uint8_t s_dl_touched[P];
// Set to n, the n-th slot write or erase from then on fails.
static int s_btl_write_fail, s_btl_erase_fail;

int32_t bootloader_writeStorage(uint32_t slotId, uint32_t offset, uint8_t *buffer, size_t length)
{
  (void)slotId;
  if (s_btl_write_fail > 0 && --s_btl_write_fail == 0) {
    return -1;
  }
  CHECK(offset + length <= LAYOUT_SLOT_SIZE);
  for (size_t i = 0; i < length; i++) {
    CHECK(SLOT[offset + i] == 0xFF);
    s_dl_touched[(offset + i) / PAGE] = 1;
  }
  memcpy(SLOT + offset, buffer, length);
  return BOOTLOADER_OK;
}

// With s_erase_ticks, a slot page's erase costs that many more ticks (ms).
static uint64_t s_ticks;
static uint32_t s_erase_ticks;
int32_t bootloader_eraseRawStorage(uint32_t address, size_t length)
{
  s_ticks += s_erase_ticks;
  CHECK(address >= LAYOUT_SLOT_BASE && address + length <= TOP && length == PAGE);
  if (s_btl_erase_fail > 0 && --s_btl_erase_fail == 0) {
    return -1;
  }
  s_dl_touched[(address - LAYOUT_SLOT_BASE) / PAGE] = 1;
  memset((void *)(uintptr_t)address, 0xFF, length);
  return BOOTLOADER_OK;
}

int32_t bootloader_initVerifyImage(uint32_t slotId, void *context, size_t contextSize)
{
  (void)slotId;
  (void)context;
  (void)contextSize;
  return BOOTLOADER_OK;
}

int32_t bootloader_continueVerifyImage(void *context, void *metadataCallback)
{
  (void)context;
  (void)metadataCallback;
  return BOOTLOADER_ERROR_PARSE_SUCCESS;
}

static int32_t s_set_bootload = BOOTLOADER_OK;
static int s_bootload_sets;

int32_t bootloader_setImageToBootload(int32_t slotId)
{
  (void)slotId;
  s_bootload_sets++;
  return s_set_bootload;
}

static uint64_t s_now_ms;
uint64_t get_system_time_ms(void)
{
  return s_now_ms;
}

// With s_stop_phase, a check's slice ends at the first step of that phase, so
// a case can stop there (run_check()).
// With s_tick_cost, each reading of the clock is that many ticks (ms) after
// the last, so each step of a slice costs about that.
static check_phase_t s_stop_phase;
static uint32_t s_tick_cost = 1;
uint64_t sl_sleeptimer_get_tick_count64(void)
{
  if (s_stop_phase != CHECK_IDLE && s_check.phase == s_stop_phase) {
    s_ticks += 1000;
  }
  uint64_t t = s_ticks;
  s_ticks += s_tick_cost;
  return t;
}

uint32_t sl_sleeptimer_ms_to_tick(uint16_t time_ms)
{
  return time_ms;
}

uint32_t sl_sleeptimer_tick_to_ms(uint32_t tick)
{
  return tick;
}

// The RTOS's one-shot timers: a started one runs when the test fires it. With
// s_timer_refuse set, a start fails.
typedef struct {
  osTimerFunc_t fn;
  void *arg;
  bool pending;
} fake_timer_t;
static fake_timer_t s_timers[4];
static int s_ntimers;
static bool s_timer_refuse;

osTimerId_t osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument, const osTimerAttr_t *attr)
{
  (void)type;
  (void)attr;
  if (s_ntimers == (int)(sizeof s_timers / sizeof s_timers[0])) {
    return NULL;
  }
  s_timers[s_ntimers] = (fake_timer_t){ func, argument, false };
  return &s_timers[s_ntimers++];
}

osStatus_t osTimerStart(osTimerId_t timer, uint32_t ticks)
{
  (void)ticks;
  if (s_timer_refuse) {
    return osError;
  }
  ((fake_timer_t *)timer)->pending = true;
  return osOK;
}

uint32_t osKernelGetTickFreq(void)
{
  return 1000;
}

// Fires each timer pending now, once; one a callback starts waits for the next.
static void fire_timers(void)
{
  bool due[sizeof s_timers / sizeof s_timers[0]];
  for (int i = 0; i < s_ntimers; i++) {
    due[i] = s_timers[i].pending;
    s_timers[i].pending = false;
  }
  for (int i = 0; i < s_ntimers; i++) {
    if (due[i]) {
      s_timers[i].fn(s_timers[i].arg);
    }
  }
}

static bool timers_pending(void)
{
  for (int i = 0; i < s_ntimers; i++) {
    if (s_timers[i].pending) {
      return true;
    }
  }
  return false;
}

static void drain_timer(void)
{
  while (timers_pending()) {
    fire_timers();
  }
}

// The first poll past a commit's delay, which reboots a node that is committing.
static void poll_reboot(void)
{
  drain_timer();
  s_now_ms += COMMIT_DELAY_MS + 1u;
  fw_slot_poll();
  drain_timer();
}

// AppMain's queue: a post runs at once, or with s_queue_posts waits for
// run_posts(), and is refused while eight wait.
static bool s_queue_posts;
static struct {
  AppEventHandler_t func;
  void *arg;
} s_posts[8];
static int s_nposts;

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (!s_queue_posts) {
    func(arg);
    return true;
  }
  if (s_nposts == (int)(sizeof s_posts / sizeof s_posts[0])) {
    return false;
  }
  s_posts[s_nposts].func = func;
  s_posts[s_nposts].arg = arg;
  s_nposts++;
  return true;
}

// Runs what was queued, in order; what those post runs at once.
static void run_posts(void)
{
  int n = s_nposts;
  s_nposts = 0;
  s_queue_posts = false;
  for (int i = 0; i < n; i++) {
    s_posts[i].func(s_posts[i].arg);
  }
}

// A delayed post as the runtime makes one (runtime/app_rtos.c): a one-shot
// timer that posts when it fires, dropped when the timer does not start or
// the queue refuses the post. Nothing here uses it; a commit reboot made with
// it would be lost, and the_commit_reboot_is_never_lost fails.
static struct {
  AppEventHandler_t func;
  void *arg;
  osTimerId_t timer;
} s_later[2];

static void later_fire(void *arg)
{
  int i = (int)(intptr_t)arg;
  (void)post_event_handler(s_later[i].func, s_later[i].arg);
  s_later[i].func = NULL;
}

void post_event_handler_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  for (int i = 0; i < (int)(sizeof s_later / sizeof s_later[0]); i++) {
    if (s_later[i].func == NULL) {
      if (s_later[i].timer == NULL) {
        s_later[i].timer = osTimerNew(later_fire, osTimerOnce, (void *)(intptr_t)i, NULL);
      }
      s_later[i].func = func;
      s_later[i].arg = arg;
      if (osTimerStart(s_later[i].timer, delay_ms) != osOK) {
        s_later[i].func = NULL;
      }
      return;
    }
  }
}

static void noop(void *arg)
{
  (void)arg;
}

// Fills AppMain's queue, as a burst of events does.
static void fill_queue(void)
{
  s_queue_posts = true;
  while (post_event_handler(noop, NULL)) {
  }
}

uint32_t reset_mark_software(const char *reason)
{
  (void)reason;
  return 0;
}

bool reset_claim_reason(const char *reason)
{
  (void)reason;
  return false;
}

void reset_cause_str(char *buf, size_t size)
{
  snprintf(buf, size, "test");
}

void reset_prepare(const char *reason)
{
  (void)reason;
}

// The core's own trial after a commit (fw_trial_port.c); test_fw_trial.c covers it.
// With s_trial_unsaved, its record does not write.
static bool s_trial_unsaved;
static bool s_drop_owed;   // the trial still has a staged record to delete
bool fw_trial_port_drop_owed(void)
{
  return s_drop_owed;
}
static int s_trial_commits;

bool fw_trial_port_committing(float version)
{
  (void)version;
  s_trial_commits++;
  return !s_trial_unsaved;
}

static int s_lost;
static app_err_t s_lost_err;
static vm_status_t s_vm;
static int s_restarts;
static bool s_trial;

bool bundle_mgr_trial(void)
{
  return s_trial;
}

void bundle_mgr_lost(app_err_t err, const char *why, const char *app, const char *version)
{
  (void)why;
  (void)app;
  (void)version;
  s_lost++;
  s_lost_err = err;
}

void vm_restart(void)
{
  s_restarts++;
  s_vm.restart_pending = true;
}

void vm_status(vm_status_t *out)
{
  *out = s_vm;
}

static int s_log_records;   // the log ring's records, as many as were emitted

void core_log_emit(uint8_t level, const char *fmt, ...)
{
  (void)level;
  s_log_records++;
  if (getenv("DM_TEST_VERBOSE") != NULL) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
  }
}

// ----------------------------------------------------------- helpers

// A fresh node: erased slot, no record, as at a boot with none.
static void boot(bool keep_nv)
{
  if (!keep_nv) {
    memset(SLOT, 0xFF, LAYOUT_SLOT_SIZE);
    s_nv_set = false;
  }
  memset(&s_vm, 0, sizeof s_vm);
  s_flash_fail = false;
  // fw_slot.c at power-on.
  s_armed_version = 0.0f;
  s_committing = s_check_pending = s_leased = s_held = false;
  s_restore_again = s_restore_quiet = false;
  s_refused_ms = 0;
  s_reboot_ms = 0;
  memset(&s_staged, 0, sizeof s_staged);
  s_staged_since_boot = false;
  s_staged_delete_fails = false;
  memset(s_erased, 0, sizeof s_erased);
  memset(s_node_obj, 0, sizeof s_node_obj);
  s_staged_len = 0;
  s_set_bootload = BOOTLOADER_OK;
  set_low(0);
  memset(&s_area, 0, sizeof s_area);
  s_busy = s_running = s_released = false;
  s_take_at = s_low = s_reserve = 0;
  s_write_base = 0;
  s_image_size = 0;
  s_target = FW_IMAGE_MAIN;
  bundle_z_end();
  memset(&s_expand, 0, sizeof s_expand);
  // A check or a core delta's commit a reset cut, and the latch unread.
  core_z_end();
  memset(&s_check, 0, sizeof s_check);
  memset(&s_cd, 0, sizeof s_cd);
  s_cd_why = NULL;
  for (int i = 0; i < s_ntimers; i++) {
    s_timers[i].pending = false;   // a reset stops every timer
  }
  s_latch = 0.0f;
  s_latch_loaded = false;
  if (!keep_nv) {
    s_core_delta_set = false;
  }
  s_btl_write_fail = s_btl_erase_fail = 0;
  s_fg_delta_write_fails = false;
  s_btl_capabilities = 0;
  s_trial = false;
  app_area_init();
}

static bool area_eq(const slot_area_t *a, uint16_t image, uint16_t copy, uint16_t copy_top)
{
  return a->image == image && a->copy == copy && a->copy_top == copy_top;
}

static slot_area_t area(void)
{
  slot_area_t a;
  app_area_get(&a);
  return a;
}

// Install an image of @p pages pages whose every word is @p fill.
static app_area_result_t install(uint32_t pages, bool copy, uint8_t fill)
{
  app_area_result_t r = app_area_place(pages * PAGE, copy);
  if (r != APP_AREA_OK && r != APP_AREA_NO_COPY) {
    return r;
  }
  static uint8_t buf[PAGE];
  memset(buf, fill, sizeof buf);
  CHECK(app_area_erase(0, pages * PAGE));
  for (uint32_t p = 0; p < pages; p++) {
    CHECK(app_area_prog(p * PAGE, buf, PAGE));
  }
  app_area_done();
  return r;
}

static bool image_is(uint8_t fill)
{
  uint32_t addr;
  uint32_t len = app_area_segment(0, &addr);
  const uint8_t *at = (const uint8_t *)(uintptr_t)addr;
  for (uint32_t i = 0; i < len; i++) {
    if (at[i] != fill) {
      return false;
    }
  }
  return len != 0;
}

static bool copy_is(uint8_t fill)
{
  uint32_t addr;
  uint32_t len = app_area_segment(1, &addr);
  const uint8_t *at = (const uint8_t *)(uintptr_t)addr;
  for (uint32_t i = 0; i < len; i++) {
    if (at[i] != fill) {
      return false;
    }
  }
  return len != 0;
}

// --------------------------------------------------------------- the cases

static void first_install_and_reboot(void)
{
  boot(false);
  CHECK(area_eq(&(slot_area_t){ 0 }, area().image, area().copy, area().copy_top));
  CHECK(install(13, true, 0xA1) == APP_AREA_OK);
  CHECK(area_eq(&s_nv, 13, 0, 0));
  CHECK(image_is(0xA1));
  uint32_t addr;
  CHECK(app_area_segment(0, &addr) == 13 * PAGE && addr == TOP - 13 * PAGE);
  // A reboot reads the record back.
  boot(true);
  slot_area_t a = area();
  CHECK(area_eq(&a, 13, 0, 0));
  // A record that breaks the rules is no application.
  s_nv = (slot_area_t){ 13, 13, 5 };
  boot(true);
  a = area();
  CHECK(area_eq(&a, 0, 0, 0));
}

static slot_area_t s_seen;

static void see_nv(uint32_t addr)
{
  (void)addr;
  s_seen = s_nv;
}

static void copy_then_rollback(void)
{
  boot(false);
  install(13, false, 0xA1);
  // The copy: the record drops any old copy before its pages are written, and
  // names the new copy only once it is whole.
  s_on_prog = see_nv;
  CHECK(app_area_place(15 * PAGE, true) == APP_AREA_OK);
  CHECK(area_eq(&s_seen, 13, 0, 0));
  slot_area_t a = area();
  CHECK(area_eq(&a, 15, 13, 15));
  CHECK(copy_is(0xA1));
  uint32_t addr;
  CHECK(app_area_segment(1, &addr) == 13 * PAGE && addr == TOP - 28 * PAGE);
  static uint8_t buf[PAGE];
  memset(buf, 0xB2, sizeof buf);
  CHECK(app_area_erase(0, 15 * PAGE));
  for (uint32_t p = 0; p < 15; p++) {
    CHECK(app_area_prog(p * PAGE, buf, PAGE));
  }
  CHECK(!app_area_prog(15 * PAGE, buf, 4));   // past the image
  app_area_done();
  CHECK(!app_area_prog(0, buf, 4));           // not between place and done
  CHECK(image_is(0xB2) && copy_is(0xA1));

  // The rollback: while the top is written, a reset finds the copy still
  // named, and restores again.
  s_on_prog = see_nv;
  CHECK(app_area_restore() == APP_AREA_OK);
  CHECK(area_eq(&s_seen, 13, 13, 15));
  a = area();
  CHECK(area_eq(&a, 13, 0, 0));
  CHECK(image_is(0xA1));
  CHECK(app_area_restore() == APP_AREA_NO_ROOM);   // no copy: nothing to restore
}

static void running_image_is_never_written(void)
{
  boot(false);
  install(13, false, 0xA1);
  app_area_running(true);
  CHECK(app_area_place(13 * PAGE, true) == APP_AREA_BUSY);
  CHECK(app_area_restore() == APP_AREA_BUSY);
  CHECK(!app_area_erase(0, PAGE));
  app_area_drop_image();
  slot_area_t a = area();
  CHECK(a.image == 0);
  CHECK(SLOT[LAYOUT_SLOT_SIZE - 13 * PAGE] == 0xA1);   // its pages are left for the VM
  app_area_running(false);
}

static void downloads_below_the_area(void)
{
  boot(false);
  install(13, false, 0xA1);
  install(13, true, 0xB2);   // copy of 13 below: the area is 26 pages
  slot_area_t a = area();
  CHECK(slot_area_pages(&a) == 26);

  // A bundle fits below: never its pages.
  CHECK(app_area_admit(12, false, false) == SLOT_DL_FITS);
  CHECK(app_area_download_writable(P - 27));
  CHECK(!app_area_download_writable(P - 26));
  CHECK(!app_area_download_writable(P - 1));

  // A release core needs the copy's pages: the copy goes at once, in NV too.
  CHECK(app_area_admit(65, true, false) == SLOT_DL_DROPS_COPY);
  a = area();
  CHECK(area_eq(&a, 13, 0, 0) && area_eq(&s_nv, 13, 0, 0));
  CHECK(app_area_download_writable(P - 14));
  CHECK(!app_area_download_writable(P - 13));
  CHECK(s_lost == 0 && s_restarts == 0);

  // A coprocessor image or a bundle never takes the application.
  CHECK(app_area_admit(70, false, false) == SLOT_DL_REFUSED);
  // An armed core image refuses every writer.
  CHECK(app_area_admit(1, true, true) == SLOT_DL_REFUSED);
}

static void a_core_download_takes_the_application(void)
{
  boot(false);
  install(13, false, 0xA1);
  app_area_running(true);
  s_lost = s_restarts = 0;
  CHECK(app_area_admit(69, true, false) == SLOT_DL_TAKES_APP);
  // The application runs on while the download is far from its pages.
  for (uint32_t p = 0; p + 2 < P - 13; p++) {
    CHECK(app_area_download_writable(p));
  }
  CHECK(s_restarts == 0 && area().image == 13);
  // Two pages before them it is given up: dropped from the record, reported,
  // and the VM restarted without it.
  CHECK(app_area_download_writable(P - 15));
  CHECK(s_restarts == 1 && s_lost == 1 && s_lost_err == APP_ERR_SLOT_TAKEN);
  CHECK(area().image == 0 && s_nv.image == 0);
  // Its pages are not written until the VM has started again without it.
  CHECK(app_area_download_writable(P - 14));
  CHECK(!app_area_download_writable(P - 13));
  // No other download starts (and ends this one's claim) while it may run.
  CHECK(app_area_admit(12, false, false) == SLOT_DL_REFUSED);
  s_vm.restart_pending = false;
  CHECK(!app_area_download_writable(P - 13));   // _boot.py has not yet said it runs nothing
  CHECK(app_area_admit(12, false, false) == SLOT_DL_REFUSED);
  app_area_running(false);
  CHECK(app_area_download_writable(P - 13) && app_area_download_writable(P - 1));
  CHECK(s_restarts == 1);
  // Nothing installs over the download's claim until another download ends it.
  CHECK(app_area_place(PAGE, false) == APP_AREA_BUSY);
  CHECK(app_area_admit(12, false, false) == SLOT_DL_FITS);
  CHECK(install(13, false, 0xC3) == APP_AREA_OK);
}

// A download that starts while an install writes: admitted only below every
// page the install spans, the copy and the new image included.
static void a_download_during_an_install(void)
{
  boot(false);
  install(13, false, 0xA1);
  set_low(12);   // the bundle being installed
  CHECK(app_area_place(20 * PAGE, true) == APP_AREA_OK);   // copy at [P-33, P-20)
  CHECK(app_area_admit(P - 33, false, false) == SLOT_DL_FITS);
  CHECK(app_area_download_writable(P - 34));
  CHECK(!app_area_download_writable(P - 33));
  CHECK(app_area_admit(P - 32, true, false) == SLOT_DL_REFUSED);   // neither part can go now
  app_area_done();
  // The staged bundle's pages (low) are never the copy's.
  boot(false);
  install(13, false, 0xA1);
  set_low(60);
  // No room to keep the running image as the copy: refused, nothing written,
  // and fits() says so first.
  CHECK(app_area_fits(13 * PAGE, true) == APP_AREA_NO_COPY_ROOM);
  CHECK(app_area_place(13 * PAGE, true) == APP_AREA_NO_COPY_ROOM);
  slot_area_t a = area();
  CHECK(area_eq(&a, 13, 0, 0));
  CHECK(app_area_fits(13 * PAGE, false) == APP_AREA_OK);
  set_low(70);
  CHECK(app_area_place(13 * PAGE, true) == APP_AREA_NO_ROOM);
  a = area();
  CHECK(area_eq(&a, 13, 0, 0));
}

// Inside the copy's write, the moment a reset or a download on AppMain could
// cut in: the old copy is out of the record before its pages are reused, and
// a download is let write none of the pages the install will hold.
static int s_probe_writable;
static slot_dl_t s_probe_admit;

static void probe(uint32_t addr)
{
  (void)addr;
  s_seen = s_nv;
  s_probe_writable = 0;
  for (uint32_t pg = P - 33; pg < P; pg++) {
    s_probe_writable += app_area_download_writable(pg);
  }
  s_probe_admit = app_area_admit(P - 32, false, false);
}

static void inside_the_copy(void)
{
  boot(false);
  install(13, false, 0xA1);
  install(13, true, 0xB2);   // A copied: {13, 13, 13}, the copy at [P-26, P-13)
  s_on_prog = probe;
  CHECK(app_area_place(20 * PAGE, true) == APP_AREA_OK);   // B copied to [P-33, P-20)
  CHECK(s_seen.copy == 0);                    // A's copy left the record first
  CHECK(s_probe_writable == 0);
  CHECK(s_probe_admit == SLOT_DL_REFUSED);
  slot_area_t a = area();
  CHECK(area_eq(&a, 20, 13, 20) && copy_is(0xB2));
  app_area_done();
  // A rollback copies B back to the top: a download stays below the copy too.
  s_on_prog = probe;
  CHECK(app_area_restore() == APP_AREA_OK);
  CHECK(area_eq(&s_seen, 13, 13, 20));        // the copy in the record until it lands
  CHECK(s_probe_writable == 0);
  CHECK(s_probe_admit == SLOT_DL_REFUSED);
  CHECK(image_is(0xB2));
  app_area_done();
}

static void a_flash_error_names_no_copy(void)
{
  boot(false);
  install(13, false, 0xA1);
  s_flash_fail = true;
  CHECK(app_area_place(13 * PAGE, true) == APP_AREA_FAILED);
  s_flash_fail = false;
  slot_area_t a = area();
  CHECK(a.copy == 0 && s_nv.copy == 0);
  CHECK(app_area_place(13 * PAGE, true) == APP_AREA_OK);   // not left busy
  app_area_done();
}

// ---------------------------------------------- fw_slot.c, every download

// A download through fw_slot.c of @p pages pages for @p target: begin, then
// every byte written in order, as a unicast fetch writes. Returns the pages
// written, stopping at the first refusal. A core image starts with a GBL
// header and an application tag carrying this board's product ID.
static uint32_t download(fw_image_target_t target, uint32_t pages, bool held)
{
  uint32_t size = pages * PAGE;
  if (!(held ? fw_slot_begin_held(target, size) : fw_slot_begin(target, size))) {
    return 0;
  }
  static uint8_t page[PAGE];
  for (uint32_t pg = 0; pg < pages; pg++) {
    memset(page, (int)(0x10 + pg), sizeof page);
    if (pg == 0) {
      const uint32_t head[] = { GBL_TAG_HEADER, 8, 0, 0, GBL_TAG_APPLICATION, sizeof(ApplicationData_t) };
      memcpy(page, head, sizeof head);
      ApplicationData_t app = { 0 };
      memcpy(app.productId, sl_app_properties.app.productId, sizeof app.productId);
      memcpy(page + sizeof head, &app, sizeof app);
    }
    if (!fw_slot_write_at(pg * PAGE, page, PAGE)) {
      return pg;
    }
  }
  return pages;
}

// Check what is in the slot and, for a core image, arm it.
static fw_slot_check_result_t s_checked;

static void on_checked(fw_slot_check_result_t r)
{
  s_checked = r;
}

static bool check(fw_image_target_t target, float version, uint32_t pages)
{
  uint32_t size = pages * PAGE;
  s_checked = FW_SLOT_CHECK_CRC_MISMATCH;
  if (!fw_slot_check_start(target, version, size, crc32_update(0, SLOT, size), on_checked)) {
    return false;
  }
  drain_timer();
  return s_checked == FW_SLOT_CHECK_ARMED;
}

// ------------------------------------------------- data_fetch.c's fetch
//
// fw_fetch.c stood in for: what it does with the slot (begin, write, the
// CRC check), at once, with a file the test sets; or a transfer that fails.

static uint8_t s_file[60 * PAGE];
static uint32_t s_file_len;
static bool s_net_fails;
static bool s_fetching;
static int s_fetches;
static uint32_t s_fetch_size, s_fetch_crc;
static bool s_ota_busy, s_goal_pending, s_no_gateway;

static void fetched(fw_slot_check_result_t result)
{
  s_checked = result;
}

static void do_fetch(fw_image_target_t target, float version, fw_fetch_done_fn done);

// With s_fetch_hold the fetch stays under way until finish_fetch() or
// fw_fetch_abort().
static bool s_fetch_hold;
static int s_aborts;
static fw_image_target_t s_held_target;
static fw_fetch_done_fn s_held_done;

bool fw_fetch_start_file(fw_image_target_t target, const char *name, float version, const net_addr_t *gateway,
                         fw_fetch_done_fn done)
{
  (void)name;
  (void)gateway;
  if (s_fetching) {
    return false;
  }
  s_fetches++;
  if (s_fetch_hold) {
    s_fetching = true;
    s_held_target = target;
    s_held_done = done;
    return true;
  }
  do_fetch(target, version, done);
  return true;
}

static void finish_fetch(void)
{
  s_fetching = s_fetch_hold = false;
  do_fetch(s_held_target, 0.0f, s_held_done);
}

static void do_fetch(fw_image_target_t target, float version, fw_fetch_done_fn done)
{
  fw_fetch_result_t r = FW_FETCH_OK;
  uint32_t crc = crc32_update(0, s_file, s_file_len);
  if (s_net_fails) {
    r = FW_FETCH_NET;
  } else if (!fw_slot_begin(target, s_file_len)) {
    r = fw_slot_refused_image() ? FW_FETCH_REFUSED : FW_FETCH_SLOT;
  } else {
    for (uint32_t at = 0; at < s_file_len && r == FW_FETCH_OK; at += 1024) {
      uint8_t buf[1024];
      uint32_t n = s_file_len - at < 1024 ? s_file_len - at : 1024;
      memcpy(buf, s_file + at, n);
      uint32_t w = (n + 3u) & ~3u;
      memset(buf + n, 0xFF, w - n);
      if (!fw_slot_write_at(at, buf, w)) {
        r = fw_slot_refused_image() ? FW_FETCH_REFUSED : FW_FETCH_SLOT;
      }
    }
    if (r == FW_FETCH_OK) {
      s_checked = FW_SLOT_CHECK_CRC_MISMATCH;
      if (!fw_slot_check_start(target, version, s_file_len, crc, fetched)) {
        r = FW_FETCH_SLOT;
      } else {
        drain_timer();
        r = s_checked == FW_SLOT_CHECK_ARMED ? FW_FETCH_OK : FW_FETCH_CRC;
      }
    }
  }
  s_fetch_size = s_file_len;
  s_fetch_crc = crc;
  done(r);
}

bool fw_fetch_active(void) { return s_fetching; }
fw_image_target_t fw_fetch_target(void) { return FW_IMAGE_DATA; }

void fw_fetch_abort(void)
{
  if (s_fetching) {
    s_fetching = s_fetch_hold = false;
    s_aborts++;
    s_held_done(FW_FETCH_NET);
  }
}
uint32_t fw_fetch_size(void) { return s_fetch_size; }
uint32_t fw_fetch_crc(void) { return s_fetch_crc; }
int32_t fw_fetch_data_pct(void) { return 50; }

const char *fw_fetch_result_name(fw_fetch_result_t result)
{
  return result == FW_FETCH_NET       ? "transfer"
         : result == FW_FETCH_CRC     ? "CRC"
         : result == FW_FETCH_REFUSED ? "refused by the slot"
                                      : "other";
}

// As ota_mgr.c composes them: busy is the USB session's hold or an update.
bool ota_mgr_updating(void) { return s_ota_busy; }
bool ota_mgr_busy(void) { return fw_slot_held() || ota_mgr_updating(); }
bool bundle_mgr_goal_pending(void) { return s_goal_pending; }

// With s_reenter, the VM task releases and asks for another file while
// AppMain looks for the gateway (and finds none).
static bool s_reenter;

bool net_core_gateway(net_addr_t *out)
{
  memset(out, 0, sizeof *out);
  if (s_reenter) {
    s_reenter = false;
    s_queue_posts = true;
    data_fetch_release();
    CHECK(data_fetch_start("b.bin"));
    return false;
  }
  return !s_no_gateway;
}

static void a_file_of(uint32_t len, uint8_t seed)
{
  s_file_len = len;
  for (uint32_t i = 0; i < len; i++) {
    s_file[i] = (uint8_t)(seed + i * 7u);
  }
}

static data_fetch_state_t fetch_state(const char *why)
{
  data_fetch_status_t st;
  data_fetch_status(&st);
  if (why != NULL && strstr(st.why, why) == NULL) {
    printf("  why: \"%s\", wanted \"%s\"\n", st.why, why);
    return (data_fetch_state_t)-1;
  }
  return st.state;
}

static void fetch_reset(void)
{
  data_fetch_release();
  s_net_fails = s_ota_busy = s_goal_pending = s_no_gateway = false;
  s_reenter = s_fetch_hold = s_queue_posts = false;
  s_fetches = s_aborts = s_nposts = 0;
}

// Another chip's firmware image, 55 KB, into the slot and read back whole.
static void a_data_file_is_fetched_and_read(void)
{
  boot(false);
  fetch_reset();
  install(13, false, 0xA1);
  a_file_of(55 * 1024 + 2, 3);    // not a whole word
  CHECK(data_fetch_start("board-v1_2.bin"));
  CHECK(fetch_state(NULL) == DATA_FETCH_READY);
  data_fetch_status_t st;
  data_fetch_status(&st);
  CHECK(st.size == s_file_len && st.crc == crc32_update(0, s_file, s_file_len));
  static uint8_t back[60 * PAGE];
  for (uint32_t at = 0; at < s_file_len; at += 960) {
    uint32_t n = s_file_len - at < 960 ? s_file_len - at : 960;
    CHECK(data_fetch_read(at, back + at, n));
  }
  CHECK(memcmp(back, s_file, s_file_len) == 0);
  CHECK(!data_fetch_read(s_file_len - 1, back, 2));   // past its end
  // Never staged, so nothing holds the slot against what outranks it.
  CHECK(s_staged.image_id == 0 && fw_slot_low_pages() == 0);
  // Bad names never start.
  CHECK(!data_fetch_start("") && !data_fetch_start("a/b.bin"));
  data_fetch_release();
  CHECK(fetch_state(NULL) == DATA_FETCH_IDLE && !data_fetch_read(0, back, 1));
}

// The lowest writer: not while a firmware or bundle goal is under way or
// waiting, nor over anything staged or armed; and the slot itself refuses it
// over a staged image, and where it would need the rollback copy's pages.
static void a_data_file_waits_for_everything_else(void)
{
  boot(false);
  fetch_reset();
  a_file_of(7 * PAGE, 9);
  s_ota_busy = true;
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("firmware") == DATA_FETCH_FAILED && s_fetches == 0);
  s_ota_busy = false;
  s_goal_pending = true;
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("bundle") == DATA_FETCH_FAILED && s_fetches == 0);
  s_goal_pending = false;
  s_no_gateway = true;
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("gateway") == DATA_FETCH_FAILED && s_fetches == 0);
  s_no_gateway = false;

  // A bundle staged by a campaign, a coprocessor image staged, a core image
  // armed.
  CHECK(download(FW_IMAGE_APP, 3, false) == 3);
  CHECK(check(FW_IMAGE_APP, 0.0f, 3));
  fw_slot_stage_record(FW_IMAGE_APP, 0.0f, 7, 3 * PAGE);
  CHECK(!fw_slot_begin(FW_IMAGE_DATA, PAGE));
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("staged") == DATA_FETCH_FAILED);
  CHECK(s_staged.image_id == 7);
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  CHECK(!fw_slot_begin(FW_IMAGE_DATA, PAGE));
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("staged") == DATA_FETCH_FAILED);
  CHECK(fw_slot_armed_version() == 2.5f);

  // An application and its copy: a file that would need the copy's pages
  // is refused, and the area stays as it was.
  boot(false);
  fetch_reset();
  install(13, false, 0xA1);
  CHECK(install(13, true, 0xB2) == APP_AREA_OK);
  a_file_of((P - 26 + 1) * PAGE, 5);
  CHECK(data_fetch_start("big.bin") && fetch_state("refused by the slot") == DATA_FETCH_FAILED);
  slot_area_t a = area();
  CHECK(area_eq(&a, 13, 13, 13));
  a_file_of((P - 26) * PAGE, 5);
  CHECK(data_fetch_start("big.bin") && fetch_state(NULL) == DATA_FETCH_READY);
  a = area();
  CHECK(area_eq(&a, 13, 13, 13));
  fetch_reset();
}

// Any other download displaces it: a read then fails, and says why. A
// failed fetch is tried again by asking again.
static void a_data_file_gives_way_and_is_fetched_again(void)
{
  boot(false);
  fetch_reset();
  a_file_of(7 * PAGE, 1);
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state(NULL) == DATA_FETCH_READY);
  uint8_t b[16];
  CHECK(data_fetch_read(0, b, sizeof b));
  CHECK(download(FW_IMAGE_APP, 2, false) == 2);      // a bundle's download begins
  CHECK(!data_fetch_read(0, b, sizeof b));
  CHECK(fetch_state("taken") == DATA_FETCH_FAILED);

  boot(false);
  fetch_reset();
  s_net_fails = true;
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("transfer") == DATA_FETCH_FAILED);
  s_net_fails = false;
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state(NULL) == DATA_FETCH_READY && s_fetches == 2);
  CHECK(data_fetch_read(0, b, sizeof b) && memcmp(b, s_file, sizeof b) == 0);
  fetch_reset();
}

// A release() and a new start() land between AppMain's steps: the old
// request's outcome never lands on the new one, and the release's abort never
// stops the new one's fetch.
static void a_new_request_never_takes_an_old_outcome(void)
{
  boot(false);
  fetch_reset();
  a_file_of(7 * PAGE, 4);
  // AppMain refuses A (no gateway) after B was asked for: B is fetched.
  s_reenter = true;
  CHECK(data_fetch_start("a.bin"));
  CHECK(fetch_state(NULL) == DATA_FETCH_FETCHING);
  run_posts();
  CHECK(fetch_state(NULL) == DATA_FETCH_READY && s_fetches == 1);

  // start(A), release(), start(B) all queued: A's handler fetches B, and the
  // abort queued behind it leaves B's fetch running.
  fetch_reset();
  s_queue_posts = s_fetch_hold = true;
  CHECK(data_fetch_start("a.bin"));
  data_fetch_release();
  CHECK(data_fetch_start("b.bin"));
  run_posts();
  CHECK(s_fetches == 1 && s_aborts == 0 && fw_fetch_active());
  finish_fetch();
  CHECK(fetch_state(NULL) == DATA_FETCH_READY);

  // A fetch released while it runs is stopped.
  fetch_reset();
  s_fetch_hold = true;
  CHECK(data_fetch_start("a.bin") && fw_fetch_active());
  data_fetch_release();
  CHECK(s_aborts == 1 && !fw_fetch_active() && fetch_state(NULL) == DATA_FETCH_IDLE);
  fetch_reset();
}

// Before the boot restore has checked the staged record, the record alone
// keeps a data file off the slot, and the record stays.
static void a_staged_record_not_yet_restored_refuses_a_data_file(void)
{
  boot(false);
  fetch_reset();
  a_file_of(PAGE, 2);
  CHECK(download(FW_IMAGE_APP, 3, false) == 3);
  CHECK(check(FW_IMAGE_APP, 0.0f, 3));
  fw_slot_stage_record(FW_IMAGE_APP, 0.0f, 7, 3 * PAGE);
  memset(&s_staged, 0, sizeof s_staged);   // as at power-on, the record unread
  CHECK(s_staged_len != 0);
  CHECK(!fw_slot_begin(FW_IMAGE_DATA, PAGE));
  CHECK(data_fetch_start("board-v1_2.bin") && fetch_state("staged") == DATA_FETCH_FAILED);
  CHECK(s_staged_len != 0);
  fetch_reset();
}

// A data file the USB session wrote (the port's usb_dfu.c): written and checked under
// the hold, then taken as READY under its name, read back as a fetched one
// is, and displaced the same way. A fetch asked for, even one still queued,
// keeps the session from beginning (data_fetch_fetching()); one asked for
// during the session fails at once rather than land after it.
static void a_data_file_over_usb_is_read_as_fetched(void)
{
  boot(false);
  fetch_reset();
  s_queue_posts = true;
  CHECK(data_fetch_start("old.bin") && data_fetch_fetching());
  data_fetch_release();
  run_posts();
  CHECK(!data_fetch_fetching() && s_fetches == 0);
  fw_slot_hold(true);
  CHECK(data_fetch_start("during.bin") && fetch_state("USB update session") == DATA_FETCH_FAILED);
  CHECK(s_fetches == 0);
  CHECK(download(FW_IMAGE_DATA, 7, true) == 7);
  CHECK(check(FW_IMAGE_DATA, 0.0f, 7));
  data_fetch_adopt("board-image-v0_5.bin", 7 * PAGE, crc32_update(0, SLOT, 7 * PAGE));
  fw_slot_hold(false);
  data_fetch_status_t st;
  data_fetch_status(&st);
  CHECK(st.state == DATA_FETCH_READY && strcmp(st.name, "board-image-v0_5.bin") == 0);
  CHECK(st.size == 7 * PAGE && st.crc == crc32_update(0, SLOT, 7 * PAGE));
  uint8_t b[16];
  CHECK(data_fetch_read(PAGE, b, sizeof b) && memcmp(b, SLOT + PAGE, sizeof b) == 0);
  CHECK(s_staged.image_id == 0 && fw_slot_low_pages() == 0);   // never staged
  CHECK(download(FW_IMAGE_APP, 2, false) == 2);
  CHECK(!data_fetch_read(0, b, sizeof b) && fetch_state("taken") == DATA_FETCH_FAILED);
  fetch_reset();
}

// The USB session asks data_fetch_usb_refusal() with the slot already held
// (usb_dfu.c's op_init): its own hold never refuses it, but a fetch asked for, an update under way or waiting, a
// bundle goal or anything staged still does, and the slot refuses it while a
// fetch holds it.
static void a_usb_data_file_is_refused_only_by_others(void)
{
  boot(false);
  fetch_reset();
  fw_slot_hold(true);
  CHECK(data_fetch_usb_refusal() == NULL);
  CHECK(fw_slot_begin_held(FW_IMAGE_DATA, 7 * PAGE));
  fw_slot_hold(false);

  boot(false);
  fetch_reset();
  fw_slot_hold(true);
  s_ota_busy = true;
  const char *why = data_fetch_usb_refusal();
  CHECK(why != NULL && strstr(why, "firmware") != NULL);
  s_ota_busy = false;
  s_goal_pending = true;
  why = data_fetch_usb_refusal();
  CHECK(why != NULL && strstr(why, "bundle") != NULL);
  s_goal_pending = false;
  fw_slot_hold(false);

  // A fetch asked for, still queued for AppMain.
  s_queue_posts = true;
  CHECK(data_fetch_start("a.bin") && data_fetch_fetching());
  fw_slot_hold(true);
  why = data_fetch_usb_refusal();
  CHECK(why != NULL && strstr(why, "fetched") != NULL);
  fw_slot_hold(false);
  data_fetch_release();
  run_posts();
  s_queue_posts = false;

  // A fetch running, holding the slot as a download (fw_fetch_active()).
  fetch_reset();
  a_file_of(7 * PAGE, 3);
  s_fetch_hold = true;
  CHECK(data_fetch_start("b.bin") && fw_fetch_active());
  fw_slot_hold(true);
  CHECK(data_fetch_usb_refusal() != NULL);
  fw_slot_hold(false);
  fetch_reset();

  // A bundle staged.
  boot(false);
  fetch_reset();
  CHECK(download(FW_IMAGE_APP, 3, false) == 3);
  CHECK(check(FW_IMAGE_APP, 0.0f, 3));
  fw_slot_stage_record(FW_IMAGE_APP, 0.0f, 7, 3 * PAGE);
  fw_slot_hold(true);
  why = data_fetch_usb_refusal();
  CHECK(why != NULL && strstr(why, "staged") != NULL);
  fw_slot_hold(false);
  boot(false);
  fetch_reset();
}

// During a bundle's trial, a download may neither drop the copy it may
// return to nor take the image: only one that fits below both starts.
static void a_trial_keeps_the_copy(void)
{
  boot(false);
  install(13, false, 0xA1);
  CHECK(install(13, true, 0xB2) == APP_AREA_OK);   // the copy below the image
  s_trial = true;
  CHECK(app_area_admit(P - 26, false, false) == SLOT_DL_FITS);
  CHECK(app_area_admit(P - 25, false, false) == SLOT_DL_REFUSED);
  CHECK(app_area_admit(P - 13, true, false) == SLOT_DL_REFUSED);
  slot_area_t a = area();
  CHECK(area_eq(&a, 13, 13, 13));
  s_trial = false;
  CHECK(app_area_admit(P - 25, false, false) == SLOT_DL_DROPS_COPY);
}

static void armed_refuses_every_writer(void)
{
  boot(false);
  CHECK(download(FW_IMAGE_MAIN, 65, false) == 65);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  CHECK(fw_slot_armed_version() == 2.5f);
  CHECK(fw_slot_low_pages() == 65);
  // Every writer, the main SoC's own next image included, and the USB session.
  CHECK(!fw_slot_begin(FW_IMAGE_MAIN, PAGE) && !fw_slot_refused_image());
  CHECK(!fw_slot_begin(FW_IMAGE_COPROC, PAGE));
  CHECK(!fw_slot_begin(FW_IMAGE_APP_Z, PAGE) && !fw_slot_refused_image());
  CHECK(!fw_slot_begin(FW_IMAGE_APP, PAGE));
  fw_slot_hold(true);
  CHECK(!fw_slot_begin_held(FW_IMAGE_MAIN, PAGE));
  fw_slot_hold(false);
  CHECK(fw_slot_armed_version() == 2.5f);
  // A goal that still names it, or none, keeps it armed.
  fw_slot_disarm_for(2.5f);
  fw_slot_disarm_for(0.0f);
  CHECK(fw_slot_armed_version() == 2.5f);
  // A new goal disarms it, and the slot takes writers again.
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, 1, 65 * PAGE);
  fw_slot_disarm_for(2.6f);
  CHECK(fw_slot_armed_version() == 0.0f && s_staged_len == 0);
  CHECK(download(FW_IMAGE_APP, 2, false) == 2);
  // A multicast enrollment (a negative goal) names its version the same way.
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_slot_disarm_for(-2.5f);
  CHECK(fw_slot_armed_version() == 2.5f);
  fw_slot_disarm_for(-2.6f);
  CHECK(fw_slot_armed_version() == 0.0f);
}

static void queued_nothing(void *arg)
{
  (void)arg;
}

// A commit the queue cannot take leaves the image armed, as it was, and the
// next commit tries again.
static void a_refused_commit_post_keeps_the_arm(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_ota_state_t before = *self_props().sta;
  CHECK(before == FW_OTA_ARMED);
  s_queue_posts = true;
  while (post_event_handler(queued_nothing, NULL)) {
  }
  CHECK(!fw_slot_commit_if_armed(2.5f));
  CHECK(fw_slot_armed_version() == 2.5f);
  CHECK(*self_props().sta == before && !s_committing);
  run_posts();
  CHECK(fw_slot_commit_if_armed(2.5f));
  CHECK(fw_slot_armed_version() == 0.0f && *self_props().sta == FW_OTA_COMMITTING);
}

// A refused commit for a version that matches the armed one only within
// fw_version_eq's tolerance leaves the armed version as it was, not the
// commit's.
static void a_refused_commit_keeps_the_armed_version(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  s_queue_posts = true;
  while (post_event_handler(queued_nothing, NULL)) {
  }
  CHECK(!fw_slot_commit_if_armed(2.54f));
  CHECK(fw_slot_armed_version() == 2.5f);
  CHECK(*self_props().sta == FW_OTA_ARMED && !s_committing);
  run_posts();
}

static void committing_refuses_every_writer(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  int reboots = s_reboots;
  CHECK(fw_slot_commit_if_armed(2.5f));
  // Until the reboot the bootloader's install reads the slot: nothing writes it.
  CHECK(!fw_slot_begin(FW_IMAGE_MAIN, PAGE) && !fw_slot_begin(FW_IMAGE_APP, PAGE));
  fw_slot_disarm_for(2.6f);
  CHECK(!fw_slot_begin(FW_IMAGE_COPROC, PAGE));
  CHECK(fw_slot_low_pages() == 65);
  poll_reboot();
  CHECK(s_reboots == reboots + 1);   // the reboot into the bootloader
  // A commit the bootloader refuses holds nothing.
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  s_set_bootload = -1;
  CHECK(fw_slot_commit_if_armed(2.5f));
  CHECK(fw_slot_begin(FW_IMAGE_APP, PAGE));
  poll_reboot();
  CHECK(s_reboots == reboots + 1);
}

// A commit whose trial record does not write is refused: no reboot into a core
// with no trial to replace it. The running core stays and the node reports
// why, as for a refused bootload, with the slot free for another writer.
static void a_commit_whose_trial_does_not_save_is_refused(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  node_properties_t *w = features_get_node();
  int reboots = s_reboots;
  int commits = s_trial_commits;
  s_trial_unsaved = true;
  CHECK(fw_slot_commit_if_armed(2.5f));
  poll_reboot();
  s_trial_unsaved = false;
  CHECK(s_trial_commits == commits + 1);
  CHECK(s_reboots == reboots);
  CHECK(!fw_slot_committing());
  CHECK(w->fwMainSta == FW_OTA_ERROR && w->fwMainErr == FW_OTA_ERR_WRITE);
  CHECK(fw_slot_begin(FW_IMAGE_APP, PAGE));   // not committing: the slot is free again
  s_now_ms += REARM_MS;
  fw_slot_poll();
  CHECK(fw_slot_armed_version() == 0.0f);     // the writer's now: nothing is armed again
}

// An image in the slot, checked, armed and staged as a download leaves it.
static void stage_a_download(void)
{
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, crc32_update(0, SLOT, 65 * PAGE), 65 * PAGE);
}

static void arm_and_stage(void)
{
  boot(false);
  stage_a_download();
}

static void refuse_the_commit(bool bootload)
{
  s_trial_unsaved = !bootload;
  s_set_bootload = bootload ? -1 : BOOTLOADER_OK;
  CHECK(fw_slot_commit_if_armed(2.5f));
  drain_timer();
  s_trial_unsaved = false;
  s_set_bootload = BOOTLOADER_OK;
}

// A minute's tick or more: the poll, and any check it starts.
static void poll_after(uint32_t ms)
{
  s_now_ms += ms;
  fw_slot_poll();
  drain_timer();
}

// The image of a refused commit is still in the slot: it is checked and armed
// again after REARM_MS without a reboot, and the gateway's next commit installs
// it. The refused commit is spent, so nothing commits until then, and a commit
// refused again waits as long again.
static void a_refused_commits_image_is_armed_again(bool bootload)
{
  arm_and_stage();
  node_properties_t *w = features_get_node();
  int reboots = s_reboots;
  for (int i = 0; i < 2; i++) {
    w->fwMainCmt = 2.5f;
    refuse_the_commit(bootload);
    CHECK(w->fwMainSta == FW_OTA_ERROR && w->fwMainErr == (bootload ? FW_OTA_ERR_VERIFY : FW_OTA_ERR_WRITE));
    CHECK(w->fwMainArm == 0.0f && w->fwMainCmt == 0.0f);
    poll_after(0);
    CHECK(fw_slot_armed_version() == 0.0f);   // nor in the refusal's own millisecond
    CHECK(fw_slot_low_pages() == 65);   // its pages stay held meanwhile
    poll_after(REARM_MS - 1u);
    CHECK(fw_slot_armed_version() == 0.0f && w->fwMainSta == FW_OTA_ERROR);
    poll_after(2u);   // the refusal's time is kept to 2 ms
    CHECK(fw_slot_armed_version() == 2.5f && w->fwMainArm == 2.5f);
    CHECK(w->fwMainSta == FW_OTA_ARMED && w->fwMainErr == FW_OTA_ERR_NONE && w->fwMainPct == 100);
    CHECK(s_staged_len != 0 && !fw_slot_begin(FW_IMAGE_APP, PAGE));   // held, and staged for a reboot
  }
  CHECK(s_reboots == reboots);
  CHECK(fw_slot_commit_if_armed(2.5f));
  poll_reboot();
  CHECK(s_reboots == reboots + 1);
}

// While a USB session has the slot the image waits; a goal that moved on
// disarms it once it is armed. An image that no longer checks, or has no record
// left, is not armed, and nothing names it, so its goal fetches it again.
static void a_refused_commits_image_that_is_not_armed(void)
{
  node_properties_t *w = features_get_node();
  arm_and_stage();
  refuse_the_commit(false);
  fw_slot_hold(true);
  poll_after(REARM_MS + 1u);
  CHECK(fw_slot_armed_version() == 0.0f);
  fw_slot_hold(false);
  poll_after(0);
  CHECK(fw_slot_armed_version() == 2.5f);
  fw_slot_disarm_for(2.6f);
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && s_staged_len == 0);
  poll_after(REARM_MS + 1u);
  CHECK(fw_slot_armed_version() == 0.0f);

  // Another writer's image, armed meanwhile, is not checked again.
  arm_and_stage();
  refuse_the_commit(false);
  stage_a_download();
  s_now_ms += REARM_MS + 1u;
  fw_slot_poll();
  CHECK(!fw_slot_check_pending() && !s_restore_again && s_staged.image_id != 0);
  CHECK(fw_slot_armed_version() == 2.5f);

  arm_and_stage();
  refuse_the_commit(false);
  SLOT[3 * PAGE] ^= 0x01;
  poll_after(REARM_MS + 1u);
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && s_staged_len == 0 && !fw_slot_any_staged());

  arm_and_stage();
  s_staged_len = 0;   // its record never wrote
  refuse_the_commit(false);
  poll_after(REARM_MS + 1u);
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && !fw_slot_any_staged());
}

// The reboot waits for the commit's log line, then runs from the poll, in
// AppMain. Neither a full queue nor a timer that cannot start loses it, and no
// timer makes it: a node whose reboot is lost stays committing, refusing every
// download.
static void the_commit_reboot_is_never_lost(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  int reboots = s_reboots;
  CHECK(fw_slot_commit_if_armed(2.5f));
  uint32_t due = s_reboot_ms + COMMIT_DELAY_MS;
  s_now_ms = due - 1u;
  fw_slot_poll();
  CHECK(s_reboots == reboots && fw_slot_committing() && fw_slot_rebooting());   // too soon
  s_timer_refuse = true;
  fill_queue();
  drain_timer();
  CHECK(s_reboots == reboots);   // a tick lost to the full queue
  s_now_ms = due + 5000u;
  fw_slot_poll();
  CHECK(s_reboots == reboots + 1);   // the next one makes it
  s_timer_refuse = false;
  run_posts();
  drain_timer();
  fw_slot_poll();
  CHECK(s_reboots == reboots + 1);   // once
  // A poll in the commit's own millisecond, where its time is kept 1 ms ahead.
  boot(false);
  s_now_ms &= ~1u;
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  reboots = s_reboots;
  CHECK(fw_slot_commit_if_armed(2.5f));
  fw_slot_poll();
  CHECK(s_reboots == reboots);
}

// A check whose next slice neither the timer nor AppMain's queue takes. One
// not yet started is refused, without its outcome. One under way, refused
// from AppMain, ends at once as FW_SLOT_CHECK_NOT_RUN with nothing armed; one
// the timer task could not reschedule waits for fw_slot_poll(), which goes on
// with it or ends it the same way. Either way the slot is free again.
static void a_check_that_cannot_be_scheduled(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  uint32_t size = 65 * PAGE, crc = crc32_update(0, SLOT, size);
  fill_queue();
  s_timer_refuse = true;
  s_checked = FW_SLOT_CHECK_VERIFY_FAILED;
  CHECK(!fw_slot_check_start(FW_IMAGE_MAIN, 2.5f, size, crc, on_checked));
  s_timer_refuse = false;
  run_posts();
  CHECK(!fw_slot_check_pending() && s_checked == FW_SLOT_CHECK_VERIFY_FAILED && !timers_pending());

  // From AppMain: a slice whose next is refused.
  s_checked = FW_SLOT_CHECK_ARMED;
  CHECK(fw_slot_check_start(FW_IMAGE_MAIN, 2.5f, size, crc, on_checked));
  CHECK(fw_slot_check_pending() && ((fake_timer_t *)s_check_timer)->pending);
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(s_checked == FW_SLOT_CHECK_NOT_RUN);
  CHECK(!fw_slot_check_pending() && fw_slot_armed_version() == 0.0f && *self_props().sta != FW_OTA_ARMED);
  CHECK(!timers_pending());

  // From the timer task, then AppMain's poll with room again: it goes on and arms.
  CHECK(fw_slot_check_start(FW_IMAGE_MAIN, 2.5f, size, crc, on_checked));
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_timer_cb(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(fw_slot_check_pending() && !timers_pending());   // nothing would run it again
  fw_slot_poll();
  drain_timer();
  CHECK(s_checked == FW_SLOT_CHECK_ARMED && fw_slot_armed_version() == 2.5f);

  // From the timer task, and the poll refused too: it ends.
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  s_checked = FW_SLOT_CHECK_ARMED;
  CHECK(fw_slot_check_start(FW_IMAGE_MAIN, 2.5f, size, crc, on_checked));
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_timer_cb(NULL);
  fw_slot_poll();
  s_timer_refuse = false;
  run_posts();
  CHECK(s_checked == FW_SLOT_CHECK_NOT_RUN && !fw_slot_check_pending() && fw_slot_armed_version() == 0.0f);
  fw_slot_poll();   // nothing left to take up
  CHECK(!timers_pending() && !fw_slot_check_pending());
  // Nothing holds the slot: the image comes again and arms.
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
}

// A staged record whose boot check cannot be scheduled: the record stays and
// the slot counts as holding it, so a data file waits; AppMain's poll checks it
// again, and once it passes the image is staged as it was.
static void a_staged_record_whose_check_cannot_be_scheduled(void)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  uint32_t size = 65 * PAGE, crc = crc32_update(0, SLOT, size);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, crc, size);
  size_t keep = s_staged_len;
  CHECK(keep != 0);
  boot(true);
  s_staged_len = keep;

  // Its first slice is refused from AppMain.
  fw_slot_restore_staged();
  CHECK(fw_slot_check_pending() && ((fake_timer_t *)s_check_timer)->pending);
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  run_posts();
  CHECK(!fw_slot_check_pending() && s_staged.image_id == 0 && s_staged_len != 0);
  CHECK(fw_slot_any_staged() && !fw_slot_begin(FW_IMAGE_DATA, PAGE));
  CHECK(fw_slot_low_pages() == 65);   // an application's place keeps off its pages

  // Still no room at the polls: refused again, the record kept, and the
  // failure, logged once, logged no more.
  int logged = s_log_records, info = s_info_lines;
  for (int k = 0; k < 10; k++) {
    fill_queue();
    fw_slot_poll();
    run_posts();
  }
  CHECK(!fw_slot_check_pending() && s_staged.image_id == 0 && s_staged_len != 0);
  CHECK(s_log_records == logged && s_restore_again);
  s_timer_refuse = false;

  // A retry whose check starts and then stalls is as quiet.
  for (int k = 0; k < 10; k++) {
    fw_slot_poll();
    CHECK(fw_slot_check_pending());
    ((fake_timer_t *)s_check_timer)->pending = false;
    fill_queue();
    s_timer_refuse = true;
    check_step(NULL);
    s_timer_refuse = false;
    run_posts();
  }
  CHECK(!fw_slot_check_pending() && s_staged_len != 0 && s_restore_again && s_log_records == logged);
  CHECK(s_info_lines == info);   // nor its "Checking" line

  // Not while the slot is leased, or holds a staged image: the retry waits.
  CHECK(fw_slot_lease(true));
  fw_slot_poll();
  CHECK(!fw_slot_check_pending() && s_restore_again);
  CHECK(fw_slot_lease(false));
  s_staged.image_id = 1;
  fw_slot_poll();
  CHECK(!fw_slot_check_pending() && s_restore_again);
  s_staged.image_id = 0;

  // Room at the next poll: checked, and staged from its record.
  fw_slot_poll();
  CHECK(fw_slot_check_pending());
  drain_timer();
  CHECK(!fw_slot_check_pending() && s_staged.image_id == crc && s_staged.target == FW_IMAGE_MAIN);
  CHECK(fw_slot_armed_version() == 2.5f && !s_restore_quiet);
  fw_slot_poll();
  CHECK(!fw_slot_check_pending());

  // A download's begin forgets the record, and the retry with it.
  boot(true);
  s_staged_len = keep;
  fw_slot_restore_staged();
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(s_restore_again && s_staged_len != 0);
  // A begin while a quiet retry waits: the retry ends, and the download's own
  // check logs as any does.
  fill_queue();
  s_timer_refuse = true;
  fw_slot_poll();
  s_timer_refuse = false;
  run_posts();
  CHECK(s_restore_quiet && s_restore_again && !fw_slot_check_pending());
  CHECK(fw_slot_begin(FW_IMAGE_MAIN, size));
  CHECK(!s_restore_again && !s_restore_quiet && s_staged_len == 0);
  logged = s_log_records;
  info = s_info_lines;
  CHECK(fw_slot_check_start(FW_IMAGE_MAIN, 2.5f, size, crc, on_checked));
  CHECK(s_info_lines == info + 1);   // "Checking the main image"
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(!fw_slot_check_pending() && s_log_records == logged + 2);   // the ERROR and the not-run warning
}

static void downloads_never_write_the_area(void)
{
  // A large application at the top, a copy below it: 26 pages.
  boot(false);
  install(13, false, 0xA1);
  install(13, true, 0xB2);
  memset(s_dl_touched, 0, sizeof s_dl_touched);
  // A bundle and a coprocessor image fit below.
  CHECK(download(FW_IMAGE_APP, 12, false) == 12);
  CHECK(download(FW_IMAGE_COPROC, 21, false) == 21);
  for (uint32_t pg = P - 26; pg < P; pg++) {
    CHECK(!s_dl_touched[pg]);
  }
  // Only a core image takes the application's pages: anything else that
  // would reach them is refused at its start.
  CHECK(download(FW_IMAGE_APP, P - 12, false) == 0);
  CHECK(download(FW_IMAGE_COPROC, P - 12, false) == 0);
  CHECK(image_is(0xB2) && copy_is(0xA1));
  // A write past the size declared is refused.
  CHECK(fw_slot_begin(FW_IMAGE_APP, PAGE));
  static uint8_t buf[PAGE];
  CHECK(!fw_slot_write_at(PAGE, buf, 4));

  // A release core takes the copy's pages (a bundle that needs them would
  // too), never the image's.
  CHECK(download(FW_IMAGE_MAIN, 65, false) == 65);
  slot_area_t a = area();
  CHECK(area_eq(&a, 13, 0, 0));
  for (uint32_t pg = P - 13; pg < P; pg++) {
    CHECK(!s_dl_touched[pg]);
  }
  CHECK(image_is(0xB2));

  // A debug core takes the application: written up to two pages before it,
  // then the application stops; its pages wait for the VM to start again.
  boot(true);
  memset(s_dl_touched, 0, sizeof s_dl_touched);
  app_area_running(true);
  s_lost = s_restarts = 0;
  CHECK(download(FW_IMAGE_MAIN, 69, false) == P - 13);
  CHECK(s_restarts == 1 && s_lost == 1 && area().image == 0);
  for (uint32_t pg = P - 13; pg < P; pg++) {
    CHECK(!s_dl_touched[pg]);
  }
  CHECK(image_is(0xB2) == false);   // the record names no image now
  CHECK(SLOT[LAYOUT_SLOT_SIZE - 13 * PAGE + 100] == 0xB2);   // but its pages are whole
  // The VM starts again without it; a fetch's retry writes the rest.
  s_vm.restart_pending = false;
  app_area_running(false);
  static uint8_t page[PAGE];
  for (uint32_t pg = P - 13; pg < 69; pg++) {
    memset(page, (int)(0x10 + pg), sizeof page);
    CHECK(fw_slot_write_at(pg * PAGE, page, PAGE));
  }
  CHECK(check(FW_IMAGE_MAIN, 2.6f, 69));
}

// A writer that holds the slot for the USB session begins only held.
static void the_usb_session_holds_the_slot(void)
{
  boot(false);
  fw_slot_hold(true);
  CHECK(!fw_slot_begin(FW_IMAGE_APP, PAGE));
  CHECK(download(FW_IMAGE_APP, 2, true) == 2);
  fw_slot_hold(false);
  CHECK(fw_slot_begin(FW_IMAGE_APP, PAGE) && !fw_slot_begin_held(FW_IMAGE_APP, PAGE));
}

// Every writer at random: a download is never let write a page the area
// holds or an install in progress spans, and the record keeps the rules.
static uint32_t s_rng = 12345;

static uint32_t rnd(uint32_t n)
{
  s_rng = s_rng * 1103515245u + 12345u;
  return (s_rng >> 8) % n;
}

static void random_writers(void)
{
  for (int run = 0; run < 400; run++) {
    boot(false);
    bool placing = false;
    slot_area_t spans = { 0 };
    for (int step = 0; step < 60; step++) {
      slot_area_t a = area();
      CHECK(slot_area_ok(&a, P));
      switch (rnd(7)) {
        case 0:
        case 1:
          if (!placing) {
            set_low(rnd(P / 2));
            slot_area_t before = area();
            app_area_result_t r = app_area_place((1 + rnd(20)) * PAGE, rnd(2));
            placing = r == APP_AREA_OK || r == APP_AREA_NO_COPY;
            if (placing) {
              slot_area_t after = area();
              uint32_t x = slot_area_pages(&before), y = slot_area_pages(&after);
              spans = (slot_area_t){ (uint16_t)(x > y ? x : y), 0, 0 };
              CHECK(P - slot_area_pages(&after) >= s_low_pages || after.copy == 0);
              CHECK(P - after.image >= s_low_pages);
            }
          }
          break;
        case 2:
          if (placing) {
            app_area_done();
            placing = false;
          }
          break;
        case 3:
          if (!placing) {
            (void)app_area_restore();
          }
          break;
        case 4: {
          uint32_t pages = 1 + rnd(P);
          slot_dl_t d = app_area_admit(pages, rnd(2), false);
          if (d != SLOT_DL_REFUSED) {
            for (uint32_t pg = 0; pg < pages; pg++) {
              slot_area_t now = area();
              bool ok = app_area_download_writable(pg);
              now = area();
              if (ok) {
                CHECK(pg < P - slot_area_pages(&now));
                CHECK(!placing || pg < P - spans.image);
              }
              if (!ok && s_vm.restart_pending && rnd(2)) {
                s_vm.restart_pending = false;   // the VM starts again
                app_area_running(false);
              }
            }
          }
          break;
        }
        case 5:
          if (!placing) {
            app_area_running(false);
            if (rnd(2)) {
              app_area_drop_copy();
            } else {
              app_area_drop_image();
            }
          }
          break;
        case 6:
          if (!placing) {
            app_area_running(rnd(2));
          }
          break;
      }
      // NV holds what RAM does whenever nothing is mid-write.
      a = area();
      if (!placing) {
        CHECK(!s_nv_set || area_eq(&s_nv, a.image, a.copy, a.copy_top));
      }
    }
    if (placing) {
      app_area_done();
    }
  }
}

// ---------------------------------------- a bundle in transit (bundle_z.c)
//
// A test application's bundle (host/test_app.py) and its transit file as the
// gateway writes it (gateway/gateway-server's bundle_transit.py, by
// host/transit_vector.py): 115 KB, past the 64 KB dictionary, so the decoder's window wraps.

static uint8_t s_fpk[200 * 1024];
static uint32_t s_fpk_len;
static uint8_t s_fpz[200 * 1024];
static uint32_t s_fpz_len;

static uint32_t read_file(const char *path, uint8_t *buf, size_t size)
{
  FILE *f = fopen(path, "rb");
  if (f == NULL) {
    return 0;
  }
  size_t n = fread(buf, 1, size, f);
  fclose(f);
  return (uint32_t)n;
}

static uint32_t pages_of(uint32_t bytes)
{
  return (bytes + PAGE - 1u) / PAGE;
}

// The transit file through the slot as a fetch writes it, then the check,
// which expands it: the outcome, or REFUSED when the slot refused the file at
// its start or a block of it. s_dl_touched holds every page it wrote.
#define REFUSED ((fw_slot_check_result_t)-1)
static fw_slot_check_result_t transit_in(const uint8_t *file, uint32_t len)
{
  memset(s_dl_touched, 0, sizeof s_dl_touched);
  memcpy(s_file, file, len);
  s_file_len = len;
  s_checked = FW_SLOT_CHECK_CRC_MISMATCH;
  if (!fw_slot_begin(FW_IMAGE_APP_Z, len)) {
    return REFUSED;
  }
  for (uint32_t at = 0; at < len; at += 1024) {
    uint8_t buf[1024];
    uint32_t n = len - at < 1024 ? len - at : 1024;
    memcpy(buf, file + at, n);
    uint32_t w = (n + 3u) & ~3u;
    memset(buf + n, 0xFF, w - n);
    if (!fw_slot_write_at(at, buf, w)) {
      return REFUSED;
    }
  }
  CHECK(fw_slot_check_start(FW_IMAGE_APP_Z, 0.0f, len, crc32_update(0, file, len), on_checked));
  drain_timer();
  return s_checked;
}

// Staged beneath an application and its copy, which it never touches: the
// transit file at the top of the pages below them, the bundle at the slot's
// start, the record naming the bundle and the file it came from.
static void a_bundle_in_transit_expands_beneath_the_application(void)
{
  boot(false);
  install(13, false, 0xA1);
  CHECK(install(13, true, 0xB2) == APP_AREA_OK);
  slot_area_t before = area();
  uint32_t below = P - slot_area_pages(&before);
  uint32_t fpz_pages = pages_of(s_fpz_len);

  CHECK(transit_in(s_fpz, s_fpz_len) == FW_SLOT_CHECK_ARMED);
  CHECK(memcmp(SLOT, s_fpk, s_fpk_len) == 0);
  for (uint32_t p = 0; p < P; p++) {
    bool bundle = p < pages_of(s_fpk_len);
    bool transit = p >= below - fpz_pages && p < below;
    CHECK(s_dl_touched[p] == (bundle || transit));
  }
  slot_area_t after = area();
  CHECK(area_eq(&after, before.image, before.copy, before.copy_top) && image_is(0xB2));

  uint32_t fpk_crc = crc32_update(0, s_fpk, s_fpk_len), fpz_crc = crc32_update(0, s_fpz, s_fpz_len);
  fw_slot_stage_record(FW_IMAGE_APP_Z, 0.0f, fpz_crc, s_fpz_len);
  CHECK(s_staged.target == FW_IMAGE_APP && s_staged.image_id == fpk_crc && s_staged.size == s_fpk_len);
  CHECK(fw_slot_app_staged_size() == s_fpk_len && fw_slot_low_pages() == pages_of(s_fpk_len));
  CHECK(fw_slot_holds_staged(FW_IMAGE_APP_Z, 0.0f, fpz_crc));   // a campaign of it is staged
  CHECK(fw_slot_holds_staged(FW_IMAGE_APP, 0.0f, fpk_crc));
  CHECK(!fw_slot_holds_staged(FW_IMAGE_APP_Z, 0.0f, fpk_crc));
  // An install now places its image beside the bundle alone, the transit
  // file's pages free again.
  CHECK(app_area_fits(pages_of(s_fpk_len) * PAGE, true) == APP_AREA_OK);

  // A reset: the record restores the bundle. NV keeps the record's length;
  // boot() clears it for the next case.
  size_t staged_len = s_staged_len;
  boot(true);
  memset(&s_staged, 0, sizeof s_staged);
  s_staged_len = staged_len;
  fw_slot_restore_staged();
  drain_timer();
  CHECK(fw_slot_app_staged_size() == s_fpk_len && fw_slot_holds_staged(FW_IMAGE_APP_Z, 0.0f, fpz_crc));
  CHECK(s_staged_len == staged_len && staged_len == STAGED_NV_V2_LEN);   // kept as written
}

// One that does not expand leaves nothing staged, and says why: a stream
// corrupted under a good CRC-32, one cut short, a bundle whose CRC-32 is not
// its header's. A dictionary past the node's bound is refused at its first
// block.
static void a_bundle_in_transit_that_does_not_expand(void)
{
  static uint8_t bad[sizeof s_fpz];
  struct {
    const char *why;
    uint32_t at;       // the byte changed, or 0
    uint8_t xor_with;
    uint32_t len;      // the length sent
  } cases[] = {
    // LZMA may decode a changed byte without an error: then the CRC-32 says so.
    { "", BUNDLE_Z_HEADER_LEN + 200, 0x5A, s_fpz_len },
    { "ends before", 0, 0, s_fpz_len / 2 },
    { "CRC-32", 16, 0x01, s_fpz_len },
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    boot(false);
    install(13, false, 0xA1);
    memcpy(bad, s_fpz, s_fpz_len);
    if (cases[i].at != 0) {
      bad[cases[i].at] ^= cases[i].xor_with;
    }
    fw_slot_check_result_t r = transit_in(bad, cases[i].len);
    if (r != FW_SLOT_CHECK_VERIFY_FAILED || strstr(fw_slot_expand_why(), cases[i].why) == NULL) {
      printf("  transit case %zu: result %d, why \"%s\"\n", i, (int)r, fw_slot_expand_why());
    }
    CHECK(r == FW_SLOT_CHECK_VERIFY_FAILED && strstr(fw_slot_expand_why(), cases[i].why) != NULL &&
          fw_slot_expand_why()[0] != '\0');
    CHECK(fw_slot_app_staged_size() == 0 && !fw_slot_check_pending() && !s_z.active);
    CHECK(image_is(0xA1) && fw_slot_begin(FW_IMAGE_APP, PAGE));   // the slot takes writers again
  }
  boot(false);
  install(13, false, 0xA1);
  memcpy(bad, s_fpz, s_fpz_len);
  bad[10] ^= 0x10;   // a dictionary of 1 MB
  CHECK(fw_slot_begin(FW_IMAGE_APP_Z, s_fpz_len) && !fw_slot_write_at(0, bad, 1024));
  CHECK(fw_slot_app_staged_size() == 0 && image_is(0xA1) && fw_slot_begin(FW_IMAGE_APP, PAGE));
}

// The bundle bundle_z writes, and the end of its furthest write.
static uint8_t s_made[200 * 1024];
static uint32_t s_made_end;

static bool record_write(uint32_t offset, const uint8_t *buf, size_t len)
{
  CHECK(offset % 4 == 0 && len % 4 == 0 && offset + len <= sizeof s_made);
  if (offset + len > sizeof s_made) {
    return false;
  }
  memcpy(s_made + offset, buf, len);
  if (offset + len > s_made_end) {
    s_made_end = (uint32_t)(offset + len);
  }
  return true;
}

// A stream that makes more than the header's size, under a CRC-32 of the
// bundle the header names: the expansion stops at that size and writes
// nothing past its last word, wherever in a step or a word the size ends.
static void a_stream_longer_than_its_bundle_writes_nothing_past_it(void)
{
  static uint8_t bad[sizeof s_fpz];
  static const uint32_t shorter[] = { 1, 61, 300, 1023, 1024, 3000 };
  static const uint32_t steps[] = { 64, 512, 1000, 4096 };
  for (size_t i = 0; i < sizeof shorter / sizeof shorter[0]; i++) {
    uint32_t size = s_fpk_len - shorter[i];
    memcpy(bad, s_fpz, s_fpz_len);
    uint32_t crc = crc32_update(0, s_fpk, size);
    for (int k = 0; k < 4; k++) {
      bad[12 + k] = (uint8_t)(size >> (8 * k));
      bad[16 + k] = (uint8_t)(crc >> (8 * k));
    }
    for (size_t j = 0; j < sizeof steps / sizeof steps[0]; j++) {
      bundle_z_t z;
      memset(s_made, 0, sizeof s_made);
      s_made_end = 0;
      CHECK(bundle_z_parse(bad, s_fpz_len, &z) && z.size == size);
      CHECK(bundle_z_begin(bad, s_fpz_len, &z, record_write, NULL, 0));
      bundle_z_status_t st;
      do {
        st = bundle_z_step(steps[j]);
        CHECK(bundle_z_out() <= size);
      } while (st == BUNDLE_Z_MORE);
      bool ok = st == BUNDLE_Z_DONE && s_made_end == ((size + 3u) & ~3u) && memcmp(s_made, s_fpk, size) == 0;
      if (!ok) {
        printf("  %u bytes shorter, steps of %u: status %d, writes end at %u for %u bytes (%s)\n",
               (unsigned)shorter[i], (unsigned)steps[j], (int)st, (unsigned)s_made_end, (unsigned)size,
               st == BUNDLE_Z_FAILED ? bundle_z_why() : "");
      }
      CHECK(ok);
      bundle_z_end();
    }
  }
}

// Where the transit file does not fit below the area as it is, it is
// refused, and never takes the copy; where it fits but its bundle would not
// fit beneath it, the expansion is refused. The copy stays either way.
static void a_bundle_in_transit_without_room_is_refused_at_its_first_block(void)
{
  boot(false);
  install(30, false, 0xA1);
  CHECK(install(30, true, 0xB2) == APP_AREA_OK);   // 60 of 80 pages
  slot_area_t before = area();
  uint32_t below = P - slot_area_pages(&before);
  static uint8_t big[sizeof s_fpz];
  memcpy(big, s_fpz, s_fpz_len);
  // Fits, but leaves too little beneath for the bundle: padded to the pages
  // below, less one, so the 14-page bundle has one. Refused at its first
  // block, before the rest is sent.
  uint32_t len = (below - 1) * PAGE;
  memset(big + s_fpz_len, 0, len - s_fpz_len);
  CHECK(fw_slot_begin(FW_IMAGE_APP_Z, len) && !fw_slot_refused_image());
  CHECK(!fw_slot_write_at(0, big, 1024) && fw_slot_refused_image());
  slot_area_t a = area();
  CHECK(area_eq(&a, before.image, before.copy, before.copy_top) && image_is(0xB2));
}

// One too big to fit beside the rollback copy takes the copy's pages, as the
// bundle sent whole would; the application's own stay.
static void a_bundle_in_transit_too_big_beside_the_copy_takes_it(void)
{
  boot(false);
  install(30, false, 0xA1);
  CHECK(install(30, true, 0xB2) == APP_AREA_OK);   // 60 of 80 pages
  slot_area_t before = area();
  uint32_t below = P - slot_area_pages(&before);
  CHECK(fw_slot_begin(FW_IMAGE_APP_Z, (below + 1) * PAGE));
  slot_area_t a = area();
  CHECK(a.image == before.image && a.copy == 0 && image_is(0xB2));
  CHECK(!fw_slot_begin(FW_IMAGE_APP_Z, (P - before.image + 1) * PAGE) && fw_slot_refused_image());
  // So is one too big for the slot; a writer admitted after it is not.
  CHECK(!fw_slot_begin(FW_IMAGE_APP, fw_slot_size() + PAGE) && fw_slot_refused_image());
  CHECK(fw_slot_begin(FW_IMAGE_APP_Z, (below + 1) * PAGE) && !fw_slot_refused_image());
  // Another writer's refused begin is not taken for a refusal of the write
  // that follows.
  CHECK(!fw_slot_begin(FW_IMAGE_APP, fw_slot_size() + PAGE) && fw_slot_refused_image());
  CHECK(!fw_slot_write_at(1, s_fpz, 4) && !fw_slot_refused_image());
}

// ---------------------------------------- a bundle as a delta (bundle_z.c)
//
// The same bundle as a delta from a base with one module changed and one
// dropped, and that base's image as the installer lays it out, bundle.json
// and all (host/delta_vector.py, with the gateway's bundle_delta.py).

static uint8_t s_fpd[64 * 1024];
static uint32_t s_fpd_len;
static uint8_t s_romfs[200 * 1024];
static uint32_t s_romfs_len;

// Install @p image (its bytes, padded with 0xFF to a word) as the application's.
static void install_image(const uint8_t *image, uint32_t len)
{
  uint32_t pages = pages_of(len);
  CHECK(app_area_place(pages * PAGE, false) == APP_AREA_OK);
  CHECK(app_area_erase(0, pages * PAGE));
  static uint8_t buf[PAGE];
  for (uint32_t at = 0; at < len; at += PAGE) {
    uint32_t n = len - at < PAGE ? len - at : PAGE;
    memset(buf, 0xFF, sizeof buf);
    memcpy(buf, image + at, n);
    CHECK(app_area_prog(at, buf, (n + 3u) & ~3u));
  }
  app_area_done();
}

static bool image_holds(const uint8_t *image, uint32_t len)
{
  uint32_t addr;
  return app_area_segment(0, &addr) >= len && memcmp((const void *)(uintptr_t)addr, image, len) == 0;
}

// Every slice of an expansion, a bundle in transit's or a delta's, ends
// inside its 20 ms when each step costs 5 and a page erase 12 more: a step
// that erases a page starts a slice, never follows another step in one.
static void a_bundle_expand_slice_ends_inside_its_budget(void)
{
  boot(false);
  install_image(s_romfs, s_romfs_len);
  s_tick_cost = 5;
  s_erase_ticks = 12;
  uint32_t longest[2];
  CHECK(transit_in(s_fpz, s_fpz_len) == FW_SLOT_CHECK_ARMED);
  longest[0] = s_stats.longest_ms;
  CHECK(transit_in(s_fpd, s_fpd_len) == FW_SLOT_CHECK_ARMED);
  longest[1] = s_stats.longest_ms;
  s_tick_cost = 1;
  s_erase_ticks = 0;
  CHECK(memcmp(SLOT, s_fpk, s_fpk_len) == 0);
  for (int i = 0; i < 2; i++) {
    CHECK(longest[i] >= 17 && longest[i] <= CHECK_SLICE_MS);
    if (longest[i] > CHECK_SLICE_MS) {
      printf("  %s: longest slice %lu\n", i == 0 ? "transit" : "delta", (unsigned long)longest[i]);
    }
  }
}

// The delta rebuilds the bundle beneath the application, from its image read
// in place, which it never touches: staged as the bundle, as a transit file is.
static void a_delta_rebuilds_the_bundle_from_the_image(void)
{
  boot(false);
  install_image(s_romfs, s_romfs_len);
  CHECK(transit_in(s_fpd, s_fpd_len) == FW_SLOT_CHECK_ARMED);
  CHECK(memcmp(SLOT, s_fpk, s_fpk_len) == 0);
  CHECK(image_holds(s_romfs, s_romfs_len) && !s_z.active && s_z.segs == NULL);
  uint32_t fpk_crc = crc32_update(0, s_fpk, s_fpk_len), fpd_crc = crc32_update(0, s_fpd, s_fpd_len);
  fw_slot_stage_record(FW_IMAGE_APP_Z, 0.0f, fpd_crc, s_fpd_len);
  CHECK(s_staged.target == FW_IMAGE_APP && s_staged.image_id == fpk_crc && s_staged.size == s_fpk_len);
  CHECK(fw_slot_holds_staged(FW_IMAGE_APP_Z, 0.0f, fpd_crc) && fw_slot_holds_staged(FW_IMAGE_APP, 0.0f, fpk_crc));
}

// The bundle running is the base @p delta names: app.hash as the running
// bundle reports it, 16 lowercase hex digits.
static void runs_base_of(const uint8_t *delta, uint32_t len)
{
  bundle_z_t z;
  CHECK(bundle_z_parse(delta, len, &z) && z.method == BUNDLE_Z_DELTA);
  for (int i = 0; i < BUNDLE_Z_BASE_ID_LEN; i++) {
    (void)snprintf(features_get_app()->hash + 2 * i, 3, "%02x", z.base_id[i]);
  }
}

// One that cannot make the bundle leaves nothing staged, says why, and leaves
// the application as it was: an image of another bundle, none at all, a base
// one byte off, a patch corrupted under a good CRC-32, or one that runs past
// its base (hand-made, below). One refused for its base (an image of another
// bundle or none, a header naming another base's length, or a base that is not
// the bundle app.hash names: another bundle's hash, none, or a header naming
// another base, its file's CRC-32 good), or met while a bundle is on trial
// (app.hash still names the one before it), is refused before its expansion
// erases a page: nothing is written but the transit file's own pages. The node then
// fetches the bundle in transit, or whole.
static void a_delta_that_does_not_make_the_bundle(void)
{
  static uint8_t bad[sizeof s_fpd];
  static uint8_t image[sizeof s_romfs];
  // A byte of the base's code: the module data well inside the image.
  uint32_t code_byte = s_romfs_len / 2;
  struct {
    const char *why;
    int image;          // 0 the base, 1 another bundle's, 2 none, 3 the base one byte off
    uint32_t at;        // the delta's byte changed, or 0
    uint8_t xor_with;
    const char *hash;   // app.hash, or NULL for the base's
    bool trial;         // a bundle is on trial
  } cases[] = {
    { "not the delta's base", 1, 0, 0, NULL },
    { "not the delta's base", 2, 0, 0, NULL },
    { "CRC-32", 3, 0, 0, NULL },
    { "", 0, BUNDLE_Z_DELTA_HEADER_LEN + 40, 0x5A, NULL },
    { "not the delta's base", 0, 28, 0x01, NULL },   // the header's base length
    { "running bundle is not the delta's base", 0, 0, 0, "0123456789abcdef" },
    { "running bundle is not the delta's base", 0, 0, 0, "" },
    { "running bundle is not the delta's base", 0, BUNDLE_Z_HEADER_LEN + 3, 0x10, NULL },   // the base's id
    // On trial: app.hash names the delta's base, and the image is the bundle
    // on trial, one byte off that base.
    { "on trial", 3, 0, 0, NULL, true },
  };
  char base_hash[APP_HASH_CHARS];
  memcpy(base_hash, features_get_app()->hash, sizeof base_hash);
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    boot(false);
    memcpy(image, s_romfs, s_romfs_len);
    if (cases[i].image == 3) {
      image[code_byte] ^= 0x01;
    }
    if (cases[i].image == 1) {
      install(13, false, 0xA1);
    } else if (cases[i].image != 2) {
      install_image(image, s_romfs_len);
    }
    memcpy(bad, s_fpd, s_fpd_len);
    if (cases[i].at != 0) {
      bad[cases[i].at] ^= cases[i].xor_with;
    }
    (void)snprintf(features_get_app()->hash, APP_HASH_CHARS, "%s", cases[i].hash ? cases[i].hash : base_hash);
    slot_area_t a = area();
    uint32_t below = P - slot_area_pages(&a);
    s_trial = cases[i].trial;
    fw_slot_check_result_t r = transit_in(bad, s_fpd_len);
    s_trial = false;
    memcpy(features_get_app()->hash, base_hash, sizeof base_hash);
    if (r != FW_SLOT_CHECK_VERIFY_FAILED || strstr(fw_slot_expand_why(), cases[i].why) == NULL) {
      printf("  delta case %zu: result %d, why \"%s\"\n", i, (int)r, fw_slot_expand_why());
    }
    CHECK(r == FW_SLOT_CHECK_VERIFY_FAILED && strstr(fw_slot_expand_why(), cases[i].why) != NULL &&
          fw_slot_expand_why()[0] != '\0');
    CHECK(fw_slot_app_staged_size() == 0 && !fw_slot_check_pending() && !s_z.active && s_z.segs == NULL);
    CHECK(cases[i].image == 1 ? image_is(0xA1) : cases[i].image == 2 || image_holds(image, s_romfs_len));
    if (strstr(cases[i].why, "delta's base") != NULL || cases[i].trial) {
      for (uint32_t pg = 0; pg < P; pg++) {
        if (s_dl_touched[pg] && (pg < below - pages_of(s_fpd_len) || pg >= below)) {
          printf("  delta case %zu: page %u written\n", i, (unsigned)pg);
        }
        CHECK(!s_dl_touched[pg] || (pg >= below - pages_of(s_fpd_len) && pg < below));
      }
    }
    CHECK(fw_slot_begin(FW_IMAGE_APP, PAGE));   // the slot takes writers again
  }
}

// Every seventh byte of the stream changed in turn, under a CRC-32 that
// holds: none reads outside the base or writes outside the bundle (the
// sanitizers watch), and none stages anything but the bundle itself (a byte
// past what the patch needs changes nothing).
static void no_corrupt_delta_reads_past_its_base(void)
{
  static uint8_t bad[sizeof s_fpd];
  boot(false);
  install_image(s_romfs, s_romfs_len);
  for (uint32_t at = BUNDLE_Z_DELTA_HEADER_LEN; at < s_fpd_len; at += 7) {
    memcpy(bad, s_fpd, s_fpd_len);
    bad[at] ^= 0xA5;
    fw_slot_check_result_t r = transit_in(bad, s_fpd_len);
    CHECK(r == FW_SLOT_CHECK_VERIFY_FAILED || (r == FW_SLOT_CHECK_ARMED && memcmp(SLOT, s_fpk, s_fpk_len) == 0));
    CHECK(!s_z.active && image_holds(s_romfs, s_romfs_len));
  }
}

// A seeded pass of random changes to the transit file and the delta, anywhere
// past the magic (the header's fields included): bytes changed, the end cut or
// more bytes after it, a run copied over another or blanked; or the delta's
// patch changed and compressed again (change_patch()). Each goes in under
// a CRC-32 of the file that holds: the bytes a secure node expands and patches
// before it checks a signature. Each is refused by the slot, or fails its
// check, or stages exactly the bundle; none reads outside its bounds (the
// sanitizers watch), writes a page of the slot but the file's own and those of
// the bundle its header declares, leaves the expander holding memory, or
// changes the application's image.
//
// FUZZ_ROUNDS and FUZZ_SEED in the environment (`make fuzz-transit`) set the
// seed and how many files there are in all, half made from the unsigned bundle
// and half from the signed one: a pass then says where it is, and the first
// failure ends the run. A failure, a sanitizer's report included, names its
// bundle, round and seed; the same rounds and seed repeat it.
static const char *s_change_of;   // the bundle whose files are changed, or NULL outside a pass
static uint32_t s_change_round, s_change_seed;
static void say_change(void)
{
  if (s_change_of != NULL) {
    printf("  random change %u of the %s bundle (seed 0x%08x)\n", (unsigned)s_change_round, s_change_of,
           (unsigned)s_change_seed);
    fflush(stdout);
  }
}

// UBSan's runtime calls this at each report; ASan's has say_change() as its
// death callback, which UBSan's own does not share.
void __ubsan_on_report(void);
void __ubsan_on_report(void)
{
  say_change();
}

static uint32_t s_change_rand;
static uint32_t change_rnd(void)
{
  s_change_rand ^= s_change_rand << 13;
  s_change_rand ^= s_change_rand >> 17;
  s_change_rand ^= s_change_rand << 5;
  return s_change_rand;
}

typedef enum { CHANGE_BYTES, CHANGE_CUT, CHANGE_EXTEND, CHANGE_COPY, CHANGE_BLANK, CHANGE_COUNT } change_t;

// One change to @p file of @p len bytes, in a buffer of @p cap: its new length.
static uint32_t change_file(uint8_t *file, uint32_t len, uint32_t cap, change_t change)
{
  if (len <= 4) {
    return len;   // only the magic is left
  }
  uint32_t room = len - 4;
  uint32_t run = 1 + change_rnd() % (room < 256 ? room : 256);
  uint32_t to = 4 + change_rnd() % (len - run - 4 + 1);
  switch (change) {
    case CHANGE_CUT:   // near the end, or anywhere
      return change_rnd() % 2 != 0 ? len - run : 4 + change_rnd() % room;
    case CHANGE_EXTEND:
      for (uint32_t k = change_rnd() % 4 != 0 ? run : 16u * run; k > 0 && len < cap; k--) {
        file[len++] = (uint8_t)change_rnd();
      }
      return len;
    case CHANGE_COPY:
      memmove(file + to, file + 4 + change_rnd() % (len - run - 4 + 1), run);
      return len;
    case CHANGE_BLANK:
      memset(file + to, change_rnd() % 2 != 0 ? 0xFF : 0, run);
      return len;
    default:
      for (uint32_t k = 1 + change_rnd() % 4; k > 0; k--) {
        file[4 + change_rnd() % room] ^= (uint8_t)(1 + change_rnd() % 255);
      }
      return len;
  }
}

// The delta's patch as it is before it is compressed, and where its numbers
// are: bytes changed in the compressed file seldom reach the patcher as
// anything but noise, so some rounds change the patch and compress it again.
static uint8_t s_patch[256 * 1024];
static uint32_t s_patch_len;
static uint32_t s_patch_nums[4096];   // the offset of each varint
static uint32_t s_patch_n;

static void *fuzz_alloc(ISzAllocPtr p, size_t n) { (void)p; return malloc(n); }
static void fuzz_free(ISzAllocPtr p, void *a) { (void)p; free(a); }

static uint32_t patch_num(uint32_t *at)
{
  uint32_t v = 0;
  for (int shift = 0; *at < s_patch_len && shift < 35; shift += 7) {
    uint8_t b = s_patch[(*at)++];
    v |= (uint32_t)(b & 0x7Fu) << shift;
    if ((b & 0x80u) == 0) {
      break;
    }
  }
  return v;
}

static void read_patch(void)
{
  static const ISzAlloc alloc = { fuzz_alloc, fuzz_free };
  uint8_t props[LZMA_PROPS_SIZE] = { s_fpd[5], s_fpd[8], s_fpd[9], s_fpd[10], s_fpd[11] };
  SizeT made = sizeof s_patch, in = s_fpd_len - BUNDLE_Z_DELTA_HEADER_LEN;
  ELzmaStatus status;
  // A stream with no end mark ends in "more input": what it made is the patch.
  (void)LzmaDecode(s_patch, &made, s_fpd + BUNDLE_Z_DELTA_HEADER_LEN, &in, props, LZMA_PROPS_SIZE, LZMA_FINISH_ANY,
                   &status, &alloc);
  s_patch_len = (uint32_t)made;
  s_patch_n = 0;
  uint32_t size = le32(s_fpd + 12), out = 0;
  for (uint32_t at = 0, part = 0; at < s_patch_len && out < size && s_patch_n < sizeof s_patch_nums / 4u; part++) {
    s_patch_nums[s_patch_n++] = at;
    uint32_t v = patch_num(&at);
    if (part % 3u != 2u) {   // a difference's or an extra's length, not a move
      at += v;
      out += v;
    }
  }
  CHECK(out == size && s_patch_n >= 3);
}

typedef struct {
  uint8_t *to;
  uint32_t len, cap;
} fuzz_out_t;

static bool fuzz_put(void *ctx, const uint8_t *buf, size_t n)
{
  fuzz_out_t *o = ctx;
  if (n > o->cap - o->len) {
    return false;
  }
  memcpy(o->to + o->len, buf, n);
  o->len += (uint32_t)n;
  return true;
}

// The delta with one of its patch's numbers another, at times other bytes of it
// changed too, in @p file: its length, or 0 when it does not fit.
static uint32_t change_patch(uint8_t *file, uint32_t cap)
{
  static uint8_t patch[sizeof s_patch + 8192];
  uint32_t at = s_patch_nums[change_rnd() % s_patch_n], end = at;
  uint32_t v = patch_num(&end);
  const uint32_t others[] = { 0, 1, v + 1u, v - 1u, v ^ 1u, 2u * v, UINT32_MAX, le32(s_fpd + 12), le32(s_fpd + 28),
                              change_rnd(), change_rnd() % 65536u };
  uint32_t to = others[change_rnd() % (sizeof others / sizeof others[0])];
  memcpy(patch, s_patch, at);
  uint32_t len = at;
  uint32_t pad = change_rnd() % 8 == 0 ? 5 + change_rnd() % 2 : 0;   // at times longer than it need be, or than a number may be
  do {
    patch[len++] = (uint8_t)((to & 0x7Fu) | (to > 0x7Fu || pad > 1 ? 0x80u : 0));
    to >>= 7;
    pad -= pad != 0;
  } while (to != 0 || pad != 0);
  memcpy(patch + len, s_patch + end, s_patch_len - end);
  len += s_patch_len - end;
  if (change_rnd() % 4 == 0) {
    len = change_file(patch, len, sizeof patch, (change_t)(change_rnd() % CHANGE_COUNT));
  }
  memcpy(file, s_fpd, BUNDLE_Z_DELTA_HEADER_LEN);
  file[5] = LZMA_ENC_PROPS;
  for (int i = 0; i < 4; i++) {
    file[8 + i] = (uint8_t)(LZMA_ENC_DICT >> (8 * i));
  }
  fuzz_out_t o = { file, BUNDLE_Z_DELTA_HEADER_LEN, cap };
  void *mem = malloc(lzma_enc_mem());
  lzma_enc_t *e = lzma_enc_init(mem, fuzz_put, &o);
  bool ok = true;
  for (uint32_t done = 0; ok && done < len;) {
    size_t n = lzma_enc_room(e) < len - done ? lzma_enc_room(e) : len - done;
    ok = lzma_enc_write(e, patch + done, n);
    done += (uint32_t)n;
  }
  ok = ok && lzma_enc_finish(e);
  free(mem);
  return ok ? o.len : 0;
}

static uint32_t env_u32(const char *name, uint32_t otherwise)
{
  const char *v = getenv(name);
  return v != NULL && *v != '\0' ? (uint32_t)strtoul(v, NULL, 0) : otherwise;
}

static void random_changes_stay_in_bounds(const char *of, uint32_t seed, uint32_t rounds)
{
  static uint8_t bad[sizeof s_fpz];
  uint32_t asked = env_u32("FUZZ_ROUNDS", 0);
  bool fuzzing = asked != 0;
  if (fuzzing) {
    if (s_failures != 0) {
      return;
    }
    rounds = strcmp(of, "signed") == 0 ? asked / 2 : asked - asked / 2;
  }
  seed = env_u32("FUZZ_SEED", seed);
  s_change_rand = seed != 0 ? seed : 1;   // the generator never leaves 0
  uint32_t armed = 0, failed = 0, refused = 0, patches = 0, made[CHANGE_COUNT] = { 0 };
  read_patch();
  s_change_seed = seed;
  s_change_of = of;
  __sanitizer_set_death_callback(say_change);
  for (uint32_t i = 0; i < rounds; i++) {
    s_change_round = i;
    bool delta = (i & 1) != 0;
    uint32_t len = delta ? s_fpd_len : s_fpz_len;
    boot(false);
    install_image(s_romfs, s_romfs_len);
    memcpy(bad, delta ? s_fpd : s_fpz, len);
    uint32_t patched = delta && change_rnd() % 2 != 0 ? change_patch(bad, sizeof bad) : 0;
    if (patched != 0) {
      len = patched;
      patches++;
    }
    for (uint32_t k = patched != 0 ? 0 : 1 + change_rnd() % 2; k > 0; k--) {
      // Half are bytes changed: they reach furthest into the decoders.
      change_t change = change_rnd() % 2 != 0 ? CHANGE_BYTES : (change_t)(change_rnd() % CHANGE_COUNT);
      len = change_file(bad, len, sizeof bad, change);
      made[change]++;
    }
    int before = s_failures;
    slot_area_t a = area();
    uint32_t below = P - slot_area_pages(&a), file_at = below - pages_of(len);
    fw_slot_check_result_t r = transit_in(bad, len);
    if (r != REFUSED) {
      uint32_t size = le32(bad + 12);   // the bundle's, by the header
      for (uint32_t pg = 0; pg < P; pg++) {
        CHECK(!s_dl_touched[pg] || (pg >= file_at && pg < below) || (pg < file_at && (uint64_t)pg * PAGE < size));
      }
    }
    CHECK(r == REFUSED || r == FW_SLOT_CHECK_VERIFY_FAILED ||
          (r == FW_SLOT_CHECK_ARMED && memcmp(SLOT, s_fpk, s_fpk_len) == 0));
    CHECK(!s_z.active && s_z.segs == NULL && image_holds(s_romfs, s_romfs_len));
    CHECK(r == FW_SLOT_CHECK_ARMED || fw_slot_app_staged_size() == 0);
    if (s_failures != before) {
      say_change();
      printf("  its result: %d\n", (int)r);
      if (fuzzing) {
        break;
      }
    }
    armed += r == FW_SLOT_CHECK_ARMED;
    failed += r == FW_SLOT_CHECK_VERIFY_FAILED;
    refused += r == REFUSED;
    if (fuzzing && (i + 1) % 10000 == 0) {
      printf("  %u of %u changed files of the %s bundle (seed 0x%08x): %u refused, %u failed their check, %u whole\n",
             (unsigned)(i + 1), (unsigned)rounds, of, (unsigned)seed, (unsigned)refused, (unsigned)failed,
             (unsigned)armed);
      fflush(stdout);
    }
  }
  s_change_of = NULL;
  if (!fuzzing) {
    CHECK(failed > 0 && refused > 0 && patches > 0 && armed + failed + refused == rounds);
    for (int c = 0; c < CHANGE_COUNT; c++) {
      CHECK(made[c] > 0);
    }
  }
}

// Hand-made patches that run past what they may touch, each under a header and
// CRC-32 that hold (host/delta_vector.py): a difference one byte past the base,
// a move below its start, an extra past the bundle, a difference past the
// bundle, a number longer than 32 bits, and empty records past the longest
// patch its bundle allows. The patcher refuses each before it reads or writes
// outside, or works on without end, and the application is untouched.
static uint8_t s_bad[16 * 1024];
static uint32_t s_bad_len;

static void a_patch_past_its_bounds_is_refused(void)
{
  static const char *const why[] = {
    "past the base or the bundle", "past the base or the bundle", "past the base or the bundle",
    "past the base or the bundle", "corrupt", "longer than its bundle allows",
  };
  size_t n = 0;
  for (uint32_t at = 0; at + 4 <= s_bad_len; n++) {
    uint32_t len = (uint32_t)s_bad[at] | (uint32_t)s_bad[at + 1] << 8 | (uint32_t)s_bad[at + 2] << 16 |
                   (uint32_t)s_bad[at + 3] << 24;
    at += 4;
    CHECK(len <= s_bad_len - at && n < sizeof why / sizeof why[0]);
    if (len > s_bad_len - at || n >= sizeof why / sizeof why[0]) {
      return;
    }
    boot(false);
    install_image(s_romfs, s_romfs_len);
    fw_slot_check_result_t r = transit_in(s_bad + at, len);
    if (r != FW_SLOT_CHECK_VERIFY_FAILED || strstr(fw_slot_expand_why(), why[n]) == NULL) {
      printf("  hand-made patch %zu: result %d, why \"%s\"\n", n, (int)r, fw_slot_expand_why());
    }
    CHECK(r == FW_SLOT_CHECK_VERIFY_FAILED && strstr(fw_slot_expand_why(), why[n]) != NULL);
    CHECK(fw_slot_app_staged_size() == 0 && !s_z.active && s_z.segs == NULL && image_holds(s_romfs, s_romfs_len));
    at += len;
  }
  CHECK(n == sizeof why / sizeof why[0]);
}

// A record a core before transit files wrote (no src_id) is still read: the
// staged image it names is restored, and a commit's reset still claimed.
static void a_record_before_transit_files_is_read(void)
{
  boot(false);
  CHECK(download(FW_IMAGE_APP, 3, false) == 3);
  CHECK(check(FW_IMAGE_APP, 0.0f, 3));
  fw_slot_stage_record(FW_IMAGE_APP, 0.0f, crc32_update(0, SLOT, 3 * PAGE), 3 * PAGE);
  CHECK(s_staged_len == STAGED_NV_V1_LEN);   // no transit file: the older cores' record
  s_staged_len = STAGED_NV_V1_LEN;   // as the older core wrote it
  memset(&s_staged, 0, sizeof s_staged);
  fw_slot_restore_staged();
  drain_timer();
  CHECK(fw_slot_app_staged_size() == 3 * PAGE);
}

// A boot with the record a staging of @p target and @p version left in NV:
// the core's commit of it never installed. Returns the record's length.
static size_t boot_with_record(fw_image_target_t target, float version)
{
  boot(false);
  fw_slot_stage_record(target, version, 1, 65 * PAGE);
  size_t len = s_staged_len;
  boot(true);
  s_staged_len = len;
  return len;
}

// A core that took its trial back drops its cut-short commit's staged record
// (fw_slot_drop_staged()), and nothing else: not a record of another version
// or another image, nor one a writer staged since the boot. A delete that
// fails leaves the record and returns false, to be asked again.
static void a_take_back_drops_only_its_own_commit(void)
{
  boot_with_record(FW_IMAGE_MAIN, 2.5f);
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == 0);   // the commit's own: deleted

  size_t len = boot_with_record(FW_IMAGE_MAIN, 2.6f);
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == len);   // another version: kept

  len = boot_with_record(FW_IMAGE_COPROC, 2.5f);
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == len);   // another image of that number: kept

  boot_with_record(FW_IMAGE_CORE_D, 2.5f);
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == 0);   // the commit's core as a delta: deleted

  boot_with_record(FW_IMAGE_MAIN, 2.5f);
  s_staged_len = STAGED_NV_V1_LEN - 1;   // a length no core writes
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == STAGED_NV_V1_LEN - 1);   // not the commit's: kept, given up

  boot_with_record(FW_IMAGE_MAIN, 2.5f);
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, 2, 65 * PAGE);   // a writer staged it again this boot
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len != 0);    // kept

  boot(false);
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == 0);   // nothing staged: nothing to drop

  len = boot_with_record(FW_IMAGE_MAIN, 2.5f);
  s_staged_delete_fails = true;
  CHECK(!fw_slot_drop_staged(2.5f) && s_staged_len == len);   // not deleted: asked again
  s_staged_delete_fails = false;
  CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == 0);
}

// The drop runs while the boot's restore waits to check the record again (its
// check could not be scheduled). A delete that fails keeps that retry: with no
// drop after it (a confirm gives the drop up), the poll checks the record and
// arms it. A drop that lands leaves the retry nothing, so nothing is armed.
static void a_failed_drop_keeps_the_restores_retry(bool deletes)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, crc32_update(0, SLOT, 65 * PAGE), 65 * PAGE);
  size_t len = s_staged_len;
  boot(true);
  s_staged_len = len;
  fill_queue();
  s_timer_refuse = true;
  fw_slot_restore_staged();
  s_timer_refuse = false;
  run_posts();
  CHECK(s_restore_again && !fw_slot_check_pending());
  s_staged_delete_fails = !deletes;
  CHECK(fw_slot_drop_staged(2.5f) == deletes);
  CHECK(s_restore_again == !deletes && s_staged_len == (deletes ? 0 : len));
  s_staged_delete_fails = false;
  fw_slot_poll();
  drain_timer();
  CHECK(fw_slot_armed_version() == (deletes ? 0.0f : 2.5f) && !fw_slot_check_pending());
  // Another writer takes the slot from a record that will not go: the retry
  // ends, and never checks what that writer is writing.
  boot(true);
  s_staged_len = len;
  s_restore_again = true;
  s_staged_delete_fails = true;
  CHECK(fw_slot_begin(FW_IMAGE_MAIN, 65 * PAGE));
  fw_slot_poll();
  CHECK(!fw_slot_check_pending() && !s_restore_again);
}

// The boot's restore comes while the trial's drop is still owed (its delete
// fails for seconds): the record is not checked, so its image is not armed. The
// drop that lands leaves nothing to restore; one given up (a confirm) leaves
// the record, which the poll then checks and arms.
static void a_restore_waits_for_the_trials_drop(bool lands)
{
  boot(false);
  download(FW_IMAGE_MAIN, 65, false);
  CHECK(check(FW_IMAGE_MAIN, 2.5f, 65));
  fw_slot_stage_record(FW_IMAGE_MAIN, 2.5f, crc32_update(0, SLOT, 65 * PAGE), 65 * PAGE);
  size_t len = s_staged_len;
  boot(true);
  s_staged_len = len;
  s_drop_owed = s_staged_delete_fails = true;
  CHECK(!fw_slot_drop_staged(2.5f));
  fw_slot_restore_staged();
  for (int i = 0; i < 3; i++) {
    fw_slot_poll();
    drain_timer();
    CHECK(!fw_slot_check_pending() && fw_slot_armed_version() == 0.0f && s_staged_len == len);
  }
  s_staged_delete_fails = false;
  if (lands) {
    CHECK(fw_slot_drop_staged(2.5f) && s_staged_len == 0);
  }
  s_drop_owed = false;
  fw_slot_poll();
  drain_timer();
  CHECK(fw_slot_armed_version() == (lands ? 0.0f : 2.5f) && !fw_slot_check_pending());
}

// A record that never reads, while NV still deletes: the drop cannot tell whose
// it is, so the restore, which clears any such record, does not wait for it.
static void a_record_that_does_not_read_ends_the_wait(void)
{
  boot_with_record(FW_IMAGE_MAIN, 2.5f);
  s_drop_owed = s_staged_unreadable = true;
  CHECK(!fw_slot_drop_staged(2.5f) && s_staged_len != 0);
  fw_slot_restore_staged();
  CHECK(s_staged_len == 0 && !s_restore_again && fw_slot_drop_staged(2.5f));
  s_drop_owed = s_staged_unreadable = false;
}

// ----------------------------------------- a core as a delta (core_z.c)
//
// Two synthetic cores of about 400 KB and the delta between them, as the
// gateway writes it (core_delta.py, by host/core_vector.py), with the deltas
// the node must refuse. The running core is the case's base (s_core_image).
// The goal is v2.6 from v2.5.

#define CD_GOAL 2.6f

static uint8_t *s_cd_base, *s_cd_image, *s_cd_gbd;
static uint32_t s_cd_base_len, s_cd_image_len, s_cd_gbd_len;
enum {
  CD_BAD_OTHER_BASE,
  CD_BAD_CORRUPT,
  CD_BAD_TRUNCATED,
  CD_BAD_SHA,
  CD_BAD_ADDRESS,
  CD_BAD_PRODUCT,
  CD_BAD_NO_FIT,
  CD_BAD_NO_FIT_BASE,
  CD_BAD_COUNT
};
static const char *s_cd_bad_path;
// The larger pair (core-big.gbds) and the pair with a run of 0xFF
// (core-gap.gbds), each: base, image, delta.
static uint8_t *s_big_file, *s_big_base, *s_big_image, *s_big_gbd;
static uint32_t s_big_base_len, s_big_image_len, s_big_gbd_len;
static uint8_t *s_gap_file, *s_gap_base, *s_gap_image, *s_gap_gbd;
static uint32_t s_gap_base_len, s_gap_image_len, s_gap_gbd_len;

static uint8_t *read_whole(const char *path, uint32_t *len);

static bool pair_split(const char *path, uint8_t **file_out, uint8_t **base, uint32_t *base_len, uint8_t **image, uint32_t *image_len,
                       uint8_t **gbd, uint32_t *gbd_len)
{
  uint32_t len, at = 0;
  uint8_t **out[] = { base, image, gbd };
  uint32_t *out_len[] = { base_len, image_len, gbd_len };
  uint8_t *file = read_whole(path, &len);
  *file_out = file;
  for (int k = 0; k < 3; k++) {
    if (file == NULL || at + 4 > len) {
      return false;
    }
    uint32_t n = (uint32_t)file[at] | (uint32_t)file[at + 1] << 8 | (uint32_t)file[at + 2] << 16 |
                 (uint32_t)file[at + 3] << 24;
    at += 4;
    if (n > len - at) {
      return false;
    }
    *out[k] = file + at;
    *out_len[k] = n;
    at += n;
  }
  return at == len;
}
static uint8_t *s_cd_bad_file;
static const uint8_t *s_cd_bad[CD_BAD_COUNT];
static uint32_t s_cd_bad_len[CD_BAD_COUNT];

static uint8_t *read_whole(const char *path, uint32_t *len)
{
  *len = 0;
  FILE *f = fopen(path, "rb");
  if (f == NULL) {
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = malloc(n > 0 ? (size_t)n : 1u);
  if (buf != NULL && fread(buf, 1, (size_t)n, f) == (size_t)n) {
    *len = (uint32_t)n;
  }
  fclose(f);
  return buf;
}

static bool cd_bad_split(void)
{
  uint32_t len, at = 0;
  s_cd_bad_file = read_whole(s_cd_bad_path, &len);
  for (int k = 0; k < CD_BAD_COUNT; k++) {
    if (s_cd_bad_file == NULL || at + 4 > len) {
      return false;
    }
    uint32_t n = le32(s_cd_bad_file + at);
    at += 4;
    if (n > len - at) {
      return false;
    }
    s_cd_bad[k] = s_cd_bad_file + at;
    s_cd_bad_len[k] = n;
    at += n;
  }
  return at == len;
}

// The check's timer (fw_slot.c's s_check_timer): started and not yet run.
static bool check_timer_pending(void)
{
  return s_check_timer != NULL && ((fake_timer_t *)s_check_timer)->pending;
}

// The check's timer run once, as when it fires.
static void fire_check_timer(void)
{
  ((fake_timer_t *)s_check_timer)->pending = false;
  check_timer_cb(NULL);
}

// The commit's reboots since cd_node(): made, or due.
static int s_reboots_at_node;

static int reboots_posted(void)
{
  return s_reboots - s_reboots_at_node + (s_reboot_ms != 0 ? 1 : 0);
}

// A node running the base core v2.5 with v2.6 its goal, and an application of
// @p app_pages pages at the slot's top (0 for none).
static node_properties_t *cd_node(uint32_t app_pages)
{
  boot(false);
  fetch_reset();
  s_core_image = s_cd_base;
  node_properties_t *w = features_get_node();
  w->fwMainCur = 2.5f;
  w->fwMainSet = CD_GOAL;   /* NV-WRITE-OK: the test is the gateway setting the goal */
  if (app_pages != 0) {
    install(app_pages, false, 0xA1);
  }
  s_lost = s_restarts = 0;
  s_bootload_sets = 0;
  s_reboots_at_node = s_reboots;
  return w;
}

// The delta through the slot as a unicast fetch writes it, then its check:
// the outcome, or -1 when the slot refused the download's begin and -2 when it
// refused its first block.
static int cd_in(const uint8_t *file, uint32_t len)
{
  s_checked = FW_SLOT_CHECK_CRC_MISMATCH;
  if (!fw_slot_begin(FW_IMAGE_CORE_D, len)) {
    return -1;
  }
  for (uint32_t at = 0; at < len; at += 1024) {
    uint8_t buf[1024];
    uint32_t n = len - at < 1024 ? len - at : 1024;
    memcpy(buf, file + at, n);
    uint32_t w = (n + 3u) & ~3u;
    memset(buf + n, 0xFF, w - n);
    if (!fw_slot_write_at(at, buf, w)) {
      return -2;
    }
  }
  CHECK(fw_slot_check_start(FW_IMAGE_CORE_D, CD_GOAL, len, crc32_update(0, file, len), on_checked));
  drain_timer();
  return (int)s_checked;
}

// The good delta downloaded, checked and staged as fw_fetch.c stages it.
static bool cd_armed(void)
{
  bool ok = cd_in(s_cd_gbd, s_cd_gbd_len) == FW_SLOT_CHECK_ARMED;
  if (ok) {
    fw_slot_stage_record(FW_IMAGE_CORE_D, CD_GOAL, crc32_update(0, s_cd_gbd, s_cd_gbd_len), s_cd_gbd_len);
  }
  memset(s_dl_touched, 0, sizeof s_dl_touched);
  return ok;
}

// Run the check's slices until it ends, or until it reaches @p stop and has
// run @p more slices from there. The VM starts again at once when it is
// restarted, running nothing (_boot.py says so).
static void run_check(check_phase_t stop, int more)
{
  s_stop_phase = stop;
  bool reached = false;
  for (int guard = 0; check_timer_pending() && guard < 1000000; guard++) {
    reached = reached || (stop != CHECK_IDLE && s_check.phase == stop);
    if (reached && more-- <= 0) {
      break;
    }
    fire_check_timer();
    if (s_vm.restart_pending) {
      s_vm.restart_pending = false;
      app_area_running(false);
    }
  }
  s_stop_phase = CHECK_IDLE;
}

// A power-on with NV and the slot kept, the staged record included.
static void power_on(void)
{
  size_t staged = s_staged_len;
  boot(true);
  s_staged_len = staged;
  s_core_image = s_cd_base;
  features_get_node()->fwMainCur = 2.5f;
  features_get_node()->fwMainSet = CD_GOAL;   /* NV-WRITE-OK: the test is the gateway setting the goal */
}

static staged_nv_t staged_rec(void)
{
  staged_nv_t rec;
  memset(&rec, 0, sizeof rec);
  memcpy(&rec, s_staged_nv, s_staged_len < sizeof rec ? s_staged_len : sizeof rec);
  return rec;
}

// The GBL at the slot's start: its length when its tags run from a header tag
// to an end tag whose CRC-32 holds, else 0.
static uint32_t slot_gbl_len(void)
{
  if (le32(SLOT) != GBL_TAG_ID_HEADER) {
    return 0;
  }
  for (uint32_t at = 0; at + 8u <= LAYOUT_SLOT_SIZE;) {
    uint32_t id = le32(SLOT + at), len = le32(SLOT + at + 4);
    if (id == GBL_TAG_ID_END) {
      return len == 4 && at + 12u <= LAYOUT_SLOT_SIZE && crc32_update(0, SLOT, at + 8u) == le32(SLOT + at + 8)
                 ? at + 12u
                 : 0;
    }
    if ((id != GBL_TAG_ID_HEADER && id != GBL_TAG_ID_APPLICATION && id != GBL_TAG_ID_PROG_LZMA) ||
        len > LAYOUT_SLOT_SIZE - at - 8u) {
      return 0;
    }
    at += 8u + len;
  }
  return 0;
}

// With s_cd_no_heap, the rebuild's encoder memory is refused (core_z.c's
// CORE_Z_MALLOC), as a heap that cannot give it.
static bool s_cd_no_heap;
void *core_z_test_malloc(size_t size)
{
  return s_cd_no_heap ? NULL : malloc(size);
}

static void *cd_alloc(ISzAllocPtr p, size_t size)
{
  (void)p;
  return malloc(size);
}

static void cd_free(ISzAllocPtr p, void *address)
{
  (void)p;
  free(address);
}

// The slot's GBL as the bootloader reads it: the delta's head, then one LZMA
// program tag at the core's address that the SDK's decoder expands to exactly
// the target image, ending on the end mark.
static bool slot_gbl_is_the_image(void)
{
  uint32_t head_len = s_cd_gbd[5];
  const uint8_t *tag = SLOT + head_len;
  if (memcmp(SLOT, s_cd_gbd + CORE_DELTA_FIXED_LEN, head_len) != 0 || le32(tag) != GBL_TAG_ID_PROG_LZMA ||
      le32(tag + 8) != LAYOUT_CORE_BASE || le32(tag + 17) != s_cd_image_len || le32(tag + 21) != 0) {
    return false;
  }
  uint32_t stream_len = le32(tag + 4) - GBL_LZMA_PREFIX_LEN;
  static const ISzAlloc alloc = { cd_alloc, cd_free };
  uint8_t *out = malloc(s_cd_image_len + 16u);
  SizeT out_len = s_cd_image_len + 16u, in_len = stream_len;
  ELzmaStatus status;
  SRes r = LzmaDecode(out, &out_len, tag + 8 + GBL_LZMA_PREFIX_LEN, &in_len, tag + 12, LZMA_PROPS_SIZE, LZMA_FINISH_END,
                      &status, &alloc);
  bool ok = r == SZ_OK && status == LZMA_STATUS_FINISHED_WITH_MARK && in_len == stream_len &&
            out_len == s_cd_image_len && memcmp(out, s_cd_image, s_cd_image_len) == 0 &&
            head_len + 8u + GBL_LZMA_PREFIX_LEN + stream_len + 12u == slot_gbl_len();
  free(out);
  return ok;
}

static bool page_erased(uint32_t page)
{
  for (uint32_t i = 0; i < PAGE; i++) {
    if (SLOT[page * PAGE + i] != 0xFF) {
      return false;
    }
  }
  return true;
}

// The good delta arms with its 24-byte record naming where it lies, and its
// commit leaves an LZMA GBL of the target image and posts the install. Beneath
// an application of 60 pages the GBL reaches into its place: the commit takes
// it, moves the delta to the slot's top, and the application is lost; with
// none the delta stays where it came. With @p running the application runs
// (_boot.py has said so) until the take restarts the VM without it.
static void a_core_delta_arms_and_commits(uint32_t app_pages, bool running)
{
  node_properties_t *w = cd_node(app_pages);
  app_area_running(running);
  CHECK(cd_armed());
  uint32_t crc = crc32_update(0, s_cd_gbd, s_cd_gbd_len);
  uint32_t below = P - app_pages;
  staged_nv_t rec = staged_rec();
  CHECK(s_staged_len == 24 && sizeof(staged_nv_t) == 24);
  CHECK(rec.target == FW_IMAGE_CORE_D && rec.version == CD_GOAL && rec.image_id == crc && rec.size == s_cd_gbd_len &&
        rec.at == (below - pages_of(s_cd_gbd_len)) * PAGE && rec.src_id == 0);
  CHECK(w->fwMainSta == FW_OTA_ARMED && w->fwMainArm == CD_GOAL && fw_slot_armed_version() == CD_GOAL);
  CHECK(!fw_slot_delta_refused(CD_GOAL) && !s_core_delta_set && fw_slot_delta_wanted(CD_GOAL));
  CHECK(slot_gbl_len() == 0);
  // Nothing writes the slot while it is armed.
  CHECK(!fw_slot_begin(FW_IMAGE_APP, PAGE));

  w->fwMainCmt = CD_GOAL;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  CHECK(fw_slot_committing() && w->fwMainSta == FW_OTA_COMMITTING && s_staged_len == 0);
  CHECK(fw_slot_delta_refused(CD_GOAL) && s_core_delta_set && s_fg_delta == CD_GOAL);
  CHECK(s_running == running);
  CHECK(!fw_slot_begin(FW_IMAGE_APP, PAGE) && !fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);

  uint32_t gbl_len = slot_gbl_len();
  CHECK(gbl_len != 0 && slot_gbl_is_the_image());
  rec = staged_rec();
  CHECK(s_staged_len == 16 && rec.target == FW_IMAGE_MAIN && rec.version == CD_GOAL && rec.size == gbl_len &&
        rec.image_id == crc32_update(0, SLOT, gbl_len));
  CHECK(s_bootload_sets == 1 && reboots_posted() == 1);   // set to bootload, the reboot posted
  CHECK(fw_slot_committing() && w->fwMainSta == FW_OTA_COMMITTING && !fw_slot_check_pending());
  slot_area_t a = area();
  if (app_pages != 0) {
    CHECK(a.image == 0 && s_nv.image == 0 && s_lost == 1 && s_restarts == 1 && !s_running);
    CHECK(s_dl_touched[P - 1]);   // the delta moved to the slot's top
  } else {
    CHECK(a.image == 0 && s_lost == 0 && s_restarts == 0);
    for (uint32_t pg = pages_of(gbl_len); pg < P - pages_of(s_cd_gbd_len); pg++) {
      CHECK(!s_dl_touched[pg]);
    }
  }
  // The reboot that is due is made, once, by the poll.
  int made = s_reboots;
  poll_reboot();
  CHECK(s_reboots == made + 1 && reboots_posted() == 1);
}

// A delta to a core this one is not (another address, another board's
// product) is refused at its first block: nothing is written or armed.
static void a_core_delta_refused_at_its_first_block(void)
{
  int bad[] = { CD_BAD_ADDRESS, CD_BAD_PRODUCT };
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    node_properties_t *w = cd_node(0);
    memset(s_dl_touched, 0, sizeof s_dl_touched);
    CHECK(cd_in(s_cd_bad[bad[i]], s_cd_bad_len[bad[i]]) == -2);
    for (uint32_t pg = 0; pg < P; pg++) {
      CHECK(!s_dl_touched[pg]);
    }
    CHECK(w->fwMainArm == 0.0f && fw_slot_armed_version() == 0.0f && s_staged_len == 0 && w->fwMainSta != FW_OTA_ERROR);
  }
}

// A delta from another base fails the check before the dry run: nothing is
// armed, no error is reported (the goal fetches the GBL), and the latch is
// not set by the check itself.
static void a_core_delta_from_another_base(void)
{
  node_properties_t *w = cd_node(0);
  CHECK(cd_in(s_cd_bad[CD_BAD_OTHER_BASE], s_cd_bad_len[CD_BAD_OTHER_BASE]) == FW_SLOT_CHECK_VERIFY_FAILED);
  CHECK(s_cd_why != NULL && strstr(s_cd_why, "base") != NULL);
  CHECK(w->fwMainArm == 0.0f && fw_slot_armed_version() == 0.0f && w->fwMainSta != FW_OTA_ERROR);
  CHECK(w->fwMainSta == FW_OTA_DOWNLOADING && s_staged_len == 0 && !fw_slot_delta_refused(CD_GOAL));
  // The good delta's check over a running core one byte off says the same.
  uint8_t *off = malloc(s_cd_base_len);
  memcpy(off, s_cd_base, s_cd_base_len);
  off[s_cd_base_len / 3] ^= 0x01;
  cd_node(0);
  s_core_image = off;
  CHECK(cd_in(s_cd_gbd, s_cd_gbd_len) == FW_SLOT_CHECK_VERIFY_FAILED && !fw_slot_delta_refused(CD_GOAL));
  free(off);
}

// A stream corrupted under a CRC-32 that holds, one cut short, a header whose
// image SHA-256 is not the image's, and one whose rebuilt GBL would not fit
// beside it: each fails the dry run, which writes nothing, and the latch
// names the goal.
static void a_core_delta_that_fails_its_dry_run(void)
{
  struct {
    int bad;
    const char *why;
  } cases[] = {
    { CD_BAD_CORRUPT, "" },
    { CD_BAD_TRUNCATED, "" },
    { CD_BAD_SHA, "SHA-256" },
    { CD_BAD_NO_FIT, "no room" },
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    node_properties_t *w = cd_node(0);
    if (cases[i].bad == CD_BAD_NO_FIT) {
      s_core_image = s_cd_bad[CD_BAD_NO_FIT_BASE];
    }
    int r = cd_in(s_cd_bad[cases[i].bad], s_cd_bad_len[cases[i].bad]);
    if (r != FW_SLOT_CHECK_VERIFY_FAILED || s_cd_why == NULL || strstr(s_cd_why, cases[i].why) == NULL) {
      printf("  core delta case %zu: result %d, why \"%s\"\n", i, r, s_cd_why != NULL ? s_cd_why : "");
    }
    CHECK(r == FW_SLOT_CHECK_VERIFY_FAILED && s_cd_why != NULL && strstr(s_cd_why, cases[i].why) != NULL);
    CHECK(fw_slot_delta_refused(CD_GOAL) && s_core_delta_set && !fw_slot_delta_wanted(CD_GOAL));
    CHECK(w->fwMainArm == 0.0f && fw_slot_armed_version() == 0.0f && w->fwMainSta != FW_OTA_ERROR && s_staged_len == 0);
    CHECK(!fw_slot_check_pending() && slot_gbl_len() == 0 && page_erased(0));
    CHECK(fw_slot_begin(FW_IMAGE_MAIN, PAGE));   // the slot takes the GBL's download
  }
}

// A core delta's step makes no more of the image than it asks for, though one
// patch byte of a copy makes one image byte: so its cost is the step's.
static uint32_t s_flat_out;
static bool flat_out(uint32_t offset, const uint8_t *buf, size_t len)
{
  (void)buf;
  s_flat_out = offset + (uint32_t)len;
  return true;
}

static void a_core_delta_step_makes_what_it_asks(void)
{
  core_delta_t d;
  CHECK(cd_header_ok(s_cd_gbd, s_cd_gbd_len, &d));
  s_flat_out = 0;
  CHECK(bundle_z_begin_flat(s_cd_gbd, s_cd_gbd_len, &d.stream, flat_out, s_cd_base, d.stream.base_len));
  uint32_t steps = 0, over = 0, was = 0;
  bundle_z_status_t r;
  do {
    r = bundle_z_step(256);
    steps++;
    // Written in whole buffers of 256: a step of at most 256 B fills one.
    if (r == BUNDLE_Z_MORE && s_flat_out - was > 256u) {
      over++;
    }
    was = s_flat_out;
  } while (r == BUNDLE_Z_MORE && steps < 100000);
  CHECK(r == BUNDLE_Z_DONE && s_flat_out == d.stream.size);
  CHECK(over == 0);
  if (over != 0) {
    printf("  delta steps: %lu of %lu made more than 256 B each\n", (unsigned long)over, (unsigned long)steps);
  }
}

// Every slice of a core delta's dry run and commit ends inside its 20 ms when
// each step costs 7: it takes a step only while half again the longest so far
// still fits, so two, never the third that would end at 21.
static void a_core_delta_slice_ends_inside_its_budget(void)
{
  node_properties_t *w = cd_node(60);
  s_tick_cost = 7;
  bool armed = cd_armed();
  uint32_t dry_ms = s_stats.longest_ms;
  CHECK(armed && dry_ms != 0 && dry_ms <= CHECK_SLICE_MS);
  w->fwMainCmt = CD_GOAL;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);
  s_tick_cost = 1;
  CHECK(s_bootload_sets == 1 && slot_gbl_is_the_image());
  CHECK(s_stats.longest_ms != 0 && s_stats.longest_ms <= CHECK_SLICE_MS);
  if (dry_ms > CHECK_SLICE_MS || s_stats.longest_ms > CHECK_SLICE_MS) {
    printf("  slices: the dry run's longest %lu, the commit's %lu\n", (unsigned long)dry_ms,
           (unsigned long)s_stats.longest_ms);
  }
}

// A core with a 96 KB run of 0xFF (core-gap.gbds): a few bytes of the stream
// the encoder makes stand for the whole run, and still no step of the dry run
// has its checking decoder expand more than the step's bytes and one of its
// buffers (core_z.c's CHECK_OUT, 768 B).
static void a_core_delta_dry_run_expands_a_step_at_a_time(void)
{
  if (s_gap_gbd == NULL) {
    return;
  }
  core_delta_t d;
  CHECK(core_delta_parse(s_gap_gbd, s_gap_gbd_len, &d) && d.stream.size == s_gap_image_len);
  CHECK(core_z_begin(s_gap_gbd, s_gap_gbd_len, &d, s_gap_base, NULL, 0, 0));
  uint32_t before = 0, most = 0, steps = 0;
  core_z_status_t st;
  do {
    st = core_z_step(CD_STEP_BYTES);
    uint32_t now = core_z_checked();
    if (now - before > most) {
      most = now - before;
    }
    before = now;
  } while (st == CORE_Z_MORE && ++steps < 10000000u);
  CHECK(st == CORE_Z_DONE && core_z_checked() == s_gap_image_len);
  CHECK(most <= CD_STEP_BYTES + 768u);
  if (most > CD_STEP_BYTES + 768u) {
    printf("  the dry run's checking decoder expanded %lu B in one step\n", (unsigned long)most);
  }
}

// A reset at every phase of the commit, at its first step and a slice into
// it, and just after the end tag before the install: the next boot finds no
// staged record, the latch set (the goal fetches the GBL), no GBL the
// bootloader would take but the whole one after the end tag, nothing set to
// bootload, and the application's area within its rules, the application
// itself whole wherever the record still names it.
static void a_reset_anywhere_in_a_core_delta_commit(void)
{
  static const check_phase_t phases[] = {
    CHECK_CD_TAKE, CHECK_CD_COPY, CHECK_CD_COPY_CRC, CHECK_CD_ERASE, CHECK_CD_WRITE,
    CHECK_CD_READBACK, CHECK_CD_END, CHECK_CRC,
  };
  for (size_t i = 0; i < sizeof phases / sizeof phases[0]; i++) {
    for (int more = 0; more < 2; more++) {
      node_properties_t *w = cd_node(60);
      CHECK(cd_armed());
      CHECK(fw_slot_commit_if_armed(CD_GOAL));
      run_check(phases[i], more);
      if (s_check.phase != phases[i] && more == 0) {
        printf("  reset case %zu: phase %d, not %d\n", i, (int)s_check.phase, (int)phases[i]);
      }
      CHECK(more != 0 || s_check.phase == phases[i]);
      CHECK(s_bootload_sets == 0 && reboots_posted() == 0 && fw_slot_committing());
      // The end tag is written once the GBL's own check (its CRC-32) begins.
      bool ended = s_check.phase >= CHECK_CRC && s_check.phase <= CHECK_VERIFY;

      power_on();
      fw_slot_restore_staged();
      drain_timer();
      CHECK(s_staged_len == 0 && s_staged.image_id == 0 && fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f);
      CHECK(fw_slot_delta_refused(CD_GOAL) && !fw_slot_delta_wanted(CD_GOAL));
      CHECK((slot_gbl_len() != 0) == ended);
      CHECK(!ended || slot_gbl_is_the_image());
      CHECK(s_bootload_sets == 0 && reboots_posted() == 0);
      slot_area_t a = area();
      CHECK(slot_area_ok(&a, P) && area_eq(&s_nv, a.image, a.copy, a.copy_top));
      if (a.image != 0) {
        CHECK(a.image == 60 && image_is(0xA1));
        for (uint32_t pg = P - a.image; pg < P; pg++) {
          CHECK(!s_dl_touched[pg]);
        }
      }
      CHECK(fw_slot_begin(FW_IMAGE_MAIN, PAGE));   // the GBL's download may begin
    }
  }
}

// The commit fails, and ends with nothing installed: the slot's first page
// erased, no end tag, fwMainSta back to DOWNLOADING for the GBL's fetch,
// fwMainCmt cleared, the application's place free to install again.
static void cd_failed(node_properties_t *w)
{
  CHECK(page_erased(0) && slot_gbl_len() == 0);
  CHECK(w->fwMainSta == FW_OTA_DOWNLOADING && w->fwMainErr == FW_OTA_ERR_NONE && w->fwMainCmt == 0.0f && w->fwMainArm == 0.0f);
  CHECK(!fw_slot_committing() && !fw_slot_rebooting());
  CHECK(!fw_slot_check_pending() && fw_slot_armed_version() == 0.0f && s_staged_len == 0);
  CHECK(fw_slot_delta_refused(CD_GOAL) && s_bootload_sets == 0 && reboots_posted() == 0);
  CHECK(s_take_at == 0 && !s_released);
  CHECK(app_area_place(PAGE, false) == APP_AREA_OK);
  app_area_done();
  CHECK(fw_slot_begin(FW_IMAGE_MAIN, PAGE));
}

// A byte of the GBL changed in flash before its read-back, a page erase that
// fails, a write that fails: each takes the failure path.
static void a_core_delta_commit_that_fails(void)
{
  struct {
    check_phase_t at;
    int erase_fail, write_fail;
  } cases[] = {
    { CHECK_CD_READBACK, 0, 0 },
    { CHECK_CD_ERASE, 2, 0 },
    { CHECK_CD_WRITE, 0, 3 },
    { CHECK_CD_COPY, 0, 1 },
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    node_properties_t *w = cd_node(60);
    CHECK(cd_armed());
    w->fwMainCmt = CD_GOAL;
    CHECK(fw_slot_commit_if_armed(CD_GOAL));
    run_check(cases[i].at, 0);
    CHECK(s_check.phase == cases[i].at);
    if (cases[i].at == CHECK_CD_READBACK) {
      SLOT[s_cd_gbd[5] + 8u + GBL_LZMA_PREFIX_LEN + 5000u] ^= 0x10;
    }
    s_btl_erase_fail = cases[i].erase_fail;
    s_btl_write_fail = cases[i].write_fail;
    run_check(CHECK_IDLE, 0);
    cd_failed(w);
  }
  // The VM does not start again without the application within 30 s.
  node_properties_t *w = cd_node(60);
  CHECK(cd_armed());
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  for (int k = 0; k < 3; k++) {
    fire_check_timer();
  }
  CHECK(s_check.phase == CHECK_CD_TAKE && s_vm.restart_pending && area().image == 0);
  s_now_ms += CD_TAKE_WAIT_MS + 1u;
  fire_check_timer();
  CHECK(s_cd_why != NULL && strstr(s_cd_why, "busy") != NULL);
  s_vm.restart_pending = false;
  cd_failed(w);
  CHECK(!s_dl_touched[P - 1]);   // nothing written in the application's place
}

// A core delta's commit whose trial record does not write, once the rebuilt
// GBL has taken the application's place: no reboot, the node reports why, and
// the place is given back, so an application can be installed again.
static void a_core_delta_commit_whose_trial_does_not_save(void)
{
  node_properties_t *w = cd_node(60);
  CHECK(cd_armed());
  w->fwMainCmt = CD_GOAL;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  s_vm.restart_pending = false;
  s_trial_unsaved = true;
  run_check(CHECK_IDLE, 0);
  s_trial_unsaved = false;
  CHECK(s_bootload_sets == 1 && reboots_posted() == 0);
  int made = s_reboots;
  poll_reboot();
  CHECK(s_reboots == made && !fw_slot_committing());
  CHECK(w->fwMainSta == FW_OTA_ERROR && w->fwMainErr == FW_OTA_ERR_WRITE);
  CHECK(area().image == 0 && s_lost == 1);   // the application was given up for the GBL
  CHECK(app_area_place(PAGE, false) != APP_AREA_BUSY);
}

// A core delta's commit whose next slice neither the timer nor AppMain's
// queue takes, at its start and partway through its rebuild: the commit
// fails as any failed rebuild does, rather than sit at COMMITTING.
static void a_core_delta_commit_that_cannot_be_scheduled(void)
{
  node_properties_t *w = cd_node(60);
  CHECK(cd_armed());
  w->fwMainCmt = CD_GOAL;
  fill_queue();
  s_timer_refuse = true;
  CHECK(!fw_slot_commit_if_armed(CD_GOAL));
  s_timer_refuse = false;
  run_posts();
  CHECK(s_cd_why != NULL && strstr(s_cd_why, "scheduled") != NULL);
  cd_failed(w);

  w = cd_node(60);
  CHECK(cd_armed());
  w->fwMainCmt = CD_GOAL;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_CD_WRITE, 2);
  CHECK(s_check.phase == CHECK_CD_WRITE && fw_slot_committing() && check_timer_pending());
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(!check_timer_pending());
  cd_failed(w);
}

// The preflight refuses while the application's area is busy (a trial) and
// while the USB session holds the slot: nothing changes, it stays armed, and
// a later commit goes ahead.
static void a_core_delta_commit_that_waits(void)
{
  node_properties_t *w = cd_node(60);
  CHECK(cd_armed());
  static uint8_t before[LAYOUT_SLOT_SIZE];
  memcpy(before, SLOT, LAYOUT_SLOT_SIZE);
  slot_area_t a0 = area();
  for (int k = 0; k < 2; k++) {
    s_trial = k == 0;
    fw_slot_hold(k == 1);
    CHECK(!fw_slot_commit_if_armed(CD_GOAL));
    s_trial = false;
    fw_slot_hold(false);
    CHECK(memcmp(before, SLOT, LAYOUT_SLOT_SIZE) == 0);
    slot_area_t a = area();
    CHECK(area_eq(&a, a0.image, a0.copy, a0.copy_top) && image_is(0xA1));
    CHECK(w->fwMainSta == FW_OTA_ARMED && w->fwMainArm == CD_GOAL && fw_slot_armed_version() == CD_GOAL);
    CHECK(s_staged_len == 24 && !fw_slot_committing() && !fw_slot_check_pending() && !fw_slot_delta_refused(CD_GOAL));
  }
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);
  CHECK(s_bootload_sets == 1 && slot_gbl_is_the_image());
}

// A commit whose rebuild cannot have its memory waits, armed, for a while;
// after 30 asks it gives the delta up: refused, disarmed, and the goal
// fetches the GBL. So does one asked rarely, after 5 minutes.
static void a_core_delta_commit_with_no_heap_gives_up(void)
{
  for (int slow = 0; slow < 2; slow++) {
    node_properties_t *w = cd_node(0);
    CHECK(cd_armed());
    s_cd_no_heap = true;
    uint32_t asks = slow ? 3u : 29u;
    for (uint32_t i = 0; i < asks; i++) {
      CHECK(!fw_slot_commit_if_armed(CD_GOAL));
      s_now_ms += slow ? 100000u : 1000u;
    }
    CHECK(fw_slot_armed_version() == CD_GOAL && !fw_slot_delta_refused(CD_GOAL));
    if (slow) {
      s_now_ms += 100000u;   // past 5 minutes since the first ask
    }
    CHECK(!fw_slot_commit_if_armed(CD_GOAL));
    s_cd_no_heap = false;
    CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && fw_slot_delta_refused(CD_GOAL));
    CHECK(!fw_slot_delta_wanted(CD_GOAL) && !fw_slot_committing() && s_bootload_sets == 0);
  }
  // Heap that comes back in time: the commit goes ahead.
  cd_node(0);
  CHECK(cd_armed());
  s_cd_no_heap = true;
  for (uint32_t i = 0; i < 10u; i++) {
    CHECK(!fw_slot_commit_if_armed(CD_GOAL));
    s_now_ms += 1000u;
  }
  s_cd_no_heap = false;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);
  CHECK(s_bootload_sets == 1 && slot_gbl_is_the_image());
}

// The latch is kept across a reboot, and a goal other than its version
// clears it.
static void the_core_delta_latch(void)
{
  cd_node(0);
  CHECK(cd_in(s_cd_bad[CD_BAD_CORRUPT], s_cd_bad_len[CD_BAD_CORRUPT]) == FW_SLOT_CHECK_VERIFY_FAILED);
  CHECK(fw_slot_delta_refused(CD_GOAL));
  power_on();
  CHECK(fw_slot_delta_refused(CD_GOAL) && !fw_slot_delta_wanted(CD_GOAL) && !fw_slot_delta_refused(2.7f));
  fw_slot_delta_forget_except(CD_GOAL);
  CHECK(fw_slot_delta_refused(CD_GOAL) && s_core_delta_set);
  fw_slot_delta_forget_except(2.7f);
  CHECK(!fw_slot_delta_refused(CD_GOAL) && !s_core_delta_set && fw_slot_delta_wanted(CD_GOAL));
  power_on();
  CHECK(!fw_slot_delta_refused(CD_GOAL));
  // A fetch of it that failed (ota_mgr.c) refuses it the same way.
  fw_slot_delta_refuse(CD_GOAL);
  power_on();
  CHECK(fw_slot_delta_refused(CD_GOAL));
  // A goal that reads 0 for a moment is no change of goal: the refusal stays.
  fw_slot_delta_goal_seen(0.0f, 1.5f);
  CHECK(fw_slot_delta_refused(CD_GOAL));
  fw_slot_delta_goal_seen(CD_GOAL, 1.5f);
  CHECK(fw_slot_delta_refused(CD_GOAL));
  // Nor is an enrollment in a multicast of the same version (a negative goal).
  fw_slot_delta_goal_seen(-CD_GOAL, 1.5f);
  CHECK(fw_slot_delta_refused(CD_GOAL));
  // Another goal forgets it, and so does the goal met.
  fw_slot_delta_goal_seen(2.7f, 1.5f);
  CHECK(!fw_slot_delta_refused(CD_GOAL));
  fw_slot_delta_refuse(CD_GOAL);
  fw_slot_delta_goal_seen(CD_GOAL, CD_GOAL);
  CHECK(!fw_slot_delta_refused(CD_GOAL));
}

// The goal moves on while the commit rebuilds: the GBL is kept as an ordinary
// armed core image with its 16-byte record, nothing is installed, and the
// changed goal disarms it as any.
static void a_core_delta_whose_goal_moves_mid_commit(void)
{
  node_properties_t *w = cd_node(60);
  CHECK(cd_armed());
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_CD_WRITE, 2);
  w->fwMainSet = 2.7f;   /* NV-WRITE-OK: the test is the gateway moving the goal */
  run_check(CHECK_IDLE, 0);
  uint32_t gbl_len = slot_gbl_len();
  staged_nv_t rec = staged_rec();
  CHECK(gbl_len != 0 && slot_gbl_is_the_image());
  CHECK(s_staged_len == 16 && rec.target == FW_IMAGE_MAIN && rec.version == CD_GOAL && rec.size == gbl_len &&
        rec.image_id == crc32_update(0, SLOT, gbl_len));
  CHECK(fw_slot_armed_version() == CD_GOAL && w->fwMainArm == CD_GOAL && w->fwMainSta == FW_OTA_ARMED);
  CHECK(!fw_slot_committing() && s_bootload_sets == 0 && reboots_posted() == 0);
  CHECK(s_take_at == 0 && !s_released);
  CHECK(fw_slot_holds_staged(FW_IMAGE_MAIN, CD_GOAL, rec.image_id));
  fw_slot_disarm_for(2.7f);
  CHECK(fw_slot_armed_version() == 0.0f && s_staged_len == 0);
}

// The record of an armed delta restores at the next boot: the dry run runs
// again and arms it, and it commits from there.
static void a_staged_core_delta_restores(void)
{
  cd_node(60);
  CHECK(cd_armed());
  staged_nv_t rec = staged_rec();
  power_on();
  node_properties_t *w = features_get_node();
  CHECK(fw_slot_armed_version() == 0.0f);
  fw_slot_restore_staged();
  drain_timer();
  CHECK(fw_slot_armed_version() == CD_GOAL && w->fwMainArm == CD_GOAL && w->fwMainSta == FW_OTA_ARMED);
  CHECK(s_staged.target == FW_IMAGE_CORE_D && s_staged.at == rec.at && s_staged.size == rec.size && s_staged_len == 24);
  CHECK(!fw_slot_delta_refused(CD_GOAL));
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);
  CHECK(s_bootload_sets == 1 && reboots_posted() == 1 && slot_gbl_is_the_image());
  // Once that version runs, its record is cleared rather than checked.
  cd_node(0);
  CHECK(cd_armed());
  power_on();
  features_get_node()->fwMainCur = CD_GOAL;
  fw_slot_restore_staged();
  CHECK(s_staged_len == 0 && fw_slot_armed_version() == 0.0f);
}

// A staged delta's boot check whose next slice cannot be scheduled after its
// base passed: it ends not run, and the goal stays refused, as for any failure
// of a delta. The record waits for the poll, whose restore then drops it, so
// the goal fetches the GBL.
static void a_staged_core_delta_whose_check_stalls_stays_refused(void)
{
  cd_node(60);
  CHECK(cd_armed());
  power_on();
  fw_slot_restore_staged();
  run_check(CHECK_CD_DRY, 1);
  CHECK(s_check.phase == CHECK_CD_DRY && fw_slot_delta_refused(CD_GOAL) && check_timer_pending());
  ((fake_timer_t *)s_check_timer)->pending = false;
  fill_queue();
  s_timer_refuse = true;
  check_step(NULL);
  s_timer_refuse = false;
  run_posts();
  CHECK(!fw_slot_check_pending() && fw_slot_armed_version() == 0.0f && s_staged.image_id == 0);
  CHECK(s_staged_len == 24 && s_restore_again && fw_slot_delta_refused(CD_GOAL));
  int info = s_info_lines;
  fw_slot_poll();
  CHECK(s_staged_len == 0 && !s_restore_again && !fw_slot_check_pending());
  CHECK(s_info_lines == info + 1);   // the record's clearing, logged
  CHECK(fw_slot_armed_version() == 0.0f && !fw_slot_delta_wanted(CD_GOAL));
}

// A delta of 9 pages beneath an application of 6 (core-big.gbds): the
// commit's copy begins at the slot's top page, inside the application's
// lead, so the take releases it at the top before anything is copied.
static void a_core_delta_larger_than_the_application(void)
{
  if (s_big_base == NULL) {
    return;
  }
  uint8_t *base = s_cd_base, *image = s_cd_image, *gbd = s_cd_gbd;
  uint32_t base_len = s_cd_base_len, image_len = s_cd_image_len, gbd_len = s_cd_gbd_len;
  s_cd_base = s_big_base;
  s_cd_image = s_big_image;
  s_cd_gbd = s_big_gbd;
  s_cd_base_len = s_big_base_len;
  s_cd_image_len = s_big_image_len;
  s_cd_gbd_len = s_big_gbd_len;

  // The rebuilt GBL's pages, from a dry run with no application.
  cd_node(0);
  CHECK(cd_armed());
  uint32_t gbl_pages = pages_of(s_cd.gbl_len), d = pages_of(s_cd_gbd_len), app = d - 3u;
  // The GBL reaches the delta, the two fit, and the copy's first pages lie
  // past the application's lead (app_area.c's TAKE_LEAD_PAGES).
  CHECK(gbl_pages > P - app - d && gbl_pages + d <= P && P - d + TAKE_LEAD_PAGES < P - app);
  if (getenv("DM_TEST_VERBOSE") != NULL) {
    printf("larger core delta: GBL %u pages, delta %u, application %u\n", (unsigned)gbl_pages, (unsigned)d,
           (unsigned)app);
  }

  node_properties_t *w = cd_node(app);
  CHECK(cd_armed());
  w->fwMainCmt = CD_GOAL;
  CHECK(fw_slot_commit_if_armed(CD_GOAL));
  run_check(CHECK_IDLE, 0);
  CHECK(s_bootload_sets == 1 && reboots_posted() == 1 && slot_gbl_is_the_image());
  CHECK(area().image == 0 && s_lost == 1 && s_restarts == 1);
  staged_nv_t rec = staged_rec();
  CHECK(s_staged_len == 16 && rec.target == FW_IMAGE_MAIN && rec.size == slot_gbl_len());

  s_cd_base = base;
  s_cd_image = image;
  s_cd_gbd = gbd;
  s_cd_base_len = base_len;
  s_cd_image_len = image_len;
  s_cd_gbd_len = gbd_len;
}

// A reset cut the check or the commit of a staged delta short: its record
// and the latch for its version are both in NV. The boot forgets the record
// and runs no check, so the goal fetches the GBL.
static void a_cut_core_delta_record_is_not_restored(void)
{
  node_properties_t *w = cd_node(0);
  CHECK(cd_armed());
  CHECK(s_staged_len == 24);
  fw_slot_delta_refuse(CD_GOAL);
  power_on();
  CHECK(s_staged_len == 24 && fw_slot_delta_refused(CD_GOAL));
  fw_slot_restore_staged();
  CHECK(s_staged_len == 0 && !fw_slot_check_pending() && !check_timer_pending());
  drain_timer();
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && s_staged.image_id == 0);
  CHECK(fw_slot_delta_refused(CD_GOAL));
}

// The latch does not write: the dry run does not run without it; at the
// commit's start the image is disarmed in RAM (the goal fetches the GBL),
// nothing is taken or written, and the refusal holds for this boot only.
static void a_core_delta_record_that_does_not_write(void)
{
  node_properties_t *w = cd_node(0);
  s_fg_delta_write_fails = true;
  CHECK(cd_in(s_cd_gbd, s_cd_gbd_len) == FW_SLOT_CHECK_VERIFY_FAILED);
  CHECK(s_cd_why != NULL && strstr(s_cd_why, "record did not write") != NULL);
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && s_staged_len == 0 && !s_core_delta_set);
  CHECK(fw_slot_delta_refused(CD_GOAL));   // this boot
  power_on();
  CHECK(!fw_slot_delta_refused(CD_GOAL));

  w = cd_node(60);
  CHECK(cd_armed());
  static uint8_t before[LAYOUT_SLOT_SIZE];
  memcpy(before, SLOT, LAYOUT_SLOT_SIZE);
  s_fg_delta_write_fails = true;
  w->fwMainCmt = CD_GOAL;
  CHECK(!fw_slot_commit_if_armed(CD_GOAL));
  CHECK(fw_slot_armed_version() == 0.0f && w->fwMainArm == 0.0f && w->fwMainSta == FW_OTA_DOWNLOADING);
  CHECK(s_staged_len == 0 && !fw_slot_committing() && !fw_slot_check_pending() && !check_timer_pending());
  CHECK(fw_slot_delta_refused(CD_GOAL) && !s_core_delta_set);
  CHECK(memcmp(before, SLOT, LAYOUT_SLOT_SIZE) == 0 && area().image == 60 && image_is(0xA1) && s_restarts == 0);
  CHECK(s_bootload_sets == 0 && reboots_posted() == 0);
  s_fg_delta_write_fails = false;
  power_on();
  CHECK(!fw_slot_delta_refused(CD_GOAL));
}

// A bootloader that enforces signed or encrypted upgrades takes no GBL the
// node writes: the goal is never fetched as a delta.
static void a_core_delta_needs_an_open_bootloader(void)
{
  cd_node(0);
  CHECK(fw_slot_delta_wanted(CD_GOAL));
  s_btl_capabilities = BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_SIGNATURE;
  CHECK(!fw_slot_delta_wanted(CD_GOAL));
  s_btl_capabilities = BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_ENCRYPTION;
  CHECK(!fw_slot_delta_wanted(CD_GOAL));
  s_btl_capabilities = 0;
  CHECK(fw_slot_delta_wanted(CD_GOAL));
}

int main(int argc, char *argv[])
{
  void *at = mmap(SLOT, LAYOUT_SLOT_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
                  0);
  if (at != SLOT) {
    printf("test_app_area: the slot could not be mapped at 0x%08x; skipped\n", (unsigned)LAYOUT_SLOT_BASE);
    return 0;
  }
  first_install_and_reboot();
  copy_then_rollback();
  running_image_is_never_written();
  downloads_below_the_area();
  a_core_download_takes_the_application();
  a_download_during_an_install();
  inside_the_copy();
  a_flash_error_names_no_copy();
  a_trial_keeps_the_copy();
  armed_refuses_every_writer();
  a_refused_commit_post_keeps_the_arm();
  a_check_that_cannot_be_scheduled();
  a_staged_record_whose_check_cannot_be_scheduled();
  a_refused_commit_keeps_the_armed_version();
  committing_refuses_every_writer();
  a_commit_whose_trial_does_not_save_is_refused();
  a_refused_commits_image_is_armed_again(false);
  a_refused_commits_image_is_armed_again(true);
  a_refused_commits_image_that_is_not_armed();
  the_commit_reboot_is_never_lost();
  downloads_never_write_the_area();
  the_usb_session_holds_the_slot();
  random_writers();
  a_data_file_is_fetched_and_read();
  a_data_file_waits_for_everything_else();
  a_data_file_gives_way_and_is_fetched_again();
  a_new_request_never_takes_an_old_outcome();
  a_staged_record_not_yet_restored_refuses_a_data_file();
  a_data_file_over_usb_is_read_as_fetched();
  a_usb_data_file_is_refused_only_by_others();
  a_record_before_transit_files_is_read();
  a_take_back_drops_only_its_own_commit();
  a_failed_drop_keeps_the_restores_retry(false);
  a_failed_drop_keeps_the_restores_retry(true);
  a_restore_waits_for_the_trials_drop(true);
  a_restore_waits_for_the_trials_drop(false);
  a_record_that_does_not_read_ends_the_wait();
  if (argc >= 3) {
    s_fpk_len = read_file(argv[1], s_fpk, sizeof s_fpk);
    s_fpz_len = read_file(argv[2], s_fpz, sizeof s_fpz);
    CHECK(s_fpk_len > 64 * 1024 && s_fpz_len > BUNDLE_Z_HEADER_LEN && s_fpz_len < sizeof s_fpz);
    a_bundle_in_transit_expands_beneath_the_application();
    a_bundle_in_transit_that_does_not_expand();
    a_stream_longer_than_its_bundle_writes_nothing_past_it();
    a_bundle_in_transit_without_room_is_refused_at_its_first_block();
    a_bundle_in_transit_too_big_beside_the_copy_takes_it();
  } else {
    printf("test_app_area: no bundle and transit file given; their cases skipped\n");
  }
  if (argc >= 6) {
    s_fpd_len = read_file(argv[3], s_fpd, sizeof s_fpd);
    s_romfs_len = read_file(argv[4], s_romfs, sizeof s_romfs);
    CHECK(s_fpd_len > BUNDLE_Z_DELTA_HEADER_LEN && s_fpd_len < sizeof s_fpd && s_romfs_len > 64 * 1024 &&
          s_romfs_len < sizeof s_romfs);
    runs_base_of(s_fpd, s_fpd_len);
    a_delta_rebuilds_the_bundle_from_the_image();
    a_bundle_expand_slice_ends_inside_its_budget();
    a_delta_that_does_not_make_the_bundle();
    no_corrupt_delta_reads_past_its_base();
    s_bad_len = read_file(argv[5], s_bad, sizeof s_bad);
    CHECK(s_bad_len > 0 && s_bad_len < sizeof s_bad);
    a_patch_past_its_bounds_is_refused();
    random_changes_stay_in_bounds("unsigned", 0x6e533071u, 600);
  } else {
    printf("test_app_area: no delta and base image given; their cases skipped\n");
  }
  if (argc >= 10) {
    s_cd_base = read_whole(argv[6], &s_cd_base_len);
    s_cd_image = read_whole(argv[7], &s_cd_image_len);
    s_cd_gbd = read_whole(argv[8], &s_cd_gbd_len);
    s_cd_bad_path = argv[9];
    if (argc >= 11 && !pair_split(argv[10], &s_big_file, &s_big_base, &s_big_base_len, &s_big_image, &s_big_image_len, &s_big_gbd,
                                  &s_big_gbd_len)) {
      CHECK(!"the larger core delta pair reads");
      s_big_base = NULL;
    }
    if (argc >= 16 && !pair_split(argv[15], &s_gap_file, &s_gap_base, &s_gap_base_len, &s_gap_image, &s_gap_image_len, &s_gap_gbd,
                                  &s_gap_gbd_len)) {
      CHECK(!"the core delta pair with a run of 0xFF reads");
      s_gap_gbd = NULL;
    }
    bool ok = s_cd_base_len > 64 * 1024 && s_cd_image_len > 64 * 1024 && s_cd_gbd_len > CORE_DELTA_FIXED_LEN &&
              cd_bad_split();
    CHECK(ok);
    if (ok) {
      a_core_delta_arms_and_commits(0, false);
      a_core_delta_arms_and_commits(60, false);
      a_core_delta_arms_and_commits(60, true);
      a_core_delta_step_makes_what_it_asks();
      a_core_delta_slice_ends_inside_its_budget();
      a_core_delta_dry_run_expands_a_step_at_a_time();
      a_core_delta_larger_than_the_application();
      a_cut_core_delta_record_is_not_restored();
      a_core_delta_record_that_does_not_write();
      a_core_delta_refused_at_its_first_block();
      a_core_delta_from_another_base();
      a_core_delta_that_fails_its_dry_run();
      a_reset_anywhere_in_a_core_delta_commit();
      a_core_delta_commit_that_fails();
      a_core_delta_commit_whose_trial_does_not_save();
      a_core_delta_commit_that_cannot_be_scheduled();
      a_core_delta_commit_that_waits();
      a_core_delta_commit_with_no_heap_gives_up();
      a_core_delta_whose_goal_moves_mid_commit();
      a_staged_core_delta_restores();
      a_staged_core_delta_whose_check_stalls_stays_refused();
      a_core_delta_needs_an_open_bootloader();
      the_core_delta_latch();
    }
    free(s_cd_base);
    free(s_cd_image);
    free(s_cd_gbd);
    free(s_cd_bad_file);
    free(s_big_file);
    free(s_gap_file);
  } else {
    printf("test_app_area: no core delta given; its cases skipped\n");
  }
  // The same bundle as a gateway that signs serves it (host/delta_vector.py):
  // the transit file and the delta rebuild the signed form byte for byte, its
  // longer header and its signature too, and random changes to either stay in
  // bounds as above.
  if (argc >= 15) {
    s_fpk_len = read_file(argv[11], s_fpk, sizeof s_fpk);
    s_fpz_len = read_file(argv[12], s_fpz, sizeof s_fpz);
    s_fpd_len = read_file(argv[13], s_fpd, sizeof s_fpd);
    s_romfs_len = read_file(argv[14], s_romfs, sizeof s_romfs);
    CHECK(s_fpk_len > 64 * 1024 && s_fpz_len > BUNDLE_Z_HEADER_LEN && s_fpz_len < sizeof s_fpz &&
          s_fpd_len > BUNDLE_Z_DELTA_HEADER_LEN && s_fpd_len < sizeof s_fpd && s_romfs_len > 64 * 1024 &&
          s_romfs_len < sizeof s_romfs);
    runs_base_of(s_fpd, s_fpd_len);
    a_bundle_in_transit_expands_beneath_the_application();
    a_delta_rebuilds_the_bundle_from_the_image();
    random_changes_stay_in_bounds("signed", 0x5f9c0071u, 400);
  } else {
    printf("test_app_area: no signed bundle given; its cases skipped\n");
  }
  printf("test_app_area: %d checks, %d failed\n", s_checks, s_failures);
  return s_failures != 0;
}
