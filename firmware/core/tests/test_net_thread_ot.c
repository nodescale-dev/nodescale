// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// test_net_thread_ot: Thread on a one-chip node (ports/thread/node/
// net_thread_ot.c) against a stand-in for OpenThread (host/ot_fake.h), with
// AppMain's queue and timers driven by hand. The receive ring: datagrams reach
// the endpoint in order, one too many or too long is dropped, and the ring
// empties again after AppMain's queue refused its drain while it filled. The
// join by name: the strongest network of the name, and a network found that
// does not start scanned for again, as is one whose scan's end was lost. The
// join with a dataset, a secure node's only one. `nb`: the table the console
// parses. Built with NODESCALE_SECURE_BUILD it holds the other rule: a network name
// alone starts nothing. Each case runs in a process of its own, since the
// file keeps its state in statics, as on the node.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app.h"
#include "net_thread_link.h"
#include "net_thread_ot.h"
#include "ot_fake.h"

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

void sl_ot_create_instance(void);   // the SDK's sl_ot_init() calls it

// ---- AppMain ----

#define QUEUE 8
static AppEvent_t s_queue[QUEUE];
static int s_queued;
static bool s_queue_full;           // refuses every post
static AppEvent_t s_delayed;        // the last delayed post
static int s_delays;
static PeriodicEventHandler_t s_tick;
static uint64_t s_now = 1000;

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (s_queue_full || s_queued == QUEUE) {
    return false;
  }
  s_queue[s_queued++] = (AppEvent_t){ func, arg };
  return true;
}

void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)place;
  (void)delay_ms;
  s_delayed = (AppEvent_t){ func, arg };
  s_delays++;
}

static void run_queue(void)
{
  while (s_queued > 0) {
    AppEvent_t e = s_queue[0];
    memmove(&s_queue[0], &s_queue[1], (size_t)--s_queued * sizeof s_queue[0]);
    e.func(e.arg);
  }
}

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  CHECK(period_ms == 5000);
  s_tick = handler;
  return (app_timer_t)&s_queue;
}

uint64_t get_system_time_ms(void)
{
  return s_now;
}

// The tick alone: a delayed post runs only when a case runs it.
static void run_ticks(int n)
{
  while (n-- > 0) {
    s_now += 5000;
    s_tick(NULL);
    run_queue();
  }
}

// ---- OpenThread ----

struct otInstance { int unused; };
struct otMessage { const uint8_t *data; uint16_t offset, len; };

static otInstance s_ot;
static int s_locked;
static otDeviceRole s_role;
static otUdpReceive s_udp_rx;
static void *s_udp_ctx;
static otHandleActiveScanResult s_scan_cb;
static bool s_scanning;
static int s_discovers;
static otError s_discover_err;
static int s_counter_syncs;
static otError s_enable_err;
static bool s_enabled;
static otOperationalDataset s_active;
static int s_datasets_set;
static otOperationalDatasetTlvs s_active_tlvs;
static otError s_dataset_err;
static const otNeighborInfo *s_neighbors;
static int s_neighbor_count;

void sl_ot_rtos_acquire_stack_mutex(void) { CHECK(s_locked == 0); s_locked++; }
void sl_ot_rtos_release_stack_mutex(void) { CHECK(s_locked == 1); s_locked--; }

otInstance *otInstanceInitSingle(void) { return &s_ot; }
otError otSetStateChangedCallback(otInstance *i, void (*cb)(otChangedFlags, void *), void *ctx)
{
  (void)i; (void)cb; (void)ctx;
  return OT_ERROR_NONE;
}
bool otIp6IsEnabled(otInstance *i) { (void)i; return true; }
otError otIp6SetEnabled(otInstance *i, bool on) { (void)i; (void)on; return OT_ERROR_NONE; }
bool otIp6IsAddressEqual(const otIp6Address *a, const otIp6Address *b) { return memcmp(a, b, sizeof *a) == 0; }

otError otDatasetGetActive(otInstance *i, otOperationalDataset *ds) { (void)i; (void)ds; return OT_ERROR_NOT_FOUND; }
otError otDatasetSetActive(otInstance *i, const otOperationalDataset *ds)
{
  (void)i;
  s_active = *ds;
  s_datasets_set++;
  return OT_ERROR_NONE;
}
otError otDatasetSetActiveTlvs(otInstance *i, const otOperationalDatasetTlvs *tlvs)
{
  (void)i;
  if (s_dataset_err != OT_ERROR_NONE) {
    return s_dataset_err;
  }
  s_active_tlvs = *tlvs;
  s_datasets_set++;
  return OT_ERROR_NONE;
}

