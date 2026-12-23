// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A bundle in transit expanded into the bundle (bundle_z.h). */

#include "bundle_z.h"

#include <stdlib.h>
#include <string.h>

#include "LzmaDec.h"
#include "crc32.h"

/* The decoder produces at most this much per call, so a step's time follows
 * the bytes asked of it. */
#define CALL_OUT   1024u
/* Output gathered into whole words for the slot's writes. */
#define OUT_BUF    256u

/* ROMFS record kinds (MicroPython's extmod/vfs_rom.c). */
#define ROMFS_DATA 2u
#define ROMFS_DIR  4u
#define ROMFS_FILE 5u
#define ROMFS_FS   0x14a6b1u
#define ROMFS_DEPTH_MAX 8

/* A delta's base, piece by piece: one file's bytes in the image. */
typedef struct {
  const uint8_t *at;
  uint32_t len;
} base_seg_t;
#define BASE_SEGS_MAX BUNDLE_MAX_FILES

/* Where a delta's patch is: reading a number, or the bytes of a record. */
enum { P_DIFF_LEN, P_DIFF, P_EXTRA_LEN, P_EXTRA, P_MOVE };

static void *heap_alloc(ISzAllocPtr p, size_t size)
{
  (void)p;
  return malloc(size);
}

static void heap_free(ISzAllocPtr p, void *address)
{
  (void)p;
  free(address);
}

static const ISzAlloc s_alloc = { heap_alloc, heap_free };

static struct {
  bool active;
  bool delta;
  CLzmaDec dec;
  const uint8_t *src;
  uint32_t src_len;
  uint32_t in;          /* stream bytes consumed, from the header's end */
  uint32_t size;        /* the bundle's */
  uint32_t expect_crc;
  uint32_t out;         /* bundle bytes produced */
  uint32_t crc;
  uint32_t flushed;     /* bundle bytes handed to write */
  uint32_t buf_len;
  bundle_z_write_fn write;
  const char *why;
  /* A delta: its base, and where the patch is. */
  base_seg_t *segs;
  uint32_t nsegs;
  uint32_t base_len;
  uint32_t seg;         /* the base offset's piece, and the offset in it */
  uint32_t seg_off;
  uint32_t from;        /* the base offset */
  uint64_t patched;     /* patch bytes read, at most BUNDLE_Z_PATCH_MAX of the size */
  uint32_t left;        /* bytes of the record's difference or extra */
  uint32_t num;         /* the number being read, and its next bits' place */
  uint8_t shift;
  uint8_t part;
} s_z;

static uint8_t s_buf[OUT_BUF] __attribute__((aligned(4)));

uint32_t bundle_z_out(void)
{
  return s_z.out;
}

const char *bundle_z_why(void)
{
  return s_z.why != NULL ? s_z.why : "";
}

void bundle_z_end(void)
{
  if (s_z.active) {
    LzmaDec_FreeProbs(&s_z.dec, &s_alloc);
    free(s_z.dec.dic);
    s_z.dec.dic = NULL;
    free(s_z.segs);
    s_z.segs = NULL;
  }
  s_z.active = false;
}

// ------------------------------------------------------- a delta's base

// A ROMFS number: 7 bits a byte, most significant first, the top bit set on
// all but the last.
static bool romfs_uint(const uint8_t **p, const uint8_t *end, uint32_t *n)
{
  uint32_t v = 0;
  for (int i = 0; i < 5 && *p < end; i++) {
    uint8_t b = *(*p)++;
    v = (v << 7) | (b & 0x7Fu);
    if (!(b & 0x80u)) {
      *n = v;
      return true;
    }
  }
  return false;
}

// The files of the records in [p, end), in order, into s_z.segs; at the
// image's root, bundle.json is the installer's own and not the bundle's.
static bool walk(const uint8_t *p, const uint8_t *end, int depth)
{
  while (p < end) {
    uint32_t kind, n, name_len;
    if (!romfs_uint(&p, end, &kind) || !romfs_uint(&p, end, &n) || n > (uint32_t)(end - p)) {
      return false;
    }
    const uint8_t *next = p + n;
    if (kind == ROMFS_DIR || kind == ROMFS_FILE) {
      if (!romfs_uint(&p, next, &name_len) || name_len > (uint32_t)(next - p)) {
        return false;
      }
      bool own = depth == 0 && name_len == 11 && memcmp(p, "bundle.json", 11) == 0;
      p += name_len;
      if (kind == ROMFS_DIR) {
        if (depth == ROMFS_DEPTH_MAX || !walk(p, next, depth + 1)) {
          return false;
        }
      } else {
        while (!own && p < next) {
          uint32_t k, m;
          if (!romfs_uint(&p, next, &k) || !romfs_uint(&p, next, &m) || m > (uint32_t)(next - p)) {
            return false;
          }
          if (k == ROMFS_DATA) {
            if (s_z.nsegs == BASE_SEGS_MAX) {
              return false;
            }
            s_z.segs[s_z.nsegs++] = (base_seg_t){ p, m };
            s_z.base_len += m;
          }
          p += m;
        }
      }
    }
    p = next;
  }
  return true;
}

