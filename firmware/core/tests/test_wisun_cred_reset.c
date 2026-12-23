// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// A reset at every point of a secure Wi-SUN node's enrolment
// (ports/wisun/node/net_wisun_cred.c): after it the node holds the old
// credential, the new one or none, never a mix, and never rejoins on the keys
// the stack cached under another certificate.
//
// The node's own code runs on the SDK's NVM3 and Mbed TLS (SISDK, as for
// test_nv_reserve), on a RAM flash that clears bits as flash does. Each boot is
// a process of its own, so a reset loses everything but the flash. A run of
// `cred apply`, the rejoin after it, `cred csr` or `cred wipe` is cut before
// each word it programs and each page it erases, which holds every point
// between two records and every one inside NVM3's own writes, a repack's
// included; the node then boots, installs what it finds and joins. Some of
// those boots are cut too. A node left with no credential is enrolled again, or
// makes its request where the case gives it no certificate. Each NVM3 write and
// delete of a change is also refused, alone and with every one after it.
//
// Not modelled, and so board:wisun-enrolment's to show: a word half programmed
// as the power falls, the Wi-SUN stack (here a stand-in whose cache is one
// record), PSA's own storage file (one record here) and
// a key the part wraps.

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mbedtls/base64.h"
#include "mbedtls/ecp.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/x509_csr.h"
#include "psa/crypto.h"
#include "psa_crypto_its.h"
#include "sli_psa_crypto.h"

#include "cli.h"
#include "core_port.h"
#include "net_wisun_cred.h"
#include "net_wisun_cred_policy.h"
#include "nv_keys.h"
#include "nvm3.h"
#include "nvm3_default.h"
#include "nvm3_default_config.h"
#include "nvm3_hal.h"
#include "sl_wisun_api.h"

#define PAGE       8192u
#define NVM_BYTES  NVM3_DEFAULT_NVM_SIZE
#define PIECE      ((size_t)NVM3_DEFAULT_MAX_OBJECT_SIZE)
#define EXIT_CUT   42
#define WISUN_CRED_KEY ((psa_key_id_t)0x00100001u)   // net_wisun_cred.c's WISUN_CRED_KEY_ID

typedef struct {
  uint8_t der[WISUN_CRED_DER_MAX];
  size_t len;
} der_t;
typedef struct {
  der_t ca, cert;
} cred_t;

// What outlives a boot: the flash, and what the boot tells the test.
typedef struct {
  uint32_t flash[NVM_BYTES / 4] __attribute__((aligned(PAGE)));
  long steps;       // flash steps the boot took
  long cut_at;      // the step the reset comes before; -1 for none
  long erases;      // pages the boot erased
  long nv_calls;    // NVM3 writes and deletes the action made
  long refuse_at;   // the one refused; -1 for none
  bool refuse_on;   // and every one after it
  bool unreadable;  // PSA's storage cannot be read
  bool installed;   // the install succeeded, so the node joins, as
  cred_t given;     // the credential the stack was given
  uint8_t identity[32];   // SHA-256 of the certificate the mesh knows the node by: a cached one, when the stack had one
  bool key_ok;
  char reply[2048];
  char reply_to_act[160];
} shared_t;
static shared_t *g;

static int s_checks;
#define CHECK(c, ...)                                             \
  do {                                                            \
    s_checks++;                                                   \
    if (!(c)) {                                                   \
      fprintf(stderr, "FAIL %s:%d  ", __FILE__, __LINE__);        \
      fprintf(stderr, __VA_ARGS__);                               \
      fprintf(stderr, "\n");                                      \
      exit(1);                                                    \
    }                                                             \
  } while (0)

// ------------------------------------------------------------ flash in RAM

