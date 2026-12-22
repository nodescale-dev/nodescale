// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// test_svc_net: the coprocessor's Thread service (ports/wp2/wp2_mg24_app/
// svc_net.c) against a stand-in for OpenThread (host/ot_fake.h), with AppMain's
// queue, its timers and the clock driven by hand. The requests are encoded as
// the main SoC sends them, and the events decoded as it reads them. Received
// datagrams go out in order, and the ones past the ring's room are dropped;
// they go out too when AppMain's queue had no room for the event that sends
// them. A join by name scans on when the event of a scan's end or of a retry
// was lost, and never beside a scan or a retry that is on its way. Built with
// NODESCALE_SECURE_BUILD, a name alone joins nothing. Each case runs in a
// process of its own, since the file keeps its state in statics, as on the chip.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app.h"
#include "coproc_link.h"
#include "link_server.h"
#include "ot_fake.h"
#include "svc_net.h"

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

void sl_ot_create_instance(void);   // the SDK's sl_ot_init() calls it

// ---- AppMain ----

#define QUEUE 10
static AppEvent_t s_queue[QUEUE];
static int s_queued;
static bool s_queue_full;           // refuses every post
static AppEvent_t s_delayed;        // the delayed post waiting, if any
static uint64_t s_delayed_at;
static PeriodicEventHandler_t s_tick;
static uint64_t s_now = 1000;

uint64_t get_system_time_ms(void) { return s_now; }

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (s_queue_full || s_queued == QUEUE) {
    return false;
  }
  s_queue[s_queued++] = (AppEvent_t){ func, arg };
  return true;
}

void post_event_handler_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  s_delayed = (AppEvent_t){ func, arg };
  s_delayed_at = s_now + delay_ms;
}

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  CHECK(period_ms == 5000);
  s_tick = handler;
  return (app_timer_t)&s_queue;
}

static void run_queue(void)
{
  while (s_queued > 0) {
    AppEvent_t e = s_queue[0];
    memmove(&s_queue[0], &s_queue[1], (size_t)--s_queued * sizeof s_queue[0]);
    e.func(e.arg);
  }
}

// The clock runs on, the timers with it: each posts to the queue, and a post
// it refuses is lost, as in runtime/app_rtos.c.
static void run_ms(uint32_t ms)
{
  for (uint32_t t = 0; t < ms; t += 1000) {
    s_now += 1000;
    if (s_delayed.func != NULL && s_now >= s_delayed_at) {
      (void)post_event_handler(s_delayed.func, s_delayed.arg);
      s_delayed.func = NULL;
    }
    if (s_now % 5000 == 0) {
      (void)post_event_handler(s_tick, NULL);
    }
    run_queue();
  }
}

// ---- The link to the main SoC ----

static coproc_link_t s_out;         // its encoder and buffer; nothing goes on a wire
static uint8_t s_got[16];           // the first byte of each datagram sent on
static int s_got_count;
static int64_t s_status;            // the last reply's

void uart_send_packet(uart_hal_handle_t uart_handle, uint8_t *payload, size_t length)
{
  (void)uart_handle; (void)payload; (void)length;
}

static QCBOREncodeContext *begin(const char *name)
{
  QCBOREncode_Init(&s_out.enc, (UsefulBuf){ s_out.buf, sizeof s_out.buf });
  QCBOREncode_OpenArray(&s_out.enc);
  QCBOREncode_AddSZString(&s_out.enc, name);
  return &s_out.enc;
}

QCBOREncodeContext *link_event_begin(const char *name) { return begin(name); }
QCBOREncodeContext *link_reply_begin(int64_t id, int64_t status)
{
  QCBOREncodeContext *e = begin(COPROC_LINK_REPLY);
  QCBOREncode_AddInt64(e, id);
  QCBOREncode_AddInt64(e, status);
  return e;
}
void link_reply(int64_t id, int64_t status)
{
  (void)link_reply_begin(id, status);
  link_send();
}

