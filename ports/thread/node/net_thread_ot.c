// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Thread on the node's own chip: net_port.h straight over OpenThread, for a
 * board whose one SoC runs both the node core and Thread. It exports what
 * net_thread_link.c exports, so net_thread_mesh.c and the rest of the core
 * are the same on either.
 *
 * OpenThread runs in its own task (the SDK's RTOS adaptation); every call into
 * it here holds the stack mutex. Datagrams arrive in the stack task and are
 * copied into a small ring the application task drains, since a receive
 * callback runs in the application task.
 */

#include "net_thread_link.h"
#include "net_thread_ot.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <openthread/dataset.h>
#include <openthread/instance.h>
#include <openthread/ip6.h>
#include <openthread/link.h>
#include <openthread/message.h>
#include <openthread/thread.h>
#include <openthread/udp.h>
#include <openthread/platform/radio.h>
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
#include <openthread/thread_ftd.h>
#endif

#include "app.h"
#include "app_log.h"
#include "coproc_link.h"
#include "core_port.h"
#include "em_assert.h"
#include "sl_ot_rtos_adaptation.h"
#include "tx_power.h"

// Datagrams received and not yet read, 1,280 bytes each. The coprocessor keeps
// 4 (wp2_mg24_app/svc_net.c) to cover the time a datagram waits for the serial
// link to the main chip; here the core's own task reads them, so 2 is enough
// and saves 2.5 KB of RAM. A board may set more.
#ifndef NET_THREAD_OT_RX_SLOTS
#define NET_THREAD_OT_RX_SLOTS  2
#endif
#ifndef NET_THREAD_OT_MAX_DATAGRAM
#define NET_THREAD_OT_MAX_DATAGRAM  1280
#endif
#define LINK_RECHECK_MS        5000U
#define REDISCOVER_AFTER_MS    (3U * 60U * 1000U)
#define DISCOVER_RETRY_MS      (30U * 1000U)
// Joining by name with no scan running for longer than that wait: the event
// that ended the scan, or the retry's, did not fit AppMain's queue. Scan again.
#define DISCOVER_LOST_MS       (DISCOVER_RETRY_MS + 15U * 1000U)
#define RLOC16_NONE            0xFFFEU
#define ALOC16_FIRST           0xfc00U
#define ALOC16_LEADER          0xfc00U

typedef enum { JOIN_IDLE, JOIN_DISCOVERING, JOIN_ATTACHING } join_state_t;

struct net_udp {
  bool in_use;
  bool open;
  uint32_t generation;
  otUdpSocket sock;
  uint16_t port;
  uint8_t hop_limit;
  net_udp_rx_cb_t rx_cb;
  void *ctx;
};

typedef struct {
  uint8_t handle;
  uint32_t generation;
  net_addr_t src;
  uint16_t src_port;
  uint8_t hop_limit;
  uint16_t len;
  uint8_t data[NET_THREAD_OT_MAX_DATAGRAM];
} rx_slot_t;

static otInstance *s_instance;
static struct net_udp s_udp[COPROC_LINK_MAX_UDP];
static rx_slot_t s_rx[NET_THREAD_OT_RX_SLOTS];
static atomic_uint s_rx_head;
static atomic_uint s_rx_tail;
static atomic_bool s_rx_drain_posted;
static atomic_uint s_rx_dropped;
static uint32_t s_tx_failed;

static char s_name[COPROC_LINK_THREAD_NAME_MAX + 1];
static uint8_t s_dataset[COPROC_LINK_DATASET_MAX];
static size_t s_dataset_len;
static join_state_t s_join;
static uint32_t s_discover_seq;
static uint64_t s_detached_since_ms;
#if !defined(NODESCALE_SECURE_BUILD)
static bool s_discover_all;          // this pass scans the rest of the band
static uint64_t s_no_scan_since_ms;  // joining by name with no scan running; 0: one is
static bool s_found;
static otActiveScanResult s_best;
#endif

static net_link_cb_t s_link_cb;
static void *s_link_ctx;
static net_link_state_t s_link = NET_LINK_DOWN;
static bool s_lost;
static atomic_bool s_link_check_posted;

static inline void lock(void)
{
  sl_ot_rtos_acquire_stack_mutex();
}

static inline void unlock(void)
{
  sl_ot_rtos_release_stack_mutex();
}

// Called by the SDK's sl_ot_init() in the stack task's start-up.
void sl_ot_create_instance(void)
{
  s_instance = otInstanceInitSingle();
  EFM_ASSERT(s_instance != NULL);
}

// ---------------------------------------------------------------- link state

static net_link_state_t read_link_state(void)
{
  if (s_join == JOIN_IDLE) {
    return NET_LINK_DOWN;
  }
  if (s_join == JOIN_DISCOVERING) {
    return NET_LINK_JOINING;
  }
  switch (otThreadGetDeviceRole(s_instance)) {
    case OT_DEVICE_ROLE_CHILD:
    case OT_DEVICE_ROLE_ROUTER:
      return NET_LINK_UP;
    case OT_DEVICE_ROLE_LEADER:
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
    {
      unsigned routers = 0;
      uint8_t max_id = otThreadGetMaxRouterId(s_instance);
      for (uint16_t id = 0; id <= max_id && routers < 2; id++) {
        otRouterInfo info;
        if (otThreadGetRouterInfo(s_instance, id, &info) == OT_ERROR_NONE && info.mAllocated) {
          routers++;
        }
      }
      return routers >= 2 ? NET_LINK_UP : NET_LINK_ROUTING;
    }
#else
      return NET_LINK_ROUTING;
#endif
    default:
      return NET_LINK_JOINING;
  }
}

#if !defined(NODESCALE_SECURE_BUILD)
static void begin_discovery(bool all);
#endif

static void link_check(void *arg)
{
  (void)arg;
  atomic_store(&s_link_check_posted, false);
  lock();
  net_link_state_t state = read_link_state();
#if !defined(NODESCALE_SECURE_BUILD)
  bool scanning = otThreadIsDiscoverInProgress(s_instance);
#endif
  unlock();
  uint64_t now = get_system_time_ms();
  if (s_join == JOIN_ATTACHING && state != NET_LINK_UP && state != NET_LINK_ROUTING) {
    if (s_detached_since_ms == 0) {
      s_detached_since_ms = now;
    }
#if !defined(NODESCALE_SECURE_BUILD)
    else if (s_dataset_len == 0 && now - s_detached_since_ms >= REDISCOVER_AFTER_MS) {
      app_log_info("Thread: detached %lu s, scanning for \"%s\" again\n",
                   (unsigned long)((now - s_detached_since_ms) / 1000U), s_name);
      begin_discovery(false);
      state = NET_LINK_JOINING;
    }
#endif
  } else {
    s_detached_since_ms = 0;
  }
#if !defined(NODESCALE_SECURE_BUILD)
  if (s_join != JOIN_DISCOVERING || scanning) {
    s_no_scan_since_ms = 0;
  } else if (s_no_scan_since_ms == 0) {
    s_no_scan_since_ms = now;
  } else if (now - s_no_scan_since_ms >= DISCOVER_LOST_MS) {
    app_log_info("Thread: no scan for %lu s, scanning for \"%s\" again\n",
                 (unsigned long)((now - s_no_scan_since_ms) / 1000U), s_name);
    begin_discovery(false);
  }
#endif
  bool rejoined = false;
  if (state == NET_LINK_UP) {
    rejoined = s_lost;
    s_lost = false;
  } else if (s_link == NET_LINK_UP) {
    s_lost = true;
  }
  if (state == s_link && !rejoined) {
    return;
  }
  app_log_info("Thread: link %d -> %d%s\n", (int)s_link, (int)state, rejoined ? " (rejoined)" : "");
  s_link = state;
  if (s_link_cb != NULL) {
    s_link_cb(state, rejoined, s_link_ctx);
  }
}

static void post_link_check(void)
{
  if (!atomic_exchange(&s_link_check_posted, true)) {
    if (!post_event_handler(link_check, NULL)) {
      atomic_store(&s_link_check_posted, false);
    }
  }
}

static void rx_drain(void *arg);

// The core's task, every LINK_RECHECK_MS: also what a refused post left undone.
static void link_tick(void *arg)
{
  (void)arg;
  rx_drain(NULL);
  post_link_check();
}

static void sync_radio_frame_counter(void)
{
  otPlatRadioSetMacFrameCounterIfLarger(s_instance, otLinkGetFrameCounter(s_instance));
}

static void ot_state_changed(otChangedFlags flags, void *ctx)
{
  (void)ctx;
  if (flags & OT_CHANGED_NETWORK_KEY) {
    sync_radio_frame_counter();
  }
  post_link_check();
}

// ------------------------------------------------------------------- joining

static otError enable_thread(void)
{
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
  otLinkModeConfig mode = { .mRxOnWhenIdle = true, .mDeviceType = true, .mNetworkData = true };
#else
  otLinkModeConfig mode = { .mRxOnWhenIdle = true, .mDeviceType = false, .mNetworkData = false };
#endif
  otError err = otThreadSetLinkMode(s_instance, mode);
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
  if (err == OT_ERROR_NONE) {
    err = otThreadSetRouterEligible(s_instance, true);
  }
#endif
  if (err == OT_ERROR_NONE && !otIp6IsEnabled(s_instance)) {
    err = otIp6SetEnabled(s_instance, true);
  }
  if (err == OT_ERROR_NONE) {
    err = otThreadSetEnabled(s_instance, true);
  }
  return err;
}

#if !defined(NODESCALE_SECURE_BUILD)
// The join by name, which builds its dataset with the public default key
// (COPROC_LINK_THREAD_DEFAULT_KEY), as the coprocessor's does
// (wp2_mg24_app/svc_net.c). A secure build has none of it: it joins only with
// the dataset typed at USB (`thread join`).

static bool stored_matches_name(void)
{
  otOperationalDataset ds;
  if (otDatasetGetActive(s_instance, &ds) != OT_ERROR_NONE) {
    return false;
  }
  return ds.mComponents.mIsNetworkNamePresent && ds.mComponents.mIsNetworkKeyPresent &&
         ds.mComponents.mIsChannelPresent && ds.mComponents.mIsPanIdPresent &&
         strncmp(ds.mNetworkName.m8, s_name, sizeof ds.mNetworkName.m8) == 0;
}

static void discover_cb(otActiveScanResult *result, void *ctx);

static void discover_retry(void *arg)
{
  if ((uint32_t)(uintptr_t)arg == s_discover_seq && s_join == JOIN_DISCOVERING) {
    begin_discovery(false);
  }
}

static void begin_discovery(bool all)
{
  s_join = JOIN_DISCOVERING;
  s_discover_all = all;
  s_found = false;
  s_no_scan_since_ms = 0;
  s_discover_seq++;
  uint32_t mask = all ? (COPROC_LINK_THREAD_ALL_CHANNELS & ~COPROC_LINK_THREAD_CHANNELS) : COPROC_LINK_THREAD_CHANNELS;
  lock();
  if (otThreadGetDeviceRole(s_instance) != OT_DEVICE_ROLE_DISABLED) {
    (void)otThreadSetEnabled(s_instance, false);
  }
  otError err = otIp6IsEnabled(s_instance) ? OT_ERROR_NONE : otIp6SetEnabled(s_instance, true);
  if (err == OT_ERROR_NONE) {
    err = otThreadDiscover(s_instance, mask, 0xFFFF, false, false, discover_cb, NULL);
  }
  unlock();
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_WARNING, "Thread: discovery did not start (%d), retrying\n", (int)err);
    post_event_handler_delayed(discover_retry, (void *)(uintptr_t)s_discover_seq, DISCOVER_RETRY_MS);
  } else {
    app_log_info("Thread: scanning %s for \"%s\"\n", all ? "the band" : "channels 15, 20, 25", s_name);
  }
  post_link_check();
}