static void step(void)
{
  if (g->cut_at >= 0 && g->steps == g->cut_at) {
    _exit(EXIT_CUT);
  }
  g->steps++;
}
static sl_status_t hal_open(nvm3_HalPtr_t a, size_t n) { (void)a; (void)n; return SL_STATUS_OK; }
static void hal_close(void) {}
static sl_status_t hal_info(nvm3_HalInfo_t *i)
{
  memset(i, 0, sizeof *i);
  i->pageSize = PAGE;
  i->writeSize = 0;      // 32-bit words
  i->memoryMapped = 1;
  return SL_STATUS_OK;
}
static void hal_access(nvm3_HalNvmAccessCode_t c) { (void)c; }
static sl_status_t hal_erase(nvm3_HalPtr_t a)
{
  step();
  g->erases++;
  memset(a, 0xFF, PAGE);
  return SL_STATUS_OK;
}
static sl_status_t hal_read(nvm3_HalPtr_t a, void *d, size_t n)
{
  memcpy(d, a, n * 4u);
  return SL_STATUS_OK;
}
static sl_status_t hal_write(nvm3_HalPtr_t a, void const *s, size_t n)
{
  uint32_t *dst = a;
  for (size_t i = 0; i < n; i++) {
    uint32_t word;
    memcpy(&word, (const uint8_t *)s + 4u * i, 4);   // a caller's record may start anywhere
    step();
    dst[i] &= word;   // flash clears bits only
  }
  return SL_STATUS_OK;
}
static const nvm3_HalHandle_t k_hal = {hal_open, hal_close, hal_info, hal_access, hal_erase, hal_read, hal_write};

void nvm3_lockBegin(void) {}
void nvm3_lockEnd(void) {}
uint32_t CORE_EnterCritical(void);
void CORE_ExitCritical(uint32_t irq);
uint32_t CORE_EnterCritical(void) { return 0; }
void CORE_ExitCritical(uint32_t irq) { (void)irq; }

static nvm3_Handle_t s_handle;
nvm3_Handle_t *nvm3_defaultHandle = &s_handle;
static nvm3_CacheEntry_t s_cache[NVM3_DEFAULT_CACHE_SIZE];

static void nv_open(void)
{
  nvm3_Init_t init = {
      .nvmAdr = (nvm3_HalPtr_t)g->flash,
      .nvmSize = NVM_BYTES,
      .cachePtr = s_cache,
      .cacheEntryCount = NVM3_DEFAULT_CACHE_SIZE,
      .maxObjectSize = NVM3_DEFAULT_MAX_OBJECT_SIZE,
      .repackHeadroom = NVM3_DEFAULT_REPACK_HEADROOM,
      .halHandle = &k_hal,
  };
  CHECK(nvm3_open(&s_handle, &init) == SL_STATUS_OK, "NVM3 opens after the reset");
}

// The writes and deletes the node, PSA and the stack make, refused on demand.
static bool s_acting;
static bool refused_call(void)
{
  if (!s_acting) {
    return false;
  }
  long n = g->nv_calls++;
  return g->refuse_at >= 0 && (n == g->refuse_at || (g->refuse_on && n > g->refuse_at));
}
Ecode_t __real_nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len);
Ecode_t __wrap_nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len);
Ecode_t __wrap_nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len)
{
  return refused_call() ? ECODE_NVM3_ERR_STORAGE_FULL : __real_nvm3_writeData(h, key, value, len);
}
Ecode_t __real_nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key);
Ecode_t __wrap_nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key);
Ecode_t __wrap_nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
  return refused_call() ? ECODE_NVM3_ERR_STORAGE_FULL : __real_nvm3_deleteObject(h, key);
}

// PSA's storage over the same NVM3, one record a file, as the SDK's
// sl_psa_its_nvm3.c keeps it.
#define ITS_KEY(uid)  (0x83000u + (uint32_t)((uid) & 0xFFu))
psa_status_t psa_its_set(psa_storage_uid_t uid, uint32_t n, const void *p, psa_storage_create_flags_t f)
{
  (void)f;
  return nvm3_writeData(nvm3_defaultHandle, ITS_KEY(uid), p, n) == ECODE_NVM3_OK ? PSA_SUCCESS
                                                                                 : PSA_ERROR_STORAGE_FAILURE;
}
psa_status_t psa_its_get_info(psa_storage_uid_t uid, struct psa_storage_info_t *info)
{
  uint32_t type;
  size_t len;
  if (g->unreadable) {
    return PSA_ERROR_STORAGE_FAILURE;
  }
  if (nvm3_getObjectInfo(nvm3_defaultHandle, ITS_KEY(uid), &type, &len) != ECODE_NVM3_OK) {
    return PSA_ERROR_DOES_NOT_EXIST;
  }
  info->size = (uint32_t)len;
  info->flags = 0;
  return PSA_SUCCESS;
}
psa_status_t psa_its_get(psa_storage_uid_t uid, uint32_t off, uint32_t n, void *p, size_t *got)
{
  if (nvm3_readPartialData(nvm3_defaultHandle, ITS_KEY(uid), p, off, n) != ECODE_NVM3_OK) {
    return PSA_ERROR_DOES_NOT_EXIST;
  }
  *got = n;
  return PSA_SUCCESS;
}
psa_status_t psa_its_remove(psa_storage_uid_t uid)
{
  return nvm3_deleteObject(nvm3_defaultHandle, ITS_KEY(uid)) == ECODE_NVM3_OK ? PSA_SUCCESS
                                                                               : PSA_ERROR_DOES_NOT_EXIST;
}

