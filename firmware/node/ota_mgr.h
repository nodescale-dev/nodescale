// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* ota_mgr — the node's firmware goals (node.fwMain* and fwCoproc*), once a second.
 *
 * A negative goal enrolls the multicast receiver (core/ota/mfota_rx.h). A
 * positive one applies an image: fwMainCmt matching the armed main-SoC image
 * commits it (fw_slot_owner.h), and fwCoprocSet naming the staged coprocessor
 * image feeds it to the coprocessor (coproc_dfu.h). A positive goal for an
 * image the slot does not hold downloads it first (core/ota/fw_fetch.h), the
 * coprocessor's before the main SoC's, whose commit reboots the node.
 * Also: a goal that an image change outside an OTA left behind is retired,
 * and the slot's staged record is re-checked a few
 * seconds after boot. The `mfota` command shows all of it. AppMain only.
 */
#pragma once

#include <stdbool.h>

void ota_mgr_init(void);

/** A firmware goal is under way, or waits, or the USB update session holds the
 *  slot: an application bundle, which shares the slot and the download, waits
 *  behind it (bundle_mgr.h). A goal in its error holdoff does not hold one
 *  back. AppMain. */
bool ota_mgr_busy(void);

/** ota_mgr_busy() but for the USB session's own hold: what that session asks
 *  before it writes a data file into the slot it holds (data_fetch.h). AppMain. */
bool ota_mgr_updating(void);

/** Apply the staged coprocessor image @p version now, with no goal: the USB update
 *  session's (usb_dfu.c). Three attempts from the slot, as for a goal; a goal
 *  the new version does not meet is then dropped, as after any image change
 *  outside an OTA. @return false if the slot does not hold that image staged,
 *  or a DFU or a download runs. AppMain. */
bool ota_mgr_apply_coproc(float version);
