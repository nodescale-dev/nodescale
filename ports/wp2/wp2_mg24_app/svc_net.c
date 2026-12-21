// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The coprocessor link's net service: OpenThread served to the FG25 (svc_net.h).

#include "svc_net.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <openthread/cli.h>
#include <openthread/dataset.h>
#include <openthread/diag.h>
#include <openthread/instance.h>
#include <openthread/ip6.h>
#include <openthread/joiner.h>
#include <openthread/random_crypto.h>
#include <openthread/link.h>
#include <openthread/message.h>
#include <openthread/thread.h>
#include <openthread/thread_ftd.h>
#include <openthread/udp.h>
#include <openthread/platform/radio.h>

#include "app.h"
#include "app_log.h"
#include "em_device.h"
#include "coproc_link.h"
#include "link_server.h"
#include "nvm3_default.h"
#include "secure_zero.h"
#include "thread_pskd.h"
#include "net_port.h"
#include "sl_ot_rtos_adaptation.h"

_Static_assert(OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER == COPROC_LINK_TX_POWER_DEFAULT,
               "the coprocessor boots on, and tops out at, the node's Thread default");

// Received datagrams waiting for AppMain to send them on: each is a whole
// IPv6 datagram at most.
#define RX_SLOTS  4

// How often the link state is re-read with no state-change callback: a
// partition leader's reachability depends on the router table, which raises
// no callback of its own.
#define LINK_RECHECK_MS  5000U

// A node that joined by name and has been detached this long scans again:
// the gateway may have re-formed the network (a rename gives new PAN IDs).
#define REDISCOVER_AFTER_MS  (3U * 60U * 1000U)
// A discovery that found nothing is tried again after this long.
#define DISCOVER_RETRY_MS    (30U * 1000U)
// Thread turned off by something other than this service (the tunnelled CLI's
// `thread stop`, or `ifconfig down` before factory diagnostics) while the FG25
// still wants its network is turned back on after this long out of diagnostics
// mode. The wait leaves an operator time to type `diag start`, which needs
// Thread off.
#define RESTORE_AFTER_MS     (30U * 1000U)

#define RLOC16_NONE   0xFFFEU   // Thread's own "no short address"
#define UNKNOWN_U8    255U      // a path cost or link margin not read
#define RSSI_NONE     127       // OpenThread's own "no RSSI"

// Anycast locators start at 0xfc00, which is the leader's.
#define ALOC16_FIRST   0xfc00U
#define ALOC16_LEADER  0xfc00U

typedef enum {
  JOIN_IDLE,          // not started (or stopped): link down
  JOIN_DISCOVERING,   // an MLE discovery scan for the network's name
  JOIN_COMMISSIONING, // a joiner attempt: looking for a commissioner that admits this node
  JOIN_ATTACHING,     // Thread enabled with a dataset: attaching or attached
} join_state_t;

typedef struct {
  bool in_use;
  bool open;
  uint32_t generation;   // bumped on close: a queued datagram for an old socket is dropped
  otUdpSocket sock;
  uint16_t port;
  uint8_t hop_limit;
} udp_t;

typedef struct {
  uint8_t handle;
  uint32_t generation;
  uint8_t src[16];
  uint16_t src_port;
  uint8_t hop_limit;
  uint16_t len;
  uint8_t data[COPROC_LINK_MAX_DATAGRAM];
} rx_slot_t;

static otInstance *s_instance;

// --- joining (AppMain, except s_best and s_found, which the discovery
// callback writes in the stack task before posting discover_done)
static join_state_t s_join;
static char s_name[COPROC_LINK_THREAD_NAME_MAX + 1];
static uint8_t s_dataset[COPROC_LINK_DATASET_MAX];
static uint8_t s_dataset_len;        // 0: the network admitted to before, a joiner, or by name
static bool s_admitted;              // a commissioner admitted this node (NV_JOINED): rejoin its network
static atomic_int s_joiner_result;   // the joiner callback's error, for joiner_done
static uint32_t s_discover_seq;      // stale retry timers compare against it
#if !defined(NODESCALE_SECURE_BUILD)
static bool s_discover_all;          // this pass scans the rest of the band
static bool s_found;
static otActiveScanResult s_best;
#endif
static uint64_t s_detached_since_ms;
static uint64_t s_off_since_ms;      // Thread off, out of diagnostics, while attaching

// --- the link as the FG25 last heard it (AppMain)
static net_link_state_t s_link = NET_LINK_DOWN;
static int s_reported = NET_LINK_DOWN; // the state last sent; -1 sends the next one
static bool s_lost;
static atomic_bool s_link_check_posted;

// --- UDP (s_udp: AppMain; the rx ring: the stack task produces, AppMain consumes)
static udp_t s_udp[COPROC_LINK_MAX_UDP];
static rx_slot_t s_rx[RX_SLOTS];
static atomic_uint s_rx_head;
static atomic_uint s_rx_tail;
static atomic_bool s_rx_drain_posted;
static atomic_uint s_rx_dropped;
static uint32_t s_tx_failed;

// --- the CLI's reply in progress (under the stack mutex: the output
// callback runs in whichever task fed the CLI or in the stack task)
static struct {
  bool active;
  bool done;                         // "Done" or "Error" seen: the prompt that follows is not output
  bool truncated;
  int64_t id;
  uint32_t seq;
  size_t len;
  char out[COPROC_LINK_OT_CLI_OUT_MAX];
  char line[24];                     // the start of the line being written
  size_t line_len;
} s_cli;
static uint32_t s_cli_seq;

static inline void lock(void)
{
  sl_ot_rtos_acquire_stack_mutex();
}

static inline void unlock(void)
{
  sl_ot_rtos_release_stack_mutex();
}

// ------------------------------------------------------------ the SDK's hooks

// Called by the SDK's sl_ot_init() in the stack task's start-up.
void sl_ot_create_instance(void)
{
  s_instance = otInstanceInitSingle();
  EFM_ASSERT(s_instance != NULL);
}

