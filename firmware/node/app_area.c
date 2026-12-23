// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The application's image and its rollback copy at the top of the image slot
 * (app_area.h). */

#include "app_area.h"

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "bundle_mgr.h"
#include "cmsis_os2.h"
#include "flash_layout.h"
#include "fs_layout.h"
#include "fw_slot_owner.h"
#include "log_ring.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "vm.h"

#define PAGE        LAYOUT_PAGE_SIZE
#define SLOT_PAGES  (LAYOUT_SLOT_SIZE / LAYOUT_PAGE_SIZE)
#define SLOT_TOP    (LAYOUT_SLOT_BASE + LAYOUT_SLOT_SIZE)

/* A download that takes the application's place gives it up this many pages
 * before it reaches them, so the VM has restarted without it by then. */
#define TAKE_LEAD_PAGES 2u

_Static_assert(LAYOUT_SLOT_SIZE % LAYOUT_PAGE_SIZE == 0, "the slot is whole pages");
_Static_assert(SLOT_PAGES <= UINT16_MAX, "pages fit the record");

/* Written only under the kernel lock; read whole under it. */
static slot_area_t s_area;
static bool s_busy;          /* app_area_place() .. app_area_done(), or a restore */
static bool s_running;       /* the VM imports from the image */
static uint16_t s_take_at;   /* a core download will take the image's pages from here; 0 for none */
static bool s_released;      /* the image was given up to it, and the VM restart asked for */
static uint16_t s_low;       /* pages the latest download claimed from page 0 */
static uint16_t s_reserve;   /* pages from the top an install in progress spans; 0 when none */
static uint32_t s_gen;       /* counts changes to s_area, for save() */

static int32_t lock(void)
{
  return osKernelLock();
}

static void unlock(int32_t l)
{
  (void)osKernelRestoreLock(l);
}

/* NV gets the record as it stands, written again until no change by the
 * other task landed while it was written: a stale write never lands last. */
static void save(void)
{
  for (;;) {
    int32_t l = lock();
    slot_area_t a = s_area;
    uint32_t gen = s_gen;
    unlock(l);
    Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_APP_AREA, &a, sizeof a);
    if (ec != ECODE_NVM3_OK) {
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: app area: the record was not written (0x%lx)\n", (unsigned long)ec);
    }
    l = lock();
    bool same = gen == s_gen;
    unlock(l);
    if (same) {
      return;
    }
  }
}

/* The record changes under the lock, and reaches NV before the flash it
 * describes is written (a record that shrinks) or after (one that grows). */
static void set_area(const slot_area_t *a)
{
  int32_t l = lock();
  s_area = *a;
  s_gen++;
  unlock(l);
  save();
}

void app_area_init(void)
{
  slot_area_t a = { 0 };
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_APP_AREA, &type, &len) == ECODE_NVM3_OK && len == sizeof a &&
      nvm3_readData(nvm3_defaultHandle, NV_KEY_APP_AREA, &a, sizeof a) == ECODE_NVM3_OK &&
      slot_area_ok(&a, SLOT_PAGES)) {
    s_area = a;
    return;
  }
  // None, or one that breaks the area's rules: no application. app.set
  // brings it back.
  memset(&s_area, 0, sizeof s_area);
}

void app_area_get(slot_area_t *out)
{
  int32_t l = lock();
  *out = s_area;
  unlock(l);
}

uint32_t app_area_slot_pages(void)
{
  return SLOT_PAGES;
}

uint32_t app_area_segment(uint32_t seg, uint32_t *addr)
{
  slot_area_t a;
  app_area_get(&a);
  uint32_t pages = seg == 0 ? a.image : a.copy;
  *addr = SLOT_TOP - (seg == 0 ? a.image : (uint32_t)a.copy_top + a.copy) * PAGE;
  return pages * PAGE;
}

// ------------------------------------------------------------ the VM task

