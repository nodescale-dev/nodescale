// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The image storage slot's owner (core/ota/fw_slot.h, fw_slot_owner.h),
 * over the bootloader's internal storage slot 0: 640 KB at 0x08136000 (flash_layout.h)
 * (TheoryOfOps.md 6.1). The staged record, the sliced check and the
 * commit's rules: firmware/docs/MulticastUpdate.md.
 *
 * Before anything is armed or fed to the coprocessor, the image's
 * GBL application tag must carry the product ID this board's images are built
 * with (fw_slot_owner.h). An image built for another board on the same chips
 * would drive this board's boot inputs and shared nets (ports/wp2/WP2Hardware.md
 * §9, C1); the check keeps a campaign or rollout of one from being installed. */

#include "fw_slot_owner.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "btl_interface.h"
#include "btl_interface_storage.h"
#include "cmsis_os2.h"
#if defined(FW_SLOT_RAW_BASE)
#include "em_msc.h"
#else
#include "app_area.h"
#include "bundle_mgr.h"
#include "bundle_z.h"
#include "core_delta.h"
#include "core_z.h"
#include "flash_layout.h"
#include "sha256.h"
#endif
#include "bundle.h"
#include "crc32.h"
#include "features.h"
#include "fw_target.h"
#include "fw_trial_port.h"
#include "gbl_verify.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "reset.h"
#include "sl_sleeptimer.h"
#include "log_ring.h"

#define SLOT_ID          0
#define SLOT_MAX_PAGES   128     /* 640 KB of 8 KB pages is 80 */

#define CHECK_SLICE_MS   20      /* well inside AppMain's 50 ms handler warning */
#define CHECK_READ_LEN   GBL_VERIFY_STEP_LEN   /* 256: one read, and one signature-check step */

/* The commit's reboot waits this long for its log line to reach a host. */
#define COMMIT_DELAY_MS  200
#define REARM_MS         60000u   /* a refused commit's image, before it is checked again */

/* GBL tags (btl_gbl_format.h): the header comes first, the application tag
 * after it and before any program data. */
#define GBL_TAG_HEADER       0x03A617EBUL
#define GBL_TAG_APPLICATION  0xF40A0AF4UL
#define GBL_HEAD_LEN         64

/* The product IDs the node's images carry: the main SoC's (the image this
 * core applies to itself, FW_APPLY_SELF) is this image's own application
 * properties' (the SDK's app_properties.c), so a main-SoC dev kit, whose
 * images carry its own, takes only its own; the coprocessor's
 * (FW_APPLY_FED) is the image the main SoC feeds to its coprocessor. A
 * coprocessor dev kit stages the node's images to measure a campaign, so it checks for
 * the node's. */
extern const ApplicationProperties_t sl_app_properties;
static const uint8_t s_fed_product_id[16] = FW_PRODUCT_ID_COPROC;
#if defined(FW_SLOT_RAW_BASE)
static const uint8_t s_self_product_id[16] = FW_PRODUCT_ID_MAIN;
#else
#define s_self_product_id (sl_app_properties.app.productId)
#endif

/* The core's own image (FW_APPLY_SELF) held armed for its commit this boot,
 * mirrored to its arm property; 0 for none. Set only by a check that passed. */
static float s_armed_version;
/* A commit was accepted: the bootloader installs from the slot at the reboot,
 * and again at the next boot after a power cut mid-install when its boot check
 * rejects the half-written application. */
static bool s_committing;
static uint32_t s_reboot_ms;   // the uptime of the commit whose reboot is due (commit_reboot()); 0: none

static bool s_check_pending;
static bool s_leased;               /* a fed chip's update or a bundle install reads the slot */
/* The staged record's boot check could not be scheduled: fw_slot_poll() runs
 * the restore again, so the record is checked this boot once the loop has
 * room. A forgotten record (a download's begin) ends it. */
static bool s_restore_again;
/* A retry of that restore, until its check ends other than not run or the
 * record goes: its failure was logged once, so the retry logs nothing of it. */
static bool s_restore_quiet;
static uint32_t s_gen;              /* fw_slot_generation() */
static fw_image_target_t s_target;  /* the last begin's */
static uint32_t s_image_size;       /* the last begin's, exact */
static uint32_t s_write_base;       /* where it lies: the slot's start, or a bundle in transit's place */
static uint32_t s_base;             /* the slot's address, from the bootloader */
static uint32_t s_erased[SLOT_MAX_PAGES / 32];
static fw_slot_stats_t s_stats;

/* The staged record: an image that was assembled and verified, so the hold
 * survives a reboot. s_staged mirrors it while the slot holds that image and
 * it has been checked this boot; image_id 0 means nothing is staged. */
typedef struct {
  uint8_t  target;      /* fw_image_target_t */
  uint8_t  reserved[3];
  float    version;
  uint32_t image_id;    /* CRC-32 of the image, checked against the slot at boot */
  uint32_t size;
  uint32_t src_id;      /* a bundle expanded from a transit file: that file's CRC-32; else 0 */
  uint32_t at;          /* a core delta: its offset in the slot; else 0 */
} staged_nv_t;
static staged_nv_t s_staged;
/* When a commit was refused before its reboot, its image still in the slot:
 * fw_slot_poll() restores it from its record REARM_MS after. 0: none. */
static uint32_t s_refused_ms;
/* A writer has staged an image this boot (fw_slot_stage_record()). */
static bool s_staged_since_boot;

/* A core before bundles in transit wrote the record without src_id. */
#define STAGED_NV_V1_LEN offsetof(staged_nv_t, src_id)
/* A bundle from a transit file. A core delta's record is the whole struct, a
 * length no core before it reads, so an older core discards it. */
#define STAGED_NV_V2_LEN offsetof(staged_nv_t, at)

static bool read_record(staged_nv_t *rec)
{
  uint32_t type;
  size_t len;
  memset(rec, 0, sizeof *rec);
  return nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &type, &len) == ECODE_NVM3_OK &&
         (len == sizeof *rec || len == STAGED_NV_V2_LEN || len == STAGED_NV_V1_LEN) &&
         nvm3_readData(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, rec, len) == ECODE_NVM3_OK;
}

// ------------------------------------------------------------ state words

// A target's properties (fw_target.h); a core delta's are the core's own
// image's, and every pointer is NULL for a bundle's (bundle_mgr's) and a data
// file's (data_fetch's), which have none here.
static fw_target_props_t props_of(fw_image_target_t target)
{
  const fw_target_t *t = target == FW_IMAGE_CORE_D ? fw_target_applied(FW_APPLY_SELF) : fw_target_find(target);
  if (t == NULL) {
    return (fw_target_props_t){ NULL, NULL, NULL, NULL, NULL, NULL, NULL };
  }
  return fw_target_props(t, features_get_node());
}

// The core's own image's properties: its arm, cur and state.
static fw_target_props_t self_props(void)
{
  const fw_target_t *t = fw_target_applied(FW_APPLY_SELF);
  return props_of(t != NULL ? t->target : FW_IMAGE_APP);
}

// The target the core's own image arrives as; a core delta rebuilds into it.
static fw_image_target_t self_target(void)
{
  const fw_target_t *t = fw_target_applied(FW_APPLY_SELF);
  return t != NULL ? t->target : FW_IMAGE_APP;
}

static void set_armed_prop(float version)
{
  fw_target_props_t p = self_props();
  if (p.arm != NULL) {
    *p.arm = version;
  }
}

static float self_cur(void)
{
  fw_target_props_t p = self_props();
  return p.cur != NULL ? *p.cur : 0.0f;
}

static void report(fw_image_target_t target, int32_t pct, fw_ota_state_t sta, fw_ota_err_t err)
{
  fw_target_props_t p = props_of(target);
  if (p.pct == NULL) {
    return;
  }
  *p.pct = pct;
  *p.sta = sta;
  *p.err = err;
}

static void report_self(int32_t pct, fw_ota_state_t sta, fw_ota_err_t err)
{
  const fw_target_t *t = fw_target_applied(FW_APPLY_SELF);
  if (t != NULL) {
    report(t->target, pct, sta, err);
  }
}

static const char *target_name(fw_image_target_t target)
{
  const fw_target_t *t = fw_target_find(target);
  return t != NULL                   ? t->name
         : target == FW_IMAGE_APP   ? "bundle"
         : target == FW_IMAGE_APP_Z ? "bundle in transit"
         : target == FW_IMAGE_DATA  ? "data"
         : target == FW_IMAGE_CORE_D ? "core delta"
                                     : "?";
}

static const char *self_name(void)
{
  const fw_target_t *t = fw_target_applied(FW_APPLY_SELF);
  return t != NULL ? t->name : "?";
}

void fw_slot_forget_staged(void)
{
  fw_target_props_t p = props_of(s_staged.target);
  if (s_staged.image_id != 0 && fw_target_is(s_staged.target, FW_APPLY_FED) && *p.sta == FW_OTA_ARMED) {
    *p.pct = 0;
    *p.sta = FW_OTA_IDLE;
  }
  memset(&s_staged, 0, sizeof s_staged);
  s_refused_ms = 0;
  Ecode_t ec = nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE);
  if (ec == ECODE_NVM3_OK || ec == ECODE_NVM3_ERR_KEY_NOT_FOUND) {
    s_restore_again = s_restore_quiet = false;   // a record that stays keeps its retry (fw_slot_poll())
  }
}

bool fw_slot_drop_staged(float version)
{
  uint32_t type;
  size_t len;
  Ecode_t ec = nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &type, &len);
  if (s_staged_since_boot || ec == ECODE_NVM3_ERR_KEY_NOT_FOUND) {
    return true;  // another writer staged since the boot, or nothing is staged: none of the commit's left
  }
  staged_nv_t rec;
  if (ec != ECODE_NVM3_OK) {
    return false;  // not read: asked again
  }
  if (len != sizeof rec && len != STAGED_NV_V2_LEN && len != STAGED_NV_V1_LEN) {
    return true;  // not a record this core writes, so not its commit's: kept
  }
  if (!read_record(&rec)) {
    return false;
  }
  bool core = fw_target_is((fw_image_target_t)rec.target, FW_APPLY_SELF) || rec.target == FW_IMAGE_CORE_D;
  if (!core || !fw_version_eq(rec.version, version)) {
    return true;  // another image's record, not the commit's: kept
  }
  fw_slot_forget_staged();
  return nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &type, &len) == ECODE_NVM3_ERR_KEY_NOT_FOUND;
}

