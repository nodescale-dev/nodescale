// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A core rebuilt from its delta into an LZMA GBL (core_z.h). */

#include "core_z.h"

#if NODESCALE_CORE_DELTA

#include <stdlib.h>
#include <string.h>

#include "LzmaDec.h"
#include "bundle_z.h"
#include "crc32.h"
#include "lzma_enc.h"
#include "sha256.h"

// The encoder's memory, the rebuild's largest; a host test refuses it to
// stand for a heap that cannot give it.
#ifdef CORE_Z_TEST_ALLOC
void *core_z_test_malloc(size_t size);
#define CORE_Z_MALLOC core_z_test_malloc
#else
#define CORE_Z_MALLOC malloc
#endif

/* The bootloader's LZMA buffers (btl_decompress_lzma.h): the decoder that
 * checks the stream gets no more, so a stream it expands is one the
 * bootloader expands. */
#define BTL_PROBS_MAX   (10u * 1024u)
#define BTL_DICT_MAX    (8u * 1024u)
#define CHECK_OUT       768u
/* The dry run's stream, held from the encoder until the checking decoder has
 * expanded it: a step's image (256 B, fw_slot.c) encodes to well under 2 KB
 * even at LZMA's worst, and the encoder takes no more while any is held. */
#define CHECK_PEND      4096u
/* The GBL gathered into whole words for the slot. */
#define GBL_BUF         256u

static void *btl_alloc(ISzAllocPtr p, size_t size);
static void btl_free(ISzAllocPtr p, void *address);
static const ISzAlloc s_btl = { btl_alloc, btl_free };

static struct {
  bool active;
  bool dry;
  core_z_write_fn write;
  core_delta_t d;
  uint8_t head[CORE_DELTA_HEAD_MAX];
  void *enc_mem;
  lzma_enc_t *enc;
  sha256_ctx_t image_sha;
  /* the stream the encoder makes */
  uint32_t stream_len;
  uint32_t stream_crc;
  uint32_t expect_len;
  uint32_t expect_crc;
  /* the checking decoder: the dry run's, then the read-back's */
  bool check_on;
  bool check_done;
  CLzmaDec check;
  sha256_ctx_t check_sha;
  uint32_t check_out;
  uint32_t read;         /* the read-back's stream bytes taken */
  uint8_t *pend;         /* the dry run's stream the checking decoder has yet to take */
  uint32_t pend_len;
  /* the GBL, as written */
  uint32_t gbl_off;      /* bytes handed to write, a word multiple */
  uint32_t gbl_crc;
  uint32_t buf_len;
  bool patched;          /* the image is whole: the next step ends the stream */
  bool finished;         /* the stream has ended (a dry run may have some of it to check) */
  bool rebuilt;
  const char *why;
} s_c;

static uint8_t s_buf[GBL_BUF] __attribute__((aligned(4)));
static uint8_t s_check_buf[CHECK_OUT];
static int s_btl_allocs;

static void *btl_alloc(ISzAllocPtr p, size_t size)
{
  (void)p;
  // As the bootloader's: the probabilities, then the dictionary, each within
  // its static buffer there.
  size_t cap = s_btl_allocs == 0 ? BTL_PROBS_MAX : BTL_DICT_MAX;
  if (s_btl_allocs > 1 || size > cap) {
    return NULL;
  }
  void *m = malloc(size);
  if (m != NULL) {
    s_btl_allocs++;
  }
  return m;
}

static void btl_free(ISzAllocPtr p, void *address)
{
  (void)p;
  if (address != NULL) {
    free(address);
    s_btl_allocs--;
  }
}

const char *core_z_why(void)
{
  return s_c.why != NULL ? s_c.why : "";
}

uint32_t core_z_stream_len(void)
{
  return s_c.stream_len;
}

uint32_t core_z_stream_crc(void)
{
  return s_c.stream_crc;
}

uint32_t core_z_checked(void)
{
  return s_c.check_out;
}

bool core_z_ending(void)
{
  return s_c.active && s_c.patched && !s_c.finished;
}

uint32_t core_z_gbl_len(void)
{
  return core_delta_gbl_len(s_c.d.head_len, s_c.stream_len);
}

static void check_free(void)
{
  if (s_c.check_on) {
    LzmaDec_Free(&s_c.check, &s_btl);
    s_c.check_on = false;
  }
}

void core_z_end(void)
{
  bundle_z_end();
  check_free();
  free(s_c.enc_mem);
  s_c.enc_mem = NULL;
  s_c.enc = NULL;
  free(s_c.pend);
  s_c.pend = NULL;
  s_c.pend_len = 0;
  s_c.active = false;
}

static core_z_status_t failed(const char *why)
{
  core_z_end();
  s_c.why = why;
  return CORE_Z_FAILED;
}

