// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// node_proto: `register` with the device id beside the link's MAC, a
// request before any advertisement not confirming registration, one
// registration pending at a time over the gateway's spread, and
// the remote CLI's `cmd` and `cmore`, chunked and deferred.
//
// Built twice: as a dev build, and with NODESCALE_SECURE_BUILD, where `cmd`
// answers only the mesh-read lines of shared/mesh_commands.py (every entry
// and a few lines no entry allows, from its --vectors) and a refusal leaves
// nothing of an earlier command for `cmore` to pull.
//
// node_proto_rpc() is called as the CoAP server would; the network and the
// task loop are stubs. A deferring command answers empty chunks with more set
// until node_proto_cli_answer(), then pages as any other.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "node_proto.h"
#include "coap_server.h"
#include "net_port.h"
#include "core_port.h"
#include "log_ring.h"
#include "data_model.h"
#include "qcbor/qcbor_decode.h"
#include "qcbor/qcbor_encode.h"
#include "qcbor/qcbor_spiffy_decode.h"
#if defined(NODESCALE_SECURE_BUILD)
#include <stdbool.h>
#include "cli_policy.h"
#include "mesh_vectors.h"
#endif

// ----------------------------------------------------------------- stubs

// The advertisement listener, the last datagram sent and the last delayed
// call, captured so a test can drive registration.
static net_udp_rx_cb_t s_adv_cb;
static uint8_t s_sent[256];
static size_t s_sent_len;
static uint16_t s_sent_port;
static core_fn_t s_delayed;
static uint32_t s_delay_ms;
static uint32_t s_random = 4;
static const uint8_t LINK_MAC[8] = { 0x00, 0x00, 0x5E, 0xEF, 0x10, 0x00, 0x00, 0x08 };

net_udp_t net_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t cb, void *ctx)
{
  (void)hop_limit; (void)ctx;
  if (port == NODE_PROTO_ADVERTISE_PORT) {
    s_adv_cb = cb;
  }
  return (net_udp_t)1;
}
int net_udp_reopen(net_udp_t udp) { (void)udp; return 0; }
void net_udp_close(net_udp_t udp) { (void)udp; }
int net_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t port, const uint8_t *data, size_t len)
{
  (void)udp; (void)dst;
  assert(len <= sizeof s_sent);
  memcpy(s_sent, data, len);
  s_sent_len = len;
  s_sent_port = port;
  return 0;
}
net_link_state_t net_link_state(void) { return NET_LINK_UP; }
bool net_is_routable(void) { return true; }
void net_get_eui64(uint8_t eui64[8]) { memcpy(eui64, LINK_MAC, 8); }
uint32_t core_random32(void) { return s_random; }
int coap_server_init(uint16_t port, coap_rpc_handler_t handler, void *ctx)
{
  (void)port; (void)handler; (void)ctx;
  return 0;
}
int coap_server_reopen(void) { return 0; }
bool core_post(core_fn_t fn, void *arg) { (void)fn; (void)arg; return true; }
void core_post_delayed(core_place_t *place, core_fn_t fn, void *arg, uint32_t delay_ms)
{
  (void)place;
  (void)arg;
  s_delayed = fn;
  s_delay_ms = delay_ms;
}

// ----------------------------------------------------------------- the CLI

static uint32_t s_token;
static bool s_deferred;
static int s_exec_calls;   // lines that reached the console