static int cli_output(void *ctx, const char *format, va_list args);
static const otCliCommand s_cli_commands[2];

// Called by sl_ot_init(): the CLI writes to the link's ot_cli reply, never a
// UART, and has this image's two commands beside OpenThread's (coproc_link.h).
void sl_ot_cli_init(void)
{
  otCliInit(s_instance, cli_output, NULL);
  (void)otCliSetUserCommands(s_cli_commands, 2, NULL);
}

// The sleep driver asks whether the platform UART holds input before it lets
// the chip sleep. This image has no platform UART (CMakeLists.txt): never.
bool efr32UartIsDataReady(void)
{
  return false;
}

void svc_net_get_eui64(uint8_t eui64[8])
{
  otExtAddress addr;
  otLinkGetFactoryAssignedIeeeEui64(s_instance, &addr);
  memcpy(eui64, addr.m8, 8);
}

// ---------------------------------------------------------------- link state

/* The gateway is reachable once the node is attached to its partition. A
 * child or router is attached to someone's partition; a leader might be alone,
 * having formed a partition of its own because it heard no one (the gateway
 * down, or out of range). A leader counts as up only when its partition has
 * another router, which the gateway always is. Stack lock held. */
static net_link_state_t read_link_state(void)
{
  if (s_join == JOIN_IDLE) {
    return NET_LINK_DOWN;
  }
  if (s_join == JOIN_DISCOVERING || s_join == JOIN_COMMISSIONING) {
    return NET_LINK_JOINING;
  }
  switch (otThreadGetDeviceRole(s_instance)) {
    case OT_DEVICE_ROLE_CHILD:
    case OT_DEVICE_ROLE_ROUTER:
      return NET_LINK_UP;
    case OT_DEVICE_ROLE_LEADER: {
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
    default:
      return NET_LINK_JOINING;   // detached: looking for a parent
  }
}

#if !defined(NODESCALE_SECURE_BUILD)
static void begin_discovery(bool all);
#endif
static void begin_join(void);
static otError enable_thread(void);

static void link_check(void *arg)
{
  (void)arg;
  atomic_store(&s_link_check_posted, false);
  lock();
  net_link_state_t state = read_link_state();
  bool off = otThreadGetDeviceRole(s_instance) == OT_DEVICE_ROLE_DISABLED && !otDiagIsEnabled(s_instance);
  unlock();

  uint64_t now = get_system_time_ms();
  if (s_join == JOIN_ATTACHING && off) {
    if (s_off_since_ms == 0) {
      s_off_since_ms = now;
    } else if (now - s_off_since_ms >= RESTORE_AFTER_MS) {
      lock();
      otError err = enable_thread();
      unlock();
      app_log_info("Thread: off for %lu s; turned back on (%d)\n",
                   (unsigned long)((now - s_off_since_ms) / 1000U), (int)err);
      s_off_since_ms = 0;
    }
  } else {
    s_off_since_ms = 0;
  }
  if (s_join == JOIN_ATTACHING && state != NET_LINK_UP && state != NET_LINK_ROUTING) {
    if (s_detached_since_ms == 0) {
      s_detached_since_ms = now;
    } else if (s_dataset_len == 0 && !s_admitted && now - s_detached_since_ms >= REDISCOVER_AFTER_MS) {
      app_log_info("Thread: detached %lu s, looking for the network again\n",
                   (unsigned long)((now - s_detached_since_ms) / 1000U));
      begin_join();
      state = NET_LINK_JOINING;
    }
  } else {
    s_detached_since_ms = 0;
  }

  bool rejoined = false;
  if (state != s_link) {
    if (state == NET_LINK_UP) {
      rejoined = s_lost;
      s_lost = false;
    } else if (s_link == NET_LINK_UP) {
      s_lost = true;
    }
    app_log_info("Thread: link %d -> %d%s\n", (int)s_link, (int)state, rejoined ? " (rejoined)" : "");
    s_link = state;
  }
  if ((int)state != s_reported) {
    s_reported = (int)state;
    QCBOREncodeContext *e = link_event_begin(COPROC_LINK_LINK);
    QCBOREncode_AddInt64(e, state);
    QCBOREncode_AddBool(e, rejoined);
    link_send();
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

static void link_tick(void *arg)
{
  (void)arg;
  post_link_check();
}

// Stack lock held. A new network key zeroes the EFR32 radio's MAC frame
// counter (sli_ot_radio_security_set_mac_key) but not OpenThread's, which
// KeyManager::SetNetworkKey leaves alone and MLE goes on reporting in its
// Link Frame Counter TLV. A parent that stored that count then drops every
// frame the radio sends as a replay (a node that moves off another network
// attaches, then nothing it sends gets through) until the radio's count
// passes it. Bring the radio up to OpenThread's count.
static void sync_radio_frame_counter(void)
{
  otPlatRadioSetMacFrameCounterIfLarger(s_instance, otLinkGetFrameCounter(s_instance));
}

// Stack task, lock held: only hand the work to AppMain.
static void ot_state_changed(otChangedFlags flags, void *ctx)
{
  (void)ctx;
  if (flags & OT_CHANGED_NETWORK_KEY) {
    sync_radio_frame_counter();
  }
  post_link_check();
}

// ------------------------------------------------------------------- joining

// Stack lock held. Thread on, as a full Thread device with its receiver
// always on, able to become a router.
static otError enable_thread(void)
{
  otLinkModeConfig mode = { .mRxOnWhenIdle = true, .mDeviceType = true, .mNetworkData = true };
  otError err = otThreadSetLinkMode(s_instance, mode);
  if (err == OT_ERROR_NONE) {
    err = otThreadSetRouterEligible(s_instance, true);
  }
  if (err == OT_ERROR_NONE && !otIp6IsEnabled(s_instance)) {
    err = otIp6SetEnabled(s_instance, true);
  }
  if (err == OT_ERROR_NONE) {
    err = otThreadSetEnabled(s_instance, true);
  }
  return err;
}

// --- the joiner (MeshCoP): a commissioner on the network, given this node's
// EUI-64 and joining code, sends the network key encrypted to this node alone.

// This image's own NVM3 records, in the user key range (OpenThread's settings
// start at 0x20000). The joining code never leaves this chip but as the
// `pskd` command's output; the flag says the network OpenThread keeps is one a commissioner
// admitted this node to, so a start without a dataset rejoins it.
#define NV_PSKD    0x00001U
#define NV_JOINED  0x00002U

// The joining code: the stored one, else one made now from OpenThread's
// cryptographic random source and stored. False, @p out empty, when there is
// none: the node then cannot join as a joiner.
static bool pskd_make(char out[THREAD_PSKD_MAX + 1])
{
  uint8_t random[THREAD_PSKD_LEN];
  memset(out, 0, THREAD_PSKD_MAX + 1);
  lock();
  otError err = otRandomCryptoFillBuffer(random, sizeof random);
  unlock();
  if (err == OT_ERROR_NONE) {
    thread_pskd_make(random, out);
  }
  secure_zero(random, sizeof random);   // what the code is made from, or a failed fill's part of it
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_ERROR, "Thread: no random bytes for a joining code (%d)\n", (int)err);
    return false;
  }
  Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_PSKD, out, strlen(out) + 1);
  if (ec != ECODE_NVM3_OK) {
    secure_zero(out, THREAD_PSKD_MAX + 1);
    app_log_level(APP_LOG_LEVEL_ERROR, "Thread: the joining code was not stored (0x%lx)\n", (unsigned long)ec);
    return false;
  }
  return true;
}