/* Claim the area for a write: false while a download is giving it up or
 * another write holds it. */
static bool claim_locked(void)
{
  bool ok = !s_busy && s_take_at == 0 && !s_released;
  if (ok) {
    s_busy = true;
  }
  return ok;
}

/* Copy @p pages pages from @p src to @p dst through RAM, then compare. */
static bool copy_pages(uint32_t dst, uint32_t src, uint32_t pages)
{
  static uint32_t buf[64];   // 256 B: the flash is never both read and programmed at once
  for (uint32_t p = 0; p < pages; p++) {
    if (!fs_layout_erase_page(dst + p * PAGE)) {
      return false;
    }
  }
  for (uint32_t at = 0; at < pages * PAGE; at += sizeof buf) {
    memcpy(buf, (const void *)(uintptr_t)(src + at), sizeof buf);
    if (!fs_layout_prog_words(dst + at, buf, sizeof buf)) {
      return false;
    }
  }
  return memcmp((const void *)(uintptr_t)dst, (const void *)(uintptr_t)src, pages * PAGE) == 0;
}

app_area_result_t app_area_fits(uint32_t bytes, bool copy_running)
{
  uint32_t low = fw_slot_low_pages();
  slot_area_t out;
  int32_t l = lock();
  slot_place_t plan = slot_plan_place(&s_area, SLOT_PAGES, low > s_low ? low : s_low, slot_pages_for(bytes, PAGE),
                                      copy_running, &out);
  bool busy = s_running || s_busy || s_take_at != 0 || s_released;   // what claim_locked() refuses
  unlock(l);
  return busy ? APP_AREA_BUSY
       : plan == SLOT_PLACE_NO_ROOM ? APP_AREA_NO_ROOM
       : plan == SLOT_PLACE_NO_COPY_ROOM ? APP_AREA_NO_COPY_ROOM : APP_AREA_OK;
}

app_area_result_t app_area_place(uint32_t bytes, bool copy_running)
{
  uint32_t pages = slot_pages_for(bytes, PAGE);
  uint32_t low = fw_slot_low_pages();
  slot_area_t cur, out = { 0 };
  slot_place_t plan = SLOT_PLACE_NO_ROOM;
  // Claimed and planned under one lock, with the pages the install will span
  // reserved, so a download that starts meanwhile is admitted only below them.
  int32_t l = lock();
  bool claimed = !s_running && claim_locked();
  cur = s_area;
  if (claimed) {
    plan = slot_plan_place(&cur, SLOT_PAGES, low > s_low ? low : s_low, pages, copy_running, &out);
    uint32_t a = slot_area_pages(&cur), b = slot_area_pages(&out);
    s_reserve = (uint16_t)(a > b ? a : b);
  }
  unlock(l);
  if (!claimed) {
    return APP_AREA_BUSY;
  }
  if (plan == SLOT_PLACE_NO_ROOM || plan == SLOT_PLACE_NO_COPY_ROOM) {
    app_area_done();
    return plan == SLOT_PLACE_NO_ROOM ? APP_AREA_NO_ROOM : APP_AREA_NO_COPY_ROOM;
  }
  // The old copy leaves the record before anything is written: its pages may
  // be the new copy's or the new image's. A reset from here to the next record
  // finds the old image whole.
  slot_area_t step = { cur.image, 0, 0 };
  set_area(&step);
  if (copy_running && out.copy != 0 &&
      !copy_pages(SLOT_TOP - (out.copy_top + out.copy) * PAGE, SLOT_TOP - cur.image * PAGE, cur.image)) {
    app_area_done();
    return APP_AREA_FAILED;
  }
  // From here the top holds the new image's pages: whatever ran is gone, and
  // the copy (read back whole) is what a failed install returns to.
  set_area(&out);
  return plan == SLOT_PLACE_NO_COPY ? APP_AREA_NO_COPY : APP_AREA_OK;
}

