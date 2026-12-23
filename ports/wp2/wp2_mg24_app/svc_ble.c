// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The coprocessor link's ble service: AltBeacon scan, service data and
// AltBeacon advertising (svc_ble.h).

#include "svc_ble.h"

#include <string.h>

#include "app.h"
#include "app_log.h"
#include "ble_ad.h"
#include "em_core.h"
#include "coproc_link.h"
#include "link_server.h"
#include "sl_bluetooth.h"

// The radio's scan interval; the FG25's duty sets the window within it. A
// Thread router shares the one radio, so the duty is what Thread loses.
#define SCAN_INTERVAL_MS       100
#define BLE_UNITS_PER_MS(ms)   ((uint32_t)(ms) * 8U / 5U)   // 0.625 ms units

typedef struct {
  uint8_t id[COPROC_LINK_BEACON_ID_LEN];
  uint8_t addr[6];
  uint16_t mfg_id;
  uint16_t count;
  int8_t rssi_last;
  int8_t rssi_max;
  int8_t ref_rssi;
  uint8_t mfg_rsvd;
} beacon_t;

// One advertiser's service data for one UUID, over a listen window.
typedef struct {
  uint8_t addr[6];
  uint16_t uuid;
  uint16_t count;
  int8_t rssi_last;
  int8_t rssi_max;
  uint8_t len;
  uint8_t data[COPROC_LINK_SVC_DATA_MAX];
} svc_report_t;

// What the FG25 asked for (AppMain).
static struct {
  bool enable;
  uint32_t window_ms;
  int32_t mfg_id;                  // -1: any
  uint8_t prefix[COPROC_LINK_BEACON_ID_LEN];
  uint8_t prefix_len;
  uint8_t duty_pct;
} s_scan;
static struct {
  uint16_t uuids[COPROC_LINK_MAX_LISTEN_UUIDS];
  uint8_t n_uuids;                 // 0: not listening
  uint32_t window_ms;
  uint8_t duty_pct;
} s_listen;
static struct {
  bool enable;
  uint8_t data[31];
  uint8_t len;
  uint32_t interval_ms;
  int16_t tx_dbm;
} s_adv;

static bool s_booted;              // the stack's system_boot event has come
static bool s_scanning;            // the radio is scanning
static bool s_advertising;
static uint8_t s_adv_handle = 0xFF;
static app_timer_t s_window_timer;
static app_timer_t s_listen_timer;

// The window being collected: the BLE event task adds, AppMain takes. Both
// copy under a critical section; nothing else happens inside one.
static beacon_t s_window[COPROC_LINK_MAX_BEACONS];
static size_t s_window_count;
static uint32_t s_window_overflow;
static svc_report_t s_svc_window[COPROC_LINK_MAX_SVC_REPORTS];
static size_t s_svc_window_count;
static uint32_t s_svc_window_overflow;
// The filters as the event task reads them: set under the same critical section.
static bool s_filter_scan;         // AltBeacons are collected
static int32_t s_filter_mfg_id = -1;
static uint8_t s_filter_prefix[COPROC_LINK_BEACON_ID_LEN];
static uint8_t s_filter_prefix_len;
static uint16_t s_filter_uuids[COPROC_LINK_MAX_LISTEN_UUIDS];
static uint8_t s_filter_n_uuids;   // 0: no service data is collected

static uint32_t s_windows;         // windows sent
static uint32_t s_reports;         // legacy reports seen while scanning
static uint32_t s_matched;         // of those, AltBeacons passing the filter
static uint32_t s_overflow;        // beacon IDs past COPROC_LINK_MAX_BEACONS, all windows
static uint32_t s_svc_windows;     // svcdata windows sent
static uint32_t s_svc_matched;     // service data reports whose UUID is listened for
static uint32_t s_svc_overflow;    // pairs past COPROC_LINK_MAX_SVC_REPORTS, all windows

// ---------------------------------------------------------------- the radio