static bool pskd_get(char out[THREAD_PSKD_MAX + 1])
{
  uint32_t type;
  size_t len;
  memset(out, 0, THREAD_PSKD_MAX + 1);
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_PSKD, &type, &len) == ECODE_NVM3_OK && len <= THREAD_PSKD_MAX + 1 &&
      nvm3_readData(nvm3_defaultHandle, NV_PSKD, out, len) == ECODE_NVM3_OK && thread_pskd_valid(out)) {
    return true;
  }
  return pskd_make(out);
}

static void set_admitted(bool admitted)
{
  s_admitted = admitted;
  if (admitted) {
    uint8_t one = 1;
    (void)nvm3_writeData(nvm3_defaultHandle, NV_JOINED, &one, sizeof one);
  } else {
    (void)nvm3_deleteObject(nvm3_defaultHandle, NV_JOINED);
  }
}

static void joiner_retry(void *arg)
{
  if ((uint32_t)(uintptr_t)arg == s_discover_seq && s_join == JOIN_COMMISSIONING) {
    begin_join();
  }
}

// AppMain: the attempt's end, as joiner_cb left it.
static void joiner_done(void *arg)
{
  if ((uint32_t)(uintptr_t)arg != s_discover_seq || s_join != JOIN_COMMISSIONING) {
    return;   // stopped or restarted since
  }
  otError result = (otError)atomic_load(&s_joiner_result);
  if (result == OT_ERROR_NONE) {
    lock();
    sync_radio_frame_counter();
    otError err = enable_thread();
    unlock();
    if (err == OT_ERROR_NONE) {
      app_log_info("Thread: admitted by the commissioner; attaching\n");
      set_admitted(true);
      s_join = JOIN_ATTACHING;
      s_detached_since_ms = 0;
      post_link_check();
      return;
    }
    app_log_level(APP_LOG_LEVEL_ERROR, "Thread: admitted, but Thread did not start (%d)\n", (int)err);
  } else if (result == OT_ERROR_NOT_FOUND) {
    app_log_info("Thread: no commissioner admits this node yet\n");
  } else {
    // OT_ERROR_SECURITY: a commissioner answered and the joining code did not match.
    app_log_level(APP_LOG_LEVEL_WARNING, "Thread: joiner attempt failed (%d)\n", (int)result);
  }
#if !defined(NODESCALE_SECURE_BUILD)
  if (s_name[0] != '\0') {
    begin_discovery(false);   // and the joiner again once the name is not heard
    return;
  }
#endif
  post_event_handler_delayed(joiner_retry, (void *)(uintptr_t)s_discover_seq, COPROC_LINK_JOINER_RETRY_MS);
  post_link_check();
}

// Stack task: posts the outcome to AppMain.
static void joiner_cb(otError error, void *ctx)
{
  atomic_store(&s_joiner_result, (int)error);
  (void)post_event_handler(joiner_done, ctx);
}

static void begin_joiner(void)
{
  s_join = JOIN_COMMISSIONING;
  s_discover_seq++;
  char pskd[THREAD_PSKD_MAX + 1];
  otError err = pskd_get(pskd) ? OT_ERROR_NONE : OT_ERROR_FAILED;
  lock();
  if (otThreadGetDeviceRole(s_instance) != OT_DEVICE_ROLE_DISABLED) {
    (void)otThreadSetEnabled(s_instance, false);
  }
  otJoinerStop(s_instance);
  // The joiner's discovery keeps only answers from the PAN ID the MAC holds. A dataset
  // left from an earlier network (or a discovery by name) sets one, and the commissioner's
  // network would never be heard; broadcast hears every network. Setting the PAN ID also
  // erases OpenThread's stored active and pending datasets: a joiner runs only on a node
  // with no network to keep (start_thread, and a node joined by name that has been
  // detached for REDISCOVER_AFTER_MS).
  if (err == OT_ERROR_NONE) {
    err = otLinkSetPanId(s_instance, OT_PANID_BROADCAST);
  }
  if (err == OT_ERROR_NONE && !otIp6IsEnabled(s_instance)) {
    err = otIp6SetEnabled(s_instance, true);
  }
  if (err == OT_ERROR_NONE) {
    err = otJoinerStart(s_instance, pskd, NULL, "NodeScale", "node", NULL, NULL, joiner_cb,
                        (void *)(uintptr_t)s_discover_seq);
  }
  unlock();
  secure_zero(pskd, sizeof pskd);
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_WARNING, "Thread: joiner did not start (%d), retrying\n", (int)err);
    post_event_handler_delayed(joiner_retry, (void *)(uintptr_t)s_discover_seq, COPROC_LINK_JOINER_RETRY_MS);
  } else {
    app_log_info("Thread: looking for a commissioner that admits this node\n");
  }
  post_link_check();
}

