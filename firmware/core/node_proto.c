// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Node side of the gateway protocol: advertisement, registration, RPC verbs.
#include <stdio.h>
#include <string.h>
#include <limits.h>

#include "node_proto.h"
#include "node_contact.h"
#if defined(NODESCALE_SECURE_BUILD)
#include "cli_policy.h"
#endif
#include "net_port.h"
#include "core_port.h"
#include "rpc_frame.h"
#include "coap_server.h"
#include "data_model.h"
#include "features.h"
#include "log_ring.h"
#include "qcbor/qcbor_spiffy_decode.h"
#include "qcbor/qcbor_encode.h"

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------
#define UDP_HOP_LIMIT                        64    // Accommodate deep mesh networks
// The longest registration delay a node draws, whatever an advertisement says:
// a bound on a corrupt or hostile value, well above what a gateway asks.
#define REGISTRATION_DELAY_MAX_S             600U
// How far past its due time a pending registration is presumed lost (s_reg_due_ms).
#define REGISTRATION_PENDING_GRACE_MS        30000U

typedef struct _Advertisement {
  net_addr_t remote_addr; // Address of the gateway
  uint8_t hash[8];      // 8-byte hash
  uint64_t timestamp;   // timestamp (ms since epoch)
  uint64_t mcast_status_word; // multicast status word
  uint32_t window;      // jitter window (seconds)
  uint32_t spread;      // registration spread (seconds), 0 when the gateway sends none
  bool confirmed;       // Registration confirmed: a request seen since registration, and gateway contact held since (registration_check_contact)
} Advertisement;

// -----------------------------------------------------------------------------
//                          Static Function Declarations
// -----------------------------------------------------------------------------
static void adv_rx_cb(net_udp_t udp, const net_addr_t *src, uint16_t src_port,
                      const uint8_t *data, size_t len, int hop_limit, void *ctx);
static void udp_rpc_handler(const net_addr_t *remote_addr, const char *command, QCBORDecodeContext *args_decoder);
static void send_registration_handler(void *arg);
static void net_reopen_adv_socket(void *arg);
static rpc_reply_t coap_rpc_cb(const char *command, QCBORDecodeContext *args, UsefulBuf buf, void *ctx);
static void report_props_written(char *names, size_t size);
static void registration_invalidate(const char *reason);
static void registration_check_contact(void);

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------

static node_proto_hooks_t s_hooks;

static Advertisement last_advertisement = { .hash = {0}, .timestamp = 0, .mcast_status_word = 0, .window = 0, .confirmed = false };
static char gateway_ip_str[40] = {0};  // IPv6 address string of last gateway
static net_udp_t s_adv_udp = NULL;     // advertisement listen endpoint

// Advertisement-socket recovery (see net_reopen_adv_socket). A listen socket
// can stop delivering inbound packets across a network rejoin, so we rebuild it
// via two complementary detectors:
//   1. A rejoin: the link-up that follows a disconnect or connection loss
//      (fast recovery on a clean reconnect; see node_proto_link_changed).
//   2. s_polls_since_broadcast: counts serviced gateway polls since the last
//      broadcast; reaching max_polls_without_broadcast means unicast works but
//      multicast doesn't, so the socket is presumed broken (catches silent
//      failures with no observed disconnect, and acts as the reopen retry).
static uint32_t s_polls_since_broadcast = 0;
static uint32_t s_adv_socket_reopens = 0;  // count of successful advertisement-socket rebuilds

// Advertisement timing statistics
static uint32_t adv_count = 0;
static uint64_t last_adv_ms = 0;          // uptime of the last advertisement; 0 = none yet
// Uptime of the last inbound request — the gateway's unicast clock, beside the
// advertisement's multicast one (node_contact.h). 0 = none yet.
static uint64_t last_request_ms = 0;
// The last advertisement's status word, for node_proto_contact(). It and the
// two clocks above change inside core_crit_enter(), since another task reads
// them (64 bits are two stores on the target).
static uint64_t s_status_word = 0;
// A registration is scheduled and has not yet run. While it is, an
// advertisement schedules no other: one pending send at a time, however long
// the gateway's spread is against its advertisement interval. s_reg_due_ms is
// the uptime it should run at: one still pending well past it was never run
// (the delayed-event pool was full), and must not block registration for good.
static bool s_reg_pending = false;
static uint64_t s_reg_due_ms = 0;
// An advertisement has been heard since boot. Until one has, a request does
// not confirm registration: after a reboot the gateway polls the node's old
// address before the node has heard it, and a confirmation then would be
// cleared again by the first advertisement, whose hash differs from the
// zeroed one. Not cleared by node_proto_reset_stats, unlike adv_count.
static bool s_adv_heard = false;
static uint32_t interval_min_ms = UINT32_MAX;
static uint32_t interval_max_ms = 0;
static uint32_t interval_last_ms = 0;
static uint64_t interval_sum_ms = 0;