// "echo <text>" prints at once; "later <text>" prints <text> and defers;
// "big" (and "dm fget", a mesh-read line) prints more than one chunk;
// "dm <text>" prints <text> at once, in both builds.
static void cli_exec(char *line, char *out, size_t out_len)
{
  s_deferred = false;
  s_exec_calls++;
  if (strncmp(line, "echo ", 5) == 0) {
    snprintf(out, out_len, "%s", line + 5);
  } else if (strncmp(line, "later ", 6) == 0) {
    snprintf(out, out_len, "%s", line + 6);
    s_token = node_proto_cli_defer();
    s_deferred = true;
  } else if (strcmp(line, "later") == 0) {
    out[0] = '\0';
    s_token = node_proto_cli_defer();
    s_deferred = true;
  } else if (strcmp(line, "big") == 0 || strcmp(line, "dm fget") == 0) {
    size_t n = 0;
    while (n + 1 < out_len && n < 1000) {
      out[n] = (char)('a' + n % 26);
      n++;
    }
    out[n] = '\0';
  } else if (strncmp(line, "dm ", 3) == 0) {
    // A mesh-read line ("dm *") that echoes, for the tests both builds run.
    snprintf(out, out_len, "%s", line + 3);
  } else {
    snprintf(out, out_len, "?");
  }
}

// ----------------------------------------------------------------- helpers

typedef struct {
  uint64_t seq;
  bool more;
  char text[1100];
} chunk_t;

static chunk_t rpc(const char *verb, const char *text_arg, int64_t int_arg)
{
  uint8_t args_mem[256];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ args_mem, sizeof args_mem });
  QCBOREncode_OpenArray(&e);
  if (text_arg != NULL) {
    QCBOREncode_AddSZString(&e, text_arg);
  } else {
    QCBOREncode_AddInt64(&e, int_arg);
  }
  QCBOREncode_CloseArray(&e);
  UsefulBufC args;
  assert(QCBOREncode_Finish(&e, &args) == QCBOR_SUCCESS);

  QCBORDecodeContext d;
  QCBORDecode_Init(&d, args, QCBOR_DECODE_MODE_NORMAL);
  static uint8_t reply_mem[1100];
  rpc_reply_t r = node_proto_rpc(verb, &d, (UsefulBuf){ reply_mem, sizeof reply_mem });
  assert(r.code == RPC_CODE_CONTENT);

  chunk_t c = { 0 };
  QCBORDecodeContext rd;
  QCBORDecode_Init(&rd, r.body, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&rd, NULL);
  QCBORDecode_GetUInt64(&rd, &c.seq);
  QCBORDecode_GetBool(&rd, &c.more);
  UsefulBufC t;
  QCBORDecode_GetTextString(&rd, &t);
  QCBORDecode_ExitArray(&rd);
  assert(QCBORDecode_Finish(&rd) == QCBOR_SUCCESS);
  assert(t.len < sizeof c.text);
  memcpy(c.text, t.ptr, t.len);
  c.text[t.len] = '\0';
  return c;
}

static chunk_t cmd(const char *line) { return rpc("cmd", line, 0); }
static chunk_t cmore(uint64_t seq) { return rpc("cmore", NULL, (int64_t)seq); }

// ----------------------------------------------------------------- registration

static const uint8_t DEVICE_ID[8] = { 0x00, 0x00, 0x5E, 0xEF, 0x10, 0x00, 0x00, 0x0B };

static void device_id(uint8_t id[8]) { memcpy(id, DEVICE_ID, 8); }

// An advertisement with hash @p tag, window 5 s and, when @p spread is not
// negative, a fifth argument: the spread. Returns whether it scheduled a
// registration (s_delayed, s_delay_ms).
static bool advertise_word(uint8_t tag, int64_t spread, uint64_t status_word)
{
  uint8_t mem[64];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ mem, sizeof mem });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, "advertisement");
  QCBOREncode_OpenArray(&e);
  const uint8_t hash[8] = { tag, 1, 2, 3, 4, 5, 6, 7 };
  QCBOREncode_AddBytes(&e, (UsefulBufC){ hash, sizeof hash });
  QCBOREncode_AddUInt64(&e, 1791431529301ULL);
  QCBOREncode_AddUInt64(&e, status_word);
  QCBOREncode_AddUInt64(&e, 5);
  if (spread >= 0) {
    QCBOREncode_AddUInt64(&e, (uint64_t)spread);
  }
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC adv;
  assert(QCBOREncode_Finish(&e, &adv) == QCBOR_SUCCESS);

  net_addr_t gw = { .bytes = { 0xfd, 0xde, 0xad, 0x00, 0xbe, 0xef, [15] = 1 } };
  s_delayed = NULL;
  s_sent_len = 0;
  assert(s_adv_cb != NULL);
  s_adv_cb((net_udp_t)1, &gw, NODE_PROTO_ADVERTISE_PORT, adv.ptr, adv.len, 64, NULL);
  return s_delayed != NULL;
}

