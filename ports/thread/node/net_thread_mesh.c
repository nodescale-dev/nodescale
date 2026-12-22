// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* Thread as net_core runs it (net_mesh.h): its start and the tick that keeps
 * thrdnet, its lines in `net` and `nb`, keeping the radio off Thread when
 * another network runs, and the `thread` and `ot` commands.
 *
 * Thread runs on the coprocessor (net_thread_link.c) or, in an image built
 * with NET_THREAD_ON_CHIP (nodescale_core's ONECHIP), on this chip
 * (net_thread_ot.c). `ot` and the coprocessor's `nb` go through the
 * coprocessor's OpenThread CLI, so a one-chip image has no `ot`, and its `nb`
 * asks OpenThread itself. */

#include "net_thread_link.h"
#if defined(NET_THREAD_ON_CHIP)
#include "net_thread_ot.h"
#endif
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "data_model.h"
#include "features.h"
#include "coproc_link_client.h"
#include "hex_decode.h"
#include "log_ring.h"
#include "net_core.h"
#include "net_mesh.h"
#include "nv_keys.h"
#include "nv_text.h"
#include "nvm3_default.h"
#include <stdio.h>
#include <string.h>

// How often a Thread node reads where it sits in the mesh (thrdnet).
#define THREAD_STATE_MS  5000

// The last mesh position read.
static net_thread_link_state_t s_thread_state;

static uint64_t ext_addr_u64(const uint8_t ext[8])
{
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) {
    v = (v << 8) | ext[i];
  }
  return v;
}

// Where the node sits, into thrdnet when the image carries it; the uplink's
// RSSI also into node.meshRssi, which on every node is the signal of its uplink.
static void thread_state_read(const net_thread_link_state_t *st, void *ctx)
{
  (void)ctx;
  if (!st->valid) {
    return;
  }
  s_thread_state = *st;
  if (!data_model_lock(0)) {
    return;   // the application holds it; the next read writes these
  }
#if !defined(FEATURE_THRDNET_ENABLED)
  // meshRssi's "no reading", as the data model gives it.
  features_get_node()->meshRssi = st->up_rssi == NET_THREAD_LINK_RSSI_NONE ? -255 : st->up_rssi;
#else
  thrdnet_properties_t *t = features_get_thrdnet();
  t->rloc16 = st->rloc16;
  t->extAddr = ext_addr_u64(st->ext_addr);
  t->role = st->role;
  t->upRloc16 = st->up_rloc16;
  t->upExtAddr = ext_addr_u64(st->up_ext_addr);
  t->pathCost = st->path_cost;
  t->upRssi = st->up_rssi == NET_THREAD_LINK_RSSI_NONE ? THRDNET_RSSI_NONE : st->up_rssi;
  t->upMargin = st->up_margin;
  t->brRloc16 = st->br_rloc16;
  features_get_node()->meshRssi = t->upRssi;
#endif
  data_model_unlock();
}

// The gateway's address, from registration, finds the border router.
static void thread_tick(void *arg)
{
  (void)arg;
  net_addr_t gateway;
  net_thread_link_read_state(net_core_gateway(&gateway) ? &gateway : NULL, thread_state_read, NULL);
  net_core_publish();
}

static const char *role_name(uint8_t role)
{
  static const char *const names[] = { "disabled", "detached", "child", "router", "leader" };
  return role < sizeof names / sizeof names[0] ? names[role] : "?";
}

// --------------------------------------------------------------- `ot`

#if !defined(NET_THREAD_ON_CHIP)

// An `ot` line waits this long for the coprocessor's CLI, a little past
// its own limit.
#define OT_CLI_WAIT_MS  (COPROC_LINK_OT_CLI_TIMEOUT_MS + 2000)

// @p ctx: the cli_defer() number it answers.
static void ot_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  static char text[COPROC_LINK_OT_CLI_OUT_MAX + 32];
  if (status == COPROC_LINK_OK) {
    coproc_link_get_text(r, text, COPROC_LINK_OT_CLI_OUT_MAX + 1);
    bool truncated = coproc_link_get_bool(r);
    // The CLI ends its lines with CRLF; the console's reply leads with one.
    size_t len = strlen(text);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r')) {
      text[--len] = '\0';
    }
    if (truncated) {
      strcat(text, "\r\n(output truncated)");
    }
  } else {
    snprintf(text, sizeof text, "the coprocessor did not answer (%d)", (int)status);
  }
  cli_reply((uint32_t)(uintptr_t)ctx, text);
}