// Remote-CLI chunked-response state. A `cmd` runs the command into cli_resp_buf
// and the gateway drains it across one or more `cmore` pulls (see rpc_reply.h).
// No lock needed: RPCs run only in the application task, so cmd/cmore never
// overlap.
static char cli_resp_buf[NODE_PROTO_CLI_RESPONSE_MAX];
static size_t cli_resp_len;     // total bytes of the current response
static size_t cli_resp_off;     // next unsent offset into cli_resp_buf
static uint32_t cli_resp_seq;   // generation id, bumped on every new cmd
static bool cli_resp_pending;   // the command answers later (node_proto_cli_defer)

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

int node_proto_init(const node_proto_hooks_t *hooks)
{
  s_hooks = *hooks;

  // Listen for gateway advertisements
  core_log(CORE_LOG_INFO, "Initializing UDP RPC server on port %d\n", NODE_PROTO_ADVERTISE_PORT);
  s_adv_udp = net_udp_open(NODE_PROTO_ADVERTISE_PORT, UDP_HOP_LIMIT, adv_rx_cb, NULL);
  if (s_adv_udp == NULL) {
    core_log(CORE_LOG_ERROR, "ERROR: Failed to initialize UDP RPC server\n");
    return -1;
  }

  // Serve RPC requests
  if (coap_server_init(COAP_SERVER_PORT, coap_rpc_cb, NULL) != 0) {
    core_log(CORE_LOG_ERROR, "ERROR: Failed to initialize CoAP RPC server\n");
    return -1;
  }
  return 0;
}

void node_proto_link_changed(net_link_state_t state, bool rejoined)
{
  // Off the network: the gateway's confirmation of us is no longer a fact.
  if (state == NET_LINK_DOWN) {
    registration_invalidate("link down");
  }

  // Sockets may have gone deaf across the loss, so rebuild both. The
  // boot-time sockets (no prior disconnect) are left untouched.
  if (state == NET_LINK_UP && rejoined) {
    net_reopen_adv_socket(NULL);
    if (coap_server_reopen() != 0) {
      core_log(CORE_LOG_ERROR, "CoAP socket reopen failed\n");
    }
  }
}

bool node_proto_is_registered(void)
{
  registration_check_contact();
  return last_advertisement.confirmed;
}

// -----------------------------------------------------------------------------
//                          Private Function Definitions
// -----------------------------------------------------------------------------

// An EUI-64 as the gateway keys nodes: "XX:XX:XX:XX:XX:XX:XX:XX", upper case,
// in exactly 24 bytes. (sprintf's "%02X:" would put its NUL one past the end.)
static void eui64_to_string(const uint8_t eui64[8], char str[24])
{
  static const char hex[] = "0123456789ABCDEF";
  for (size_t i = 0; i < 8; i++) {
    str[i * 3] = hex[eui64[i] >> 4];
    str[i * 3 + 1] = hex[eui64[i] & 0x0F];
    str[i * 3 + 2] = (i < 7) ? ':' : '\0';
  }
}

// Same text form the gateway address has always been shown in: eight
// uncompressed groups of four hex digits.
static void addr_to_string(const net_addr_t *addr, char *str, size_t str_len)
{
  const uint8_t *a = addr->bytes;
  snprintf(str, str_len, "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
           a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
           a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]);
}

// ms since an uptime stamp; a stamp of 0 means "never", so the age is measured
// from boot.
static uint32_t age_since_ms(uint64_t stamp_ms)
{
  uint64_t age = core_uptime_ms() - stamp_ms;
  return (age > UINT32_MAX) ? UINT32_MAX : (uint32_t)age;
}

// "Registered" means the gateway has answered our registration with a request
// since we last had contact. Once contact is lost it is a memory, not a fact,
// and `net` must not print it as one (a board long off the air would still
// print "Registered: Yes"). Clearing it also makes the next advertisement re-send
// registration (udp_rpc_handler), which a gateway that dropped us during the
// outage needs.
static void registration_invalidate(const char *reason)
{
  if (!last_advertisement.confirmed) {
    return;
  }
  last_advertisement.confirmed = false;
  core_log(CORE_LOG_INFO, "Registration invalidated: %s\n", reason);
}

// The latch against the two contact clocks. It is evaluated wherever the
// latch is read or acted on — an advertisement, a request, a query — rather
// than on a timer, so it is current at every use on every device and no lost
// timer can leave it stale.
static void registration_check_contact(void)
{
  if (!last_advertisement.confirmed) {
    return;
  }
  uint32_t adv_age_ms = age_since_ms(last_adv_ms);
  uint32_t req_age_ms = age_since_ms(last_request_ms);
  if (node_contact_stale(adv_age_ms, req_age_ms)) {
    char reason[64];
    snprintf(reason, sizeof(reason), "no advertisement for %lu s, no request for %lu s",
             (unsigned long)(adv_age_ms / 1000U), (unsigned long)(req_age_ms / 1000U));
    registration_invalidate(reason);
  }
}

