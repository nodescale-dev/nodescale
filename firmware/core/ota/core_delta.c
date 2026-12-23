// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A core image as a delta (core_delta.h). */

#include "core_delta.h"

#include <string.h>

static uint32_t le32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// The head is exactly a GBL header tag and an application tag, so the GBL
// the node writes begins as the one it was made from, and nothing else
// (a signature, an encryption tag) can ride in front of its program.
static bool head_ok(const uint8_t *head, uint32_t len, const uint8_t **product_id)
{
  if (len < 8u || le32(head) != GBL_TAG_ID_HEADER) {
    return false;
  }
  uint32_t at = 8u + le32(head + 4);
  if (at < 8u || at > len - 8u || le32(head + at) != GBL_TAG_ID_APPLICATION) {
    return false;
  }
  uint32_t app_len = le32(head + at + 4);
  if (app_len < GBL_APP_DATA_LEN || app_len > len - at - 8u || at + 8u + app_len != len) {
    return false;
  }
  *product_id = head + at + 8u + GBL_APP_PRODUCT_AT;
  return true;
}

bool core_delta_parse(const uint8_t *buf, uint32_t len, core_delta_t *out)
{
  memset(out, 0, sizeof *out);
  if (len < CORE_DELTA_FIXED_LEN || memcmp(buf, CORE_DELTA_MAGIC, 4) != 0 || buf[6] != 0 || buf[7] != 0) {
    return false;
  }
  uint32_t props = buf[4];
  uint32_t lc = props % 9u, lp = (props / 9u) % 5u, pb = props / 45u;
  uint32_t head_len = buf[5];
  if (pb > 4u || lc + lp > CORE_DELTA_LCLP_MAX || head_len % 4u != 0 || head_len > CORE_DELTA_HEAD_MAX ||
      len < CORE_DELTA_FIXED_LEN + head_len) {
    return false;
  }
  bundle_z_t *z = &out->stream;
  z->method = BUNDLE_Z_DELTA;
  z->props = buf[4];
  z->dict = le32(buf + 8);
  z->size = le32(buf + 12);
  z->crc = le32(buf + 16);
  out->address = le32(buf + 20);
  z->base_len = le32(buf + 24);
  memcpy(out->base_id, buf + 28, CORE_DELTA_BASE_ID_LEN);
  memcpy(z->base_id, buf + 28, BUNDLE_Z_BASE_ID_LEN);
  memcpy(out->sha, buf + 36, CORE_DELTA_SHA_LEN);
  out->head = buf + CORE_DELTA_FIXED_LEN;
  out->head_len = head_len;
  z->header_len = CORE_DELTA_FIXED_LEN + head_len;
  return z->dict >= CORE_DELTA_DICT_MIN && z->dict <= CORE_DELTA_DICT_MAX && z->size != 0 && z->base_len != 0 &&
         head_ok(out->head, head_len, &out->product_id);
}

uint32_t core_delta_gbl_len(uint32_t head_len, uint32_t stream_len)
{
  return head_len + 8u + GBL_LZMA_PREFIX_LEN + stream_len + 12u;
}
