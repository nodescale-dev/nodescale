// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A small streaming LZMA encoder (lzma_enc.h). The format is Igor Pavlov's
 * LZMA (lzma-specification.txt, public domain); the parse follows xz's fast
 * mode: greedy, the repeated distances first, and one position's lazy look. */

#include "lzma_enc.h"

#include <string.h>

#define NUM_STATES       12
#define POS_STATES       (1u << LZMA_ENC_PB)
#define LIT_STATES       (1u << (LZMA_ENC_LC + LZMA_ENC_LP))
#define MATCH_MIN        2u
#define MATCH_MAX        273u
#define LEN_LOW          8u
#define LEN_MID          8u
#define LEN_HIGH         256u
#define LEN_TO_POS       4u
#define POS_SLOTS        64u
#define END_POS_MODEL    14u
#define FULL_DISTANCES   128u
#define ALIGN_BITS       4u
#define PROB_INIT        1024u
#define TOP              (1u << 24)

/* The window: the dictionary behind the position, and what is written ahead
 * of it. A match may look this far ahead, plus one for the lazy look. */
#define RING             16384u
#define RING_MASK        (RING - 1u)
#define LOOK             (MATCH_MAX + 1u)
#define HASH_BITS        12u
#define HASH_SIZE        (1u << HASH_BITS)
#define CHAIN_DEPTH      24u
#define NICE_LEN         64u
#define OUT_BUF          256u

typedef uint16_t prob_t;

typedef struct {
  prob_t choice;
  prob_t choice2;
  prob_t low[POS_STATES][LEN_LOW];
  prob_t mid[POS_STATES][LEN_MID];
  prob_t high[LEN_HIGH];
} len_probs_t;

typedef struct {
  prob_t is_match[NUM_STATES][POS_STATES];
  prob_t is_rep[NUM_STATES];
  prob_t is_rep_g0[NUM_STATES];
  prob_t is_rep_g1[NUM_STATES];
  prob_t is_rep_g2[NUM_STATES];
  prob_t is_rep0_long[NUM_STATES][POS_STATES];
  prob_t pos_slot[LEN_TO_POS][POS_SLOTS];
  prob_t pos_special[FULL_DISTANCES - END_POS_MODEL];
  prob_t align[1u << ALIGN_BITS];
  len_probs_t len;
  len_probs_t rep_len;
  prob_t literal[LIT_STATES][0x300];
} probs_t;

struct lzma_enc {
  probs_t p;
  uint32_t head[HASH_SIZE];      /* a hash's latest position, plus one; 0 for none */
  uint16_t chain[LZMA_ENC_DICT]; /* a position's distance back to the one before of its hash */
  uint8_t ring[RING];
  uint8_t out_buf[OUT_BUF];
  /* the range coder */
  uint64_t low;
  uint32_t range;
  uint32_t cache_size;
  uint8_t cache;
  uint32_t out_len;
  uint32_t out_total;
  bool failed;
  /* the parse */
  uint32_t pos;                  /* the next byte to encode */
  uint32_t end;                  /* bytes written */
  uint32_t hashed;               /* positions put in the chains */
  uint32_t reps[4];
  uint32_t state;
  lzma_enc_out_fn out;
  void *ctx;
};

size_t lzma_enc_mem(void)
{
  return sizeof(lzma_enc_t);
}

uint32_t lzma_enc_in(const lzma_enc_t *e)
{
  return e->end;
}

uint32_t lzma_enc_out(const lzma_enc_t *e)
{
  return e->out_total;
}

// ------------------------------------------------------------- range coder

static void out_byte(lzma_enc_t *e, uint8_t b)
{
  e->out_buf[e->out_len++] = b;
  if (e->out_len == OUT_BUF) {
    if (!e->failed && !e->out(e->ctx, e->out_buf, OUT_BUF)) {
      e->failed = true;
    }
    e->out_total += OUT_BUF;
    e->out_len = 0;
  }
}

static void shift_low(lzma_enc_t *e)
{
  if ((uint32_t)e->low < 0xFF000000u || (uint32_t)(e->low >> 32) != 0) {
    uint8_t carry = (uint8_t)(e->low >> 32);
    uint8_t temp = e->cache;
    do {
      out_byte(e, (uint8_t)(temp + carry));
      temp = 0xFF;
    } while (--e->cache_size != 0);
    e->cache = (uint8_t)(e->low >> 24);
  }
  e->cache_size++;
  e->low = (e->low & 0x00FFFFFFu) << 8;
}

