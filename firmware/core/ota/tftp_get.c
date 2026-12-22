// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A TFTP read on net_port (tftp_get.h). */

#include "tftp_get.h"

#include <stdio.h>
#include <string.h>

#include "core_port.h"
#include "log_ring.h"

#define OP_RRQ    1
#define OP_DATA   3
#define OP_ACK    4
#define OP_ERROR  5
#define OP_OACK   6

#define ERR_NOT_DEFINED  0
#define ERR_NOT_FOUND    1
#define ERR_UNKNOWN_TID  5

#define POLL_MS          500
#define RRQ_RETRY_MS    4000   /* no answer to a request: send it again */
#define RRQ_TRIES          4
#define LINGER_MS       3000   /* after the last block: answer it again if the server resends it */
#define STALL_MIN_MS   30000
#define LOCAL_PORT_BASE 49152u
#define LOCAL_PORT_SPAN 16000u

typedef enum {
  ST_IDLE,
  ST_REQUEST,  /* RRQ sent, waiting for OACK or the first block */
  ST_DATA,     /* blocks flowing */
  ST_LINGER,   /* the last block delivered, the socket kept open briefly */
} state_t;

static struct {
  state_t state;
  uint32_t session;            /* every start bumps it: a stale poll sees another */
  net_udp_t udp;
  net_addr_t server;
  uint16_t server_port;        /* the server's TID, 0 until its first answer */
  uint16_t expect;             /* the next block number */
  uint16_t blksize;
  uint32_t offset;
  uint32_t stall_ms;
  uint64_t last_rx_ms;
  uint64_t last_rrq_ms;
  uint8_t timeout_s;
  const tftp_get_sink_t *sink;
  void *ctx;
  tftp_get_result_t pending;   /* the result on_done is posted with */
  tftp_get_status_t st;
} s;

static uint8_t s_pkt[4 + TFTP_GET_BLKSIZE];

static void poll(void *arg);

