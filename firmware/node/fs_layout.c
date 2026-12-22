// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Where LittleFS lies, and growing or reformatting it after a core update
 * moved its far end (fs_layout.h). */

#include "fs_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "bundle_mgr.h"
#include "cmsis_os2.h"
#include "em_msc.h"
#include "lib/littlefs/lfs2.h"
#include "nvm3_default.h"

#include "features.h"
#include "flash_layout.h"
#include "nv_keys.h"
#include "log_ring.h"

_Static_assert(LAYOUT_FS_BASE % LAYOUT_PAGE_SIZE == 0 && LAYOUT_SLOT_BASE % LAYOUT_PAGE_SIZE == 0,
               "the file system is whole pages");
_Static_assert(LAYOUT_FS_BASE < LAYOUT_SLOT_BASE, "the file system lies below the slot");
_Static_assert(LAYOUT_SLOT_BASE + LAYOUT_SLOT_SIZE <= LAYOUT_NVM3_BASE, "the slot lies below NVM3");
_Static_assert(LAYOUT_NVM3_BASE + LAYOUT_NVM3_SIZE == LAYOUT_TOP, "NVM3 is at the top of flash");
_Static_assert(NVM3_BASE == LAYOUT_NVM3_BASE, "NVM3_BASE (CMakeLists.txt) is the layout's");

// The region the file system was made for: its low end, and the slot's start.
typedef struct {
  uint32_t base;
  uint32_t top;
} layout_rec_t;

// The file system's geometry, as _boot.py mounts it: what the superblock
// records is block size and count, and both must match for a mount.
#define LFS_READ_SIZE   32u
#define LFS_PROG_SIZE   256u
#define LFS_CACHE_SIZE  (4u * LFS_PROG_SIZE)
#define LFS_LOOKAHEAD   32u

static uint32_t s_blocks = LAYOUT_FS_SIZE / LAYOUT_PAGE_SIZE;
static const char *s_format_reason;
static char s_note[64];

uint32_t fs_layout_blocks(void)
{
  return s_blocks;
}

uint32_t fs_layout_block_addr(uint32_t block)
{
  return LAYOUT_SLOT_BASE - (block + 1u) * LAYOUT_PAGE_SIZE;
}

const char *fs_layout_take_format_reason(void)
{
  const char *why = s_format_reason;
  s_format_reason = NULL;
  return why;
}

void fs_layout_request_format(void)
{
  s_format_reason = "asked for (fs format)";
}

bool fs_layout_blank(void)
{
  for (uint32_t block = 0; block < 2u && block < s_blocks; block++) {
    const uint32_t *w = (const uint32_t *)fs_layout_block_addr(block);
    for (uint32_t i = 0; i < LAYOUT_PAGE_SIZE / sizeof *w; i++) {
      if (w[i] != 0xFFFFFFFFu) {
        return false;
      }
    }
  }
  return true;
}

// ---------------------------------------------------------- format count

static uint32_t s_formats;
static char s_formatted_why[32];

static void on_formatted(void *arg)
{
  (void)arg;
  s_formats++;
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_FS_FORMATS, &s_formats, sizeof s_formats);
  if (ec != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "FS layout: the format count was not recorded (0x%lx)\n", (unsigned long)ec);
  }
  features_get_app()->fsFmt = s_formats > UINT16_MAX ? UINT16_MAX : (uint16_t)s_formats;
  core_log(APP_LOG_LEVEL_WARNING, "FS layout: the file system was formatted (%s); %lu formats on this node\n",
                s_formatted_why, (unsigned long)s_formats);
  char why[64];
  (void)snprintf(why, sizeof why, "the file system was formatted (%s)", s_formatted_why);
  bundle_mgr_lost(APP_ERR_FS_FORMATTED, why, "", "");
}

void fs_layout_formatted(const char *why)
{
  strncpy(s_formatted_why, why != NULL ? why : "", sizeof s_formatted_why - 1);
  static app_sure_t s_post;
  post_event_sure(&s_post, on_formatted, NULL);
}

