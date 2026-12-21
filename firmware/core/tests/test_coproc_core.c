// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// test_coproc_core: node.txPwrCoproc's wiring in node/coproc_core.c, tick by
// tick: the setting sent each session, on a change and again when the
// coprocessor does not answer, the Thread fallback out of gateway contact on
// both clocks (and the default sent at a new session while it holds), a new
// setting ending it and the same one not, a fallback boot, NV never written,
// and node.txPwrFallback's Thread bit following each. The
// coprocessor link client, gateway contact (node_proto), the data model's
// lock, AppMain's timers, the CLI, NVM3 and the reset cause are stubbed;
// the generated node set and the policy (node/tx_power.h) are the real ones.
// Each case runs in a process of its own, since coproc_core.c keeps its
// state in statics, as on the node. One case is the link's own (coproc_link.c,
// linked here): a message, which may carry the joining code, leaves nothing in
// the link's buffer once sent.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app.h"
#include "cli.h"
#include "coproc_core.h"
#include "coproc_link.h"
#include "coproc_link_client.h"
#include "data_model.h"
#include "features.h"
#include "node_proto.h"
#include "nvm3_default.h"
#include "qcbor/qcbor.h"
#include "reset.h"
#include "tx_power.h"
#include "uart_rpc/uart_hal.h"

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

// ---- Stubs ----

static PeriodicEventHandler_t s_tick;
static coproc_link_session_cb_t s_on_session;
static bool s_link_up;
static bool s_dm_held;               // the application holds the data model
static uint32_t s_update_age_ms;     // since the gateway's last advertisement
static uint32_t s_request_age_ms;    // since its last request
static int s_nv_writes;
static const char *s_reset_cause = "POR";

static uint8_t s_tx_buf[64];
static QCBOREncodeContext s_tx;
static coproc_link_reply_cb_t s_reply_cb;
static void *s_reply_ctx;
static int s_sends;
static int64_t s_sent_dbm;

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  (void)period_ms;
  s_tick = handler;
  return (app_timer_t)&s_tick;
}

void post_event_handler_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)func;
  (void)arg;
  (void)delay_ms;
}

void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  (void)name;
  (void)fn;
  (void)help;
}

bool data_model_lock(uint32_t timeout_ms)
{
  (void)timeout_ms;
  return !s_dm_held;
}

void data_model_unlock(void) {}

void node_proto_get_stats(node_proto_stats_t *stats)
{
  memset(stats, 0, sizeof *stats);
  stats->last_update_ms = s_update_age_ms;
  stats->last_request_ms = s_request_age_ms;
}

void reset_cause_str(char *buf, size_t size)
{
  snprintf(buf, size, "%s", s_reset_cause);
}

nvm3_Handle_t *nvm3_defaultHandle;

Ecode_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
  (void)h;
  (void)key;
  (void)value;
  (void)len;
  return ECODE_NVM3_ERR_KEY_NOT_FOUND;
}

Ecode_t nvm3_writeData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, const void *value, size_t len)
{
  (void)h;
  (void)key;
  (void)value;
  (void)len;
  s_nv_writes++;
  return ECODE_NVM3_OK;
}

static const char LINK_SECRET[] = "J01NC0DE";
static bool s_sent_secret;   // the last packet carried LINK_SECRET

void uart_send_packet(uart_hal_handle_t uart_handle, uint8_t *payload, size_t length)
{
  (void)uart_handle;
  s_sent_secret = memmem(payload, length, LINK_SECRET, strlen(LINK_SECRET)) != NULL;
}

bool coproc_link_client_up(void) { return s_link_up; }

void coproc_link_client_on_session(coproc_link_session_cb_t cb) { s_on_session = cb; }

const coproc_link_peer_t *coproc_link_client_peer(void)
{
  static const coproc_link_peer_t peer = { .version = 1.0f };
  return &peer;
}

void coproc_link_client_get_stats(coproc_link_stats_t *out) { memset(out, 0, sizeof *out); }

QCBOREncodeContext *coproc_link_client_request(const char *name, coproc_link_reply_cb_t cb, void *ctx,
                                               uint32_t timeout_ms)
{
  (void)timeout_ms;
  CHECK(strcmp(name, COPROC_LINK_TX_POWER) == 0);   // the antenna stays at port 0 here
  s_reply_cb = cb;
  s_reply_ctx = ctx;
  QCBOREncode_Init(&s_tx, (UsefulBuf){ s_tx_buf, sizeof s_tx_buf });
  QCBOREncode_OpenArray(&s_tx);
  return &s_tx;
}