static void discover_done(void *arg)
{
  if ((uint32_t)(uintptr_t)arg != s_discover_seq || s_join != JOIN_DISCOVERING) {
    return;
  }
  if (!s_found) {
    if (!s_discover_all) {
      begin_discovery(true);
    } else {
      app_log_info("Thread: \"%s\" not heard; scanning again in %lu s\n", s_name,
                   (unsigned long)(DISCOVER_RETRY_MS / 1000U));
      post_event_handler_delayed(discover_retry, (void *)(uintptr_t)s_discover_seq, DISCOVER_RETRY_MS);
    }
    return;
  }
  otOperationalDataset ds;
  memset(&ds, 0, sizeof ds);
  static const uint8_t key[] = COPROC_LINK_THREAD_DEFAULT_KEY;
  static const uint8_t prefix[] = COPROC_LINK_THREAD_MESH_LOCAL_PREFIX;
  memcpy(ds.mNetworkKey.m8, key, sizeof key);
  memcpy(ds.mMeshLocalPrefix.m8, prefix, sizeof prefix);
  memcpy(ds.mNetworkName.m8, s_best.mNetworkName.m8, sizeof ds.mNetworkName.m8);
  ds.mExtendedPanId = s_best.mExtendedPanId;
  ds.mPanId = s_best.mPanId;
  ds.mChannel = s_best.mChannel;
  ds.mComponents.mIsNetworkKeyPresent = true;
  ds.mComponents.mIsMeshLocalPrefixPresent = true;
  ds.mComponents.mIsNetworkNamePresent = true;
  ds.mComponents.mIsExtendedPanIdPresent = true;
  ds.mComponents.mIsPanIdPresent = true;
  ds.mComponents.mIsChannelPresent = true;
  lock();
  otError err = otDatasetSetActive(s_instance, &ds);
  if (err == OT_ERROR_NONE) {
    sync_radio_frame_counter();
    err = enable_thread();
  }
  unlock();
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_WARNING, "Thread: \"%s\" found but did not start (%d), retrying\n", s_name, (int)err);
    post_event_handler_delayed(discover_retry, (void *)(uintptr_t)s_discover_seq, DISCOVER_RETRY_MS);
    return;
  }
  app_log_info("Thread: \"%s\" on channel %u, PAN 0x%04x; attaching\n", s_name, s_best.mChannel, s_best.mPanId);
  s_join = JOIN_ATTACHING;
  s_detached_since_ms = 0;
  post_link_check();
}

