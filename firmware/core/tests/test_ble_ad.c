// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The AD structure reader the coprocessor's scan runs on every report
// (firmware/core/ble_ad.h): a BTHome v2 frame's service data, an AltBeacon,
// a frame carrying both, a truncated structure and a zero-length one.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ble_ad.h"

static int s_checks;
#define CHECK(c) do { assert(c); s_checks++; } while (0)

#define MAX_ADS 8

// Walk @p frame; the ADs into @p out. Returns how many.
static size_t walk(const uint8_t *frame, size_t len, ble_ad_t *out)
{
  ble_ad_iter_t it;
  ble_ad_begin(&it, frame, len);
  size_t n = 0;
  ble_ad_t ad;
  while (n < MAX_ADS && ble_ad_next(&it, &ad)) {
    out[n++] = ad;
  }
  CHECK(!ble_ad_next(&it, &ad));   // the end stays the end
  return n;
}

// Flags, BTHome v2 service data (UUID 0xFCD2), a complete local name.
static const uint8_t BTHOME[] = {
  0x02, 0x01, 0x06,
  0x0E, 0x16, 0xD2, 0xFC, 0x40, 0x00, 0x07, 0x01, 0x5A, 0x02, 0x0A, 0x09, 0x0C, 0x86, 0x0B,
  0x0B, 0x09, 0x42, 0x54, 0x48, 0x6F, 0x6D, 0x65, 0x20, 0x54, 0x61, 0x67,
};
static const uint8_t BTHOME_PAYLOAD[] = { 0x40, 0x00, 0x07, 0x01, 0x5A, 0x02, 0x0A, 0x09, 0x0C, 0x86, 0x0B };

// Flags, then one AltBeacon: manufacturer 0x0118, ID 01..14, ref -59, reserved 0x42.
#define ALTBEACON_AD \
  0x1B, 0xFF, 0x18, 0x01, 0xBE, 0xAC, \
  0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, \
  0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0xC5, 0x42
static const uint8_t ALTBEACON[] = { 0x02, 0x01, 0x04, ALTBEACON_AD };

static void bthome(void)
{
  ble_ad_t ads[MAX_ADS];
  size_t n = walk(BTHOME, sizeof BTHOME, ads);
  CHECK(n == 3);
  CHECK(ads[0].type == BLE_AD_TYPE_FLAGS && ads[0].len == 1 && ads[0].data[0] == 0x06);
  CHECK(ads[2].type == 0x09 && ads[2].len == 10 && memcmp(ads[2].data, "BTHome Tag", 10) == 0);
  uint16_t uuid = 0;
  const uint8_t *payload = NULL;
  uint8_t len = 0;
  CHECK(!ble_ad_service16(&ads[0], &uuid, &payload, &len));
  CHECK(!ble_ad_service16(&ads[2], &uuid, &payload, &len));
  CHECK(ble_ad_service16(&ads[1], &uuid, &payload, &len));
  CHECK(uuid == 0xFCD2);
  CHECK(len == sizeof BTHOME_PAYLOAD && memcmp(payload, BTHOME_PAYLOAD, len) == 0);
  for (size_t i = 0; i < n; i++) {
    CHECK(!ble_ad_is_altbeacon(&ads[i]));
  }
}

static void altbeacon(void)
{
  ble_ad_t ads[MAX_ADS];
  CHECK(walk(ALTBEACON, sizeof ALTBEACON, ads) == 2);
  CHECK(!ble_ad_is_altbeacon(&ads[0]));
  CHECK(ble_ad_is_altbeacon(&ads[1]));
  const uint8_t *m = ads[1].data;
  CHECK((m[0] | (m[1] << 8)) == 0x0118);
  CHECK(m[4] == 0x01 && m[23] == 0x14 && (int8_t)m[24] == -59 && m[25] == 0x42);
  uint16_t uuid;
  const uint8_t *payload;
  uint8_t len;
  CHECK(!ble_ad_service16(&ads[1], &uuid, &payload, &len));

  // Not an AltBeacon: another beacon code, or one byte short.
  uint8_t other[sizeof ALTBEACON];
  memcpy(other, ALTBEACON, sizeof other);
  other[3 + 5] = 0x15;   // the code's low byte
  CHECK(walk(other, sizeof other, ads) == 2 && !ble_ad_is_altbeacon(&ads[1]));
  memcpy(other, ALTBEACON, sizeof other);
  other[3] = 0x1A;       // 25 bytes of data, and one left over that is no AD
  CHECK(walk(other, sizeof other, ads) == 2 && !ble_ad_is_altbeacon(&ads[1]));
}

