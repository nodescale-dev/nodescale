// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A secure Wi-SUN node's credential and its `cred` command (net_wisun_cred.h).
 *
 * What is kept, and where:
 *   - the key: a persistent P-256 key pair in PSA (WISUN_CRED_KEY_ID), made by
 *     `cred csr` and never exported;
 *   - the certificate and the site CA, DER, in NVM3 (nv_keys.h's
 *     NV_KEY_WISUN_CERT and NV_KEY_WISUN_CA, each in up to
 *     NV_KEY_WISUN_CRED_PIECES records), and the work a change leaves for the
 *     next install (NV_KEY_WISUN_CRED_PENDING).
 * `nv reset` erases all of NVM3, the key's storage included, so it removes the
 * credential, and the node must be enrolled again.
 *
 * The stack takes certificates as PEM, so each install writes the DER out as
 * PEM; it copies them, so the PEM lives only for the install.
 *
 * ### On the reference implementation
 *
 * The Wi-SUN stack (sl_wisun_set_device_private_key_id) takes only a P-256 key
 * pair that may sign hashes for ECDSA with SHA-256 exactly: a key made for
 * ECDSA over any hash is refused. PSA keeps a persistent key as an NVM3 object.
 */

#include "net_wisun_cred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/oid.h"
#include "mbedtls/pem.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#include "psa/crypto.h"

#include "app_log.h"
#include "cli.h"
#include "core_port.h"
#include "em_device.h"
#include "log_ring.h"
#include "net_wisun_cred_policy.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "nvm3_default_config.h"
#include "sl_wisun_api.h"

// The device key's PSA id: in the user range, clear of the SDK's own ranges
// (its sli_psa_crypto.h).
#define WISUN_CRED_KEY_ID      ((psa_key_id_t)0x00100001UL)
#define WISUN_CRED_KEY_ALG     PSA_ALG_ECDSA(PSA_ALG_SHA_256)
// Where the key is kept. A part with Secure Vault High keeps it wrapped by its
// secure engine's device-unique key, so its NVM3 object never holds the key in
// the clear; any other part keeps it as a plain NVM3 object (Security.md).
#if defined(_SILICON_LABS_SECURITY_FEATURE) \
    && (_SILICON_LABS_SECURITY_FEATURE == _SILICON_LABS_SECURITY_FEATURE_VAULT)
#include "sl_psa_values.h"
#define WISUN_CRED_KEY_LOCATION SL_PSA_KEY_LOCATION_WRAPPED
#else
#define WISUN_CRED_KEY_LOCATION PSA_KEY_LOCATION_LOCAL_STORAGE
#endif
#define WISUN_CRED_KEY_LIFETIME \
  PSA_KEY_LIFETIME_FROM_PERSISTENCE_AND_LOCATION(PSA_KEY_PERSISTENCE_DEFAULT, WISUN_CRED_KEY_LOCATION)
// A DER of WISUN_CRED_DER_MAX bytes as PEM: 64 base64 characters a line, the
// armour lines and the NUL.
#define WISUN_CRED_PEM_MAX     1460u
// The reply leaves before the disconnect.
#define WISUN_CRED_REJOIN_MS   2000u
// A stack that refused the install (its cache clear or the credential) is
// asked again this often, by the same disconnect, install and join.
#define WISUN_CRED_RETRY_MS    60000u
// One NVM3 record's most bytes.
#define WISUN_CRED_NV_PIECE    NVM3_DEFAULT_MAX_OBJECT_SIZE

_Static_assert(WISUN_CRED_NV_PIECE * NV_KEY_WISUN_CRED_PIECES >= WISUN_CRED_DER_MAX,
               "a DER fits in its NVM3 records");
_Static_assert(NV_KEY_WISUN_CERT + NV_KEY_WISUN_CRED_PIECES <= NV_KEY_WISUN_CA,
               "the certificate's records stop short of the CA's");