// --------------------------------------------------------------- backend
//
// Where the bytes live. On the node (and dk_fg25) the bootloader's
// storage slot, which it installs from. The one-chip dev kit's (dk_mg24)
// serial bootloader has no slot, so a region of its own flash above the
// application stands in (FW_SLOT_RAW_BASE, _SIZE): there it stages and checks
// the node's images, to measure a campaign as a second Thread receiver, and
// applies none.

#if defined(FW_SLOT_RAW_BASE)

uint32_t fw_slot_size(void)
{
  s_base = FW_SLOT_RAW_BASE;
  return FW_SLOT_RAW_SIZE;
}

static int32_t erase_page(uint32_t address)
{
  MSC_Init();
  return MSC_ErasePage((uint32_t *)address) == mscReturnOk ? 0 : -1;
}

static int32_t write_storage(uint32_t offset, const uint8_t *buf, size_t len)
{
  MSC_Init();
  return MSC_WriteWord((uint32_t *)(s_base + offset), buf, len) == mscReturnOk ? 0 : -1;
}

bool fw_slot_read_at(uint32_t offset, uint8_t *buf, size_t len)
{
  offset += s_write_base;
  if ((uint64_t)offset + len > FW_SLOT_RAW_SIZE) {
    return false;
  }
  memcpy(buf, (const void *)(FW_SLOT_RAW_BASE + offset), len);
  return true;
}

#else

uint32_t fw_slot_size(void)
{
  BootloaderStorageSlot_t info = { 0 };
  bootloader_init();
  if (bootloader_getStorageSlotInfo(SLOT_ID, &info) != BOOTLOADER_OK) {
    return 0;
  }
  s_base = info.address;
  return info.length;
}

static int32_t erase_page(uint32_t address)
{
  return bootloader_eraseRawStorage(address, FLASH_PAGE_SIZE);
}

static int32_t write_storage(uint32_t offset, const uint8_t *buf, size_t len)
{
  return bootloader_writeStorage(SLOT_ID, offset, (uint8_t *)buf, len);
}

bool fw_slot_read_at(uint32_t offset, uint8_t *buf, size_t len)
{
  return bootloader_readStorage(SLOT_ID, s_write_base + offset, buf, len) == BOOTLOADER_OK;
}

#endif

// ------------------------------------------------------------------ slot

static bool s_held;                 /* the USB update session holds the slot */

void fw_slot_hold(bool held)
{
  s_held = held;
}

bool fw_slot_held(void)
{
  return s_held;
}

static bool begin(fw_image_target_t target, uint32_t image_size);
static bool s_refused_image;   // fw_slot_refused_image()

bool fw_slot_begin(fw_image_target_t target, uint32_t image_size)
{
  s_refused_image = false;
  return !s_held && begin(target, image_size);
}

bool fw_slot_begin_held(fw_image_target_t target, uint32_t image_size)
{
  s_refused_image = false;
  return s_held && begin(target, image_size);
}

bool fw_slot_refused_image(void)
{
  return s_refused_image;
}

static bool begin(fw_image_target_t target, uint32_t image_size)
{
  // A check or a fed chip's update reads what this is about to overwrite.
  if (s_check_pending || s_leased) {
    return false;
  }
  // No writer while the core's own image is armed or committing, its own
  // next one included: the bootloader installs from it. A changed goal
  // disarms it first (fw_slot_disarm_for()).
  bool held_image = s_armed_version > 0.0f || s_committing;
  if (held_image) {
    return false;
  }
  // A data file is the lowest writer: never over a staged image or bundle,
  // nor over a record the boot restore has yet to check.
  if (target == FW_IMAGE_DATA && fw_slot_any_staged()) {
    return false;
  }
  uint32_t capacity = fw_slot_size();
  if (image_size == 0 || image_size > capacity) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: an image of %lu B does not fit the slot (%lu B)\n",
                  (unsigned long)image_size, (unsigned long)capacity);
    s_refused_image = true;
    return false;
  }
  uint32_t base = 0;
#if !defined(FW_SLOT_RAW_BASE)
  // The application's area at the slot's top: the download fits below it, or
  // takes the rollback copy's pages, or (a core image) the application's. A
  // bundle in transit lies at the top of the pages below it, leaving the room
  // beneath for the bundle it expands into.
  uint32_t pages = (image_size + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE;
  uint32_t below = 0;
  bool top = target == FW_IMAGE_APP_Z || target == FW_IMAGE_CORE_D;
  slot_dl_t d = target == FW_IMAGE_DATA ? app_area_admit_data(pages)
                : top                   ? app_area_admit_top(pages, &below)
                                        : app_area_admit(pages, fw_target_is(target, FW_APPLY_SELF), held_image);
  if (d == SLOT_DL_REFUSED) {
    s_refused_image = true;
    return false;
  }
  if (top) {
    base = (below - pages) * FLASH_PAGE_SIZE;
  }
#else
  // A coprocessor dev kit stages images to measure a campaign; it expands nothing.
  if (target == FW_IMAGE_APP_Z || target == FW_IMAGE_CORE_D) {
    return false;
  }
#endif

  // The slot stops holding anything valid at the first write: the staged
  // record goes with it, and the arm property stops naming an image.
  set_armed_prop(0.0f);
  s_image_size = image_size;
  s_write_base = base;
  memset(s_erased, 0, sizeof s_erased);
  s_gen++;
  s_target = target;
  fw_slot_forget_staged();
  s_restore_again = s_restore_quiet = false;   // the slot is this writer's, whatever the record says
  report(target, 1, FW_OTA_DOWNLOADING, FW_OTA_ERR_NONE);
  return true;
}

uint32_t fw_slot_generation(void)
{
  return s_gen;
}

#if !defined(FW_SLOT_RAW_BASE)
/* The running core, the base a core delta is rebuilt from; host tests point
 * it at their own image. */
#ifndef FW_SLOT_CORE_IMAGE
#define FW_SLOT_CORE_IMAGE ((const uint8_t *)(uintptr_t)LAYOUT_CORE_BASE)
#endif
#define CORE_REGION (LAYOUT_FS_BASE - LAYOUT_CORE_BASE)

// A core delta this core rebuilds: to this core's place, within its region,
// from a base within it, and built for this board.
static bool cd_header_ok(const uint8_t *buf, uint32_t len, core_delta_t *d)
{
  return core_delta_parse(buf, len, d) && d->address == LAYOUT_CORE_BASE && d->stream.size <= CORE_REGION &&
         d->stream.base_len <= CORE_REGION &&
         memcmp(d->product_id, s_self_product_id, GBL_PRODUCT_ID_LEN) == 0;
}
#endif

// Erase @p page if nothing has since this download began. Never the
// application's area before it is the download's (app_area.c).
static bool erase_once(uint32_t page)
{
  if (page >= SLOT_MAX_PAGES) {
    return false;
  }
#if !defined(FW_SLOT_RAW_BASE)
  // Never the application's area: a core download that took its place
  // writes there only once the VM has stopped using it. A refused write is
  // sent again (the fetch's retry, the multicast's repair).
  if (!app_area_download_writable(page)) {
    return false;
  }
#endif
  if (s_erased[page >> 5] & (1u << (page & 31))) {
    return true;
  }
  int32_t ret = erase_page(s_base + page * FLASH_PAGE_SIZE);
  if (ret != 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: slot page %lu erase failed (0x%lx)\n", (unsigned long)page,
                  (unsigned long)ret);
    report(s_target, 0, FW_OTA_ERROR, FW_OTA_ERR_ERASE);
    return false;
  }
  s_erased[page >> 5] |= 1u << (page & 31);
  return true;
}

// Erases each page the first time any write touches it: fragments land in
// any order. A fragment straddling a boundary erases the second page first;
// nothing can have been written there, since a page is erased only on the
// first write that touches it and no range is written twice.
bool fw_slot_write_at(uint32_t offset, const uint8_t *buf, size_t len)
{
  s_refused_image = false;   // each write answers for itself, not another writer's begin
  uint32_t limit = (s_image_size + 3u) & ~3u;
  if (len == 0 || (offset & 3u) || (len & 3u) || (uint64_t)offset + len > limit) {
    return false;
  }
#if !defined(FW_SLOT_RAW_BASE)
  // A bundle in transit names its bundle in its first block: one that is not
  // a transit file this core expands, or whose bundle has no room beneath it,
  // is refused there rather than after the whole download.
  if (s_target == FW_IMAGE_APP_Z && offset == 0) {
    bundle_z_t z;
    if (!bundle_z_parse(buf, len < s_image_size ? len : s_image_size, &z) || z.size > s_write_base) {
      core_log(APP_LOG_LEVEL_WARNING, "Slot: a bundle in transit refused at its first block (%lu B to %lu B of room)\n",
               (unsigned long)z.size, (unsigned long)s_write_base);
      report(s_target, 0, FW_OTA_ERROR, FW_OTA_ERR_WRITE);
      s_refused_image = true;
      return false;
    }
  }
  // A core delta names what it rebuilds in its first block: one this core
  // cannot rebuild is refused there, and the goal fetches the GBL at once.
  if (s_target == FW_IMAGE_CORE_D && offset == 0) {
    core_delta_t d;
    if (!cd_header_ok(buf, len < s_image_size ? len : s_image_size, &d)) {
      core_log(APP_LOG_LEVEL_WARNING, "Slot: a core delta refused at its first block\n");
      s_refused_image = true;
      return false;
    }
  }
#endif
  offset += s_write_base;   // a page multiple
  for (uint32_t page = offset / FLASH_PAGE_SIZE; page <= (offset + len - 1u) / FLASH_PAGE_SIZE; page++) {
    if (!erase_once(page)) {
      return false;
    }
  }
  int32_t ret = write_storage(offset, buf, len);
  if (ret != 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: slot write at 0x%lx failed (0x%lx)\n", (unsigned long)offset,
                  (unsigned long)ret);
    report(s_target, 0, FW_OTA_ERROR, FW_OTA_ERR_WRITE);
    return false;
  }
  return true;
}

