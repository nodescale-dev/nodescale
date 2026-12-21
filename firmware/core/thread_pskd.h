// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* thread_pskd — a Thread node's joining code (the PSKd).
 *
 * A commissioner admits a joiner that proves it holds the code the person
 * adding the node typed in. Thread's rules for it: 6 to 32 characters, each
 * a digit or an uppercase letter other than I, O, Q and Z (so it reads back
 * without confusion). The node makes its own once, from its random number
 * generator, and keeps it; the code is shown only where a person adds the
 * node, and never logged or sent anywhere but to the coprocessor.
 *
 * A pure header, every function a total function of its arguments, so the
 * host tests compile it as it is (tests/test_thread_pskd.c).
 */

#ifndef THREAD_PSKD_H
#define THREAD_PSKD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define THREAD_PSKD_MIN  6
#define THREAD_PSKD_MAX  32

/* The length a node's own code is made at: 8 characters of 32 symbols,
 * 40 bits. The joiner's key exchange (EC-JPAKE) lets no one test guesses
 * offline, and a commissioner admits one named node for a few minutes. */
#define THREAD_PSKD_LEN  8

/* The 32 symbols, so each random byte's low five bits pick one evenly. */
#define THREAD_PSKD_ALPHABET "0123456789ABCDEFGHJKLMNPRSTUVWXY"

static inline bool thread_pskd_char_ok(char c)
{
  if (c >= '0' && c <= '9') {
    return true;
  }
  return c >= 'A' && c <= 'Y' && c != 'I' && c != 'O' && c != 'Q';
}

/* True when @p s is a whole, valid joining code (NUL-terminated). */
static inline bool thread_pskd_valid(const char *s)
{
  if (s == NULL) {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; n++) {
    if (n >= THREAD_PSKD_MAX || !thread_pskd_char_ok(s[n])) {
      return false;
    }
  }
  return n >= THREAD_PSKD_MIN;
}

/* Write a THREAD_PSKD_LEN code into @p out (THREAD_PSKD_LEN + 1 bytes) from
 * THREAD_PSKD_LEN random bytes. */
static inline void thread_pskd_make(const uint8_t random[THREAD_PSKD_LEN], char out[THREAD_PSKD_LEN + 1])
{
  static const char alphabet[] = THREAD_PSKD_ALPHABET;
  for (size_t i = 0; i < THREAD_PSKD_LEN; i++) {
    out[i] = alphabet[random[i] & 0x1FU];
  }
  out[THREAD_PSKD_LEN] = '\0';
}

#endif