// Base64, a newline every 64 characters (48 bytes), the two armour lines and the NUL.
_Static_assert(4u * ((WISUN_CRED_DER_MAX + 2u) / 3u) + (WISUN_CRED_DER_MAX / 48u + 1u) + 28u + 26u + 1u
               <= WISUN_CRED_PEM_MAX, "the PEM of the largest DER fits");

// The stored credential (DER), read by refresh().
static uint8_t s_cert[WISUN_CRED_DER_MAX];
static size_t s_cert_len;
static uint8_t s_ca[WISUN_CRED_DER_MAX];
static size_t s_ca_len;
static uint32_t s_pending;
// Whether it is complete and checks against this node, why not, and its CN.
static bool s_enrolled;
static const char *s_why = "not read yet";
static char s_subject[17];
static bool s_have_subject;

// Staged by `cred put`, RAM only.
static uint8_t s_stage_cert[WISUN_CRED_DER_MAX];
static size_t s_stage_cert_len;
static uint8_t s_stage_ca[WISUN_CRED_DER_MAX];
static size_t s_stage_ca_len;

// The stack call that last refused the credential, and its status, for `cred`.
static const char *s_stack_step;
static sl_status_t s_stack_status;
// The node has said, this boot, that it needs enrolling.
static bool s_told;
// The node has said, since the last change, that the stack refused the install.
static bool s_refusal_told;

// ------------------------------------------------------------------ the key

// The stack checks type, size, algorithm and usage; the location is this
// node's own rule, so a part that can wrap the key never uses a plain one.
static bool key_attr_usable(const psa_key_attributes_t *attr)
{
  return psa_get_key_lifetime(attr) == WISUN_CRED_KEY_LIFETIME
         && psa_get_key_type(attr) == PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1)
         && psa_get_key_bits(attr) == 256
         && psa_get_key_algorithm(attr) == WISUN_CRED_KEY_ALG
         && (psa_get_key_usage_flags(attr) & PSA_KEY_USAGE_SIGN_HASH) != 0;
}

// Whether a key is stored under the credential's id, and whether the stack
// would take it.
static bool key_stored(bool *usable)
{
  (void)psa_crypto_init();
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_status_t st = psa_get_key_attributes(WISUN_CRED_KEY_ID, &attr);
  if (usable != NULL) {
    *usable = st == PSA_SUCCESS && key_attr_usable(&attr);
  }
  psa_reset_key_attributes(&attr);
  return st == PSA_SUCCESS;
}

// A key the stack would refuse, or kept in the other form, counts as none:
// `cred csr` makes it again.
static bool key_present(void)
{
  bool usable = false;
  return key_stored(&usable) && usable;
}

// Destroys the key. True only when PSA says there is none: a store that could
// not be read is not one without a key.
static bool key_destroy(void)
{
  (void)psa_crypto_init();
  psa_status_t st = psa_destroy_key(WISUN_CRED_KEY_ID);
  return (st == PSA_SUCCESS || st == PSA_ERROR_INVALID_HANDLE) && !key_stored(NULL);
}

// The node's public key, as the 65-byte uncompressed point.
static bool own_public_point(uint8_t out[65])
{
  size_t len = 0;
  return psa_export_public_key(WISUN_CRED_KEY_ID, out, 65, &len) == PSA_SUCCESS && len == 65;
}

static bool own_eui(uint8_t eui[8])
{
  sl_wisun_mac_address_t mac;
  if (sl_wisun_get_mac_address(&mac) != SL_STATUS_OK) {
    return false;
  }
  memcpy(eui, mac.address, 8);
  return true;
}

static int rng(void *ctx, unsigned char *out, size_t len)
{
  (void)ctx;
  return psa_generate_random(out, len) == PSA_SUCCESS ? 0 : -1;
}

// ------------------------------------------------------------ certificates

// The certificate's subject CN, or NULL.
static const mbedtls_x509_buf *subject_cn(const mbedtls_x509_crt *crt)
{
  for (const mbedtls_x509_name *n = &crt->subject; n != NULL; n = n->next) {
    if (MBEDTLS_OID_CMP(MBEDTLS_OID_AT_CN, &n->oid) == 0) {
      return &n->val;
    }
  }
  return NULL;
}