// ----------------------------------------------------------------- check
//
// bootloader_verifyImage() hashes the whole image in one call, about 2 s for
// a 470 KB image, against an AppMain queue of a few events. The SDK's
// init/continue pair is the same loop split at its natural seam; the check
// runs it CHECK_SLICE_MS at a time and hands AppMain back between slices, with
// the CRC before it sliced the same way. Each slice reaches the next through a
// one-shot timer rather than a direct re-post: a post fails when the queue is
// full, and a check that silently stopped would refuse every begin until the
// next reboot. The timer retries a refused post on the next tick.

typedef enum {
  CHECK_IDLE,
  CHECK_CRC,
  CHECK_PRODUCT,
  CHECK_VERIFY_INIT,
  CHECK_VERIFY,
#if defined(NODESCALE_SECURE_BUILD)
  CHECK_SIGNATURE,
#endif
  CHECK_EXPAND_INIT,
  CHECK_EXPAND,
  /* A core delta's check: the base, the rebuild's memory, then the dry run. */
  CHECK_CD_BASE,
  CHECK_CD_BEGIN,
  CHECK_CD_DRY,
  /* Its commit: give up the application, move the delta to the top, erase,
   * rebuild, read back, end the GBL; then CHECK_CRC to learn the GBL's
   * CRC-32, the product ID and the bootloader's verify, as for any GBL. */
  CHECK_CD_TAKE,
  CHECK_CD_COPY,
  CHECK_CD_COPY_CRC,
  CHECK_CD_ERASE,
  CHECK_CD_WRITE,
  CHECK_CD_READBACK,
  CHECK_CD_END,
} check_phase_t;

/* A bundle in transit expands this much of its bundle per call (about 3 ms),
 * inside the slice's time. */
#define EXPAND_STEP_BYTES 512u

/* The bundle the last transit file expanded into, for its staged record, and
 * the transit file's end while it expands, which the slot still holds. */
static struct {
  uint32_t crc;
  uint32_t size;
  uint32_t transit_end;
  const char *why;
} s_expand;

const char *fw_slot_expand_why(void)
{
  return s_expand.why != NULL ? s_expand.why : "";
}

static struct {
  check_phase_t phase;
  fw_image_target_t target;
  float version;
  uint32_t size;
  uint32_t expect_crc;
  uint32_t offset;
  uint32_t crc;
  uint32_t from;        /* a bundle expanded from a transit file: that file's size */
  fw_slot_check_done_fn done;
  uint32_t slices;
  uint32_t longest_ms;
  bool learn_crc;       /* a GBL just rebuilt: the CRC pass learns its CRC-32 */
  bool yield;           /* end this slice now: a page erased, or waiting */
  bool fresh;           /* the slice's first step: one that erases a page waits for it */
} s_check;

#if !defined(FW_SLOT_RAW_BASE)
/* A core delta: what its dry run found, and its commit's progress. */
/* Each step's work, a few ms, so a slice can stop inside its
 * 20 ms (check_step): image bytes rebuilt, base bytes hashed, delta bytes
 * moved, and stream bytes read back with the image bytes they may expand to. */
#define CD_STEP_BYTES     256u
#define CD_BASE_BYTES     4096u
#define CD_COPY_BYTES     512u
#define CD_READ_BYTES     512u
#define CD_READ_OUT       512u
#define CD_TAKE_WAIT_MS   30000u
static struct {
  bool committing;      /* its commit runs in the check's phases */
  bool took;            /* the application's place was claimed */
  bool writing;         /* the GBL's pages are being written */
  uint32_t stream_len;  /* the dry run's */
  uint32_t stream_crc;
  uint32_t gbl_len;
  uint32_t src;         /* the delta's offset in the slot, and where the commit reads it */
  uint32_t dst;
  uint32_t size;
  uint32_t crc;
  uint32_t page;        /* the next page to copy or erase */
  uint32_t k;           /* the copy's offset in its page; 0 starts the next */
  uint64_t take_ms;
  sha256_ctx_t sha;     /* the base's */
  uint32_t at;
} s_cd;

static uint32_t cd_pages(uint32_t bytes)
{
  return (bytes + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE;
}
#endif

// The parser context bootloader_verifyImage() would keep on its stack, here
// because it outlives each slice. Word-aligned, as init requires.
static uint32_t s_verify_ctx[(BOOTLOADER_STORAGE_VERIFICATION_CONTEXT_SIZE + 3u) / 4u];
static uint8_t s_check_buf[CHECK_READ_LEN] __attribute__((aligned(4)));
static osTimerId_t s_check_timer;
// The timer task could not schedule the check's next slice: fw_slot_poll()
// takes it up from AppMain.
static volatile bool s_check_unscheduled;

#if defined(NODESCALE_SECURE_BUILD)
// A secure build checks a coprocessor image's GBL signature here, before any
// DFU starts: the coprocessor's bootloader would catch a bad one only after it
// had overwritten the coprocessor. The key is the one the build itself was signed
// with (secure_build.sh writes it with sign.py pubkey).
#include "nodescale_signing_key.h"
static const uint8_t s_signing_key[CRYPTO_P256_KEY_LEN] = NODESCALE_SIGNING_KEY_XY;
static gbl_verify_t s_gbl;

static bool gbl_read(void *ctx, uint32_t offset, uint8_t *buf, uint32_t len)
{
  (void)ctx;
  return fw_slot_read_at(offset, buf, len);
}
#endif

static void check_step(void *arg);

static void check_timer_cb(void *arg)
{
  (void)arg;
  if (!post_event_handler(check_step, NULL) && osTimerStart(s_check_timer, 1) != osOK) {
    s_check_unscheduled = true;
  }
}

// The check's next slice, from the timer or else as an event. False when
// neither takes it: nothing would run the check again, so the caller ends it.
static bool check_schedule(void)
{
  if (osTimerStart(s_check_timer, 1) == osOK || post_event_handler(check_step, NULL)) {
    return true;
  }
  if (!s_restore_quiet) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the slot check's next slice could not be scheduled\n");
  }
  return false;
}

static uint32_t le32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Whether the GBL in the slot is built for this board's chip @p target: its
// application tag's product ID is the one this board's images carry.
static bool product_matches(fw_image_target_t target)
{
  const uint8_t *want = fw_target_is(target, FW_APPLY_FED) ? s_fed_product_id : s_self_product_id;
  uint8_t head[GBL_HEAD_LEN];
  if (s_check.size < sizeof head || !fw_slot_read_at(0, head, sizeof head) || le32(head) != GBL_TAG_HEADER) {
    return false;
  }
  // tag id, length, then the value: the header's, then the application's,
  // an ApplicationData_t.
  uint32_t at = 8u + le32(head + 4);
  if (at + 8u + sizeof(ApplicationData_t) > sizeof head || le32(head + at) != GBL_TAG_APPLICATION) {
    return false;
  }
  const uint8_t *product_id = head + at + 8u + offsetof(ApplicationData_t, productId);
  return memcmp(product_id, want, sizeof(((ApplicationData_t *)0)->productId)) == 0;
}

#if !defined(FW_SLOT_RAW_BASE)
static void cd_commit_go(void);
static void cd_commit_fail(const char *why);
static void commit(void *arg);
static const char *s_cd_why;
#endif

static void check_finish(fw_slot_check_result_t result, int32_t ret)
{
  fw_slot_check_done_fn done = s_check.done;
  const char *what = target_name(s_check.target);

#if !defined(FW_SLOT_RAW_BASE)
  core_z_end();
  if (s_cd.committing) {
    // A core delta's commit: it installs, or it ends with nothing installed.
    s_stats.slices = s_check.slices;
    s_stats.longest_ms = s_check.longest_ms;
    s_check.phase = CHECK_IDLE;
    s_check_pending = false;
    s_cd.committing = false;
    if (result == FW_SLOT_CHECK_ARMED) {
      cd_commit_go();
    } else {
      cd_commit_fail(result == FW_SLOT_CHECK_CRC_MISMATCH ? "the rebuilt GBL's CRC changed"
                     : s_cd_why != NULL                   ? s_cd_why
                     : ret != 0                           ? "the bootloader's verify refused it"
                                                          : "the rebuilt GBL is built for another board");
    }
    return;
  }
#endif

  switch (result) {
    case FW_SLOT_CHECK_ARMED:
      if (s_check.target == FW_IMAGE_APP && s_check.from != 0) {
        app_log_info("Bundle staged (%lu B, expanded from %lu B in %lu slices, longest %lu ms)\n",
                     (unsigned long)s_check.size, (unsigned long)s_check.from, (unsigned long)s_check.slices,
                     (unsigned long)s_check.longest_ms);
        break;
      }
      if (s_check.target == FW_IMAGE_APP) {
        app_log_info("Bundle staged (%lu B)\n", (unsigned long)s_check.size);
        break;
      }
      if (s_check.target == FW_IMAGE_DATA) {
        app_log_info("Data file in the slot (%lu B)\n", (unsigned long)s_check.size);
        break;
      }
      if (fw_target_is(s_check.target, FW_APPLY_FED)) {
        // Staged, not armed: no commit applies it. ARMED on its state means
        // staged for the enrolled version (fw_slot_report_staged).
        if (fw_version_eq(fabsf(*props_of(s_check.target).goal), s_check.version)) {
          report(s_check.target, 100, FW_OTA_ARMED, FW_OTA_ERR_NONE);
        }
        app_log_info("%s image v%.1f staged in the slot (%lu slices, longest %lu ms)\n", what,
                     (double)s_check.version, (unsigned long)s_check.slices, (unsigned long)s_check.longest_ms);
        break;
      }
      s_armed_version = s_check.version;
      set_armed_prop(s_check.version);
      report(s_check.target, 100, FW_OTA_ARMED, FW_OTA_ERR_NONE);
      app_log_info("%s image v%.1f armed, holding for commit (%lu slices, longest %lu ms)\n", what,
                   (double)s_check.version, (unsigned long)s_check.slices, (unsigned long)s_check.longest_ms);
      break;
    case FW_SLOT_CHECK_CRC_MISMATCH:
      core_log(APP_LOG_LEVEL_WARNING, "%s image CRC 0x%08lX, not 0x%08lX\n", what,
                    (unsigned long)s_check.crc, (unsigned long)s_check.expect_crc);
      break;
    case FW_SLOT_CHECK_VERIFY_FAILED:
#if !defined(FW_SLOT_RAW_BASE)
      if (s_check.target == FW_IMAGE_CORE_D) {
        // The goal fetches the GBL instead (ota_mgr.c): no error to report.
        core_log(APP_LOG_LEVEL_WARNING, "The core delta v%.1f is not used: %s\n", (double)s_check.version,
                 s_cd_why != NULL ? s_cd_why : "?");
        set_armed_prop(0.0f);
        break;
      }
#endif
      if (s_check.target == FW_IMAGE_APP_Z) {
        core_log(APP_LOG_LEVEL_WARNING, "The bundle in transit (%lu B) did not expand: %s\n",
                 (unsigned long)s_check.size, fw_slot_expand_why());
        break;
      }
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: %s image v%.1f rejected (%s, 0x%lx)\n", what,
                    (double)s_check.version, ret == 0 ? "built for another board" : "bootloader verify",
                    (unsigned long)ret);
      if (fw_target_is(s_check.target, FW_APPLY_SELF) || s_check.target == FW_IMAGE_CORE_D) {
        set_armed_prop(0.0f);
      }
      report(s_check.target, 0, FW_OTA_ERROR, FW_OTA_ERR_VERIFY);
      break;
    case FW_SLOT_CHECK_NOT_RUN:
      if (s_restore_quiet) {
        break;
      }
      core_log(APP_LOG_LEVEL_WARNING, "%s image v%.1f not checked: its next slice could not be scheduled\n", what,
               (double)s_check.version);
      break;
  }
  s_stats.slices = s_check.slices;
  s_stats.longest_ms = s_check.longest_ms;
