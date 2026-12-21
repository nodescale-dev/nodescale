// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The Thread joining code (core/thread_pskd.h): which codes are valid by
// Thread's rules (length, digits and uppercase letters but I, O, Q and Z),
// and that a made code is always valid and uses all 32 symbols evenly.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "thread_pskd.h"

static int s_checks;
#define CHECK(c) do { assert(c); s_checks++; } while (0)

static void chars(void)
{
  int ok = 0;
  for (int c = 1; c < 256; c++) {
    ok += thread_pskd_char_ok((char)c) ? 1 : 0;
  }
  CHECK(ok == 32);
  CHECK(strlen(THREAD_PSKD_ALPHABET) == 32);
  for (const char *p = THREAD_PSKD_ALPHABET; *p != '\0'; p++) {
    CHECK(thread_pskd_char_ok(*p));
  }
  const char *bad = "IOQZaz-_ ./:@[`{\x7f\x80\xff";
  for (const char *p = bad; *p != '\0'; p++) {
    CHECK(!thread_pskd_char_ok(*p));
  }
}

static void valid(void)
{
  CHECK(thread_pskd_valid("J01NME"));                             // 6, the least
  CHECK(thread_pskd_valid("0123456789ABCDEFGHJKLMNPRSTUVWXY"));   // 32, the most
  CHECK(!thread_pskd_valid("J01NM"));                             // 5
  CHECK(!thread_pskd_valid("0123456789ABCDEFGHJKLMNPRSTUVWXY0")); // 33
  CHECK(!thread_pskd_valid(""));
  CHECK(!thread_pskd_valid(NULL));
  CHECK(!thread_pskd_valid("j01nme"));                            // lowercase
  CHECK(!thread_pskd_valid("J01NMI"));                            // I
  CHECK(!thread_pskd_valid("J01NMO"));
  CHECK(!thread_pskd_valid("J01NMQ"));
  CHECK(!thread_pskd_valid("J01NMZ"));
  CHECK(!thread_pskd_valid("J01 NME"));
  CHECK(!thread_pskd_valid("J01NME\xd9\xa1"));                     // a non-ASCII digit
}

static void made(void)
{
  int seen[32] = { 0 };
  uint8_t random[THREAD_PSKD_LEN];
  char out[THREAD_PSKD_LEN + 1];
  for (int b = 0; b < 256; b++) {
    for (int i = 0; i < THREAD_PSKD_LEN; i++) {
      random[i] = (uint8_t)(b + 37 * i);   // a different byte at each position
    }
    memset(out, 'x', sizeof out);
    thread_pskd_make(random, out);
    CHECK(strlen(out) == THREAD_PSKD_LEN);
    CHECK(thread_pskd_valid(out));
    seen[b & 0x1F]++;
    for (int i = 0; i < THREAD_PSKD_LEN; i++) {
      CHECK(out[i] == THREAD_PSKD_ALPHABET[random[i] & 0x1F]);
    }
  }
  for (int i = 0; i < 32; i++) {
    CHECK(seen[i] == 8);   // each symbol from exactly 8 of the 256 byte values
  }
  CHECK(THREAD_PSKD_LEN >= THREAD_PSKD_MIN && THREAD_PSKD_LEN <= THREAD_PSKD_MAX);
}

int main(void)
{
  chars();
  valid();
  made();
  printf("test_thread_pskd: %d checks passed\n", s_checks);
  return 0;
}