// The certificate's public key, as the 65-byte uncompressed point: the tail of
// its SubjectPublicKeyInfo, which mbedtls writes at the end of the buffer.
static bool cert_public_point(mbedtls_x509_crt *crt, uint8_t out[65])
{
  uint8_t spki[128];
  if (mbedtls_pk_get_type(&crt->pk) != MBEDTLS_PK_ECKEY) {
    return false;
  }
  int n = mbedtls_pk_write_pubkey_der(&crt->pk, spki, sizeof spki);
  if (n < 65) {
    return false;
  }
  memcpy(out, spki + sizeof spki - 65, 65);
  return true;
}

// Checks a certificate and a site CA against this node: the CA parses and is
// a CA, the certificate parses, its CN is this node's EUI-64, its public key is
// this node's key, and the CA signed it. NULL when it holds, or why not.
static const char *check_credential(const uint8_t *cert, size_t cert_len, const uint8_t *ca, size_t ca_len)
{
  const char *why = NULL;
  mbedtls_x509_crt crt, cacrt;
  uint8_t eui[8], mine[65], theirs[65];
  uint32_t flags = 0;

  mbedtls_x509_crt_init(&crt);
  mbedtls_x509_crt_init(&cacrt);
  if (mbedtls_x509_crt_parse_der(&cacrt, ca, ca_len) != 0 || !cacrt.MBEDTLS_PRIVATE(ca_istrue)) {
    why = "the site CA does not parse as a CA";
  } else if (mbedtls_x509_crt_parse_der(&crt, cert, cert_len) != 0) {
    why = "the certificate does not parse";
  } else if (!own_eui(eui)) {
    why = "this node's EUI-64 is unreadable";
  } else {
    const mbedtls_x509_buf *cn = subject_cn(&crt);
    if (cn == NULL || !wisun_cred_cn_is_eui((const char *)cn->p, cn->len, eui)) {
      why = "the certificate's CN is not this node's EUI-64";
    } else if (!own_public_point(mine) || !cert_public_point(&crt, theirs) || memcmp(mine, theirs, 65) != 0) {
      why = "the certificate is not for this node's key";
    } else if (mbedtls_x509_crt_verify(&crt, &cacrt, NULL, NULL, &flags, NULL, NULL) != 0) {
      why = "the certificate is not signed by the site CA";
    }
  }
  mbedtls_x509_crt_free(&crt);
  mbedtls_x509_crt_free(&cacrt);
  return why;
}

// The stored certificate's CN, when it is 16 hex digits.
static bool stored_subject(char out[17])
{
  bool ok = false;
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  if (s_cert_len > 0 && mbedtls_x509_crt_parse_der(&crt, s_cert, s_cert_len) == 0) {
    const mbedtls_x509_buf *cn = subject_cn(&crt);
    ok = cn != NULL && wisun_cred_cn_hex((const char *)cn->p, cn->len, out);
  }
  mbedtls_x509_crt_free(&crt);
  return ok;
}

// --------------------------------------------------------------------- NVM3

// A DER kept in consecutive records from @p first: every one full but the last.
static size_t nv_read_der(uint32_t first, uint8_t *buf, size_t cap)
{
  size_t total = 0;
  for (uint32_t i = 0; i < NV_KEY_WISUN_CRED_PIECES; i++) {
    uint32_t type = 0;
    size_t len = 0;
    if (nvm3_getObjectInfo(nvm3_defaultHandle, first + i, &type, &len) != ECODE_NVM3_OK || len == 0) {
      break;
    }
    if (len > WISUN_CRED_NV_PIECE || total + len > cap
        || nvm3_readData(nvm3_defaultHandle, first + i, buf + total, len) != ECODE_NVM3_OK) {
      return 0;
    }
    total += len;
    if (len < WISUN_CRED_NV_PIECE) {
      break;
    }
  }
  return total;
}