#if !defined(FW_SLOT_RAW_BASE)
  bundle_z_end();
#endif
  s_expand.transit_end = 0;
  s_check.phase = CHECK_IDLE;
  s_check_pending = false;
  if (done != NULL) {
    done(result);
  }
}

// A check under way whose next slice cannot be scheduled ends now, with
// nothing armed, rather than wait for a slice that never comes: an image's
// as FW_SLOT_CHECK_NOT_RUN, a core delta's commit as a failed commit (its
// goal fetches the GBL).
static void check_stalled(void)
{
#if !defined(FW_SLOT_RAW_BASE)
  if (s_cd.committing) {
    s_cd_why = "its next slice could not be scheduled";
    check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
    return;
  }
#endif
  // A core delta's check that stalls after its base passed keeps the refusal
  // the base wrote, as for any failure of a delta (FirmwareUpdate.md): its goal
  // fetches the GBL. One that stalls before writes none.
  check_finish(FW_SLOT_CHECK_NOT_RUN, 0);
}

static void commit_reboot(void);

void fw_slot_poll(void)
{
  if (s_reboot_ms != 0) {
    if ((int32_t)((uint32_t)get_system_time_ms() - s_reboot_ms) >= (int32_t)COMMIT_DELAY_MS) {
      commit_reboot();
    }
    return;   // committing: nothing to check or arm
  }
  if (s_refused_ms != 0 && !s_held && (int32_t)((uint32_t)get_system_time_ms() - s_refused_ms) >= (int32_t)REARM_MS) {
    // As at a boot: checked again, then armed.
    s_refused_ms = 0;
    s_staged.image_id = 0;
    s_restore_again = true;
  }
  if (s_restore_again && !s_check_pending && !s_leased && s_staged.image_id == 0) {
    s_restore_again = false;
    s_restore_quiet = true;
    fw_slot_restore_staged();
  }
  if (!s_check_unscheduled) {
    return;
  }
  s_check_unscheduled = false;
  if (s_check_pending && !check_schedule()) {
    check_stalled();
  }
}

#if !defined(FW_SLOT_RAW_BASE)
// ------------------------------------------------------------ core delta
//
// The check of a core delta (after its CRC-32): the base, then the dry run,
// which arms it. Its commit (cd_commit_start()) runs in the same phases:
// the application's place, the delta moved to the slot's top, the GBL's
// pages erased one a slice, the rebuild written, read back, and its end tag;
// then the CRC, product ID and verify of any GBL, and only then the install.

static core_delta_t s_cd_d;

static bool cd_fail(const char *why)
{
  s_cd_why = why;
  return false;
}

// The record of a core delta tried or refused, by its goal's version: a
// reset in the middle of one leaves it, so the goal is fetched whole after.
static float s_latch;
static bool s_latch_loaded;

static float latch_get(void)
{
  if (!s_latch_loaded) {
    uint32_t type;
    size_t len;
    float v = 0.0f;
    if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_CORE_DELTA, &type, &len) == ECODE_NVM3_OK && len == sizeof v &&
        nvm3_readData(nvm3_defaultHandle, NV_KEY_CORE_DELTA, &v, sizeof v) == ECODE_NVM3_OK) {
      s_latch = v;
    }
    s_latch_loaded = true;
  }
  return s_latch;
}

bool fw_slot_delta_refused(float version)
{
  float v = latch_get();
  return v != 0.0f && fw_version_eq(v, version);
}

bool fw_slot_delta_wanted(float version)
{
  if (!NODESCALE_CORE_DELTA) {
    return false;   // a build with no rebuild (core_z.h)
  }
  BootloaderInformation_t info;
  bootloader_getInfo(&info);
  uint32_t enforced = BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_SIGNATURE | BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_ENCRYPTION;
  return (info.capabilities & enforced) == 0 && !fw_slot_delta_refused(version);
}

// Refused in NV too, so a reset after this fetches the goal whole; false
// when NV did not take it (the refusal then holds this boot only).
static bool refuse(float version)
{
  bool kept = fw_slot_delta_refused(version) ||
              nvm3_writeData(nvm3_defaultHandle, NV_KEY_CORE_DELTA, &version, sizeof version) == ECODE_NVM3_OK;
  if (!kept) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the core delta's record did not write\n");
  }
  s_latch = version;
  s_latch_loaded = true;
  return kept;
}

void fw_slot_delta_refuse(float version)
{
  (void)refuse(version);
}

static void latch_clear(void)
{
  if (latch_get() != 0.0f) {
    (void)nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_CORE_DELTA);
  }
  s_latch = 0.0f;
}

void fw_slot_delta_forget_except(float goal)
{
  float v = latch_get();
  if (v != 0.0f && !fw_version_eq(v, goal)) {
    latch_clear();
  }
}

void fw_slot_delta_goal_seen(float goal, float cur)
{
  goal = fabsf(goal);   // a negative goal is an enrollment for the same version
  if (fw_version_eq(goal, cur)) {
    fw_slot_delta_forget_except(0.0f);   // met
  } else if (goal != 0.0f) {
    fw_slot_delta_forget_except(goal);   // a goal other than the refused one
  }
  // No goal (0): not a change of goal. A goal property that reads 0 for a
  // moment, before NV restores it or while a write is in flight, keeps the
  // refusal rather than letting the next fetch of the same goal try the delta.
}

// After the delta's CRC-32: its header, then the base's SHA-256 in slices.
static bool cd_check_begin(void)
{
  if (!NODESCALE_CORE_DELTA) {
    return cd_fail(core_z_why());   // never asked for (fw_slot_delta_wanted())
  }
  const uint8_t *map = fw_slot_mapped();
  s_cd_why = NULL;
  if (map == NULL || !cd_header_ok(map + s_write_base, s_check.size, &s_cd_d)) {
    return cd_fail("not a core delta this core rebuilds");
  }
  sha256_init(&s_cd.sha);
  s_cd.at = 0;
  s_cd.src = s_write_base;
  s_cd.size = s_check.size;
  s_check.phase = CHECK_CD_BASE;
  return true;
}

// One step of the delta's move, its pages from the top down, CD_COPY_BYTES
// at a time. A page's first step erases it, and starts a slice.
static bool cd_copy_step(void)
{
  if (s_cd.k == 0) {
    if (!s_check.fresh) {
      s_check.yield = true;
      return true;
    }
    s_cd.page--;
  }
  const uint8_t *map = fw_slot_mapped();
  uint32_t end = s_cd.k + CD_COPY_BYTES;
  for (; s_cd.k < end; s_cd.k += sizeof s_check_buf) {
    uint32_t from = s_cd.src + s_cd.page * FLASH_PAGE_SIZE + s_cd.k;
    if (s_cd.k >= FLASH_PAGE_SIZE || from >= s_cd.src + s_cd.size) {
      s_cd.k = 0;
      break;
    }
    // The last piece ends at the delta's last word: the slot takes nothing past it.
    uint32_t n = s_cd.src + s_cd.size - from;
    n = n < sizeof s_check_buf ? (n + 3u) & ~3u : sizeof s_check_buf;
    memcpy(s_check_buf, map + from, n);   // the flash is never read and written at once
    if (!fw_slot_write_at(s_cd.dst + s_cd.page * FLASH_PAGE_SIZE + s_cd.k, s_check_buf, n)) {
      return cd_fail("the delta did not copy");
    }
  }
  return true;
}

