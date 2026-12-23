// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* fw_slot — the image storage slot's owner, as the core sees it.
 *
 * One slot holds one image at a time, for one of the board's chips (the
 * port's table, fw_target.h) or an application bundle (TheoryOfOps.md 6.1,
 * 6.2). Every path that fills it (the multicast receiver, mfota_asm.h; the
 * unicast download, fw_fetch.h) begins, writes and checks through these calls,
 * and every apply (the commit of this chip's own image, another chip's fed to
 * it from the slot) reads what they left. One owner, so one armed version, one staged
 * record and one bootload list. The image implements it: the node core's
 * fw_slot.c (firmware/node/) over the bootloader's storage, the one-chip
 * Thread dev kit's (dk_mg24) over raw flash. Nothing in core includes a bootloader header.
 * Application task only (core_port.h).
 */

#ifndef FW_SLOT_H
#define FW_SLOT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Firmware versions are 1-decimal floats (codec-rounded): compare with a
 * tolerance. */
static inline bool fw_version_eq(float a, float b)
{
  return fabsf(a - b) < 0.05f;
}

/* What an image is for. The values are the multicast wire format's target
 * byte (mfota_asm.h) and the staged record's. The board's chips take the
 * bytes its port's table gives them (fw_target.h); the core defines only its
 * own two, which no table may use. An application bundle (bundle.h)
 * is staged here too, to be unpacked into an application directory; it has no
 * version a float can name, so its record carries 0. A data file (data_fetch.h,
 * such as another chip's firmware image an application sends on) is fetched here
 * only when nothing else is staged, armed or wanted, and never staged: it is
 * the lowest writer, which any other displaces. Never on the multicast wire.
 *
 * A bundle in transit (bundle.h, FPZ1: <app>-<version>.fpz) arrives as
 * FW_IMAGE_APP_Z, by unicast or multicast, and the owner places it at the top
 * of the pages below the application's area, its offsets from there. Its
 * check, once the CRC-32 passes, expands it into the slot's start as the
 * bundle itself, and the outcome is that bundle's: staged as FW_IMAGE_APP,
 * which every reader after takes as if it had arrived whole. Its staged
 * record names the bundle and remembers the transit file it came from, so
 * fw_slot_holds_staged(FW_IMAGE_APP_Z, ...) answers for a campaign of it.
 *
 * A core as a delta (core_delta.h: <prefix>-v<M>_<m>.v<M>_<m>.gbd) arrives as
 * FW_IMAGE_CORE_D, by unicast, and lies where a bundle in transit does. Its
 * check runs the whole rebuild from the running core with nothing written,
 * and arms it for the commit property as the core's own image; its commit
 * rebuilds the GBL into the slot's start, checks it and only then installs
 * it. Its staged record is one older cores do not read. */
typedef enum {
  FW_IMAGE_APP   = 3,
  FW_IMAGE_DATA  = 4,
  FW_IMAGE_APP_Z = 5,
  FW_IMAGE_CORE_D = 6,
} fw_image_target_t;

/* Outcome of fw_slot_check_start(). */
typedef enum {
  FW_SLOT_CHECK_ARMED,          /* verified: this chip's own image is held armed at the
                                   check's version, another chip's reported ARMED (staged)
                                   against its enrollment */
  FW_SLOT_CHECK_CRC_MISMATCH,   /* the slot's CRC-32 is not the expected one; nothing reported */
  FW_SLOT_CHECK_VERIFY_FAILED,  /* the image was rejected (the bootloader's verify, or it is
                                   not built for this board); reported ERROR/VERIFY. A bundle
                                   in transit that did not expand (fw_slot_expand_why()) */
  FW_SLOT_CHECK_NOT_RUN,        /* the check could not go on: neither the timer nor AppMain's
                                   queue took its next slice. Nothing is armed or reported; as
                                   for a refused fw_slot_check_start(), the caller may try again,
                                   but a core delta whose base had passed stays refused
                                   (fw_slot_delta_refused()), as for any failure of a delta */
} fw_slot_check_result_t;

/** Why the last bundle in transit did not expand, or "". */
const char *fw_slot_expand_why(void);

/* Called on the application task with the outcome of a check. */
typedef void (*fw_slot_check_done_fn)(fw_slot_check_result_t result);