// Run the scanner for the AltBeacon scan and the listen, or stop it. False
// when one of them is on and the scanner does not run: the stack has not
// booted (on_boot() starts it then) or refused to start it.
static bool apply_scan(void)
{
  // Either the AltBeacon scan or the listen, at the larger duty.
  uint8_t duty = s_scan.enable ? s_scan.duty_pct : 0;
  if (s_listen.n_uuids != 0 && s_listen.duty_pct > duty) {
    duty = s_listen.duty_pct;
  }
  if (!s_booted) {
    return duty == 0;
  }
  if (s_scanning) {
    (void)sl_bt_scanner_stop();
    s_scanning = false;
  }
  if (duty == 0) {
    return true;
  }
  uint32_t window_ms = SCAN_INTERVAL_MS * duty / 100U;
  uint16_t window = (uint16_t)BLE_UNITS_PER_MS(window_ms);
  if (window < 4) {
    window = 4;   // 2.5 ms, the least the controller takes
  }
  sl_status_t sc = sl_bt_scanner_set_parameters(sl_bt_scanner_scan_mode_passive,
                                                (uint16_t)BLE_UNITS_PER_MS(SCAN_INTERVAL_MS), window);
  if (sc == SL_STATUS_OK) {
    sc = sl_bt_scanner_start(sl_bt_scanner_scan_phy_1m, sl_bt_scanner_discover_observation);
  }
  if (sc != SL_STATUS_OK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "BLE: scan did not start (0x%04lx)\n", (unsigned long)sc);
    return false;
  }
  s_scanning = true;
  app_log_info("BLE: scanning, %u%% duty%s%s\n", duty, s_scan.enable ? ", AltBeacons" : "",
               s_listen.n_uuids != 0 ? ", service data" : "");
  return true;
}

static void stop_advertising(void)
{
  if (s_advertising) {
    (void)sl_bt_advertiser_stop(s_adv_handle);
    s_advertising = false;
  }
}

static void apply_adv(void)
{
  if (!s_booted) {
    return;
  }
  stop_advertising();
  if (!s_adv.enable) {
    return;
  }
  sl_status_t sc = SL_STATUS_OK;
  if (s_adv_handle == 0xFF) {
    sc = sl_bt_advertiser_create_set(&s_adv_handle);
  }
  uint32_t interval = BLE_UNITS_PER_MS(s_adv.interval_ms);
  int16_t set_power = 0;
  if (sc == SL_STATUS_OK) {
    sc = sl_bt_advertiser_set_timing(s_adv_handle, interval, interval, 0, 0);
  }
  if (sc == SL_STATUS_OK) {
    sc = sl_bt_advertiser_set_tx_power(s_adv_handle, (int16_t)(s_adv.tx_dbm * 10), &set_power);
  }
  if (sc == SL_STATUS_OK) {
    sc = sl_bt_legacy_advertiser_set_data(s_adv_handle, sl_bt_advertiser_advertising_data_packet,
                                          s_adv.len, s_adv.data);
  }
  if (sc == SL_STATUS_OK) {
    sc = sl_bt_legacy_advertiser_start(s_adv_handle, sl_bt_legacy_advertiser_non_connectable);
  }
  if (sc != SL_STATUS_OK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "BLE: advertising did not start (0x%04lx)\n", (unsigned long)sc);
    return;
  }
  s_advertising = true;
  app_log_info("BLE: advertising every %lu ms at %d.%d dBm\n", (unsigned long)s_adv.interval_ms,
               set_power / 10, (set_power < 0 ? -set_power : set_power) % 10);
}

static void on_boot(void *arg)
{
  (void)arg;
  s_booted = true;
  app_log_info("BLE: stack up\n");
  (void)apply_scan();
  apply_adv();
}

// ----------------------------------------------------------------- scanning