// Run one OpenThread CLI line on the coprocessor; its output answers the
// command (cli_defer()). The link must be up.
static void ot_run(const char *line)
{
  uint32_t seq = cli_defer(OT_CLI_WAIT_MS);
  QCBOREncodeContext *e =
      coproc_link_client_request(COPROC_LINK_OT_CLI, ot_reply, (void *)(uintptr_t)seq, OT_CLI_WAIT_MS);
  if (e == NULL) {
    cli_reply(seq, "the coprocessor link is busy");
    return;
  }
  QCBOREncode_AddSZString(e, line);
  (void)coproc_link_client_send();
}

static void cmd_ot(int argc, char *argv[])
{
  if (argc < 2) {
    printf("\r\not <OpenThread CLI line>, run on the coprocessor");
    return;
  }
  if (!coproc_link_client_up()) {
    printf("\r\nthe coprocessor is not answering");
    return;
  }
  char line[COPROC_LINK_OT_CLI_LINE_MAX + 1] = "";
  for (int i = 1; i < argc; i++) {
    if (strlen(line) + strlen(argv[i]) + 2 > sizeof line) {
      printf("\r\nline too long");
      return;
    }
    if (i > 1) {
      strcat(line, " ");
    }
    strcat(line, argv[i]);
  }
  ot_run(line);
}

#endif   // !NET_THREAD_ON_CHIP

// ----------------------------------------------------------- `net` and `nb`

static void thread_status(void)
{
  printf("\r\nLink:    %s, routable %s", net_core_state_name(net_link_state()), net_is_routable() ? "yes" : "no");
  if (s_thread_state.valid) {
    const net_thread_link_state_t *t = &s_thread_state;
    printf("\r\nThread:  %s, RLOC16 0x%04x", role_name(t->role), t->rloc16);
    if (t->up_rloc16 != NET_THREAD_LINK_RLOC16_NONE) {
      printf(", uplink 0x%04x", t->up_rloc16);
      if (t->up_rssi != NET_THREAD_LINK_RSSI_NONE) {
        printf(" %d dBm, margin %u dB", t->up_rssi, t->up_margin);
      }
    }
    if (t->path_cost != NET_THREAD_LINK_UNKNOWN) {
      printf(", path cost %u", t->path_cost);
    }
#if defined(NET_THREAD_ON_CHIP)
    printf("\r\nUDP:     %lu datagrams dropped, %lu sends failed", (unsigned long)t->rx_dropped,
           (unsigned long)t->tx_failed);
#else
    printf("\r\nCoproc:  %lu datagrams dropped, %lu sends failed", (unsigned long)t->rx_dropped,
           (unsigned long)t->tx_failed);
#endif
  }
}

#if !defined(NET_THREAD_ON_CHIP)
// OpenThread's own table, from the coprocessor.
static void thread_neighbors(void)
{
  if (!coproc_link_client_up()) {
    printf("\r\nthe coprocessor is not answering");
    return;
  }
  ot_run("neighbor table");
}
#endif

// ----------------------------------------------------------------- `thread`

// The stored Thread name, or the default.
static void thread_name(char name[COPROC_LINK_THREAD_NAME_MAX + 1])
{
  if (!nv_read_text(NV_KEY_THREAD_NAME, name, COPROC_LINK_THREAD_NAME_MAX + 1)) {
    strcpy(name, THREAD_DEFAULT_NAME);
  }
}

// The stored dataset's length, 0 when there is none.
static size_t thread_dataset(uint8_t dataset[COPROC_LINK_DATASET_MAX])
{
  uint32_t type;
  size_t len = 0;
  if (nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_THREAD_DATASET, &type, &len) != ECODE_NVM3_OK ||
      len == 0 || len > COPROC_LINK_DATASET_MAX ||
      nvm3_readData(nvm3_defaultHandle, NV_KEY_THREAD_DATASET, dataset, len) != ECODE_NVM3_OK) {
    return 0;
  }
  return len;
}

// The longest dataset the coprocessor takes, as hex, fits on one console
// line.
_Static_assert(sizeof "thread join " + 2 * COPROC_LINK_DATASET_MAX <= CLI_LINE_MAX, "CLI_LINE_MAX too short for thread join");