static void bit(lzma_enc_t *e, prob_t *prob, uint32_t b)
{
  uint32_t bound = (e->range >> 11) * *prob;
  if (b == 0) {
    e->range = bound;
    *prob = (prob_t)(*prob + ((2048u - *prob) >> 5));
  } else {
    e->low += bound;
    e->range -= bound;
    *prob = (prob_t)(*prob - (*prob >> 5));
  }
  while (e->range < TOP) {
    e->range <<= 8;
    shift_low(e);
  }
}

static void direct(lzma_enc_t *e, uint32_t v, uint32_t n)
{
  while (n-- != 0) {
    e->range >>= 1;
    if ((v >> n) & 1u) {
      e->low += e->range;
    }
    while (e->range < TOP) {
      e->range <<= 8;
      shift_low(e);
    }
  }
}

static void tree(lzma_enc_t *e, prob_t *probs, uint32_t nbits, uint32_t v)
{
  uint32_t m = 1;
  while (nbits-- != 0) {
    uint32_t b = (v >> nbits) & 1u;
    bit(e, &probs[m], b);
    m = (m << 1) | b;
  }
}

static void tree_rev(lzma_enc_t *e, prob_t *probs, uint32_t nbits, uint32_t v)
{
  uint32_t m = 1;
  while (nbits-- != 0) {
    uint32_t b = v & 1u;
    v >>= 1;
    bit(e, &probs[m], b);
    m = (m << 1) | b;
  }
}

// ---------------------------------------------------------------- symbols

static uint8_t at(const lzma_enc_t *e, uint32_t pos)
{
  return e->ring[pos & RING_MASK];
}

static void enc_len(lzma_enc_t *e, len_probs_t *lp, uint32_t len, uint32_t pos_state)
{
  len -= MATCH_MIN;
  if (len < LEN_LOW) {
    bit(e, &lp->choice, 0);
    tree(e, lp->low[pos_state], 3, len);
  } else if (len < LEN_LOW + LEN_MID) {
    bit(e, &lp->choice, 1);
    bit(e, &lp->choice2, 0);
    tree(e, lp->mid[pos_state], 3, len - LEN_LOW);
  } else {
    bit(e, &lp->choice, 1);
    bit(e, &lp->choice2, 1);
    tree(e, lp->high, 8, len - LEN_LOW - LEN_MID);
  }
}

static void enc_literal(lzma_enc_t *e)
{
  uint32_t pos = e->pos;
  uint32_t pos_state = pos & (POS_STATES - 1u);
  bit(e, &e->p.is_match[e->state][pos_state], 0);
  uint8_t prev = pos != 0 ? at(e, pos - 1u) : 0;
  uint32_t lit_state = ((pos & ((1u << LZMA_ENC_LP) - 1u)) << LZMA_ENC_LC) + (prev >> (8u - LZMA_ENC_LC));
  prob_t *probs = e->p.literal[lit_state];
  uint32_t sym = at(e, pos) | 0x100u;
  if (e->state >= 7) {
    // After a match: the byte at rep0 steers the first bits until they differ.
    uint32_t match = at(e, pos - e->reps[0] - 1u);
    uint32_t offs = 0x100;
    do {
      match <<= 1;
      uint32_t b = (sym >> 7) & 1u;
      bit(e, &probs[offs + (match & offs) + (sym >> 8)], b);
      sym <<= 1;
      offs &= ~(match ^ sym);
    } while (sym < 0x10000u);
  } else {
    do {
      bit(e, &probs[sym >> 8], (sym >> 7) & 1u);
      sym <<= 1;
    } while (sym < 0x10000u);
  }
  e->state = e->state < 4 ? 0 : e->state < 10 ? e->state - 3 : e->state - 6;
}

static void enc_match(lzma_enc_t *e, uint32_t dist, uint32_t len)
{
  uint32_t pos_state = e->pos & (POS_STATES - 1u);
  bit(e, &e->p.is_match[e->state][pos_state], 1);
  bit(e, &e->p.is_rep[e->state], 0);
  enc_len(e, &e->p.len, len, pos_state);
  uint32_t len_state = len - MATCH_MIN < LEN_TO_POS ? len - MATCH_MIN : LEN_TO_POS - 1u;
  uint32_t slot;
  if (dist < 4) {
    slot = dist;
  } else {
    uint32_t n = 31u - (uint32_t)__builtin_clz(dist);
    slot = (n << 1) | ((dist >> (n - 1u)) & 1u);
  }
  tree(e, e->p.pos_slot[len_state], 6, slot);
  if (slot >= 4) {
    uint32_t footer = (slot >> 1) - 1u;
    uint32_t base = (2u | (slot & 1u)) << footer;
    uint32_t reduced = dist - base;
    if (slot < END_POS_MODEL) {
      tree_rev(e, e->p.pos_special + base - slot - 1u, footer, reduced);
    } else {
      direct(e, reduced >> ALIGN_BITS, footer - ALIGN_BITS);
      tree_rev(e, e->p.align, ALIGN_BITS, reduced & ((1u << ALIGN_BITS) - 1u));
    }
  }
  e->reps[3] = e->reps[2];
  e->reps[2] = e->reps[1];
  e->reps[1] = e->reps[0];
  e->reps[0] = dist;
  e->state = e->state < 7 ? 7 : 10;
}