static bool base_of(const uint8_t *image, uint32_t image_len, uint32_t want, bool flat)
{
  const uint8_t *p = image, *end = image != NULL ? image + image_len : NULL;
  uint32_t kind, n;
  s_z.segs = malloc(BASE_SEGS_MAX * sizeof *s_z.segs);
  if (s_z.segs == NULL) {
    s_z.why = "no heap for the base";
    return false;
  }
  if (flat && image != NULL && image_len == want) {
    s_z.segs[0] = (base_seg_t){ image, image_len };
    s_z.nsegs = 1;
    s_z.base_len = image_len;
    return true;
  }
  if (flat || image == NULL || !romfs_uint(&p, end, &kind) || kind != ROMFS_FS || !romfs_uint(&p, end, &n) ||
      n > (uint32_t)(end - p) || !walk(p, p + n, 0) || s_z.base_len != want) {
    s_z.why = flat ? "the running core is not the delta's base" : "the application's image is not the delta's base";
    return false;
  }
  return true;
}

static void seek(uint32_t at)
{
  s_z.seg = 0;
  while (at >= s_z.segs[s_z.seg].len) {
    at -= s_z.segs[s_z.seg].len;
    s_z.seg++;
  }
  s_z.seg_off = at;
}

static uint8_t base_next(void)
{
  while (s_z.seg_off == s_z.segs[s_z.seg].len) {
    s_z.seg++;
    s_z.seg_off = 0;
  }
  return s_z.segs[s_z.seg].at[s_z.seg_off++];
}

// ------------------------------------------------------------- the stream

static bool z_begin(const uint8_t *src, uint32_t len, const bundle_z_t *z, bundle_z_write_fn write,
                  const uint8_t *image, uint32_t image_len, bool flat)
{
  bundle_z_end();
  memset(&s_z, 0, sizeof s_z);
  uint8_t props[LZMA_PROPS_SIZE] = { z->props, (uint8_t)z->dict, (uint8_t)(z->dict >> 8), (uint8_t)(z->dict >> 16),
                                     (uint8_t)(z->dict >> 24) };
  LzmaDec_Construct(&s_z.dec);
  if (LzmaDec_AllocateProbs(&s_z.dec, props, LZMA_PROPS_SIZE, &s_alloc) != SZ_OK) {
    s_z.why = "no heap for the decoder";
    return false;
  }
  s_z.dec.dic = malloc(z->dict);
  s_z.active = true;
  if (s_z.dec.dic == NULL) {
    s_z.why = "no heap for the dictionary";
  } else if (z->method == BUNDLE_Z_DELTA && !base_of(image, image_len, z->base_len, flat)) {
    // base_of() says why
  } else {
    s_z.why = NULL;
  }
  if (s_z.why != NULL) {
    bundle_z_end();
    return false;
  }
  s_z.delta = z->method == BUNDLE_Z_DELTA;
  s_z.dec.dicBufSize = z->dict;
  LzmaDec_Init(&s_z.dec);
  s_z.src = src + z->header_len;
  s_z.src_len = len - z->header_len;
  s_z.size = z->size;
  s_z.expect_crc = z->crc;
  s_z.write = write;
  return true;
}

bool bundle_z_begin(const uint8_t *src, uint32_t len, const bundle_z_t *z, bundle_z_write_fn write,
                    const uint8_t *image, uint32_t image_len)
{
  return z_begin(src, len, z, write, image, image_len, false);
}

bool bundle_z_begin_flat(const uint8_t *src, uint32_t len, const bundle_z_t *z, bundle_z_write_fn write,
                         const uint8_t *base, uint32_t base_len)
{
  return z_begin(src, len, z, write, base, base_len, true);
}

static bool flush(void)
{
  uint32_t n = (s_z.buf_len + 3u) & ~3u;
  memset(s_buf + s_z.buf_len, 0xFF, n - s_z.buf_len);
  if (n != 0 && !s_z.write(s_z.flushed, s_buf, n)) {
    s_z.why = "the slot write failed";
    return false;
  }
  s_z.flushed += s_z.buf_len;
  s_z.buf_len = 0;
  return true;
}

static bool emit(const uint8_t *p, uint32_t n)
{
  s_z.crc = crc32_update(s_z.crc, p, n);
  s_z.out += n;
  while (n > 0) {
    uint32_t take = OUT_BUF - s_z.buf_len;
    if (take > n) {
      take = n;
    }
    memcpy(s_buf + s_z.buf_len, p, take);
    s_z.buf_len += take;
    p += take;
    n -= take;
    if (s_z.buf_len == OUT_BUF && !flush()) {
      return false;
    }
  }
  return true;
}