app_area_result_t app_area_restore(void)
{
  slot_area_t cur, out;
  int32_t l = lock();
  bool claimed = !s_running && claim_locked();
  cur = s_area;
  unlock(l);
  if (!claimed) {
    return APP_AREA_BUSY;
  }
  if (!slot_plan_restore(&cur, &out)) {
    app_area_done();
    return APP_AREA_NO_ROOM;
  }
  // While the top is rewritten the record says it holds the copy's size, and
  // keeps the copy: a reset mid-way finds the copy and restores again.
  slot_area_t step = { cur.copy, cur.copy, cur.copy_top };
  set_area(&step);
  bool ok = copy_pages(SLOT_TOP - cur.copy * PAGE, SLOT_TOP - (cur.copy_top + cur.copy) * PAGE, cur.copy);
  if (ok) {
    set_area(&out);
  }
  app_area_done();
  return ok ? APP_AREA_OK : APP_AREA_FAILED;
}

static bool image_writable(uint32_t offset, uint32_t len)
{
  slot_area_t a;
  app_area_get(&a);
  uint32_t size = a.image * PAGE;
  return s_busy && !s_running && a.image != 0 && offset <= size && len <= size - offset;
}

bool app_area_erase(uint32_t offset, uint32_t len)
{
  if (!image_writable(offset, len) || offset % PAGE != 0) {
    return false;
  }
  uint32_t base;
  (void)app_area_segment(0, &base);
  for (uint32_t at = offset; at < offset + len; at += PAGE) {
    if (!fs_layout_erase_page(base + at)) {
      return false;
    }
  }
  return true;
}

bool app_area_prog(uint32_t offset, const void *data, uint32_t len)
{
  if (!image_writable(offset, len) || offset % 4u != 0 || len % 4u != 0) {
    return false;
  }
  uint32_t base;
  (void)app_area_segment(0, &base);
  return fs_layout_prog_words(base + offset, data, len);
}

void app_area_done(void)
{
  int32_t l = lock();
  s_busy = false;
  s_reserve = 0;
  unlock(l);
}

// Only the record changes: what mounts is what it names (_boot.py).
static void drop(bool image)
{
  int32_t l = lock();
  if (image) {
    s_area.image = 0;   // a copy keeps its place
  } else {
    s_area.copy = 0;
    s_area.copy_top = 0;
  }
  s_gen++;
  unlock(l);
  save();
}

void app_area_drop_image(void)
{
  drop(true);
}

void app_area_drop_copy(void)
{
  drop(false);
}

void app_area_running(bool running)
{
  s_running = running;
}

// ------------------------------------------------------------------ AppMain

static slot_dl_t admit(uint32_t pages, bool core, bool held_image, bool fits_only);

slot_dl_t app_area_admit(uint32_t pages, bool core, bool held_image)
{
  return admit(pages, core, held_image, false);
}

slot_dl_t app_area_admit_data(uint32_t pages)
{
  return admit(pages, false, false, true);
}

slot_dl_t app_area_admit_top(uint32_t pages, uint32_t *below)
{
  int32_t l = lock();
  uint32_t area = slot_area_pages(&s_area);
  uint32_t image = s_area.image;
  bool busy = s_busy;
  if (s_busy && s_reserve > area) {
    area = s_reserve;
  }
  unlock(l);
  *below = SLOT_PAGES - area;
  if (pages <= *below) {
    // The area may have grown since: admit() then answers other than FITS,
    // and a fits-only admission refuses.
    return admit(*below, false, false, true);
  }
  // One that does not fit beside the rollback copy takes the copy's pages, as
  // the bundle sent whole would (slot_plan_download), never during a trial.
  if (busy || pages > SLOT_PAGES - image) {
    return SLOT_DL_REFUSED;
  }
  *below = SLOT_PAGES - image;
  slot_dl_t d = admit(*below, false, false, false);
  return d == SLOT_DL_DROPS_COPY ? d : SLOT_DL_REFUSED;
}

