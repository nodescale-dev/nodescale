// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Host unit test for net_wisun_cred_policy.h: the rules behind a secure
// Wi-SUN node's enrolment over USB (net_wisun_cred.c).
//
//   make -C ports/wisun/node/tests
//
// Table-driven: each row is one case or one boundary, named so a failure
// reads as a sentence. No stubs: the header has no dependencies.
#include <stdio.h>
#include <string.h>

#include "../net_wisun_cred_policy.h"  // by path: no -I, so no device header can shadow a system one

static int g_failed = 0;
static int g_ran = 0;

#define CHECK(cond, name)                                        \
  do {                                                           \
    g_ran++;                                                     \
    if (!(cond)) {                                               \
      g_failed++;                                                \
      printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (name));    \
    }                                                            \
  } while (0)

static const uint8_t k_eui[8] = { 0x00, 0x0b, 0x57, 0xff, 0xfe, 0x1a, 0x2b, 0xc3 };

// --- the EUI-64 as the certificate's CN ---------------------------------------

static void test_eui_hex(void)
{
  char out[17];
  wisun_cred_eui_hex(k_eui, out);
  CHECK(strcmp(out, "000b57fffe1a2bc3") == 0, "the EUI-64 is 16 lowercase hex digits");
  static const uint8_t ff[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
  wisun_cred_eui_hex(ff, out);
  CHECK(strcmp(out, "ffffffffffffffff") == 0, "every nibble maps, the top one included");
}

static void test_cn_is_eui(void)
{
  static const struct { const char *cn; bool want; const char *name; } rows[] = {
    { "000b57fffe1a2bc3",   true,  "the lowercase EUI-64 matches" },
    { "000B57FFFE1A2BC3",   true,  "the uppercase EUI-64 matches" },
    { "000b57FFFE1a2BC3",   true,  "mixed case matches" },
    { "000b57fffe1a2bc4",   false, "another node's EUI-64 does not" },
    { "100b57fffe1a2bc3",   false, "a difference in the first digit does not" },
    { "000b57fffe1a2bc",    false, "15 digits do not" },
    { "000b57fffe1a2bc30",  false, "17 digits do not" },
    { "00:0b:57:ff:fe:1a",  false, "a MAC with colons does not" },
    { "000b57fffe1a2bcg",   false, "a non-hex digit does not" },
    { "",                   false, "an empty CN does not" },
  };
  for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
    CHECK(wisun_cred_cn_is_eui(rows[i].cn, strlen(rows[i].cn), k_eui) == rows[i].want, rows[i].name);
  }
  CHECK(!wisun_cred_cn_is_eui(NULL, 16, k_eui), "no CN does not match");
  // A CN is a length-counted buffer: what follows the 16 digits is not read.
  CHECK(wisun_cred_cn_is_eui("000b57fffe1a2bc3XYZ", 16, k_eui), "only the CN's own 16 bytes are read");
}

static void test_cn_hex(void)
{
  char out[17];
  CHECK(wisun_cred_cn_hex("000B57FFFE1A2BC3", 16, out) && strcmp(out, "000b57fffe1a2bc3") == 0,
        "a hex CN is shown in lowercase");
  CHECK(!wisun_cred_cn_hex("test Wi-SUN node", 16, out), "a 16-character CN that is not hex is not shown");
  CHECK(!wisun_cred_cn_hex("abc", 3, out), "a short CN is not shown");
}

// --- staging in pieces ----------------------------------------------------------

static void test_stage(void)
{
  static const struct { size_t staged, offset, piece; long want; const char *name; } rows[] = {
    { 0,    0,    288,  288,  "the first piece at 0 stages" },
    { 288,  288,  288,  576,  "a piece that follows on exactly stages" },
    { 576,  288,  288,  -1,   "a piece at an earlier offset (a repeat) is refused" },
    { 576,  600,  10,   -1,   "a piece past the end (a gap) is refused" },
    { 576,  0,    100,  100,  "offset 0 starts again whatever was staged" },
    { 0,    0,    0,    -1,   "an empty piece is refused" },
    { 1000, 1000, 24,   1024, "a piece that ends at the capacity stages" },
    { 1000, 1000, 25,   -1,   "a piece that would pass the capacity is refused" },
    { 0,    0,    1025, -1,   "a first piece larger than the capacity is refused" },
    { 1024, 1024, 1,    -1,   "nothing stages once full" },
  };
  for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
    CHECK(wisun_cred_stage(rows[i].staged, rows[i].offset, rows[i].piece, WISUN_CRED_DER_MAX) == rows[i].want,
          rows[i].name);
  }
  CHECK(wisun_cred_stage(0, (size_t)-1, 2, WISUN_CRED_DER_MAX) == -1, "an offset near the top of size_t cannot wrap");
  // The largest piece: 384 base64 characters decode to 288 bytes, and four of
  // them stage a full 1024-byte DER with the last one short.
  long n = 0;
  for (size_t off = 0; off < WISUN_CRED_DER_MAX; off += 288) {
    size_t piece = WISUN_CRED_DER_MAX - off < 288 ? WISUN_CRED_DER_MAX - off : 288;
    n = wisun_cred_stage((size_t)n, off, piece, WISUN_CRED_DER_MAX);
  }
  CHECK(n == (long)WISUN_CRED_DER_MAX, "the largest pieces stage a whole 1024-byte DER");
  CHECK(WISUN_CRED_PUT_MAX_B64 / 4u * 3u == 288u, "a full piece is 288 bytes");
}