// Tell the device which feature sets the request it just applied wrote to.
// Called with the lock held, so the poll never waits on it a second time.
// The names of the sets the gateway wrote go into names (empty when none)
// for the caller to log once it has released the lock: the log can block
// on the USB console.
static void report_props_written(char *names, size_t size)
{
  uint32_t written = data_model_take_written_mask();
  names[0] = '\0';
  size_t len = 0;
  for (size_t i = 0; written != 0 && i < data_model_set_count() && len < size; i++) {
    if (written & (1UL << i)) {
      int n = snprintf(names + len, size - len, "%s%s", len ? " " : "", data_model_set_at(i)->name);
      len += n > 0 ? (size_t)n : 0;
    }
  }
  if (written != 0 && s_hooks.on_props_written != NULL) {
    s_hooks.on_props_written(written);
  }
  uint32_t ask = data_model_take_guard_mask();
  if (ask != 0 && s_hooks.on_guards_pending != NULL) {
    s_hooks.on_guards_pending(ask);
  }
}

static void process_advertisement_stats(const Advertisement *adv)
{
  if (s_hooks.on_time_sync != NULL) {
    s_hooks.on_time_sync(adv->timestamp);
  }

  // Track advertisement timing
  uint64_t now_ms = core_uptime_ms();

  adv_count++;
  s_adv_heard = true;

  if (last_adv_ms != 0) {
    // Calculate interval since last advertisement
    uint32_t interval_ms = (uint32_t)(now_ms - last_adv_ms);

    interval_last_ms = interval_ms;
    interval_sum_ms += interval_ms;
    if (interval_ms < interval_min_ms) interval_min_ms = interval_ms;
    if (interval_ms > interval_max_ms) interval_max_ms = interval_ms;
  }

  uint32_t crit = core_crit_enter();
  last_adv_ms = now_ms;
  s_status_word = adv->mcast_status_word;
  core_crit_exit(crit);

  // Broadcast reception is healthy — reset the poll-vs-broadcast health counter.
  s_polls_since_broadcast = 0;

  // Handle mcast_status_word bitmask
  if (s_hooks.on_gateway_status != NULL) {
    s_hooks.on_gateway_status(adv->mcast_status_word);
  }
}

// Runs in the application task (called from node_proto_link_changed or posted
// from node_proto_rpc). Rebuilds the advertisement listen socket to recover
// broadcast reception after a reconnect or a detected multicast outage. A
// failed reopen is retried by the next rejoin or by the poll-vs-broadcast
// health check, so no explicit retry is scheduled here.
static void net_reopen_adv_socket(void *arg)
{
    (void)arg;
    int ret = net_udp_reopen(s_adv_udp);
    if (ret == 0) {
        s_adv_socket_reopens++;
        core_log(CORE_LOG_INFO, "Advertisement socket re-established (reopen #%lu)\n",
                 (unsigned long)s_adv_socket_reopens);
    } else {
        core_log(CORE_LOG_ERROR, "Advertisement socket reopen failed (%ld)\n", (long)ret);
    }
}

/**
 * @brief Delayed registration handler - sends registration message to gateway
 * @param arg Unused parameter (required by core_fn_t signature)
 */
