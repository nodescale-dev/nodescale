// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// nodescale.nv's write budget (firmware/node/nv_budget.h): 8 KB at power-on, 900 B
// an hour after; an application writing flat out is held to it, a large one
// at its busiest never meets it, and a reset neither refills nor empties it.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "nv_budget.h"

static int s_checks;
#define CHECK(c) do { assert(c); s_checks++; } while (0)

#define MIN_MS 60000ull
#define HOUR_MS 3600000ull

// Writes of @p cost every @p every_ms from @p from_ms for @p for_ms: the bytes
// taken, and the first refusal's time in @p first (0 for none).
static uint64_t write_on(nv_budget_t *b, uint64_t from_ms, uint64_t for_ms, uint64_t every_ms, uint32_t cost,
                         uint64_t *first)
{
  uint64_t taken = 0;
  *first = 0;
  for (uint64_t t = from_ms; t < from_ms + for_ms; t += every_ms) {
    if (nv_budget_take(b, t, cost)) {
      taken += cost;
    } else if (*first == 0) {
      *first = t;
    }
  }
  return taken;
}

static void power_on_and_resets(void)
{
  nv_budget_t b;
  memset(&b, 0xA5, sizeof b);   // RAM at power-on
  CHECK(!nv_budget_boot(&b, 0) && b.level == NV_BUDGET_FULL && b.refused == 0);

  // Spent down to 100 B, an hour of nothing, then a reset: it keeps what it
  // had when last reckoned, with no credit for the hour.
  uint64_t first;
  write_on(&b, 0, 1000, 1, 1, &first);
  CHECK(nv_budget_take(&b, 1000, (uint32_t)(b.level / NV_BUDGET_UNIT) - 100u));
  uint64_t left = b.level;
  CHECK(!nv_budget_take(&b, 1000, 1000) && b.refused == 1 && b.level == left);
  CHECK(nv_budget_boot(&b, 5) && b.level == left && b.refused == 1 && b.at_ms == 5);

  // A crash loop: a reset every 2 s, each boot writing what it can. It gets
  // the refill of its uptime alone, an hour's over 1,800 boots.
  uint64_t taken = 0;
  for (uint64_t boot = 0; boot < 1800; boot++) {
    nv_budget_boot(&b, 0);
    for (uint64_t t = 0; t < 2000; t += 100) {
      if (nv_budget_take(&b, t, 12)) {
        taken += 12;
      }
    }
  }
  CHECK(taken <= 100 + NV_BUDGET_PER_HOUR);
  printf("test_nv_budget: a reset keeps the bucket; 1,800 resets in a crash loop take %llu B\n",
         (unsigned long long)taken);

  // A bucket the reset damaged, or a level out of range, starts full.
  b.level ^= 1;
  CHECK(!nv_budget_boot(&b, 0) && b.level == NV_BUDGET_FULL && b.refused == 0);
  b.level = NV_BUDGET_FULL + 1;
  b.check = nv_budget_fold(&b);
  CHECK(!nv_budget_boot(&b, 0) && b.level == NV_BUDGET_FULL);
}

static void flat_out(void)
{
  // A 254-byte record every 100 ms for a day: the burst, then 900 B an hour.
  nv_budget_t b = {0};
  nv_budget_boot(&b, 0);
  uint32_t cost = nv_budget_put_cost(254);
  CHECK(cost == 264);
  uint64_t first;
  uint64_t day = write_on(&b, 0, 24 * HOUR_MS, 100, cost, &first);
  uint64_t most = NV_BUDGET_BURST + 24ull * NV_BUDGET_PER_HOUR;
  CHECK(day <= most && day > most - cost);
  CHECK(first > 3000 && first < 3300);   // the burst: 31 records, 3.1 s
  CHECK(b.refused == 24 * 36000 - day / cost);
  printf("test_nv_budget: flat out for a day: %llu B taken of %llu allowed; %lu refused\n",
         (unsigned long long)day, (unsigned long long)most, (unsigned long)b.refused);

  // Twenty years at that rate, at a store kept full (an erase frees about
  // 3.3 KB): under 10,000 erases of each of the five pages.
  uint64_t life = NV_BUDGET_BURST + 20ull * 365 * 24 * NV_BUDGET_PER_HOUR;
  CHECK(life / 3300u / 5u < 10000u);
  printf("test_nv_budget: twenty years held to it at a full store: %llu erases a page of 10,000\n",
         (unsigned long long)(life / 3300u / 5u));
}

static void a_large_application(void)
{
  // A fresh unit's records at start-up (six records of 12 to 44 B), then its
  // busiest hour for a week: a 32 B record, four short-lived records written
  // and deleted, and two more of 12 and 44 B.
  nv_budget_t b = {0};
  nv_budget_boot(&b, 0);
  const uint32_t start[] = {12, 32, 44, 12, 16, 12};
  uint32_t burst = 0;
  for (size_t i = 0; i < sizeof start / sizeof start[0]; i++) {
    CHECK(nv_budget_take(&b, 0, start[i]));
    burst += start[i];
  }
  uint32_t hour = 0;
  for (uint64_t h = 0; h < 24 * 7; h++) {
    uint64_t t = h * HOUR_MS;
    hour = 0;
    CHECK(nv_budget_take(&b, t + 1, 32)); hour += 32;
    for (int s = 0; s < 4; s++) {
      CHECK(nv_budget_take(&b, t + s * 15 * MIN_MS + 2, 16)); hour += 16;
      CHECK(nv_budget_take(&b, t + s * 15 * MIN_MS + 5 * MIN_MS, NV_BUDGET_DELETE)); hour += 8;
    }
    CHECK(nv_budget_take(&b, t + 40 * MIN_MS, 12)); hour += 12;
    CHECK(nv_budget_take(&b, t + 50 * MIN_MS, 44)); hour += 44;
  }
  CHECK(b.refused == 0 && hour * 4u <= NV_BUDGET_PER_HOUR && burst < NV_BUDGET_BURST);
  printf("test_nv_budget: a large application's start-up %lu B and busiest hour %lu B for a week: none refused\n",
         (unsigned long)burst, (unsigned long)hour);

  // A misconfigured application that writes a record and deletes it every
  // minute, 1,440 B an hour. The burst carries it about 15 hours.
  uint64_t first = 0;
  nv_budget_boot(&b, 0);
  b.level = NV_BUDGET_FULL;
  b.check = nv_budget_fold(&b);
  uint64_t t0 = 24 * 7 * HOUR_MS;
  for (uint64_t t = t0; t < t0 + 48 * HOUR_MS; t += MIN_MS) {
    if (!nv_budget_take(&b, t, 16) && first == 0) {
      first = t;
    }
    (void)nv_budget_take(&b, t + 30000, NV_BUDGET_DELETE);
  }
  CHECK(first > t0 + 14 * HOUR_MS && first < t0 + 17 * HOUR_MS);
  printf("test_nv_budget: a record flapping every minute meets the budget after %llu hours\n",
         (unsigned long long)((first - t0) / HOUR_MS));
}

static void given_back(void)
{
  nv_budget_t b = {0};
  nv_budget_boot(&b, 0);
  CHECK(nv_budget_take(&b, 0, 264));
  nv_budget_give(&b, 264);
  CHECK(b.level == NV_BUDGET_FULL);
  nv_budget_give(&b, 264);   // never past full
  CHECK(b.level == NV_BUDGET_FULL && nv_budget_boot(&b, 0));
}

int main(void)
{
  power_on_and_resets();
  flat_out();
  a_large_application();
  given_back();
  printf("test_nv_budget: %d checks passed\n", s_checks);
  return 0;
}