static void discover_cb(otActiveScanResult *result, void *ctx)
{
  (void)ctx;
  if (result == NULL) {
    (void)post_event_handler(discover_done, (void *)(uintptr_t)s_discover_seq);
    return;
  }
  if (strncmp(result->mNetworkName.m8, s_name, sizeof result->mNetworkName.m8) != 0) {
    return;
  }
  if (!s_found || result->mRssi > s_best.mRssi) {
    s_best = *result;
    s_found = true;
  }
}
#endif   // !NODESCALE_SECURE_BUILD

static void start_thread(void)
{
  s_discover_seq++;
  if (s_dataset_len > 0) {
    otOperationalDatasetTlvs tlvs;
    memcpy(tlvs.mTlvs, s_dataset, s_dataset_len);
    tlvs.mLength = (uint8_t)s_dataset_len;
    lock();
    (void)otThreadSetEnabled(s_instance, false);
    otError err = otDatasetSetActiveTlvs(s_instance, &tlvs);
    if (err == OT_ERROR_NONE) {
      sync_radio_frame_counter();
      err = enable_thread();
    }
    unlock();
    memset(&tlvs, 0, sizeof tlvs);   // the network key: no copy left on the stack
    if (err != OT_ERROR_NONE) {
      app_log_level(APP_LOG_LEVEL_ERROR, "Thread: dataset refused (%d)\n", (int)err);
    } else {
      app_log_info("Thread: attaching with the dataset given\n");
      s_join = JOIN_ATTACHING;
      s_detached_since_ms = 0;
    }
    post_link_check();
    return;
  }
#if !defined(NODESCALE_SECURE_BUILD)
  lock();
  bool stored = stored_matches_name();
  otError err = stored ? enable_thread() : OT_ERROR_NONE;
  unlock();
  if (stored && err == OT_ERROR_NONE) {
    app_log_info("Thread: rejoining \"%s\"\n", s_name);
    s_join = JOIN_ATTACHING;
    s_detached_since_ms = 0;
    post_link_check();
  } else {
    begin_discovery(false);
  }
#endif
}

