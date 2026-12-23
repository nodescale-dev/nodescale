// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* fw_fetch — the unicast download of a firmware image into the slot.
 *
 * The fallback a rollout relies on for a node that did not stage the image
 * from a multicast campaign: a positive fw*set the slot does not hold. The
 * image is read from the gateway's TFTP server (tftp_get.h) as
 * <prefix>-v<M>_<m>.gbl, the prefix the port's table gives the target
 * (fw_target.h), straight into the slot through the slot owner's calls
 * (fw_slot.h), the same begin, write and check as the multicast receiver's.
 * The size the slot is begun with is the file's own, from tsize, so the
 * target's progress property is the true fraction. On success the image is
 * checked and staged exactly as a multicast one: this chip's own armed for its
 * commit, another chip's held to be fed to it. Application task only.
 */

#ifndef FW_FETCH_H
#define FW_FETCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fw_slot.h"
#include "net_port.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  FW_FETCH_OK,         /* checked and staged (this chip's own image armed) */
  FW_FETCH_NOT_FOUND,  /* the gateway has no such file */
  FW_FETCH_NET,        /* no answer, stalled, or another transport failure */
  FW_FETCH_NO_SIZE,    /* the server did not give the size */
  FW_FETCH_SLOT,       /* the slot held or busy, another writer took it, or a write failed */
  FW_FETCH_CRC,        /* the slot does not read back as what arrived */
  FW_FETCH_VERIFY,     /* the image was rejected; reported ERROR/VERIFY */
  FW_FETCH_REFUSED,    /* the slot refused this image itself (fw_slot_refused_image()) */
} fw_fetch_result_t;

typedef void (*fw_fetch_done_fn)(fw_fetch_result_t result);

/** The server's retransmit interval asked for, s. */
#define FW_FETCH_SERVER_TIMEOUT_S 10

/**
 * Fetch @p filename into the slot as an image for @p target, checked against
 * @p version (0 for a bundle, whose record carries none).
 * @return false if a fetch is running, or @p target is neither a bundle (whole
 *         or in transit), a data file, a core delta (for a table with a
 *         self-applied target) nor an entry of the port's table; @p done is then never called.
 */
bool fw_fetch_start_file(fw_image_target_t target, const char *filename, float version, const net_addr_t *gateway,
                         fw_fetch_done_fn done);

/**
 * Fetch the image for @p target, an entry of the port's table, at @p version
 * from @p gateway, by its file name (fw_fetch_filename()).
 * @return false if a fetch is running or the table has no such target;
 *         @p done is then never called. Once started, @p done is called once,
 *         on the application task.
 */
bool fw_fetch_start(fw_image_target_t target, float version, const net_addr_t *gateway, fw_fetch_done_fn done);

bool fw_fetch_active(void);

/* Percent of a bundle's download held (a firmware image's is its target's
 * progress property). */
int32_t fw_fetch_app_pct(void);

/* A data file's (data_fetch.h). */
int32_t fw_fetch_data_pct(void);

/* What the running (or last) fetch is for. */
fw_image_target_t fw_fetch_target(void);

/* The size and CRC-32 of what the last fetch wrote to the slot. */
uint32_t fw_fetch_size(void);
uint32_t fw_fetch_crc(void);

/** End a running fetch; its done is called with FW_FETCH_NET. */
void fw_fetch_abort(void);

/** The gateway's file name for an image, <prefix>-v<M>_<m>.<ext> with the
 *  target's prefix and extension from the port's table (a target with prefix
 *  "main" and no extension set, at 0.6, is main-v0_6.gbl); "" for a target the
 *  table has not got. */
void fw_fetch_filename(char *buf, size_t size, fw_image_target_t target, float version);

const char *fw_fetch_result_name(fw_fetch_result_t result);

#ifdef __cplusplus
}
#endif

#endif /* FW_FETCH_H */