#if !defined(NODESCALE_SECURE_BUILD)
// The join by name, which builds its dataset with the public default key
// (COPROC_LINK_THREAD_DEFAULT_KEY). A secure build has none of it: see the #else.

// Stack lock held. The stored network is the one asked for by name: rejoin
// it without a scan (it persists in OpenThread's settings across resets).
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

// Stack task: one network heard, or the scan's end (NULL).
static void discover_cb(otActiveScanResult *result, void *ctx);

static void discover_retry(void *arg)
{
  if ((uint32_t)(uintptr_t)arg == s_discover_seq && s_join == JOIN_DISCOVERING) {
    begin_join();
  }
}

static void begin_discovery(bool all)
{
  s_join = JOIN_DISCOVERING;
  s_discover_all = all;
  s_found = false;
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
    return;   // stopped or restarted since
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
  // The network as heard, with the default key (COPROC_LINK_THREAD_DEFAULT_KEY):
  // a partial dataset, which the leader completes once the node attaches.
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
    sync_radio_frame_counter();   // before the attach's first MLE, not after the notifier
    err = enable_thread();
  }
  unlock();
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_ERROR, "Thread: cannot join \"%s\" (%d)\n", s_name, (int)err);
    post_event_handler_delayed(discover_retry, (void *)(uintptr_t)s_discover_seq, DISCOVER_RETRY_MS);
    return;
  }
  app_log_info("Thread: \"%s\" on channel %u, PAN 0x%04x, %d dBm; attaching\n", s_name,
               s_best.mChannel, s_best.mPanId, s_best.mRssi);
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
#else
// A secure build never joins by name: anyone can join a network formed with
// the public default key, so no secure image holds it. It joins with the
// dataset typed at the node's USB (`thread join`), or as a joiner a
// commissioner admits; handle_ot_start drops the name.
static bool stored_matches_name(void)
{
  return false;
}
#endif

// With no dataset: a joiner attempt, then (a build that joins by name) a
// discovery for the name between attempts (joiner_done). AppMain.
static void begin_join(void)
{
  begin_joiner();
}

// Stop joining and leave the network. AppMain.
static void stop_thread(void)
{
  s_join = JOIN_IDLE;
  s_discover_seq++;
  lock();
  otJoinerStop(s_instance);
  (void)otThreadSetEnabled(s_instance, false);
  unlock();
  post_link_check();
}

// Whether OpenThread holds the network a commissioner admitted this node to.
// Until the first attach the joiner has stored only the network key, PAN ID and
// channel (otDatasetIsCommissioned is false then), and that is enough to attach.
// Stack lock held.
static bool admitted_network_stored(void)
{
  otOperationalDataset ds;
  bool held = otDatasetGetActive(s_instance, &ds) == OT_ERROR_NONE && ds.mComponents.mIsNetworkKeyPresent &&
              ds.mComponents.mIsPanIdPresent && ds.mComponents.mIsChannelPresent;
  // The network key: no copy left on the stack. A memset of a local read no more is
  // a dead store the compiler may drop; secure_zero's stores it keeps.
  secure_zero(&ds, sizeof ds);
  return held;
}

static int start_thread(void)
{
  s_discover_seq++;
  lock();
  otJoinerStop(s_instance);
  unlock();
  if (s_dataset_len > 0) {
    otOperationalDatasetTlvs tlvs;
    memcpy(tlvs.mTlvs, s_dataset, s_dataset_len);
    tlvs.mLength = s_dataset_len;
    lock();
    (void)otThreadSetEnabled(s_instance, false);
    otError err = otDatasetSetActiveTlvs(s_instance, &tlvs);
    if (err == OT_ERROR_NONE) {
      sync_radio_frame_counter();
      err = enable_thread();
    }
    unlock();
    secure_zero(&tlvs, sizeof tlvs);  // the network key: no copy left on the stack
    if (err != OT_ERROR_NONE) {
      app_log_level(APP_LOG_LEVEL_ERROR, "Thread: dataset refused (%d)\n", (int)err);
      return COPROC_LINK_E_STACK;
    }
    app_log_info("Thread: attaching with the dataset given\n");
    set_admitted(false);   // the typed network replaces an admitted one
    s_join = JOIN_ATTACHING;
    s_detached_since_ms = 0;
    post_link_check();
    return COPROC_LINK_OK;
  }
  lock();
  // The network a commissioner admitted this node to, which OpenThread keeps;
  // else, joining by name, the one of that name it joined before.
  bool stored = (s_admitted && admitted_network_stored()) || stored_matches_name();
  otError err = stored ? enable_thread() : OT_ERROR_NONE;
  unlock();
  if (stored && err == OT_ERROR_NONE) {
    app_log_info("Thread: rejoining the network it joined before\n");
    s_join = JOIN_ATTACHING;
    s_detached_since_ms = 0;
    post_link_check();
  } else {
    begin_join();
  }
  return COPROC_LINK_OK;
}

