// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// BLE on the coprocessor, for the application (ble_core.h).

#include "ble_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "coproc_link_client.h"
#include "vm.h"
#include "log_ring.h"

// How long a nodescale.ble call waits for the coprocessor.
#define VM_WAIT_MS        2000
// The bench scan: any AltBeacon, 1 s windows, half the radio's time.
#define BENCH_WINDOW_MS   1000
#define BENCH_DUTY_PCT    50
#define BENCH_DEFAULT_S   5
#define BENCH_MAX_S       60
// How often the core asks the coprocessor whether it runs the listen, while
// one is wanted, runs, or may run: as often as the link's keepalive, and longer
// than a request's timeout, so one look at most is waiting.
#define WATCH_MS          2000
_Static_assert(WATCH_MS > COPROC_LINK_CLIENT_TIMEOUT_MS, "one look at a time");
#define STR_(x)           #x
#define STR(x)            STR_(x)
// The command's help, and its usage line.
static const char s_usage[] = "ble [scan [1 to " STR(BENCH_MAX_S) " s [1 to 100 % duty]]]";

// What the application asked for (AppMain).
static ble_scan_cfg_t s_scan;
static ble_listen_cfg_t s_listen;
static ble_adv_cfg_t s_adv;
// The coprocessor's listen, as the core knows it; one struct, so the code
// that reads both finds them at one address.
static struct {
  // What it runs, as its last ble_state in this session said, or its OK to a
  // ble_listen since (ble_core_listening()).
  bool listening;
  // A ble_listen, a listen or a stop, had an answer other than OK in this
  // session: it may run a listen the core does not know of. A look that is
  // answered clears it.
  bool unsure;
} s_cop;
static bool s_bench;               // the `ble scan` bench scan replaces the application's
static uint64_t s_bench_end_ms;

// A nodescale.ble call: the VM fills the request, AppMain applies it and answers.
enum { REQ_SCAN, REQ_LISTEN, REQ_ADV };
static struct {
  int kind;
  uint32_t seq;
  ble_scan_cfg_t scan;
  ble_listen_cfg_t listen;
  ble_adv_cfg_t adv;
} s_req;
static uint32_t s_req_seq;         // the VM's
static osSemaphoreId_t s_done;
static volatile int s_done_status;
static volatile uint32_t s_done_seq;

// One field of a report as an event carries it, in order: where its value
// goes in the report's struct, and its kind: an integer of 1 or 2 bytes, a
// byte string of exactly F_LEN(kind) bytes (F_BYTES), or one of up to that
// many with its length in the byte before (F_UPTO).
typedef struct {
  uint8_t off;
  uint8_t kind;
} field_t;
#define F_BYTES   0x80
#define F_UPTO    0xC0
#define F_LEN(k)  ((k) & 0x3F)

static const field_t s_beacon_fields[] = {
  { offsetof(ble_beacon_t, id), F_BYTES | COPROC_LINK_BEACON_ID_LEN },
  { offsetof(ble_beacon_t, count), 2 },
  { offsetof(ble_beacon_t, rssi_last), 1 },
  { offsetof(ble_beacon_t, rssi_max), 1 },
  { offsetof(ble_beacon_t, ref_rssi), 1 },
  { offsetof(ble_beacon_t, mfg_rsvd), 1 },
  { offsetof(ble_beacon_t, mfg_id), 2 },
  { offsetof(ble_beacon_t, addr), F_BYTES | 6 },
};
_Static_assert(offsetof(ble_svc_report_t, data) == offsetof(ble_svc_report_t, len) + 1, "F_UPTO's length byte");
static const field_t s_svc_fields[] = {
  { offsetof(ble_svc_report_t, addr), F_BYTES | 6 },
  { offsetof(ble_svc_report_t, uuid), 2 },
  { offsetof(ble_svc_report_t, count), 2 },
  { offsetof(ble_svc_report_t, rssi_last), 1 },
  { offsetof(ble_svc_report_t, rssi_max), 1 },
  { offsetof(ble_svc_report_t, data), F_UPTO | COPROC_LINK_SVC_DATA_MAX },
};

// A window waiting for the VM: the scan's or the listen's. Both are under
// one lock; an event is decoded straight into its mailbox, so the VM waits
// at most one event's decode.
typedef struct {
  const char *event;
  void *items;
  uint8_t size;              // one report's
  uint8_t max;
  uint8_t n_fields;
  const field_t *fields;
  uint32_t *stats;           // its windows, dropped and overflow in s_stats
  size_t count;
  bool full;
} mailbox_t;