// The SDK's hook in Mbed TLS: no key here is copied.
bool sli_psa_key_is_unconditionally_copyable(mbedtls_svc_key_id_t id) { (void)id; return false; }

// --------------------------------------------------------- the Wi-SUN stack

static const uint8_t k_eui[8] = { 0x00, 0x0b, 0x57, 0xff, 0xfe, 0x1a, 0x2b, 0xc3 };
#define NV_STACK_CACHE 0x84000u   // the stack's cached keys: here, the SHA-256 of the certificate they were made under

sl_status_t sl_wisun_get_mac_address(sl_wisun_mac_address_t *mac)
{
  memcpy(mac->address, k_eui, 8);
  return SL_STATUS_OK;
}

static void pem_der(const uint8_t *pem, size_t len, der_t *out)
{
  char b64[2048];
  size_t n = 0;
  const char *p = strchr((const char *)pem, '\n') + 1, *end = strstr(p, "-----END");
  assert(end != NULL && len == strlen((const char *)pem) + 1);
  for (; p < end; p++) {
    if (*p != '\n') {
      b64[n++] = *p;
    }
  }
  assert(mbedtls_base64_decode(out->der, sizeof out->der, &out->len, (uint8_t *)b64, n) == 0);
}
sl_status_t sl_wisun_set_trusted_certificate(uint16_t o, uint16_t len, const uint8_t *pem)
{
  (void)o;
  pem_der(pem, len, &g->given.ca);
  return SL_STATUS_OK;
}
sl_status_t sl_wisun_set_device_certificate(uint16_t o, uint16_t len, const uint8_t *pem)
{
  (void)o;
  pem_der(pem, len, &g->given.cert);
  return SL_STATUS_OK;
}
sl_status_t sl_wisun_set_device_private_key_id(uint32_t id)
{
  uint8_t pub[65];
  size_t n;
  g->key_ok = psa_export_public_key(id, pub, sizeof pub, &n) == PSA_SUCCESS;
  return SL_STATUS_OK;
}
sl_status_t sl_wisun_clear_credential_cache(void)
{
  Ecode_t ec = nvm3_deleteObject(nvm3_defaultHandle, NV_STACK_CACHE);
  return ec == ECODE_NVM3_OK || ec == ECODE_NVM3_ERR_KEY_NOT_FOUND ? SL_STATUS_OK : SL_STATUS_FAIL;
}

// The join: on the keys cached under an earlier certificate when there are
// any, presenting the installed one when there are none, and caching it.
static void stack_join(void)
{
  if (nvm3_readData(nvm3_defaultHandle, NV_STACK_CACHE, g->identity, sizeof g->identity) == ECODE_NVM3_OK) {
    return;
  }
  assert(mbedtls_sha256(g->given.cert.der, g->given.cert.len, g->identity, 0) == 0);
  assert(nvm3_writeData(nvm3_defaultHandle, NV_STACK_CACHE, g->identity, sizeof g->identity) == ECODE_NVM3_OK);
}

// ---------------------------------------------------------- the node around it

static cli_fn_t s_cred;
void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  (void)help;
  assert(strcmp(name, "cred") == 0);
  s_cred = fn;
}
uint64_t core_uptime_ms(void) { return 0; }

static core_fn_t s_later;
void core_post_delayed(core_fn_t fn, void *arg, uint32_t ms)
{
  (void)arg;
  (void)ms;
  s_later = fn;
}
static void start_wisun(void)
{
  g->installed = net_wisun_cred_install();
}
void net_wisun_cred_rejoin(void) { start_wisun(); }