static void enc_rep(lzma_enc_t *e, uint32_t rep, uint32_t len)
{
  uint32_t pos_state = e->pos & (POS_STATES - 1u);
  bit(e, &e->p.is_match[e->state][pos_state], 1);
  bit(e, &e->p.is_rep[e->state], 1);
  if (rep == 0) {
    bit(e, &e->p.is_rep_g0[e->state], 0);
    bit(e, &e->p.is_rep0_long[e->state][pos_state], len != 1);
    if (len == 1) {
      e->state = e->state < 7 ? 9 : 11;
      return;
    }
  } else {
    uint32_t dist = e->reps[rep];
    bit(e, &e->p.is_rep_g0[e->state], 1);
    if (rep == 1) {
      bit(e, &e->p.is_rep_g1[e->state], 0);
    } else {
      bit(e, &e->p.is_rep_g1[e->state], 1);
      bit(e, &e->p.is_rep_g2[e->state], rep - 2u);
      if (rep == 3) {
        e->reps[3] = e->reps[2];
      }
      e->reps[2] = e->reps[1];
    }
    e->reps[1] = e->reps[0];
    e->reps[0] = dist;
  }
  enc_len(e, &e->p.rep_len, len, pos_state);
  e->state = e->state < 7 ? 8 : 11;
}

// ----------------------------------------------------------------- matches

static uint32_t hash3(const lzma_enc_t *e, uint32_t pos)
{
  uint32_t v = at(e, pos) | ((uint32_t)at(e, pos + 1u) << 8) | ((uint32_t)at(e, pos + 2u) << 16);
  return (v * 2654435761u) >> (32u - HASH_BITS);
}

// Put every position before @p upto in the chains (it needs 3 bytes).
static void hash_to(lzma_enc_t *e, uint32_t upto)
{
  if (upto + 2u > e->end) {
    upto = e->end >= 2u ? e->end - 2u : 0;
  }
  for (; e->hashed < upto; e->hashed++) {
    uint32_t h = hash3(e, e->hashed);
    uint32_t prev = e->head[h];
    uint32_t back = prev != 0 ? e->hashed + 1u - prev : 0;
    e->chain[e->hashed & (LZMA_ENC_DICT - 1u)] = (uint16_t)(back <= LZMA_ENC_DICT ? back : 0);
    e->head[h] = e->hashed + 1u;
  }
}

static uint32_t match_len(const lzma_enc_t *e, uint32_t pos, uint32_t from, uint32_t limit)
{
  uint32_t n = 0;
  while (n < limit && at(e, pos + n) == at(e, from + n)) {
    n++;
  }
  return n;
}

// The longest match at @p pos within the dictionary, as a distance less one.
static uint32_t find(lzma_enc_t *e, uint32_t pos, uint32_t limit, uint32_t *dist)
{
  uint32_t best = 0;
  if (limit < 3) {
    return 0;
  }
  hash_to(e, pos + 1u);
  uint32_t cand = pos;
  uint32_t back = e->chain[pos & (LZMA_ENC_DICT - 1u)];
  for (uint32_t depth = 0; depth < CHAIN_DEPTH && back != 0; depth++) {
    if (back > cand) {
      break;
    }
    cand -= back;
    uint32_t d = pos - cand;
    // One short of the dictionary's edge: the decoder's buffer is exactly it.
    if (d >= LZMA_ENC_DICT) {
      break;
    }
    if (at(e, cand + best) == at(e, pos + best)) {
      uint32_t n = match_len(e, pos, cand, limit);
      if (n > best) {
        best = n;
        *dist = d - 1u;
        if (n >= NICE_LEN || n == limit) {
          break;
        }
      }
    }
    back = e->chain[cand & (LZMA_ENC_DICT - 1u)];
  }
  return best;
}