// ----------------------------------------------------------------------- UDP

static void rx_drain(void *arg)
{
  (void)arg;
  atomic_store(&s_rx_drain_posted, false);
  for (;;) {
    unsigned head = atomic_load(&s_rx_head);
    if (head == atomic_load(&s_rx_tail)) {
      return;
    }
    rx_slot_t *slot = &s_rx[head % NET_THREAD_OT_RX_SLOTS];
    struct net_udp *udp = &s_udp[slot->handle];
    if (udp->in_use && udp->generation == slot->generation && udp->rx_cb != NULL) {
      udp->rx_cb(udp, &slot->src, slot->src_port, slot->data, slot->len, slot->hop_limit, udp->ctx);
    }
    atomic_store(&s_rx_head, head + 1);
  }
}

// Have the application task empty the ring, unless it is already asked to.
static void post_rx_drain(void)
{
  if (!atomic_exchange(&s_rx_drain_posted, true)) {
    if (!post_event_handler(rx_drain, NULL)) {
      atomic_store(&s_rx_drain_posted, false);
    }
  }
}

// Stack task, lock held: copy the datagram out; OpenThread frees it after.
// One that is dropped asks for the drain too, in case an earlier post failed.
static void ot_udp_rx(void *ctx, otMessage *msg, const otMessageInfo *info)
{
  struct net_udp *udp = ctx;
  uint16_t offset = otMessageGetOffset(msg);
  uint16_t len = otMessageGetLength(msg) - offset;
  unsigned tail = atomic_load(&s_rx_tail);
  if (len > NET_THREAD_OT_MAX_DATAGRAM || tail - atomic_load(&s_rx_head) == NET_THREAD_OT_RX_SLOTS) {
    atomic_fetch_add(&s_rx_dropped, 1);
    post_rx_drain();
    return;
  }
  rx_slot_t *slot = &s_rx[tail % NET_THREAD_OT_RX_SLOTS];
  slot->handle = (uint8_t)(udp - s_udp);
  slot->generation = udp->generation;
  memcpy(slot->src.bytes, info->mPeerAddr.mFields.m8, sizeof slot->src.bytes);
  slot->src_port = info->mPeerPort;
  slot->hop_limit = info->mHopLimit;
  slot->len = otMessageRead(msg, offset, slot->data, len);
  atomic_store(&s_rx_tail, tail + 1);
  post_rx_drain();
}