int coproc_link_client_send(void)
{
  QCBOREncode_CloseArray(&s_tx);
  UsefulBufC out;
  CHECK(QCBOREncode_Finish(&s_tx, &out) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, out, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  s_sent_dbm = coproc_link_get_int(&d);
  CHECK(QCBORDecode_GetError(&d) == QCBOR_SUCCESS);
  s_sends++;
  return 0;
}

// ---- The node, as the tests drive it ----

// Gateway contact @p ms ago on both clocks.
static void contact(uint32_t ms)
{
  s_update_age_ms = ms;
  s_request_age_ms = ms;
}

// The coprocessor's reply to the last tx_power: applied, the radio at @p radio.
static void answer(int64_t radio)
{
  uint8_t buf[16];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ buf, sizeof buf });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddInt64(&e, radio);
  QCBOREncode_CloseArray(&e);
  UsefulBufC out;
  CHECK(QCBOREncode_Finish(&e, &out) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, out, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  s_reply_cb(COPROC_LINK_OK, &d, s_reply_ctx);
}

// node.txPwrCoproc written, as the gateway or `dm node txPwrCoproc` does.
static void write_setting(int8_t dbm)
{
  features_get_node()->txPwrCoproc = dbm; /* NV-WRITE-OK: the test stands in for the gateway's write */
}

// Boots the node with node.txPwrCoproc at @p stored and brings the link's
// session up, which sends the power once.
static void boot(int8_t stored, const char *cause)
{
  write_setting(stored);
  features_get_node()->txPwrFallback = 0;
  s_reset_cause = cause;
  coproc_core_init();
  CHECK(s_tick != NULL && s_on_session != NULL);
  s_link_up = true;
  s_on_session(true);
}

static void tick(void) { s_tick(NULL); }

static bool thread_bit(void)
{
  return (features_get_node()->txPwrFallback & NODE_TX_POWER_FALLBACK_COPROC) != 0;
}

static const uint32_t OUT_OF_CONTACT_MS = TX_POWER_FALLBACK_AFTER_S * 1000U;

// Out of contact long enough with a power below the default: Thread at the
// default, the bit published at the tick after.
static void fall_back(int8_t stored)
{
  int sends = s_sends;
  contact(OUT_OF_CONTACT_MS);
  tick();
  CHECK(s_sends == sends + 1 && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT);
  answer(NODE_TX_POWER_COPROC_DEFAULT);
  CHECK(features_get_node()->txPwrCoproc == stored && s_nv_writes == 0);   // NV is never written
  tick();
  CHECK(thread_bit());
}

// ---- Cases ----

static void test_a_setting_reaches_the_coprocessor(void)
{
  boot(-20, "POR");
  CHECK(s_sends == 1 && s_sent_dbm == -20);
  answer(-20);
  tick();
  CHECK(s_sends == 1);   // sent once a session
  write_setting(-6);
  tick();
  CHECK(s_sends == 2 && s_sent_dbm == -6);   // and on a change
  CHECK(!thread_bit());
}

static void test_a_short_silence_is_no_fallback(void)
{
  boot(-20, "POR");
  contact(OUT_OF_CONTACT_MS - 1000U);
  tick();
  tick();
  CHECK(s_sends == 1 && s_sent_dbm == -20 && !thread_bit());
}

static void test_out_of_contact_thread_falls_back(void)
{
  boot(-20, "POR");
  fall_back(-20);
}

static void test_the_same_setting_again_keeps_the_fallback(void)
{
  boot(-20, "POR");
  fall_back(-20);
  contact(0);                     // the gateway's write is contact
  write_setting(-20);   // the value it fell back from
  int sends = s_sends;
  tick();
  tick();
  CHECK(s_sends == sends && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT && thread_bit());
}

static void test_a_new_setting_ends_the_fallback(void)
{
  boot(-20, "POR");
  fall_back(-20);
  contact(0);
  write_setting(-6);
  int sends = s_sends;
  tick();
  CHECK(s_sends == sends + 1 && s_sent_dbm == -6);
  tick();
  CHECK(!thread_bit());
}

static void test_a_new_setting_still_out_of_contact_falls_back_again(void)
{
  boot(-20, "POR");
  fall_back(-20);
  write_setting(-6);   // at the console, the gateway still silent
  int sends = s_sends;
  tick();
  tick();
  CHECK(s_sends == sends && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT && thread_bit());
  // The fallback now holds from -6: a gateway write of -6 keeps it, another ends it.
  contact(0);
  tick();
  tick();
  CHECK(s_sends == sends && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT && thread_bit());
  write_setting(-12);
  tick();
  tick();
  CHECK(s_sent_dbm == -12 && !thread_bit());
}

static void test_a_fallback_boot_runs_the_default_until_a_new_setting(void)
{
  boot(-20, "SYSREQ (" TX_POWER_FALLBACK_REASON ")");
  CHECK(s_sends == 1 && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT);
  answer(NODE_TX_POWER_COPROC_DEFAULT);
  tick();
  CHECK(thread_bit());
  write_setting(-6);
  tick();
  CHECK(s_sends == 2 && s_sent_dbm == -6);
  tick();
  CHECK(!thread_bit());
}