// Deletes a DER's records, its first one first: with that gone, there is none.
static bool nv_delete_der(uint32_t first)
{
  bool ok = true;
  for (uint32_t i = 0; i < NV_KEY_WISUN_CRED_PIECES; i++) {
    Ecode_t ec = nvm3_deleteObject(nvm3_defaultHandle, first + i);
    ok = ok && (ec == ECODE_NVM3_OK || ec == ECODE_NVM3_ERR_KEY_NOT_FOUND);
  }
  return ok;
}

// Writes a DER to the records from @p first, which hold none: a reset part-way
// leaves its start alone, which does not parse.
static bool nv_write_der(uint32_t first, const uint8_t *der, size_t len)
{
  size_t pieces = wisun_cred_nv_pieces(len, WISUN_CRED_NV_PIECE);
  for (size_t i = 0; i < pieces; i++) {
    size_t off = i * WISUN_CRED_NV_PIECE;
    size_t n = len - off < WISUN_CRED_NV_PIECE ? len - off : WISUN_CRED_NV_PIECE;
    if (nvm3_writeData(nvm3_defaultHandle, first + (uint32_t)i, der + off, n) != ECODE_NVM3_OK) {
      return false;
    }
  }
  return true;
}

// False, with s_pending as it was, when NVM3 did not take it.
static bool pending_store(uint32_t pending)
{
  if (pending == s_pending) {
    return true;
  }
  Ecode_t ec = pending == 0u
               ? nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_WISUN_CRED_PENDING)
               : nvm3_writeData(nvm3_defaultHandle, NV_KEY_WISUN_CRED_PENDING, &pending, sizeof pending);
  if (ec != ECODE_NVM3_OK && !(pending == 0u && ec == ECODE_NVM3_ERR_KEY_NOT_FOUND)) {
    core_log(APP_LOG_LEVEL_ERROR, "cred: could not keep the work left for the next install (0x%lx)\n",
             (unsigned long)ec);
    return false;
  }
  s_pending = pending;
  return true;
}

// Reads what is stored, and checks it against this node.
static void refresh(void)
{
  s_cert_len = nv_read_der(NV_KEY_WISUN_CERT, s_cert, sizeof s_cert);
  s_ca_len = nv_read_der(NV_KEY_WISUN_CA, s_ca, sizeof s_ca);
  if (nvm3_readData(nvm3_defaultHandle, NV_KEY_WISUN_CRED_PENDING, &s_pending, sizeof s_pending) != ECODE_NVM3_OK) {
    s_pending = 0;
  }
  s_have_subject = stored_subject(s_subject);
  if (!key_present()) {
    s_why = "no device key";
  } else if (s_cert_len == 0) {
    s_why = "no certificate";
  } else if (s_ca_len == 0) {
    s_why = "no site CA";
  } else {
    s_why = check_credential(s_cert, s_cert_len, s_ca, s_ca_len);
  }
  s_enrolled = s_why == NULL;
}

// --------------------------------------------------------- the stack's side

static bool der_to_pem(const uint8_t *der, size_t der_len, uint8_t *pem, size_t *pem_len)
{
  size_t olen = 0;
  int rc = mbedtls_pem_write_buffer("-----BEGIN CERTIFICATE-----\n", "-----END CERTIFICATE-----\n",
                                    der, der_len, pem, WISUN_CRED_PEM_MAX, &olen);
  *pem_len = olen;   // with the NUL, as the stack's length counts it
  return rc == 0 && olen > 0;
}