static osMutexId_t s_mailbox_lock;
static ble_beacon_t s_beacons[COPROC_LINK_MAX_BEACONS];
static ble_svc_report_t s_svc_reports[COPROC_LINK_MAX_SVC_REPORTS];
static ble_core_stats_t s_stats;
static mailbox_t s_box_beacons = {
  COPROC_LINK_BEACONS, s_beacons, sizeof s_beacons[0], COPROC_LINK_MAX_BEACONS,
  sizeof s_beacon_fields / sizeof s_beacon_fields[0], s_beacon_fields, &s_stats.windows, 0, false,
};
static mailbox_t s_box_svc = {
  COPROC_LINK_SVCDATA, s_svc_reports, sizeof s_svc_reports[0], COPROC_LINK_MAX_SVC_REPORTS,
  sizeof s_svc_fields / sizeof s_svc_fields[0], s_svc_fields, &s_stats.svc_windows, 0, false,
};

// ------------------------------------------------------ to the coprocessor

// Start request @p name; NULL, and @p cb told, when the link has no room.
static QCBOREncodeContext *request(const char *name, coproc_link_reply_cb_t cb, void *ctx)
{
  QCBOREncodeContext *e = coproc_link_client_request(name, cb, ctx, 0);
  if (e == NULL && cb != NULL) {
    cb(COPROC_LINK_E_NO_SPACE, NULL, ctx);
  }
  return e;
}

static void send_scan(const ble_scan_cfg_t *cfg, coproc_link_reply_cb_t cb, void *ctx)
{
  QCBOREncodeContext *e = request(COPROC_LINK_BLE_SCAN, cb, ctx);
  if (e == NULL) {
    return;
  }
  QCBOREncode_AddBool(e, cfg->enable);
  QCBOREncode_AddUInt64(e, cfg->window_ms);
  QCBOREncode_AddInt64(e, cfg->mfg_id);
  QCBOREncode_AddBytes(e, (UsefulBufC){ cfg->prefix, cfg->prefix_len });
  QCBOREncode_AddUInt64(e, cfg->duty_pct);
  (void)coproc_link_client_send();
}

static void send_listen(const ble_listen_cfg_t *cfg, coproc_link_reply_cb_t cb, void *ctx)
{
  QCBOREncodeContext *e = request(COPROC_LINK_BLE_LISTEN, cb, ctx);
  if (e == NULL) {
    return;
  }
  QCBOREncode_OpenArray(e);
  for (size_t i = 0; i < cfg->n_uuids; i++) {
    QCBOREncode_AddUInt64(e, cfg->uuids[i]);
  }
  QCBOREncode_CloseArray(e);
  QCBOREncode_AddUInt64(e, cfg->window_ms);
  QCBOREncode_AddUInt64(e, cfg->duty_pct);
  (void)coproc_link_client_send();
}

static void send_adv(const ble_adv_cfg_t *cfg, coproc_link_reply_cb_t cb, void *ctx)
{
  QCBOREncodeContext *e = request(cfg->enable ? COPROC_LINK_BLE_ADV : COPROC_LINK_BLE_ADV_STOP, cb, ctx);
  if (e == NULL) {
    return;
  }
  if (cfg->enable) {
    QCBOREncode_AddBytes(e, (UsefulBufC){ cfg->id, COPROC_LINK_BEACON_ID_LEN });
    QCBOREncode_AddInt64(e, cfg->ref_rssi);
    QCBOREncode_AddUInt64(e, cfg->mfg_rsvd);
    QCBOREncode_AddUInt64(e, cfg->mfg_id);
    QCBOREncode_AddUInt64(e, cfg->interval_ms);
    QCBOREncode_AddInt64(e, cfg->tx_dbm);
  }
  (void)coproc_link_client_send();
}

static void log_failure(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  if (status != COPROC_LINK_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: BLE: the coprocessor refused %s (%d)\n", (const char *)ctx, (int)status);
  }
}

static ble_scan_cfg_t s_bench_cfg = {
  .enable = true, .window_ms = BENCH_WINDOW_MS, .mfg_id = -1, .prefix_len = 0, .duty_pct = BENCH_DUTY_PCT,
};

static const ble_scan_cfg_t *bench_cfg(void)
{
  return &s_bench_cfg;
}

