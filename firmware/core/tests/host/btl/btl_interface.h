// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The Gecko bootloader's interface for the host tests (test_fw_slot): the
// types and calls firmware/node/fw_slot.c uses, declared here and defined by
// the test.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOOTLOADER_OK                    0
#define BOOTLOADER_ERROR_PARSE_CONTINUE  0x1401
#define BOOTLOADER_ERROR_PARSE_SUCCESS   0x1402

typedef struct {
  uint32_t type;
  uint32_t version;
  uint32_t capabilities;
  uint8_t productId[16];
} ApplicationData_t;

typedef struct {
  uint8_t magic[16];
  uint32_t structVersion;
  uint32_t signatureType;
  uint32_t signatureLocation;
  ApplicationData_t app;
} ApplicationProperties_t;

#define BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_SIGNATURE  (1 << 0)
#define BOOTLOADER_CAPABILITY_ENFORCE_UPGRADE_ENCRYPTION (1 << 1)

typedef struct {
  uint32_t type;
  uint32_t version;
  uint32_t capabilities;
} BootloaderInformation_t;

void bootloader_getInfo(BootloaderInformation_t *info);
int32_t bootloader_init(void);
void bootloader_rebootAndInstall(void);