// An AltBeacon and service data in one frame: both found, whichever comes first.
static void both(void)
{
  static const uint8_t svc_first[] = { 0x05, 0x16, 0x1A, 0x18, 0xAA, 0xBB, ALTBEACON_AD };
  ble_ad_t ads[MAX_ADS];
  CHECK(walk(svc_first, sizeof svc_first, ads) == 2);
  uint16_t uuid;
  const uint8_t *payload;
  uint8_t len;
  CHECK(ble_ad_service16(&ads[0], &uuid, &payload, &len) && uuid == 0x181A && len == 2 && payload[0] == 0xAA &&
        payload[1] == 0xBB);
  CHECK(ble_ad_is_altbeacon(&ads[1]));

  static const uint8_t beacon_first[] = { ALTBEACON_AD, 0x03, 0x16, 0xD2, 0xFC };
  CHECK(walk(beacon_first, sizeof beacon_first, ads) == 2);
  CHECK(ble_ad_is_altbeacon(&ads[0]));
  CHECK(ble_ad_service16(&ads[1], &uuid, &payload, &len) && uuid == 0xFCD2 && len == 0);
}

// A structure that runs past the end: those before it are read, it is not.
static void truncated(void)
{
  ble_ad_t ads[MAX_ADS];
  CHECK(walk(BTHOME, 3 + 8, ads) == 1);   // flags, then service data cut short
  CHECK(ads[0].type == BLE_AD_TYPE_FLAGS);
  CHECK(walk(BTHOME, sizeof BTHOME - 1, ads) == 2);   // the name one byte short
  static const uint8_t lone_length[] = { 0x02, 0x01, 0x06, 0x05 };
  CHECK(walk(lone_length, sizeof lone_length, ads) == 1);
  CHECK(walk(BTHOME, 0, ads) == 0);
  CHECK(walk(BTHOME, 1, ads) == 0);
  // Service data too short to hold its UUID.
  static const uint8_t short_svc[] = { 0x02, 0x16, 0xD2 };
  CHECK(walk(short_svc, sizeof short_svc, ads) == 1);
  uint16_t uuid;
  const uint8_t *payload;
  uint8_t len;
  CHECK(!ble_ad_service16(&ads[0], &uuid, &payload, &len));
}

// A zero length ends the data: what follows is padding, even if it parses.
static void zero_length(void)
{
  static const uint8_t padded[] = { 0x02, 0x01, 0x06, 0x00, 0x03, 0x16, 0xD2, 0xFC, 0x00, 0x00 };
  ble_ad_t ads[MAX_ADS];
  CHECK(walk(padded, sizeof padded, ads) == 1);
  static const uint8_t all_zero[] = { 0x00, 0x00, 0x00 };
  CHECK(walk(all_zero, sizeof all_zero, ads) == 0);
  // A length of 1: a type with no data.
  static const uint8_t type_only[] = { 0x01, 0x16, 0x02, 0x01, 0x06 };
  CHECK(walk(type_only, sizeof type_only, ads) == 2);
  CHECK(ads[0].type == BLE_AD_TYPE_SERVICE_DATA16 && ads[0].len == 0 && ads[1].type == BLE_AD_TYPE_FLAGS);
  uint16_t uuid;
  const uint8_t *payload;
  uint8_t len;
  CHECK(!ble_ad_service16(&ads[0], &uuid, &payload, &len));
}

int main(void)
{
  bthome();
  altbeacon();
  both();
  truncated();
  zero_length();
  printf("test_ble_ad: %d checks passed\n", s_checks);
  return 0;
}