static void send_registration_handler(void *arg)
{
  (void)arg;  // Unused
  s_reg_pending = false;

  // A request arrived while this one waited: the gateway has us already, and
  // a register now would read to it as a reboot.
  if (last_advertisement.confirmed) {
    return;
  }

  // Register once routable, not only once the link is up: a node can carry
  // unicast for hours before its stack calls the link up, relaying for
  // children, and it should be polled there (net_is_routable). The next
  // advertisement retries a deferred registration.
  if (!net_is_routable()) {
    core_log(CORE_LOG_INFO, "Deferring registration until routable (link state %d)\n",
             (int)net_link_state());
    return;
  }

  // Check if we have a valid gateway address
  if (gateway_ip_str[0] == '\0') {
    core_log(CORE_LOG_WARNING, "No gateway address available for registration\n");
    return;
  }

  // ["register", [link_mac, device_id]]: the link's MAC, the one this mesh
  // knows the node by, and the unit's own identity. A gateway that reads
  // only the first keys the node on its link, as before.
  uint8_t link_mac[8];
  net_get_eui64(link_mac);
  uint8_t device_id[8];
  if (s_hooks.device_id != NULL) {
    s_hooks.device_id(device_id);
  } else {
    memcpy(device_id, link_mac, sizeof device_id);
  }
  char link_str[3 * sizeof(link_mac)];     // "XX:XX:XX:XX:XX:XX:XX:XX"
  char device_str[3 * sizeof(device_id)];
  eui64_to_string(link_mac, link_str);
  eui64_to_string(device_id, device_str);

  QCBOREncodeContext encode_ctx;
  uint8_t cbor_buffer[256];  // Buffer for CBOR encoded data
  UsefulBuf cbor_buf = {cbor_buffer, sizeof(cbor_buffer)};
  UsefulBufC encoded_rpc;

  QCBOREncode_Init(&encode_ctx, cbor_buf);
  QCBOREncode_OpenArray(&encode_ctx);
  QCBOREncode_AddText(&encode_ctx, UsefulBuf_FROM_SZ_LITERAL("register"));
  QCBOREncode_OpenArray(&encode_ctx);
  QCBOREncode_AddSZString(&encode_ctx, link_str);
  QCBOREncode_AddSZString(&encode_ctx, device_str);
  QCBOREncode_CloseArray(&encode_ctx);
  QCBOREncode_CloseArray(&encode_ctx);
  QCBORError encode_error = QCBOREncode_Finish(&encode_ctx, &encoded_rpc);
  if (encode_error != QCBOR_SUCCESS) {
    core_log(CORE_LOG_ERROR, "ERROR: Failed to encode CBOR registration message (error: %d)\n", encode_error);
    return;
  }

  core_log(CORE_LOG_INFO, "Sending registration to gateway (%zu bytes)\n", encoded_rpc.len);

  // Send the registration RPC call to the gateway from a fresh endpoint, so a
  // socket gone deaf across a rejoin can never swallow it.
  net_udp_t tx = net_udp_open(0, UDP_HOP_LIMIT, NULL, NULL);
  int sent = (tx != NULL)
                 ? net_udp_sendto(tx, &last_advertisement.remote_addr, NODE_PROTO_REGISTER_PORT,
                                  (const uint8_t *)encoded_rpc.ptr, encoded_rpc.len)
                 : -1;
  net_udp_close(tx);
  if (sent != 0) {
    core_log(CORE_LOG_ERROR, "ERROR: Failed to send registration RPC\n");
  } else {
    core_log(CORE_LOG_INFO, "UDP RPC sent successfully (%zu bytes)\n", encoded_rpc.len);
  }
}

// Advertisement datagram: unwrap the [name, [args]] frame and dispatch it.
static void adv_rx_cb(net_udp_t udp, const net_addr_t *src, uint16_t src_port,
                      const uint8_t *data, size_t len, int hop_limit, void *ctx)
{
  (void)udp;
  (void)src_port;
  (void)ctx;

  core_log(CORE_LOG_DEBUG, "UDP RPC received (%d bytes), hop limit: %d\n", (int)len, hop_limit);
  if (hop_limit >= 0 && hop_limit < 10) {
    // If this warning fires, most likely the sender has not set the hop limit correctly.
    core_log(CORE_LOG_WARNING, "WARNING: Received UDP RPC with low hop limit (%d), possible routing issue\n", hop_limit);
  }

  QCBORDecodeContext decoder;
  char command[RPC_COMMAND_MAX_LEN];
  if (rpc_frame_parse(data, len, &decoder, command) != NULL) {
    return;  // malformed frame, already logged
  }
  udp_rpc_handler(src, command, &decoder);
}