// A new session: the coprocessor has forgotten; tell it again. Not the
// listen: the application keeps that by comparing listening() with what it
// wants (ble_core.h).
static void on_session(bool up)
{
  s_cop.listening = false;
  s_cop.unsure = false;
  if (!up) {
    return;
  }
  if (s_bench) {
    send_scan(bench_cfg(), log_failure, "the bench scan");
  } else if (s_scan.enable) {
    send_scan(&s_scan, log_failure, "the scan");
  }
  if (s_adv.enable) {
    send_adv(&s_adv, log_failure, "the advertisement");
  }
}

// ------------------------------------------------------- the VM's requests

static void vm_done(int status, uint32_t seq)
{
  s_done_status = status;
  s_done_seq = seq;
  (void)osSemaphoreRelease(s_done);
}

static void req_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  vm_done((int)status, (uint32_t)(uintptr_t)ctx);
}

// A ble_listen's context: the VM's call it answers (0: the core's own stop),
// twice, plus 1 when it has UUIDs.
#define LISTEN_CTX(seq, on)   ((void *)(uintptr_t)((seq) * 2U + ((on) ? 1U : 0U)))

// The coprocessor's answer to a ble_listen. An OK in a session is what it runs
// now; any other answer (a refusal, a timeout, the link client's own E_STATE
// or E_NO_SPACE) may come from a request it applied or never saw, so the core
// looks until a look is answered, even with no listen wanted.
static void listened(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  uintptr_t c = (uintptr_t)ctx;
  if (status != COPROC_LINK_OK) {
    s_cop.unsure = true;
  } else if (coproc_link_client_up()) {
    s_cop.listening = (c & 1U) != 0;
  }
  if (c > 1U) {
    vm_done((int)status, (uint32_t)(c / 2U));
  }
}

// The coprocessor's ble_state: whether it runs the listen, after six fields.
// One that predates ble_listen sends no such field, and runs none. A look that
// fails changes nothing: the next one tells. A listen that runs with no
// application wanting it is stopped.
static void state_seen(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)ctx;
  if (status != COPROC_LINK_OK || !coproc_link_client_up()) {
    return;
  }
  QCBORItem skip;
  for (int i = 0; i < 6; i++) {
    QCBORDecode_VGetNextConsume(r, &skip);
  }
  s_cop.listening = coproc_link_get_bool(r);
  s_cop.unsure = false;
  if (s_cop.listening && s_listen.n_uuids == 0) {
    send_listen(&s_listen, listened, NULL);
  }
}

static void bench_end(void);

// Every WATCH_MS: end a bench scan whose time is up; and while a listen is
// wanted, runs, or may run (s_cop.unsure) and the link is up, ask the
// coprocessor whether it runs one.
static void watch(void *arg)
{
  (void)arg;
  if (s_bench && get_system_time_ms() >= s_bench_end_ms) {
    bench_end();
  }
  if ((s_listen.n_uuids != 0 || s_cop.listening || s_cop.unsure) && coproc_link_client_up() &&
      request(COPROC_LINK_BLE_STATE, state_seen, NULL) != NULL) {
    (void)coproc_link_client_send();
  }
}

static void apply_req(void *arg)
{
  (void)arg;
  uint32_t seq = s_req.seq;
  void *ctx = (void *)(uintptr_t)seq;
  bool up = coproc_link_client_up();
  if (s_req.kind == REQ_SCAN) {
    s_scan = s_req.scan;
    up = up && !s_bench;
    if (up) {
      send_scan(&s_scan, req_reply, ctx);
    }
  } else if (s_req.kind == REQ_LISTEN) {
    s_listen = s_req.listen;
    if (up) {
      send_listen(&s_listen, listened, LISTEN_CTX(seq, s_listen.n_uuids != 0));
    } else if (s_listen.n_uuids != 0) {
      vm_done(COPROC_LINK_E_STATE, seq);   // not held: the application asks again
      return;
    }
  } else {
    s_adv = s_req.adv;
    if (up) {
      send_adv(&s_adv, req_reply, ctx);
    }
  }
  if (!up) {
    // A scan or advertisement is held for the next session, or for the bench
    // scan's end; a stop is done, as a new session starts with no listen.
    vm_done(COPROC_LINK_OK, seq);
  }
}