static void handle_ot_start(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  char name[COPROC_LINK_THREAD_NAME_MAX + 2];
  coproc_link_get_text(args, name, sizeof name);
  UsefulBufC dataset = coproc_link_get_bytes(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
#if defined(NODESCALE_SECURE_BUILD)
  name[0] = '\0';   // no name join in a secure build: see stored_matches_name
#endif
  if (dataset.len > sizeof s_dataset || strlen(name) > COPROC_LINK_THREAD_NAME_MAX) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  bool same = s_join != JOIN_IDLE && dataset.len == s_dataset_len &&
              (dataset.len > 0 ? memcmp(dataset.ptr, s_dataset, dataset.len) == 0 : strcmp(name, s_name) == 0);
  if (same) {
    link_reply(id, COPROC_LINK_OK);
    s_reported = -1;   // tell the FG25 where things stand
    post_link_check();
    return;
  }
  strcpy(s_name, dataset.len > 0 ? "" : name);
  memcpy(s_dataset, dataset.ptr, dataset.len);
  s_dataset_len = (uint8_t)dataset.len;
  link_reply(id, start_thread());
}

// ------------------------------------------------------------------- the CLI

// `pskd [new]`: the joining code, made the first time. Run by otCliInputLine
// in AppMain (handle_ot_cli), the stack lock held; the lock is recursive.
static otError cli_pskd(void *ctx, uint8_t argc, char *argv[])
{
  (void)ctx;
  bool fresh = argc == 1 && strcmp(argv[0], "new") == 0;
  if (argc > 1 || (argc == 1 && !fresh)) {
    return OT_ERROR_INVALID_ARGS;
  }
  char pskd[THREAD_PSKD_MAX + 1];
  bool ok = fresh ? pskd_make(pskd) : pskd_get(pskd);
  if (ok) {
    otCliOutputFormat("%s\r\n", pskd);   // into s_cli.out, which cli_finish clears once sent
  }
  secure_zero(pskd, sizeof pskd);
  return ok ? OT_ERROR_NONE : OT_ERROR_FAILED;
}

// After `forget`, on a node that was on Thread: start again as ot_start last
// asked, with the dataset it was given, else as a joiner. AppMain.
static void rejoin_after_forget(void *arg)
{
  (void)arg;
  if (s_join == JOIN_IDLE) {
    (void)start_thread();
  }
}

// `forget`: leave the network and forget the one a commissioner admitted this
// node to. A node that was on Thread starts again at once: with the dataset the
// FG25 gave it, else as a joiner; one that was not, at its next start. AppMain,
// lock held.
static otError cli_forget(void *ctx, uint8_t argc, char *argv[])
{
  (void)ctx;
  (void)argv;
  if (argc != 0) {
    return OT_ERROR_INVALID_ARGS;
  }
  bool was_on_thread = s_join != JOIN_IDLE;
  stop_thread();
  otError err = otInstanceErasePersistentInfo(s_instance);
  if (err == OT_ERROR_NONE) {
    set_admitted(false);
    if (was_on_thread) {
      (void)post_event_handler(rejoin_after_forget, NULL);
    }
  }
  return err;
}

static const otCliCommand s_cli_commands[2] = {
  { "pskd", cli_pskd },
  { "forget", cli_forget },
};

// Stack lock held. Watch the lines going by for the one that ends a command.
static bool cli_scan(const char *text, size_t len)
{
  bool done = false;
  for (size_t i = 0; i < len; i++) {
    char c = text[i];
    if (c == '\n') {
      s_cli.line[s_cli.line_len] = '\0';
      if (strncmp(s_cli.line, "Done", 4) == 0 || strncmp(s_cli.line, "Error ", 6) == 0) {
        done = true;
      }
      s_cli.line_len = 0;
    } else if (c != '\r' && s_cli.line_len < sizeof s_cli.line - 1) {
      s_cli.line[s_cli.line_len++] = c;
    }
  }
  return done;
}

static void cli_finish(void *arg);

static int cli_output(void *ctx, const char *format, va_list args)
{
  (void)ctx;
  if (!s_cli.active || s_cli.done) {
    return 0;   // the CLI's prompt, or late async results after the command finished
  }
  char scratch[64];
  va_list copy;
  va_copy(copy, args);
  size_t space = sizeof s_cli.out - s_cli.len;
  int n = vsnprintf(s_cli.out + s_cli.len, space, format, args);
  bool done;
  if (n < 0) {
    va_end(copy);
    return 0;
  }
  if ((size_t)n < space) {
    done = cli_scan(s_cli.out + s_cli.len, (size_t)n);
    s_cli.len += (size_t)n;
  } else {
    // Out of room: keep what fits, and still find the command's end.
    s_cli.truncated = true;
    s_cli.len = sizeof s_cli.out - 1;
    int m = vsnprintf(scratch, sizeof scratch, format, copy);
    done = m > 0 && cli_scan(scratch, (size_t)m < sizeof scratch ? (size_t)m : sizeof scratch - 1);
  }
  va_end(copy);
  if (done) {
    s_cli.done = true;
    (void)post_event_handler(cli_finish, (void *)(uintptr_t)s_cli.seq);
  }
  return n;
}

// The command finished, or its time ran out: reply with what it wrote.
static void cli_finish(void *arg)
{
  lock();
  if (!s_cli.active || s_cli.seq != (uint32_t)(uintptr_t)arg) {
    unlock();
    return;
  }
  s_cli.active = false;
  QCBOREncodeContext *e = link_reply_begin(s_cli.id, COPROC_LINK_OK);
  QCBOREncode_AddText(e, (UsefulBufC){ s_cli.out, s_cli.len });
  QCBOREncode_AddBool(e, s_cli.truncated);
  // The output is in the reply now: none of it (a joining code, say) stays here.
  // The link clears its own copies once the frame is sent (coproc_link_send).
  secure_zero(s_cli.out, sizeof s_cli.out);
  secure_zero(s_cli.line, sizeof s_cli.line);
  s_cli.len = 0;
  s_cli.line_len = 0;
  unlock();
  link_send();
}

static void handle_ot_cli(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  char line[COPROC_LINK_OT_CLI_LINE_MAX + 1];
  coproc_link_get_text(args, line, sizeof line);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  lock();
  if (s_cli.active) {
    unlock();
    link_reply(id, COPROC_LINK_E_BUSY);
    return;
  }
  s_cli.active = true;
  s_cli.done = false;
  s_cli.truncated = false;
  s_cli.id = id;
  s_cli.seq = ++s_cli_seq;
  s_cli.len = 0;
  s_cli.line_len = 0;
  otCliInputLine(line);
  uint32_t seq = s_cli.seq;
  unlock();
  post_event_handler_delayed(cli_finish, (void *)(uintptr_t)seq, COPROC_LINK_OT_CLI_TIMEOUT_MS);
}

// --------------------------------------------------------------- mesh state

// Stack lock held. The RLOC16 an RLOC or ALOC address names, if it is one:
// its interface identifier is 0000:00ff:fe00:<rloc16>.
static bool rloc16_from_address(const otIp6Address *addr, uint16_t *rloc16)
{
  static const uint8_t rloc_iid[6] = { 0x00, 0x00, 0x00, 0xff, 0xfe, 0x00 };
  if (memcmp(&addr->mFields.m8[8], rloc_iid, sizeof rloc_iid) != 0) {
    return false;
  }
  *rloc16 = (uint16_t)((addr->mFields.m8[14] << 8) | addr->mFields.m8[15]);
  return true;
}

// Stack lock held. The border router's RLOC16 for the gateway's address: in
// the address itself when it is an RLOC (or the leader ALOC, which the
// gateway as leader may send from), else in the EID-to-RLOC cache, which
// holds it once the node has sent to the gateway (registration does).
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
  otCacheEntryIterator it;
  otCacheEntryInfo entry;
  memset(&it, 0, sizeof it);
  while (otThreadGetNextCacheEntry(s_instance, &entry, &it) == OT_ERROR_NONE) {
    if ((entry.mState == OT_CACHE_ENTRY_STATE_CACHED || entry.mState == OT_CACHE_ENTRY_STATE_SNOOPED) &&
        otIp6IsAddressEqual(&entry.mTarget, target)) {
      return entry.mRloc16;
    }
  }
  return RLOC16_NONE;
}