// One line typed at the console, its reply in g->reply.
static void type_line(const char *line)
{
  char buf[CLI_LINE_MAX], *argv[8];
  int argc = 0;
  assert(strlen(line) < sizeof buf);
  strcpy(buf, line);
  for (char *t = strtok(buf, " "); t != NULL; t = strtok(NULL, " ")) {
    argv[argc++] = t;
  }
  FILE *console = stdout;
  char *text = NULL;
  size_t n = 0;
  stdout = open_memstream(&text, &n);
  s_cred(argc, argv);
  fclose(stdout);
  stdout = console;
  snprintf(g->reply, sizeof g->reply, "%s", text);
  free(text);
}

static void put(const char *what, const der_t *d)
{
  for (size_t off = 0; off < d->len; off += 288) {
    char b64[400], line[CLI_LINE_MAX];
    size_t n = 0, left = d->len - off;
    assert(mbedtls_base64_encode((uint8_t *)b64, sizeof b64, &n, d->der + off, left < 288 ? left : 288) == 0);
    snprintf(line, sizeof line, "cred put %s %zu %s", what, off, b64);
    type_line(line);
    CHECK(strstr(g->reply, "staged") != NULL, "a piece is staged: %s", g->reply);
  }
}

// One boot: the console, the install, @p act, and the rejoin it asked for.
// @p cut_at counts the flash steps from @p act on, the boot's own when
// @p act is NULL. True when the boot ran to its end.
typedef void (*act_t)(const void *arg);
static bool boot(act_t act, const void *arg, long cut_at)
{
  g->installed = false;
  g->key_ok = false;
  memset(&g->given, 0, sizeof g->given);
  memset(g->identity, 0, sizeof g->identity);
  g->reply[0] = '\0';
  g->reply_to_act[0] = '\0';
  g->cut_at = act == NULL ? cut_at : -1;
  g->steps = 0;
  g->erases = 0;
  fflush(NULL);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    nv_open();
    net_wisun_cred_commands();
    start_wisun();
    if (act != NULL) {
      if (g->installed) {
        stack_join();   // so the stack holds keys from before the change
      }
      s_later = NULL;
      g->steps = 0;
      g->erases = 0;
      g->cut_at = cut_at;
      g->nv_calls = 0;
      s_acting = true;
      act(arg);
      snprintf(g->reply_to_act, sizeof g->reply_to_act, "%.150s", g->reply);
      if (s_later != NULL) {
        s_later(NULL);
      }
      s_acting = false;
    }
    if (g->installed) {
      stack_join();
    }
    _exit(0);
  }
  int st = 0;
  assert(waitpid(pid, &st, 0) == pid);
  CHECK(WIFEXITED(st) && (WEXITSTATUS(st) == 0 || (cut_at >= 0 && WEXITSTATUS(st) == EXIT_CUT)),
        "the boot ends as it should (status 0x%x)", st);
  return WEXITSTATUS(st) == 0;
}

static void act_line(const void *line) { type_line(line); }
// Uses up NVM3's unused room: one record written @p arg times over.
static void act_wear(const void *arg)
{
  uint8_t junk[NVM3_DEFAULT_MAX_OBJECT_SIZE];
  for (int i = 0; i < *(const int *)arg; i++) {
    memset(junk, i, sizeof junk);
    assert(nvm3_writeData(nvm3_defaultHandle, NV_KEY_USER_MIN + 0x300, junk, sizeof junk) == ECODE_NVM3_OK);
  }
}
static void act_enrol(const void *arg)
{
  const cred_t *c = arg;
  put("ca", &c->ca);
  put("cert", &c->cert);
  type_line("cred apply");
}

// ------------------------------------------------------------ the gateway's CA

typedef struct {
  mbedtls_pk_context key;
  char name[32];
  der_t cert;
} ca_t;

static int rng(void *ctx, unsigned char *out, size_t len)
{
  (void)ctx;
  return psa_generate_random(out, len) == PSA_SUCCESS ? 0 : -1;
}

