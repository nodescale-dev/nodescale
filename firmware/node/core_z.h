// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* core_z — a core rebuilt from its delta (core/ota/core_delta.h), step by
 * step, for the slot (fw_slot.c) to run in slices on AppMain.
 *
 * The patch stream expands through bundle_z (a delta from a flat base: the
 * running core, read in place); each byte of the image it makes goes to its
 * SHA-256 and to the encoder (core/ota/lzma_enc.h), whose stream is the GBL's
 * program. Two runs of the same rebuild:
 *
 *   - The dry run, at the check that arms a delta: nothing is written. A
 *     second decoder, set up as the bootloader's (an 8 KB dictionary, 10 KB
 *     of probabilities), expands the stream as it comes, at most about a
 *     step's bytes of image in a step (a few bytes of stream can stand for a
 *     long run of 0xFF), holding the rest of the stream until it is taken, and
 *     both the image and what it expands to must hash to the delta's SHA-256.
 *     It gives the stream's length and CRC-32.
 *   - The commit: the GBL is written from the slot's start through @p write
 *     (the head, the LZMA program tag and its stream, whose length the dry run
 *     gave), all but its end. Then the GBL is read back from flash and
 *     expanded by the same decoder, and only if that hashes to the image does
 *     core_z_finish_gbl() write the end tag, which is what makes the slot hold
 *     a GBL the bootloader would take.
 *
 * All of its memory (about 112 KB at most) comes from the C heap at
 * core_z_begin() and goes back at core_z_end(); none of it is the VM's.
 *
 * NODESCALE_CORE_DELTA 0 builds none of it (the build system sets it so in a
 * debug build, whose image has no room for the encoder and the rebuild):
 * every begin fails, and fw_slot_delta_wanted() asks for no delta, so each
 * core goal is fetched whole.
 */
#pragma once

#ifndef NODESCALE_CORE_DELTA
#define NODESCALE_CORE_DELTA 1
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core_delta.h"

/** Where the GBL goes: @p len bytes at @p offset, both multiples of 4. */
typedef bool (*core_z_write_fn)(uint32_t offset, const uint8_t *buf, size_t len);

typedef enum {
  CORE_Z_MORE,
  CORE_Z_DONE,
  CORE_Z_FAILED,   /* core_z_why() says why */
} core_z_status_t;

/** Begin a rebuild of the delta @p d, whose file is the @p len bytes at
 *  @p src (read only from the first step on, so it may be moved there
 *  meanwhile), from the running core at @p base. @p write NULL: the dry run.
 *  Otherwise the commit, whose stream must come out @p stream_len bytes with
 *  CRC-32 @p stream_crc, as the dry run's did. Takes all the memory either
 *  needs; false, with core_z_why(), when the heap has not got it. */
bool core_z_begin(const uint8_t *src, uint32_t len, const core_delta_t *d, const uint8_t *base, core_z_write_fn write,
                  uint32_t stream_len, uint32_t stream_crc);

/** Rebuild about @p bytes more of the image, or in a dry run expand about
 *  @p bytes more of the stream held for the checking decoder. */
core_z_status_t core_z_step(uint32_t bytes);

/** The stream's length and CRC-32, once a rebuild is done. */
uint32_t core_z_stream_len(void);
uint32_t core_z_stream_crc(void);

/** The bytes of image the checking decoder has expanded: the dry run's, or the read-back's. */
uint32_t core_z_checked(void);

/** Whether the next step ends the stream: the encoder's flush and the
 *  image's checks, longer than a step of the image. */
bool core_z_ending(void);

/** The GBL's length, its end tag included: the slot's bytes once it is whole. */
uint32_t core_z_gbl_len(void);

/** After a commit's rebuild: expand up to @p bytes more of the GBL as written,
 *  read from @p gbl (the slot, memory-mapped), stopping once they have made
 *  @p out bytes of image (a run of 0xFF expands far more than its stream),
 *  and DONE once it has expanded to the image, ending on the end mark. */
core_z_status_t core_z_readback_step(const uint8_t *gbl, uint32_t bytes, uint32_t out);

/** After the read-back: write the GBL's last bytes and its end tag. */
bool core_z_finish_gbl(void);

/** Give the memory back; safe at any time. */
void core_z_end(void);

const char *core_z_why(void);
