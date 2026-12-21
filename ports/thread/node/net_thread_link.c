// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* net_port.h over the coprocessor link's net service (net_thread_link.h). */

#include "net_thread_link.h"

#include <string.h>
#include "app_log.h"
#include "coproc_link_client.h"
#include "log_ring.h"

struct net_udp {
  bool in_use;
  uint8_t handle;           // its index, and the coprocessor's for it
  uint16_t port;
  uint8_t hop_limit;
  net_udp_rx_cb_t rx_cb;
  void *ctx;
};

static struct net_udp s_udp[COPROC_LINK_MAX_UDP];

static char s_name[COPROC_LINK_THREAD_NAME_MAX + 1];
static uint8_t s_dataset[COPROC_LINK_DATASET_MAX];
static size_t s_dataset_len;

static bool s_started;           // net_port_init() has run
static net_link_cb_t s_link_cb;
static void *s_link_ctx;
static net_link_state_t s_link = NET_LINK_DOWN;
static bool s_lost;              // the link was up and has gone since

// ----------------------------------------------------------- link state

static void set_link(net_link_state_t state, bool coproc_rejoined)
{
  bool rejoined = false;
  if (state == NET_LINK_UP) {
    rejoined = coproc_rejoined || s_lost;
    s_lost = false;
  } else if (s_link == NET_LINK_UP) {
    s_lost = true;
  }
  if (state == s_link && !rejoined) {
    return;
  }
  s_link = state;
  if (s_link_cb != NULL) {
    s_link_cb(state, rejoined, s_link_ctx);
  }
}

static void on_link(QCBORDecodeContext *args)
{
  int64_t state = coproc_link_get_int(args);
  bool rejoined = coproc_link_get_bool(args);
  if (QCBORDecode_GetError(args) != QCBOR_SUCCESS || state < NET_LINK_DOWN || state > NET_LINK_UP) {
    return;
  }
  set_link((net_link_state_t)state, rejoined);
}

// --------------------------------------------------------------- endpoints

static void open_reply(int64_t status, QCBORDecodeContext *results, void *ctx)
{
  (void)results;
  if (status != COPROC_LINK_OK) {
    struct net_udp *udp = ctx;
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: UDP port %u did not open on the coprocessor (%d)\n",
                  (unsigned)udp->port, (int)status);
  }
}

static void send_open(struct net_udp *udp)
{
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_UDP_OPEN, open_reply, udp, 0);
  if (e == NULL) {
    return;
  }
  QCBOREncode_AddUInt64(e, udp->handle);
  QCBOREncode_AddUInt64(e, udp->port);
  QCBOREncode_AddUInt64(e, udp->hop_limit);
  (void)coproc_link_client_send();
}

static void send_handle_request(const char *name, struct net_udp *udp)
{
  QCBOREncodeContext *e = coproc_link_client_request(name, NULL, NULL, 0);
  if (e != NULL) {
    QCBOREncode_AddUInt64(e, udp->handle);
    (void)coproc_link_client_send();
  }
}

static void on_udp_rx(QCBORDecodeContext *args)
{
  int64_t handle = coproc_link_get_int(args);
  UsefulBufC src = coproc_link_get_bytes(args);
  int64_t port = coproc_link_get_int(args);
  int64_t hop_limit = coproc_link_get_int(args);
  UsefulBufC data = coproc_link_get_bytes(args);
  if (QCBORDecode_GetError(args) != QCBOR_SUCCESS || handle < 0 || handle >= COPROC_LINK_MAX_UDP ||
      src.len != sizeof(net_addr_t)) {
    return;
  }
  struct net_udp *udp = &s_udp[handle];
  if (!udp->in_use || udp->rx_cb == NULL) {
    return;   // closed since; the coprocessor hears of it in order
  }
  net_addr_t from;
  memcpy(from.bytes, src.ptr, sizeof from.bytes);
  udp->rx_cb(udp, &from, (uint16_t)port, data.ptr, data.len, (int)hop_limit, udp->ctx);
}

// ---------------------------------------------------------------- sessions

static void start_reply(int64_t status, QCBORDecodeContext *results, void *ctx)
{
  (void)results;
  (void)ctx;
  if (status != COPROC_LINK_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Thread: the coprocessor did not start Thread (%d)\n", (int)status);
  }
}

static void send_start(void)
{
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_OT_START, start_reply, NULL, 0);
  if (e == NULL) {
    return;
  }
  QCBOREncode_AddSZString(e, s_name);
  QCBOREncode_AddBytes(e, (UsefulBufC){ s_dataset, s_dataset_len });
  (void)coproc_link_client_send();
}

// A new session replays the network and every endpoint; a lost one takes
// the link down until the coprocessor says otherwise.
static void on_session(bool up)
{
  if (!s_started) {
    return;
  }
  if (!up) {
    set_link(NET_LINK_DOWN, false);
    return;
  }
  send_start();
  for (int i = 0; i < COPROC_LINK_MAX_UDP; i++) {
    if (s_udp[i].in_use) {
      send_open(&s_udp[i]);
    }
  }
}

// ----------------------------------------------------------------- net_port

// With neither a dataset nor a name, the coprocessor joins as a Thread joiner.
static int port_init(net_link_cb_t link_cb, void *ctx)
{
  s_link_cb = link_cb;
  s_link_ctx = ctx;
  s_started = true;
  coproc_link_client_on_event(COPROC_LINK_LINK, on_link);
  coproc_link_client_on_event(COPROC_LINK_UDP_RX, on_udp_rx);
  coproc_link_client_on_session(on_session);
  if (coproc_link_client_up()) {
    on_session(true);
  }
  return 0;
}