static void test_a_power_at_the_default_never_falls_back(void)
{
  boot(NODE_TX_POWER_COPROC_DEFAULT, "SYSREQ (" TX_POWER_ESCALATION_REASON ": 3 h)");
  contact(OUT_OF_CONTACT_MS * 2U);
  tick();
  tick();
  CHECK(s_sends == 1 && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT && !thread_bit());
}

static void test_contact_on_either_clock_holds_the_fallback_off(void)
{
  boot(-20, "POR");
  s_update_age_ms = 0;   // advertisements heard, no request
  s_request_age_ms = OUT_OF_CONTACT_MS * 2U;
  tick();
  tick();
  CHECK(s_sends == 1 && s_sent_dbm == -20 && !thread_bit());
  s_update_age_ms = OUT_OF_CONTACT_MS * 2U;   // requests, no advertisement
  s_request_age_ms = 0;
  tick();
  tick();
  CHECK(s_sends == 1 && s_sent_dbm == -20 && !thread_bit());
}

static void test_each_session_gets_the_power(void)
{
  boot(-20, "POR");
  answer(-20);
  s_link_up = false;   // the coprocessor resets, forgetting its power
  s_on_session(false);
  tick();
  CHECK(s_sends == 1);
  s_link_up = true;
  s_on_session(true);
  CHECK(s_sends == 2 && s_sent_dbm == -20);
}

static void test_a_session_in_a_fallback_gets_the_default(void)
{
  boot(-20, "POR");
  fall_back(-20);
  int sends = s_sends;
  s_link_up = false;
  s_on_session(false);
  s_link_up = true;
  s_on_session(true);
  CHECK(s_sends == sends + 1 && s_sent_dbm == NODE_TX_POWER_COPROC_DEFAULT && thread_bit());
}

static void test_an_unanswered_power_is_sent_again(void)
{
  boot(-20, "POR");
  s_reply_cb(COPROC_LINK_E_TIMEOUT, NULL, s_reply_ctx);
  tick();
  CHECK(s_sends == 2 && s_sent_dbm == -20);
  answer(-20);
  tick();
  CHECK(s_sends == 2);
}

static void test_the_bit_waits_for_the_data_model(void)
{
  boot(-20, "POR");
  contact(OUT_OF_CONTACT_MS);
  tick();   // falls back
  s_dm_held = true;
  tick();
  CHECK(!thread_bit());
  s_dm_held = false;
  tick();
  CHECK(thread_bit());
}

static void test_the_bit_leaves_the_wisun_bit_alone(void)
{
  boot(-20, "POR");
  features_get_node()->txPwrFallback = NODE_TX_POWER_FALLBACK_MAIN;
  fall_back(-20);
  CHECK(features_get_node()->txPwrFallback == (NODE_TX_POWER_FALLBACK_MAIN | NODE_TX_POWER_FALLBACK_COPROC));
  contact(0);
  write_setting(-6);
  tick();
  tick();
  CHECK(features_get_node()->txPwrFallback == NODE_TX_POWER_FALLBACK_MAIN);
}

static int s_failures;

static void run(const char *name, void (*fn)(void))
{
  fflush(stdout);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    fn();
    exit(0);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "test_coproc_core: %s failed\n", name);
    s_failures++;
  }
}

static void test_a_sent_message_leaves_nothing_in_the_link_buffer(void)
{
  coproc_link_t link;
  uart_rpc_context_t rpc = { 0 };
  coproc_link_init(&link, &rpc);
  QCBOREncodeContext *e = coproc_link_begin(&link, "re");
  QCBOREncode_AddSZString(e, LINK_SECRET);
  CHECK(coproc_link_send(&link) == 0);
  CHECK(s_sent_secret);   // sent whole ...
  CHECK(memmem(link.buf, sizeof link.buf, LINK_SECRET, strlen(LINK_SECRET)) == NULL);   // ... then cleared
}

#define RUN(t) run(#t, t)

int main(void)
{
  RUN(test_a_setting_reaches_the_coprocessor);
  RUN(test_a_short_silence_is_no_fallback);
  RUN(test_out_of_contact_thread_falls_back);
  RUN(test_the_same_setting_again_keeps_the_fallback);
  RUN(test_a_new_setting_ends_the_fallback);
  RUN(test_a_new_setting_still_out_of_contact_falls_back_again);
  RUN(test_a_fallback_boot_runs_the_default_until_a_new_setting);
  RUN(test_a_power_at_the_default_never_falls_back);
  RUN(test_contact_on_either_clock_holds_the_fallback_off);
  RUN(test_each_session_gets_the_power);
  RUN(test_a_session_in_a_fallback_gets_the_default);
  RUN(test_an_unanswered_power_is_sent_again);
  RUN(test_the_bit_waits_for_the_data_model);
  RUN(test_the_bit_leaves_the_wisun_bit_alone);
  RUN(test_a_sent_message_leaves_nothing_in_the_link_buffer);
  if (s_failures) {
    printf("test_coproc_core: %d failure(s)\n", s_failures);
    return 1;
  }
  printf("test_coproc_core: all passed\n");
  return 0;
}
