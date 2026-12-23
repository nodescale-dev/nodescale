// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Multicast FOTA image assembler, the core's. See mfota_asm.h for the wire
 * format and the receive rules; this file is those rules and nothing else,
 * writing through the slot owner (fw_slot.h). */
#include "mfota_asm.h"
#include <string.h>
#include "core_port.h"
#include "features.h"
#include "fw_slot.h"
#include "fw_target.h"

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------

#define ROUND4(n)  (((n) + 3u) & ~3u)

typedef struct {
  uint8_t  kind;
  uint8_t  target;
  float    version;
  uint32_t version_bits;   // the version's four bytes as sent: a bundle's tag
  uint32_t image_id;
  uint32_t image_size;
  uint16_t frag_size;
  uint16_t index;
  uint16_t stride;
} mfota_hdr_t;

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------

// The image in progress. Valid while s_in_progress.
static bool     s_in_progress = false;
static fw_image_target_t s_target;
static float    s_version;
static uint32_t s_image_id;
static uint32_t s_image_size;
static uint16_t s_frag_size;
static uint32_t s_frag_count;
static uint32_t s_held;
static uint32_t s_slot_gen;                       // slot generation this image began under
static uint32_t s_bitmap[MFOTA_MAX_FRAGS / 32];   // fragment i held <=> bit i

// One fragment being written, word-aligned and zero-padded to the flash word;
// and one fragment read back for a parity repair.
static uint8_t  s_frag_buf[MFOTA_MAX_FRAG] __attribute__((aligned(4)));
static uint8_t  s_read_buf[MFOTA_MAX_FRAG] __attribute__((aligned(4)));

static mfota_asm_stats_t s_stats;

// -----------------------------------------------------------------------------
//                          Static Function Definitions
// -----------------------------------------------------------------------------

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t *p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline bool bit_get(uint32_t i) { return (s_bitmap[i >> 5] >> (i & 31)) & 1u; }
static inline void bit_set(uint32_t i) { s_bitmap[i >> 5] |= 1u << (i & 31); }

static bool parse_hdr(const uint8_t *buf, size_t len, mfota_hdr_t *h)
{
  if (len < MFOTA_HDR_LEN || buf[0] != 'F' || (buf[1] >> 4) != MFOTA_PROTO) {
    return false;
  }
  uint32_t vbits = rd32(buf + 3);
  h->kind       = buf[1] & 0x0F;
  h->target     = buf[2];
  memcpy(&h->version, &vbits, sizeof(h->version));
  h->version_bits = vbits;
  h->image_id   = rd32(buf + 7);
  h->image_size = rd32(buf + 11);
  h->frag_size  = rd16(buf + 15);
  h->index      = rd16(buf + 17);
  h->stride     = rd16(buf + 19);
  return true;
}

static inline uint32_t frag_count_of(uint32_t image_size, uint16_t frag_size)
{
  return (image_size + frag_size - 1u) / frag_size;
}

// Real length of fragment i of the image in progress: frag_size, except the
// last, which is whatever the image has left.
static uint32_t frag_len(uint32_t i)
{
  uint32_t offset = i * s_frag_size;
  return (s_image_size - offset < s_frag_size) ? s_image_size - offset : s_frag_size;
}

// The state properties of the target an image is for.
typedef struct {
  int32_t        *pct;
  fw_ota_state_t *sta;
  fw_ota_err_t   *err;
} ota_words_t;

// A bundle's, which the bundle manager reads back (mfota_asm_get_status).
static int32_t s_app_pct;
static fw_ota_state_t s_app_sta;
static fw_ota_err_t s_app_err;

// A bundle, whole (.fpk) or in transit (.fpz): both are enrolled by app.set's
// tag and report through the bundle's own words.
static bool is_bundle(fw_image_target_t target)
{
  return target == FW_IMAGE_APP || target == FW_IMAGE_APP_Z;
}

static ota_words_t words_of(node_properties_t *node, fw_image_target_t target)
{
  const fw_target_t *t = fw_target_find(target);
  if (t == NULL) {
    // A bundle: rule 1 admits no other target outside the table.
    return (ota_words_t){ &s_app_pct, &s_app_sta, &s_app_err };
  }
  fw_target_props_t p = fw_target_props(t, node);
  return (ota_words_t){ p.pct, p.sta, p.err };
}

static const char *target_name(fw_image_target_t target)
{
  const fw_target_t *t = fw_target_find(target);
  return t != NULL ? t->name : "bundle";
}

static void report_error(node_properties_t *node, fw_image_target_t target, fw_ota_err_t err)
{
  ota_words_t w = words_of(node, target);
  *w.pct = 0;
  *w.sta = FW_OTA_ERROR;
  *w.err = err;
}

static void update_pct(node_properties_t *node)
{
  int pct = (int)((s_held * 100u) / s_frag_count);
  *words_of(node, s_target).pct = pct > 99 ? 99 : pct;
}

static void forget_image(void)
{
  s_in_progress = false;
  s_held = 0;
  memset(s_bitmap, 0, sizeof(s_bitmap));
}

