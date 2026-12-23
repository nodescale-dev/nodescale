// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* ble_ad: the AD structures of a BLE advertisement, read without knowing any
 * sensor's format.
 *
 * An advertisement's data is a run of AD structures, each a length byte and
 * then that many bytes: an AD type and its data (Bluetooth Core Specification,
 * Vol 3, Part C, section 11). A frame may carry several, in any order.
 * ble_ad_next() walks them; the two readers below pick out the two kinds the
 * coprocessor's scan reports: an AltBeacon and 16-bit service data. What the
 * service data means is the application's to decode.
 *
 * Header only, with no dependencies, so the host tests compile it as the
 * coprocessor does (core/tests/test_ble_ad.c).
 */
#ifndef BLE_AD_H
#define BLE_AD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BLE_AD_TYPE_FLAGS          0x01
#define BLE_AD_TYPE_SERVICE_DATA16 0x16   /* a 16-bit service UUID, little-endian, then its data */
#define BLE_AD_TYPE_MANUFACTURER   0xFF

/* An AltBeacon is one manufacturer-specific AD structure, 28 bytes in all:
 *   length 0x1B, type 0xFF, then its 26 bytes of data:
 *   [0..1]   manufacturer ID, little-endian
 *   [2..3]   beacon code 0xBEAC, big-endian
 *   [4..23]  beacon ID (20 bytes)
 *   [24]     reference RSSI (signed, dBm at 1 m)
 *   [25]     manufacturer reserved
 */
#define BLE_AD_ALTBEACON_DATA_LEN  26
#define BLE_AD_ALTBEACON_CODE_HI   0xBE
#define BLE_AD_ALTBEACON_CODE_LO   0xAC

typedef struct {
  const uint8_t *p;     /* the next AD structure's length byte */
  size_t left;          /* bytes from p to the end of the advertisement */
} ble_ad_iter_t;

typedef struct {
  uint8_t type;
  const uint8_t *data;  /* into the advertisement */
  uint8_t len;          /* the data's length, without the type byte */
} ble_ad_t;

static inline void ble_ad_begin(ble_ad_iter_t *it, const uint8_t *adv, size_t len)
{
  it->p = adv;
  it->left = len;
}

/* The next AD structure into @p ad. False at the end: the end of the data, a
 * zero length (the specification's early end: what follows is padding), or a
 * structure that runs past the end (a truncated frame: neither it nor
 * anything after it is read). */
static inline bool ble_ad_next(ble_ad_iter_t *it, ble_ad_t *ad)
{
  if (it->left < 2) {
    it->left = 0;
    return false;
  }
  uint8_t n = it->p[0];
  if (n == 0 || (size_t)n + 1U > it->left) {
    it->left = 0;
    return false;
  }
  ad->type = it->p[1];
  ad->data = &it->p[2];
  ad->len = (uint8_t)(n - 1U);
  it->p += (size_t)n + 1U;
  it->left -= (size_t)n + 1U;
  return true;
}

/* True when @p ad is an AltBeacon: then its data is laid out as above. */
static inline bool ble_ad_is_altbeacon(const ble_ad_t *ad)
{
  return ad->type == BLE_AD_TYPE_MANUFACTURER && ad->len >= BLE_AD_ALTBEACON_DATA_LEN &&
         ad->data[2] == BLE_AD_ALTBEACON_CODE_HI && ad->data[3] == BLE_AD_ALTBEACON_CODE_LO;
}

/* True when @p ad is 16-bit service data: its UUID into @p uuid and the bytes
 * after the UUID into @p payload and @p len (which may be 0). */
static inline bool ble_ad_service16(const ble_ad_t *ad, uint16_t *uuid, const uint8_t **payload, uint8_t *len)
{
  if (ad->type != BLE_AD_TYPE_SERVICE_DATA16 || ad->len < 2) {
    return false;
  }
  *uuid = (uint16_t)(ad->data[0] | (ad->data[1] << 8));
  *payload = &ad->data[2];
  *len = (uint8_t)(ad->len - 2U);
  return true;
}

#endif /* BLE_AD_H */
