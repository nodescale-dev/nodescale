// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The unicast download of a firmware image into the slot (fw_fetch.h). */

#include "fw_fetch.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "crc32.h"
#include "features.h"
#include "fw_target.h"
#include "tftp_get.h"
#include "log_ring.h"

static struct {
  bool active;
  fw_image_target_t target;
  float version;
  uint32_t size;
  uint32_t gen;        /* the slot's generation at our begin */
  uint32_t crc;
  bool slot_lost;      /* the slot refused us, or another writer took it */
  bool refused;        /* ... refused this image itself (fw_slot_refused_image()) */
  bool no_size;
  fw_fetch_done_fn done;
} s;

// The last block, padded to a word with erased flash's 0xFF.
static uint8_t s_pad[TFTP_GET_BLKSIZE + 4] __attribute__((aligned(4)));

static int32_t s_app_pct;   /* a bundle's progress, app.pct, which bundle_mgr reports */
static int32_t s_data_pct;  /* a data file's, which data_fetch reports */

static int32_t *pct_of(fw_image_target_t target)
{
  node_properties_t *w = features_get_node();
  if (target == FW_IMAGE_APP || target == FW_IMAGE_APP_Z) {
    return &s_app_pct;
  }
  if (target == FW_IMAGE_DATA) {
    return &s_data_pct;
  }
  // A core delta's progress is the core's own image's.
  const fw_target_t *t = target == FW_IMAGE_CORE_D ? fw_target_applied(FW_APPLY_SELF) : fw_target_find(target);
  // A fetch starts only for a target the table has (fw_fetch_start_file()).
  return fw_target_props(t, w).pct;
}

static const char *tftp_status_name(void)
{
  static tftp_get_status_t st;
  tftp_get_get_status(&st);
  return st.filename;
}

static void finish(fw_fetch_result_t result)
{
  fw_fetch_done_fn done = s.done;
  s.active = false;
  s.done = NULL;
  if (result != FW_FETCH_OK) {
    core_log(CORE_LOG_WARNING, "OTA: %s fetch failed: %s\n", tftp_status_name(),
                  fw_fetch_result_name(result));
  }
  if (done != NULL) {
    done(result);
  }
}

static bool on_start(uint32_t size, void *ctx)
{
  (void)ctx;
  if (size == 0) {
    s.no_size = true;
    return false;
  }
  if (!fw_slot_begin(s.target, size)) {
    s.slot_lost = true;
    s.refused = fw_slot_refused_image();
    return false;
  }
  s.size = size;
  s.gen = fw_slot_generation();
  s.crc = 0;
  return true;
}

static bool on_block(uint32_t offset, const uint8_t *data, size_t len, bool last, void *ctx)
{
  (void)ctx;
  if (fw_slot_generation() != s.gen || (uint64_t)offset + len > s.size || (last && offset + len != s.size)) {
    s.slot_lost = true;
    return false;
  }
  if (len == 0) {
    return true;
  }
  s.crc = crc32_update(s.crc, data, len);
  size_t n = len;
  if (len & 3u) {
    n = (len + 3u) & ~(size_t)3u;
    memcpy(s_pad, data, len);
    memset(s_pad + len, 0xFF, n - len);
    data = s_pad;
  }
  if (!fw_slot_write_at(offset, data, n)) {
    s.slot_lost = true;  // the slot has reported ERROR/WRITE or ERASE
    s.refused = fw_slot_refused_image();
    return false;
  }
  int32_t pct = (int32_t)(((uint64_t)(offset + len) * 100u) / s.size);
  *pct_of(s.target) = pct < 1 ? 1 : (pct > 99 ? 99 : pct);
  return true;
}

static void on_check_done(fw_slot_check_result_t result)
{
  switch (result) {
    case FW_SLOT_CHECK_ARMED:
      // A data file is never staged: it is the lowest writer, and a record
      // would hold the slot against what outranks it.
      if (s.target != FW_IMAGE_DATA) {
        fw_slot_stage_record(s.target, s.version, s.crc, s.size);
      }
      finish(FW_FETCH_OK);
      break;
    case FW_SLOT_CHECK_CRC_MISMATCH:
      finish(FW_FETCH_CRC);
      break;
    case FW_SLOT_CHECK_VERIFY_FAILED:
      finish(FW_FETCH_VERIFY);
      break;
    case FW_SLOT_CHECK_NOT_RUN:
      finish(FW_FETCH_SLOT);   // as for a check that did not start
      break;
  }
}