static uint8_t margin_of(int8_t rssi)
{
  // OpenThread's own definition: the RSSI above the receive sensitivity.
  int margin = (int)rssi - (int)otPlatRadioGetReceiveSensitivity(s_instance);
  return (uint8_t)(margin < 0 ? 0 : (margin > 254 ? 254 : margin));
}

typedef struct {
  uint8_t role;
  uint16_t rloc16;
  uint8_t ext_addr[8];
  uint16_t up_rloc16;
  uint8_t up_ext_addr[8];
  uint8_t path_cost;
  int8_t up_rssi;
  uint8_t up_margin;
  uint16_t br_rloc16;
} uplink_t;

// Stack lock held. Where the node sits: its parent when it is a child, its
// next hop toward the border router when it is a router or leader.
static void read_uplink(const otIp6Address *gateway, uplink_t *out)
{
  memset(out, 0, sizeof *out);
  out->rloc16 = RLOC16_NONE;
  out->up_rloc16 = RLOC16_NONE;
  out->path_cost = UNKNOWN_U8;
  out->up_rssi = RSSI_NONE;
  out->up_margin = UNKNOWN_U8;
  out->br_rloc16 = RLOC16_NONE;

  otDeviceRole role = otThreadGetDeviceRole(s_instance);
  out->role = (uint8_t)role;
  memcpy(out->ext_addr, otLinkGetExtendedAddress(s_instance)->m8, sizeof out->ext_addr);
  bool attached = role == OT_DEVICE_ROLE_CHILD || role == OT_DEVICE_ROLE_ROUTER || role == OT_DEVICE_ROLE_LEADER;
  if (!attached) {
    return;
  }
  out->rloc16 = otThreadGetRloc16(s_instance);
  if (gateway != NULL) {
    out->br_rloc16 = find_border_router(gateway);
  }
  if (role == OT_DEVICE_ROLE_CHILD) {
    otRouterInfo parent;
    if (otThreadGetParentInfo(s_instance, &parent) == OT_ERROR_NONE) {
      out->up_rloc16 = parent.mRloc16;
      memcpy(out->up_ext_addr, parent.mExtAddress.m8, sizeof out->up_ext_addr);
      int8_t rssi;
      if (otThreadGetParentAverageRssi(s_instance, &rssi) == OT_ERROR_NONE && rssi != RSSI_NONE) {
        out->up_rssi = rssi;
        out->up_margin = margin_of(rssi);
      }
    }
  }
  if (out->br_rloc16 == RLOC16_NONE || out->br_rloc16 == out->rloc16) {
    return;
  }
  uint16_t next_hop = RLOC16_NONE;
  uint8_t cost = UNKNOWN_U8;
  otThreadGetNextHopAndPathCost(s_instance, out->br_rloc16, &next_hop, &cost);
  if (next_hop == RLOC16_NONE) {
    return;
  }
  out->path_cost = cost;   // a child's includes its own link
  if (role != OT_DEVICE_ROLE_CHILD) {
    out->up_rloc16 = next_hop;
    otNeighborInfoIterator it = OT_NEIGHBOR_INFO_ITERATOR_INIT;
    otNeighborInfo info;
    while (otThreadGetNextNeighborInfo(s_instance, &it, &info) == OT_ERROR_NONE) {
      if (info.mRloc16 == next_hop) {
        memcpy(out->up_ext_addr, info.mExtAddress.m8, sizeof out->up_ext_addr);
        if (info.mAverageRssi != RSSI_NONE) {
          out->up_rssi = info.mAverageRssi;
          out->up_margin = info.mLinkMargin;
        }
        break;
      }
    }
  }
}

