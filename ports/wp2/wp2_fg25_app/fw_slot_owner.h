// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* fw_slot_owner — the image's side of the storage slot, beyond the core's
 * contract (core/ota/fw_slot.h): the boot check of a staged image, the FG25
 * commit, and the lease and record an MG24 DFU fed from the slot needs.
 * Implemented by fw_slot.c over the Gecko bootloader's storage. AppMain only.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "fw_slot.h"

/** The WP2's two chips' wire bytes (fw_image_target_t): the multicast header's
 *  target, the staged record's and the USB update's. Their table, which the
 *  OTA core reads, is fw_targets.c. */
#define FW_IMAGE_MAIN    ((fw_image_target_t)1)
#define FW_IMAGE_COPROC  ((fw_image_target_t)2)

/** The 16-byte product ID each image's application properties carry
 *  (config/app_properties_config.h) and the slot's check compares a GBL's
 *  against: an image for another board is never armed or fed to the MG24. */
// The FG25's last byte numbers its flash layout (flash_layout.h).
#define FW_PRODUCT_ID_MAIN    { 'F', 'i', 'r', 'i', 'a', ' ', 'W', 'P', '2', ' ', 'F', 'G', '2', '5', 0, 2 }
#define FW_PRODUCT_ID_COPROC  { 'F', 'i', 'r', 'i', 'a', ' ', 'W', 'P', '2', ' ', 'M', 'G', '2', '4', 0, 0 }

/** Boot check of the staged record, a few seconds after boot. An FG25 record
 *  whose version is running means the commit landed, and is deleted; otherwise
 *  the slot must still hash to the record and pass the checks, and the image
 *  is armed (FG25) or reported staged (MG24) again. */
void fw_slot_restore_staged(void);

/** At boot, before anything else reads the reset cause: a SYSREQ with no
 *  reason after which the staged FG25 image is the one running was the
 *  commit's, whose marker the bootloader's install overwrote; name it
 *  (reset_claim_reason()). */
void fw_slot_claim_commit_reset(void);

/** Apply the armed FG25 image if @p version is its version: set it to
 *  bootload and reboot into the bootloader, naming the cause. A stale or
 *  mismatched commit is refused. @return true if the commit began. */
bool fw_slot_commit_if_armed(float version);

/** A core delta's commit is rebuilding and checking the GBL: the goals wait. */
bool fw_slot_committing(void);

/** The commit under way is done but for its reboot, which follows within a
 *  second or two. fw_slot_committing() ending without it: the commit failed. */
bool fw_slot_rebooting(void);

/** Whether the core goal @p version is to be fetched whole: its core delta
 *  failed, or the last try of one ended in a reset (a fault, the watchdog, a
 *  power cut), which the record in NV says across the reboot. */
bool fw_slot_delta_refused(float version);

/** Whether the core goal @p version may come as a core delta: not refused,
 *  and a bootloader that installs an unsigned GBL (the node writes no
 *  signature). */
bool fw_slot_delta_wanted(float version);

/** Refuse the core delta for @p version: a fetch of it failed. */
void fw_slot_delta_refuse(float version);

/** Forget a refusal for any version but @p goal: the goal changed or was met. */
void fw_slot_delta_forget_except(float goal);

/** The self target's goal as each tick reads it: a goal met (@p goal equals
 *  @p cur) or another goal forgets the refusal; no goal (0) keeps it. */
void fw_slot_delta_goal_seen(float goal, float cur);

/** The core's own image held armed for its commit property, or 0. */
float fw_slot_armed_version(void);

/** If the FG25 goal @p goal (negative: a multicast enrollment for |goal|) no
 *  longer names the armed image, drop it and its record, so the slot takes
 *  writers again; nothing for no goal, nor while committing.
 *  While an image is armed or committing, fw_slot_begin() refuses every
 *  writer. */
void fw_slot_disarm_for(float goal);

/** The pages from the slot's start that its own content holds now (a staged
 *  image, or one being checked, armed or read under the lease), for the
 *  application's area (app_area.c). Any task: a torn read during a download
 *  is covered by the download's own claim (app_area_admit()). */
uint32_t fw_slot_low_pages(void);

/** The staged MG24 image's version and size, 0 if the slot holds none. */
float fw_slot_coproc_staged_version(void);
uint32_t fw_slot_coproc_staged_size(void);

/** Lease the slot to a reader, an MG24 DFU or a bundle install (every begin
 *  and check is refused while leased), or end the lease. @return false if a
 *  check holds the slot. */
bool fw_slot_lease(bool leased);

/** Hold the slot for the USB update session (usb_dfu.c), or release it.
 *  While held, fw_slot_begin() refuses every other writer (a download, a
 *  multicast image); the session begins with fw_slot_begin_held(). */
void fw_slot_hold(bool held);
bool fw_slot_held(void);

/** fw_slot_begin() for the session that holds the slot. */
bool fw_slot_begin_held(fw_image_target_t target, uint32_t image_size);

/** Forget the staged record (the MG24 bootloader rejected the image, or the
 *  slot could not be read): the next campaign stages it again. Safe at boot,
 *  before fw_slot_restore_staged(). */
void fw_slot_forget_staged(void);

/** fw_slot_forget_staged() for a core that took its trial back from a commit
 *  of @p version that never installed: at boot, before fw_slot_restore_staged(),
 *  or on the trial's tick if that failed. It deletes the staged record only
 *  while it is still that commit's: a core image of @p version, and nothing
 *  staged since the boot. True once there is nothing of that commit's to drop:
 *  deleted, never there, or a record that is not its (another image, version
 *  or length, or anything staged since the boot, which is kept); false while
 *  it may still be there, a read or the delete having failed (asked again). */
bool fw_slot_drop_staged(float version);

/** Delete the staged MG24 record once the MG24 runs its version, unless still
 *  enrolled (a negative goal), so a node enrolled for the version it runs does
 *  not stage the image again on every pass. */
void fw_slot_retire_coproc_if_running(float coproc_cur, float coproc_goal);

/** The staged bundle's size, 0 if the slot holds none. */
uint32_t fw_slot_app_staged_size(void);

/** The slot as memory-mapped flash, for a reader on another task (the VM's
 *  bundle install) while it holds the lease; NULL if it is not mapped. */
const uint8_t *fw_slot_mapped(void);

/** The slot's capacity in bytes, 0 if the bootloader reports none. */
uint32_t fw_slot_size(void);

/** The last check, for the CLI. */
typedef struct {
  uint32_t checks;          /* checks run since boot */
  uint32_t slices;          /* the last one's slices */
  uint32_t longest_ms;      /* its longest slice */
  uint32_t product_refused; /* images refused for another board's product ID */
} fw_slot_stats_t;
void fw_slot_get_stats(fw_slot_stats_t *out);