static void udp_rpc_handler(const net_addr_t *remote_addr, const char *command, QCBORDecodeContext *args_decoder)
{
  if (strcmp(command, "advertisement") == 0) {
    // Against the gap this advertisement ends: past both contact bounds, the
    // latch is cleared and this advertisement re-sends registration.
    registration_check_contact();

    // Decode args: [hash (8-byte string), timestamp (uint64), mcast_status_word (uint64), window (uint32)]
    Advertisement temp_advertisement;
    QCBORItem item;
    UsefulBufC hash_buf;

    QCBORDecode_EnterArray(args_decoder, &item);
    QCBORDecode_GetByteString(args_decoder, &hash_buf);
    // Validate hash length
    if (hash_buf.len != 8) {
      core_log(CORE_LOG_ERROR, "ERROR: Hash length is %zu, expected 8 bytes\n", hash_buf.len);
      return;
    }

    // Check if hash matches last advertisement (not a new or rebooted Gateway).
    // The hash is 8 raw bytes, not a string: compare all of them.
    if (memcmp(hash_buf.ptr, last_advertisement.hash, 8) == 0) {
      // Same gateway, but have we confirmed registration yet?
      // (After we see a new hash, we must also see a CoAP request from the same gateway before ignoring advertisements)
      if (last_advertisement.confirmed) {
        temp_advertisement.confirmed = true;
      } else {
        temp_advertisement.confirmed = false;
        core_log(CORE_LOG_DEBUG, "Got advertisement from unacknowledged GW, will re-send registration...\n");
      }
    } else {
      // New hash - invalidate snapshot to force full fget on next get
      data_model_invalidate_snapshot();
      temp_advertisement.confirmed = false;
    }
    memcpy(temp_advertisement.hash, hash_buf.ptr, 8);

    QCBORDecode_GetUInt64(args_decoder, &temp_advertisement.timestamp);
    QCBORDecode_GetUInt64(args_decoder, &temp_advertisement.mcast_status_word);

    uint64_t window_u64;
    QCBORDecode_GetUInt64(args_decoder, &window_u64);
    temp_advertisement.window = (uint32_t)window_u64;

    // The spread is optional: a gateway that predates it sends four arguments.
    // Only its absence is forgiven; any earlier error still fails Finish.
    uint64_t spread_u64 = 0;
    if (QCBORDecode_GetError(args_decoder) == QCBOR_SUCCESS) {
      QCBORDecode_GetUInt64(args_decoder, &spread_u64);
      if (QCBORDecode_GetError(args_decoder) == QCBOR_ERR_NO_MORE_ITEMS) {
        (void)QCBORDecode_GetAndResetError(args_decoder);
        spread_u64 = 0;
      }
    }
    temp_advertisement.spread = (uint32_t)(spread_u64 > REGISTRATION_DELAY_MAX_S ? REGISTRATION_DELAY_MAX_S : spread_u64);

    QCBORDecode_ExitArray(args_decoder);

    // Check for any decode errors and validate complete consumption
    QCBORError decode_error = QCBORDecode_Finish(args_decoder);
    if (decode_error != QCBOR_SUCCESS) {
      core_log(CORE_LOG_ERROR, "ERROR: CBOR decode/finish error: %d\n", decode_error);
      return;
    }

    temp_advertisement.remote_addr = *remote_addr; // Store remote address

    // All validation passed - copy to the static advertisement
    memcpy(&last_advertisement, &temp_advertisement, sizeof(Advertisement));

    core_log(CORE_LOG_DEBUG, "Advertisement received: gateway_addr=%s, hash=%02x%02x%02x%02x%02x%02x%02x%02x, timestamp=%llu, mcast_status_word=0x%04llx, window=%lu\n",
           gateway_ip_str,
           last_advertisement.hash[0], last_advertisement.hash[1], last_advertisement.hash[2], last_advertisement.hash[3],
           last_advertisement.hash[4], last_advertisement.hash[5], last_advertisement.hash[6], last_advertisement.hash[7],
           (unsigned long long)last_advertisement.timestamp, (unsigned long long)last_advertisement.mcast_status_word, (unsigned long)last_advertisement.window);

    process_advertisement_stats(&last_advertisement);

    if (last_advertisement.confirmed) {
      return;  // Already confirmed, no further action needed
    }

    addr_to_string(&last_advertisement.remote_addr, gateway_ip_str, sizeof(gateway_ip_str));

    // Tell the device where its gateway is (file transfers are fetched from it)
    if (s_hooks.on_gateway_address != NULL) {
      s_hooks.on_gateway_address(gateway_ip_str);
    }

    // One registration pending at a time: this advertisement is its retry
    // only once the last one has run.
    if (s_reg_pending && core_uptime_ms() <= s_reg_due_ms + REGISTRATION_PENDING_GRACE_MS) {
      return;
    }

    // Schedule registration at a random point in the gateway's spread, which
    // it sizes to the nodes it expects to register, or in the window when it
    // sends no spread.
    uint32_t span_s = (last_advertisement.spread > 0) ? last_advertisement.spread : last_advertisement.window;
    if (span_s > REGISTRATION_DELAY_MAX_S) {
      span_s = REGISTRATION_DELAY_MAX_S;
    }
    uint32_t delay_ms = 0;
    if (span_s > 0) {
      delay_ms = core_random32() % (span_s * 1000U);
    }
    core_log(CORE_LOG_INFO, "Scheduling registration in %lu ms (window=%lu s, spread=%lu s)\n",
             (unsigned long)delay_ms, (unsigned long)last_advertisement.window,
             (unsigned long)last_advertisement.spread);
    s_reg_pending = true;
    s_reg_due_ms = core_uptime_ms() + delay_ms;
    static core_place_t s_later;
    core_post_delayed(&s_later, send_registration_handler, NULL, delay_ms);

  } else {
    core_log(CORE_LOG_WARNING, "Unknown UDP RPC command: %s\n", command);
  }
}

static rpc_reply_t coap_rpc_cb(const char *command, QCBORDecodeContext *args, UsefulBuf buf, void *ctx)
{
  (void)ctx;
  return node_proto_rpc(command, args, buf);
}

// Emit the next chunk at cli_resp_off and advance it. Handles the empty-response
// case (len == 0) as a single [seq, false, ""] chunk.
static rpc_reply_t cli_emit_next_chunk(UsefulBuf buf)
{
  size_t remaining = cli_resp_len - cli_resp_off;
  size_t chunk = (remaining > CLI_CHUNK_TEXT_LEN) ? CLI_CHUNK_TEXT_LEN : remaining;
  bool more = (cli_resp_off + chunk) < cli_resp_len;
  rpc_reply_t reply = rpc_reply_cli_chunk(buf, RPC_CODE_CONTENT, cli_resp_seq, more,
                                          cli_resp_buf + cli_resp_off, chunk);
  cli_resp_off += chunk;
  return reply;
}