// A certificate of exactly @p size bytes (0: any), an extension making it up.
static void issue(ca_t *ca, mbedtls_pk_context *subject, const char *name, bool is_ca, size_t size, der_t *out)
{
  static unsigned char serial[4] = { 1, 1, 1, 1 };
  size_t pad = 1;
  for (int tries = 0; tries < 200; tries++) {
    static uint8_t buf[2048], filler[1024];
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, subject);
    mbedtls_x509write_crt_set_issuer_key(&w, &ca->key);
    serial[3]++;
    serial[2] = (unsigned char)(serial[2] + (serial[3] == 0));
    serial[3] = serial[3] == 0 ? 1 : serial[3];
    assert(mbedtls_x509write_crt_set_serial_raw(&w, serial, sizeof serial) == 0);
    assert(mbedtls_x509write_crt_set_subject_name(&w, name) == 0);
    assert(mbedtls_x509write_crt_set_issuer_name(&w, ca->name) == 0);
    assert(mbedtls_x509write_crt_set_validity(&w, "20260101000000", "20460101000000") == 0);
    assert(mbedtls_x509write_crt_set_basic_constraints(&w, is_ca, -1) == 0);
    if (size != 0) {
      assert(mbedtls_x509write_crt_set_extension(&w, "\x2b\x06\x01\x04\x01\x82\x37\x63", 8, 0, filler, pad) == 0);
    }
    int n = mbedtls_x509write_crt_der(&w, buf, sizeof buf, rng, NULL);
    mbedtls_x509write_crt_free(&w);
    assert(n > 0);
    if (size == 0 || (size_t)n == size) {
      assert((size_t)n <= sizeof out->der);
      memcpy(out->der, buf + sizeof buf - n, (size_t)n);
      out->len = (size_t)n;
      return;
    }
    assert((size_t)n < size || pad > (size_t)n - size);
    pad += size - (size_t)n;
  }
  assert(!"a certificate of that size");
}

static void new_ca(ca_t *ca, const char *name, size_t size)
{
  snprintf(ca->name, sizeof ca->name, "CN=%s", name);
  mbedtls_pk_init(&ca->key);
  assert(mbedtls_pk_setup(&ca->key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0);
  assert(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(ca->key), rng, NULL) == 0);
  issue(ca, &ca->key, ca->name, true, size, &ca->cert);
}

// How many of the credential's records are stored, the key's and every piece's.
static void act_count(const void *arg)
{
  (void)arg;
  int n = psa_crypto_init() != PSA_SUCCESS;
  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  n += psa_get_key_attributes(WISUN_CRED_KEY, &attr) == PSA_SUCCESS;
  psa_reset_key_attributes(&attr);
  for (uint32_t i = 0; i < NV_KEY_WISUN_CRED_PIECES; i++) {
    uint32_t type;
    size_t len;
    n += nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_WISUN_CERT + i, &type, &len) == ECODE_NVM3_OK;
    n += nvm3_getObjectInfo(nvm3_defaultHandle, NV_KEY_WISUN_CA + i, &type, &len) == ECODE_NVM3_OK;
  }
  snprintf(g->reply, sizeof g->reply, "%d", n);
}
static int records_left(void)
{
  CHECK(boot(act_count, NULL, -1), "the records are counted");
  return atoi(g->reply);
}

// `cred csr` at the node: its request, whose key @p pk takes.
static void request(mbedtls_pk_context *pk)
{
  CHECK(boot(act_line, "cred csr", -1), "cred csr runs");
  const char *b64 = strstr(g->reply, "csr ");
  CHECK(b64 != NULL, "the node prints a request: %s", g->reply);
  b64 += 4;
  uint8_t der[1024];
  size_t n = 0;
  mbedtls_x509_csr csr;
  mbedtls_x509_csr_init(&csr);
  assert(mbedtls_base64_decode(der, sizeof der, &n, (const uint8_t *)b64, strlen(b64)) == 0);
  assert(mbedtls_x509_csr_parse_der(&csr, der, n) == 0);
  *pk = csr.pk;
  mbedtls_pk_init(&csr.pk);
  mbedtls_x509_csr_free(&csr);
}

static void sign(ca_t *ca, mbedtls_pk_context *pk, size_t size, cred_t *out)
{
  out->ca = ca->cert;
  issue(ca, pk, "CN=000b57fffe1a2bc3", false, size, &out->cert);
}

// ------------------------------------------------------------------ the checks

static bool same(const der_t *a, const der_t *b)
{
  return a->len == b->len && memcmp(a->der, b->der, a->len) == 0;
}
static bool same_cred(const cred_t *a, const cred_t *b) { return same(&a->ca, &b->ca) && same(&a->cert, &b->cert); }

