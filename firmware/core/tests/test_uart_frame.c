// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The UART frame (uart_rpc/uart_frame.h) and the RPC transport over it
// (uart_sender, uart_receiver, uart_rpc), at the sizes each image builds them
// with: the defaults, the coprocessor link's (UART_RPC_SIZES, coproc_link_sizes.h) and the
// coprocessor bootloader's (MAX_COBS_FRAME_SIZE=1100). The Makefile builds this file
// once for each.
//
// - The bytes: fixed frames, written out by hand from the format (CRC-16-CCITT
//   big-endian, COBS, 0x00), and a reference encoder from the format checked
//   against uart_frame_encode() on many payloads.
// - The round trip: uart_send_packet() and uart_rpc_send_command_int_args()
//   into a loopback HAL, read back by uart_receiver_process() and dispatched.
// - What the receiver drops: a bad CRC, a frame too short for a CRC, a frame
//   longer than its buffer, and a partial frame older than 200 ms; each costs
//   only itself, and the next frame arrives.
// - What stays: nothing. Once a frame is written, handled or dropped, its bytes
//   are in none of the sender's or the receiver's buffers (a frame may carry a
//   secret, the coprocessor's joining code).

#define _GNU_SOURCE   // memmem
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uart_rpc/uart_frame.h"
#include "uart_rpc/uart_hal.h"
#include "uart_rpc/uart_receiver.h"
#include "uart_rpc/uart_rpc.h"
#include "uart_rpc/uart_sender.h"

#ifndef MAX_PAYLOAD_SIZE
#define MAX_PAYLOAD_SIZE 300   // uart_sender.c's default
#endif

// ------------------------------------------------------------ loopback HAL

static uint8_t s_wire[8192];
static size_t s_wire_len;
static size_t s_wire_pos;
static uint32_t s_now_ms;
static unsigned s_errors;
static char s_last_error[64];

uart_hal_handle_t uart_hal_init(char *device, int baudrate)
{
  (void)device;
  (void)baudrate;
  return s_wire;
}

uart_hal_handle_t uart_hal_init_handle(void *handle)
{
  return handle;
}

uart_hal_status_t uart_hal_read(uart_hal_handle_t handle, uint8_t *buffer, size_t buffer_size, size_t *bytes_read)
{
  (void)handle;
  size_t n = s_wire_len - s_wire_pos;
  if (n > buffer_size) {
    n = buffer_size;
  }
  memcpy(buffer, s_wire + s_wire_pos, n);
  s_wire_pos += n;
  *bytes_read = n;
  return n > 0 ? UART_HAL_STATUS_OK : UART_HAL_STATUS_NO_DATA;
}

uart_hal_status_t uart_hal_write(uart_hal_handle_t handle, const uint8_t *buffer, size_t length)
{
  (void)handle;
  assert(s_wire_len + length <= sizeof s_wire);
  memcpy(s_wire + s_wire_len, buffer, length);
  s_wire_len += length;
  return UART_HAL_STATUS_OK;
}

uart_hal_status_t uart_hal_deinit(uart_hal_handle_t handle)
{
  (void)handle;
  return UART_HAL_STATUS_OK;
}

uint32_t uart_hal_ms(void)
{
  return s_now_ms;
}

void uart_hal_log_err(const char *msg)
{
  s_errors++;
  snprintf(s_last_error, sizeof s_last_error, "%s", msg);
}

static void wire_clear(void)
{
  s_wire_len = 0;
  s_wire_pos = 0;
}

static void wire_put(const uint8_t *bytes, size_t n)
{
  uart_hal_write(s_wire, bytes, n);
}

// ------------------------------------------------------- the format itself