// ["lget", [cursor, max_bytes]] -> [ring_id, first, next, end, records]
// (GatewayProtocol.md 4.6): whole records from the cursor, or from the oldest
// when the cursor is not in the ring, written straight into the reply. The
// read removes nothing, so a lost reply is only asked again.
static rpc_reply_t lget_reply(QCBORDecodeContext *args, UsefulBuf buf)
{
  QCBORItem item;
  QCBORDecode_EnterArray(args, &item);
  uint16_t count = item.uDataType == QCBOR_TYPE_ARRAY ? item.val.uCount : 0;
  uint64_t cursor = 0;
  uint64_t max_bytes = LGET_DEFAULT_BYTES;
  QCBORDecode_GetUInt64(args, &cursor);
  if (count >= 2) {
    QCBORDecode_GetUInt64(args, &max_bytes);
  }
  QCBORDecode_ExitArray(args);
  if (QCBORDecode_GetError(args) != QCBOR_SUCCESS || count < 1 || cursor > UINT32_MAX) {
    core_log(CORE_LOG_ERROR, "ERROR: Invalid lget args\n");
    return rpc_reply_cbor_string(buf, RPC_CODE_BAD_REQUEST, "Invalid lget args");
  }
  // Room for the envelope (the array, four numbers, the byte string's head).
  size_t room = buf.len > 64 ? buf.len - 64 : 0;
  if (max_bytes > LGET_MAX_BYTES) {
    max_bytes = LGET_MAX_BYTES;
  }
  if (max_bytes > room) {
    max_bytes = room;
  }

  // The four numbers are written once the read says what they are, so the
  // records go first into the reply's own tail and are moved down after.
  QCBOREncodeContext ctx;
  QCBOREncode_Init(&ctx, buf);
  QCBOREncode_OpenArray(&ctx);
  log_ring_pos_t pos;
  uint8_t *tail = (uint8_t *)buf.ptr + buf.len - (size_t)max_bytes;
  size_t n = log_ring_read((uint32_t)cursor, tail, (size_t)max_bytes, &pos);
  QCBOREncode_AddUInt64(&ctx, pos.ring_id);
  QCBOREncode_AddUInt64(&ctx, pos.first);
  QCBOREncode_AddUInt64(&ctx, pos.next);
  QCBOREncode_AddUInt64(&ctx, pos.end);
  UsefulBuf place;
  QCBOREncode_OpenBytes(&ctx, &place);
  if (place.ptr == NULL || (uint8_t *)place.ptr > tail) {
    return rpc_reply_bare(RPC_CODE_INTERNAL_ERROR);
  }
  memmove(place.ptr, tail, n);
  QCBOREncode_CloseBytes(&ctx, n);
  QCBOREncode_CloseArray(&ctx);
  UsefulBufC encoded;
  if (QCBOREncode_Finish(&ctx, &encoded) != QCBOR_SUCCESS) {
    return rpc_reply_bare(RPC_CODE_INTERNAL_ERROR);
  }
  rpc_reply_t reply = { .code = RPC_CODE_CONTENT, .body = encoded };
  return reply;
}

