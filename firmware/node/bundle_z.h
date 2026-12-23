// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* bundle_z — a bundle in transit (core/ota/bundle.h, FPZ1) expanded into the
 * bundle, step by step, for the slot's check (fw_slot.c) to run in slices on
 * AppMain: a compressed bundle (method 1), or a delta (method 2), whose patch
 * rebuilds the bundle from the application's image, read in place.
 *
 * The decoder is the LZMA SDK's (LzmaDec.c), which the port supplies. Its
 * dictionary and probabilities come from the C heap, never the VM's, at
 * bundle_z_begin(), and go back at bundle_z_end(): at most 64 KB and 16 KB,
 * and for a delta the base's table (512 B), held only while a bundle
 * expands. The output goes to @p write in
 * word multiples at word offsets, the last piece padded with 0xFF, as the
 * slot takes it.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bundle.h"

/** Where the bundle goes: @p len bytes at @p offset, both multiples of 4. */
typedef bool (*bundle_z_write_fn)(uint32_t offset, const uint8_t *buf, size_t len);

typedef enum {
  BUNDLE_Z_MORE,       /* call bundle_z_step() again */
  BUNDLE_Z_DONE,       /* the bundle is whole, and its CRC-32 the header's */
  BUNDLE_Z_FAILED,     /* bundle_z_why() says why */
} bundle_z_status_t;

/** Begin expanding the transit file of @p len bytes at @p src (the slot,
 *  memory-mapped), whose header @p z describes; a delta patches from the
 *  application's ROMFS image of @p image_len bytes at @p image (NULL for
 *  none). False, with bundle_z_why(), when the heap has no room for the
 *  decoder, or a delta's base is not that image's. */
bool bundle_z_begin(const uint8_t *src, uint32_t len, const bundle_z_t *z, bundle_z_write_fn write,
                    const uint8_t *image, uint32_t image_len);

/** Begin a delta whose base is the @p base_len bytes at @p base as they lie
 *  (a core's, core_delta.h), rather than an application's image. */
bool bundle_z_begin_flat(const uint8_t *src, uint32_t len, const bundle_z_t *z, bundle_z_write_fn write,
                         const uint8_t *base, uint32_t base_len);

/** Expand at most @p out_bytes more of the bundle: its writes end by the
 *  output bundle_z_out() gave before it plus @p out_bytes, and never past the
 *  header's size: a stream that would make more ends there, and the CRC-32
 *  is of those bytes. */
bundle_z_status_t bundle_z_step(uint32_t out_bytes);

/** How much of the bundle the steps have made. */
uint32_t bundle_z_out(void);

/** Give the decoder's memory back; safe to call at any time. */
void bundle_z_end(void);

/** Why the last begin or step failed. */
const char *bundle_z_why(void);
