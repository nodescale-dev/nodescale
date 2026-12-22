// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// tftp_get against a scripted server: negotiation, loss on either side, the
// end of the file, errors, a second server session, and a refusing sink. The
// network and the task loop are stubbed; time is simulated.

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core_port.h"
#include "net_port.h"
#include "ota/tftp_get.h"

// ------------------------------------------------------------- task loop

#define MAX_TIMERS 32
static struct {
  core_fn_t fn;
  void *arg;
  uint64_t due;
} s_timers[MAX_TIMERS];
static uint64_t s_now;

bool core_post(core_fn_t fn, void *arg)
{
  core_post_delayed(NULL, fn, arg, 0);
  return true;
}

void core_post_delayed(core_place_t *place, core_fn_t fn, void *arg, uint32_t delay_ms)
{
  (void)place;
  for (int i = 0; i < MAX_TIMERS; i++) {
    if (s_timers[i].fn == NULL) {
      s_timers[i].fn = fn;
      s_timers[i].arg = arg;
      s_timers[i].due = s_now + delay_ms;
      return;
    }
  }
  assert(!"timer table full");
}

uint32_t core_random32(void) { return 1234; }
uint64_t core_uptime_ms(void) { return s_now; }
bool core_dm_lock(uint32_t timeout_ms) { (void)timeout_ms; return true; }
void core_dm_unlock(void) {}

// Runs everything due up to now + ms, in due order.
static void advance(uint64_t ms)
{
  uint64_t end = s_now + ms;
  for (;;) {
    int next = -1;
    for (int i = 0; i < MAX_TIMERS; i++) {
      if (s_timers[i].fn != NULL && s_timers[i].due <= end && (next < 0 || s_timers[i].due < s_timers[next].due)) {
        next = i;
      }
    }
    if (next < 0) {
      break;
    }
    if (s_timers[next].due > s_now) {
      s_now = s_timers[next].due;
    }
    core_fn_t fn = s_timers[next].fn;
    void *arg = s_timers[next].arg;
    s_timers[next].fn = NULL;
    fn(arg);
  }
  s_now = end;
}

// --------------------------------------------------------------- network

static net_udp_rx_cb_t s_rx;
static bool s_open;
static uint16_t s_local_port;

typedef struct {
  uint16_t port;
  uint8_t data[1400];
  size_t len;
} sent_t;
static sent_t s_sent[64];
static int s_nsent;

net_udp_t net_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t cb, void *ctx)
{
  (void)hop_limit;
  (void)ctx;
  assert(!s_open);
  s_open = true;
  s_rx = cb;
  s_local_port = port;
  return (net_udp_t)1;
}

int net_udp_reopen(net_udp_t udp) { (void)udp; return 0; }

void net_udp_close(net_udp_t udp)
{
  if (udp != NULL) {
    s_open = false;
  }
}

int net_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t port, const uint8_t *data, size_t len)
{
  (void)udp;
  (void)dst;
  assert(s_nsent < 64);
  s_sent[s_nsent].port = port;
  memcpy(s_sent[s_nsent].data, data, len);
  s_sent[s_nsent].len = len;
  s_nsent++;
  return 0;
}

static const net_addr_t GW = { { 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } };
static const net_addr_t OTHER = { { 0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 } };
#define SRV_TID 40000

static void from(const net_addr_t *src, uint16_t port, const uint8_t *data, size_t len)
{
  assert(s_open);
  s_rx((net_udp_t)1, src, port, data, len, 64, NULL);
}

static void send_oack(const char *opts, size_t opts_len)
{
  uint8_t buf[128] = { 0, 6 };
  memcpy(buf + 2, opts, opts_len);
  from(&GW, SRV_TID, buf, 2 + opts_len);
}

static uint8_t s_file[8000];

static void send_block(uint16_t block, size_t blksize, size_t file_len)
{
  uint8_t buf[4 + 1228] = { 0, 3, (uint8_t)(block >> 8), (uint8_t)block };
  size_t off = (size_t)(block - 1) * blksize;
  size_t n = off >= file_len ? 0 : (file_len - off < blksize ? file_len - off : blksize);
  memcpy(buf + 4, s_file + off, n);
  from(&GW, SRV_TID, buf, 4 + n);
}

static void send_error(uint16_t code, const char *msg)
{
  uint8_t buf[64] = { 0, 5, 0, (uint8_t)code };
  strcpy((char *)buf + 4, msg);
  from(&GW, SRV_TID, buf, 5 + strlen(msg));
}