static bool advertise(uint8_t tag, int64_t spread)
{
  return advertise_word(tag, spread, 0);
}

// An advertisement from a gateway never heard before (hash @p tag), then the
// registration it schedules; returns its two strings.
static void advertise_and_register(uint8_t tag, char link[32], char device[32])
{
  assert(advertise(tag, -1));
  s_delayed(NULL);
  assert(s_sent_len > 0 && s_sent_port == NODE_PROTO_REGISTER_PORT);

  QCBORDecodeContext d;
  QCBORDecode_Init(&d, (UsefulBufC){ s_sent, s_sent_len }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  UsefulBufC verb, l, dv;
  QCBORDecode_GetTextString(&d, &verb);
  QCBORDecode_EnterArray(&d, NULL);
  QCBORDecode_GetTextString(&d, &l);
  QCBORDecode_GetTextString(&d, &dv);
  QCBORDecode_ExitArray(&d);
  QCBORDecode_ExitArray(&d);
  assert(QCBORDecode_Finish(&d) == QCBOR_SUCCESS);
  assert(verb.len == 8 && memcmp(verb.ptr, "register", 8) == 0);
  assert(l.len < 32 && dv.len < 32);
  memcpy(link, l.ptr, l.len);
  link[l.len] = '\0';
  memcpy(device, dv.ptr, dv.len);
  device[dv.len] = '\0';
}

// node_proto_contact(): nothing heard at boot, both clocks counting from boot;
// an advertisement brings its status word (all 64 bits, uninterpreted) and
// restarts its clock only; a request restarts the other; a word of 0 is a word.
// The first half runs first, before anything has been heard in this process;
// the second once the registration test has advertised and polled, with the
// clock still at 5 s.
extern uint64_t core_host_uptime_ms;

static void test_contact_at_boot(void)
{
  node_proto_contact_t c;
  core_host_uptime_ms = 5000;
  node_proto_contact(&c);
  assert(!c.heard && c.status_word == 0 && c.adv_age_ms == 5000 && c.request_age_ms == 5000);
}

static void test_contact(void)
{
  node_proto_contact_t c;
  const uint64_t word = 0x8000000000012345ULL;
  assert(advertise_word(0x90, -1, word));
  s_delayed(NULL);   // the registration it scheduled, so none is left pending
  core_host_uptime_ms = 7500;
  node_proto_contact(&c);
  assert(c.heard && c.status_word == word && c.adv_age_ms == 2500 && c.request_age_ms == 2500);

  cmd("echo poll");
  core_host_uptime_ms = 8000;
  node_proto_contact(&c);
  assert(c.adv_age_ms == 3000 && c.request_age_ms == 500 && c.status_word == word);

  advertise_word(0x90, -1, 0);
  core_host_uptime_ms = 9000;
  node_proto_contact(&c);
  assert(c.heard && c.status_word == 0 && c.adv_age_ms == 1000 && c.request_age_ms == 1500);
}

// After a reboot the gateway polls the node's old address before the node has
// heard an advertisement. The request is answered but does not confirm
// registration; the first advertisement registers, and the request after it
// confirms. Runs first: nothing has been advertised in this process yet.
static void test_request_before_advertisement_does_not_register(void)
{
  const node_proto_hooks_t hooks = { .cli_exec = cli_exec, .device_id = device_id };
  assert(node_proto_init(&hooks) == 0);
  assert(strcmp(cmd("dm early").text, "early") == 0);
  assert(!node_proto_is_registered());
  char link[32], device[32];
  advertise_and_register(0xA0, link, device);
  assert(!node_proto_is_registered());
  cmd("dm after");
  assert(node_proto_is_registered());
}

static void test_register_carries_device_id(void)
{
  const node_proto_hooks_t hooks = { .cli_exec = cli_exec, .device_id = device_id };
  assert(node_proto_init(&hooks) == 0);
  char link[32], device[32];
  advertise_and_register(0xA1, link, device);
  assert(strcmp(link, "00:00:5E:EF:10:00:00:08") == 0);
  assert(strcmp(device, "00:00:5E:EF:10:00:00:0B") == 0);
}

static void test_register_without_hook_sends_link_twice(void)
{
  const node_proto_hooks_t hooks = { .cli_exec = cli_exec };
  assert(node_proto_init(&hooks) == 0);
  char link[32], device[32];
  advertise_and_register(0xA2, link, device);
  assert(strcmp(link, "00:00:5E:EF:10:00:00:08") == 0);
  assert(strcmp(device, link) == 0);
}

// One registration pending at a time, its delay drawn from the spread when
// the gateway sends one, and none sent once a request has confirmed it.
static void test_one_registration_pending(void)
{
  const node_proto_hooks_t hooks = { .cli_exec = cli_exec, .device_id = device_id };
  assert(node_proto_init(&hooks) == 0);
  s_random = 123456;

  // A gateway with a spread: the delay is drawn from 200 s, not the 5 s window.
  assert(advertise(0xB0, 200));
  assert(s_delay_ms == 123456);
  core_fn_t pending = s_delayed;

  // The next advertisement, while that one waits, schedules nothing.
  assert(!advertise(0xB0, 200));

  // Once it has run, the next advertisement is its retry.
  pending(NULL);
  assert(s_sent_len > 0 && s_sent_port == NODE_PROTO_REGISTER_PORT);
  assert(advertise(0xB0, 200));

  // A request arrives while the retry waits: it is not sent.
  cmd("dm poll");
  assert(node_proto_is_registered());
  s_sent_len = 0;
  s_delayed(NULL);
  assert(s_sent_len == 0);

  // A gateway without a spread: the window, as before.
  assert(advertise(0xB1, -1));
  assert(s_delay_ms == 123456 % 5000);
  s_delayed(NULL);

  // A spread of 0 means none; a huge one is bounded (600 s).
  assert(advertise(0xB2, 0));
  assert(s_delay_ms == 123456 % 5000);
  s_delayed(NULL);
  s_random = 700000;
  assert(advertise(0xB3, 1000000));
  assert(s_delay_ms == 700000 % 600000);
  s_delayed(NULL);
  s_random = 4;

  // Forgiving a missing spread forgives nothing else: a timestamp that is not
  // an integer still rejects the advertisement.
  uint8_t mem[64];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ mem, sizeof mem });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, "advertisement");
  QCBOREncode_OpenArray(&e);
  const uint8_t hash[8] = { 0xB4, 1, 2, 3, 4, 5, 6, 7 };
  QCBOREncode_AddBytes(&e, (UsefulBufC){ hash, sizeof hash });
  QCBOREncode_AddSZString(&e, "noon");
  QCBOREncode_AddUInt64(&e, 0);
  QCBOREncode_AddUInt64(&e, 5);
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC adv;
  assert(QCBOREncode_Finish(&e, &adv) == QCBOR_SUCCESS);
  net_addr_t gw = { .bytes = { 0xfd, [15] = 1 } };
  s_delayed = NULL;
  s_adv_cb((net_udp_t)1, &gw, NODE_PROTO_ADVERTISE_PORT, adv.ptr, adv.len, 64, NULL);
  assert(s_delayed == NULL);
}