// The VM's request in s_req, of @p kind: apply it and wait for the answer.
static int vm_request(int kind)
{
  s_req.kind = kind;
  uint32_t seq = ++s_req_seq;
  s_req.seq = seq;
  if (!post_event_handler(apply_req, NULL)) {
    return COPROC_LINK_E_NO_SPACE;
  }
  uint32_t until = osKernelGetTickCount() + VM_WAIT_MS * osKernelGetTickFreq() / 1000U;
  for (;;) {
    int32_t left = (int32_t)(until - osKernelGetTickCount());
    if (left <= 0 || osSemaphoreAcquire(s_done, (uint32_t)left) != osOK) {
      return COPROC_LINK_E_TIMEOUT;
    }
    if (s_done_seq == seq) {
      return s_done_status;
    }
    // an earlier call's late answer: keep waiting for ours
  }
}

int ble_core_set_scan(const ble_scan_cfg_t *cfg)
{
  s_req.scan = *cfg;
  return vm_request(REQ_SCAN);
}

int ble_core_set_listen(const ble_listen_cfg_t *cfg)
{
  s_req.listen = *cfg;
  return vm_request(REQ_LISTEN);
}

int ble_core_set_adv(const ble_adv_cfg_t *cfg)
{
  s_req.adv = *cfg;
  return vm_request(REQ_ADV);
}

static void release(void *arg)
{
  (void)arg;
  bool scanning = s_scan.enable;
  // Asked for (perhaps still waiting for its answer), or seen running. A stop
  // that is not answered OK keeps the looks going, and is sent again when one
  // sees the listen run.
  bool listening = s_listen.n_uuids != 0 || s_cop.listening;
  bool advertising = s_adv.enable;
  s_scan.enable = false;
  s_listen.n_uuids = 0;
  s_adv.enable = false;
  (void)osMutexAcquire(s_mailbox_lock, osWaitForever);
  s_box_beacons.full = false;
  s_box_svc.full = false;
  (void)osMutexRelease(s_mailbox_lock);
  if (!coproc_link_client_up()) {
    return;
  }
  if (scanning && !s_bench) {
    send_scan(&s_scan, log_failure, "stopping the scan");
  }
  if (listening) {
    send_listen(&s_listen, listened, NULL);
  }
  if (advertising) {
    send_adv(&s_adv, log_failure, "stopping the advertisement");
  }
}

bool ble_core_listening(void)
{
  return s_cop.listening;
}

void ble_core_release(void)
{
  static app_sure_t s_post;
  post_event_sure(&s_post, release, NULL);
}

// ------------------------------------------------------------- receiving

static size_t take(mailbox_t *m, void *out, size_t max, bool *had)
{
  (void)osMutexAcquire(s_mailbox_lock, osWaitForever);
  *had = m->full;
  size_t n = 0;
  if (m->full) {
    n = m->count < max ? m->count : max;
    memcpy(out, m->items, n * m->size);
    m->full = false;
    m->stats[0]++;
  }
  (void)osMutexRelease(s_mailbox_lock);
  return n;
}

size_t ble_core_take_window(ble_beacon_t *out, size_t max, bool *had)
{
  return take(&s_box_beacons, out, max, had);
}

size_t ble_core_take_svc_window(ble_svc_report_t *out, size_t max, bool *had)
{
  return take(&s_box_svc, out, max, had);
}

void ble_core_get_stats(ble_core_stats_t *out)
{
  (void)osMutexAcquire(s_mailbox_lock, osWaitForever);
  *out = s_stats;
  (void)osMutexRelease(s_mailbox_lock);
}

static void print_window(size_t n, uint32_t overflow)
{
  app_log_info("BLE: %u beacon%s%s\n", (unsigned)n, n == 1 ? "" : "s", overflow ? " (more than the window holds)" : "");
  for (size_t i = 0; i < n; i++) {
    const ble_beacon_t *b = &s_beacons[i];
    char id[2 * COPROC_LINK_BEACON_ID_LEN + 1];
    for (size_t k = 0; k < COPROC_LINK_BEACON_ID_LEN; k++) {
      snprintf(&id[2 * k], 3, "%02x", b->id[k]);
    }
    app_log_info("  %s  x%u  %d/%d dBm  ref %d  mfg 0x%04x  %02X:%02X:%02X:%02X:%02X:%02X\n", id,
                 (unsigned)b->count, b->rssi_last, b->rssi_max, b->ref_rssi, b->mfg_id, b->addr[5],
                 b->addr[4], b->addr[3], b->addr[2], b->addr[1], b->addr[0]);
  }
}

