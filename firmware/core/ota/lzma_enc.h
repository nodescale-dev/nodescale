// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* lzma_enc — a small streaming LZMA encoder, for a stream the port's
 * bootloader decodes (core_delta.h: a core image rebuilt on the node and
 * written into the slot as an LZMA GBL).
 *
 * Its parameters are the bootloader's limits (btl_decompress_lzma.h): an
 * 8 KB dictionary, and lc 1, lp 1, pb 2, the properties the vendor tool's
 * GBLs carry, whose probabilities fit the bootloader's 10 KB.
 * The stream ends with the end mark, which the bootloader requires.
 *
 * Matching is greedy with a one-step lazy look, over hash chains of the last
 * 8 KB, and tries the four repeated distances first. Each byte is encoded
 * once, as it is written, so the work per call follows the bytes given.
 * Memory is the caller's (lzma_enc_mem() bytes, word-aligned); nothing is
 * allocated here.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZMA_ENC_LC       1
#define LZMA_ENC_LP       1
#define LZMA_ENC_PB       2
#define LZMA_ENC_PROPS    ((LZMA_ENC_PB * 5 + LZMA_ENC_LP) * 9 + LZMA_ENC_LC)
#define LZMA_ENC_DICT     8192u

/** Where the compressed stream goes, in order; false stops the encoder. */
typedef bool (*lzma_enc_out_fn)(void *ctx, const uint8_t *buf, size_t len);

typedef struct lzma_enc lzma_enc_t;

/** The bytes lzma_enc_init() needs. */
size_t lzma_enc_mem(void);

/** Begin a stream in @p mem (lzma_enc_mem() bytes, word-aligned). */
lzma_enc_t *lzma_enc_init(void *mem, lzma_enc_out_fn out, void *ctx);

/** Bytes lzma_enc_write() takes now: at least 1 KB, until the end. */
size_t lzma_enc_room(const lzma_enc_t *e);

/** Encode @p n more bytes of the input (at most lzma_enc_room()); those it
 *  cannot yet match against what follows wait for the next call. False when
 *  the output refused a write. */
bool lzma_enc_write(lzma_enc_t *e, const uint8_t *p, size_t n);

/** Encode what is left, the end mark, and flush. False as for write. */
bool lzma_enc_finish(lzma_enc_t *e);

/** Input bytes taken, and compressed bytes given to the output. */
uint32_t lzma_enc_in(const lzma_enc_t *e);
uint32_t lzma_enc_out(const lzma_enc_t *e);

#ifdef __cplusplus
}
#endif
