// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The core's own NVM3 records (TheoryOfOps.md 6.4), in the user region
 * the extended NV layout leaves above the data model's keys. nv_mgr.h names
 * the feature mask at NV_KEY_USER_MIN + 2; the rest are named here, so no two
 * modules take the same key. Keys are permanent once a unit carries them. */
#pragma once

#include "nv_mgr.h"

#define NV_KEY_NET_KIND    (NV_KEY_USER_MIN + 0x10)   // the network to start, uint8_t: 0 none, 1 Wi-SUN, 2 Thread (net_mesh_t.nv_kind)
#define NV_KEY_WISUN_NAME  (NV_KEY_USER_MIN + 0x11)   // Wi-SUN network name, NUL-terminated
#define NV_KEY_THREAD_NAME     (NV_KEY_USER_MIN + 0x12)   // Thread network name, NUL-terminated
#define NV_KEY_THREAD_DATASET  (NV_KEY_USER_MIN + 0x13)   // Thread active dataset TLVs, replacing the name
#define NV_KEY_ANTENNA         (NV_KEY_USER_MIN + 0x14)   // the 2.4 GHz antenna port, uint8_t (coproc_core.c)
#define NV_KEY_FW_STAGED_IMAGE (NV_KEY_USER_MIN + 0x15)   // the slot's staged image record (fw_slot.c)
#define NV_KEY_LAST_MAIN_FW    (NV_KEY_USER_MIN + 0x16)   // the main SoC's version last seen running, float (ota_mgr.c)
#define NV_KEY_LAST_COPROC_FW  (NV_KEY_USER_MIN + 0x17)   // the coprocessor's version last seen running, float (ota_mgr.c)
#define NV_KEY_FS_LAYOUT       (NV_KEY_USER_MIN + 0x18)   // the region LittleFS was made for (fs_layout.c)
#define NV_KEY_APP_FAILED      (NV_KEY_USER_MIN + 0x19)   // the application goal that failed, and why (bundle_mgr.c)
#define NV_KEY_FS_FORMATS      (NV_KEY_USER_MIN + 0x1A)   // file system formats, uint32_t, app.fsFmt (fs_layout.c)
#define NV_KEY_FAULTS          (NV_KEY_USER_MIN + 0x1B)   // processor faults: the count and the last (fault.c)
#define NV_KEY_APP_PACK        (NV_KEY_USER_MIN + 0x1C)   // the pack whose application-set records NV holds, NUL-terminated (dm_core.c)
#define NV_KEY_APP_CRASHES     (NV_KEY_USER_MIN + 0x1D)   // application failures: the count and the last (supervisor.c)
#define NV_KEY_SAFE_OUT        (NV_KEY_USER_MIN + 0x1E)   // safe outputs' declarations and the settle time (safe_out.c)
#define NV_KEY_APP_AREA        (NV_KEY_USER_MIN + 0x1F)   // the application's image and rollback copy in the slot, slot_area_t (app_area.c)
#define NV_KEY_APP_TRIAL       (NV_KEY_USER_MIN + 0x20)   // the trial in progress, from its start to its end, trial_rec_t (bundle_mgr.c)
#define NV_KEY_APP_MOVE        (NV_KEY_USER_MIN + 0x21)   // a pass's move of staged nodescale.nv records, nv_move_t (nv_stage.c)
#define NV_KEY_APP_STAGE       (NV_KEY_USER_MIN + 0x22)   // whose records the staging range holds, and whether they passed, nv_stage_rec_t (nv_stage.c)
#define NV_KEY_FW_TRIAL        (NV_KEY_USER_MIN + 0x23)   // the core on trial and the one before it (fw_trial_port.c)
#define NV_KEY_SITE_KEY        (NV_KEY_USER_MIN + 0x24)   // the key bundles are signed with, X then Y (site_key.c)
#define NV_KEY_CORE_DELTA      (NV_KEY_USER_MIN + 0x25)   // the core goal whose delta was tried or refused, float (fw_slot.c)
// A secure Wi-SUN node's enrolled credential (ports/wisun/node/net_wisun_cred.c). A DER is
// larger than one NVM3 record, so each takes NV_KEY_WISUN_CRED_PIECES keys from its first.
#define NV_KEY_WISUN_CRED_PENDING (NV_KEY_USER_MIN + 0x26)   // what a change leaves for the next install, uint32_t
#define NV_KEY_WISUN_CERT      (NV_KEY_USER_MIN + 0x27)   // the node's certificate, DER, 0x27 to 0x2B
#define NV_KEY_WISUN_CA        (NV_KEY_USER_MIN + 0x2C)   // the site CA it trusts, DER, 0x2C to 0x30
#define NV_KEY_WISUN_CRED_PIECES 5

// The application's own records, nodescale.nv's keys 0 to 255 (mp/modnodescale_nv.c).
// They belong to the pack NV_KEY_APP_PACK names, as the application sets' do.
#define NV_KEY_APP_MIN         (NV_KEY_USER_MIN + 0x800)
#define NV_KEY_APP_COUNT       256

// The same keys for an application on trial of another pack (nv_stage.c):
// written there until its trial passes, and moved in only then, so a trial
// that fails leaves the records of the pack it returns to as they were.
#define NV_KEY_APP_STAGE_MIN   (NV_KEY_USER_MIN + 0x900)