// ----------------------------------------------------- the checking decoder

static bool check_begin(const uint8_t props[LZMA_PROPS_SIZE])
{
  check_free();
  LzmaDec_Construct(&s_c.check);
  s_btl_allocs = 0;
  if (LzmaDec_Allocate(&s_c.check, props, LZMA_PROPS_SIZE, &s_btl) != SZ_OK) {
    return false;
  }
  LzmaDec_Init(&s_c.check);
  sha256_init(&s_c.check_sha);
  s_c.check_on = true;
  s_c.check_done = false;
  s_c.check_out = 0;
  return true;
}

// Expand up to @p n more bytes of the stream, as the bootloader does: into a
// 768 B buffer, until it ends on the end mark, with nothing after it. It stops
// early once it has expanded @p out_cap bytes; @p used is the stream it took.
static bool check_feed(const uint8_t *p, size_t n, size_t *used, uint32_t out_cap)
{
  size_t n0 = n;
  uint32_t out0 = s_c.check_out;
  for (;;) {
    *used = n0 - n;
    if (s_c.check_done) {
      return n == 0;
    }
    if (s_c.check_out - out0 >= out_cap) {
      return true;
    }
    SizeT out = sizeof s_check_buf, in = n;
    ELzmaStatus st;
    if (LzmaDec_DecodeToBuf(&s_c.check, s_check_buf, &out, p, &in, LZMA_FINISH_ANY, &st) != SZ_OK ||
        out > s_c.d.stream.size - s_c.check_out) {
      return false;
    }
    sha256_update(&s_c.check_sha, s_check_buf, out);
    s_c.check_out += (uint32_t)out;
    p += in;
    n -= in;
    if (st == LZMA_STATUS_FINISHED_WITH_MARK) {
      s_c.check_done = true;
      continue;
    }
    if (n == 0 && out < sizeof s_check_buf) {
      *used = n0;
      return true;
    }
    if (in == 0 && out == 0) {
      return false;
    }
  }
}

static bool check_whole(void)
{
  uint8_t sha[SHA256_LEN];
  sha256_final(&s_c.check_sha, sha);
  return s_c.check_done && s_c.check_out == s_c.d.stream.size && memcmp(sha, s_c.d.sha, sizeof sha) == 0;
}

// ------------------------------------------------------------------ the GBL

static bool gbl_flush(uint32_t n)
{
  if (n != 0 && !s_c.write(s_c.gbl_off, s_buf, n)) {
    s_c.why = "the slot write failed";
    return false;
  }
  s_c.gbl_off += n;
  memmove(s_buf, s_buf + n, s_c.buf_len - n);
  s_c.buf_len -= n;
  return true;
}

static bool gbl_emit(const void *data, size_t n)
{
  const uint8_t *p = data;
  s_c.gbl_crc = crc32_update(s_c.gbl_crc, p, n);
  while (n != 0) {
    size_t take = GBL_BUF - s_c.buf_len < n ? GBL_BUF - s_c.buf_len : n;
    memcpy(s_buf + s_c.buf_len, p, take);
    s_c.buf_len += (uint32_t)take;
    p += take;
    n -= take;
    if (s_c.buf_len == GBL_BUF && !gbl_flush(GBL_BUF)) {
      return false;
    }
  }
  return true;
}