static void load_formats(void)
{
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FS_FORMATS, &type, &len) != ECODE_NVM3_OK ||
      len != sizeof s_formats || nvm3_readData(nvm3_defaultHandle, NV_KEY_FS_FORMATS, &s_formats, sizeof s_formats) != ECODE_NVM3_OK) {
    s_formats = 0;
  }
  features_get_app()->fsFmt = s_formats > UINT16_MAX ? UINT16_MAX : (uint16_t)s_formats;
}

// The scheduler is locked around each MSC operation so no other task's flash
// write (NVM3, in AppMain) can interleave with its register sequence.
// Interrupts stay enabled; any that fetch from flash during an erase wait.
bool fs_layout_erase_page(uint32_t addr)
{
  int32_t lock = osKernelLock();
  MSC_Status_TypeDef status = MSC_ErasePage((uint32_t *)addr);
  (void)osKernelRestoreLock(lock);
  return status == mscReturnOk;
}

bool fs_layout_prog_words(uint32_t addr, const void *data, uint32_t len)
{
  int32_t lock = osKernelLock();
  MSC_Status_TypeDef status = MSC_WriteWord((uint32_t *)addr, data, len);
  (void)osKernelRestoreLock(lock);
  return status == mscReturnOk;
}

bool fs_layout_erase(uint32_t block)
{
  return block < s_blocks && fs_layout_erase_page(fs_layout_block_addr(block));
}

// LittleFS writes whole prog_size units, so offset and len are word multiples.
bool fs_layout_prog(uint32_t block, uint32_t offset, const void *data, uint32_t len)
{
  if (block >= s_blocks || offset > LAYOUT_PAGE_SIZE || len > LAYOUT_PAGE_SIZE - offset) {
    return false;
  }
  return fs_layout_prog_words(fs_layout_block_addr(block) + offset, data, len);
}

static int lfs_read(const struct lfs2_config *c, lfs2_block_t block, lfs2_off_t off, void *buf, lfs2_size_t size)
{
  (void)c;
  memcpy(buf, (const void *)(fs_layout_block_addr(block) + off), size);
  return LFS2_ERR_OK;
}

static int lfs_prog(const struct lfs2_config *c, lfs2_block_t block, lfs2_off_t off, const void *buf,
                    lfs2_size_t size)
{
  (void)c;
  return fs_layout_prog(block, off, buf, size) ? LFS2_ERR_OK : LFS2_ERR_IO;
}

static int lfs_erase(const struct lfs2_config *c, lfs2_block_t block)
{
  (void)c;
  return fs_layout_erase(block) ? LFS2_ERR_OK : LFS2_ERR_IO;
}

static int lfs_sync(const struct lfs2_config *c)
{
  (void)c;
  return LFS2_ERR_OK;
}

// Mount the file system at its old size and grow it to the region's. The old
// blocks are the region's first ones, since both count down from the slot.
static int grow(uint32_t from, uint32_t to)
{
  lfs2_t *lfs = calloc(1, sizeof *lfs);
  struct lfs2_config *cfg = calloc(1, sizeof *cfg);
  uint8_t *bufs = malloc(2u * LFS_CACHE_SIZE + LFS_LOOKAHEAD);
  if (lfs == NULL || cfg == NULL || bufs == NULL) {
    free(lfs);
    free(cfg);
    free(bufs);
    return LFS2_ERR_NOMEM;
  }
  cfg->read = lfs_read;
  cfg->prog = lfs_prog;
  cfg->erase = lfs_erase;
  cfg->sync = lfs_sync;
  cfg->read_size = LFS_READ_SIZE;
  cfg->prog_size = LFS_PROG_SIZE;
  cfg->block_size = LAYOUT_PAGE_SIZE;
  cfg->block_count = from;
  cfg->block_cycles = 100;
  cfg->cache_size = LFS_CACHE_SIZE;
  cfg->lookahead_size = LFS_LOOKAHEAD;
  cfg->read_buffer = bufs;
  cfg->prog_buffer = bufs + LFS_CACHE_SIZE;
  cfg->lookahead_buffer = bufs + 2u * LFS_CACHE_SIZE;

  int err = lfs2_mount(lfs, cfg);
  if (err == LFS2_ERR_OK) {
    err = lfs2_fs_grow(lfs, to);
    int err2 = lfs2_unmount(lfs);
    if (err == LFS2_ERR_OK) {
      err = err2;
    }
  }
  free(lfs);
  free(cfg);
  free(bufs);
  return err;
}