static void cmd_thread(int argc, char *argv[])
{
#if defined(NODESCALE_SECURE_BUILD)
  if (argc >= 2 && strcmp(argv[1], "name") == 0) {
    printf("\r\nrefused: a secure build joins only with thread join <dataset hex>");
    return;
  }
#else
  if (argc >= 3 && strcmp(argv[1], "name") == 0) {
    size_t len = strlen(argv[2]);
    if (len == 0 || len > COPROC_LINK_THREAD_NAME_MAX) {
      printf("\r\na name of 1 to %u characters", COPROC_LINK_THREAD_NAME_MAX);
      return;
    }
    Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_THREAD_NAME, argv[2], len + 1);
    if (ec != ECODE_NVM3_OK) {
      printf("\r\nNVM3 write failed (0x%lx)", (unsigned long)ec);
      return;
    }
    printf("\r\nThread network name set to \"%s\"; reboot to apply", argv[2]);
    return;
  }
#endif
  if (argc >= 3 && strcmp(argv[1], "join") == 0) {
    // An active dataset as `ot-ctl dataset active -x` prints it, in place of
    // the name and the default key. The network key is in it: never echoed.
    uint8_t tlvs[COPROC_LINK_DATASET_MAX];
    int n = hex_decode(argv[2], tlvs, sizeof tlvs);
    if (n <= 0) {
      memset(tlvs, 0, sizeof tlvs);
      printf("\r\nthread join <dataset TLVs as hex, %u bytes at most>", COPROC_LINK_DATASET_MAX);
      return;
    }
    Ecode_t ec = nvm3_writeData(nvm3_defaultHandle, NV_KEY_THREAD_DATASET, tlvs, (size_t)n);
    memset(tlvs, 0, sizeof tlvs);
    if (ec != ECODE_NVM3_OK) {
      printf("\r\nNVM3 write failed (0x%lx)", (unsigned long)ec);
      return;
    }
    printf("\r\nThread dataset stored (%u bytes); reboot to apply", (unsigned)n);
    return;
  }
  if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
    (void)nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_THREAD_DATASET);
    printf("\r\nThread dataset cleared: the node joins by name; reboot to apply");
    return;
  }
  if (argc >= 2) {
    printf("\r\nthread [name <name> | join <dataset hex> | clear]");
    return;
  }
  char name[COPROC_LINK_THREAD_NAME_MAX + 1];
  thread_name(name);
  uint8_t dataset[COPROC_LINK_DATASET_MAX];
  size_t len = thread_dataset(dataset);
  memset(dataset, 0, sizeof dataset);
  if (len > 0) {
    printf("\r\nThread: a stored dataset (%u bytes), not a name", (unsigned)len);
  } else {
    printf("\r\nThread network name: %s, with the default key", name);
  }
}

// ------------------------------------------------------------------- start

static void thread_start(void)
{
  char name[COPROC_LINK_THREAD_NAME_MAX + 1];
  thread_name(name);
  uint8_t dataset[COPROC_LINK_DATASET_MAX];
  size_t len = thread_dataset(dataset);
  const net_thread_link_config_t cfg = {
    .network_name = name,
    .dataset = len > 0 ? dataset : NULL,
    .dataset_len = len,
  };
  net_thread_link_configure(&cfg);
  memset(dataset, 0, sizeof dataset);
  app_log_info("Thread: %s%s%s\n", len > 0 ? "a stored dataset" : "\"", len > 0 ? "" : name, len > 0 ? "" : "\"");
  if (net_core_attach() != 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread did not start\n");
    return;
  }
  if (net_core_start_gateway_protocol() == 0 && register_periodic_event(thread_tick, THREAD_STATE_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the Thread tick did not start\n");
  }
}

static void thread_commands(void)
{
  cli_register("thread", cmd_thread, "thread [name|join|clear]");
#if !defined(NET_THREAD_ON_CHIP)
  cli_register("ot", cmd_ot, "ot <line>: OpenThread CLI");
#endif
}

const net_mesh_t net_thread_mesh = {
  .ops = &net_thread_link_port,
  .nv_kind = 2,
#if defined(FEATURE_THRDNET_ENABLED)
  .sets = FEATURE_THRDNET_ENABLED,
#else
  .sets = 0U,   // the image leaves thrdnet out (an optional set)
#endif
  .start = thread_start,
  .not_chosen = net_thread_link_keep_off,
  .status = thread_status,
#if defined(NET_THREAD_ON_CHIP)
  .link_mac = "Thread: this chip's",
  .neighbors = net_thread_ot_neighbors,
#else
  .link_mac = "Thread: the coprocessor's",
  .neighbors = thread_neighbors,
#endif
  .commands = thread_commands,
};
