// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The pure rules behind a secure Wi-SUN node's enrolment (net_wisun_cred.c):
 * how its certificate names it, how the certificate and the site CA arrive in
 * pieces over USB, how they are kept in NVM3's small records, what a change
 * leaves for the next install, and the `cred` status line.
 *
 * Nothing here touches the SDK, the RTOS or any state: every function is a
 * total function of its arguments, so tests/test_net_wisun_cred_policy.c
 * compiles this header on the host with no stubs.
 */

#ifndef NET_WISUN_CRED_POLICY_H
#define NET_WISUN_CRED_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// The largest certificate, and the largest site CA, a node takes (DER bytes).
#define WISUN_CRED_DER_MAX      1024u
// The most base64 characters one `cred put` piece carries (288 bytes).
#define WISUN_CRED_PUT_MAX_B64  384u

// ---------------------------------------------------------------------------
// The node's certificate names the node: its subject CN is the node's EUI-64
// as 16 hex digits. The node writes it in lowercase in its request, and takes
// a certificate whose CN matches in either case.
// ---------------------------------------------------------------------------
static inline void wisun_cred_eui_hex(const uint8_t eui[8], char out[17])
{
  static const char hex[] = "0123456789abcdef";
  for (int i = 0; i < 8; i++) {
    out[2 * i] = hex[eui[i] >> 4];
    out[2 * i + 1] = hex[eui[i] & 0x0F];
  }
  out[16] = '\0';
}

// A CN of exactly 16 hex digits, in lowercase into @p out; false for any other CN.
static inline bool wisun_cred_cn_hex(const char *cn, size_t cn_len, char out[17])
{
  if (cn == NULL || cn_len != 16) {
    return false;
  }
  for (size_t i = 0; i < 16; i++) {
    char c = cn[i];
    if (c >= 'A' && c <= 'F') {
      c = (char)(c - 'A' + 'a');
    }
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
    out[i] = c;
  }
  out[16] = '\0';
  return true;
}

static inline bool wisun_cred_cn_is_eui(const char *cn, size_t cn_len, const uint8_t eui[8])
{
  char got[17], want[17];
  if (!wisun_cred_cn_hex(cn, cn_len, got)) {
    return false;
  }
  wisun_cred_eui_hex(eui, want);
  for (size_t i = 0; i < 16; i++) {
    if (got[i] != want[i]) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Staging in pieces (`cred put cert|ca <offset> <base64>`). A piece counts only
// at the offset already staged, so pieces follow on exactly; offset 0 starts
// the buffer again. Returns the new staged length, or -1 when the piece is
// empty, out of order, or would pass @p capacity.
// ---------------------------------------------------------------------------
static inline long wisun_cred_stage(size_t staged, size_t offset, size_t piece_len, size_t capacity)
{
  if (offset != 0 && offset != staged) {
    return -1;
  }
  if (piece_len == 0 || piece_len > capacity || offset > capacity - piece_len) {
    return -1;
  }
  return (long)(offset + piece_len);
}

// A decimal offset: digits only (no sign, no space), at most @p max. False for
// anything else, so a typo is never read as 0 and restarts nothing.
static inline bool wisun_cred_parse_offset(const char *text, size_t max, size_t *out)
{
  size_t v = 0;
  if (text == NULL || *text == '\0') {
    return false;
  }
  for (const char *p = text; *p != '\0'; p++) {
    if (*p < '0' || *p > '9') {
      return false;
    }
    v = v * 10u + (size_t)(*p - '0');
    if (v > max) {
      return false;
    }
  }
  *out = v;
  return true;
}

// ---------------------------------------------------------------------------
// Keeping a DER in NVM3, whose records hold at most @p piece bytes each: the
// DER goes in consecutive records, every one full but the last. A reader
// stops after a short record, or at the first missing one.
// ---------------------------------------------------------------------------
static inline size_t wisun_cred_nv_pieces(size_t len, size_t piece)
{
  return piece == 0 ? 0 : (len + piece - 1u) / piece;
}

// ---------------------------------------------------------------------------
// Work a credential change (`cred apply`, `cred wipe`) leaves for the next
// install, kept in NVM3 so a reset between the change and the rejoin does not
// lose it.
//   CLEAR: clear the stack's credential cache before installing, or the node
//     rejoins on the keys of its last authentication and never presents the
//     new certificate.
// ---------------------------------------------------------------------------
#define WISUN_CRED_PENDING_CLEAR 0x00000001UL

static inline uint32_t wisun_cred_pending_after_change(uint32_t pending)
{
  return pending | WISUN_CRED_PENDING_CLEAR;
}

static inline bool wisun_cred_install_clears(uint32_t pending)
{
  return (pending & WISUN_CRED_PENDING_CLEAR) != 0u;
}

// After an install: the clear is done only when the stack took it.
static inline uint32_t wisun_cred_pending_after_install(uint32_t pending, bool cleared)
{
  return cleared ? (pending & ~WISUN_CRED_PENDING_CLEAR) : pending;
}

// ---------------------------------------------------------------------------
// The `cred` status line, which a gateway's enrolment tool reads:
//   cred: state=none|enrolled key=yes|no subject=<16 hex|-> eui=<16 hex>
//         staged=<cert bytes>/<ca bytes> stack=ok|<step>:0x<hex>
// on one line, the fields space-separated.
// ---------------------------------------------------------------------------
typedef struct {
  bool enrolled;            // a complete credential that checks against this node
  bool key;                 // a device key the stack would take
  const char *subject;      // the stored certificate's CN as 16 lowercase hex digits, or NULL
  const char *eui;          // this node's EUI-64, 16 lowercase hex digits
  size_t staged_cert;       // bytes `cred put` has staged
  size_t staged_ca;
  const char *stack_step;   // the stack call that last refused the credential, or NULL
  uint32_t stack_status;    // and its status
} wisun_cred_status_t;

static inline int wisun_cred_status_line(char *out, size_t cap, const wisun_cred_status_t *s)
{
  int n = snprintf(out, cap, "cred: state=%s key=%s subject=%s eui=%s staged=%u/%u stack=",
                   s->enrolled ? "enrolled" : "none", s->key ? "yes" : "no",
                   s->subject != NULL ? s->subject : "-", s->eui,
                   (unsigned)s->staged_cert, (unsigned)s->staged_ca);
  if (n < 0 || (size_t)n >= cap) {
    return n;
  }
  int m = s->stack_step == NULL
          ? snprintf(out + n, cap - (size_t)n, "ok")
          : snprintf(out + n, cap - (size_t)n, "%s:0x%04lx", s->stack_step, (unsigned long)s->stack_status);
  return m < 0 ? m : n + m;
}

#endif /* NET_WISUN_CRED_POLICY_H */