static int open_socket(struct net_udp *udp)
{
  memset(&udp->sock, 0, sizeof udp->sock);
  if (otUdpOpen(s_instance, &udp->sock, ot_udp_rx, udp) != OT_ERROR_NONE) {
    return -1;
  }
  udp->open = true;
  if (udp->port != 0) {
    otSockAddr name;
    memset(&name, 0, sizeof name);
    name.mPort = udp->port;
    if (otUdpBind(s_instance, &udp->sock, &name, OT_NETIF_THREAD_INTERNAL) != OT_ERROR_NONE) {
      (void)otUdpClose(s_instance, &udp->sock);
      udp->open = false;
      return -1;
    }
  }
  return 0;
}

static void close_socket(struct net_udp *udp)
{
  if (udp->open) {
    (void)otUdpClose(s_instance, &udp->sock);
    udp->open = false;
  }
  udp->generation++;
}

// ------------------------------------------------------------------ net_port

static int port_init(net_link_cb_t link_cb, void *ctx)
{
  if (s_name[0] == '\0' && s_dataset_len == 0) {
#if defined(NODESCALE_SECURE_BUILD)
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: no dataset: a secure build joins only with thread join\n");
#else
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: no network configured\n");
#endif
    return -1;
  }
  s_link_cb = link_cb;
  s_link_ctx = ctx;
  lock();
  (void)otSetStateChangedCallback(s_instance, ot_state_changed, NULL);
  unlock();
  register_periodic_event(link_tick, LINK_RECHECK_MS);
  start_thread();
  return 0;
}