static void le32_put(uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint32_t le32_get(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// The LZMA program tag's header and prefix: id, length, address, the
// stream's properties and dictionary, and the image's length in 8 bytes.
static void prog_head(uint8_t out[8u + GBL_LZMA_PREFIX_LEN], uint32_t stream_len)
{
  memset(out, 0, 8u + GBL_LZMA_PREFIX_LEN);
  le32_put(out, GBL_TAG_ID_PROG_LZMA);
  le32_put(out + 4, GBL_LZMA_PREFIX_LEN + stream_len);
  le32_put(out + 8, s_c.d.address);
  out[12] = LZMA_ENC_PROPS;
  le32_put(out + 13, LZMA_ENC_DICT);
  le32_put(out + 17, s_c.d.stream.size);
}

// --------------------------------------------------------------- the stream

static bool stream_out(void *ctx, const uint8_t *buf, size_t len)
{
  (void)ctx;
  s_c.stream_len += (uint32_t)len;
  s_c.stream_crc = crc32_update(s_c.stream_crc, buf, len);
  if (s_c.dry) {
    // Held for the checking decoder, which expands it a step's worth at a
    // time: a few bytes of stream can stand for a long run of the image.
    if (len > CHECK_PEND - s_c.pend_len) {
      s_c.why = "the stream outran the dry run's buffer";
      return false;
    }
    memcpy(s_c.pend + s_c.pend_len, buf, len);
    s_c.pend_len += (uint32_t)len;
    return true;
  }
  if (s_c.stream_len > s_c.expect_len) {
    s_c.why = "the stream is not the dry run's";
    return false;
  }
  return gbl_emit(buf, len);
}

// The image, as the patch makes it: bundle_z's output, its last piece padded.
static bool image_in(uint32_t offset, const uint8_t *buf, size_t len)
{
  if (offset >= s_c.d.stream.size) {
    return true;
  }
  if (len > s_c.d.stream.size - offset) {
    len = s_c.d.stream.size - offset;
  }
  sha256_update(&s_c.image_sha, buf, len);
  return lzma_enc_write(s_c.enc, buf, len);
}

bool core_z_begin(const uint8_t *src, uint32_t len, const core_delta_t *d, const uint8_t *base, core_z_write_fn write,
                  uint32_t stream_len, uint32_t stream_crc)
{
  core_z_end();
  memset(&s_c, 0, sizeof s_c);
  s_c.d = *d;
  memcpy(s_c.head, d->head, d->head_len);
  s_c.d.head = s_c.head;
  s_c.dry = write == NULL;
  s_c.write = write;
  s_c.expect_len = stream_len;
  s_c.expect_crc = stream_crc;
  s_c.active = true;
  sha256_init(&s_c.image_sha);
  uint8_t props[LZMA_PROPS_SIZE] = { LZMA_ENC_PROPS };
  le32_put(props + 1, LZMA_ENC_DICT);
  s_c.enc_mem = CORE_Z_MALLOC(lzma_enc_mem());
  if (s_c.enc_mem == NULL) {
    (void)failed("no heap for the encoder");
    return false;
  }
  if (s_c.dry && ((s_c.pend = malloc(CHECK_PEND)) == NULL || !check_begin(props))) {
    (void)failed("no heap for the checking decoder");
    return false;
  }
  if (!bundle_z_begin_flat(src, len, &d->stream, image_in, base, d->stream.base_len)) {
    (void)failed(bundle_z_why());
    return false;
  }
  s_c.enc = lzma_enc_init(s_c.enc_mem, stream_out, NULL);
  if (!s_c.dry) {
    uint8_t ph[8u + GBL_LZMA_PREFIX_LEN];
    prog_head(ph, stream_len);
    // Held in the buffer until the stream fills it: nothing is written yet.
    (void)gbl_emit(s_c.head, s_c.d.head_len);
    (void)gbl_emit(ph, sizeof ph);
  }
  return true;
}

// The dry run's step while stream is held: the checking decoder expands at
// most about @p bytes of it, and once the stream has ended and all of it is
// expanded, it must be the image.
static core_z_status_t check_step(uint32_t bytes)
{
  size_t used;
  if (!check_feed(s_c.pend, s_c.pend_len, &used, bytes)) {
    return failed("the stream fails the bootloader's decoder");
  }
  memmove(s_c.pend, s_c.pend + used, s_c.pend_len - used);
  s_c.pend_len -= (uint32_t)used;
  if (s_c.pend_len != 0 || !s_c.finished) {
    return CORE_Z_MORE;
  }
  if (!check_whole()) {
    return failed("the stream does not expand to the image");
  }
  s_c.rebuilt = true;
  core_z_end();
  return CORE_Z_DONE;
}

core_z_status_t core_z_step(uint32_t bytes)
{
  if (!s_c.active || s_c.rebuilt) {
    return CORE_Z_FAILED;
  }
  if (s_c.dry && (s_c.pend_len != 0 || s_c.finished)) {
    return check_step(bytes);
  }
  if (!s_c.patched) {
    switch (bundle_z_step(bytes)) {
      case BUNDLE_Z_MORE:
        return s_c.why != NULL ? failed(s_c.why) : CORE_Z_MORE;
      case BUNDLE_Z_FAILED:
        return failed(s_c.why != NULL ? s_c.why : bundle_z_why());
      case BUNDLE_Z_DONE:
        break;
    }
    // The stream's end, its checks and the GBL's flush are a step of their own.
    s_c.patched = true;
    return CORE_Z_MORE;
  }
  if (!lzma_enc_finish(s_c.enc)) {
    return failed(s_c.why != NULL ? s_c.why : "the stream did not finish");
  }
  uint8_t sha[SHA256_LEN];
  sha256_final(&s_c.image_sha, sha);
  if (memcmp(sha, s_c.d.sha, sizeof sha) != 0) {
    return failed("the image's SHA-256 is not the delta's");
  }
  free(s_c.enc_mem);
  s_c.enc_mem = NULL;
  s_c.enc = NULL;
  s_c.finished = true;
  if (s_c.dry) {
    return CORE_Z_MORE;   // what the encoder's flush held is expanded in the next steps
  }
  s_c.rebuilt = true;
  if (s_c.stream_len != s_c.expect_len || s_c.stream_crc != s_c.expect_crc) {
    return failed("the stream is not the dry run's");
  }
  // Whole words to the slot; the last bytes wait for the end tag.
  if (!gbl_flush(s_c.buf_len & ~3u)) {
    return failed(s_c.why);
  }
  return CORE_Z_DONE;
}

// ---------------------------------------------------------------- read-back

core_z_status_t core_z_readback_step(const uint8_t *gbl, uint32_t bytes, uint32_t out)
{
  if (!s_c.active || !s_c.rebuilt || s_c.dry) {
    return CORE_Z_FAILED;
  }
  uint32_t at = s_c.d.head_len + 8u + GBL_LZMA_PREFIX_LEN;   // the stream's start in the GBL
  if (!s_c.check_on) {
    // What the bootloader will read: the head, then the tag and its prefix.
    uint8_t ph[8u + GBL_LZMA_PREFIX_LEN];
    prog_head(ph, s_c.stream_len);
    if (memcmp(gbl, s_c.head, s_c.d.head_len) != 0 || memcmp(gbl + s_c.d.head_len, ph, sizeof ph) != 0) {
      return failed("the GBL does not read back as the image");
    }
    uint8_t props[LZMA_PROPS_SIZE];
    props[0] = gbl[s_c.d.head_len + 12u];
    memcpy(props + 1, gbl + s_c.d.head_len + 13u, 4);
    if (le32_get(props + 1) != LZMA_ENC_DICT || !check_begin(props)) {
      return failed("no heap for the checking decoder");
    }
    s_c.read = 0;
  }
  // The stream lies in flash up to gbl_off, and its last bytes in s_buf.
  uint32_t in_flash = s_c.gbl_off - at;
  uint32_t out0 = s_c.check_out;
  while (bytes != 0 && s_c.read < s_c.stream_len && s_c.check_out - out0 < out) {
    const uint8_t *p;
    uint32_t n;
    if (s_c.read < in_flash) {
      p = gbl + at + s_c.read;
      n = in_flash - s_c.read;
    } else {
      p = s_buf + (s_c.read - in_flash);
      n = s_c.stream_len - s_c.read;
    }
    if (n > bytes) {
      n = bytes;
    }
    size_t used;
    if (!check_feed(p, n, &used, out - (s_c.check_out - out0))) {
      return failed("the GBL does not read back as the image");
    }
    s_c.read += (uint32_t)used;
    bytes -= (uint32_t)used;
  }
  if (s_c.read < s_c.stream_len) {
    return CORE_Z_MORE;
  }
  if (!check_whole()) {
    return failed("the GBL does not read back as the image");
  }
  check_free();
  return CORE_Z_DONE;
}

bool core_z_finish_gbl(void)
{
  if (!s_c.active || !s_c.rebuilt || s_c.dry || s_c.check_on || s_c.read != s_c.stream_len) {
    return false;
  }
  uint8_t tag[8];
  le32_put(tag, GBL_TAG_ID_END);
  le32_put(tag + 4, 4);
  bool ok = gbl_emit(tag, sizeof tag);
  uint8_t crc[4];
  le32_put(crc, s_c.gbl_crc);
  s_c.gbl_crc = 0;
  ok = ok && gbl_emit(crc, sizeof crc);
  // The last word padded as the slot takes it.
  uint32_t n = (s_c.buf_len + 3u) & ~3u;
  memset(s_buf + s_c.buf_len, 0xFF, n - s_c.buf_len);
  s_c.buf_len = n;
  ok = ok && gbl_flush(n);
  core_z_end();
  return ok;
}

#else

bool core_z_begin(const uint8_t *src, uint32_t len, const core_delta_t *d, const uint8_t *base, core_z_write_fn write,
                  uint32_t stream_len, uint32_t stream_crc)
{
  (void)src; (void)len; (void)d; (void)base; (void)write; (void)stream_len; (void)stream_crc;
  return false;
}

core_z_status_t core_z_step(uint32_t bytes)
{
  (void)bytes;
  return CORE_Z_FAILED;
}

core_z_status_t core_z_readback_step(const uint8_t *gbl, uint32_t bytes, uint32_t out)
{
  (void)gbl; (void)bytes; (void)out;
  return CORE_Z_FAILED;
}

uint32_t core_z_stream_len(void) { return 0; }
uint32_t core_z_stream_crc(void) { return 0; }
uint32_t core_z_checked(void) { return 0; }
bool core_z_ending(void) { return false; }
uint32_t core_z_gbl_len(void) { return 0; }
bool core_z_finish_gbl(void) { return false; }
void core_z_end(void) {}

const char *core_z_why(void)
{
  return "this build rebuilds no core";
}

#endif