static void record(void)
{
  layout_rec_t rec = { LAYOUT_FS_BASE, LAYOUT_SLOT_BASE };
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_FS_LAYOUT, &rec, sizeof rec);
  if (ec != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: FS layout: the record was not written (0x%lx)\n", (unsigned long)ec);
  }
}

// The core's end as the linker has it (memory_flash_size in the .slcp).
extern char __main_flash_end__;

void fs_layout_init(void)
{
  load_formats();
  if ((uint32_t)&__main_flash_end__ != LAYOUT_FS_BASE) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: FS layout: the core ends at 0x%08lx, the file system starts at 0x%08lx\n",
                  (unsigned long)(uint32_t)&__main_flash_end__, (unsigned long)LAYOUT_FS_BASE);
  }
  const uint32_t region = LAYOUT_FS_SIZE / LAYOUT_PAGE_SIZE;
  layout_rec_t rec;
  uint32_t type;
  size_t len;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_FS_LAYOUT, &type, &len) != ECODE_NVM3_OK ||
      len != sizeof rec || nvm3_readData(nvm3_defaultHandle, NV_KEY_FS_LAYOUT, &rec, sizeof rec) != ECODE_NVM3_OK) {
    // A fresh node, or one flashed from before the record: the file system is
    // the region's, or will be made so when it fails to mount.
    record();
    return;
  }
  if (rec.base == LAYOUT_FS_BASE && rec.top == LAYOUT_SLOT_BASE) {
    return;
  }
  if (rec.top != LAYOUT_SLOT_BASE) {
    // The slot moved, or (once, from a core that had them) the application
    // partitions below the slot gave the file system back its top.
    s_format_reason = "its top moved";
  } else if (rec.base < LAYOUT_FS_BASE || (rec.base - LAYOUT_FS_BASE) % LAYOUT_PAGE_SIZE != 0 ||
             rec.base >= LAYOUT_SLOT_BASE) {
    s_format_reason = "the core grew into it";
  } else {
    uint32_t from = (LAYOUT_SLOT_BASE - rec.base) / LAYOUT_PAGE_SIZE;
    int err = grow(from, region);
    if (err == LFS2_ERR_OK) {
      (void)snprintf(s_note, sizeof s_note, "; grew from %lu KB", (unsigned long)(from * LAYOUT_PAGE_SIZE / 1024u));
      app_log_info("FS layout: the core left room; the file system grew from %lu to %lu blocks\n",
                   (unsigned long)from, (unsigned long)region);
    } else if (err == LFS2_ERR_CORRUPT || err == LFS2_ERR_INVAL) {
      // It did not mount at its old size either: _boot.py formats it, at
      // the region's size, as it would any file system that will not mount.
      core_log(APP_LOG_LEVEL_WARNING, "FS layout: the file system to grow did not mount (%d)\n", err);
    } else {
      // A flash or memory fault: stay at the old size, and try again at
      // the next start.
      s_blocks = from;
      (void)snprintf(s_note, sizeof s_note, "; still %lu KB, the grow failed (%d)",
                     (unsigned long)(from * LAYOUT_PAGE_SIZE / 1024u), err);
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: FS layout: the grow from %lu blocks failed (%d)\n",
                    (unsigned long)from, err);
      return;
    }
  }
  if (s_format_reason != NULL) {
    (void)snprintf(s_note, sizeof s_note, "; formatted, %s", s_format_reason);
    core_log(APP_LOG_LEVEL_WARNING, "FS layout: %s; the file system is formatted\n", s_format_reason);
  }
  // Recorded before the format: a reset in between leaves a file system
  // made for another size, which does not mount (its superblock's block
  // count differs) and so is formatted all the same.
  record();
}

void fs_layout_show(void)
{
  printf("\r\nfs: %lu KB at 0x%08lx%s; formatted %lu times", (unsigned long)(s_blocks * LAYOUT_PAGE_SIZE / 1024u),
         (unsigned long)fs_layout_block_addr(s_blocks - 1u), s_note, (unsigned long)s_formats);
}