static sl_status_t give_stack(void)
{
  uint8_t *pem = malloc(2u * WISUN_CRED_PEM_MAX);
  if (pem == NULL) {
    s_stack_step = "pem";
    s_stack_status = SL_STATUS_ALLOCATION_FAILED;
    return s_stack_status;
  }
  uint8_t *ca_pem = pem, *cert_pem = pem + WISUN_CRED_PEM_MAX;
  size_t ca_pem_len = 0, cert_pem_len = 0;
  const char *step = "pem";
  sl_status_t ret = SL_STATUS_FAIL;
  if (der_to_pem(s_ca, s_ca_len, ca_pem, &ca_pem_len) && der_to_pem(s_cert, s_cert_len, cert_pem, &cert_pem_len)) {
    step = "trust";
    ret = sl_wisun_set_trusted_certificate(SL_WISUN_CERTIFICATE_OPTION_NONE, (uint16_t)ca_pem_len, ca_pem);
    if (ret == SL_STATUS_OK) {
      step = "cert";
      ret = sl_wisun_set_device_certificate(SL_WISUN_CERTIFICATE_OPTION_NONE, (uint16_t)cert_pem_len, cert_pem);
    }
    if (ret == SL_STATUS_OK) {
      step = "keyid";
      ret = sl_wisun_set_device_private_key_id(WISUN_CRED_KEY_ID);
    }
  }
  free(pem);
  if (ret != SL_STATUS_OK) {
    s_stack_step = step;
    s_stack_status = ret;
  }
  return ret;
}

static void rejoin_later(void *arg)
{
  (void)arg;
  net_wisun_cred_rejoin();
}

// One retry waits at a time, however many installs the stack refuses.
static bool s_retry_waiting;

static void retry(void *arg)
{
  s_retry_waiting = false;
  rejoin_later(arg);
}

// The stack refused the install at s_stack_step: no join, say so once, and
// try again later.
static bool refused(void)
{
  if (!s_refusal_told) {
    s_refusal_told = true;
    core_log(APP_LOG_LEVEL_ERROR, "cred: the stack refused the credential at %s (0x%04lx); off the mesh, "
             "retrying every minute\n", s_stack_step, (unsigned long)s_stack_status);
  }
  if (!s_retry_waiting) {
    s_retry_waiting = true;
    core_post_delayed(retry, NULL, WISUN_CRED_RETRY_MS);
  }
  return false;
}

bool net_wisun_cred_install(void)
{
  refresh();
  s_stack_step = NULL;
  s_stack_status = SL_STATUS_OK;
  if (!s_enrolled) {
    if (!s_told) {
      s_told = true;
      core_log(APP_LOG_LEVEL_WARNING, "Wi-SUN: no credential (%s): off the mesh until enrolled over USB (cred csr)\n",
               s_why);
    }
    return false;
  }
  // The keys cached from the last authentication would carry the node back
  // onto the mesh without ever presenting the new certificate: with the
  // clear refused, the node does not join, and the clear stays pending.
  if (wisun_cred_install_clears(s_pending)) {
    sl_status_t ret = sl_wisun_clear_credential_cache();
    (void)pending_store(wisun_cred_pending_after_install(s_pending, ret == SL_STATUS_OK));
    if (ret != SL_STATUS_OK) {
      s_stack_step = "cache";
      s_stack_status = ret;
      return refused();
    }
  }
  if (give_stack() != SL_STATUS_OK) {
    return refused();
  }
  s_refusal_told = false;
  app_log_level(APP_LOG_LEVEL_INFO, "cred: enrolled as %s\n", s_subject);
  return true;
}

// ----------------------------------------------------------------- `cred`

static void reply_error(const char *why)
{
  printf("\r\ncred: error %s", why);
}

// A change: the next install clears the stack's cache, whenever it comes, and
// the node says again if it is left with no credential. False when the clear
// could not be kept.
static bool mark_change(void)
{
  s_told = false;
  s_refusal_told = false;
  return pending_store(wisun_cred_pending_after_change(s_pending));
}

static void cred_status(void)
{
  uint8_t eui[8] = { 0 };
  char eui_hex[17];
  (void)own_eui(eui);
  wisun_cred_eui_hex(eui, eui_hex);
  const wisun_cred_status_t st = {
    .enrolled = s_enrolled,
    .key = key_present(),
    .subject = s_have_subject ? s_subject : NULL,
    .eui = eui_hex,
    .staged_cert = s_stage_cert_len,
    .staged_ca = s_stage_ca_len,
    .stack_step = s_stack_step,
    .stack_status = (uint32_t)s_stack_status,
  };
  char line[160];
  (void)wisun_cred_status_line(line, sizeof line, &st);
  printf("\r\n%s", line);
}