static bool last_is_ack(uint16_t block)
{
  const sent_t *p = &s_sent[s_nsent - 1];
  return p->port == SRV_TID && p->len == 4 && p->data[1] == 4 && ((p->data[2] << 8) | p->data[3]) == block;
}

static int count_rrq(void)
{
  int n = 0;
  for (int i = 0; i < s_nsent; i++) {
    n += s_sent[i].port == 69 && s_sent[i].data[1] == 1;
  }
  return n;
}

// ------------------------------------------------------------------ sink

static uint8_t s_got[8000];
static uint32_t s_got_len;
static uint32_t s_start_size;
static int s_starts;
static int s_blocks;
static int s_done_calls;
static tftp_get_result_t s_result;
static bool s_refuse_start;
static int s_refuse_block_at;

static bool on_start(uint32_t size, void *ctx)
{
  (void)ctx;
  s_starts++;
  s_start_size = size;
  return !s_refuse_start;
}

static bool on_block(uint32_t offset, const uint8_t *data, size_t len, bool last, void *ctx)
{
  (void)ctx;
  (void)last;
  s_blocks++;
  if (s_refuse_block_at != 0 && s_blocks == s_refuse_block_at) {
    return false;
  }
  assert(offset == s_got_len);
  memcpy(s_got + offset, data, len);
  s_got_len += (uint32_t)len;
  return true;
}

static void on_done(tftp_get_result_t result, void *ctx)
{
  (void)ctx;
  s_done_calls++;
  s_result = result;
}

static const tftp_get_sink_t SINK = { on_start, on_block, on_done };

static void reset(void)
{
  advance(10000);  // any linger from the last case ends
  assert(!s_open);
  memset(s_timers, 0, sizeof s_timers);
  s_nsent = 0;
  s_got_len = 0;
  s_start_size = 0;
  s_starts = s_blocks = s_done_calls = 0;
  s_refuse_start = false;
  s_refuse_block_at = 0;
  s_result = (tftp_get_result_t)-1;
}

static void start(void)
{
  assert(tftp_get_start(&GW, "main-v0_6.gbl", 10, &SINK, NULL));
  assert(s_open);
  assert(s_local_port >= 49152);
}

#define OPTS(s) s, sizeof(s) - 1

// ----------------------------------------------------------------- cases

static void test_request_carries_options(void)
{
  reset();
  start();
  assert(s_nsent == 1 && s_sent[0].port == 69);
  static const char want[] = "\0\1main-v0_6.gbl\0octet\0blksize\0" "1228\0tsize\0" "0\0timeout\0" "10";
  assert(s_sent[0].len == sizeof want);
  assert(memcmp(s_sent[0].data, want, sizeof want) == 0);
  // tftp_get_start() never reports from inside itself, and a second is refused.
  assert(s_done_calls == 0);
  assert(!tftp_get_start(&GW, "x", 10, &SINK, NULL));
  tftp_get_abort();
  advance(1);
  assert(s_done_calls == 1 && s_result == TFTP_GET_ABORTED);
  printf("  ok: the request carries blksize, tsize and timeout\n");
}

static void test_whole_file(void)
{
  reset();
  for (size_t i = 0; i < sizeof s_file; i++) {
    s_file[i] = (uint8_t)(i * 7 + 3);
  }
  const size_t len = 3000;
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "3000\0timeout\0" "10\0"));
  assert(s_starts == 1 && s_start_size == 3000);
  assert(last_is_ack(0));
  send_block(1, 1228, len);
  assert(last_is_ack(1));
  // Our ACK of block 1 was lost: the server sends it again, and gets it again.
  send_block(1, 1228, len);
  assert(last_is_ack(1) && s_blocks == 1);
  send_block(2, 1228, len);
  assert(last_is_ack(2));
  send_block(3, 1228, len);
  assert(last_is_ack(3));
  assert(s_done_calls == 0 && !tftp_get_active());
  advance(1);
  assert(s_done_calls == 1 && s_result == TFTP_GET_OK);
  assert(s_got_len == len && memcmp(s_got, s_file, len) == 0);
  // Lingering: the last block again is acknowledged again, once the client
  // has already reported, and then the socket closes.
  send_block(3, 1228, len);
  assert(last_is_ack(3));
  advance(5000);
  assert(!s_open);
  tftp_get_status_t st;
  tftp_get_get_status(&st);
  assert(st.received == len && st.size == len && st.blksize == 1228 && st.dup_blocks == 2);
  printf("  ok: a whole file, a lost ACK and the last block resent\n");
}