/**
 * Begin writing an image into the slot.
 * @param target     What the image is for. Another chip's image (FW_APPLY_FED)
 *                   is only ever staged here, never committed.
 * @param image_size Exact size of the image about to be written.
 * @return true if the slot is free and large enough.
 *
 * Invalidates any armed image and any staged record, and reports DOWNLOADING
 * on the target's state words (a bundle has none here). Refused while a check
 * reads the slot or a fed chip's update or a bundle install reads it, and,
 * for another chip's image or a bundle, while this chip's own image is armed
 * for its commit, which outranks both.
 */
bool fw_slot_begin(fw_image_target_t target, uint32_t image_size);

/** Incremented by every begin, on every path: an out-of-order writer that
 *  saw one value at its own begin learns that another writer took the slot. */
uint32_t fw_slot_generation(void);

/**
 * Write one piece of the image at any offset.
 * @param offset A multiple of 4.
 * @param len    A multiple of 4, within the begun size rounded up to a word.
 * @return false on a bad range or a flash error, reported as ERROR/WRITE (or
 *         ERASE) on the begun target's state words.
 *
 * Erases each flash page the first time any write touches it, so no call
 * blocks longer than two page erases. The caller keeps the record of what it
 * has written and never writes a range twice.
 */
bool fw_slot_write_at(uint32_t offset, const uint8_t *buf, size_t len);

/** Whether the last begin, or the first block written after it, was refused
 *  for the image itself: too big for the slot, no room for it beside the
 *  application's area as the area stands, or (a bundle in transit, a core
 *  delta) a first block this core does not take. The area's room can be a
 *  refusal for now only: an application still stopping, or a bundle's trial or
 *  install, holds pages it gives up later. False when the slot was held or
 *  busy, or a write failed: the same image may be admitted on another try. */
bool fw_slot_refused_image(void);

/** Read back part of the image in the slot. */
bool fw_slot_read_at(uint32_t offset, uint8_t *buf, size_t len);

/** Whether a check is queued or running: from fw_slot_check_start() until its
 *  outcome. Every begin is refused meanwhile. */
bool fw_slot_check_pending(void);

/** From AppMain, about once a second (ota_mgr.c's tick): a commit's reboot,
 *  once it is due, is made here and nowhere else; a check whose next
 *  slice the timer task could not schedule goes on, or ends (as
 *  FW_SLOT_CHECK_NOT_RUN; a core delta's commit as a failed commit); and a
 *  staged record whose boot check could not be scheduled is checked again. */
void fw_slot_poll(void);

/**
 * Check the written image and, if it passes, hold it armed.
 * @param target     What the image is for.
 * @param version    Version to report as armed, and the one a commit must match.
 * @param size       Image size in bytes.
 * @param expect_crc CRC-32 (crc32.h) the slot's first size bytes must have.
 * @param done       Called once, on the application task, with the outcome;
 *                   may be NULL.
 * @return false if the check cannot start (one is pending, the slot is
 *         leased, size is 0, or its first slice cannot be scheduled); done
 *         is then never called.
 *
 * The work runs in slices of about 20 ms, so no handler blocks for the whole
 * image. done is never called from inside this function.
 */
bool fw_slot_check_start(fw_image_target_t target, float version, uint32_t size, uint32_t expect_crc,
                         fw_slot_check_done_fn done);

/** Record the armed image as staged, so the hold survives a reboot. Called
 *  once a check reports FW_SLOT_CHECK_ARMED. Any later begin deletes it. For
 *  a bundle in transit, @p image_id and @p size are the transit file's, and
 *  the record names the bundle it expanded into. */
void fw_slot_stage_record(fw_image_target_t target, float version, uint32_t image_id, uint32_t size);

/** Whether the slot holds this image, staged and checked. */
bool fw_slot_holds_staged(fw_image_target_t target, float version, uint32_t image_id);

/**
 * Report the staged image of a fed target (FW_APPLY_FED, fw_target.h) against
 * its enrollment (|goal| of a negative goal). A fed target has no
 * armed-version property, so ARMED on its state means "its image for the
 * enrolled version is staged": reported (100 %) when it is, and an ARMED left
 * from another version drops to IDLE. Nothing for any other target.
 */
void fw_slot_report_staged(fw_image_target_t target, float enrolled_version);

/** Whether the slot holds, or may hold, a staged image or bundle or an armed
 *  one: its record is loaded, or is in NV still to be checked at boot (a
 *  data file never begins over either). */
bool fw_slot_any_staged(void);

/** The staged image's image_id (0 if none), target and version; for the CLI. */
uint32_t fw_slot_staged_image_id(void);
fw_image_target_t fw_slot_staged_target(void);
float fw_slot_staged_version(void);

#ifdef __cplusplus
}
#endif

#endif /* FW_SLOT_H */
