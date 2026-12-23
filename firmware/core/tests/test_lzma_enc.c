// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* lzma_enc (core/ota/lzma_enc.h) against the reference bootloader's LZMA
 * decoder, held to the bootloader's limits: its probabilities in 10 KB and an
 * 8 KB dictionary (btl_decompress_lzma.c's allocator), fed 512 B at a time
 * into a 768 B output as the bootloader feeds it, and ending on the end mark,
 * which the bootloader requires. And the output is the same however the input
 * is cut into writes: a core rebuilt at the commit must be byte for byte the
 * one its dry run checked. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "LzmaDec.h"
#include "ota/lzma_enc.h"

#define BTL_COUNTER_BYTES (10u * 1024u)
#define BTL_DICT_BYTES    (8u * 1024u)

/* The bootloader's allocator: the probabilities first, then the dictionary,
 * each refused past its static buffer. */
static int s_alloc_seq;
static void *btl_alloc(ISzAllocPtr p, size_t size)
{
  (void)p;
  size_t cap = s_alloc_seq == 0 ? BTL_COUNTER_BYTES : BTL_DICT_BYTES;
  if (s_alloc_seq > 1 || size > cap) {
    return NULL;
  }
  s_alloc_seq++;
  return malloc(size);
}
static void btl_free(ISzAllocPtr p, void *a)
{
  (void)p;
  free(a);
}
static const ISzAlloc s_btl = { btl_alloc, btl_free };

typedef struct {
  uint8_t *buf;
  size_t len, cap;
} sink_t;

static bool sink(void *ctx, const uint8_t *b, size_t n)
{
  sink_t *s = ctx;
  if (s->len + n > s->cap) {
    s->cap = (s->len + n) * 2;
    s->buf = realloc(s->buf, s->cap);
  }
  memcpy(s->buf + s->len, b, n);
  s->len += n;
  return true;
}

static uint32_t s_rand = 12345;
static uint32_t rnd(void)
{
  s_rand = s_rand * 1103515245u + 12345u;
  return s_rand >> 8;
}

// Compress @p in, writing it in pieces of at most @p piece bytes (0: random).
static sink_t encode(const uint8_t *in, size_t n, size_t piece)
{
  sink_t s = { 0 };
  void *mem = malloc(lzma_enc_mem());
  lzma_enc_t *e = lzma_enc_init(mem, sink, &s);
  for (size_t at = 0; at < n;) {
    size_t take = piece != 0 ? piece : 1u + rnd() % 3000u;
    size_t room = lzma_enc_room(e);
    assert(room >= 1024);
    if (take > room) {
      take = room;
    }
    if (take > n - at) {
      take = n - at;
    }
    assert(lzma_enc_write(e, in + at, take));
    at += take;
  }
  assert(lzma_enc_finish(e));
  assert(lzma_enc_in(e) == n && lzma_enc_out(e) == s.len);
  free(mem);
  return s;
}

// Expand as the bootloader does; true when it gives exactly @p want and ends
// on the mark with every byte of the stream used.
static bool btl_expand(const sink_t *z, const uint8_t *want, size_t n)
{
  uint8_t props[LZMA_PROPS_SIZE] = { LZMA_ENC_PROPS, (uint8_t)LZMA_ENC_DICT, (uint8_t)(LZMA_ENC_DICT >> 8),
                                     (uint8_t)(LZMA_ENC_DICT >> 16), (uint8_t)(LZMA_ENC_DICT >> 24) };
  CLzmaDec d;
  s_alloc_seq = 0;
  LzmaDec_Construct(&d);
  if (LzmaDec_Allocate(&d, props, LZMA_PROPS_SIZE, &s_btl) != SZ_OK) {
    return false;
  }
  LzmaDec_Init(&d);
  size_t in = 0, out = 0;
  bool ok = false;
  uint8_t buf[768];
  for (;;) {
    size_t ol = sizeof buf, il = z->len - in < 512 ? z->len - in : 512;
    ELzmaStatus st;
    if (LzmaDec_DecodeToBuf(&d, buf, &ol, z->buf + in, &il, LZMA_FINISH_ANY, &st) != SZ_OK) {
      break;
    }
    if (out + ol > n || memcmp(buf, want + out, ol) != 0) {
      break;
    }
    out += ol;
    in += il;
    if (st == LZMA_STATUS_FINISHED_WITH_MARK) {
      ok = out == n && in == z->len;
      break;
    }
    if (il == 0 && ol == 0) {
      break;
    }
  }
  LzmaDec_Free(&d, &s_btl);
  return ok;
}

static void check(const char *what, const uint8_t *in, size_t n)
{
  sink_t a = encode(in, n, 1024);
  assert(btl_expand(&a, in, n));
  // However the input is cut, the stream is the same.
  size_t pieces[] = { 1, 7, 4096, 0 };
  for (size_t i = 0; i < sizeof pieces / sizeof pieces[0]; i++) {
    sink_t b = encode(in, n, pieces[i]);
    assert(b.len == a.len && memcmp(a.buf, b.buf, a.len) == 0);
    free(b.buf);
  }
  printf("  ok: %s, %zu B to %zu B\n", what, n, a.len);
  free(a.buf);
}

int main(void)
{
  printf("lzma_enc:\n");
  size_t n = 300000;
  uint8_t *b = calloc(n, 1);

  check("nothing", b, 0);
  b[0] = 0x5A;
  check("one byte", b, 1);
  check("two bytes", (const uint8_t *)"ab", 2);

  memset(b, 0, n);
  check("zeros, matches at their longest", b, n);

  for (size_t i = 0; i < n; i++) {
    b[i] = (uint8_t)rnd();
  }
  check("noise, literals only", b, n);

  // Code-like: words from a small vocabulary, repeats at every distance up to
  // past the dictionary, and runs that cross it.
  for (size_t i = 0; i < n; i += 2) {
    uint32_t r = rnd();
    uint16_t w = (uint16_t)((r & 7) == 0 ? r : 0x4600 | ((r >> 3) & 0x3F));
    b[i] = (uint8_t)w;
    b[i + 1] = (uint8_t)(w >> 8);
    if ((r & 63) == 1 && i > 9000) {
      size_t back = 1 + (rnd() % 9000), len = 2 + rnd() % 400;
      for (size_t k = 0; k < len && i + 2 + k < n; k++) {
        b[i + 2 + k] = b[i + 2 + k - back];
      }
      i += len & ~(size_t)1;
    }
  }
  check("code-like, repeats near and past the dictionary", b, n);

  // Exactly at the dictionary's reach: a copy from 8192 back, and 8193.
  for (size_t i = 0; i < n; i++) {
    b[i] = (uint8_t)rnd();
  }
  memcpy(b + 20000, b + 20000 - LZMA_ENC_DICT, 300);
  memcpy(b + 40000, b + 40000 - LZMA_ENC_DICT - 1u, 300);
  check("a match at the dictionary's edge and one past it", b, n);

  free(b);
  return 0;
}