static void test_exact_multiple_ends_on_empty_block(void)
{
  reset();
  const size_t len = 2456;  // two full blocks
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "2456\0"));
  send_block(1, 1228, len);
  send_block(2, 1228, len);
  assert(tftp_get_active());
  send_block(3, 1228, len);  // empty
  advance(1);
  assert(s_result == TFTP_GET_OK && s_got_len == len);
  printf("  ok: a file of whole blocks ends on an empty one\n");
}

static void test_oack_resent(void)
{
  reset();
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "100\0"));
  int before = s_nsent;
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "100\0"));  // our ACK 0 was lost
  assert(s_nsent == before + 1 && last_is_ack(0) && s_starts == 1);
  send_block(1, 1228, 100);
  advance(1);
  assert(s_result == TFTP_GET_OK && s_got_len == 100);
  printf("  ok: a repeated OACK is acknowledged again, the sink started once\n");
}

static void test_no_options(void)
{
  reset();
  start();
  send_block(1, 512, 600);  // the server took no options
  assert(s_starts == 1 && s_start_size == 0);
  send_block(2, 512, 600);
  advance(1);
  assert(s_result == TFTP_GET_OK && s_got_len == 600);
  printf("  ok: a server that takes no options: 512-byte blocks, size unknown\n");
}

static void test_not_found(void)
{
  reset();
  start();
  send_error(1, "File not found");
  advance(1);
  assert(s_done_calls == 1 && s_result == TFTP_GET_NOT_FOUND && !s_open);
  printf("  ok: not found\n");
}

static void test_no_answer(void)
{
  reset();
  start();
  advance(30000);
  assert(count_rrq() == 4);
  assert(s_done_calls == 1 && s_result == TFTP_GET_NO_ANSWER && !s_open);
  printf("  ok: no answer after four requests\n");
}

static void test_stall(void)
{
  reset();
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "5000\0"));
  send_block(1, 1228, 5000);
  advance(69000);
  assert(s_done_calls == 0);
  advance(2000);
  assert(s_done_calls == 1 && s_result == TFTP_GET_STALLED && !s_open);
  printf("  ok: stalled after seven of the server's timeouts\n");
}

static void test_second_session_and_strangers(void)
{
  reset();
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "100\0"));
  // A second server session answers a request we sent twice: told to go.
  uint8_t oack[] = { 0, 6, 't', 's', 'i', 'z', 'e', 0, '1', '0', '0', 0 };
  s_rx((net_udp_t)1, &GW, SRV_TID + 1, oack, sizeof oack, 64, NULL);
  const sent_t *p = &s_sent[s_nsent - 1];
  assert(p->port == SRV_TID + 1 && p->data[1] == 5 && p->data[3] == 5);
  // Another host is ignored.
  int before = s_nsent;
  uint8_t data[] = { 0, 3, 0, 1, 'x' };
  s_rx((net_udp_t)1, &OTHER, SRV_TID, data, sizeof data, 64, NULL);
  assert(s_nsent == before && s_blocks == 0);
  send_block(1, 1228, 100);
  advance(1);
  assert(s_result == TFTP_GET_OK && s_got_len == 100);
  printf("  ok: a second server session is ended, a stranger ignored\n");
}

static void test_sink_refuses(void)
{
  reset();
  s_refuse_start = true;
  start();
  send_oack(OPTS("tsize\0" "100\0"));
  assert(s_sent[s_nsent - 1].data[1] == 5);
  advance(1);
  assert(s_result == TFTP_GET_REFUSED && !s_open);

  reset();
  s_refuse_block_at = 2;
  start();
  send_oack(OPTS("blksize\0" "1228\0tsize\0" "3000\0"));
  send_block(1, 1228, 3000);
  send_block(2, 1228, 3000);
  assert(s_sent[s_nsent - 1].data[1] == 5);
  advance(1);
  assert(s_result == TFTP_GET_REFUSED && !s_open);
  printf("  ok: a sink that refuses the file or a block ends it, telling the server\n");
}

int main(void)
{
  printf("tftp_get:\n");
  test_request_carries_options();
  test_whole_file();
  test_exact_multiple_ends_on_empty_block();
  test_oack_resent();
  test_no_options();
  test_not_found();
  test_no_answer();
  test_stall();
  test_second_session_and_strangers();
  test_sink_refuses();
  return 0;
}