// Makes the key when there is none the stack would take, replacing one stored
// with other attributes, whose certificate then no longer matches.
static const char *make_key(void)
{
  if (key_present()) {
    return NULL;
  }
  if (key_stored(NULL) && psa_destroy_key(WISUN_CRED_KEY_ID) != PSA_SUCCESS) {
    return "could not remove a device key this node does not use";
  }
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_key_id_t id = 0;
  psa_set_key_id(&attr, WISUN_CRED_KEY_ID);
  psa_set_key_lifetime(&attr, WISUN_CRED_KEY_LIFETIME);
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_SIGN_MESSAGE
                          | PSA_KEY_USAGE_VERIFY_HASH | PSA_KEY_USAGE_VERIFY_MESSAGE);
  psa_set_key_algorithm(&attr, WISUN_CRED_KEY_ALG);
  psa_status_t st = psa_generate_key(&attr, &id);
  psa_reset_key_attributes(&attr);
  if (st != PSA_SUCCESS) {
    return "key generation failed";
  }
  core_log(APP_LOG_LEVEL_WARNING, "cred: made a new device key\n");
  refresh();   // a certificate for the key it replaced no longer checks
  return NULL;
}

static void cred_csr(void)
{
  const char *why = make_key();
  if (why != NULL) {
    reply_error(why);
    return;
  }
  uint8_t eui[8];
  char subject[3 + 17] = "CN=";
  if (!own_eui(eui)) {
    reply_error("this node's EUI-64 is unreadable");
    return;
  }
  wisun_cred_eui_hex(eui, subject + 3);

  static uint8_t der[512];
  mbedtls_pk_context pk;
  mbedtls_x509write_csr req;
  mbedtls_pk_init(&pk);
  mbedtls_x509write_csr_init(&req);
  int n = -1;
  if (mbedtls_pk_setup_opaque(&pk, WISUN_CRED_KEY_ID) == 0
      && mbedtls_x509write_csr_set_subject_name(&req, subject) == 0) {
    mbedtls_x509write_csr_set_md_alg(&req, MBEDTLS_MD_SHA256);
    mbedtls_x509write_csr_set_key(&req, &pk);
    n = mbedtls_x509write_csr_der(&req, der, sizeof der, rng, NULL);
  }
  mbedtls_x509write_csr_free(&req);
  mbedtls_pk_free(&pk);
  if (n <= 0) {
    reply_error("the request could not be made");
    return;
  }
  // The DER is at the end of the buffer.
  static char b64[4u * (sizeof der + 2u) / 3u + 1u];
  size_t olen = 0;
  if (mbedtls_base64_encode((unsigned char *)b64, sizeof b64, &olen, der + sizeof der - (size_t)n, (size_t)n) != 0) {
    reply_error("the request is too long");
    return;
  }
  printf("\r\ncsr %s", b64);
}

static void cred_put(int argc, char *argv[])
{
  bool is_ca;
  if (argc != 5) {
    reply_error("usage: cred put cert|ca <offset> <base64>");
    return;
  }
  if (strcmp(argv[2], "cert") == 0) {
    is_ca = false;
  } else if (strcmp(argv[2], "ca") == 0) {
    is_ca = true;
  } else {
    reply_error("put cert or ca");
    return;
  }
  size_t offset = 0;
  size_t b64_len = strlen(argv[4]);
  if (!wisun_cred_parse_offset(argv[3], WISUN_CRED_DER_MAX, &offset)) {
    reply_error("the offset is not a decimal byte offset");
    return;
  }
  if (b64_len == 0 || b64_len > WISUN_CRED_PUT_MAX_B64) {
    reply_error("a piece is 1 to 384 base64 characters");
    return;
  }
  uint8_t piece[WISUN_CRED_PUT_MAX_B64 / 4u * 3u];
  size_t piece_len = 0;
  if (mbedtls_base64_decode(piece, sizeof piece, &piece_len, (const unsigned char *)argv[4], b64_len) != 0) {
    reply_error("the piece is not base64");
    return;
  }
  uint8_t *buf = is_ca ? s_stage_ca : s_stage_cert;
  size_t *len = is_ca ? &s_stage_ca_len : &s_stage_cert_len;
  long staged = wisun_cred_stage(*len, offset, piece_len, WISUN_CRED_DER_MAX);
  if (staged < 0) {
    printf("\r\ncred: error the piece at %u does not follow the %u bytes staged, or passes %u",
           (unsigned)offset, (unsigned)*len, (unsigned)WISUN_CRED_DER_MAX);
    return;
  }
  memcpy(buf + offset, piece, piece_len);
  *len = (size_t)staged;
  printf("\r\ncred: staged %s %u", is_ca ? "ca" : "cert", (unsigned)*len);
}