static uint16_t ref_crc(const uint8_t *d, size_t n)
{
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < n; i++) {
    crc ^= (uint16_t)(d[i] << 8);
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

// COBS: each block is a code byte (1 + the non-zero bytes that follow, 255 at
// most) and those bytes; a zero ends a block short of 255.
static size_t ref_frame(const uint8_t *payload, size_t n, uint8_t *out)
{
  uint8_t data[4096];
  memcpy(data, payload, n);
  uint16_t crc = ref_crc(payload, n);
  data[n] = (uint8_t)(crc >> 8);
  data[n + 1] = (uint8_t)crc;
  n += 2;
  size_t w = 1;
  size_t code_at = 0;
  uint8_t code = 1;
  for (size_t i = 0; i < n; i++) {
    if (data[i] == 0) {
      out[code_at] = code;
      code = 1;
      code_at = w++;
    } else {
      out[w++] = data[i];
      if (++code == 0xFF) {
        out[code_at] = code;
        code = 1;
        code_at = w++;
      }
    }
  }
  out[code_at] = code;
  out[w++] = 0x00;
  return w;
}

static void test_fixed_frames(void)
{
  // ["ret", [1, 2]], as uart_rpc_send_command_int_args() encodes it.
  static const uint8_t ret_payload[] = { 0x82, 0x63, 'r', 'e', 't', 0x82, 0x01, 0x02 };
  static const uint8_t ret_frame[] = { 0x0b, 0x82, 0x63, 0x72, 0x65, 0x74, 0x82, 0x01,
                                       0x02, 0x12, 0x1b, 0x00 };
  static const uint8_t zero_frame[] = { 0x01, 0x03, 0xe1, 0xf0, 0x00 };
  static const uint8_t zeros_frame[] = { 0x02, 0x11, 0x01, 0x04, 0x22, 0xed, 0xf3, 0x00 };
  uint8_t buf[16];
  uint8_t out[32];

  memcpy(buf, ret_payload, sizeof ret_payload);
  size_t n = uart_frame_encode(buf, sizeof ret_payload, out);
  assert(n == sizeof ret_frame && memcmp(out, ret_frame, n) == 0);

  buf[0] = 0x00;
  n = uart_frame_encode(buf, 1, out);
  assert(n == sizeof zero_frame && memcmp(out, zero_frame, n) == 0);

  const uint8_t z[] = { 0x11, 0x00, 0x00, 0x22 };
  memcpy(buf, z, sizeof z);
  n = uart_frame_encode(buf, sizeof z, out);
  assert(n == sizeof zeros_frame && memcmp(out, zeros_frame, n) == 0);

  uint8_t dec[32];
  assert(uart_frame_decode(ret_frame, sizeof ret_frame - 1, dec) == (int)sizeof ret_payload);
  assert(memcmp(dec, ret_payload, sizeof ret_payload) == 0);
  printf("uart_frame: fixed frames ok\n");
}

static void test_reference_and_round_trip(void)
{
  // Lengths around COBS's 254-byte blocks, zeros and none, up to the coprocessor link's
  // largest message.
  static const size_t lengths[] = { 0, 1, 2, 252, 253, 254, 255, 256, 507, 508, 509, 1024, 1400 };
  static uint8_t payload[1402];
  static uint8_t want[2048];
  static uint8_t got[2048];
  static uint8_t dec[2048];
  unsigned seed = 1;
  for (size_t li = 0; li < sizeof lengths / sizeof lengths[0]; li++) {
    for (int pattern = 0; pattern < 3; pattern++) {
      size_t n = lengths[li];
      for (size_t i = 0; i < n; i++) {
        seed = seed * 1103515245u + 12345u;
        payload[i] = pattern == 0 ? (uint8_t)(seed >> 16) : pattern == 1 ? (uint8_t)(1 + i % 255) : 0;
      }
      size_t want_n = ref_frame(payload, n, want);
      size_t got_n = uart_frame_encode(payload, n, got);
      assert(got_n == want_n && memcmp(got, want, got_n) == 0);
      assert(got_n <= UART_FRAME_ENCODED_MAX(n));
      for (size_t i = 0; i + 1 < got_n; i++) {
        assert(got[i] != 0);   // the delimiter is the frame's only zero
      }
      assert(uart_frame_decode(got, got_n - 1, dec) == (int)n);
      assert(memcmp(dec, payload, n) == 0);
      got[got_n / 2] ^= 0x01;   // one bit, anywhere but the delimiter
      if (got[got_n / 2] != 0) {
        assert(uart_frame_decode(got, got_n - 1, dec) < 0);
      }
    }
  }
  assert(uart_frame_decode(got, 0, dec) == UART_FRAME_E_SHORT);
  const uint8_t one[] = { 0x02, 0x55 };   // one byte: no room for a CRC
  assert(uart_frame_decode(one, sizeof one, dec) == UART_FRAME_E_SHORT);
  printf("uart_frame: reference encoder and round trip ok\n");
}

// ------------------------------------------------------- the transport

static char s_cmd[32];
static int64_t s_args[4];
static size_t s_nargs;
static unsigned s_dispatched;

static void handler(const char *command, QCBORDecodeContext *args)
{
  snprintf(s_cmd, sizeof s_cmd, "%s", command);
  s_nargs = 0;
  if (strcmp(command, "big") != 0) {   // big_frame()'s argument is bytes
    (void)uart_rpc_decode_int_args(args, s_args, 4, &s_nargs);
  }
  s_dispatched++;
}

// A frame of ["<cmd>", [args...]] whose CBOR is padded to @p cbor_len bytes
// with one byte-string argument, framed by uart_frame_encode().
static size_t big_frame(const char *cmd, size_t cbor_len, uint8_t *out)
{
  static uint8_t cbor[2048];
  QCBOREncodeContext e;
  UsefulBufC done;
  size_t pad = 0;
  for (;;) {
    static uint8_t fill[2048];
    memset(fill, 0xA5, sizeof fill);
    QCBOREncode_Init(&e, (UsefulBuf){ cbor, sizeof cbor - 2 });
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddSZString(&e, cmd);
    QCBOREncode_OpenArray(&e);
    QCBOREncode_AddBytes(&e, (UsefulBufC){ fill, pad });
    QCBOREncode_CloseArray(&e);
    QCBOREncode_CloseArray(&e);
    assert(QCBOREncode_Finish(&e, &done) == QCBOR_SUCCESS);
    if (done.len >= cbor_len) {
      break;
    }
    pad += cbor_len - done.len;
  }
  return uart_frame_encode(cbor, done.len, out);
}

static uart_rpc_context_t *s_ctx;

static void poll_all(void)
{
  uart_rpc_rx_poll(s_ctx);
}

static void test_round_trip(void)
{
  wire_clear();
  int64_t args[] = { 7, -3 };
  assert(uart_rpc_send_command_int_args(s_ctx, "ret", args, 2) == 0);
  // What a sender puts on the wire is the frame of its CBOR.
  static const uint8_t ret73[] = { 0x82, 0x63, 'r', 'e', 't', 0x82, 0x07, 0x22 };
  uint8_t want[32];
  size_t want_n = ref_frame(ret73, sizeof ret73, want);
  assert(s_wire_len == want_n && memcmp(s_wire, want, want_n) == 0);

  s_dispatched = 0;
  poll_all();
  assert(s_dispatched == 1 && strcmp(s_cmd, "ret") == 0 && s_nargs == 2);
  assert(s_args[0] == 7 && s_args[1] == -3);

  // uart_send_packet: the largest payload the sender takes arrives whole when
  // the receiver's buffer holds its frame.
  static uint8_t pkt[MAX_PAYLOAD_SIZE + 2];
  size_t n = MAX_PAYLOAD_SIZE - UART_FRAME_CRC_SIZE;
  wire_clear();
  uart_send_packet(s_wire, pkt, n + 1);   // one over: refused, nothing sent
  assert(s_wire_len == 0 && strstr(s_last_error, "too large") != NULL);
  memset(pkt, 0, sizeof pkt);
  uart_send_packet(s_wire, pkt, n);
  assert(s_wire_len > n && s_wire_len <= UART_FRAME_ENCODED_MAX(n));
  if (s_wire_len - 1 <= MAX_COBS_FRAME_SIZE) {
    // The receiver's buffer holds it (on the coprocessor link, both ends' sizes are
    // one header's): it decodes, and is not CBOR, so it is refused there.
    s_errors = 0;
    poll_all();
    assert(s_errors == 1 && strstr(s_last_error, "top-level array") != NULL);
  }
  printf("uart_rpc: round trip ok (MAX_PAYLOAD_SIZE %d, MAX_COBS_FRAME_SIZE %d)\n", MAX_PAYLOAD_SIZE,
         MAX_COBS_FRAME_SIZE);
}

static void test_receiver_drops_and_recovers(void)
{
  static uint8_t f[4096];
  static uint8_t good[64];
  static const uint8_t ok_cbor[] = { 0x82, 0x62, 'o', 'k', 0x81, 0x05 };
  uint8_t tmp[sizeof ok_cbor + 2];
  memcpy(tmp, ok_cbor, sizeof ok_cbor);
  size_t good_n = uart_frame_encode(tmp, sizeof ok_cbor, good);

  // A bad CRC: dropped, and the next frame arrives.
  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  memcpy(f, good, good_n);
  f[2] ^= 0x40;
  wire_put(f, good_n);
  wire_put(good, good_n);
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "CRC") != NULL);
  assert(s_dispatched == 1 && strcmp(s_cmd, "ok") == 0 && s_args[0] == 5);

  // Too short for a CRC.
  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  const uint8_t short_frame[] = { 0x02, 0x55, 0x00 };
  wire_put(short_frame, sizeof short_frame);
  wire_put(good, good_n);
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "too short") != NULL && s_dispatched == 1);

  // A truncated frame, its delimiter lost: the next frame's bytes join it,
  // the joined frame fails its CRC, and the frame after it arrives.
  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  wire_put(good, good_n / 2);
  wire_put(good, good_n);
  wire_put(good, good_n);
  poll_all();
  assert(s_errors == 1 && s_dispatched == 1);

  // The same, with 200 ms between the halves: the partial frame is dropped
  // as stale, so the next frame arrives itself.
  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  s_now_ms = 1000;
  wire_put(good, good_n / 2);
  poll_all();
  s_now_ms += 201;
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "stale") != NULL);
  wire_put(good, good_n);
  poll_all();
  assert(s_dispatched == 1 && s_errors == 1);

  // The largest frame the buffer holds arrives; one byte more is dropped as
  // an overflow, and the next frame arrives.
  size_t biggest = 0;
  for (size_t cbor_len = MAX_COBS_FRAME_SIZE; cbor_len > 0; cbor_len--) {
    biggest = big_frame("big", cbor_len, f);
    if (biggest - 1 <= MAX_COBS_FRAME_SIZE) {
      break;
    }
  }
  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  wire_put(f, biggest);
  poll_all();
  assert(s_errors == 0 && s_dispatched == 1 && strcmp(s_cmd, "big") == 0);

  wire_clear();
  s_errors = 0;
  s_dispatched = 0;
  memset(f, 0x11, MAX_COBS_FRAME_SIZE + 1);
  wire_put(f, MAX_COBS_FRAME_SIZE + 1);
  wire_put(good, good_n);
  wire_put(good, good_n);
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "overflow") != NULL);
  assert(s_dispatched == 2 && strcmp(s_cmd, "ok") == 0);
  printf("uart_receiver: drops and recovers ok (largest frame %zu bytes)\n", biggest);
}