static net_link_state_t port_link_state(void)
{
  return s_link;
}

// Thread has no state between detached and attached in which unicast reaches
// the node, so routable is up.
static bool port_is_routable(void)
{
  return s_link == NET_LINK_UP;
}

static void port_get_eui64(uint8_t eui64[8])
{
  memcpy(eui64, coproc_link_client_peer()->eui64, 8);
}

static net_udp_t port_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx)
{
  for (int i = 0; i < COPROC_LINK_MAX_UDP; i++) {
    struct net_udp *udp = &s_udp[i];
    if (!udp->in_use) {
      *udp = (struct net_udp){ .in_use = true, .handle = (uint8_t)i, .port = port, .hop_limit = hop_limit,
                               .rx_cb = rx_cb, .ctx = ctx };
      if (coproc_link_client_up()) {
        send_open(udp);   // otherwise the next session opens it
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
  if (coproc_link_client_up()) {
    send_handle_request(COPROC_LINK_UDP_REOPEN, udp);
  }
  return 0;
}

static void port_udp_close(net_udp_t udp)
{
  if (udp == NULL || !udp->in_use) {
    return;
  }
  if (coproc_link_client_up()) {
    send_handle_request(COPROC_LINK_UDP_CLOSE, udp);
  }
  udp->in_use = false;
}

static int port_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t dst_port,
                           const uint8_t *data, size_t len)
{
  if (udp == NULL || !udp->in_use || dst == NULL || data == NULL || len == 0 || len > COPROC_LINK_MAX_DATAGRAM ||
      !coproc_link_client_up()) {
    return -1;
  }
  QCBOREncodeContext *e = coproc_link_client_message(COPROC_LINK_UDP_SEND);
  QCBOREncode_AddUInt64(e, udp->handle);
  QCBOREncode_AddBytes(e, (UsefulBufC){ dst->bytes, sizeof dst->bytes });
  QCBOREncode_AddUInt64(e, dst_port);
  QCBOREncode_AddBytes(e, (UsefulBufC){ data, len });
  return coproc_link_client_send();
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

// ---------------------------------------------------------------- the rest

void net_thread_link_configure(const net_thread_link_config_t *config)
{
  memset(s_name, 0, sizeof s_name);
#if !defined(NODESCALE_SECURE_BUILD)
  // A secure build never joins by name: the coprocessor would join with the
  // public default key. It joins with the dataset typed at USB (`thread
  // join`), or as a joiner a commissioner admits.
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

static void stop_reply(int64_t status, QCBORDecodeContext *results, void *ctx)
{
  (void)results;
  (void)ctx;
  if (status != COPROC_LINK_OK) {
    core_log(APP_LOG_LEVEL_WARNING, "Thread: the coprocessor did not stop Thread (%d)\n", (int)status);
  }
}

static void keep_off_session(bool up)
{
  if (up && coproc_link_client_request(COPROC_LINK_OT_STOP, stop_reply, NULL, 0) != NULL) {
    (void)coproc_link_client_send();
  }
}

void net_thread_link_keep_off(void)
{
  coproc_link_client_on_session(keep_off_session);
  if (coproc_link_client_up()) {
    keep_off_session(true);
  }
}

typedef struct {
  net_thread_link_state_cb_t cb;
  void *ctx;
} state_req_t;

// One read in flight at a time is all a caller needs (a periodic refresh);
// a second while one waits is answered invalid at once.
static state_req_t s_state_req;

static uint64_t get_u64(QCBORDecodeContext *r)
{
  return (uint64_t)coproc_link_get_int(r);
}

static void state_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)ctx;
  state_req_t req = s_state_req;
  s_state_req.cb = NULL;
  net_thread_link_state_t st;
  memset(&st, 0, sizeof st);
  if (status == COPROC_LINK_OK) {
    (void)coproc_link_get_int(r);   // the link state, which link events carry
    st.role = (uint8_t)get_u64(r);
    st.rloc16 = (uint16_t)get_u64(r);
    UsefulBufC ext = coproc_link_get_bytes(r);
    st.up_rloc16 = (uint16_t)get_u64(r);
    UsefulBufC up_ext = coproc_link_get_bytes(r);
    st.path_cost = (uint8_t)get_u64(r);
    st.up_rssi = (int8_t)coproc_link_get_int(r);
    st.up_margin = (uint8_t)get_u64(r);
    st.br_rloc16 = (uint16_t)get_u64(r);
    st.rx_dropped = (uint32_t)get_u64(r);
    st.tx_failed = (uint32_t)get_u64(r);
    if (QCBORDecode_GetError(r) == QCBOR_SUCCESS && ext.len == 8 && up_ext.len == 8) {
      memcpy(st.ext_addr, ext.ptr, 8);
      memcpy(st.up_ext_addr, up_ext.ptr, 8);
      st.valid = true;
    }
  }
  if (req.cb != NULL) {
    req.cb(&st, req.ctx);
  }
}

void net_thread_link_read_state(const net_addr_t *gateway, net_thread_link_state_cb_t cb, void *ctx)
{
  net_thread_link_state_t invalid;
  memset(&invalid, 0, sizeof invalid);
  if (s_state_req.cb != NULL || !coproc_link_client_up()) {
    cb(&invalid, ctx);
    return;
  }
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_STATE, state_reply, NULL, 0);
  if (e == NULL) {
    cb(&invalid, ctx);
    return;
  }
  s_state_req = (state_req_t){ cb, ctx };
  QCBOREncode_AddBytes(e, gateway != NULL ? (UsefulBufC){ gateway->bytes, sizeof gateway->bytes } : (UsefulBufC){ "", 0 });
  (void)coproc_link_client_send();
}