static void cred_apply(void)
{
  if (!key_present()) {
    reply_error("no device key (cred csr first)");
    return;
  }
  if (s_stage_cert_len == 0 || s_stage_ca_len == 0) {
    reply_error("stage the certificate and the site CA first");
    return;
  }
  const char *why = check_credential(s_stage_cert, s_stage_cert_len, s_stage_ca, s_stage_ca_len);
  if (why != NULL) {
    reply_error(why);
    return;
  }
  // The clear is kept first, or nothing is changed: a reset before the rejoin
  // still clears the cache.
  // Then the order alone keeps old and new apart: the old certificate goes
  // first and the new one is written last, so a reset in between leaves no
  // whole certificate, whatever the CA's records hold. The node is then
  // unenrolled, and is enrolled again.
  bool ok = mark_change() && nv_delete_der(NV_KEY_WISUN_CERT) && nv_delete_der(NV_KEY_WISUN_CA)
            && nv_write_der(NV_KEY_WISUN_CA, s_stage_ca, s_stage_ca_len)
            && nv_write_der(NV_KEY_WISUN_CERT, s_stage_cert, s_stage_cert_len);
  refresh();   // what is stored now, so `cred` tells the truth either way
  if (!ok || !s_enrolled) {
    reply_error(!ok ? "the NVM3 write failed; cred apply again" : s_why);
    return;
  }
  s_stage_cert_len = 0;
  s_stage_ca_len = 0;
  core_log(APP_LOG_LEVEL_WARNING, "cred: enrolled over USB as %s; rejoining\n", s_subject);
  core_post_delayed(rejoin_later, NULL, WISUN_CRED_REJOIN_MS);
  printf("\r\ncred: applied, rejoining");
}

static void cred_wipe(void)
{
  (void)mark_change();   // the next `cred apply` keeps it if this did not
  bool gone = key_destroy();
  gone = nv_delete_der(NV_KEY_WISUN_CERT) && gone;
  gone = nv_delete_der(NV_KEY_WISUN_CA) && gone;
  s_stage_cert_len = 0;
  s_stage_ca_len = 0;
  refresh();
  core_post_delayed(rejoin_later, NULL, WISUN_CRED_REJOIN_MS);
  if (!gone) {
    reply_error("the NVM3 delete failed; cred wipe again");
    return;
  }
  core_log(APP_LOG_LEVEL_WARNING, "cred: wiped over USB; off the mesh\n");
  printf("\r\ncred: wiped");
}

static void cmd_cred(int argc, char *argv[])
{
  if (argc == 1) {
    cred_status();
  } else if (argc == 2 && strcmp(argv[1], "csr") == 0) {
    cred_csr();
  } else if (strcmp(argv[1], "put") == 0) {
    cred_put(argc, argv);
  } else if (argc == 2 && strcmp(argv[1], "apply") == 0) {
    cred_apply();
  } else if (argc == 2 && strcmp(argv[1], "wipe") == 0) {
    cred_wipe();
  } else {
    reply_error("usage: cred [csr | put cert|ca <offset> <base64> | apply | wipe]");
  }
}

void net_wisun_cred_commands(void)
{
  refresh();
  cli_register("cred", cmd_cred, "Wi-SUN credential: cred [csr|put|apply|wipe]");
}