// Rule 4. The slot owner invalidates whatever the slot held and reports
// DOWNLOADING; a refusal is SLOT_BUSY. A check owns the OTA state words until
// it reports, so nothing is reported over it: the check's own outcome is the
// report.
static bool begin_image(const mfota_hdr_t *h, node_properties_t *node)
{
  forget_image();
  s_stats.begins++;

  if (fw_slot_check_pending()) {
    s_stats.slot_busy++;
    return false;
  }
  fw_image_target_t target = (fw_image_target_t)h->target;
  if (is_bundle(target)) {
    s_app_err = FW_OTA_ERR_NONE;
  }
  if (!fw_slot_begin(target, h->image_size)) {
    s_stats.slot_busy++;
    report_error(node, target, FW_OTA_ERR_SLOT_BUSY);
    return false;
  }

  s_target     = target;
  s_version    = h->version;
  s_image_id   = h->image_id;
  s_image_size = h->image_size;
  s_frag_size  = h->frag_size;
  s_frag_count = frag_count_of(h->image_size, h->frag_size);
  s_slot_gen   = fw_slot_generation();
  s_in_progress = true;

  core_log(CORE_LOG_INFO, "MFOTA: begin %s image 0x%08lX v%.1f, %lu B in %lu x %u\n",
           target_name(s_target),
           (unsigned long)s_image_id, (double)s_version, (unsigned long)s_image_size,
           (unsigned long)s_frag_count, (unsigned)s_frag_size);
  return true;
}

static void complete_image(void);

// s_frag_buf holds fragment i, zero-padded to the flash word. Write it and
// count it held. The fragment that completes the image starts the check, here
// and only here: the image stays in progress until the check reports, and
// every later datagram of it must find nothing to do.
static void store_fragment(uint32_t i, node_properties_t *node)
{
  uint32_t len = frag_len(i);

  memset(s_frag_buf + len, 0, ROUND4(len) - len);
  if (!fw_slot_write_at(i * s_frag_size, s_frag_buf, ROUND4(len))) {
    // The slot owner reported ERROR/WRITE. The next data fragment begins again.
    s_stats.write_fail++;
    forget_image();
    return;
  }
  bit_set(i);
  s_held++;
  update_pct(node);
  if (s_held == s_frag_count) {
    complete_image();
  }
}

// The check's outcome. The image fields are still this image's: every begin is
// refused while a check runs, so nothing can have replaced them.
static void on_check_done(fw_slot_check_result_t result)
{
  node_properties_t *node = features_get_node();

  switch (result) {
    case FW_SLOT_CHECK_ARMED:
      fw_slot_stage_record(s_target, s_version, s_image_id, s_image_size);
      s_stats.completes++;
      core_log(CORE_LOG_INFO, "MFOTA: image 0x%08lX v%.1f staged\n",
               (unsigned long)s_image_id, (double)s_version);
      break;
    case FW_SLOT_CHECK_CRC_MISMATCH:
      s_stats.crc_fail++;
      if (node) {
        report_error(node, s_target, FW_OTA_ERR_VERIFY);
      }
      break;
    case FW_SLOT_CHECK_VERIFY_FAILED:
      s_stats.verify_fail++;   // the slot owner reported ERROR/VERIFY
      if (node && is_bundle(s_target)) {
        report_error(node, s_target, FW_OTA_ERR_VERIFY);   // the slot owner has no words for a bundle
      }
      break;
    case FW_SLOT_CHECK_NOT_RUN:
      // As for a check that did not start: SLOT_BUSY, and the next pass begins again.
      s_stats.slot_busy++;
      if (node) {
        report_error(node, s_target, FW_OTA_ERR_SLOT_BUSY);
      }
      break;
  }
  forget_image();
}

// Every fragment is held: the image must be the one the header named, and the
// slot owner must accept it. Then it is armed, plus the record that survives
// a reboot. The check runs in
// slices across later events; datagrams that arrive meanwhile find every
// fragment held and change nothing.
static void complete_image(void)
{
  if (!fw_slot_check_start(s_target, s_version, s_image_size, s_image_id, on_check_done)) {
    // A check pending, the slot leased, or the first slice unschedulable:
    // SLOT_BUSY, and the next pass begins again. (An empty image never gets
    // here: its datagrams are rejected.)
    node_properties_t *node = features_get_node();
    s_stats.slot_busy++;
    if (node) {
      report_error(node, s_target, FW_OTA_ERR_SLOT_BUSY);
    }
    forget_image();
  }
}