static void handle_state(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  UsefulBufC gw = coproc_link_get_bytes(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  otIp6Address gateway;
  if (gw.len == sizeof gateway.mFields.m8) {
    memcpy(gateway.mFields.m8, gw.ptr, gw.len);
  }
  uplink_t up;
  lock();
  read_uplink(gw.len == sizeof gateway.mFields.m8 ? &gateway : NULL, &up);
  unlock();
  QCBOREncodeContext *e = link_reply_begin(id, COPROC_LINK_OK);
  QCBOREncode_AddInt64(e, s_link);
  QCBOREncode_AddUInt64(e, up.role);
  QCBOREncode_AddUInt64(e, up.rloc16);
  QCBOREncode_AddBytes(e, (UsefulBufC){ up.ext_addr, 8 });
  QCBOREncode_AddUInt64(e, up.up_rloc16);
  QCBOREncode_AddBytes(e, (UsefulBufC){ up.up_ext_addr, 8 });
  QCBOREncode_AddUInt64(e, up.path_cost);
  QCBOREncode_AddInt64(e, up.up_rssi);
  QCBOREncode_AddUInt64(e, up.up_margin);
  QCBOREncode_AddUInt64(e, up.br_rloc16);
  QCBOREncode_AddUInt64(e, atomic_load(&s_rx_dropped));
  QCBOREncode_AddUInt64(e, s_tx_failed);
  link_send();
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
    rx_slot_t *slot = &s_rx[head % RX_SLOTS];
    udp_t *udp = &s_udp[slot->handle];
    // The endpoint may have been closed or reopened since the datagram arrived.
    if (udp->in_use && udp->generation == slot->generation) {
      QCBOREncodeContext *e = link_event_begin(COPROC_LINK_UDP_RX);
      QCBOREncode_AddUInt64(e, slot->handle);
      QCBOREncode_AddBytes(e, (UsefulBufC){ slot->src, 16 });
      QCBOREncode_AddUInt64(e, slot->src_port);
      QCBOREncode_AddUInt64(e, slot->hop_limit);
      QCBOREncode_AddBytes(e, (UsefulBufC){ slot->data, slot->len });
      link_send();
    }
    atomic_store(&s_rx_head, head + 1);
  }
}

// Stack task, lock held: copy the datagram out before returning; OpenThread
// frees the message once this callback is done.
static void ot_udp_rx(void *ctx, otMessage *msg, const otMessageInfo *info)
{
  udp_t *udp = ctx;
  uint16_t offset = otMessageGetOffset(msg);
  uint16_t len = otMessageGetLength(msg) - offset;
  unsigned tail = atomic_load(&s_rx_tail);
  if (len > COPROC_LINK_MAX_DATAGRAM || tail - atomic_load(&s_rx_head) == RX_SLOTS) {
    atomic_fetch_add(&s_rx_dropped, 1);
    return;
  }
  rx_slot_t *slot = &s_rx[tail % RX_SLOTS];
  slot->handle = (uint8_t)(udp - s_udp);
  slot->generation = udp->generation;
  memcpy(slot->src, info->mPeerAddr.mFields.m8, sizeof slot->src);
  slot->src_port = info->mPeerPort;
  slot->hop_limit = info->mHopLimit;
  slot->len = otMessageRead(msg, offset, slot->data, len);
  atomic_store(&s_rx_tail, tail + 1);
  if (!atomic_exchange(&s_rx_drain_posted, true)) {
    if (!post_event_handler(rx_drain, NULL)) {
      atomic_store(&s_rx_drain_posted, false);
    }
  }
}

// Stack lock held.
static int open_socket(udp_t *udp)
{
  memset(&udp->sock, 0, sizeof udp->sock);
  otError err = otUdpOpen(s_instance, &udp->sock, ot_udp_rx, udp);
  if (err != OT_ERROR_NONE) {
    return COPROC_LINK_E_STACK;
  }
  udp->open = true;
  if (udp->port != 0) {
    otSockAddr name;
    memset(&name, 0, sizeof name);
    name.mPort = udp->port;
    err = otUdpBind(s_instance, &udp->sock, &name, OT_NETIF_THREAD_INTERNAL);
    if (err != OT_ERROR_NONE) {
      (void)otUdpClose(s_instance, &udp->sock);
      udp->open = false;
      return COPROC_LINK_E_STACK;
    }
  }
  return COPROC_LINK_OK;
}

// Stack lock held.
static void close_socket(udp_t *udp)
{
  if (udp->open) {
    (void)otUdpClose(s_instance, &udp->sock);
    udp->open = false;
  }
  udp->generation++;
}

static udp_t *udp_of(int64_t handle)
{
  if (handle < 0 || handle >= COPROC_LINK_MAX_UDP || !s_udp[handle].in_use) {
    return NULL;
  }
  return &s_udp[handle];
}

static void handle_udp_open(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  int64_t handle = coproc_link_get_int(args);
  int64_t port = coproc_link_get_int(args);
  int64_t hop_limit = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  if (handle < 0 || handle >= COPROC_LINK_MAX_UDP || port < 0 || port > 0xFFFF || hop_limit < 0 || hop_limit > 255) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  udp_t *udp = &s_udp[handle];
  lock();
  if (udp->in_use) {
    close_socket(udp);
  }
  udp->in_use = true;
  udp->port = (uint16_t)port;
  udp->hop_limit = (uint8_t)hop_limit;
  int rc = open_socket(udp);
  if (rc != COPROC_LINK_OK) {
    udp->in_use = false;
  }
  unlock();
  if (rc != COPROC_LINK_OK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "Thread: UDP port %u did not open\n", (unsigned)port);
  }
  link_reply(id, rc);
}

