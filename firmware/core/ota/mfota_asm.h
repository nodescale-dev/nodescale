// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#ifndef MFOTA_ASM_H
#define MFOTA_ASM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/**
 * Multicast FOTA image assembler.
 *
 * Takes the datagrams of a multicast firmware campaign, in any order and with
 * any loss, and assembles the image in the storage slot through the slot
 * owner (fw_slot.h). The image is for one of the board's chips (an entry of
 * the port's table, fw_target.h) or an application bundle; the header's target
 * says which, and selects the goal it must match (the target's goal property,
 * or app.set) and the state properties it reports on. When every fragment is
 * held it checks the image CRC, has the slot owner arm it (this chip's own
 * image for its commit; another chip's is only staged, to be fed to it from
 * the slot later), and records it as staged so the hold survives a reboot. It
 * knows nothing about sockets and nothing about the bootloader.
 *
 * Wire format v1, one datagram per fragment, header in network byte order:
 *
 *   'F' | proto:4 kind:4 | target | version f32 | image_id u32 | image_size u32
 *       | frag_size u16 | index u16 | stride u16                     (21 bytes)
 *
 *   kind 0  data fragment `index`; payload is the fragment, the last one
 *           trimmed to the image's real length.
 *   kind 1  XOR parity over the fragments {i : i mod stride == index}, the
 *           last fragment zero-padded; payload is frag_size bytes.
 *
 * image_id is the CRC-32 of the whole .gbl (crc32.h), so a stopped and
 * restarted campaign resumes where each node left off, and two builds of the
 * same version number are told apart.
 *
 * Target 3 is an application bundle (.fpk). A bundle's version is a string,
 * so for it the four version bytes are the CRC-32 of "<app>@<version>", and
 * the node matches them against the CRC-32 of its enrollment, app.set less
 * its leading '-'. A bundle is staged with version 0 and nothing is armed; the
 * bundle manager installs it when app.set names it (bundle_mgr.c). Its state
 * is not a node word: it is read back through mfota_asm_get_status().
 *
 * Target 5 is the same bundle in transit (.fpz, bundle.h): enrolled and
 * reported as target 3 is, and expanded by the slot's check into the bundle,
 * which is staged as target 3. A core before it drops target 5 at rule 1, so
 * the gateway sends it only to nodes whose core takes it.
 *
 * The receive rules, in order:
 *   1. Drop unless the header is well formed, the target is in the port's
 *      table or a bundle, the version equals that target's enrollment, and
 *      the kind is known.
 *   2. Drop if that image is already staged.
 *   3. A data fragment of the image in progress: write it if not yet held.
 *   4. A data fragment of another image, or the first after a failure or a
 *      slot change: begin that image. A refused slot is SLOT_BUSY. Parity
 *      never begins an image.
 *   5. A parity packet of the image in progress repairs a group with exactly
 *      one hole; otherwise it is dropped.
 */

#define MFOTA_PROTO       1
#define MFOTA_HDR_LEN     21
// Largest fragment accepted: a 1280-byte IPv6 datagram less IPv6 + UDP + this
// header, rounded down to the flash word the bootloader's write requires.
#define MFOTA_MAX_FRAG    1208
// Bitmap capacity. At the smallest useful fragment (640 B, Thread's) this
// covers 640 KB, the reference node's slot.
#define MFOTA_MAX_FRAGS   1024

typedef enum {
  MFOTA_KIND_DATA = 0,
  MFOTA_KIND_XOR  = 1,
} mfota_kind_t;

typedef struct {
  uint32_t datagrams;       // handed to the assembler
  uint32_t rejected;        // rule 1
  uint32_t staged_dup;      // rule 2
  uint32_t data_written;    // new fragments written to the slot
  uint32_t data_dup;        // fragments already held
  uint32_t begins;          // images begun (rule 4)
  uint32_t slot_busy;       // begins the slot owner refused
  uint32_t write_fail;      // slot writes that failed
  uint32_t parity_rx;
  uint32_t parity_repaired; // fragments reconstructed from parity
  uint32_t parity_dropped;  // parity that found zero or several holes
  uint32_t completes;       // images assembled, verified and staged
  uint32_t crc_fail;        // complete images whose CRC-32 was not image_id
  uint32_t verify_fail;     // complete images the bootloader rejected
} mfota_asm_stats_t;

typedef struct {
  bool     in_progress;
  uint8_t  target;          // fw_image_target_t of the image in progress
  float    version;
  uint32_t image_id;
  uint32_t image_size;
  uint16_t frag_size;
  uint32_t frag_count;
  uint32_t held;
  // A bundle's state, which has no base-set properties (target 3): its percent held,
  // and the error that ended its last image (fw_ota_err_t; NONE once a later
  // image begins).
  uint8_t  app_pct;
  uint8_t  app_err;
} mfota_asm_status_t;

/**
 * @brief Forget the image in progress, if any. Called when the node is
 *        un-enrolled or its enrolled version changes. Nothing in the slot is
 *        touched; the next data fragment begins afresh.
 */
void mfota_asm_reset(void);

/**
 * @brief Process one received datagram. AppMain only.
 * @param buf        The datagram.
 * @param len        Its length.
 * @param enrolled   Each table entry's enrolled version, |goal| of a negative
 *                   goal, in the order of fw_targets[] (fw_target.h); 0 for
 *                   one not enrolled.
 * @param app_tag    The CRC-32 of the enrolled bundle's "<app>@<version>"; 0 if
 *                   not enrolled.
 */
void mfota_asm_datagram(const uint8_t *buf, size_t len, const float *enrolled, uint32_t app_tag);

void mfota_asm_get_status(mfota_asm_status_t *status);
const mfota_asm_stats_t *mfota_asm_get_stats(void);

#endif // MFOTA_ASM_H