rpc_reply_t node_proto_rpc(const char *command, QCBORDecodeContext *args_decoder, UsefulBuf buf)
{
  rpc_reply_t response;

  // The gateway unicast to us: that is contact on the request clock, and it
  // is the proof of registration. Judge the silence it ends first, so a
  // request after contact was lost confirms registration afresh. Before any
  // advertisement since boot it proves nothing yet (s_adv_heard): the request
  // is answered, and the first advertisement registers the node.
  registration_check_contact();
  uint64_t now_ms = core_uptime_ms();
  uint32_t crit = core_crit_enter();
  last_request_ms = now_ms;
  core_crit_exit(crit);
  if (!last_advertisement.confirmed && s_adv_heard) {
    last_advertisement.confirmed = true;
    core_log(CORE_LOG_INFO, "Registration confirmed.\n");
    if (s_hooks.on_registered != NULL) {
      s_hooks.on_registered();
    }
  }

  // Poll-vs-broadcast health check: count gateway polls (get/fget only — not
  // operator cmd/cmore/tst) serviced with no broadcast since the last reset.
  // Armed only once established (adv_count > 0). Reaching the threshold means
  // unicast works but multicast doesn't, so the advertisement socket is presumed
  // broken and rebuilt. s_polls_since_broadcast resets on every received broadcast
  // (process_advertisement_stats), so it only climbs during a real outage.
  if (s_hooks.max_polls_without_broadcast > 0 && adv_count > 0 &&
      (strcmp(command, "get") == 0 || strcmp(command, "fget") == 0)) {
    if (++s_polls_since_broadcast >= s_hooks.max_polls_without_broadcast) {
      s_polls_since_broadcast = 0;
      core_log(CORE_LOG_WARNING,
                    "No broadcast in %u polls - reopening advertisement socket\n",
                    (unsigned)s_hooks.max_polls_without_broadcast);
      core_post(net_reopen_adv_socket, NULL);
    }
  }

  bool is_get = strcmp(command, "get") == 0;
  char written[64];   // the sets a get or fget wrote, logged after the hold
  written[0] = '\0';
  if ((is_get || strcmp(command, "fget") == 0) && !data_model_lock(0)) {
    // The application holds the data model (a dm.batch()). Answering with
    // what is there could report a half-written set, and waiting would stall
    // the application task: answer busy now, and the gateway retries shortly.
    core_log(CORE_LOG_WARNING, "%s: the data model is busy\n", command);
    response = rpc_reply_cbor_string(buf, RPC_CODE_SERVICE_UNAVAILABLE, "Data model busy");

  } else if (strcmp(command, "fget") == 0) {  // Full get - return complete state
    // Process desired properties from args if any. fget ignores ondemand_targets
    // (full state is returned regardless of deadband), so pass NULL. The
    // decode and the reply are one hold of the lock.
    if (data_model_process_args(args_decoder, NULL) != 0) {
      core_log(CORE_LOG_ERROR, "ERROR: Failed to process args for fget\n");
      response = rpc_reply_cbor_string(buf, RPC_CODE_BAD_REQUEST, "Invalid args");
    } else {
      // Return complete current state
      response = data_model_build_fget_reply(buf);
    }
    report_props_written(written, sizeof written);
    data_model_unlock();

  } else if (is_get) {  // Differential get - return only changed state
    // Process desired properties + ondemand_targets from args.
    uint64_t targeted[DM_MAX_SETS];
    if (data_model_process_args(args_decoder, targeted) != 0) {
      core_log(CORE_LOG_ERROR, "ERROR: Failed to process args for get\n");
      response = rpc_reply_cbor_string(buf, RPC_CODE_BAD_REQUEST, "Invalid args");
    } else {
      // Return differential state, force-reporting any targeted props.
      response = data_model_build_get_reply(buf, targeted);
    }
    report_props_written(written, sizeof written);
    data_model_unlock();

  } else if (strcmp(command, "cmd") == 0 && s_hooks.cli_exec != NULL) {  // CLI command - remote command line access
    // Decode command string argument: ["cmd", ["command_line_string"]]
    QCBORItem item;
    QCBORDecode_EnterArray(args_decoder, &item);
    UsefulBufC cmd_buf;
    QCBORDecode_GetTextString(args_decoder, &cmd_buf);
    QCBORDecode_ExitArray(args_decoder);

    if (QCBORDecode_GetError(args_decoder) != QCBOR_SUCCESS || cmd_buf.len == 0 || cmd_buf.len >= NODE_PROTO_CLI_LINE_MAX) {
      core_log(CORE_LOG_ERROR, "ERROR: Invalid command string in cmd RPC\n");
      response = rpc_reply_cbor_string(buf, RPC_CODE_BAD_REQUEST, "Invalid command string");
    } else {
      // Copy command to mutable buffer and execute
      char cmd_line[NODE_PROTO_CLI_LINE_MAX];
      memcpy(cmd_line, cmd_buf.ptr, cmd_buf.len);
      cmd_line[cmd_buf.len] = '\0';

      core_log(CORE_LOG_INFO, "Remote CLI command: %s\n", cmd_line);

      // Execute into the chunk buffer; the gateway pulls the result with
      // `cmore`. A command that answers later (node_proto_cli_defer) leaves
      // the reply pending: an empty chunk with more set, the same to each
      // `cmore` until node_proto_cli_answer().
      cli_resp_seq++;
      cli_resp_pending = false;
#if defined(NODESCALE_SECURE_BUILD)
      // A secure build answers only the read-only lines over the mesh
      // (cli_policy.h). The refusal replaces the buffer, so no `cmore` can
      // pull an earlier command's output after it.
      if (!cli_policy_mesh_allowed(cmd_line)) {
        core_log(CORE_LOG_WARNING, "Remote CLI command refused: USB only\n");
        strcpy(cli_resp_buf, CLI_POLICY_REFUSAL);
      } else
#endif
      s_hooks.cli_exec(cmd_line, cli_resp_buf, sizeof(cli_resp_buf));

      cli_resp_len = strlen(cli_resp_buf);
      cli_resp_off = 0;
      response = cli_resp_pending ? rpc_reply_cli_chunk(buf, RPC_CODE_CONTENT, cli_resp_seq, true, "", 0)
                                  : cli_emit_next_chunk(buf);
    }

  } else if (strcmp(command, "cmore") == 0 && s_hooks.cli_exec != NULL) {  // Continue a chunked CLI response
    // Decode the generation id: ["cmore", [seq]]
    QCBORItem item;
    QCBORDecode_EnterArray(args_decoder, &item);
    uint64_t req_seq = 0;
    QCBORDecode_GetUInt64(args_decoder, &req_seq);
    QCBORDecode_ExitArray(args_decoder);

    if (QCBORDecode_GetError(args_decoder) != QCBOR_SUCCESS) {
      core_log(CORE_LOG_ERROR, "ERROR: Invalid cmore args\n");
      response = rpc_reply_cbor_string(buf, RPC_CODE_BAD_REQUEST, "Invalid cmore args");
    } else if ((uint32_t)req_seq == cli_resp_seq && cli_resp_pending) {
      // Not answered yet: ask again.
      response = rpc_reply_cli_chunk(buf, RPC_CODE_CONTENT, cli_resp_seq, true, "", 0);
    } else if ((uint32_t)req_seq != cli_resp_seq || cli_resp_off >= cli_resp_len) {
      // Stale generation (a newer cmd replaced the buffer) or nothing left:
      // tell the gateway to stop with an empty terminal chunk.
      response = rpc_reply_cli_chunk(buf, RPC_CODE_CONTENT, cli_resp_seq, false, "", 0);
    } else {
      response = cli_emit_next_chunk(buf);
    }

  } else if (strcmp(command, "lget") == 0) {  // Read the tokenized log from a cursor
    response = lget_reply(args_decoder, buf);

  } else {
    core_log(CORE_LOG_WARNING, "Unknown CoAP RPC command: %s\n", command);
    response = rpc_reply_cbor_string(buf, RPC_CODE_METHOD_NOT_ALLOWED, "Unknown command");
  }

  if (written[0] != '\0') {
    core_log(CORE_LOG_INFO, "Gateway wrote %s\n", written);
  }
  return response;
}