enum { NONE, OLD, NEW, MIX };

// The boot after a reset: what the node joined with.
static int outcome(const cred_t *old, const cred_t *new, const char *what, long at)
{
  CHECK(boot(act_line, "cred", -1), "%s, reset at %ld: the node boots", what, at);
  bool enrolled = strstr(g->reply, "state=enrolled") != NULL;
  CHECK(enrolled == g->installed, "%s, reset at %ld: `cred` says what the node does: %s", what, at, g->reply);
  if (!g->installed) {
    return NONE;
  }
  CHECK(g->key_ok, "%s, reset at %ld: the stack has the key", what, at);
  uint8_t held[32];
  assert(mbedtls_sha256(g->given.cert.der, g->given.cert.len, held, 0) == 0);
  CHECK(memcmp(g->identity, held, sizeof held) == 0,
        "%s, reset at %ld: the node joins by the certificate it holds, not on keys cached under another", what, at);
  return old != NULL && same_cred(&g->given, old) ? OLD : new != NULL && same_cred(&g->given, new) ? NEW : MIX;
}

static uint32_t s_before[NVM_BYTES / 4];
static long s_erased;   // pages the last cut_everywhere()'s whole run erased

// @p act from the flash as it is, reset before every step it takes; @p end is
// the outcome of the whole run. After each reset that leaves none, the node
// still makes a request, and is enrolled with @p again when there is one.
static void cut_everywhere(const char *what, act_t act, const void *arg, const cred_t *old, const cred_t *new,
                           int end, const cred_t *again)
{
  int seen[4] = { 0 };
  long n = 0;
  int last = NONE;
  long erased = 0;
  memcpy(s_before, g->flash, sizeof s_before);
  for (;; n++) {
    memcpy(g->flash, s_before, sizeof s_before);
    bool whole = boot(act, arg, n);
    erased = whole ? g->erases : 0;
    if (!whole && n % 4 == 0) {
      (void)boot(NULL, NULL, n % 13);   // a second reset, in the boot after the first
    }
    int got = outcome(old, new, what, n);
    seen[got]++;
    if (got == MIX) {
      fprintf(stderr, "%s, reset at %ld: a mix (CA %zu bytes, certificate %zu)\n", what, n, g->given.ca.len,
              g->given.cert.len);
    }
    last = got;
    if (whole) {
      break;
    }
    if (got == NONE && again == NULL) {
      mbedtls_pk_context pk;
      request(&pk);
      mbedtls_pk_free(&pk);
    } else if (got == NONE) {
      CHECK(boot(act_enrol, again, -1), "%s, reset at %ld: enrolling again runs", what, n);
      CHECK(outcome(NULL, again, what, n) == NEW, "%s, reset at %ld: the node is enrolled again: %s", what, n, g->reply);
    }
  }
  printf("  %-44s %4ld resets: %4d old, %4d new, %4d none, %d mixed, %ld pages erased\n", what, n, seen[OLD],
         seen[NEW], seen[NONE], seen[MIX], erased);
  s_erased = erased;
  CHECK(seen[MIX] == 0, "%s: never a mix", what);
  CHECK(n > 5, "%s: the resets fall inside the writes", what);
  CHECK(last == end, "%s: run whole it ends as it should (%d)", what, last);
}

// The node joined, when it did, by the certificate the stack was given.
static bool joined_as_given(void)
{
  uint8_t held[32];
  assert(mbedtls_sha256(g->given.cert.der, g->given.cert.len, held, 0) == 0);
  return memcmp(g->identity, held, sizeof held) == 0;
}