// One step of a core delta's phase; false with s_cd_why on any failure.
static bool cd_step(void)
{
  if (!NODESCALE_CORE_DELTA) {
    return cd_fail(core_z_why());
  }
  const uint8_t *map = fw_slot_mapped();
  switch (s_check.phase) {
    case CHECK_CD_BASE: {
      uint32_t n = s_cd_d.stream.base_len - s_cd.at;
      if (n > CD_BASE_BYTES) {
        n = CD_BASE_BYTES;
      }
      sha256_update(&s_cd.sha, FW_SLOT_CORE_IMAGE + s_cd.at, n);
      s_cd.at += n;
      if (s_cd.at < s_cd_d.stream.base_len) {
        return true;
      }
      uint8_t sha[SHA256_LEN];
      sha256_final(&s_cd.sha, sha);
      if (memcmp(sha, s_cd_d.base_id, CORE_DELTA_BASE_ID_LEN) != 0) {
        return cd_fail("the running core is not the delta's base");
      }
      // From here a reset (a fault in the rebuild, the watchdog) leaves the
      // goal refused, and the next attempt fetches the GBL; without that
      // record the rebuild does not run.
      if (!refuse(s_check.version)) {
        return cd_fail("the core delta's record did not write");
      }
      s_check.phase = CHECK_CD_BEGIN;
      return true;
    }

    case CHECK_CD_BEGIN:
      if (!core_z_begin(map + s_cd.src, s_cd.size, &s_cd_d, FW_SLOT_CORE_IMAGE, NULL, 0, 0)) {
        return cd_fail(core_z_why());
      }
      s_check.phase = CHECK_CD_DRY;
      return true;

    case CHECK_CD_DRY:
    case CHECK_CD_WRITE:
      if (core_z_ending() && !s_check.fresh) {
        s_check.yield = true;   // the stream's end starts a slice
        return true;
      }
      switch (core_z_step(CD_STEP_BYTES)) {
        case CORE_Z_MORE:
          return true;
        case CORE_Z_FAILED:
          return cd_fail(core_z_why());
        case CORE_Z_DONE:
          break;
      }
      if (s_check.phase == CHECK_CD_WRITE) {
        s_check.phase = CHECK_CD_READBACK;
        return true;
      }
      s_cd.stream_len = core_z_stream_len();
      s_cd.stream_crc = core_z_stream_crc();
      s_cd.gbl_len = core_z_gbl_len();
      s_cd.crc = s_check.expect_crc;
      // At the commit the delta lies at the slot's top and the GBL beneath it.
      if (cd_pages(s_cd.gbl_len) + cd_pages(s_cd.size) > LAYOUT_SLOT_SIZE / FLASH_PAGE_SIZE) {
        return cd_fail("no room for the rebuilt GBL");
      }
      latch_clear();
      check_finish(FW_SLOT_CHECK_ARMED, BOOTLOADER_OK);
      return true;

    case CHECK_CD_TAKE:
      if (!s_cd.took) {
        if (app_area_admit(LAYOUT_SLOT_SIZE / FLASH_PAGE_SIZE, true, false) == SLOT_DL_REFUSED) {
          return cd_fail("the application's place was refused");
        }
        s_cd.took = true;
        s_cd.take_ms = get_system_time_ms();
      }
      // The application's pages are the commit's once the VM has started
      // again without them. The slot's top page is the copy's first, and the
      // application's: asking for it releases the application.
      if (!app_area_download_writable(LAYOUT_SLOT_SIZE / FLASH_PAGE_SIZE - 1u)) {
        if (get_system_time_ms() - s_cd.take_ms > CD_TAKE_WAIT_MS) {
          return cd_fail("the application's pages stayed busy");
        }
        s_check.yield = true;
        return true;
      }
      s_check.phase = s_cd.dst != s_cd.src ? CHECK_CD_COPY : CHECK_CD_ERASE;
      return true;

    case CHECK_CD_COPY:
      if (s_cd.page != 0 || s_cd.k != 0) {
        return cd_copy_step();
      }
      s_cd.at = 0;
      s_check.crc = 0;
      s_check.phase = CHECK_CD_COPY_CRC;
      return true;

    case CHECK_CD_COPY_CRC: {
      uint32_t n = s_cd.size - s_cd.at;
      if (n > 4096u) {
        n = 4096u;
      }
      s_check.crc = crc32_update(s_check.crc, map + s_cd.dst + s_cd.at, n);
      s_cd.at += n;
      if (s_cd.at < s_cd.size) {
        return true;
      }
      if (s_check.crc != s_cd.crc) {
        return cd_fail("the moved delta does not read back");
      }
      s_cd.page = 0;
      s_check.phase = CHECK_CD_ERASE;
      return true;
    }

    case CHECK_CD_ERASE:
      if (s_cd.page < cd_pages(s_cd.gbl_len)) {
        s_cd.writing = true;
        if (!erase_once(s_cd.page)) {
          return cd_fail("a slot page did not erase");
        }
        s_cd.page++;
        s_check.yield = true;
        return true;
      }
      s_check.phase = CHECK_CD_WRITE;
      return true;

    case CHECK_CD_READBACK:
      switch (core_z_readback_step(map, CD_READ_BYTES, CD_READ_OUT)) {
        case CORE_Z_MORE:
          return true;
        case CORE_Z_FAILED:
          return cd_fail(core_z_why());
        case CORE_Z_DONE:
          break;
      }
      s_check.phase = CHECK_CD_END;
      return true;

    case CHECK_CD_END:
      // The end tag last: until now the slot held no GBL the bootloader
      // would take.
      if (!core_z_finish_gbl()) {
        return cd_fail("the GBL's end did not write");
      }
      s_check.target = self_target();
      s_check.size = s_cd.gbl_len;
      s_check.offset = 0;
      s_check.crc = 0;
      s_check.learn_crc = true;
      s_check.phase = CHECK_CRC;
      return true;

    default:
      return cd_fail("no such step");
  }
}

// The commit property for an armed core delta: a preflight that changes nothing, then
// the commit's phases. False: the image stays armed, and the gateway commits
// again later.
// A commit that waits for the rebuild's memory: after this many asks, or this
// long since the first, the delta is given up for the GBL. The commit is asked
// again about once a second, so the count ends a wait in about half a minute
// and the time bounds one asked more slowly; either leaves the GBL's fetch
// and commit most of the rollout's window, and the GBL needs no rebuild memory.
#define CD_HEAP_REFUSALS 30u
#define CD_HEAP_WAIT_MS  (5u * 60u * 1000u)
static struct {
  float version;   // the armed version the refusals count toward, or 0
  uint32_t refusals;
  uint64_t first_ms;
} s_cd_heap;

static bool cd_commit_start(float version)
{
  if (!NODESCALE_CORE_DELTA) {
    return false;
  }
  const uint8_t *map = fw_slot_mapped();
  core_delta_t d;
  if (s_held || s_leased || map == NULL || s_cd.crc != s_staged.image_id ||
      s_check_timer == NULL) {
    return false;
  }
  uint32_t src = s_staged.at, size = s_staged.size;
  if (!cd_header_ok(map + src, size, &d)) {
    return false;
  }
  uint32_t slot_pages = LAYOUT_SLOT_SIZE / FLASH_PAGE_SIZE;
  bool take = cd_pages(s_cd.gbl_len) > src / FLASH_PAGE_SIZE;
  uint32_t dst = take ? (slot_pages - cd_pages(size)) * FLASH_PAGE_SIZE : src;
  // All of the rebuild's memory, before anything is given up. It reads the
  // delta where it will lie once moved.
  const char *busy = take && !app_area_core_take_ok() ? "the application's area is busy"
                     : !core_z_begin(map + dst, size, &d, FW_SLOT_CORE_IMAGE, fw_slot_write_at, s_cd.stream_len,
                                     s_cd.stream_crc)
                         ? core_z_why()
                         : NULL;
  // The goal manager asks again each second while the commit property stands: a reason
  // is logged once, until another takes its place.
  static const char *s_waits;
  if (busy != s_waits && busy != NULL) {
    core_log(APP_LOG_LEVEL_WARNING, "%s commit v%.1f waits: %s\n", self_name(), (double)version, busy);
  }
  s_waits = busy;
  // A rebuild that cannot have its memory (anything but the application's
  // area being busy) waits only so long: what holds the heap for a moment (an
  // application starting, a collection, a transfer) lets go within seconds,
  // so CD_HEAP_REFUSALS asks or CD_HEAP_WAIT_MS since the first is a heap
  // that will not give it before a reboot. The delta is then refused and
  // disarmed, and the goal fetches the GBL, which commits with no rebuild.
  bool heap = busy != NULL && !(take && !app_area_core_take_ok());
  if (!heap || !fw_version_eq(s_cd_heap.version, version)) {
    s_cd_heap.version = heap ? version : 0.0f;
    s_cd_heap.refusals = 0;
    s_cd_heap.first_ms = get_system_time_ms();
  }
  if (heap && (++s_cd_heap.refusals >= CD_HEAP_REFUSALS ||
               get_system_time_ms() - s_cd_heap.first_ms >= CD_HEAP_WAIT_MS)) {
    core_log(APP_LOG_LEVEL_WARNING, "%s commit v%.1f: no memory to rebuild it; fetching the GBL\n", self_name(),
             (double)version);
    s_cd_heap.version = 0.0f;
    (void)refuse(version);
    s_armed_version = 0.0f;
    set_armed_prop(0.0f);
    fw_slot_forget_staged();
    report_self(0, FW_OTA_DOWNLOADING, FW_OTA_ERR_NONE);
    return false;
  }
  if (busy != NULL) {
    return false;
  }
  s_cd_heap.version = 0.0f;
  if (!refuse(version)) {
    // Refused in RAM: the goal fetches the GBL, which commits without a rebuild.
    core_z_end();
    s_armed_version = 0.0f;
    set_armed_prop(0.0f);
    fw_slot_forget_staged();
    report_self(0, FW_OTA_DOWNLOADING, FW_OTA_ERR_NONE);
    return false;
  }
  app_log_info("%s commit v%.1f accepted: rebuilding the core from its delta\n", self_name(), (double)version);
  s_committing = true;
  s_armed_version = 0.0f;
  fw_target_props_t self = self_props();
  if (self.sta != NULL) {
    *self.sta = FW_OTA_COMMITTING;
  }
  fw_slot_forget_staged();
  s_cd.committing = true;
  s_cd.took = false;
  s_cd.writing = false;
  s_cd.src = src;
  s_cd.dst = dst;
  s_cd.size = size;
  s_cd.page = dst != src ? cd_pages(size) : 0;
  s_cd.k = 0;
  s_target = self_target();
  s_write_base = 0;
  s_image_size = dst + size;   // the GBL beneath the delta
  memset(s_erased, 0, sizeof s_erased);
  memset(&s_check, 0, sizeof s_check);
  s_check.target = FW_IMAGE_CORE_D;
  s_check.version = version;
  s_check.phase = take ? CHECK_CD_TAKE : CHECK_CD_ERASE;
  s_check_pending = true;
  if (!check_schedule()) {
    check_stalled();
    return false;
  }
  return true;
}