// BLE event task. An AltBeacon passing the filter, added to the window.
static void add_beacon(const sl_bt_evt_scanner_legacy_advertisement_report_t *r, const uint8_t *m)
{
  uint16_t mfg_id = (uint16_t)(m[0] | (m[1] << 8));
  const uint8_t *id = &m[4];
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  if (s_filter_scan && (s_filter_mfg_id < 0 || s_filter_mfg_id == mfg_id) &&
      memcmp(id, s_filter_prefix, s_filter_prefix_len) == 0) {
    s_matched++;
    size_t k = 0;
    while (k < s_window_count && memcmp(s_window[k].id, id, COPROC_LINK_BEACON_ID_LEN) != 0) {
      k++;
    }
    if (k == s_window_count && k < COPROC_LINK_MAX_BEACONS) {
      beacon_t *b = &s_window[k];
      memcpy(b->id, id, COPROC_LINK_BEACON_ID_LEN);
      b->count = 0;
      b->rssi_max = r->rssi;
      s_window_count++;
    }
    if (k < s_window_count) {
      beacon_t *b = &s_window[k];
      memcpy(b->addr, r->address.addr, sizeof b->addr);
      b->mfg_id = mfg_id;
      if (b->count < UINT16_MAX) {
        b->count++;
      }
      b->rssi_last = r->rssi;
      if (r->rssi > b->rssi_max) {
        b->rssi_max = r->rssi;
      }
      b->ref_rssi = (int8_t)m[24];
      b->mfg_rsvd = m[25];
    } else {
      s_window_overflow++;
    }
  }
  CORE_EXIT_CRITICAL();
}