// @p n bytes of a delta's patch: the bundle they make goes to emit().
static bool patch(const uint8_t *p, uint32_t n)
{
  while (n > 0) {
    if (s_z.part == P_DIFF || s_z.part == P_EXTRA) {
      uint32_t take = n < s_z.left ? n : s_z.left;
      if (s_z.part == P_EXTRA) {
        if (!emit(p, take)) {
          return false;
        }
      } else {
        for (uint32_t done = 0; done < take;) {
          uint8_t made[32];
          uint32_t k = take - done < sizeof made ? take - done : sizeof made;
          for (uint32_t i = 0; i < k; i++) {
            made[i] = (uint8_t)(base_next() + p[done + i]);
          }
          if (!emit(made, k)) {
            return false;
          }
          done += k;
        }
      }
      p += take;
      n -= take;
      s_z.left -= take;
      if (s_z.left == 0) {
        s_z.part++;   // the difference's extra, or the extra's move
      }
      continue;
    }
    uint8_t b = *p++;
    n--;
    if (s_z.shift == 28 && (b & 0x70u) != 0) {
      s_z.why = "the patch is corrupt";   // a number past 32 bits
      return false;
    }
    s_z.num |= (uint32_t)(b & 0x7Fu) << s_z.shift;
    s_z.shift += 7;
    if (b & 0x80u) {
      if (s_z.shift > 28) {
        s_z.why = "the patch is corrupt";
        return false;
      }
      continue;
    }
    uint32_t v = s_z.num;
    s_z.num = 0;
    s_z.shift = 0;
    if (s_z.part == P_MOVE) {
      s_z.from += (v & 1u) ? ~(v >> 1) : (v >> 1);
      s_z.part = P_DIFF_LEN;
      continue;
    }
    if (v > s_z.size - s_z.out ||
        (s_z.part == P_DIFF_LEN && (s_z.from > s_z.base_len || v > s_z.base_len - s_z.from))) {
      s_z.why = "the patch runs past the base or the bundle";
      return false;
    }
    if (s_z.part == P_DIFF_LEN && v != 0) {
      seek(s_z.from);
      s_z.from += v;
    }
    s_z.left = v;
    s_z.part += v != 0 ? 1 : 2;   // into the bytes, or past them
  }
  return true;
}

static bundle_z_status_t failed(const char *why)
{
  s_z.why = why;
  bundle_z_end();
  return BUNDLE_Z_FAILED;
}

bundle_z_status_t bundle_z_step(uint32_t out_bytes)
{
  if (!s_z.active) {
    return BUNDLE_Z_FAILED;
  }
  // The bundle ends at the header's size, whatever more the stream would make.
  uint32_t goal = out_bytes < s_z.size - s_z.out ? s_z.out + out_bytes : s_z.size;
  uint32_t fed = 0;   // the stream's output this step: a delta's patch may make less
  while (s_z.out < s_z.size && s_z.out < goal && fed < out_bytes) {
    // A patch byte makes at most one bundle byte (its varints make none), so
    // the step asks for no more than it has left to make, and its writes end
    // by its goal.
    uint32_t want = goal - s_z.out;
    SizeT room = s_z.dec.dicBufSize - s_z.dec.dicPos;
    if (want > room) {
      want = (uint32_t)room;
    }
    if (want > CALL_OUT) {
      want = CALL_OUT;
    }
    SizeT at = s_z.dec.dicPos;
    SizeT in_len = s_z.src_len - s_z.in;
    ELzmaStatus status;
    SRes res = LzmaDec_DecodeToDic(&s_z.dec, at + want, s_z.src + s_z.in, &in_len, LZMA_FINISH_ANY, &status);
    s_z.in += (uint32_t)in_len;
    uint32_t made = (uint32_t)(s_z.dec.dicPos - at);
    fed += made;
    if (res != SZ_OK) {
      return failed("the stream is corrupt");
    }
    if (s_z.delta) {
      s_z.patched += made;
      if (s_z.patched > BUNDLE_Z_PATCH_MAX(s_z.size)) {
        return failed("the patch is longer than its bundle allows");
      }
    }
    if (!(s_z.delta ? patch(s_z.dec.dic + at, made) : emit(s_z.dec.dic + at, made))) {
      return failed(s_z.why);
    }
    if (s_z.dec.dicPos == s_z.dec.dicBufSize) {
      s_z.dec.dicPos = 0;
    }
    if (made == 0 && (in_len == 0 || status == LZMA_STATUS_FINISHED_WITH_MARK)) {
      return failed("the stream ends before the bundle does");
    }
  }
  if (s_z.out < s_z.size) {
    return BUNDLE_Z_MORE;
  }
  if (!flush()) {
    return failed(s_z.why);
  }
  bool ok = s_z.crc == s_z.expect_crc;
  bundle_z_end();
  if (!ok) {
    s_z.why = "the bundle's CRC-32 is not the header's";
    return BUNDLE_Z_FAILED;
  }
  return BUNDLE_Z_DONE;
}