// ----------------------------------------------------------------- tests

static void test_immediate(void)
{
  chunk_t c = cmd("echo hello");
  assert(!c.more);
  assert(strcmp(c.text, "hello") == 0);
}

static void test_paged(void)
{
  chunk_t c = cmd("big");
  size_t total = strlen(c.text);
  assert(c.more && total == CLI_CHUNK_TEXT_LEN);
  while (c.more) {
    c = cmore(c.seq);
    total += strlen(c.text);
  }
  assert(total == 1000);
}

static void test_deferred(void)
{
  chunk_t c = cmd("later");
  assert(s_deferred);
  assert(c.more && c.text[0] == '\0');      // pending
  chunk_t p = cmore(c.seq);
  assert(p.more && p.text[0] == '\0');      // still pending
  assert(p.seq == c.seq);

  node_proto_cli_answer(s_token, "the answer");
  chunk_t a = cmore(c.seq);
  assert(!a.more);
  assert(strcmp(a.text, "the answer") == 0);
}

static void test_deferred_after_output(void)
{
  chunk_t c = cmd("later first part");
  assert(c.more && c.text[0] == '\0');
  node_proto_cli_answer(s_token, "second part");
  chunk_t a = cmore(c.seq);
  assert(!a.more);
  assert(strcmp(a.text, "first part\nsecond part") == 0);
}

