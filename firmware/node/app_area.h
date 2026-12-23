// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* app_area: the application's image and its rollback copy, at the top of the
 * image slot (AppPartitions.md §10, TheoryOfOps.md 6.1).
 *
 * The image is a ROMFS image the VM mounts and imports from in place
 * (mp/flashbdev.c's vfs.rom_ioctl). Where the image and the copy lie is a
 * record in NVM3 (NV_KEY_APP_AREA), in pages from the slot's top; which pages
 * anyone may write is slot_plan.h's.
 *
 * Two tasks use it. The VM task (_install.py, _boot.py) places a new image,
 * copies the running one first, writes it, and rolls back; fw_slot.c, on
 * AppMain, asks at each download's start whether the download fits below the
 * area or needs the copy's pages or (a core image) the application's, and
 * asks again for each page it writes. The record and the busy flag change
 * under the kernel lock, so each side sees the other's whole.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "slot_plan.h"

/** Read the record and check it against the slot. AppMain, before vm_start(). */
void app_area_init(void);

/** The area as recorded. Any task. */
void app_area_get(slot_area_t *out);

/** The slot's size in pages. */
uint32_t app_area_slot_pages(void);

/** Segment @p seg's length in bytes (whole pages), 0 when there is none, and
 *  its flash address in @p addr: 0 the image, 1 the copy. */
uint32_t app_area_segment(uint32_t seg, uint32_t *addr);

/* ---- The VM task ---- */

typedef enum {
  APP_AREA_OK,
  APP_AREA_NO_COPY,   /* placed; the older copy the new image overlaps is not kept */
  APP_AREA_NO_ROOM,   /* the image does not fit beside what the slot stages */
  APP_AREA_BUSY,      /* the image runs, a download is giving up the area, or another write runs */
  APP_AREA_FAILED,    /* a flash error, or the copy did not read back */
  APP_AREA_NO_COPY_ROOM, /* refused: no room to keep the running image as the copy */
} app_area_result_t;

/** Make room for a new image of @p bytes at the top: with @p copy_running,
 *  copy the running image below it first (and record the copy only once it
 *  reads back), or refuse, touching nothing, when there is no room for that
 *  copy; otherwise keep any copy the new image leaves whole. The area
 *  stays busy until app_area_done(). Erase and write the image with
 *  app_area_erase() / app_area_prog(). */
app_area_result_t app_area_place(uint32_t bytes, bool copy_running);

/** What app_area_place() would answer now (OK, NO_ROOM, BUSY or
 *  NO_COPY_ROOM), with nothing claimed or written: the installer asks first,
 *  before it changes anything in the file system for the install. */
app_area_result_t app_area_fits(uint32_t bytes, bool copy_running);

/** The rollback: copy the copy back to the top as the image, then drop the
 *  copy. Busy until it returns. */
app_area_result_t app_area_restore(void);

/** Erase pages / program words of the image, offsets from its start (offset a
 *  page multiple / offset and len word multiples). Only between
 *  app_area_place() and app_area_done(), never the image running. */
bool app_area_erase(uint32_t offset, uint32_t len);
bool app_area_prog(uint32_t offset, const void *data, uint32_t len);

/** The install is over: the area is no longer busy. */
void app_area_done(void);

/** Forget the image (and so the application) / the copy: the record drops
 *  it, and only what the record names is mounted. */
void app_area_drop_image(void);
void app_area_drop_copy(void);

/** Whether the image is what the application about to run imports from:
 *  then neither erase nor program touches it until the next start. */
void app_area_running(bool running);

/* ---- fw_slot.c, AppMain ---- */

/** A download of @p pages pages may start (slot_plan_download()). The copy is
 *  dropped at once when the download needs its pages; the application's
 *  place, which only a core image takes, is given up when the download first
 *  comes near it (app_area_download_writable()). */
slot_dl_t app_area_admit(uint32_t pages, bool core, bool held_image);

/** app_area_admit() for a data file (data_fetch.h): it fits below the area
 *  as it is, or it is refused; it never gives up the copy or the image. */
slot_dl_t app_area_admit_data(uint32_t pages);

/** A bundle in transit of @p pages pages (fw_slot.h, FW_IMAGE_APP_Z) may
 *  start: it lies at the top of the pages below the area as it is, so the
 *  bundle it expands into has the room beneath it. Claims every page below
 *  the area, whose count goes to @p below. One that does not fit there takes
 *  the rollback copy's pages too (SLOT_DL_DROPS_COPY), as the bundle sent
 *  whole would, never during a trial; it never gives up the image. */
slot_dl_t app_area_admit_top(uint32_t pages, uint32_t *below);

/** What the slot holds from page 0 is now @p pages: a bundle in transit has
 *  expanded into the bundle, and its own pages above are free again. */
void app_area_low(uint32_t pages);

/** A download may write page @p page now. Near the application's pages after
 *  a TAKES_APP, this gives them up: the record drops the image and the VM
 *  restarts without the application; the pages are writable once it has. */
bool app_area_download_writable(uint32_t page);

/** A core rebuilt at its commit (fw_slot.c, a core delta) may give the
 *  application's place up now: nothing is installing, rolling back, on trial
 *  or restarting (a running application is released by the take). Changes nothing; the commit then takes the place with
 *  app_area_admit() and writes it only through app_area_download_writable(). */
bool app_area_core_take_ok(void);

/** A commit that took the application's place failed: the place is no
 *  longer claimed, so an application can be installed again. The image stays
 *  given up. */
void app_area_take_end(void);

/** The `app` command's line for the area. */
void app_area_show(void);