static void handle_udp_reopen_close(QCBORDecodeContext *args, bool reopen)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  int64_t handle = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  udp_t *udp = udp_of(handle);
  if (udp == NULL) {
    link_reply(id, COPROC_LINK_E_ARGS);
    return;
  }
  int rc = COPROC_LINK_OK;
  lock();
  close_socket(udp);
  if (reopen) {
    rc = open_socket(udp);
  } else {
    udp->in_use = false;
  }
  unlock();
  link_reply(id, rc);
}

static void handle_udp_send(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t handle = coproc_link_get_int(args);
  UsefulBufC dst = coproc_link_get_bytes(args);
  int64_t port = coproc_link_get_int(args);
  UsefulBufC data = coproc_link_get_bytes(args);
  if (!coproc_link_args_exit(args)) {
    s_tx_failed++;
    return;
  }
  udp_t *udp = udp_of(handle);
  if (udp == NULL || dst.len != 16 || port <= 0 || port > 0xFFFF || data.len == 0 ||
      data.len > COPROC_LINK_MAX_DATAGRAM) {
    s_tx_failed++;
    return;
  }
  bool sent = false;
  lock();
  if (udp->open) {
    otMessage *msg = otUdpNewMessage(s_instance, NULL);   // link security on, normal priority
    if (msg != NULL && otMessageAppend(msg, data.ptr, (uint16_t)data.len) == OT_ERROR_NONE) {
      otMessageInfo info;
      memset(&info, 0, sizeof info);
      memcpy(info.mPeerAddr.mFields.m8, dst.ptr, 16);
      info.mPeerPort = (uint16_t)port;
      info.mHopLimit = udp->hop_limit;   // 0 keeps the stack's default
      if (otUdpSend(s_instance, &udp->sock, msg, &info) == OT_ERROR_NONE) {
        msg = NULL;                      // OpenThread owns it now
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
  }
}

// ------------------------------------------------------------------- service

void svc_net_reset_client(void)
{
  lock();
  for (int i = 0; i < COPROC_LINK_MAX_UDP; i++) {
    if (s_udp[i].in_use) {
      close_socket(&s_udp[i]);
      s_udp[i].in_use = false;
    }
  }
  unlock();
  // The FG25 starts each session with the link down, and hears its state
  // once it asks for Thread (ot_start). A node that never does, on Wi-SUN or
  // on no network, hears no link event at all.
  s_reported = NET_LINK_DOWN;
  post_link_check();
}

// tx_power: Thread's transmit power from now on, until the coprocessor
// resets and boots on OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER again. A
// request is held to COPROC_LINK_TX_POWER_LEAST up to that default, whatever
// the main SoC sends: the default is the most the device runs Thread at.
static void handle_tx_power(QCBORDecodeContext *args)
{
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  int64_t dbm = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return;
  }
  if (dbm < COPROC_LINK_TX_POWER_LEAST) {
    dbm = COPROC_LINK_TX_POWER_LEAST;
  } else if (dbm > OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER) {
    dbm = OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER;
  }
  lock();
  otError err = otPlatRadioSetTransmitPower(s_instance, (int8_t)dbm);
  int8_t radio = (int8_t)dbm;
  // What the radio runs: the part holds a request to what it delivers.
  otError read_err = err == OT_ERROR_NONE ? otPlatRadioGetTransmitPower(s_instance, &radio) : err;
  unlock();
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: transmit power %d dBm refused (%d)\n", (int)dbm, (int)err);
    link_reply(id, COPROC_LINK_E_STACK);
    return;
  }
  if (read_err != OT_ERROR_NONE) {
    app_log_info("Thread transmit power: %d dBm\n", (int)dbm);
    link_reply(id, COPROC_LINK_OK);
    return;
  }
  if (radio != (int8_t)dbm) {
    app_log_info("Thread transmit power: %d dBm (%d dBm asked)\n", (int)radio, (int)dbm);
  } else {
    app_log_info("Thread transmit power: %d dBm\n", (int)radio);
  }
  QCBOREncodeContext *e = link_reply_begin(id, COPROC_LINK_OK);
  QCBOREncode_AddInt64(e, radio);
  link_send();
}

bool svc_net_handle(const char *cmd, QCBORDecodeContext *args)
{
  if (strcmp(cmd, COPROC_LINK_UDP_SEND) == 0) {
    handle_udp_send(args);
  } else if (strcmp(cmd, COPROC_LINK_UDP_OPEN) == 0) {
    handle_udp_open(args);
  } else if (strcmp(cmd, COPROC_LINK_UDP_REOPEN) == 0) {
    handle_udp_reopen_close(args, true);
  } else if (strcmp(cmd, COPROC_LINK_UDP_CLOSE) == 0) {
    handle_udp_reopen_close(args, false);
  } else if (strcmp(cmd, COPROC_LINK_STATE) == 0) {
    handle_state(args);
  } else if (strcmp(cmd, COPROC_LINK_OT_START) == 0) {
    handle_ot_start(args);
  } else if (strcmp(cmd, COPROC_LINK_OT_STOP) == 0) {
    coproc_link_args_enter(args);
    int64_t id = coproc_link_get_int(args);
    if (coproc_link_args_exit(args)) {
      stop_thread();
      link_reply(id, COPROC_LINK_OK);
    }
  } else if (strcmp(cmd, COPROC_LINK_OT_CLI) == 0) {
    handle_ot_cli(args);
  } else if (strcmp(cmd, COPROC_LINK_TX_POWER) == 0) {
    handle_tx_power(args);
  } else {
    return false;
  }
  return true;
}

void svc_net_init(void)
{
  uint8_t admitted = 0;
  s_admitted = nvm3_readData(nvm3_defaultHandle, NV_JOINED, &admitted, sizeof admitted) == ECODE_NVM3_OK && admitted == 1;
  lock();
  otError err = otSetStateChangedCallback(s_instance, ot_state_changed, NULL);
  unlock();
  if (err != OT_ERROR_NONE) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Thread state callback refused (%d)\n", (int)err);
  }
  (void)register_periodic_event(link_tick, LINK_RECHECK_MS);
}
