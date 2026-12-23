// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* nv_budget: how fast an application may write nodescale.nv.
 *
 * NVM3's five pages take about 10,000 erases each. An application writing
 * flat out would wear them out in hours, so put() and delete() spend from one
 * bucket for the node, shared by every pack's application, counted in the
 * flash bytes NVM3 writes (a record's data rounded to words, plus its 8-byte
 * header; a delete's 8), which refills at 900 B an hour up to 8 KB. At a
 * store kept full an erase frees about 3.3 KB, so a node held to it does
 * under 6.6 erases a day: 50,000 erases of the five pages last 20.9 years.
 * A large application at its busiest writes about 184 B an hour (4.9 times
 * under), and a fresh unit's first writes about 128 B. An empty bucket
 * refuses the write (EIO, as a full store does), the refusal spends nothing,
 * and a write NVM3 itself refuses is given back.
 *
 * The bucket lives in RAM a reset keeps (.noinit, as the log ring), so a
 * crash loop or `app restart` cannot refill it: a reset keeps what was left,
 * with no credit for the time across it. Power-on finds no valid bucket and
 * starts it full. The core's own records are not counted.
 *
 * Policy only, so the host tests check it (core/tests/test_nv_budget.c).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NV_BUDGET_PER_HOUR 900u    // bytes refilled an hour
#define NV_BUDGET_BURST    8192u   // bytes the bucket holds
#define NV_BUDGET_HOUR_MS  3600000u
#define NV_BUDGET_DELETE   8u      // a delete's cost: NVM3 writes a header

// The bucket's level in byte-milliseconds: a byte is NV_BUDGET_HOUR_MS of
// them, and an hour adds NV_BUDGET_PER_HOUR bytes, so a millisecond adds
// NV_BUDGET_PER_HOUR of them, with no rounding.
#define NV_BUDGET_UNIT ((uint64_t)NV_BUDGET_HOUR_MS)
#define NV_BUDGET_FULL ((uint64_t)NV_BUDGET_BURST * NV_BUDGET_UNIT)
#define NV_BUDGET_MAGIC 0x4E564254u   // "NVBT"

typedef struct {
  uint32_t magic;
  uint32_t refused;   // writes refused for the budget since power-on (app.nvBudgetRefused)
  uint64_t level;     // byte-milliseconds left
  uint64_t at_ms;     // the uptime the level was reckoned at
  uint32_t check;     // ~ of the fields above, folded: a kept bucket is valid
} nv_budget_t;

/** A put of @p len bytes: what NVM3 writes for it. */
static inline uint32_t nv_budget_put_cost(size_t len)
{
  return (uint32_t)(((len + 3u) & ~(size_t)3u) + 8u);
}

static inline uint32_t nv_budget_fold(const nv_budget_t *b)
{
  return ~(b->magic ^ b->refused ^ (uint32_t)b->level ^ (uint32_t)(b->level >> 32));
}

/** At boot, at @p now_ms: the bucket a reset kept, with no credit for the
 *  time across it, or a full one at power-on (none valid). True when kept. */
static inline bool nv_budget_boot(nv_budget_t *b, uint64_t now_ms)
{
  bool kept = b->magic == NV_BUDGET_MAGIC && b->check == nv_budget_fold(b) && b->level <= NV_BUDGET_FULL;
  if (!kept) {
    b->magic = NV_BUDGET_MAGIC;
    b->refused = 0;
    b->level = NV_BUDGET_FULL;
  }
  b->at_ms = now_ms;
  b->check = nv_budget_fold(b);
  return kept;
}

/** A write costing @p cost bytes at @p now_ms: taken from the bucket, or
 *  refused (counted, nothing taken) when it holds less. */
static inline bool nv_budget_take(nv_budget_t *b, uint64_t now_ms, uint32_t cost)
{
  uint64_t ms = now_ms - b->at_ms;
  uint64_t room = NV_BUDGET_FULL - b->level;
  b->level += ms >= room / NV_BUDGET_PER_HOUR ? room : ms * NV_BUDGET_PER_HOUR;
  b->at_ms = now_ms;
  uint64_t want = (uint64_t)cost * NV_BUDGET_UNIT;
  bool ok = b->level >= want;
  if (ok) {
    b->level -= want;
  } else if (b->refused != UINT32_MAX) {
    b->refused++;
  }
  b->check = nv_budget_fold(b);
  return ok;
}

/** A write taken that NVM3 did not make: its cost goes back. */
static inline void nv_budget_give(nv_budget_t *b, uint32_t cost)
{
  uint64_t back = (uint64_t)cost * NV_BUDGET_UNIT;
  b->level = NV_BUDGET_FULL - b->level < back ? NV_BUDGET_FULL : b->level + back;
  b->check = nv_budget_fold(b);
}