static net_link_state_t port_link_state(void)
{
  return s_link;
}

static bool port_is_routable(void)
{
  return s_link == NET_LINK_UP;
}

static void port_get_eui64(uint8_t eui64[8])
{
  otExtAddress addr;
  lock();
  otLinkGetFactoryAssignedIeeeEui64(s_instance, &addr);
  unlock();
  memcpy(eui64, addr.m8, 8);
}

static net_udp_t port_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx)
{
  for (int i = 0; i < COPROC_LINK_MAX_UDP; i++) {
    struct net_udp *udp = &s_udp[i];
    if (!udp->in_use) {
      udp->in_use = true;
      udp->port = port;
      udp->hop_limit = hop_limit;
      udp->rx_cb = rx_cb;
      udp->ctx = ctx;
      lock();
      int rc = open_socket(udp);
      unlock();
      if (rc != 0) {
        udp->in_use = false;
        core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: UDP port %u did not open\n", (unsigned)port);
        return NULL;
      }
      return udp;
    }
  }
  core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: no free UDP endpoint\n");
  return NULL;
}

static int port_udp_reopen(net_udp_t udp)
{
  if (udp == NULL || !udp->in_use) {
    return -1;
  }
  lock();
  close_socket(udp);
  int rc = open_socket(udp);
  unlock();
  return rc;
}

static void port_udp_close(net_udp_t udp)
{
  if (udp == NULL || !udp->in_use) {
    return;
  }
  lock();
  close_socket(udp);
  unlock();
  udp->in_use = false;
}

static int port_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t dst_port,
                           const uint8_t *data, size_t len)
{
  if (udp == NULL || !udp->in_use || dst == NULL || data == NULL || len == 0 || len > NET_THREAD_OT_MAX_DATAGRAM) {
    return -1;
  }
  bool sent = false;
  lock();
  if (udp->open) {
    otMessage *msg = otUdpNewMessage(s_instance, NULL);
    if (msg != NULL && otMessageAppend(msg, data, (uint16_t)len) == OT_ERROR_NONE) {
      otMessageInfo info;
      memset(&info, 0, sizeof info);
      memcpy(info.mPeerAddr.mFields.m8, dst->bytes, 16);
      info.mPeerPort = dst_port;
      info.mHopLimit = udp->hop_limit;
      if (otUdpSend(s_instance, &udp->sock, msg, &info) == OT_ERROR_NONE) {
        msg = NULL;
        sent = true;
      }
    }
    if (msg != NULL) {
      otMessageFree(msg);
    }
  }
  unlock();
  if (!sent) {
    s_tx_failed++;
    return -1;
  }
  return 0;
}

const net_port_ops_t net_thread_link_port = {
  .name = "thread",
  .init = port_init,
  .link_state = port_link_state,
  .is_routable = port_is_routable,
  .get_eui64 = port_get_eui64,
  .udp_open = port_udp_open,
  .udp_reopen = port_udp_reopen,
  .udp_close = port_udp_close,
  .udp_sendto = port_udp_sendto,
};

