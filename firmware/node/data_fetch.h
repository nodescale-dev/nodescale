// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* data_fetch: a data file from the gateway into the image slot, for an
 * application to read and send on, such as another chip's firmware image
 * (FirmwareUpdate.md §9). Nothing is kept in LittleFS.
 *
 * The file is the slot's lowest writer (fw_slot.h, FW_IMAGE_DATA): it is
 * fetched only when no firmware goal or bundle goal is under way or waiting,
 * nothing is staged or armed in the slot, and it fits below the application's
 * area as that is (it never gives up the rollback copy). It is never staged,
 * so any other download displaces it at once; a read then fails, and the
 * application fetches it again. The core checks only that the slot reads back
 * as what arrived (its CRC-32); what the file is, the application checks.
 *
 * A file can also come over USB (the port's update session, the data target):
 * written and checked in the slot by that session under the same rules, then
 * taken as READY (data_fetch_adopt()), so the application reads it the same way.
 *
 * nodescale._fetch (mp/modnodescale_fetch.c) is its Python side: start(), state(),
 * read(), release(). start() and release() may be called from any task; the
 * work runs on AppMain. read() runs in the caller's task, against the
 * memory-mapped slot, and holds nothing: the slot's generation, the same
 * before and after the copy, says no writer began meanwhile.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
  DATA_FETCH_IDLE,      /* none asked for, or released */
  DATA_FETCH_FETCHING,  /* downloading into the slot, or checking it */
  DATA_FETCH_READY,     /* in the slot, size and crc known: read() it */
  DATA_FETCH_FAILED,    /* why says why; start() again to retry */
} data_fetch_state_t;

#define DATA_FETCH_NAME_MAX 40
#define DATA_FETCH_WHY_MAX  48

typedef struct {
  data_fetch_state_t state;
  int32_t pct;          /* of the download, while FETCHING */
  uint32_t size;        /* bytes, once READY */
  uint32_t crc;         /* CRC-32 (crc32.h) of the whole file, once READY */
  char name[DATA_FETCH_NAME_MAX];
  char why[DATA_FETCH_WHY_MAX];
} data_fetch_status_t;

/** Fetch @p name from the gateway's TFTP root into the slot. @return false
 *  for a name that is too long or has a '/', or while one is FETCHING; the
 *  refusals that depend on the node's state (busy, no gateway) come as FAILED,
 *  with why. Any task. */
bool data_fetch_start(const char *name);

/** Whether a fetch is asked for and not yet over (FETCHING), queued for
 *  AppMain or running. Any task. */
bool data_fetch_fetching(void);

/** Why the USB update session, which holds the slot, may not write a data file
 *  into it now, or NULL: a fetch asked for, a firmware goal under way or
 *  waiting (ota_mgr_updating(), the session's own hold aside), a bundle goal,
 *  or anything staged: a fetch's refusals but the hold, which a fetch also
 *  refuses on. AppMain. */
const char *data_fetch_usb_refusal(void);

/** Take the file the USB update session just wrote and checked in the slot
 *  (usb_dfu.c) as READY under @p name, as a finished fetch would be. AppMain.
 *  The session refuses to begin while data_fetch_fetching(), and a start()
 *  asked for during it finds the slot held and fails. */
void data_fetch_adopt(const char *name, uint32_t size, uint32_t crc);

void data_fetch_status(data_fetch_status_t *out);

/** @p n bytes at @p offset of the READY file into @p buf. False, and the state
 *  FAILED ("the slot was taken"), when another download began meanwhile; false
 *  for a range outside it or no READY file. Any task. */
bool data_fetch_read(uint32_t offset, uint8_t *buf, size_t n);

/** Forget the file: back to IDLE. A fetch still running is aborted. Any task. */
void data_fetch_release(void);