static void test_deferred_long_answer_pages(void)
{
  chunk_t c = cmd("later");
  char text[1001];
  for (int i = 0; i < 1000; i++) {
    text[i] = (char)('A' + i % 26);
  }
  text[1000] = '\0';
  node_proto_cli_answer(s_token, text);
  size_t total = 0;
  do {
    c = cmore(c.seq);
    total += strlen(c.text);
  } while (c.more);
  assert(total == 1000);
}

static void test_replaced_answer_dropped(void)
{
  chunk_t c = cmd("later");
  uint32_t old_token = s_token;
  chunk_t n = cmd("echo newer");
  assert(n.seq != c.seq && !n.more && strcmp(n.text, "newer") == 0);
  node_proto_cli_answer(old_token, "stale");
  // The old generation is finished; the newer one is untouched.
  chunk_t o = cmore(c.seq);
  assert(!o.more && o.text[0] == '\0');
}

// ----------------------------------------------------------------- lget

typedef struct {
  uint8_t code;
  uint64_t ring_id, first, next, end;
  uint8_t records[1100];
  size_t len;
} lget_t;

// ["lget", [cursor]] or ["lget", [cursor, max]] (max < 0: left out), into a
// reply buffer of @p reply_len bytes.
static lget_t lget(int64_t cursor, int64_t max, size_t reply_len)
{
  uint8_t args_mem[32];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ args_mem, sizeof args_mem });
  QCBOREncode_OpenArray(&e);
  if (cursor >= 0) {
    QCBOREncode_AddInt64(&e, cursor);
  }
  if (max >= 0) {
    QCBOREncode_AddInt64(&e, max);
  }
  QCBOREncode_CloseArray(&e);
  UsefulBufC args;
  assert(QCBOREncode_Finish(&e, &args) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, args, QCBOR_DECODE_MODE_NORMAL);
  static uint8_t reply_mem[1100];
  rpc_reply_t r = node_proto_rpc("lget", &d, (UsefulBuf){ reply_mem, reply_len });

  lget_t l = { .code = r.code };
  if (r.code != RPC_CODE_CONTENT) {
    return l;
  }
  QCBORDecodeContext rd;
  QCBORDecode_Init(&rd, r.body, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&rd, NULL);
  QCBORDecode_GetUInt64(&rd, &l.ring_id);
  QCBORDecode_GetUInt64(&rd, &l.first);
  QCBORDecode_GetUInt64(&rd, &l.next);
  QCBORDecode_GetUInt64(&rd, &l.end);
  UsefulBufC b;
  QCBORDecode_GetByteString(&rd, &b);
  QCBORDecode_ExitArray(&rd);
  assert(QCBORDecode_Finish(&rd) == QCBOR_SUCCESS);
  memcpy(l.records, b.ptr, b.len);
  l.len = b.len;
  return l;
}