void net_thread_link_configure(const net_thread_link_config_t *config)
{
  memset(s_name, 0, sizeof s_name);
#if !defined(NODESCALE_SECURE_BUILD)
  // A secure build never joins by name, which would use the public default
  // key. It needs the dataset typed at USB (`thread join`).
  if (config->network_name != NULL) {
    strncpy(s_name, config->network_name, COPROC_LINK_THREAD_NAME_MAX);
  }
#endif
  s_dataset_len = 0;
  if (config->dataset != NULL && config->dataset_len <= sizeof s_dataset) {
    memcpy(s_dataset, config->dataset, config->dataset_len);
    s_dataset_len = config->dataset_len;
  }
}

void net_thread_link_keep_off(void)
{
  s_join = JOIN_IDLE;
  lock();
  (void)otThreadSetEnabled(s_instance, false);
  unlock();
}

// ------------------------------------------------------------- where it sits

static bool rloc16_from_address(const otIp6Address *addr, uint16_t *rloc16)
{
  static const uint8_t rloc_iid[6] = { 0x00, 0x00, 0x00, 0xff, 0xfe, 0x00 };
  if (memcmp(&addr->mFields.m8[8], rloc_iid, sizeof rloc_iid) != 0) {
    return false;
  }
  *rloc16 = (uint16_t)((addr->mFields.m8[14] << 8) | addr->mFields.m8[15]);
  return true;
}

static uint16_t find_border_router(const otIp6Address *target)
{
  uint16_t rloc16;
  if (rloc16_from_address(target, &rloc16)) {
    if (rloc16 < ALOC16_FIRST) {
      return rloc16;
    }
    otIp6Address leader;
    if (rloc16 != ALOC16_LEADER || otThreadGetLeaderRloc(s_instance, &leader) != OT_ERROR_NONE ||
        !rloc16_from_address(&leader, &rloc16)) {
      return RLOC16_NONE;
    }
    return rloc16;
  }
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
  otCacheEntryIterator it;
  otCacheEntryInfo entry;
  memset(&it, 0, sizeof it);
  while (otThreadGetNextCacheEntry(s_instance, &entry, &it) == OT_ERROR_NONE) {
    if ((entry.mState == OT_CACHE_ENTRY_STATE_CACHED || entry.mState == OT_CACHE_ENTRY_STATE_SNOOPED) &&
        otIp6IsAddressEqual(&entry.mTarget, target)) {
      return entry.mRloc16;
    }
  }
#endif
  return RLOC16_NONE;
}

static uint8_t margin_of(int8_t rssi)
{
  int margin = (int)rssi - (int)otPlatRadioGetReceiveSensitivity(s_instance);
  return (uint8_t)(margin < 0 ? 0 : (margin > 254 ? 254 : margin));
}