void link_send(void)
{
  UsefulBufC msg;
  QCBOREncode_CloseArray(&s_out.enc);
  CHECK(QCBOREncode_Finish(&s_out.enc, &msg) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  char name[16];
  QCBORDecode_Init(&d, msg, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  coproc_link_get_text(&d, name, sizeof name);
  if (strcmp(name, COPROC_LINK_REPLY) == 0) {
    (void)coproc_link_get_int(&d);
    s_status = coproc_link_get_int(&d);
  } else if (strcmp(name, COPROC_LINK_UDP_RX) == 0) {
    CHECK(coproc_link_get_int(&d) == 0);
    UsefulBufC src = coproc_link_get_bytes(&d);
    CHECK(src.len == 16 && ((const uint8_t *)src.ptr)[15] == 7);
    CHECK(coproc_link_get_int(&d) == 5683 && coproc_link_get_int(&d) == 64);
    UsefulBufC data = coproc_link_get_bytes(&d);
    CHECK(data.len == 2 && s_got_count < (int)sizeof s_got);
    s_got[s_got_count++] = ((const uint8_t *)data.ptr)[0];
  }
  CHECK(QCBORDecode_GetError(&d) == QCBOR_SUCCESS);
}

static uint8_t s_req_buf[128];
static QCBOREncodeContext s_req;

static QCBOREncodeContext *request(void)
{
  QCBOREncode_Init(&s_req, (UsefulBuf){ s_req_buf, sizeof s_req_buf });
  QCBOREncode_OpenArray(&s_req);   // the envelope, which link_server.c enters
  QCBOREncode_OpenArray(&s_req);
  QCBOREncode_AddInt64(&s_req, 1);
  return &s_req;
}

static void send_request(const char *cmd)
{
  UsefulBufC msg;
  QCBOREncode_CloseArray(&s_req);
  QCBOREncode_CloseArray(&s_req);
  CHECK(QCBOREncode_Finish(&s_req, &msg) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, msg, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  CHECK(svc_net_handle(cmd, &d));
}

// ---- OpenThread ----

struct otInstance { int unused; };
struct otMessage { const uint8_t *data; uint16_t offset, len; };

static otInstance s_ot;
static int s_locked;
static otUdpReceive s_udp_rx;
static void *s_udp_ctx;
static otHandleActiveScanResult s_scan_cb;
static bool s_scanning;
static int s_discovers;             // scans asked for, the refused ones too
static otError s_discover_err;
static bool s_enabled;
static int s_datasets_set;
static uint16_t s_pan;

void sl_ot_rtos_acquire_stack_mutex(void) { CHECK(s_locked == 0); s_locked++; }
void sl_ot_rtos_release_stack_mutex(void) { CHECK(s_locked == 1); s_locked--; }

otInstance *otInstanceInitSingle(void) { return &s_ot; }
otError otSetStateChangedCallback(otInstance *i, void (*cb)(otChangedFlags, void *), void *ctx) { (void)i; (void)cb; (void)ctx; return OT_ERROR_NONE; }
void otCliInit(otInstance *i, otCliOutputCallback cb, void *ctx) { (void)i; (void)cb; (void)ctx; }
void otCliInputLine(char *line) { (void)line; }
bool otDiagIsEnabled(otInstance *i) { (void)i; return false; }
bool otIp6IsEnabled(otInstance *i) { (void)i; return true; }
otError otIp6SetEnabled(otInstance *i, bool on) { (void)i; (void)on; return OT_ERROR_NONE; }
bool otIp6IsAddressEqual(const otIp6Address *a, const otIp6Address *b) { return memcmp(a, b, sizeof *a) == 0; }

otError otDatasetGetActive(otInstance *i, otOperationalDataset *ds) { (void)i; (void)ds; return OT_ERROR_NOT_FOUND; }
otError otDatasetSetActive(otInstance *i, const otOperationalDataset *ds)
{
  (void)i;
  s_pan = ds->mPanId;
  s_datasets_set++;
  return OT_ERROR_NONE;
}
otError otDatasetSetActiveTlvs(otInstance *i, const otOperationalDatasetTlvs *tlvs) { (void)i; (void)tlvs; s_datasets_set++; return OT_ERROR_NONE; }

uint32_t otLinkGetFrameCounter(otInstance *i) { (void)i; return 0; }
void otLinkGetFactoryAssignedIeeeEui64(otInstance *i, otExtAddress *out) { (void)i; memset(out, 0, sizeof *out); }
const otExtAddress *otLinkGetExtendedAddress(otInstance *i) { static otExtAddress a; (void)i; return &a; }
void otPlatRadioSetMacFrameCounterIfLarger(otInstance *i, uint32_t counter) { (void)i; (void)counter; }
int8_t otPlatRadioGetReceiveSensitivity(otInstance *i) { (void)i; return -100; }
otError otPlatRadioSetTransmitPower(otInstance *i, int8_t dbm) { (void)i; (void)dbm; return OT_ERROR_NONE; }
otError otPlatRadioGetTransmitPower(otInstance *i, int8_t *dbm) { (void)i; (void)dbm; return OT_ERROR_FAILED; }

otDeviceRole otThreadGetDeviceRole(otInstance *i) { (void)i; return s_enabled ? OT_DEVICE_ROLE_CHILD : OT_DEVICE_ROLE_DISABLED; }
otError otThreadSetEnabled(otInstance *i, bool on) { (void)i; s_enabled = on; return OT_ERROR_NONE; }
otError otThreadSetLinkMode(otInstance *i, otLinkModeConfig mode) { (void)i; (void)mode; return OT_ERROR_NONE; }
otError otThreadSetRouterEligible(otInstance *i, bool eligible) { (void)i; (void)eligible; return OT_ERROR_NONE; }
otError otThreadDiscover(otInstance *i, uint32_t mask, uint16_t pan, bool joiner, bool eui_filter,
                         otHandleActiveScanResult cb, void *ctx)
{
  (void)i; (void)mask; (void)pan; (void)joiner; (void)eui_filter; (void)ctx;
  CHECK(!s_scanning);
  s_discovers++;
  if (s_discover_err != OT_ERROR_NONE) {
    return s_discover_err;
  }
  s_scan_cb = cb;
  s_scanning = true;
  return OT_ERROR_NONE;
}
bool otThreadIsDiscoverInProgress(otInstance *i) { (void)i; CHECK(s_locked == 1); return s_scanning; }
uint8_t otThreadGetMaxRouterId(otInstance *i) { (void)i; return 62; }
otError otThreadGetRouterInfo(otInstance *i, uint16_t id, otRouterInfo *out) { (void)i; (void)id; (void)out; return OT_ERROR_NOT_FOUND; }
otError otThreadGetParentInfo(otInstance *i, otRouterInfo *out) { (void)i; (void)out; return OT_ERROR_NOT_FOUND; }
otError otThreadGetParentAverageRssi(otInstance *i, int8_t *rssi) { (void)i; (void)rssi; return OT_ERROR_NOT_FOUND; }
otError otThreadGetLeaderRloc(otInstance *i, otIp6Address *out) { (void)i; (void)out; return OT_ERROR_NOT_FOUND; }
uint16_t otThreadGetRloc16(otInstance *i) { (void)i; return 0x1400; }
otError otThreadGetNextNeighborInfo(otInstance *i, otNeighborInfoIterator *it, otNeighborInfo *out) { (void)i; (void)it; (void)out; return OT_ERROR_NOT_FOUND; }
otError otThreadGetNextCacheEntry(otInstance *i, otCacheEntryInfo *out, otCacheEntryIterator *it) { (void)i; (void)out; (void)it; return OT_ERROR_NOT_FOUND; }
void otThreadGetNextHopAndPathCost(otInstance *i, uint16_t dest, uint16_t *next_hop, uint8_t *cost) { (void)i; (void)dest; (void)next_hop; (void)cost; }

otError otUdpOpen(otInstance *i, otUdpSocket *sock, otUdpReceive cb, void *ctx)
{
  (void)i; (void)sock;
  s_udp_rx = cb;
  s_udp_ctx = ctx;
  return OT_ERROR_NONE;
}
otError otUdpBind(otInstance *i, otUdpSocket *sock, const otSockAddr *name, int netif) { (void)i; (void)sock; (void)name; (void)netif; return OT_ERROR_NONE; }
otError otUdpClose(otInstance *i, otUdpSocket *sock) { (void)i; (void)sock; return OT_ERROR_NONE; }
otError otUdpSend(otInstance *i, otUdpSocket *sock, otMessage *msg, const otMessageInfo *info) { (void)i; (void)sock; (void)msg; (void)info; return OT_ERROR_FAILED; }
otMessage *otUdpNewMessage(otInstance *i, const void *settings) { (void)i; (void)settings; return NULL; }
uint16_t otMessageGetOffset(const otMessage *m) { return m->offset; }
uint16_t otMessageGetLength(const otMessage *m) { return m->len; }
uint16_t otMessageRead(const otMessage *m, uint16_t offset, void *buf, uint16_t len)
{
  memcpy(buf, m->data + offset, len);
  return len;
}
otError otMessageAppend(otMessage *m, const void *buf, uint16_t len) { (void)m; (void)buf; (void)len; return OT_ERROR_FAILED; }
void otMessageFree(otMessage *m) { (void)m; }

static void start(void)
{
  sl_ot_create_instance();
  svc_net_init();
}

// ---- Received datagrams ----

static void open_endpoint(void)
{
  start();
  QCBOREncodeContext *e = request();
  QCBOREncode_AddInt64(e, 0);
  QCBOREncode_AddInt64(e, 5683);
  QCBOREncode_AddInt64(e, 64);
  send_request(COPROC_LINK_UDP_OPEN);
  CHECK(s_status == COPROC_LINK_OK && s_udp_rx != NULL);
}

// Datagrams from the stack's task, their first bytes @p first to @p last.
static void arrive(uint8_t first, uint8_t last)
{
  otMessageInfo info = { .mPeerPort = 5683, .mHopLimit = 64 };
  info.mPeerAddr.mFields.m8[15] = 7;
  for (uint8_t id = first; id <= last; id++) {
    uint8_t bytes[10] = { [8] = id };   // past a UDP header, as OpenThread hands it over
    otMessage m = { bytes, 8, sizeof bytes };
    s_udp_rx(s_udp_ctx, &m, &info);
  }
}

static void check_got(int count, const char *ids)
{
  CHECK(s_got_count == count && memcmp(s_got, ids, (size_t)count) == 0);
}

static void case_datagrams(void)
{
  open_endpoint();
  arrive(1, 5);             // the ring holds four
  CHECK(s_queued == 1);     // one event for them all
  run_queue();
  check_got(4, "\1\2\3\4");
  arrive(6, 6);
  run_queue();
  check_got(5, "\1\2\3\4\6");
}

static void case_datagrams_next(void)
{
  open_endpoint();
  s_queue_full = true;
  arrive(1, 4);
  s_queue_full = false;
  arrive(5, 5);
  run_queue();
  check_got(4, "\1\2\3\4");
  arrive(6, 6);
  run_queue();
  check_got(5, "\1\2\3\4\6");
}

static void case_datagrams_tick(void)
{
  open_endpoint();
  s_queue_full = true;
  arrive(1, 1);
  s_queue_full = false;
  run_ms(5000);             // no other datagram comes
  check_got(1, "\1");
}

// ---- Joining ----

static void start_by_name(void)
{
  start();
  QCBOREncodeContext *e = request();
  QCBOREncode_AddSZString(e, "mesh-a");
  QCBOREncode_AddBytes(e, NULLUsefulBufC);
  send_request(COPROC_LINK_OT_START);
}

#if defined(NODESCALE_SECURE_BUILD)

static void case_name_alone(void)
{
  start_by_name();
  CHECK(s_status == COPROC_LINK_E_ARGS);
  run_ms(120000);
  CHECK(s_discovers == 0 && s_datasets_set == 0 && !s_enabled);
}

#else

static void hear(const char *name, uint16_t pan)
{
  otActiveScanResult r = { .mPanId = pan, .mChannel = 15, .mRssi = -50 };
  snprintf(r.mNetworkName.m8, sizeof r.mNetworkName.m8, "%s", name);
  s_scan_cb(&r, NULL);
}

static void end_scan(void)
{
  s_scanning = false;
  s_scan_cb(NULL, NULL);
}

static void case_join(void)
{
  start_by_name();
  CHECK(s_status == COPROC_LINK_OK && s_discovers == 1);
  hear("mesh-b", 1);
  hear("mesh-a", 2);
  end_scan();
  run_queue();
  CHECK(s_datasets_set == 1 && s_pan == 2 && s_enabled);
  run_ms(120000);
  CHECK(s_discovers == 1);
}

// Nothing heard: the rest of the band at once, then again after 30 s, once.
static void case_join_retry(void)
{
  start_by_name();
  run_ms(60000);            // a long scan is left alone
  CHECK(s_discovers == 1);
  end_scan();
  run_queue();
  CHECK(s_discovers == 2);
  end_scan();
  run_queue();
  run_ms(29000);
  CHECK(s_discovers == 2);
  run_ms(1000);
  CHECK(s_discovers == 3);
  run_ms(60000);
  CHECK(s_discovers == 3);
}

static void case_scan_end_lost(void)
{
  start_by_name();
  hear("mesh-a", 2);
  s_queue_full = true;
  end_scan();
  s_queue_full = false;
  run_ms(60000);
  CHECK(s_discovers == 2 && !s_enabled);
  hear("mesh-a", 2);
  end_scan();
  run_queue();
  CHECK(s_pan == 2 && s_enabled);
}

// The scan that makes up for a lost one does not start: tried again every 30 s,
// as any scan that does not start is.
static void case_scan_end_lost_refused(void)
{
  start_by_name();
  s_queue_full = true;
  end_scan();
  s_queue_full = false;
  s_discover_err = OT_ERROR_FAILED;
  run_ms(60000);
  CHECK(s_discovers == 2);
  run_ms(30000);
  CHECK(s_discovers == 3);
  s_discover_err = OT_ERROR_NONE;
  run_ms(30000);
  CHECK(s_discovers == 4 && s_scanning);
}

static void case_retry_lost(void)
{
  start_by_name();
  end_scan();
  run_queue();
  end_scan();
  run_queue();
  run_ms(29000);
  s_queue_full = true;
  run_ms(1000);
  s_queue_full = false;
  CHECK(s_discovers == 2);
  run_ms(30000);
  CHECK(s_discovers == 3);
}

#endif

static const struct { const char *name; void (*run)(void); } CASES[] = {
  { "datagrams", case_datagrams },
  { "datagrams sent on by the next", case_datagrams_next },
  { "datagrams sent on by the tick", case_datagrams_tick },
#if defined(NODESCALE_SECURE_BUILD)
  { "a name alone", case_name_alone },
#else
  { "join by name", case_join },
  { "join retried", case_join_retry },
  { "a scan's end lost", case_scan_end_lost },
  { "a scan's end lost, the next refused", case_scan_end_lost_refused },
  { "a retry lost", case_retry_lost },
#endif
};

int main(void)
{
#if defined(NODESCALE_SECURE_BUILD)
  const char *build = "svc_net (secure)";
#else
  const char *build = "svc_net";
#endif
  int failed = 0;
  for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      alarm(20);   // a case whose events never run out fails
      CASES[i].run();
      exit(0);
    }
    int status = 1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      printf("FAIL: %s\n", CASES[i].name);
      failed++;
    }
  }
  printf("%s: %s\n", build, failed == 0 ? "ok" : "FAILED");
  return failed != 0;
}