// One report's fields into @p item. False when one is of the wrong size.
static bool get_report(QCBORDecodeContext *d, const mailbox_t *m, uint8_t *item)
{
  bool good = true;
  QCBORDecode_EnterArray(d, NULL);
  for (size_t k = 0; k < m->n_fields; k++) {
    uint8_t *v = &item[m->fields[k].off];
    uint8_t kind = m->fields[k].kind;
    if (kind & F_BYTES) {
      UsefulBufC b = coproc_link_get_bytes(d);
      if (b.len > F_LEN(kind) || ((kind & F_UPTO) != F_UPTO && b.len != F_LEN(kind))) {
        good = false;
      } else {
        memcpy(v, b.ptr, b.len);
        if ((kind & F_UPTO) == F_UPTO) {
          v[-1] = (uint8_t)b.len;
        }
      }
    } else if (kind == 2) {
      uint16_t x = (uint16_t)coproc_link_get_int(d);
      memcpy(v, &x, sizeof x);
    } else {
      *v = (uint8_t)coproc_link_get_int(d);
    }
  }
  QCBORDecode_ExitArray(d);
  return good && QCBORDecode_GetError(d) == QCBOR_SUCCESS;
}

// An event's [overflow, [report, ...]] into @p m. For the application unless
// @p bench, when it is only printed.
static void receive(QCBORDecodeContext *d, mailbox_t *m, bool bench)
{
  uint32_t overflow = (uint32_t)coproc_link_get_int(d);
  QCBORItem list;
  QCBORDecode_EnterArray(d, &list);
  (void)osMutexAcquire(s_mailbox_lock, osWaitForever);
  if (m->full && !bench) {
    m->stats[1]++;   // dropped
  }
  size_t n = 0;
  for (uint16_t i = 0; QCBORDecode_GetError(d) == QCBOR_SUCCESS && i < list.val.uCount && n < m->max &&
                       get_report(d, m, (uint8_t *)m->items + n * m->size); i++) {
    n++;
  }
  QCBORDecode_ExitArray(d);
  bool ok = QCBORDecode_GetError(d) == QCBOR_SUCCESS;
  m->count = n;
  m->full = ok && !bench;
  if (m->full) {
    m->stats[2] += overflow;
  }
  (void)osMutexRelease(s_mailbox_lock);
  if (!ok) {
    core_log(APP_LOG_LEVEL_WARNING, "BLE: malformed %s event\n", m->event);
  } else if (bench) {
    print_window(n, overflow);
  } else {
    vm_post_ble();
  }
}

// A bench scan's window replaces any of the application's still waiting.
static void on_beacons(QCBORDecodeContext *args)
{
  if (s_bench || s_scan.enable) {   // else a window in flight as the application stopped
    receive(args, &s_box_beacons, s_bench);
  }
}

static void on_svcdata(QCBORDecodeContext *args)
{
  if (s_listen.n_uuids != 0) {
    receive(args, &s_box_svc, false);
  }
}

// ---------------------------------------------------------------- `ble`

// @p ctx: the cli_defer() number it answers.
static void state_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  char text[256];
  if (status == COPROC_LINK_OK) {
    bool scanning = coproc_link_get_bool(r);
    bool advertising = coproc_link_get_bool(r);
    uint32_t windows = (uint32_t)coproc_link_get_int(r);
    uint32_t reports = (uint32_t)coproc_link_get_int(r);
    uint32_t matched = (uint32_t)coproc_link_get_int(r);
    uint32_t overflow = (uint32_t)coproc_link_get_int(r);
    int len = snprintf(text, sizeof text,
                       "Coproc: %s, %s; %lu windows sent, %lu reports heard, %lu AltBeacons matched, %lu overflowed",
                       scanning ? "scanning" : "not scanning", advertising ? "advertising" : "not advertising",
                       (unsigned long)windows, (unsigned long)reports, (unsigned long)matched,
                       (unsigned long)overflow);
    // A coprocessor that predates ble_listen ends here.
    bool listening = coproc_link_get_bool(r);
    windows = (uint32_t)coproc_link_get_int(r);
    matched = (uint32_t)coproc_link_get_int(r);
    overflow = (uint32_t)coproc_link_get_int(r);
    if (QCBORDecode_GetError(r) == QCBOR_SUCCESS && len > 0 && (size_t)len < sizeof text) {
      snprintf(&text[len], sizeof text - (size_t)len, "; %slistening, %lu service data windows sent, %lu matched, %lu overflowed",
               listening ? "" : "not ", (unsigned long)windows, (unsigned long)matched, (unsigned long)overflow);
    }
  } else {
    snprintf(text, sizeof text, "Coproc: no answer (%d)", (int)status);
  }
  cli_reply((uint32_t)(uintptr_t)ctx, text);
}