// Rule 5. A parity packet repairs a group with exactly one hole: the missing
// fragment is the XOR of the parity payload and every other member, read back
// from the slot. Anything else about it is dropped.
static void apply_parity(const mfota_hdr_t *h, const uint8_t *payload, node_properties_t *node)
{
  int32_t missing = -1;

  s_stats.parity_rx++;
  for (uint32_t i = h->index; i < s_frag_count; i += h->stride) {
    if (!bit_get(i)) {
      if (missing >= 0) {
        s_stats.parity_dropped++;
        return;
      }
      missing = (int32_t)i;
    }
  }
  if (missing < 0) {
    s_stats.parity_dropped++;
    return;
  }

  memcpy(s_frag_buf, payload, s_frag_size);
  for (uint32_t i = h->index; i < s_frag_count; i += h->stride) {
    if ((int32_t)i == missing) {
      continue;
    }
    uint32_t len = frag_len(i);
    if (!fw_slot_read_at(i * s_frag_size, s_read_buf, ROUND4(len))) {
      s_stats.parity_dropped++;
      return;
    }
    memset(s_read_buf + len, 0, s_frag_size - len);  // the encoder's zero padding
    for (uint32_t b = 0; b < s_frag_size; b++) {
      s_frag_buf[b] ^= s_read_buf[b];
    }
  }

  store_fragment((uint32_t)missing, node);
  if (bit_get((uint32_t)missing)) {
    s_stats.parity_repaired++;
  }
}

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

void mfota_asm_reset(void)
{
  s_app_err = FW_OTA_ERR_NONE;
  s_app_pct = 0;
  if (s_in_progress) {
    node_properties_t *node = features_get_node();
    if (node) {
      *words_of(node, s_target).pct = 0;
    }
  }
  forget_image();
}

void mfota_asm_datagram(const uint8_t *buf, size_t len, const float *enrolled, uint32_t app_tag)
{
  mfota_hdr_t h;
  node_properties_t *node = features_get_node();

  s_stats.datagrams++;
  if (!node) {
    return;
  }

  // Rule 1: the header, the target, that target's enrollment, the kind. A
  // bundle's version is its tag; once matched it is staged as version 0.
  bool parsed = parse_hdr(buf, len, &h);
  bool is_enrolled = false;
  const fw_target_t *t = parsed ? fw_target_find((fw_image_target_t)h.target) : NULL;
  if (parsed && is_bundle((fw_image_target_t)h.target)) {
    is_enrolled = app_tag != 0 && h.version_bits == app_tag;
    h.version = 0.0f;
  } else if (t != NULL) {
    float goal_version = enrolled[t - fw_targets];
    is_enrolled = goal_version > 0.0f && fw_version_eq(h.version, goal_version);
  }
  if (!is_enrolled ||
      h.kind > MFOTA_KIND_XOR ||
      h.image_size == 0 ||
      h.frag_size < 4 || h.frag_size > MFOTA_MAX_FRAG || (h.frag_size & 3u)) {
    s_stats.rejected++;
    return;
  }
  uint32_t k = frag_count_of(h.image_size, h.frag_size);
  size_t payload_len = len - MFOTA_HDR_LEN;
  if (k > MFOTA_MAX_FRAGS) {
    s_stats.rejected++;
    return;
  }
  if (h.kind == MFOTA_KIND_DATA) {
    uint32_t expect = (h.index + 1u == k) ? h.image_size - h.index * h.frag_size : h.frag_size;
    if (h.index >= k || payload_len != expect) {
      s_stats.rejected++;
      return;
    }
  } else {
    if (h.stride == 0 || h.stride > k || h.index >= h.stride || payload_len != h.frag_size) {
      s_stats.rejected++;
      return;
    }
  }

  // Rule 2: already staged, by this campaign or an earlier one.
  if (fw_slot_holds_staged((fw_image_target_t)h.target, h.version, h.image_id)) {
    s_stats.staged_dup++;
    return;
  }

  // Rules 3 and 4: is this the image in progress? The slot generation catches
  // a writer that took the slot out from under it.
  bool same_image = s_in_progress &&
                    s_target == h.target &&
                    s_image_id == h.image_id &&
                    s_image_size == h.image_size &&
                    s_frag_size == h.frag_size &&
                    fw_slot_generation() == s_slot_gen;
  if (!same_image) {
    if (h.kind != MFOTA_KIND_DATA) {
      s_stats.parity_dropped++;   // parity never begins an image
      return;
    }
    if (!begin_image(&h, node)) {
      return;
    }
  }

  const uint8_t *payload = buf + MFOTA_HDR_LEN;
  if (h.kind == MFOTA_KIND_DATA) {
    if (bit_get(h.index)) {
      s_stats.data_dup++;
      return;
    }
    memcpy(s_frag_buf, payload, payload_len);
    store_fragment(h.index, node);
    if (bit_get(h.index)) {
      s_stats.data_written++;
    }
  } else {
    apply_parity(&h, payload, node);
  }

}

void mfota_asm_get_status(mfota_asm_status_t *status)
{
  memset(status, 0, sizeof(*status));
  status->in_progress = s_in_progress;
  if (s_in_progress) {
    status->target     = (uint8_t)s_target;
    status->version    = s_version;
    status->image_id   = s_image_id;
    status->image_size = s_image_size;
    status->frag_size  = s_frag_size;
    status->frag_count = s_frag_count;
    status->held       = s_held;
  }
  status->app_pct = (uint8_t)s_app_pct;
  status->app_err = (uint8_t)s_app_err;
}

const mfota_asm_stats_t *mfota_asm_get_stats(void)
{
  return &s_stats;
}