static void test_lget(void)
{
  static uint8_t ring[LOG_RING_HEADER_SIZE + 2048];
  memset(ring, 0, sizeof ring);
  log_ring_init(ring, sizeof ring, 0xBEEF);
  for (int i = 0; i < 60; i++) {
    core_log(CORE_LOG_WARNING, "record %d of a long enough line to fill the ring\n", i);
  }
  core_log(CORE_LOG_INFO, "not in the ring\n");
  assert(log_ring_seq() == 60);

  // No limit named: about cmore's chunk, whole records, from the oldest.
  lget_t l = lget(0, -1, 1024);
  assert(l.code == RPC_CODE_CONTENT && l.ring_id == 0xBEEF && l.end == 60);
  assert(l.len > 0 && l.len <= LGET_DEFAULT_BYTES);
  size_t records = 0;
  for (size_t i = 0; i < l.len; i += 1 + l.records[i]) records++;
  assert(l.next == l.first + records);

  // From where the last read stopped, to the end.
  uint64_t cursor = l.next;
  while (cursor < 60) {
    lget_t m = lget((int64_t)cursor, 900, 1024);
    assert(m.code == RPC_CODE_CONTENT && m.next > cursor && m.len <= 900);
    cursor = m.next;
  }
  assert(lget(60, -1, 1024).len == 0);

  // A limit past what one reply holds is cut to fit the buffer.
  lget_t big = lget((int64_t)l.first, 5000, 300);
  assert(big.code == RPC_CODE_CONTENT && big.len <= 300 - 64);

  // No cursor: refused.
  assert(lget(-1, -1, 1024).code == RPC_CODE_BAD_REQUEST);
}

#if defined(NODESCALE_SECURE_BUILD)
// Every table entry, and the lines no entry allows: answered by the console
// or refused with the one reply, by class.
static void test_mesh_classes(void)
{
  for (size_t i = 0; i < sizeof MESH_VECTORS / sizeof MESH_VECTORS[0]; i++) {
    int before = s_exec_calls;
    chunk_t c = cmd(MESH_VECTORS[i].line);
    if (MESH_VECTORS[i].answered) {
      assert(s_exec_calls == before + 1);
      assert(strcmp(c.text, CLI_POLICY_REFUSAL) != 0);
    } else {
      if (s_exec_calls != before || strcmp(c.text, CLI_POLICY_REFUSAL) != 0) {
        fprintf(stderr, "not refused over the mesh: %s\n", MESH_VECTORS[i].line);
        assert(0);
      }
      assert(!c.more);
    }
  }
}

// A refusal replaces the paged output of the command before it: a `cmore`
// with either sequence number brings back nothing of it.
static void test_refusal_replaces_cmore(void)
{
  chunk_t big = cmd("dm fget");
  assert(big.more);
  chunk_t no = cmd("py 1+1");
  assert(strcmp(no.text, CLI_POLICY_REFUSAL) == 0 && !no.more);
  assert(no.seq != big.seq);
  chunk_t old = cmore(big.seq);
  assert(old.text[0] == '\0' && !old.more);
  chunk_t again = cmore(no.seq);
  assert(again.text[0] == '\0' && !again.more);
}
#else
// A dev build answers every line over the mesh, as on USB.
static void test_dev_answers_every_line(void)
{
  const char *lines[] = { "py 1+1", "fs format", "sys" };
  for (size_t i = 0; i < 3; i++) {
    int before = s_exec_calls;
    (void)cmd(lines[i]);
    assert(s_exec_calls == before + 1);
  }
}
#endif