// BLE event task. Service data whose UUID is listened for, added to the
// listen window per address and UUID; the last report's bytes are kept.
static void add_svc(const sl_bt_evt_scanner_legacy_advertisement_report_t *r, uint16_t uuid,
                    const uint8_t *data, uint8_t len)
{
  if (len > COPROC_LINK_SVC_DATA_MAX) {
    len = COPROC_LINK_SVC_DATA_MAX;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  size_t u = 0;
  while (u < s_filter_n_uuids && s_filter_uuids[u] != uuid) {
    u++;
  }
  if (u < s_filter_n_uuids) {
    s_svc_matched++;
    size_t k = 0;
    while (k < s_svc_window_count &&
           (s_svc_window[k].uuid != uuid || memcmp(s_svc_window[k].addr, r->address.addr, 6) != 0)) {
      k++;
    }
    if (k == s_svc_window_count && k < COPROC_LINK_MAX_SVC_REPORTS) {
      svc_report_t *v = &s_svc_window[k];
      memcpy(v->addr, r->address.addr, sizeof v->addr);
      v->uuid = uuid;
      v->count = 0;
      v->rssi_max = r->rssi;
      s_svc_window_count++;
    }
    if (k < s_svc_window_count) {
      svc_report_t *v = &s_svc_window[k];
      if (v->count < UINT16_MAX) {
        v->count++;
      }
      v->rssi_last = r->rssi;
      if (r->rssi > v->rssi_max) {
        v->rssi_max = r->rssi;
      }
      memcpy(v->data, data, len);
      v->len = len;
    } else {
      s_svc_window_overflow++;
    }
  }
  CORE_EXIT_CRITICAL();
}

// BLE event task. Every AD structure of a report: a frame may carry several.
static void on_report(const sl_bt_evt_scanner_legacy_advertisement_report_t *r)
{
  s_reports++;
  ble_ad_iter_t it;
  ble_ad_t ad;
  ble_ad_begin(&it, r->data.data, r->data.len);
  while (ble_ad_next(&it, &ad)) {
    uint16_t uuid;
    const uint8_t *payload;
    uint8_t len;
    if (ble_ad_is_altbeacon(&ad)) {
      add_beacon(r, ad.data);
    } else if (ble_ad_service16(&ad, &uuid, &payload, &len)) {
      add_svc(r, uuid, payload, len);
    }
  }
}

// AppMain, at the end of each window: send what was heard.
static void window_end(void *arg)
{
  (void)arg;
  static beacon_t heard[COPROC_LINK_MAX_BEACONS];
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  size_t n = s_window_count;
  uint32_t overflow = s_window_overflow;
  memcpy(heard, s_window, n * sizeof heard[0]);
  s_window_count = 0;
  s_window_overflow = 0;
  CORE_EXIT_CRITICAL();
  if (!s_scan.enable || (n == 0 && overflow == 0)) {
    return;
  }
  s_windows++;
  s_overflow += overflow;
  QCBOREncodeContext *e = link_event_begin(COPROC_LINK_BEACONS);
  QCBOREncode_AddUInt64(e, overflow);
  QCBOREncode_OpenArray(e);
  for (size_t i = 0; i < n; i++) {
    const beacon_t *b = &heard[i];
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddBytes(e, (UsefulBufC){ b->id, COPROC_LINK_BEACON_ID_LEN });
    QCBOREncode_AddUInt64(e, b->count);
    QCBOREncode_AddInt64(e, b->rssi_last);
    QCBOREncode_AddInt64(e, b->rssi_max);
    QCBOREncode_AddInt64(e, b->ref_rssi);
    QCBOREncode_AddUInt64(e, b->mfg_rsvd);
    QCBOREncode_AddUInt64(e, b->mfg_id);
    QCBOREncode_AddBytes(e, (UsefulBufC){ b->addr, sizeof b->addr });
    QCBOREncode_CloseArray(e);
  }
  QCBOREncode_CloseArray(e);
  link_send();
}

// AppMain, at the end of each listen window: send what was heard.
static void svc_window_end(void *arg)
{
  (void)arg;
  static svc_report_t heard[COPROC_LINK_MAX_SVC_REPORTS];
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  size_t n = s_svc_window_count;
  uint32_t overflow = s_svc_window_overflow;
  memcpy(heard, s_svc_window, n * sizeof heard[0]);
  s_svc_window_count = 0;
  s_svc_window_overflow = 0;
  CORE_EXIT_CRITICAL();
  if (s_listen.n_uuids == 0 || (n == 0 && overflow == 0)) {
    return;
  }
  s_svc_windows++;
  s_svc_overflow += overflow;
  QCBOREncodeContext *e = link_event_begin(COPROC_LINK_SVCDATA);
  QCBOREncode_AddUInt64(e, overflow);
  QCBOREncode_OpenArray(e);
  for (size_t i = 0; i < n; i++) {
    const svc_report_t *v = &heard[i];
    QCBOREncode_OpenArray(e);
    QCBOREncode_AddBytes(e, (UsefulBufC){ v->addr, sizeof v->addr });
    QCBOREncode_AddUInt64(e, v->uuid);
    QCBOREncode_AddUInt64(e, v->count);
    QCBOREncode_AddInt64(e, v->rssi_last);
    QCBOREncode_AddInt64(e, v->rssi_max);
    QCBOREncode_AddBytes(e, (UsefulBufC){ v->data, v->len });
    QCBOREncode_CloseArray(e);
  }
  QCBOREncode_CloseArray(e);
  link_send();
}

static void set_timer(app_timer_t *timer, bool on, void (*fn)(void *), uint32_t window_ms)
{
  if (*timer != NULL) {
    app_timer_cancel(*timer);
    *timer = NULL;
  }
  if (on) {
    *timer = register_periodic_event(fn, window_ms);
  }
}

static void set_window_timer(void)
{
  set_timer(&s_window_timer, s_scan.enable, window_end, s_scan.window_ms);
}

static void set_listen_timer(void)
{
  set_timer(&s_listen_timer, s_listen.n_uuids != 0, svc_window_end, s_listen.window_ms);
}

static void set_filter(void)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  s_filter_scan = s_scan.enable;
  s_filter_mfg_id = s_scan.mfg_id;
  memcpy(s_filter_prefix, s_scan.prefix, s_scan.prefix_len);
  s_filter_prefix_len = s_scan.prefix_len;
  s_window_count = 0;
  s_window_overflow = 0;
  CORE_EXIT_CRITICAL();
}

static void set_listen_filter(void)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  memcpy(s_filter_uuids, s_listen.uuids, sizeof s_filter_uuids);
  s_filter_n_uuids = s_listen.n_uuids;
  s_svc_window_count = 0;
  s_svc_window_overflow = 0;
  CORE_EXIT_CRITICAL();
}