// The rebuilt GBL passed every check: install it, unless the goal moved on.
static void cd_commit_go(void)
{
  fw_target_props_t p = self_props();
  float version = s_check.version;
  s_cd.writing = false;
  s_image_size = s_cd.gbl_len;
  fw_slot_stage_record(self_target(), version, s_check.expect_crc, s_cd.gbl_len);
  if (p.goal == NULL || !fw_version_eq(fabsf(*p.goal), version) || s_held) {
    // An ordinary armed image now: the changed goal disarms it, as any.
    s_committing = false;
    s_armed_version = version;
    report_self(100, FW_OTA_ARMED, FW_OTA_ERR_NONE);
    app_area_take_end();
    s_cd.took = false;
    app_log_info("%s image v%.1f rebuilt and armed; the goal moved, so not installed\n", self_name(),
                 (double)version);
    return;
  }
  app_log_info("%s image v%.1f rebuilt from its delta (%lu B, %lu slices, longest %lu ms)\n", self_name(),
               (double)version,
               (unsigned long)s_cd.gbl_len, (unsigned long)s_check.slices, (unsigned long)s_check.longest_ms);
  if (!post_event_handler(commit, NULL)) {
    commit(NULL);
  }
}

// The commit failed: nothing installs. A GBL begun is ended by erasing the
// slot's first page, the application's place is free again, and the goal,
// refused as a delta, fetches the GBL.
static void cd_commit_fail(const char *why)
{
  fw_target_props_t p = self_props();
  core_z_end();
  if (s_cd.writing) {
    int32_t ret = erase_page(s_base);
    if (ret != 0) {
      // A GBL whose end tag was written stays installable while its first
      // page does: said, so the node's log tells why one installs later.
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: slot page 0 erase failed (0x%lx); the rebuilt GBL may stay\n",
               (unsigned long)ret);
    }
  }
  memset(s_erased, 0, sizeof s_erased);
  if (s_cd.took) {
    app_area_take_end();
  }
  s_cd.took = false;
  s_cd.writing = false;
  s_committing = false;
  s_armed_version = 0.0f;
  set_armed_prop(0.0f);
  if (p.cmt != NULL) {
    *p.cmt = 0.0f;
  }
  fw_slot_forget_staged();
  report_self(0, FW_OTA_DOWNLOADING, FW_OTA_ERR_NONE);
  core_log(APP_LOG_LEVEL_WARNING, "%s commit v%.1f from its delta failed: %s; fetching the GBL\n", self_name(),
           (double)s_check.version, why != NULL ? why : "?");
}
#else
// A coprocessor dev kit (FW_SLOT_RAW_BASE) rebuilds no core: every goal is
// fetched whole.
bool fw_slot_delta_wanted(float version)
{
  (void)version;
  return false;
}

bool fw_slot_delta_refused(float version)
{
  (void)version;
  return true;
}

void fw_slot_delta_refuse(float version)
{
  (void)version;
}

void fw_slot_delta_forget_except(float goal)
{
  (void)goal;
}

void fw_slot_delta_goal_seen(float goal, float cur)
{
  (void)goal;
  (void)cur;
}
#endif

bool fw_slot_committing(void)
{
  return s_committing;
}

bool fw_slot_rebooting(void)
{
  return s_reboot_ms != 0;
}

#if !defined(FW_SLOT_RAW_BASE)
// A delta names its base by the start of that bundle's SHA-256, which the
// running bundle reports as app.hash, 16 lowercase hex digits (the gateway
// names the delta by them): a delta made from any other bundle, or met with
// none running, is refused before its expansion erases a page, rather than
// after it as a CRC-32 that fails.
static bool runs_base(const bundle_z_t *z)
{
  static const char hex[] = "0123456789abcdef";
  const char *hash = features_get_app()->hash;
  for (int i = 0; i < BUNDLE_Z_BASE_ID_LEN; i++) {
    // An empty or short hash ends at its '\0', which is no digit.
    if (hash[2 * i] != hex[z->base_id[i] >> 4] || hash[2 * i + 1] != hex[z->base_id[i] & 0xF]) {
      return false;
    }
  }
  return true;
}
#endif

