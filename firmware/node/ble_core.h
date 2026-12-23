// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* ble_core — BLE on the coprocessor, for the application (TheoryOfOps.md 7.3).
 *
 * The application (nodescale.ble) asks for a scan (AltBeacons), a listen
 * (service data, by 16-bit service UUID) and an advertisement; the core holds
 * what it asked and sends it over the coprocessor link. It replays the scan and
 * the advertisement whenever a new link session starts (a coprocessor reset);
 * the listen it does not: ble_core_listening() reports whether the coprocessor
 * runs one, as the core sees by asking it every two seconds while a listen is
 * wanted or runs, or a listen or a stop had an answer other than OK and no
 * look has been answered since; an application that wants a listen sends it
 * again while that is false (blesens.py does). Each scan window's beacons, and
 * each listen window's service data, wait in a one-window mailbox of
 * their own for the VM, which takes them in its event hook; a window the VM
 * has not taken when the next arrives is counted as dropped. The core reads
 * no service data format: it passes the bytes. None of the three is in the
 * core: with no application, nothing runs. The `ble` command shows the state
 * and runs a short bench scan.
 *
 * ble_core_init() and the command run in AppMain; the ble_core_set_*() and
 * _release() calls are the VM task's, and wait for AppMain (5.2 rule 3).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "coproc_link.h"

typedef struct {
  bool enable;
  uint32_t window_ms;       // the coalescing window, COPROC_LINK_BLE_WINDOW_MIN_MS to _MAX_MS
  int32_t mfg_id;           // -1: any manufacturer
  uint8_t prefix[COPROC_LINK_BEACON_ID_LEN];
  uint8_t prefix_len;       // the beacon ID's first bytes to match; 0: any
  uint8_t duty_pct;         // the radio's share spent scanning, 1 to 100
} ble_scan_cfg_t;

typedef struct {
  uint16_t uuids[COPROC_LINK_MAX_LISTEN_UUIDS];
  uint8_t n_uuids;          // 0: not listening
  uint8_t duty_pct;         // as ble_scan_cfg_t's
  uint32_t window_ms;
} ble_listen_cfg_t;

typedef struct {
  bool enable;
  uint8_t id[COPROC_LINK_BEACON_ID_LEN];
  int8_t ref_rssi;          // dBm at 1 m
  uint8_t mfg_rsvd;
  uint16_t mfg_id;
  uint16_t interval_ms;     // 20 to 10240
  int8_t tx_dbm;
} ble_adv_cfg_t;

// One beacon ID's reports over a window, as the coprocessor coalesced them.
typedef struct {
  uint8_t id[COPROC_LINK_BEACON_ID_LEN];
  uint8_t addr[6];          // the advertiser's BLE address, as received
  uint16_t count;
  int8_t rssi_last;
  int8_t rssi_max;
  int8_t ref_rssi;
  uint8_t mfg_rsvd;
  uint16_t mfg_id;
} ble_beacon_t;

// One advertiser's service data for one UUID over a listen window.
typedef struct {
  uint8_t addr[6];          // the advertiser's BLE address, as received
  uint16_t uuid;
  uint16_t count;
  int8_t rssi_last;
  int8_t rssi_max;
  uint8_t len;
  uint8_t data[COPROC_LINK_SVC_DATA_MAX];   // after the UUID, from the window's last report
} ble_svc_report_t;

typedef struct {
  uint32_t windows;         // scan windows the VM took
  uint32_t dropped;         // scan windows replaced before the VM took them
  uint32_t overflow;        // beacon IDs past COPROC_LINK_MAX_BEACONS in a window
  uint32_t svc_windows;     // the same three for listen windows
  uint32_t svc_dropped;
  uint32_t svc_overflow;    // pairs past COPROC_LINK_MAX_SVC_REPORTS in a window
} ble_core_stats_t;

// Handle the beacons and svcdata events and link sessions; register `ble`. AppMain, after
// the coprocessor link has started.
void ble_core_init(void);

// The application's scan, listen and advertisement. VM task: waits for the
// coprocessor's answer. With the link down, a scan or advertisement is applied
// at the next session and returns COPROC_LINK_OK, a stop returns
// COPROC_LINK_OK (a new session starts with nothing running), and a listen
// returns COPROC_LINK_E_STATE. COPROC_LINK_E_NO_SPACE is either AppMain's
// queue full, where the call was not queued and no look follows it (an earlier
// call that timed out and still waits there is applied with this one's
// arguments, as they share one buffer), or the link's request table full,
// where the core holds the new listen and looks. The caller cannot tell them
// apart, so the application makes the call again. Returns COPROC_LINK_OK or a
// COPROC_LINK_E_* status.
int ble_core_set_scan(const ble_scan_cfg_t *cfg);
int ble_core_set_listen(const ble_listen_cfg_t *cfg);
int ble_core_set_adv(const ble_adv_cfg_t *cfg);

// The coprocessor runs a listen, as it last said in this session. While the
// link is up and a listen is wanted or runs, or a listen or a stop had an
// answer other than OK and no look has been answered since, the core asks it
// (ble_state) every two seconds; its OK to a ble_listen counts too, until the
// next answer.
// A new session, or the link going down, makes it false; a look or a listen
// that fails (no answer, a refusal, the link client's own E_STATE or
// E_NO_SPACE) leaves it as it was. Any task.
bool ble_core_listening(void);

// The VM restarts: stop the application's scan, listen and advertisement. VM task;
// does not wait. A stop not answered OK keeps the looks going, and while a look
// sees a listen run that no application wants, the core sends the stop again.
void ble_core_release(void);

// Take the waiting window, if any: up to @p max beacons into @p out. Returns
// how many; false in *@p had when no window was waiting. Any task (the VM's
// event hook).
size_t ble_core_take_window(ble_beacon_t *out, size_t max, bool *had);
// The same for the waiting listen window.
size_t ble_core_take_svc_window(ble_svc_report_t *out, size_t max, bool *had);

void ble_core_get_stats(ble_core_stats_t *out);