// A command property's reset (dm.set() on an RW property, API 13) against a
// gateway write. The gateway sends an RW write once and expects the node to
// reset it, so an application's reset must never overwrite a newer command.
// The rule: compare and clear inside one dm.batch(), which holds the data
// model's lock. A gateway get carrying a write that arrives meanwhile is
// answered busy (5.03) with the value untouched, so the comparison stays
// true until the clear; the gateway keeps a write it got no success for and
// sends it with the next poll, which then lands. pwr's batSocSet stands for
// the command (RW, not NV, in a set an application can take over).
extern bool core_host_dm_held;

static rpc_reply_t gateway_get_writing(int64_t set, int64_t prop, int64_t value)
{
  uint8_t mem[64];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ mem, sizeof mem });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_OpenMap(&e);
  QCBOREncode_OpenMapInMapN(&e, set);
  QCBOREncode_AddInt64ToMapN(&e, prop, value);
  QCBOREncode_CloseMap(&e);
  QCBOREncode_CloseMap(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC args;
  assert(QCBOREncode_Finish(&e, &args) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, args, QCBOR_DECODE_MODE_NORMAL);
  static uint8_t reply_mem[1100];
  return node_proto_rpc("get", &d, (UsefulBuf){ reply_mem, sizeof reply_mem });
}

static void test_command_reset_never_overwrites_a_gateway_write(void)
{
  data_model_init();
  const feature_set_t *pwr = data_model_find(FEATURE_KEY_PWR);
  assert(pwr != NULL);
  const prop_descriptor_t *p = NULL;
  for (size_t i = 0; i < pwr->prop_count; i++) {
    if (strcmp(pwr->props[i].cbor_name, "batSocSet") == 0) {
      p = &pwr->props[i];
    }
  }
  assert(p != NULL && (p->access & PROP_ACCESS_WRITE) && !(p->access & PROP_ACCESS_NV));
  uint8_t *value = data_model_value(pwr, p);

  // The gateway's first command lands, and the application acts on it.
  assert(gateway_get_writing(FEATURE_KEY_PWR, p->cbor_key, 40).code == RPC_CODE_CONTENT);
  assert(*value == 40);
  uint8_t acted = *value;

  // Its dm.batch() opens; the gateway's next command arrives inside it.
  core_host_dm_held = true;
  assert(gateway_get_writing(FEATURE_KEY_PWR, p->cbor_key, 70).code == RPC_CODE_SERVICE_UNAVAILABLE);
  assert(*value == 40);   // not applied: the comparison below still holds
  if (*value == acted) {
    *value = 0;           // the reset
  }
  core_host_dm_held = false;
  assert(*value == 0);

  // The gateway's re-send lands after the batch.
  assert(gateway_get_writing(FEATURE_KEY_PWR, p->cbor_key, 70).code == RPC_CODE_CONTENT);
  assert(*value == 70);

  // Had it landed before the batch, the comparison fails and nothing is reset.
  acted = 40;
  core_host_dm_held = true;
  if (*value == acted) {
    *value = 0;
  }
  core_host_dm_held = false;
  assert(*value == 70);
}

int main(void)
{
  // Registration first: a CLI request confirms the gateway, after which an
  // advertisement from it schedules nothing.
  test_contact_at_boot();
  test_request_before_advertisement_does_not_register();
  test_contact();
  test_register_carries_device_id();
  test_register_without_hook_sends_link_twice();
  test_one_registration_pending();
#if defined(NODESCALE_SECURE_BUILD)
  test_mesh_classes();
  test_refusal_replaces_cmore();
  test_lget();
  test_command_reset_never_overwrites_a_gateway_write();
  printf("test_node_proto (secure build): ok\n");
#else
  test_immediate();
  test_paged();
  test_deferred();
  test_deferred_after_output();
  test_deferred_long_answer_pages();
  test_replaced_answer_dropped();
  test_dev_answers_every_line();
  test_lget();
  test_command_reset_never_overwrites_a_gateway_write();
  printf("test_node_proto: ok\n");
#endif
  return 0;
}