uint32_t otLinkGetFrameCounter(otInstance *i) { (void)i; return 0; }
void otLinkGetFactoryAssignedIeeeEui64(otInstance *i, otExtAddress *out) { (void)i; memset(out, 0, sizeof *out); }
const otExtAddress *otLinkGetExtendedAddress(otInstance *i) { static otExtAddress a; (void)i; return &a; }
void otPlatRadioSetMacFrameCounterIfLarger(otInstance *i, uint32_t counter) { (void)i; (void)counter; s_counter_syncs++; }
int8_t otPlatRadioGetReceiveSensitivity(otInstance *i) { (void)i; return -100; }
otError otPlatRadioSetTransmitPower(otInstance *i, int8_t dbm) { (void)i; (void)dbm; return OT_ERROR_NONE; }
otError otPlatRadioGetTransmitPower(otInstance *i, int8_t *dbm) { (void)i; (void)dbm; return OT_ERROR_FAILED; }

otDeviceRole otThreadGetDeviceRole(otInstance *i) { (void)i; return s_role; }
otError otThreadSetEnabled(otInstance *i, bool on)
{
  (void)i;
  if (on && s_enable_err != OT_ERROR_NONE) {
    return s_enable_err;
  }
  s_enabled = on;
  return OT_ERROR_NONE;
}
otError otThreadSetLinkMode(otInstance *i, otLinkModeConfig mode) { (void)i; (void)mode; return OT_ERROR_NONE; }
otError otThreadSetRouterEligible(otInstance *i, bool eligible) { (void)i; (void)eligible; return OT_ERROR_NONE; }
otError otThreadDiscover(otInstance *i, uint32_t mask, uint16_t pan, bool joiner, bool eui_filter,
                         otHandleActiveScanResult cb, void *ctx)
{
  (void)i; (void)mask; (void)pan; (void)joiner; (void)eui_filter; (void)ctx;
  CHECK(!s_scanning && s_discovers < 100);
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
otError otThreadGetNextNeighborInfo(otInstance *i, otNeighborInfoIterator *it, otNeighborInfo *out)
{
  (void)i;
  CHECK(s_locked == 1);
  if (*it >= s_neighbor_count) {
    return OT_ERROR_NOT_FOUND;
  }
  *out = s_neighbors[(*it)++];
  return OT_ERROR_NONE;
}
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

// ---- The receive ring ----

static uint8_t s_got[16];
static int s_got_count;

static void got(net_udp_t udp, const net_addr_t *src, uint16_t src_port, const uint8_t *data, size_t len,
                int hop_limit, void *ctx)
{
  (void)udp; (void)ctx;
  CHECK(len == 2 && data[1] == 0xA5 && src->bytes[15] == 7 && src_port == 5683 && hop_limit == 64);
  CHECK(s_got_count < (int)sizeof s_got);
  s_got[s_got_count++] = data[0];
}

// A datagram of @p len bytes, its first @p id, from the stack task.
static void arrive(uint8_t id, uint16_t len)
{
  static uint8_t bytes[4096];
  otMessageInfo info = { .mPeerPort = 5683, .mHopLimit = 64 };
  info.mPeerAddr.mFields.m8[15] = 7;
  bytes[8] = id;   // past a UDP header, as OpenThread hands it over
  bytes[9] = 0xA5;
  otMessage m = { bytes, 8, (uint16_t)(8 + len) };
  s_udp_rx(s_udp_ctx, &m, &info);
}

static uint32_t s_dropped;
static void read_dropped(const net_thread_link_state_t *st, void *ctx) { (void)ctx; s_dropped = st->rx_dropped; }
static uint32_t dropped(void)
{
  net_thread_link_read_state(NULL, read_dropped, NULL);
  return s_dropped;
}

static void open_endpoint(void)
{
  sl_ot_create_instance();
  CHECK(net_thread_link_port.udp_open(5683, 64, got, NULL) != NULL);
}

static void case_ring(void)
{
  open_endpoint();
  arrive(1, 2);
  arrive(2, 2);
  arrive(3, 2);             // the ring holds two
  CHECK(s_queued == 1);     // one drain for both
  run_queue();
  CHECK(s_got_count == 2 && s_got[0] == 1 && s_got[1] == 2);
  arrive(4, 1281);          // longer than a datagram may be
  arrive(5, 2);
  run_queue();
  CHECK(s_got_count == 3 && s_got[2] == 5);
  CHECK(dropped() == 2);
}

static void case_ring_after_full_queue(void)
{
  open_endpoint();
  s_queue_full = true;      // AppMain's queue takes nothing while the ring fills
  arrive(1, 2);
  arrive(2, 2);
  CHECK(s_queued == 0);
  s_queue_full = false;
  arrive(3, 2);             // dropped, but it gets the two before it read
  run_queue();
  CHECK(s_got_count == 2 && s_got[0] == 1 && s_got[1] == 2);
  arrive(4, 2);
  run_queue();
  CHECK(s_got_count == 3 && s_got[2] == 4);
  CHECK(dropped() == 1);
}

// ---- `nb` ----

static void case_neighbors(void)
{
  static const otNeighborInfo table[] = {
    { .mExtAddress = { { 2, 0, 0, 0, 0, 0, 0, 1 } }, .mAge = 1, .mRloc16 = 0x1400, .mLinkQualityIn = 3,
      .mAverageRssi = -56, .mLastRssi = -57, .mVersion = 5, .mRxOnWhenIdle = true, .mFullThreadDevice = true,
      .mFullNetworkData = true },
    { .mExtAddress = { { 2, 0, 0, 0, 0, 0, 0, 0xab } }, .mAge = 11, .mRloc16 = 0xe001, .mLinkQualityIn = 2,
      .mAverageRssi = -35, .mLastRssi = -35, .mVersion = 5, .mIsChild = true },
  };
  // OpenThread's `neighbor table`, as neighbors.test.ts holds it.
  static const char want[] =
      "\r\n| Role | RLOC16 | Age | Avg RSSI | Last RSSI | LQ In |R|D|N| Extended MAC     | Version |"
      "\r\n+------+--------+-----+----------+-----------+-------+-+-+-+------------------+---------+"
      "\r\n|   R  | 0x1400 |   1 |      -56 |       -57 |     3 |1|1|1| 0200000000000001 |       5 |"
      "\r\n|   C  | 0xe001 |  11 |      -35 |       -35 |     2 |0|0|0| 02000000000000ab |       5 |";
  sl_ot_create_instance();
  s_neighbors = table;
  s_neighbor_count = 2;
  fflush(stdout);
  FILE *f = tmpfile();
  int saved = dup(STDOUT_FILENO);
  CHECK(f != NULL && saved >= 0 && dup2(fileno(f), STDOUT_FILENO) >= 0);
  net_thread_ot_neighbors();
  fflush(stdout);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  rewind(f);
  char out[1024];
  size_t n = fread(out, 1, sizeof out - 1, f);
  out[n] = '\0';
  fclose(f);
  CHECK(strcmp(out, want) == 0);
}

// ---- Joining ----

static int start_by_name(void)
{
  const net_thread_link_config_t cfg = { .network_name = "mesh-a" };
  sl_ot_create_instance();
  net_thread_link_configure(&cfg);
  return net_thread_link_port.init(NULL, NULL);
}

static int s_ups;
static void link_is(net_link_state_t state, bool rejoined, void *ctx)
{
  (void)rejoined; (void)ctx;
  s_ups += state == NET_LINK_UP;
}

static const uint8_t s_dataset[] = { 0x0e, 0x08, 1, 2, 3, 4, 5, 6, 7, 8 };

static int start_with_dataset(void)
{
  const net_thread_link_config_t cfg = { .network_name = "mesh-a", .dataset = s_dataset,
                                         .dataset_len = sizeof s_dataset };
  sl_ot_create_instance();
  net_thread_link_configure(&cfg);
  return net_thread_link_port.init(link_is, NULL);
}

static void case_join_with_dataset(void)
{
  CHECK(start_with_dataset() == 0);
  run_queue();
  CHECK(s_datasets_set == 1 && s_active_tlvs.mLength == sizeof s_dataset);
  CHECK(memcmp(s_active_tlvs.mTlvs, s_dataset, sizeof s_dataset) == 0);
  CHECK(s_enabled && s_counter_syncs == 1);
  CHECK(net_thread_link_port.link_state() == NET_LINK_JOINING && s_ups == 0);
  run_ticks(60);
  CHECK(s_discovers == 0);  // attaching for 5 minutes, and never a scan
  s_role = OT_DEVICE_ROLE_CHILD;
  run_ticks(1);
  CHECK(net_thread_link_port.link_state() == NET_LINK_UP && s_ups == 1);
}

static void case_ring_tick(void)
{
  CHECK(start_with_dataset() == 0);
  run_queue();
  open_endpoint();
  s_queue_full = true;
  arrive(1, 2);
  s_queue_full = false;
  run_ticks(1);             // no other datagram comes
  CHECK(s_got_count == 1);
}

static void case_dataset_refused(void)
{
  s_dataset_err = OT_ERROR_FAILED;
  CHECK(start_with_dataset() == 0);
  run_queue();
  CHECK(!s_enabled && s_discovers == 0);   // and it does not turn to the name
  CHECK(net_thread_link_port.link_state() == NET_LINK_DOWN);
}

#if defined(NODESCALE_SECURE_BUILD)

static void case_name_alone(void)
{
  CHECK(start_by_name() != 0);
  run_queue();
  CHECK(s_discovers == 0 && s_datasets_set == 0 && !s_enabled);
}

#else

static void hear(const char *name, uint16_t pan, int8_t rssi)
{
  otActiveScanResult r = { .mPanId = pan, .mChannel = 15, .mRssi = rssi };
  snprintf(r.mNetworkName.m8, sizeof r.mNetworkName.m8, "%s", name);
  s_scan_cb(&r, NULL);
}

static void end_scan(void)
{
  s_scanning = false;
  s_scan_cb(NULL, NULL);
}

static void case_join_by_name(void)
{
  CHECK(start_by_name() == 0);
  CHECK(s_discovers == 1);
  hear("mesh-b", 1, -20);
  hear("mesh-a", 2, -70);
  hear("mesh-a", 3, -50);
  hear("mesh-a", 4, -60);
  end_scan();
  run_queue();
  CHECK(s_datasets_set == 1 && s_active.mPanId == 3 && s_enabled && s_delays == 0);
}

static void case_join_retried(void)
{
  CHECK(start_by_name() == 0);
  hear("mesh-a", 2, -70);
  s_enable_err = OT_ERROR_FAILED;
  end_scan();
  run_queue();
  CHECK(!s_enabled && s_delays == 1);
  s_enable_err = OT_ERROR_NONE;
  s_delayed.func(s_delayed.arg);
  CHECK(s_discovers == 2);
  hear("mesh-a", 2, -70);
  end_scan();
  run_queue();
  CHECK(s_enabled && s_delays == 1);
}

// Neither a joined node nor one kept off the network scans.
static void case_no_scan_after(void)
{
  CHECK(start_by_name() == 0);
  hear("mesh-a", 2, -70);
  end_scan();
  run_queue();
  s_role = OT_DEVICE_ROLE_CHILD;
  run_ticks(24);
  CHECK(s_discovers == 1 && s_enabled);
  net_thread_link_keep_off();
  s_role = OT_DEVICE_ROLE_DISABLED;
  run_ticks(40);            // past the 3 minutes a detached node scans after
  CHECK(s_discovers == 1 && !s_enabled);
}

// Scans that do not start, their retries still to come, are tried again at a slow pace.
static void case_scan_does_not_start(void)
{
  s_discover_err = OT_ERROR_FAILED;
  CHECK(start_by_name() == 0);
  run_ticks(60);
  CHECK(s_discovers >= 5 && s_discovers <= 8);
}

static void case_scan_end_lost(void)
{
  CHECK(start_by_name() == 0);
  run_ticks(12);            // a long scan is left alone
  CHECK(s_discovers == 1);
  s_queue_full = true;
  end_scan();
  s_queue_full = false;
  run_ticks(8);
  CHECK(s_discovers == 1);
  run_ticks(4);
  CHECK(s_discovers == 2 && s_scanning);
}

#endif

static const struct { const char *name; void (*run)(void); } CASES[] = {
  { "ring", case_ring },
  { "ring after a full queue", case_ring_after_full_queue },
  { "ring emptied by the tick", case_ring_tick },
  { "neighbors", case_neighbors },
  { "join with a dataset", case_join_with_dataset },
  { "dataset refused", case_dataset_refused },
#if defined(NODESCALE_SECURE_BUILD)
  { "a name alone", case_name_alone },
#else
  { "join by name", case_join_by_name },
  { "join retried", case_join_retried },
  { "a scan's end lost", case_scan_end_lost },
  { "no scan once joined or kept off", case_no_scan_after },
  { "a scan does not start", case_scan_does_not_start },
#endif
};

int main(void)
{
  int failed = 0;
  for (size_t i = 0; i < sizeof CASES / sizeof CASES[0]; i++) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      CASES[i].run();
      exit(0);
    }
    int status = 1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      printf("FAIL: %s\n", CASES[i].name);
      failed++;
    }
  }
#if defined(NODESCALE_SECURE_BUILD)
  printf("net_thread_ot (secure): %s\n", failed == 0 ? "ok" : "FAILED");
#else
  printf("net_thread_ot: %s\n", failed == 0 ? "ok" : "FAILED");
#endif
  return failed != 0;
}