static uint32_t rep_best(const lzma_enc_t *e, uint32_t pos, uint32_t limit, uint32_t *which)
{
  uint32_t best = 0;
  for (uint32_t r = 0; r < 4; r++) {
    uint32_t d = e->reps[r] + 1u;
    if (d > pos || d >= LZMA_ENC_DICT) {
      continue;
    }
    uint32_t n = match_len(e, pos, pos - d, limit);
    if (n > best) {
      best = n;
      *which = r;
    }
  }
  return best;
}

static bool change_pair(uint32_t small, uint32_t big)
{
  return (big >> 7) > small;
}

// Encode one symbol at e->pos and move past it; @p avail bytes are there.
static void step(lzma_enc_t *e, uint32_t avail)
{
  uint32_t limit = avail < MATCH_MAX ? avail : MATCH_MAX;
  uint32_t pos = e->pos;
  uint32_t rep = 0, dist = 0;
  uint32_t rep_len = rep_best(e, pos, limit, &rep);
  uint32_t len = find(e, pos, limit, &dist);
  uint32_t taken = 1;

  if (rep_len >= NICE_LEN || (rep_len >= MATCH_MIN && (rep_len + 1u >= len || (rep_len + 2u >= len && dist >= 512u)))) {
    enc_rep(e, rep, rep_len);
    taken = rep_len;
  } else if (len >= 3 && !(len == 3 && dist >= 0x4000u)) {
    // The lazy look: a better match one byte on makes this byte a literal.
    uint32_t next_dist = 0, next_rep = 0;
    bool lazy = false;
    if (len < NICE_LEN && avail > 1) {
      uint32_t next_limit = limit < avail - 1u ? limit : avail - 1u;
      uint32_t next = find(e, pos + 1u, next_limit, &next_dist);
      lazy = (next >= len && next_dist < dist) || (next == len + 1u && !change_pair(dist, next_dist)) ||
             next > len + 1u || (next + 1u >= len && len >= 3 && change_pair(next_dist, dist));
      if (!lazy && rep_best(e, pos + 1u, next_limit, &next_rep) + 1u >= len) {
        lazy = true;
      }
    }
    if (lazy) {
      enc_literal(e);
    } else {
      enc_match(e, dist, len);
      taken = len;
    }
  } else if (pos > e->reps[0] && at(e, pos) == at(e, pos - e->reps[0] - 1u) && e->state >= 7) {
    enc_rep(e, 0, 1);
  } else {
    enc_literal(e);
  }
  e->pos += taken;
}

// ---------------------------------------------------------------- stream

lzma_enc_t *lzma_enc_init(void *mem, lzma_enc_out_fn out, void *ctx)
{
  lzma_enc_t *e = mem;
  memset(e, 0, sizeof *e);
  prob_t *p = (prob_t *)&e->p;
  for (size_t i = 0; i < sizeof e->p / sizeof(prob_t); i++) {
    p[i] = PROB_INIT;
  }
  e->range = 0xFFFFFFFFu;
  e->cache_size = 1;
  e->out = out;
  e->ctx = ctx;
  return e;
}

size_t lzma_enc_room(const lzma_enc_t *e)
{
  return RING - LZMA_ENC_DICT - (e->end - e->pos);
}

static void encode_to(lzma_enc_t *e, uint32_t keep)
{
  while (!e->failed && e->end - e->pos > keep) {
    step(e, e->end - e->pos);
  }
}

bool lzma_enc_write(lzma_enc_t *e, const uint8_t *p, size_t n)
{
  if (n > lzma_enc_room(e)) {
    return false;
  }
  while (n != 0) {
    uint32_t off = e->end & RING_MASK;
    uint32_t take = RING - off < n ? RING - off : (uint32_t)n;
    memcpy(e->ring + off, p, take);
    e->end += take;
    p += take;
    n -= take;
  }
  encode_to(e, LOOK);
  return !e->failed;
}

bool lzma_enc_finish(lzma_enc_t *e)
{
  encode_to(e, 0);
  // The end mark: a match of the shortest length at the farthest distance.
  enc_match(e, 0xFFFFFFFFu, MATCH_MIN);
  for (int i = 0; i < 5; i++) {
    shift_low(e);
  }
  if (e->out_len != 0) {
    if (!e->failed && !e->out(e->ctx, e->out_buf, e->out_len)) {
      e->failed = true;
    }
    e->out_total += e->out_len;
    e->out_len = 0;
  }
  return !e->failed;
}