static void test_parse_offset(void)
{
  static const struct { const char *text; bool ok; size_t want; const char *name; } rows[] = {
    { "0",     true,  0,    "zero" },
    { "288",   true,  288,  "a decimal offset" },
    { "1024",  true,  1024, "the capacity itself" },
    { "1025",  false, 0,    "past the capacity" },
    { "",      false, 0,    "empty" },
    { "-1",    false, 0,    "a sign" },
    { "+1",    false, 0,    "a plus sign" },
    { " 1",    false, 0,    "a leading space" },
    { "0x10",  false, 0,    "hex" },
    { "12a",   false, 0,    "trailing letters" },
    { "99999999999999999999999", false, 0, "a number that would overflow" },
  };
  for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
    size_t got = 12345;
    bool ok = wisun_cred_parse_offset(rows[i].text, WISUN_CRED_DER_MAX, &got);
    CHECK(ok == rows[i].ok && (!ok || got == rows[i].want), rows[i].name);
  }
  size_t got = 0;
  CHECK(!wisun_cred_parse_offset(NULL, WISUN_CRED_DER_MAX, &got), "no text");
}

// --- NVM3 records -----------------------------------------------------------------

static void test_nv_pieces(void)
{
  CHECK(wisun_cred_nv_pieces(0, 254) == 0, "nothing takes no record");
  CHECK(wisun_cred_nv_pieces(1, 254) == 1, "one byte takes one record");
  CHECK(wisun_cred_nv_pieces(254, 254) == 1, "a full record is one");
  CHECK(wisun_cred_nv_pieces(255, 254) == 2, "one byte more takes a second");
  CHECK(wisun_cred_nv_pieces(WISUN_CRED_DER_MAX, 254) == 5, "the largest DER takes five records of 254");
  CHECK(wisun_cred_nv_pieces(10, 0) == 0, "a zero record size takes none rather than dividing by zero");
}

// --- what a change leaves -----------------------------------------------------------

static void test_pending(void)
{
  uint32_t p = wisun_cred_pending_after_change(0);
  CHECK(wisun_cred_install_clears(p), "a change makes the next install clear the cache");
  CHECK(!wisun_cred_install_clears(0), "with nothing pending an install clears nothing");
  CHECK(wisun_cred_install_clears(wisun_cred_pending_after_install(p, false)),
        "a clear the stack refused stays pending for the next install");
  CHECK(!wisun_cred_install_clears(wisun_cred_pending_after_install(p, true)),
        "a clear the stack took is done");
  CHECK(wisun_cred_pending_after_change(p) == p, "a second change before the install leaves one clear pending");
  CHECK((wisun_cred_pending_after_install(0x80000000UL | p, true) & 0x80000000UL) != 0,
        "an install leaves bits it does not own");
}

// --- the status line ------------------------------------------------------------------

static void test_status_line(void)
{
  char out[160];
  wisun_cred_status_t s = {
    .enrolled = false, .key = false, .subject = NULL, .eui = "000b57fffe1a2bc3",
    .staged_cert = 0, .staged_ca = 0, .stack_step = NULL, .stack_status = 0,
  };
  wisun_cred_status_line(out, sizeof out, &s);
  CHECK(strcmp(out, "cred: state=none key=no subject=- eui=000b57fffe1a2bc3 staged=0/0 stack=ok") == 0,
        "a node never enrolled");

  s.enrolled = true;
  s.key = true;
  s.subject = "000b57fffe1a2bc3";
  s.staged_cert = 576;
  s.staged_ca = 412;
  wisun_cred_status_line(out, sizeof out, &s);
  CHECK(strcmp(out, "cred: state=enrolled key=yes subject=000b57fffe1a2bc3 eui=000b57fffe1a2bc3 "
                    "staged=576/412 stack=ok") == 0,
        "an enrolled node with pieces staged");

  s.stack_step = "keyid";
  s.stack_status = 0x21;
  int n = wisun_cred_status_line(out, sizeof out, &s);
  CHECK(strcmp(out, "cred: state=enrolled key=yes subject=000b57fffe1a2bc3 eui=000b57fffe1a2bc3 "
                    "staged=576/412 stack=keyid:0x0021") == 0,
        "the stack call that refused, and its status");
  CHECK(n == (int)strlen(out), "the length returned is the line's");
  CHECK(strchr(out, '\n') == NULL && strchr(out, '\r') == NULL, "the status is one line");

  char small[20];
  wisun_cred_status_line(small, sizeof small, &s);
  CHECK(strlen(small) == sizeof small - 1, "a short buffer is filled and terminated, never overrun");
}

int main(void)
{
  test_eui_hex();
  test_cn_is_eui();
  test_cn_hex();
  test_stage();
  test_parse_offset();
  test_nv_pieces();
  test_pending();
  test_status_line();
  printf("%s: %d checks, %d failed\n", g_failed ? "FAIL" : "PASS", g_ran, g_failed);
  return g_failed ? 1 : 0;
}