// ---------------------------------------------------------- the BLE stack

// The BLE event task: hand everything to AppMain, or copy a report.
void sl_bt_on_event(sl_bt_msg_t *evt)
{
  switch (SL_BT_MSG_ID(evt->header)) {
    case sl_bt_evt_system_boot_id: {
      static app_sure_t s_post;
      post_event_sure(&s_post, on_boot, NULL);
      break;
    }
    case sl_bt_evt_scanner_legacy_advertisement_report_id:
      on_report(&evt->data.evt_scanner_legacy_advertisement_report);
      break;
    default:
      break;
  }
}

// ----------------------------------------------------------------- requests

// The scanner does not run: drop the listen, which runs only while it does
// (ble_state's listening is false from now on), and put the AltBeacon scan back
// as it was if the scanner starts for it.
static void drop_listen(void)
{
  s_listen.n_uuids = 0;
  set_listen_filter();
  set_listen_timer();
  (void)apply_scan();
}

static void handle_scan(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  bool enable = coproc_link_get_bool(args);
  int64_t window_ms = coproc_link_get_int(args);
  int64_t mfg_id = coproc_link_get_int(args);
  UsefulBufC prefix = coproc_link_get_bytes(args);
  int64_t duty = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  if (enable && (window_ms < COPROC_LINK_BLE_WINDOW_MIN_MS || window_ms > COPROC_LINK_BLE_WINDOW_MAX_MS ||
                 mfg_id < -1 || mfg_id > 0xFFFF || prefix.len > COPROC_LINK_BEACON_ID_LEN || duty < 1 || duty > 100)) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  s_scan.enable = enable;
  if (enable) {
    s_scan.window_ms = (uint32_t)window_ms;
    s_scan.mfg_id = (int32_t)mfg_id;
    memcpy(s_scan.prefix, prefix.ptr, prefix.len);
    s_scan.prefix_len = (uint8_t)prefix.len;
    s_scan.duty_pct = (uint8_t)duty;
  }
  set_filter();
  set_window_timer();
  if (!apply_scan() && s_listen.n_uuids != 0) {
    drop_listen();
  }
  link_reply(id, COPROC_LINK_OK);
}

static void handle_listen(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  QCBORItem list;
  QCBORDecode_EnterArray(args, &list);
  uint16_t uuids[COPROC_LINK_MAX_LISTEN_UUIDS];
  bool bad = false;
  size_t n = 0;
  for (uint16_t i = 0; QCBORDecode_GetError(args) == QCBOR_SUCCESS && i < list.val.uCount; i++) {
    int64_t uuid = coproc_link_get_int(args);
    if (n == COPROC_LINK_MAX_LISTEN_UUIDS || uuid < 0 || uuid > 0xFFFF) {
      bad = true;
    } else {
      uuids[n++] = (uint16_t)uuid;
    }
  }
  QCBORDecode_ExitArray(args);
  int64_t window_ms = coproc_link_get_int(args);
  int64_t duty = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  if (bad || (n != 0 && (window_ms < COPROC_LINK_BLE_WINDOW_MIN_MS || window_ms > COPROC_LINK_BLE_WINDOW_MAX_MS ||
                         duty < 1 || duty > 100))) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  memcpy(s_listen.uuids, uuids, n * sizeof uuids[0]);
  s_listen.n_uuids = (uint8_t)n;
  if (n != 0) {
    s_listen.window_ms = (uint32_t)window_ms;
    s_listen.duty_pct = (uint8_t)duty;
  }
  set_listen_filter();
  set_listen_timer();
  int status = COPROC_LINK_OK;
  if (!apply_scan() && n != 0) {
    drop_listen();   // OK means the scanner runs
    status = COPROC_LINK_E_STATE;
  }
  link_reply(id, status);
}