// @p act from the flash as it is, each NVM3 write and delete it makes refused.
// It answers @p done only when it left @p end, and run again it does. A wipe
// (no @p new) answers it only when no record of the credential is left.
static void refuse_everywhere(const char *what, act_t act, const void *arg, const char *done, const cred_t *old,
                              const cred_t *new, int end)
{
  int seen[4] = { 0 };
  memcpy(s_before, g->flash, sizeof s_before);
  CHECK(boot(act, arg, -1), "%s: the change runs", what);
  long calls = g->nv_calls;
  if (new == NULL) {
    CHECK(records_left() == 0, "%s: nothing is left", what);
  }
  for (int on = 0; on < 2; on++) {
    for (long n = 0; n < calls; n++) {
      memcpy(g->flash, s_before, sizeof s_before);
      g->refuse_at = n;
      g->refuse_on = on != 0;
      CHECK(boot(act, arg, -1), "%s, call %ld refused: the boot runs", what, n);
      bool is_done = strstr(g->reply_to_act, done) != NULL;
      CHECK(is_done || strstr(g->reply_to_act, "error") != NULL, "%s: the command answers: %s", what, g->reply_to_act);
      CHECK(!g->installed || joined_as_given(), "%s, call %ld refused: the node joins on no other keys", what, n);
      g->refuse_at = -1;
      int got = outcome(old, new, what, n);
      seen[got]++;
      CHECK(got != MIX, "%s, call %ld refused: never a mix", what, n);
      CHECK(!is_done || got == end, "%s, call %ld refused: `%s` is so", what, n, done);
      if (new == NULL) {
        int left = records_left();
        CHECK(!is_done || left == 0, "%s, call %ld refused: `%s`, but %d records are left", what, n, done, left);
      }
      if (n == 0) {   // the note that the cache is to be cleared
        CHECK(got == (new != NULL || on ? OLD : end), "%s, the first call refused: %d", what, got);
      }
      if (got != end) {
        CHECK(boot(act, arg, -1) && outcome(old, new, what, n) == end, "%s: run again, it is", what);
      }
      if (new == NULL && !is_done) {
        CHECK(boot(act, arg, -1) && strstr(g->reply_to_act, done) != NULL, "%s: run again: %s", what, g->reply_to_act);
        CHECK(records_left() == 0, "%s: run again, nothing is left", what);
      }
    }
  }
  printf("  %-44s %4ld calls refused: %d old, %d new, %d none\n", what, 2 * calls, seen[OLD], seen[NEW], seen[NONE]);
  CHECK(calls > 5 && seen[OLD] > 0 && seen[NONE] > 0, "%s: the refusals fall inside the change", what);
}

// The node on @p from, `cred apply` of @p to cut everywhere.
static void change(const char *what, const uint32_t *keyed, const cred_t *from, const cred_t *to)
{
  memcpy(g->flash, keyed, sizeof g->flash);
  if (from != NULL) {
    CHECK(boot(act_enrol, from, -1), "enrolled first");
    CHECK(outcome(from, NULL, what, -1) == OLD, "%s: enrolled first: %s", what, g->reply);
  }
  cut_everywhere(what, act_enrol, to, from, to, NEW, to);
}

// The same with NVM3 so full of old records that the change makes it repack.
static void change_full(const char *what, const uint32_t *keyed, const cred_t *from, const cred_t *to)
{
  static uint32_t enrolled[NVM_BYTES / 4], worn[NVM_BYTES / 4];
  memcpy(g->flash, keyed, sizeof g->flash);
  CHECK(boot(act_enrol, from, -1), "enrolled first");
  memcpy(enrolled, g->flash, sizeof enrolled);
  for (int writes = 100; writes < 200; writes++) {
    memcpy(g->flash, enrolled, sizeof g->flash);
    CHECK(boot(act_wear, &writes, -1), "the store is worn");
    memcpy(worn, g->flash, sizeof worn);
    CHECK(boot(act_enrol, to, -1), "the change runs");
    if (g->erases > 0) {
      memcpy(g->flash, worn, sizeof g->flash);
      cut_everywhere(what, act_enrol, to, from, to, NEW, to);
      CHECK(s_erased > 0, "%s: a page is erased", what);
      return;
    }
  }
  CHECK(false, "%s: the change makes NVM3 erase a page", what);
}