static void on_done(tftp_get_result_t result, void *ctx)
{
  (void)ctx;
  if (result == TFTP_GET_OK) {
    if (fw_slot_generation() != s.gen) {
      finish(FW_FETCH_SLOT);
    } else if (!fw_slot_check_start(s.target, s.version, s.size, s.crc, on_check_done)) {
      finish(FW_FETCH_SLOT);
    }
    return;
  }
  if (result == TFTP_GET_NOT_FOUND) {
    finish(FW_FETCH_NOT_FOUND);
  } else if (result == TFTP_GET_REFUSED && s.no_size) {
    finish(FW_FETCH_NO_SIZE);
  } else if (result == TFTP_GET_REFUSED && s.slot_lost) {
    finish(s.refused ? FW_FETCH_REFUSED : FW_FETCH_SLOT);
  } else {
    finish(FW_FETCH_NET);
  }
}

static const tftp_get_sink_t SINK = { on_start, on_block, on_done };

// The file name of entry @p t's image at @p version.
static void target_filename(char *buf, size_t size, const fw_target_t *t, float version)
{
  int tenths = (int)lroundf(version * 10.0f);
  const char *ext = t->file_ext != NULL ? t->file_ext : "gbl";
  (void)snprintf(buf, size, "%s-v%d_%d.%s", t->file_prefix, tenths / 10, tenths % 10, ext);
}

void fw_fetch_filename(char *buf, size_t size, fw_image_target_t target, float version)
{
  const fw_target_t *t = fw_target_find(target);
  if (t == NULL) {
    if (size > 0) {
      buf[0] = '\0';
    }
    return;
  }
  target_filename(buf, size, t, version);
}

bool fw_fetch_start(fw_image_target_t target, float version, const net_addr_t *gateway, fw_fetch_done_fn done)
{
  char name[TFTP_GET_FILENAME_MAX];
  fw_fetch_filename(name, sizeof name, target, version);
  // Only a table's target has a file name of its own.
  return name[0] != '\0' && fw_fetch_start_file(target, name, version, gateway, done);
}

bool fw_fetch_start_file(fw_image_target_t target, const char *name, float version, const net_addr_t *gateway,
                         fw_fetch_done_fn done)
{
  if (s.active || tftp_get_active()) {
    return false;
  }
  bool bundle = target == FW_IMAGE_APP || target == FW_IMAGE_APP_Z;
  bool core_delta = target == FW_IMAGE_CORE_D && fw_target_applied(FW_APPLY_SELF) != NULL;
  if (!bundle && !core_delta && target != FW_IMAGE_DATA && fw_target_find(target) == NULL) {
    return false;
  }
  memset(&s, 0, sizeof s);
  if (target == FW_IMAGE_DATA) {
    s_data_pct = 0;   // not the last data file's
  }
  s.target = target;
  s.version = version;
  s.done = done;
  s.active = true;
  if (!tftp_get_start(gateway, name, FW_FETCH_SERVER_TIMEOUT_S, &SINK, NULL)) {
    s.active = false;
    return false;
  }
  return true;
}

bool fw_fetch_active(void)
{
  return s.active;
}

void fw_fetch_abort(void)
{
  if (tftp_get_active()) {
    tftp_get_abort();
  }
}

const char *fw_fetch_result_name(fw_fetch_result_t result)
{
  switch (result) {
    case FW_FETCH_OK:        return "ok";
    case FW_FETCH_NOT_FOUND: return "not on the gateway";
    case FW_FETCH_NET:       return "transfer";
    case FW_FETCH_NO_SIZE:   return "no size";
    case FW_FETCH_SLOT:      return "slot";
    case FW_FETCH_CRC:       return "CRC";
    case FW_FETCH_VERIFY:    return "verify";
    case FW_FETCH_REFUSED:   return "refused by the slot";
  }
  return "?";
}

int32_t fw_fetch_app_pct(void)
{
  return s_app_pct;
}

int32_t fw_fetch_data_pct(void)
{
  return s_data_pct;
}

fw_image_target_t fw_fetch_target(void)
{
  return s.target;
}

uint32_t fw_fetch_size(void)
{
  return s.size;
}

uint32_t fw_fetch_crc(void)
{
  return s.crc;
}