// AppMain. One slice: the CRC, the product ID, then (the core's own image) the bootloader's
// verify, until the slice's time is spent.
static void check_step(void *arg)
{
  (void)arg;
  uint32_t start = (uint32_t)sl_sleeptimer_get_tick_count64();
  uint32_t budget = sl_sleeptimer_ms_to_tick(CHECK_SLICE_MS);
  int32_t ret;

  s_check.slices++;
  // A step's cost is about its phase's: the slice takes another step of the
  // same phase only while half again its longest so far would still end
  // inside the budget, and a new phase starts a slice.
  uint32_t now = start, step_max = 0;
  check_phase_t phase;
  s_check.fresh = true;
  do {
    phase = s_check.phase;
    switch (s_check.phase) {
      case CHECK_IDLE:
        return;

      case CHECK_CRC:
        if (s_check.offset >= s_check.size) {
          if (s_check.learn_crc) {
            // A GBL the commit just rebuilt and checked: its CRC-32 is what
            // its staged record names.
            s_check.expect_crc = s_check.crc;
            s_check.learn_crc = false;
          }
          if (s_check.crc != s_check.expect_crc) {
            check_finish(FW_SLOT_CHECK_CRC_MISMATCH, 0);
            return;
          }
#if !defined(FW_SLOT_RAW_BASE)
          if (s_check.target == FW_IMAGE_CORE_D) {
            if (!cd_check_begin()) {
              check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
              return;
            }
            break;
          }
#endif
          s_check.phase = s_check.target == FW_IMAGE_APP_Z ? CHECK_EXPAND_INIT : CHECK_PRODUCT;
          break;
        }
        {
          uint32_t n = s_check.size - s_check.offset;
          if (n > sizeof s_check_buf) {
            n = sizeof s_check_buf;
          }
          if (!fw_slot_read_at(s_check.offset, s_check_buf, n)) {
            s_check.crc = ~s_check.expect_crc;   // an unreadable slot does not hold the image
            check_finish(FW_SLOT_CHECK_CRC_MISMATCH, 0);
            return;
          }
          s_check.crc = crc32_update(s_check.crc, s_check_buf, n);
          s_check.offset += n;
        }
        break;

      case CHECK_PRODUCT:
        // A bundle is no GBL: its own check (bundle_mgr.c) follows; a data
        // file's is the application's that asked for it.
        if (s_check.target == FW_IMAGE_APP || s_check.target == FW_IMAGE_DATA) {
          check_finish(FW_SLOT_CHECK_ARMED, BOOTLOADER_OK);
          return;
        }
        if (!product_matches(s_check.target)) {
          s_stats.product_refused++;
          check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
          return;
        }
        // The main SoC's bootloader cannot vouch for another chip's GBL; the
        // coprocessor's bootloader checks its own at the end of the DFU.
        // With no bootloader slot (a coprocessor dev kit) the CRC and the
        // product are all there is.
#if defined(FW_SLOT_RAW_BASE)
        if (true) {
#else
        if (fw_target_is(s_check.target, FW_APPLY_FED)) {
#endif
#if defined(NODESCALE_SECURE_BUILD)
          if (fw_target_is(s_check.target, FW_APPLY_FED)) {
            gbl_verify_init(&s_gbl, s_check.size, s_signing_key, gbl_read, NULL);
            s_check.phase = CHECK_SIGNATURE;
            break;
          }
#endif
          check_finish(FW_SLOT_CHECK_ARMED, BOOTLOADER_OK);
          return;
        }
        s_check.phase = CHECK_VERIFY_INIT;
        break;

#if defined(NODESCALE_SECURE_BUILD)
      case CHECK_SIGNATURE: {
        // One bounded step: one slot read of at most CHECK_READ_LEN bytes, or the ECDSA verify.
        gbl_verify_result_t r = gbl_verify_step(&s_gbl, s_check_buf);
        if (r == GBL_VERIFY_CONTINUE) {
          break;
        }
        if (r == GBL_VERIFY_OK) {
          check_finish(FW_SLOT_CHECK_ARMED, BOOTLOADER_OK);
        } else {
          core_log(APP_LOG_LEVEL_ERROR, "ERROR: coprocessor image refused before its DFU: %s (%s)\n",
                   gbl_verify_result_name(r), s_gbl.reason);
          check_finish(FW_SLOT_CHECK_VERIFY_FAILED, (int32_t)r);
        }
        return;
      }
#endif

      case CHECK_VERIFY_INIT:
        ret = bootloader_initVerifyImage(SLOT_ID, s_verify_ctx, sizeof s_verify_ctx);
        if (ret != BOOTLOADER_OK) {
          check_finish(FW_SLOT_CHECK_VERIFY_FAILED, ret);
          return;
        }
        s_check.phase = CHECK_VERIFY;
        break;

#if !defined(FW_SLOT_RAW_BASE)
      case CHECK_EXPAND_INIT:
        // The transit file passed its CRC: expand it into the slot's start,
        // below it, as the bundle, then check that like any bundle.
        {
          const uint8_t *src = fw_slot_mapped();
          bundle_z_t z;
          // A delta's base: the application's image, read in place.
          uint32_t image_addr = 0;
          uint32_t image_len = app_area_segment(0, &image_addr);
          s_expand.why = NULL;
          if (src == NULL || !bundle_z_parse(src + s_write_base, s_check.size, &z)) {
            s_expand.why = "not a bundle in transit this core expands";
          } else if (z.method == BUNDLE_Z_DELTA && bundle_mgr_trial()) {
            // The image is the trial's bundle, app.hash still the one before it.
            s_expand.why = "a bundle is on trial, so app.hash is not the image's";
          } else if (z.method == BUNDLE_Z_DELTA && !runs_base(&z)) {
            s_expand.why = "the running bundle is not the delta's base";
          } else if (z.size > s_write_base) {
            s_expand.why = "no room for the bundle below it";
          } else if (!bundle_z_begin(src + s_write_base, s_check.size, &z, fw_slot_write_at,
                                     image_len != 0 ? (const uint8_t *)(uintptr_t)image_addr : NULL, image_len)) {
            s_expand.why = bundle_z_why();
          }
          if (s_expand.why != NULL) {
            check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
            return;
          }
          s_expand.crc = z.crc;
          s_expand.size = z.size;
          s_expand.transit_end = s_write_base + s_check.size;
          s_target = FW_IMAGE_APP;
          s_write_base = 0;
          s_image_size = z.size;
          s_check.phase = CHECK_EXPAND;
        }
        break;

      case CHECK_EXPAND: {
        // A step whose writes reach a page not yet erased erases it (about
        // 13 ms more): it starts a slice.
        uint32_t page = (bundle_z_out() + EXPAND_STEP_BYTES - 1u) / FLASH_PAGE_SIZE;
        if (!s_check.fresh && !(s_erased[page >> 5] & (1u << (page & 31)))) {
          s_check.yield = true;
          break;
        }
        switch (bundle_z_step(EXPAND_STEP_BYTES)) {
          case BUNDLE_Z_MORE:
            break;
          case BUNDLE_Z_DONE:
            // Read back what was written, as any image is checked.
            app_area_low((s_expand.size + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE);
            s_expand.transit_end = 0;
            s_check.from = s_check.size;
            s_check.target = FW_IMAGE_APP;
            s_check.size = s_expand.size;
            s_check.expect_crc = s_expand.crc;
            s_check.offset = 0;
            s_check.crc = 0;
            s_check.phase = CHECK_CRC;
            break;
          case BUNDLE_Z_FAILED:
            s_expand.why = bundle_z_why();
            s_check.target = FW_IMAGE_APP_Z;
            check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
            return;
        }
        break;
      }
      case CHECK_CD_BASE:
      case CHECK_CD_BEGIN:
      case CHECK_CD_DRY:
      case CHECK_CD_TAKE:
      case CHECK_CD_COPY:
      case CHECK_CD_COPY_CRC:
      case CHECK_CD_ERASE:
      case CHECK_CD_WRITE:
      case CHECK_CD_READBACK:
      case CHECK_CD_END:
        if (!cd_step()) {
          check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
          return;
        }
        if (s_check.phase == CHECK_IDLE) {
          return;   // the dry run armed it
        }
        break;
#else
      case CHECK_EXPAND_INIT:
      case CHECK_EXPAND:
      case CHECK_CD_BASE:
      case CHECK_CD_BEGIN:
      case CHECK_CD_DRY:
      case CHECK_CD_TAKE:
      case CHECK_CD_COPY:
      case CHECK_CD_COPY_CRC:
      case CHECK_CD_ERASE:
      case CHECK_CD_WRITE:
      case CHECK_CD_READBACK:
      case CHECK_CD_END:
        check_finish(FW_SLOT_CHECK_VERIFY_FAILED, 0);
        return;
#endif

      case CHECK_VERIFY:
        ret = bootloader_continueVerifyImage(s_verify_ctx, NULL);
        if (ret == BOOTLOADER_ERROR_PARSE_SUCCESS) {
          check_finish(FW_SLOT_CHECK_ARMED, BOOTLOADER_OK);
          return;
        }
        if (ret != BOOTLOADER_ERROR_PARSE_CONTINUE) {
          check_finish(FW_SLOT_CHECK_VERIFY_FAILED, ret);
          return;
        }
        break;
    }
    s_check.fresh = false;
    uint32_t then = now;
    now = (uint32_t)sl_sleeptimer_get_tick_count64();
    if (now - then > step_max) {
      step_max = now - then;
    }
  } while (!s_check.yield && s_check.phase == phase && now - start + step_max + step_max / 2u <= budget);
  s_check.yield = false;

  uint32_t ms = sl_sleeptimer_tick_to_ms(now - start);
  if (ms > s_check.longest_ms) {
    s_check.longest_ms = ms;
  }
  if (!check_schedule()) {
    check_stalled();
  }
}

bool fw_slot_check_pending(void)
{
  return s_check_pending;
}

bool fw_slot_check_start(fw_image_target_t target, float version, uint32_t size, uint32_t expect_crc,
                         fw_slot_check_done_fn done)
{
  if (s_check_pending || s_leased || size == 0) {
    return false;
  }
  if (s_check_timer == NULL) {
    s_check_timer = osTimerNew(check_timer_cb, osTimerOnce, NULL, NULL);
    if (s_check_timer == NULL) {
      if (!s_restore_quiet) {
        core_log(APP_LOG_LEVEL_ERROR, "ERROR: the slot check's timer is unavailable\n");
      }
      return false;
    }
  }
  s_check_pending = true;
  // Nothing is armed until the check passes: a commit that lands mid-check
  // finds no armed version and is refused.
  s_armed_version = 0.0f;
  memset(&s_check, 0, sizeof s_check);
  s_check.target = target;
  s_check.version = version;
  s_check.size = size;
  s_check.expect_crc = expect_crc;
  s_check.done = done;
  s_check.phase = CHECK_CRC;
  s_check_unscheduled = false;
#if !defined(FW_SLOT_RAW_BASE)
  bootloader_init();
#endif
  if (!check_schedule()) {
    // Not started: refused, as a busy slot's would be.
    s_check.phase = CHECK_IDLE;
    s_check_pending = false;
    return false;
  }
  s_stats.checks++;
  if (!s_restore_quiet) {
    app_log_info("Checking the %s image v%.1f in the slot\n", target_name(target), (double)version);
  }
  return true;
}

// ---------------------------------------------------------- staged record

void fw_slot_stage_record(fw_image_target_t target, float version, uint32_t image_id, uint32_t size)
{
  staged_nv_t rec = { .target = (uint8_t)target, .version = version, .image_id = image_id, .size = size };
  size_t len = STAGED_NV_V1_LEN;
  if (target == FW_IMAGE_CORE_D) {
    rec.at = s_write_base;
    len = sizeof rec;
  }
  if (target == FW_IMAGE_APP_Z) {
    // What is staged is the bundle it expanded into; the transit file is
    // remembered so a campaign of it finds it staged (fw_slot_holds_staged()).
    rec = (staged_nv_t){ .target = FW_IMAGE_APP, .version = version, .image_id = s_expand.crc,
                         .size = s_expand.size, .src_id = image_id };
    len = STAGED_NV_V2_LEN;
  }
  // Without a transit file the record keeps its older 16 bytes, so an older
  // core installed from it still reads it (its commit's reset reason).
  s_staged_since_boot = true;
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &rec, len);
  if (ec != ECODE_NVM3_OK) {
    // Held for this boot; it just will not survive one.
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the staged record did not write (0x%08lX)\n", (unsigned long)ec);
  }
  s_staged = rec;
}

bool fw_slot_holds_staged(fw_image_target_t target, float version, uint32_t image_id)
{
  if (target == FW_IMAGE_APP_Z) {
    // The bundle a transit file expanded into.
    return s_staged.image_id != 0 && s_staged.src_id == image_id && s_staged.target == FW_IMAGE_APP &&
           fw_version_eq(s_staged.version, version);
  }
  return s_staged.image_id != 0 && s_staged.image_id == image_id && s_staged.target == target &&
         fw_version_eq(s_staged.version, version);
}

bool fw_slot_any_staged(void)
{
  uint32_t type;
  size_t len;
  return s_staged.image_id != 0 || s_armed_version > 0.0f || s_committing ||
         nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &type, &len) == ECODE_NVM3_OK;
}

uint32_t fw_slot_staged_image_id(void)
{
  return s_staged.image_id;
}

fw_image_target_t fw_slot_staged_target(void)
{
  return (fw_image_target_t)s_staged.target;
}

float fw_slot_staged_version(void)
{
  return s_staged.image_id != 0 ? s_staged.version : 0.0f;
}

float fw_slot_coproc_staged_version(void)
{
  return (s_staged.image_id != 0 && fw_target_is(s_staged.target, FW_APPLY_FED)) ? s_staged.version : 0.0f;
}

uint32_t fw_slot_coproc_staged_size(void)
{
  return fw_slot_coproc_staged_version() > 0.0f ? s_staged.size : 0;
}

uint32_t fw_slot_app_staged_size(void)
{
  return (s_staged.image_id != 0 && s_staged.target == FW_IMAGE_APP) ? s_staged.size : 0;
}

const uint8_t *fw_slot_mapped(void)
{
  if (s_base == 0) {
    (void)fw_slot_size();
  }
  return s_base != 0 ? (const uint8_t *)(uintptr_t)s_base : NULL;
}

void fw_slot_report_staged(fw_image_target_t target, float enrolled_version)
{
  if (!fw_target_is(target, FW_APPLY_FED)) {
    return;
  }
  fw_target_props_t p = props_of(target);
  float staged = (s_staged.image_id != 0 && s_staged.target == target) ? s_staged.version : 0.0f;
  if (fw_version_eq(staged, enrolled_version)) {
    report(target, 100, FW_OTA_ARMED, FW_OTA_ERR_NONE);
  } else if (*p.sta == FW_OTA_ARMED) {
    *p.pct = 0;
    *p.sta = FW_OTA_IDLE;
  }
}

void fw_slot_retire_coproc_if_running(float coproc_cur, float coproc_goal)
{
  float staged = fw_slot_coproc_staged_version();
  if (staged > 0.0f && coproc_goal >= 0.0f && fw_version_eq(staged, coproc_cur) && !s_leased) {
    app_log_info("The staged coprocessor image v%.1f is running; record cleared\n", (double)staged);
    fw_slot_forget_staged();
  }
}

bool fw_slot_lease(bool leased)
{
  if (leased && s_check_pending) {
    return false;
  }
  s_leased = leased;
  return true;
}

// The record a boot restore is checking.
static staged_nv_t s_restore;