int main(void)
{
  uint8_t *m = mmap(NULL, sizeof *g + PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(m != MAP_FAILED);
  g = (shared_t *)(((uintptr_t)m + PAGE - 1u) & ~(uintptr_t)(PAGE - 1u));   // NVM3 wants its pages aligned
  memset(g->flash, 0xFF, sizeof g->flash);
  g->refuse_at = -1;
  CHECK(boot(NULL, NULL, -1), "a blank node boots");
  assert(psa_crypto_init() == PSA_SUCCESS);

  // The key: a reset while it is made leaves none or one that serves.
  cut_everywhere("the key made (cred csr)", act_line, "cred csr", NULL, NULL, NONE, NULL);
  mbedtls_pk_context pk;
  request(&pk);
  static uint32_t keyed[NVM_BYTES / 4];
  memcpy(keyed, g->flash, sizeof keyed);

  static ca_t a, a2, b, b2, b3, b4;
  new_ca(&a, "site CA", 400);
  a2 = a;                            // an owner's CA reissued: the same key and name, another certificate
  issue(&a2, &a2.key, a2.name, true, 400, &a2.cert);
  new_ca(&b, "site CA", 0);          // rotate-ca's: another key under the same name
  new_ca(&b2, "site CA", 3 * PIECE);
  new_ca(&b3, "site CA", 2 * PIECE);
  new_ca(&b4, "site CA", WISUN_CRED_DER_MAX);
  static cred_t a_short, a_again, a2_short, a_full, a_long, b_short, b_full, b_two, b_most;
  sign(&a, &pk, 480, &a_short);
  sign(&a, &pk, 480, &a_again);
  sign(&a2, &pk, 480, &a2_short);
  sign(&a, &pk, 2 * PIECE, &a_full);   // its last record full: a reader goes on to the next one
  sign(&a, &pk, 900, &a_long);
  sign(&b, &pk, 480, &b_short);
  sign(&b2, &pk, 2 * PIECE, &b_full);
  sign(&b3, &pk, 480, &b_two);
  sign(&b4, &pk, WISUN_CRED_DER_MAX, &b_most);

  change("a first enrolment", keyed, NULL, &a_short);
  change("the same CA, a certificate as long", keyed, &a_short, &a_again);
  change("the same CA, a longer certificate", keyed, &a_short, &a_long);
  change("the same CA, a shorter certificate", keyed, &a_long, &a_short);
  change("the same CA, shorter, its last record full", keyed, &a_long, &a_full);
  change("the CA reissued under its own key", keyed, &a_short, &a2_short);
  change("a new CA", keyed, &a_short, &b_short);
  change("a new CA, last records full", keyed, &a_long, &b_full);
  change("a new CA, from last records full", keyed, &b_full, &a_short);

  change("a shorter CA, its last record full", keyed, &b_full, &b_two);
  change("the largest CA and certificate", keyed, &a_short, &b_most);
  change("from the largest", keyed, &b_most, &b_two);
  change_full("a new CA, in a full store", keyed, &a_short, &b_short);

  memcpy(g->flash, keyed, sizeof g->flash);
  CHECK(boot(act_enrol, &b_most, -1), "enrolled");
  refuse_everywhere("a new CA, NVM3 refusing", act_enrol, &b_two, "applied", &b_most, &b_two, NEW);

  memcpy(g->flash, keyed, sizeof g->flash);
  CHECK(boot(act_enrol, &a_short, -1), "enrolled");
  cut_everywhere("cred wipe", act_line, "cred wipe", &a_short, NULL, NONE, NULL);

  mbedtls_pk_free(&pk);
  mbedtls_pk_free(&a.key);
  mbedtls_pk_free(&b.key);
  mbedtls_pk_free(&b2.key);
  mbedtls_pk_free(&b3.key);
  mbedtls_pk_free(&b4.key);
  mbedtls_psa_crypto_free();
  memcpy(g->flash, keyed, sizeof g->flash);
  CHECK(boot(act_enrol, &b_most, -1), "enrolled");
  refuse_everywhere("cred wipe, NVM3 refusing", act_line, "cred wipe", "wiped", &b_most, NULL, NONE);

  // A key that cannot be read is not a key that is gone.
  memcpy(g->flash, keyed, sizeof g->flash);
  g->unreadable = true;
  CHECK(boot(act_line, "cred wipe", -1) && strstr(g->reply_to_act, "error") != NULL, "the key unreadable: %s",
        g->reply_to_act);
  g->unreadable = false;
  CHECK(records_left() == 1, "the key is still stored");
  for (int i = 0; i < 2; i++) {   // the second with nothing stored
    CHECK(boot(act_line, "cred wipe", -1) && strstr(g->reply_to_act, "wiped") != NULL, "cred wipe: %s",
          g->reply_to_act);
    CHECK(records_left() == 0, "nothing is left");
  }

  printf("test_wisun_cred_reset: %d checks ok\n", s_checks);
  return 0;
}