static void handle_adv(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  UsefulBufC beacon_id = coproc_link_get_bytes(args);
  int64_t ref_rssi = coproc_link_get_int(args);
  int64_t mfg_rsvd = coproc_link_get_int(args);
  int64_t mfg_id = coproc_link_get_int(args);
  int64_t interval_ms = coproc_link_get_int(args);
  int64_t tx_dbm = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  if (beacon_id.len != COPROC_LINK_BEACON_ID_LEN || ref_rssi < -128 || ref_rssi > 127 || mfg_rsvd < 0 ||
      mfg_rsvd > 255 || mfg_id < 0 || mfg_id > 0xFFFF || interval_ms < 20 || interval_ms > 10240 ||
      tx_dbm < -30 || tx_dbm > 20) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  uint8_t *d = s_adv.data;
  size_t n = 0;
  // Flags: not discoverable, BR/EDR not supported.
  d[n++] = 2;
  d[n++] = BLE_AD_TYPE_FLAGS;
  d[n++] = 0x04;
  d[n++] = 1 + BLE_AD_ALTBEACON_DATA_LEN;
  d[n++] = BLE_AD_TYPE_MANUFACTURER;
  d[n++] = (uint8_t)(mfg_id & 0xFF);
  d[n++] = (uint8_t)(mfg_id >> 8);
  d[n++] = BLE_AD_ALTBEACON_CODE_HI;
  d[n++] = BLE_AD_ALTBEACON_CODE_LO;
  memcpy(&d[n], beacon_id.ptr, COPROC_LINK_BEACON_ID_LEN);
  n += COPROC_LINK_BEACON_ID_LEN;
  d[n++] = (uint8_t)(int8_t)ref_rssi;
  d[n++] = (uint8_t)mfg_rsvd;
  s_adv.len = (uint8_t)n;
  s_adv.interval_ms = (uint32_t)interval_ms;
  s_adv.tx_dbm = (int16_t)tx_dbm;
  s_adv.enable = true;
  apply_adv();
  link_reply(id, COPROC_LINK_OK);
}

void svc_ble_reset_client(void)
{
  s_scan.enable = false;
  s_listen.n_uuids = 0;
  s_adv.enable = false;
  set_filter();
  set_listen_filter();
  set_window_timer();
  set_listen_timer();
  (void)apply_scan();
  stop_advertising();
}

bool svc_ble_handle(const char *cmd, QCBORDecodeContext *args)
{
  if (strcmp(cmd, COPROC_LINK_BLE_SCAN) == 0) {
    handle_scan(args);
  } else if (strcmp(cmd, COPROC_LINK_BLE_LISTEN) == 0) {
    handle_listen(args);
  } else if (strcmp(cmd, COPROC_LINK_BLE_ADV) == 0) {
    handle_adv(args);
  } else if (strcmp(cmd, COPROC_LINK_BLE_ADV_STOP) == 0 || strcmp(cmd, COPROC_LINK_BLE_STATE) == 0) {
    bool stop = strcmp(cmd, COPROC_LINK_BLE_ADV_STOP) == 0;
    coproc_link_args_enter(args);
    int64_t id = coproc_link_get_int(args);
    if (!coproc_link_args_exit(args)) {
      return true;
    }
    if (stop) {
      s_adv.enable = false;
      stop_advertising();
      link_reply(id, COPROC_LINK_OK);
      return true;
    }
    QCBOREncodeContext *e = link_reply_begin(id, COPROC_LINK_OK);
    QCBOREncode_AddBool(e, s_scanning);
    QCBOREncode_AddBool(e, s_advertising);
    QCBOREncode_AddUInt64(e, s_windows);
    QCBOREncode_AddUInt64(e, s_reports);
    QCBOREncode_AddUInt64(e, s_matched);
    QCBOREncode_AddUInt64(e, s_overflow);
    QCBOREncode_AddBool(e, s_listen.n_uuids != 0 && s_scanning);   // the scanner runs it
    QCBOREncode_AddUInt64(e, s_svc_windows);
    QCBOREncode_AddUInt64(e, s_svc_matched);
    QCBOREncode_AddUInt64(e, s_svc_overflow);
    link_send();
  } else {
    return false;
  }
  return true;
}