uint32_t node_proto_cli_defer(void)
{
  cli_resp_pending = true;
  return cli_resp_seq;
}

void node_proto_cli_answer(uint32_t token, const char *text)
{
  if (!cli_resp_pending || token != cli_resp_seq) {
    return;   // a newer `cmd` replaced this one
  }
  // After what the command printed before it deferred, on a line of its own.
  size_t len = strlen(cli_resp_buf);
  if (len > 0 && len + 1 < sizeof(cli_resp_buf) && text[0] != '\0') {
    cli_resp_buf[len++] = '\n';
  }
  strncpy(cli_resp_buf + len, text, sizeof(cli_resp_buf) - len - 1);
  cli_resp_buf[sizeof(cli_resp_buf) - 1] = '\0';
  cli_resp_len = strlen(cli_resp_buf);
  cli_resp_off = 0;
  cli_resp_pending = false;
}

void node_proto_get_stats(node_proto_stats_t *stats)
{
  if (stats == NULL) return;

  // Copy gateway IP string
  strncpy(stats->gateway_ip, gateway_ip_str, sizeof(stats->gateway_ip) - 1);
  stats->gateway_ip[sizeof(stats->gateway_ip) - 1] = '\0';

  stats->mcast_status_word = last_advertisement.mcast_status_word;
  stats->confirmed = node_proto_is_registered();
  stats->adv_count = adv_count;
  stats->last_update_ms = age_since_ms(last_adv_ms);
  stats->last_request_ms = age_since_ms(last_request_ms);

  stats->interval_min_ms = (interval_min_ms == UINT32_MAX) ? 0 : interval_min_ms;
  stats->interval_max_ms = interval_max_ms;
  stats->interval_last_ms = interval_last_ms;
  stats->interval_sum_ms = interval_sum_ms;
  stats->adv_socket_reopens = s_adv_socket_reopens;
}

void node_proto_contact(node_proto_contact_t *out)
{
  uint32_t crit = core_crit_enter();
  uint64_t adv_ms = last_adv_ms;
  uint64_t request_ms = last_request_ms;
  uint64_t word = s_status_word;
  core_crit_exit(crit);
  out->heard = adv_ms != 0;
  out->status_word = word;
  out->adv_age_ms = age_since_ms(adv_ms);
  out->request_age_ms = age_since_ms(request_ms);
}

void node_proto_reset_stats(void)
{
  // last_adv_ms and last_request_ms are deliberately preserved: time of last
  // contact is a fact, not a statistic, and zeroing it would report
  // age-since-boot, could falsely trigger an application's loss-of-comms safe state
  // and would unregister the node.
  // s_adv_socket_reopens is likewise preserved: it is a fault tally meant to
  // reveal whether the broadcast-RX recovery has fired over the unit's life, so
  // a routine `net clear` (used to re-measure intervals) must not erase it.
  adv_count = 0;
  interval_min_ms = UINT32_MAX;
  interval_max_ms = 0;
  interval_last_ms = 0;
  interval_sum_ms = 0;
}