// The sender's and the receiver's buffers (uart_sender.c, uart_receiver.c).
extern uint8_t cobs_encoded_buffer[];
extern uint8_t decoded_buffer[];

static bool holds(const uint8_t *buf, size_t size, const char *marker)
{
  return memmem(buf, size, marker, strlen(marker)) != NULL;
}

static void test_frames_cleared(void)
{
  // A command named like a joining code, so its text is in the frame as it is.
  static const char marker[] = "J01NMEXY";
  static const uint8_t cbor[] = { 0x82, 0x68, 'J', '0', '1', 'N', 'M', 'E', 'X', 'Y', 0x81, 0x05 };
  static uint8_t frame[64];
  uint8_t tmp[sizeof cbor + 2];
  memcpy(tmp, cbor, sizeof cbor);
  size_t frame_n = uart_frame_encode(tmp, sizeof cbor, frame);
  size_t cobs_size = MAX_PAYLOAD_SIZE + (MAX_PAYLOAD_SIZE / 254) + 2;

  // Written: the sender's frame buffer no longer holds it.
  static uint8_t pkt[MAX_PAYLOAD_SIZE + 2];
  memcpy(pkt, cbor, sizeof cbor);
  wire_clear();
  uart_send_packet(s_wire, pkt, sizeof cbor);
  assert(holds(s_wire, s_wire_len, marker));
  assert(!holds(cobs_encoded_buffer, cobs_size, marker));

  // Handled: neither the frame nor its decoded copy stays.
  s_dispatched = 0;
  poll_all();
  assert(s_dispatched == 1 && strcmp(s_cmd, marker) == 0);
  assert(!holds(s_ctx->frame_buffer, MAX_COBS_FRAME_SIZE, marker));
  assert(!holds(decoded_buffer, MAX_COBS_FRAME_SIZE, marker));

  // Dropped for a bad CRC, and as a stale partial frame: the same.
  wire_clear();
  s_errors = 0;
  static uint8_t bad[64];
  memcpy(bad, frame, frame_n);
  bad[1 + sizeof cbor - 1] ^= 0x40;   // the argument (no zero in the CBOR: COBS copies it as it is)
  wire_put(bad, frame_n);
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "CRC") != NULL);
  assert(!holds(s_ctx->frame_buffer, MAX_COBS_FRAME_SIZE, marker));
  assert(!holds(decoded_buffer, MAX_COBS_FRAME_SIZE, marker));
  wire_clear();
  s_errors = 0;
  s_now_ms = 5000;
  wire_put(frame, frame_n - 1);   // no delimiter
  poll_all();
  assert(holds(s_ctx->frame_buffer, MAX_COBS_FRAME_SIZE, marker));
  s_now_ms += 201;
  poll_all();
  assert(s_errors == 1 && strstr(s_last_error, "stale") != NULL);
  assert(!holds(s_ctx->frame_buffer, MAX_COBS_FRAME_SIZE, marker));
  printf("uart_rpc: frames cleared ok\n");
}

int main(void)
{
  test_fixed_frames();
  test_reference_and_round_trip();
  s_ctx = uart_rpc_init(uart_hal_init(NULL, 0), handler);
  assert(s_ctx != NULL);
  test_round_trip();
  test_receiver_drops_and_recovers();
  test_frames_cleared();
  free(s_ctx);
  printf("test_uart_frame: ok\n");
  return 0;
}