void app_area_low(uint32_t pages)
{
  int32_t l = lock();
  s_low = (uint16_t)pages;
  unlock(l);
}

static slot_dl_t admit(uint32_t pages, bool core, bool held_image, bool fits_only)
{
  vm_status_t vm;
  vm_status(&vm);
  // Nothing starts while an image given up to a core download may still run
  // (its pages stay the VM's until it has started again without them), nor
  // gives up the copy or the image while a bundle's trial may return to it.
  bool hold = vm.restart_pending || s_running;
  bool trial = bundle_mgr_trial();
  int32_t l = lock();
  // While the area is written, a download fits only below all it spans.
  uint32_t area = slot_area_pages(&s_area);
  slot_area_t spans = { (uint16_t)(s_reserve > area ? s_reserve : area), 0, 0 };
  slot_dl_t d = slot_plan_download(s_busy ? &spans : &s_area, SLOT_PAGES, pages, core, held_image, s_busy);
  if ((s_released && hold) || ((trial || fits_only) && d != SLOT_DL_FITS)) {
    d = SLOT_DL_REFUSED;
  }
  if (d != SLOT_DL_REFUSED) {
    // A new download ends any earlier one's claim on the application's place,
    // and claims its own pages from page 0.
    s_take_at = 0;
    s_released = false;
    s_low = (uint16_t)pages;
  }
  slot_area_t a = s_area;
  if (d == SLOT_DL_DROPS_COPY || d == SLOT_DL_TAKES_APP) {
    a.copy = 0;
    a.copy_top = 0;
    s_area = a;
    s_gen++;
  }
  if (d == SLOT_DL_TAKES_APP) {
    s_take_at = (uint16_t)(SLOT_PAGES - a.image);
  }
  unlock(l);
  if (d == SLOT_DL_DROPS_COPY || d == SLOT_DL_TAKES_APP) {
    save();
    app_log_info("App area: a download of %lu pages takes the rollback copy\n", (unsigned long)pages);
  }
  return d;
}

bool app_area_core_take_ok(void)
{
  vm_status_t vm;
  vm_status(&vm);
  bool trial = bundle_mgr_trial();
  int32_t l = lock();
  // A running application is no bar: the take releases it and restarts the
  // VM without it, as a core download's does.
  bool ok = !s_busy && !s_released && !vm.restart_pending && !trial;
  unlock(l);
  return ok;
}

void app_area_take_end(void)
{
  int32_t l = lock();
  s_take_at = 0;
  s_released = false;
  s_low = 0;
  unlock(l);
}

bool app_area_download_writable(uint32_t page)
{
  int32_t l = lock();
  bool take = s_take_at != 0 && !s_released && page + TAKE_LEAD_PAGES >= s_take_at;
  if (take) {
    s_area.image = 0;
    s_released = true;
    s_gen++;
  }
  slot_area_t a = s_area;
  slot_area_t spans = { s_reserve, 0, 0 };
  bool released = s_released;
  uint32_t take_at = s_take_at;
  unlock(l);
  if (take) {
    save();
    core_log(APP_LOG_LEVEL_WARNING, "App area: a core download takes the application\n");
    bundle_mgr_lost(APP_ERR_SLOT_TAKEN, "a core download took its place", "", "");
    vm_restart();
  }
  if (released) {
    // The pages are the download's once the VM has started again without them.
    vm_status_t vm;
    vm_status(&vm);
    return page < take_at || (!vm.restart_pending && !s_running);
  }
  return slot_plan_download_writable(&a, SLOT_PAGES, page) && slot_plan_download_writable(&spans, SLOT_PAGES, page);
}

void app_area_show(void)
{
  slot_area_t a;
  app_area_get(&a);
  printf("\r\napp area: image %u, copy %u of the slot's %u pages%s", a.image, a.copy, SLOT_PAGES,
         s_released ? ", taken" : "");
}