static void bench_end(void)
{
  s_bench = false;
  app_log_info("BLE: bench scan over\n");
  if (coproc_link_client_up()) {
    send_scan(&s_scan, log_failure, "the scan");   // its own, or off
  }
}

static void cmd_ble(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "scan") == 0) {
    int seconds = argc >= 3 ? atoi(argv[2]) : BENCH_DEFAULT_S;
    int duty = argc >= 4 ? atoi(argv[3]) : BENCH_DUTY_PCT;
    if (seconds < 1 || seconds > BENCH_MAX_S || duty < 1 || duty > 100) {
      printf("\r\n%s", s_usage);
      return;
    }
    if (!coproc_link_client_up()) {
      printf("\r\nthe coprocessor is not answering");
      return;
    }
    s_bench_cfg.duty_pct = (uint8_t)duty;
    s_bench = true;
    s_bench_end_ms = get_system_time_ms() + (uint64_t)seconds * 1000U;
    send_scan(bench_cfg(), log_failure, "the bench scan");
    printf("\r\nscanning %d s at %d%% duty for AltBeacons; they are logged each second%s", seconds, duty,
           s_scan.enable ? " (the application's scan resumes after)" : "");
    return;
  }
  if (argc >= 2) {
    printf("\r\n%s", s_usage);
    return;
  }
  static const char window_duty_fmt[] = "%lu ms windows, %u%% duty";
  ble_core_stats_t st;
  ble_core_get_stats(&st);
  printf("\r\nScan:   ");
  if (s_scan.enable) {
    printf(window_duty_fmt, (unsigned long)s_scan.window_ms, s_scan.duty_pct);
    printf(", mfg ");
    if (s_scan.mfg_id < 0) {
      printf("any");
    } else {
      printf("0x%04lx", (unsigned long)s_scan.mfg_id);
    }
    printf(", ID prefix %u bytes", s_scan.prefix_len);
  } else {
    printf("off");
  }
  printf("%s", s_bench ? " (a bench scan is running)" : "");
  printf("\r\nListen: ");
  if (s_listen.n_uuids != 0) {
    for (size_t i = 0; i < s_listen.n_uuids; i++) {
      printf("0x%04x ", s_listen.uuids[i]);
    }
    printf(window_duty_fmt, (unsigned long)s_listen.window_ms, s_listen.duty_pct);
  } else {
    printf("off");
  }
  printf("\r\nAdvert: ");
  if (s_adv.enable) {
    printf("every %u ms at %d dBm, mfg 0x%04x, ref %d dBm", s_adv.interval_ms, s_adv.tx_dbm, s_adv.mfg_id,
           s_adv.ref_rssi);
  } else {
    printf("off");
  }
  static const char windows_fmt[] = "\r\n%s: %lu to the application, %lu dropped (it was slow), %lu %s overflowed";
  printf(windows_fmt, "Windows", (unsigned long)st.windows, (unsigned long)st.dropped, (unsigned long)st.overflow,
         "beacons");
  printf(windows_fmt, "Listen windows", (unsigned long)st.svc_windows, (unsigned long)st.svc_dropped,
         (unsigned long)st.svc_overflow, "reports");
  if (!coproc_link_client_up()) {
    printf("\r\nCoproc: not answering");
    return;
  }
  uint32_t seq = cli_defer(COPROC_LINK_CLIENT_TIMEOUT_MS + 500);
  if (coproc_link_client_request(COPROC_LINK_BLE_STATE, state_reply, (void *)(uintptr_t)seq, 0) == NULL) {
    cli_reply(seq, "Coproc: the link is busy");
    return;
  }
  (void)coproc_link_client_send();
}

void ble_core_init(void)
{
  s_done = osSemaphoreNew(1, 0, NULL);
  s_mailbox_lock = osMutexNew(NULL);
  coproc_link_client_on_event(COPROC_LINK_BEACONS, on_beacons);
  coproc_link_client_on_event(COPROC_LINK_SVCDATA, on_svcdata);
  coproc_link_client_on_session(on_session);
  if (register_periodic_event(watch, WATCH_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the BLE look did not start\n");
  }
  cli_register("ble", cmd_ble, s_usage);
}