static void put16(uint8_t *p, uint16_t v)
{
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static uint16_t get16(const uint8_t *p)
{
  return (uint16_t)((p[0] << 8) | p[1]);
}

static void send_to(uint16_t port, const uint8_t *buf, size_t len)
{
  if (s.udp != NULL && net_udp_sendto(s.udp, &s.server, port, buf, len) != 0) {
    core_log(CORE_LOG_DEBUG, "TFTP: send to port %u failed\n", (unsigned)port);
  }
}

static void send_ack(uint16_t block)
{
  uint8_t ack[4];
  put16(ack, OP_ACK);
  put16(ack + 2, block);
  send_to(s.server_port, ack, sizeof ack);
}

static void send_error(uint16_t port, uint16_t code, const char *msg)
{
  uint8_t buf[32];
  size_t n = strlen(msg);
  if (n > sizeof buf - 5) {
    n = sizeof buf - 5;
  }
  put16(buf, OP_ERROR);
  put16(buf + 2, code);
  memcpy(buf + 4, msg, n);
  buf[4 + n] = 0;
  send_to(port, buf, 5 + n);
}

static size_t put_str(uint8_t *p, const char *str)
{
  size_t n = strlen(str) + 1;
  memcpy(p, str, n);
  return n;
}

static void send_rrq(void)
{
  char num[8];
  size_t n = 0;
  put16(s_pkt, OP_RRQ);
  n = 2;
  n += put_str(s_pkt + n, s.st.filename);
  n += put_str(s_pkt + n, "octet");
  n += put_str(s_pkt + n, "blksize");
  (void)snprintf(num, sizeof num, "%u", (unsigned)TFTP_GET_BLKSIZE);
  n += put_str(s_pkt + n, num);
  n += put_str(s_pkt + n, "tsize");
  n += put_str(s_pkt + n, "0");
  n += put_str(s_pkt + n, "timeout");
  (void)snprintf(num, sizeof num, "%u", (unsigned)s.timeout_s);
  n += put_str(s_pkt + n, num);
  send_to(TFTP_GET_PORT, s_pkt, n);
  s.st.requests++;
  s.last_rrq_ms = core_uptime_ms();
}

static void close_socket(void)
{
  net_udp_close(s.udp);
  s.udp = NULL;
}

static void done_cb(void *arg)
{
  uint32_t session = (uint32_t)(uintptr_t)arg;
  if (session != s.session || s.sink == NULL) {
    return;
  }
  const tftp_get_sink_t *sink = s.sink;
  s.sink = NULL;
  if (sink->on_done != NULL) {
    sink->on_done(s.pending, s.ctx);
  }
}

// Ends the transfer: the result is posted, never delivered from inside the
// caller (a sink callback, or tftp_get_start()).
static void finish(tftp_get_result_t result)
{
  s.pending = result;
  s.st.last = result;
  s.st.active = false;
  s.st.end_ms = core_uptime_ms();
  if (result == TFTP_GET_OK) {
    s.state = ST_LINGER;
  } else {
    close_socket();
    s.state = ST_IDLE;
  }
  if (result == TFTP_GET_OK) {
    core_log(CORE_LOG_INFO, "TFTP: %s, %lu B in %lu ms (%u B blocks, %lu again)\n", s.st.filename, (unsigned long)s.offset,
             (unsigned long)(s.st.end_ms - s.st.start_ms), (unsigned)s.blksize, (unsigned long)s.st.dup_blocks);
  } else {
    core_log(CORE_LOG_WARNING, "TFTP: %s ended: %s after %lu B\n", s.st.filename,
                  tftp_get_result_name(result), (unsigned long)s.offset);
  }
  if (!core_post(done_cb, (void *)(uintptr_t)s.session)) {
    static core_place_t s_later;
    core_post_delayed(&s_later, done_cb, (void *)(uintptr_t)s.session, POLL_MS);
  }
}

static bool option_is(const char *name, const char *want)
{
  for (; *name != '\0' && *want != '\0'; name++, want++) {
    char c = *name;
    if (c >= 'A' && c <= 'Z') {
      c = (char)(c - 'A' + 'a');
    }
    if (c != *want) {
      return false;
    }
  }
  return *name == '\0' && *want == '\0';
}

static uint32_t parse_u32(const char *p)
{
  uint32_t v = 0;
  for (; *p >= '0' && *p <= '9'; p++) {
    v = v * 10u + (uint32_t)(*p - '0');
  }
  return v;
}

// The negotiation's answer. An option the server left out takes its default.
static void on_oack(const uint8_t *data, size_t len)
{
  const char *p = (const char *)data + 2;
  const char *end = (const char *)data + len;
  s.blksize = 512;
  s.st.size = 0;
  while (p < end) {
    const char *name = p;
    const char *nul = memchr(p, 0, (size_t)(end - p));
    if (nul == NULL) {
      break;
    }
    const char *value = nul + 1;
    const char *vnul = value < end ? memchr(value, 0, (size_t)(end - value)) : NULL;
    if (vnul == NULL) {
      break;
    }
    if (option_is(name, "blksize")) {
      uint32_t b = parse_u32(value);
      if (b >= 8 && b <= TFTP_GET_BLKSIZE) {
        s.blksize = (uint16_t)b;
      }
    } else if (option_is(name, "tsize")) {
      s.st.size = parse_u32(value);
    }
    p = vnul + 1;
  }
}

static bool start_sink(void)
{
  s.st.blksize = s.blksize;
  if (s.sink->on_start != NULL && !s.sink->on_start(s.st.size, s.ctx)) {
    send_error(s.server_port, ERR_NOT_DEFINED, "refused");
    finish(TFTP_GET_REFUSED);
    return false;
  }
  s.state = ST_DATA;
  s.expect = 1;
  s.offset = 0;
  return true;
}

static void on_data(uint16_t block, const uint8_t *payload, size_t n)
{
  if (s.state == ST_LINGER) {
    if (block == (uint16_t)(s.expect - 1u)) {
      s.st.dup_blocks++;
      send_ack(block);
    }
    return;
  }
  if (block == (uint16_t)(s.expect - 1u) && s.offset > 0) {
    // Our ACK was lost and the server sent the block again.
    s.st.dup_blocks++;
    send_ack(block);
    return;
  }
  if (block != s.expect || n > s.blksize) {
    s.st.stray++;
    return;
  }
  bool last = n < s.blksize;
  if (s.sink->on_block != NULL && !s.sink->on_block(s.offset, payload, n, last, s.ctx)) {
    send_error(s.server_port, ERR_NOT_DEFINED, "refused");
    finish(TFTP_GET_REFUSED);
    return;
  }
  s.offset += (uint32_t)n;
  s.st.received = s.offset;
  send_ack(block);
  s.expect = (uint16_t)(block + 1u);
  if (last) {
    finish(TFTP_GET_OK);
  }
}

static void rx(net_udp_t udp, const net_addr_t *src, uint16_t src_port, const uint8_t *data, size_t len,
               int hop_limit, void *ctx)
{
  (void)udp;
  (void)hop_limit;
  (void)ctx;
  if (s.state == ST_IDLE || len < 4 || memcmp(src, &s.server, sizeof *src) != 0) {
    s.st.stray++;
    return;
  }
  if (s.server_port == 0) {
    s.server_port = src_port;
  } else if (src_port != s.server_port) {
    // A second server session, from a request we sent again: end it.
    send_error(src_port, ERR_UNKNOWN_TID, "unknown TID");
    s.st.stray++;
    return;
  }
  s.last_rx_ms = core_uptime_ms();

  uint16_t op = get16(data);
  switch (op) {
    case OP_OACK:
      if (s.state == ST_REQUEST) {
        on_oack(data, len);
        if (!start_sink()) {
          return;
        }
      }
      if (s.state == ST_DATA && s.offset == 0) {
        send_ack(0);  // also when the OACK came again: our ACK of it was lost
      }
      break;
    case OP_DATA:
      if (s.state == ST_REQUEST) {
        // The server took none of the options: 512-byte blocks, size unknown.
        s.blksize = 512;
        s.st.size = 0;
        if (!start_sink()) {
          return;
        }
      }
      on_data(get16(data + 2), data + 4, len - 4);
      break;
    case OP_ERROR: {
      if (s.state == ST_LINGER) {
        return;
      }
      uint16_t code = get16(data + 2);
      char msg[40];
      size_t n = len - 4 < sizeof msg - 1 ? len - 4 : sizeof msg - 1;
      memcpy(msg, data + 4, n);
      msg[n] = '\0';
      core_log(CORE_LOG_WARNING, "TFTP: %s: server error %u \"%s\"\n", s.st.filename, (unsigned)code,
                    msg);
      finish(code == ERR_NOT_FOUND ? TFTP_GET_NOT_FOUND : TFTP_GET_REMOTE_ERROR);
      break;
    }
    default:
      s.st.stray++;
      break;
  }
}

static void schedule_poll(void)
{
  static core_place_t s_later;
  core_post_delayed(&s_later, poll, (void *)(uintptr_t)s.session, POLL_MS);
}

static void poll(void *arg)
{
  if ((uint32_t)(uintptr_t)arg != s.session || s.state == ST_IDLE) {
    return;
  }
  uint64_t now = core_uptime_ms();
  switch (s.state) {
    case ST_REQUEST:
      if (now - s.last_rrq_ms >= RRQ_RETRY_MS) {
        if (s.st.requests >= RRQ_TRIES) {
          finish(TFTP_GET_NO_ANSWER);
          return;
        }
        send_rrq();
      }
      break;
    case ST_DATA:
      if (now - s.last_rx_ms >= s.stall_ms) {
        finish(TFTP_GET_STALLED);
        return;
      }
      break;
    case ST_LINGER:
      if (now - s.st.end_ms >= LINGER_MS) {
        close_socket();
        s.state = ST_IDLE;
        return;
      }
      break;
    default:
      return;
  }
  schedule_poll();
}

bool tftp_get_start(const net_addr_t *server, const char *filename, uint8_t timeout_s,
                    const tftp_get_sink_t *sink, void *ctx)
{
  if (s.st.active || s.sink != NULL || sink == NULL || strlen(filename) >= TFTP_GET_FILENAME_MAX) {
    return false;
  }
  if (s.state == ST_LINGER) {
    close_socket();
  }
  s.session++;
  s.state = ST_REQUEST;
  s.server = *server;
  s.server_port = 0;
  s.blksize = TFTP_GET_BLKSIZE;
  s.offset = 0;
  s.timeout_s = timeout_s == 0 ? 1 : timeout_s;
  // tftpd-hpa gives up after six of its timeouts without an ACK.
  s.stall_ms = (uint32_t)s.timeout_s * 7000u;
  if (s.stall_ms < STALL_MIN_MS) {
    s.stall_ms = STALL_MIN_MS;
  }
  s.sink = sink;
  s.ctx = ctx;
  memset(&s.st, 0, sizeof s.st);
  strcpy(s.st.filename, filename);
  s.st.active = true;
  s.st.start_ms = core_uptime_ms();
  s.last_rx_ms = s.st.start_ms;

  // A fresh port per transfer (the TID): a late datagram from the last
  // transfer's server cannot land in this one.
  uint16_t port = (uint16_t)(LOCAL_PORT_BASE + core_random32() % LOCAL_PORT_SPAN);
  s.udp = net_udp_open(port, 0, rx, NULL);
  if (s.udp == NULL) {
    finish(TFTP_GET_NO_SOCKET);
    return true;
  }
  core_log(CORE_LOG_INFO, "TFTP: fetching %s\n", filename);
  send_rrq();
  schedule_poll();
  return true;
}

void tftp_get_abort(void)
{
  if (!s.st.active) {
    return;
  }
  if (s.server_port != 0) {
    send_error(s.server_port, ERR_NOT_DEFINED, "aborted");
  }
  finish(TFTP_GET_ABORTED);
}

bool tftp_get_active(void)
{
  return s.st.active;
}

const char *tftp_get_result_name(tftp_get_result_t result)
{
  switch (result) {
    case TFTP_GET_OK:           return "ok";
    case TFTP_GET_NOT_FOUND:    return "not found";
    case TFTP_GET_REMOTE_ERROR: return "server error";
    case TFTP_GET_NO_ANSWER:    return "no answer";
    case TFTP_GET_STALLED:      return "stalled";
    case TFTP_GET_REFUSED:      return "refused";
    case TFTP_GET_NO_SOCKET:    return "no socket";
    case TFTP_GET_ABORTED:      return "aborted";
  }
  return "?";
}

void tftp_get_get_status(tftp_get_status_t *out)
{
  *out = s.st;
}