void net_thread_link_read_state(const net_addr_t *gateway, net_thread_link_state_cb_t cb, void *ctx)
{
  net_thread_link_state_t st;
  memset(&st, 0, sizeof st);
  st.rloc16 = RLOC16_NONE;
  st.up_rloc16 = RLOC16_NONE;
  st.path_cost = NET_THREAD_LINK_UNKNOWN;
  st.up_rssi = NET_THREAD_LINK_RSSI_NONE;
  st.up_margin = NET_THREAD_LINK_UNKNOWN;
  st.br_rloc16 = RLOC16_NONE;
  lock();
  otDeviceRole role = otThreadGetDeviceRole(s_instance);
  st.role = (uint8_t)role;
  memcpy(st.ext_addr, otLinkGetExtendedAddress(s_instance)->m8, 8);
  bool attached = role == OT_DEVICE_ROLE_CHILD || role == OT_DEVICE_ROLE_ROUTER || role == OT_DEVICE_ROLE_LEADER;
  if (attached) {
    st.rloc16 = otThreadGetRloc16(s_instance);
    if (gateway != NULL) {
      otIp6Address gw;
      memcpy(gw.mFields.m8, gateway->bytes, 16);
      st.br_rloc16 = find_border_router(&gw);
    }
    if (role == OT_DEVICE_ROLE_CHILD) {
      otRouterInfo parent;
      if (otThreadGetParentInfo(s_instance, &parent) == OT_ERROR_NONE) {
        st.up_rloc16 = parent.mRloc16;
        memcpy(st.up_ext_addr, parent.mExtAddress.m8, 8);
        int8_t rssi;
        if (otThreadGetParentAverageRssi(s_instance, &rssi) == OT_ERROR_NONE && rssi != NET_THREAD_LINK_RSSI_NONE) {
          st.up_rssi = rssi;
          st.up_margin = margin_of(rssi);
        }
      }
    }
#if defined(OPENTHREAD_FTD) && OPENTHREAD_FTD
    if (st.br_rloc16 != RLOC16_NONE && st.br_rloc16 != st.rloc16) {
      uint16_t next_hop = RLOC16_NONE;
      uint8_t cost = NET_THREAD_LINK_UNKNOWN;
      otThreadGetNextHopAndPathCost(s_instance, st.br_rloc16, &next_hop, &cost);
      if (next_hop != RLOC16_NONE) {
        st.path_cost = cost;
        if (role != OT_DEVICE_ROLE_CHILD) {
          st.up_rloc16 = next_hop;
          otNeighborInfoIterator it = OT_NEIGHBOR_INFO_ITERATOR_INIT;
          otNeighborInfo info;
          while (otThreadGetNextNeighborInfo(s_instance, &it, &info) == OT_ERROR_NONE) {
            if (info.mRloc16 == next_hop) {
              memcpy(st.up_ext_addr, info.mExtAddress.m8, 8);
              if (info.mAverageRssi != NET_THREAD_LINK_RSSI_NONE) {
                st.up_rssi = info.mAverageRssi;
                st.up_margin = info.mLinkMargin;
              }
              break;
            }
          }
        }
      }
    }
#endif
  }
  unlock();
  st.rx_dropped = atomic_load(&s_rx_dropped);
  st.tx_failed = s_tx_failed;
  st.valid = true;
  cb(&st, ctx);
}

// -------------------------------------------------------------- neighbours

void net_thread_ot_neighbors(void)
{
  printf("\r\n| Role | RLOC16 | Age | Avg RSSI | Last RSSI | LQ In |R|D|N| Extended MAC     | Version |"
         "\r\n+------+--------+-----+----------+-----------+-------+-+-+-+------------------+---------+");
  otNeighborInfoIterator it = OT_NEIGHBOR_INFO_ITERATOR_INIT;
  for (;;) {
    // The lock for each row, not for the printing: the console may be slow.
    otNeighborInfo n;
    lock();
    otError err = otThreadGetNextNeighborInfo(s_instance, &it, &n);
    unlock();
    if (err != OT_ERROR_NONE) {
      return;
    }
    const uint8_t *mac = n.mExtAddress.m8;
    printf("\r\n| %3c  | 0x%04x | %3lu | %8d | %9d | %5u |%d|%d|%d| %02x%02x%02x%02x%02x%02x%02x%02x | %7u |",
           n.mIsChild ? 'C' : 'R', n.mRloc16, (unsigned long)n.mAge, n.mAverageRssi, n.mLastRssi, n.mLinkQualityIn,
           n.mRxOnWhenIdle, n.mFullThreadDevice, n.mFullNetworkData, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
           mac[6], mac[7], n.mVersion);
  }
}

// ------------------------------------------------------------- the radio

bool net_thread_ot_set_tx_power(int8_t dbm, int8_t *radio_dbm)
{
  if (dbm < NODE_TX_POWER_LEAST) {
    dbm = NODE_TX_POWER_LEAST;
  } else if (dbm > OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER) {
    dbm = OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER;
  }
  lock();
  otError err = otPlatRadioSetTransmitPower(s_instance, dbm);
  int8_t radio = dbm;
  if (err == OT_ERROR_NONE && otPlatRadioGetTransmitPower(s_instance, &radio) != OT_ERROR_NONE) {
    radio = dbm;
  }
  unlock();
  *radio_dbm = radio;
  return err == OT_ERROR_NONE;
}