static void restore_done(fw_slot_check_result_t result)
{
  if (result == FW_SLOT_CHECK_NOT_RUN) {
    // Not checked, not wrong: the record stays, and fw_slot_poll() checks it
    // again. Until then nothing is staged from it, and the slot still counts
    // as holding it (fw_slot_any_staged()). A core delta whose base had
    // passed is refused by then, so that restore drops it.
    s_restore_again = true;
    return;
  }
  s_restore_quiet = false;
  if (result != FW_SLOT_CHECK_ARMED) {
    if (result == FW_SLOT_CHECK_CRC_MISMATCH) {
      core_log(APP_LOG_LEVEL_WARNING, "The staged record v%.1f does not match the slot; cleared\n",
                    (double)s_restore.version);
    }
    fw_slot_forget_staged();
    return;
  }
  s_staged = s_restore;
  app_log_info("Staged %s image v%.1f restored from its record\n", target_name((fw_image_target_t)s_restore.target),
               (double)s_restore.version);
}

void fw_slot_restore_staged(void)
{
  staged_nv_t rec;
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FW_STAGED_IMAGE, &type, &len) != ECODE_NVM3_OK) {
    s_restore_quiet = false;
    return;
  }
  if (!read_record(&rec) ||
      (fw_target_find((fw_image_target_t)rec.target) == NULL && rec.target != FW_IMAGE_APP &&
       rec.target != FW_IMAGE_CORE_D)) {
    fw_slot_forget_staged();   // the trial's too: its drop finds none left, where it could not read this one
    return;
  }
  if (fw_trial_port_drop_owed()) {
    // The trial deletes this record as soon as NV lets it. Checked now, it
    // would arm the image of a commit taken back, which nothing then disarms
    // and which holds the slot from the revert's fetch. fw_slot_poll() asks
    // again: a drop that lands ends that, one given up leaves the record to
    // be restored.
    s_restore_again = true;
    return;
  }
  // A fed chip's version is not known this early (the link's hello), so its
  // record, once applied, is retired later.
  bool self = fw_target_is((fw_image_target_t)rec.target, FW_APPLY_SELF) || rec.target == FW_IMAGE_CORE_D;
  if (self && fw_version_eq(rec.version, self_cur())) {
    app_log_info("The staged image v%.1f is running; record cleared\n", (double)rec.version);
    fw_slot_forget_staged();
    return;
  }
#if !defined(FW_SLOT_RAW_BASE)
  // A core delta whose check or commit a reset cut short, or whose check
  // stalled after its base: refused, and its goal fetches the GBL rather than
  // run the same rebuild again.
  if (rec.target == FW_IMAGE_CORE_D && fw_slot_delta_refused(rec.version)) {
    app_log_info("The staged core delta v%.1f is refused; record cleared\n", (double)rec.version);
    fw_slot_forget_staged();
    return;
  }
#endif
  if (rec.size == 0 || rec.size > fw_slot_size() || rec.at % FLASH_PAGE_SIZE != 0 ||
      (uint64_t)rec.at + rec.size > fw_slot_size()) {
    fw_slot_forget_staged();
    return;
  }
  // Trust the record only while the slot still holds the bytes it describes.
  s_restore = rec;
  s_image_size = rec.size;
  s_write_base = rec.at;
  if (!fw_slot_check_start((fw_image_target_t)rec.target, rec.version, rec.size, rec.image_id, restore_done)) {
    if (!s_restore_quiet) {
      core_log(APP_LOG_LEVEL_WARNING, "The staged record v%.1f was not re-checked: the check did not start\n",
               (double)rec.version);
    }
    // Refused for want of its timer or a slice's scheduling, not a slot in
    // use: fw_slot_poll() tries again.
    s_restore_again = !s_check_pending && !s_leased;
    s_restore_quiet = s_restore_quiet && s_restore_again;
  }
}

// ---------------------------------------------------------------- commit

void fw_slot_claim_commit_reset(void)
{
  staged_nv_t rec;
  char reason[40];
  if (!read_record(&rec) || !fw_target_is((fw_image_target_t)rec.target, FW_APPLY_SELF) ||
      !fw_version_eq(rec.version, self_cur())) {
    return;
  }
  (void)snprintf(reason, sizeof reason, "OTA: commit %s v%.1f", self_name(), (double)rec.version);
  if (reset_claim_reason(reason)) {
    char cause[96];
    reset_cause_str(cause, sizeof cause);
    app_log_info("Reset cause: %s; the bootloader installed the staged image\n", cause);
  }
}

// The reboot into the bootloader's install, COMMIT_DELAY_MS or more after the
// commit, so that its log line goes out. fw_slot_poll() makes it, on the first
// of its ticks past that time: a tick the queue refuses is only a tick later.
// Once a commit is under way nothing else ends it, so a reboot that is lost
// would leave the node committing, refusing every download, until some other
// reset. reset_prepare() may wait for the outputs' frames, which AppMain may
// and a timer's callback may not.
static void commit_reboot(void)
{
  s_reboot_ms = 0;
#if !defined(FW_SLOT_RAW_BASE)
  reset_prepare("OTA commit");   // the bootloader's install resets without reset_reboot()
  fw_trial_port_rebooting();     // last, so that only a reboot that is made counts
  bootloader_rebootAndInstall();
#endif
}

// A commit refused before its reboot: the running core stays, and the node
// reports ERROR with @p err. After REARM_MS fw_slot_poll() checks the image
// again and arms it, unless another writer takes the slot first; a goal that
// has moved on disarms it then, as any. With no record to restore it from, its
// goal fetches it again once its error has waited (ota_mgr.c), as the arm
// property no longer names it. The commit property is spent: only the gateway's
// next commit tries again, so a refusal that lasts is paced by the gateway's
// retries. A revert fetches its image again meanwhile, on the trial's own
// backoff (fw_trial.c). A core delta's commit that took the application's place
// gives it back, so an application can be installed.
static void commit_refused(fw_ota_err_t err)
{
  s_committing = false;
#if !defined(FW_SLOT_RAW_BASE)
  if (s_cd.took) {
    app_area_take_end();
    s_cd.took = false;
  }
#endif
  fw_target_props_t self = self_props();
  *self.cmt = 0.0f;
  *self.arm = 0.0f;
  *self.pct = 0;
  *self.sta = FW_OTA_ERROR;
  *self.err = err;
  s_refused_ms = (uint32_t)get_system_time_ms() | 1u;
}

static void commit(void *arg)
{
  (void)arg;
#if defined(FW_SLOT_RAW_BASE)
  int32_t ret = -1;   // nothing installs from a raw region
#else
  int32_t ret = bootloader_setImageToBootload(SLOT_ID);
#endif
  if (ret != BOOTLOADER_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the armed image could not be set to bootload (0x%lx)\n",
                  (unsigned long)ret);
    commit_refused(FW_OTA_ERR_VERIFY);
    return;
  }
  float armed = *self_props().arm;
  if (!fw_trial_port_committing(armed)) {
    // No reboot into a core with no trial to replace it. Setting the image to
    // bootload installs nothing by itself: the bootloader installs only at
    // the reboot below, so the running core stays.
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the commit of v%.1f is refused: the core's trial record did not write\n",
             (double)armed);
    commit_refused(FW_OTA_ERR_WRITE);
    return;
  }
  // The one reboot path that names its cause (runtime/reset.h). The
  // bootloader's install overwrites the marker in RAM, so the next boot claims
  // the same reason from the staged record (fw_slot_claim_commit_reset), and
  // deletes the record once the new version is seen running.
  char reason[40];
  (void)snprintf(reason, sizeof reason, "OTA: commit %s v%.1f", self_name(), (double)armed);
  (void)reset_mark_software(reason);
  app_log_info("Rebooting to install the %s image v%.1f\n", self_name(), (double)armed);
  s_reboot_ms = (uint32_t)get_system_time_ms() | 1u;
}

bool fw_slot_commit_if_armed(float version)
{
  if (s_armed_version <= 0.0f || !fw_version_eq(version, s_armed_version) || s_check_pending) {
    return false;
  }
#if !defined(FW_SLOT_RAW_BASE)
  if (s_staged.image_id != 0 && s_staged.target == FW_IMAGE_CORE_D) {
    return cd_commit_start(version);
  }
#endif
  // Dropped so later ticks do not post the commit again before the reboot.
  // The arm property keeps reporting the image: it is still in the slot.
  fw_ota_state_t armed_sta = *self_props().sta;
  float armed_version = s_armed_version;
  s_armed_version = 0.0f;
  s_committing = true;
  *self_props().sta = FW_OTA_COMMITTING;
  if (!post_event_handler(commit, NULL)) {
    // The queue is full: the image stays armed, at the version it was armed
    // with (the caller's may differ within fw_version_eq's tolerance), and
    // the next commit tries again.
    s_armed_version = armed_version;
    s_committing = false;
    *self_props().sta = armed_sta;
    return false;
  }
  app_log_info("%s commit v%.1f accepted\n", self_name(), (double)version);
  return true;
}

float fw_slot_armed_version(void)
{
  return s_armed_version;
}

void fw_slot_disarm_for(float goal)
{
  // A negative goal enrolls the node in a multicast campaign for |goal|.
  goal = fabsf(goal);
  if (goal == 0.0f || s_armed_version <= 0.0f || fw_version_eq(goal, s_armed_version) || s_committing) {
    return;
  }
  app_log_info("%s image v%.1f disarmed: the goal changed\n", self_name(), (double)s_armed_version);
  s_armed_version = 0.0f;
  set_armed_prop(0.0f);
  fw_slot_forget_staged();
}

uint32_t fw_slot_low_pages(void)
{
  // s_image_size is the size of what the slot holds (begin, or a boot restore,
  // sets it), from s_write_base: a bundle in transit lies above the slot's
  // start, and while it expands the slot holds it and the bundle beneath. A
  // staged record waiting for its check again still holds its pages.
  bool holds = s_staged.image_id != 0 || s_check_pending || s_leased || s_armed_version > 0.0f || s_committing ||
               s_restore_again;
  uint32_t end = s_write_base + s_image_size;
  if (s_expand.transit_end > end) {
    end = s_expand.transit_end;
  }
  return holds ? (end + FLASH_PAGE_SIZE - 1u) / FLASH_PAGE_SIZE : 0u;
}

void fw_slot_get_stats(fw_slot_stats_t *out)
{
  *out = s_stats;
}
