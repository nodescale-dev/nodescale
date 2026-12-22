// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The application's listen in firmware/node/ble_core.c (ble_core.h), against
// the real file and the real coprocessor link client, with a fake coprocessor
// on the far end of the UART and AppMain's queue, the RTOS, the console and the
// VM stubbed. One thread plays every side: the test is the VM, and the
// semaphore's wait runs what the VM posted to AppMain and then the coprocessor.
//
// ble_core_listening() is what the coprocessor runs, as the core sees it: the
// coprocessor's last ble_state in the session, or its OK to a ble_listen since.
// The core asks (a look, every two seconds: here, each run of its periodic
// event) while the link is up and a listen is wanted or runs, or a listen or a
// stop had an answer other than OK and no look has been answered since, and at
// no other time. Every other answer (a refusal, the client's own E_TIMEOUT,
// E_STATE and E_NO_SPACE, a stale answer from before a new session) changes
// nothing until the next look, a new session clears it, and the core never
// sends a listen by itself: the application asks again. The release stops a
// listen that may run, and a look that sees one run with nothing wanting it
// sends the stop again.
//
// The fake coprocessor does what the real one does (svc_ble.c): its E_STATE to
// a listen drops the listen it ran, a scanner that does not start again for a
// scan drops it too, and its ble_state reports what runs.

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "ble_core.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "coproc_link_client.h"
#include "vm.h"

static int s_failures;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

static void coproc(void);

// ----------------------------------------------------------- AppMain

#define QUEUE_MAX 8
typedef struct {
  AppEventHandler_t fn;
  void *arg;
} event_t;
static event_t s_queue[QUEUE_MAX];
static int s_queued;
static PeriodicEventHandler_t s_periodic;   // the core's look, every two seconds

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (s_queued == QUEUE_MAX) {
    return false;
  }
  s_queue[s_queued++] = (event_t){ func, arg };
  return true;
}

// Only the bench scan's end, which no test runs.
void post_event_handler_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)func;
  (void)arg;
  (void)delay_ms;
  CHECK(false);
}

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  CHECK(s_periodic == NULL && period_ms == 2000);
  s_periodic = handler;
  return &s_periodic;
}

static void run_main(void)
{
  for (int i = 0; i < s_queued; i++) {
    s_queue[i].fn(s_queue[i].arg);
  }
  s_queued = 0;
}

static uint64_t s_now = 1000;
uint64_t get_system_time_ms(void) { return s_now; }
uint64_t core_uptime_ms(void) { return s_now; }

// ----------------------------------------------------------- the RTOS

static int s_mutex;
static int s_sem;
static int s_released;

uint32_t osKernelGetTickCount(void) { return 1000; }
uint32_t osKernelGetTickFreq(void) { return 1000; }
osMutexId_t osMutexNew(const osMutexAttr_t *attr) { (void)attr; return &s_mutex; }
osStatus_t osMutexAcquire(osMutexId_t m, uint32_t timeout) { (void)m; (void)timeout; return osOK; }
osStatus_t osMutexRelease(osMutexId_t m) { (void)m; return osOK; }

osSemaphoreId_t osSemaphoreNew(uint32_t max_count, uint32_t initial_count, const osSemaphoreAttr_t *attr)
{
  (void)max_count;
  (void)initial_count;
  (void)attr;
  return &s_sem;
}

// The VM's wait: AppMain and the coprocessor run meanwhile; no answer by its
// end is the VM's timeout.
osStatus_t osSemaphoreAcquire(osSemaphoreId_t sem, uint32_t timeout)
{
  (void)sem;
  (void)timeout;
  run_main();
  coproc();
  if (s_released == 0) {
    return osErrorTimeout;
  }
  s_released--;
  return osOK;
}

osStatus_t osSemaphoreRelease(osSemaphoreId_t sem)
{
  (void)sem;
  s_released++;
  return osOK;
}

// ------------------------------------------------- the UART and the coprocessor

static rpc_handler_t s_rx;
static uart_rpc_context_t s_rpc;

uart_rpc_context_t *uart_rpc_init(uart_hal_handle_t uart_handle, rpc_handler_t handler)
{
  s_rpc.uart_handle = uart_handle;
  s_rx = handler;
  return &s_rpc;
}

void uart_rpc_rx_poll(uart_rpc_context_t *context) { (void)context; }

// How the coprocessor treats a ble_listen.
enum {
  ANSWER,    // applies it unless s_status refuses it, and answers s_status
  LOST,      // applies it, and the answer is lost
  DEAF,      // never sees it
  HOLD,      // applies it, and answers when the test calls deliver()
};
static int s_mode;
static int s_status;
// How it answers a ble_state: as now (ANSWER), never (DEAF), or as one that
// predates ble_listen, with only the first six fields (OLD).
enum { OLD = HOLD + 1 };
static int s_state_mode;
static bool s_cop_listening;       // what the coprocessor runs
static int s_listens;              // ble_listen requests with UUIDs it was sent
static int s_stops;                // and without
static int s_looks;                // ble_state requests

#define INBOX_MAX 24
static struct {
  char name[16];
  int64_t id;
  int n_uuids;                     // a ble_listen's; -1 for any other request
} s_inbox[INBOX_MAX];
static int s_n_inbox;
static int64_t s_held_id;
static bool s_held_on;

// The main SoC's message: [name, [id, ...]].
void uart_send_packet(uart_hal_handle_t h, uint8_t *payload, size_t length)
{
  (void)h;
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, (UsefulBufC){ payload, length }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  UsefulBufC name;
  QCBORDecode_GetTextString(&d, &name);
  QCBORDecode_EnterArray(&d, NULL);
  int64_t id = 0;
  QCBORDecode_GetInt64(&d, &id);
  int n_uuids = -1;
  if (name.len == strlen(COPROC_LINK_BLE_LISTEN) && memcmp(name.ptr, COPROC_LINK_BLE_LISTEN, name.len) == 0) {
    QCBORItem uuids;
    QCBORDecode_EnterArray(&d, &uuids);
    n_uuids = uuids.val.uCount;
    QCBORDecode_ExitArray(&d);
    if (n_uuids != 0) {
      s_listens++;
    } else {
      s_stops++;
    }
  }
  CHECK(QCBORDecode_GetError(&d) == QCBOR_SUCCESS);
  CHECK(s_n_inbox < INBOX_MAX && name.len < sizeof s_inbox[0].name);
  if (s_n_inbox < INBOX_MAX && name.len < sizeof s_inbox[0].name) {
    memcpy(s_inbox[s_n_inbox].name, name.ptr, name.len);
    s_inbox[s_n_inbox].name[name.len] = '\0';
    s_inbox[s_n_inbox].id = id;
    s_inbox[s_n_inbox].n_uuids = n_uuids;
    s_n_inbox++;
  }
}

// What a reply carries after its status.
enum { NO_FIELDS, HELLO_FIELDS, STATE_FIELDS, OLD_STATE_FIELDS };

// A message from the coprocessor, as uart_rpc hands it to the client.
static void to_main(const char *name, int64_t id, int64_t status, int fields)
{
  uint8_t buf[96];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ buf, sizeof buf });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, name);
  QCBOREncode_OpenArray(&e);
  if (id != 0) {
    QCBOREncode_AddInt64(&e, id);
    QCBOREncode_AddInt64(&e, status);
  }
  if (fields == HELLO_FIELDS) {
    static const uint8_t eui[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    QCBOREncode_AddDouble(&e, 1.0);
    QCBOREncode_AddBytes(&e, (UsefulBufC){ eui, sizeof eui });
    QCBOREncode_AddUInt64(&e, 5);
    QCBOREncode_AddUInt64(&e, 0);
  } else if (fields != NO_FIELDS) {
    QCBOREncode_AddBool(&e, s_cop_listening);   // scanning
    QCBOREncode_AddBool(&e, false);             // advertising
    for (int i = 0; i < 4; i++) {
      QCBOREncode_AddUInt64(&e, 7);             // the scan's counts
    }
    if (fields == STATE_FIELDS) {
      QCBOREncode_AddBool(&e, s_cop_listening);
      for (int i = 0; i < 3; i++) {
        QCBOREncode_AddUInt64(&e, 3);           // the listen's counts
      }
    }
  }
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC out;
  CHECK(QCBOREncode_Finish(&e, &out) == QCBOR_SUCCESS);
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, out, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  UsefulBufC cmd;
  QCBORDecode_GetTextString(&d, &cmd);
  s_rx(name, &d);
}

static void reply(int64_t id, int64_t status)
{
  to_main(COPROC_LINK_REPLY, id, status, NO_FIELDS);
}

// The coprocessor handles what it was sent, in order, and what that sends.
static void coproc(void)
{
  for (int i = 0; i < s_n_inbox; i++) {
    int64_t id = s_inbox[i].id;
    int n_uuids = s_inbox[i].n_uuids;
    if (strcmp(s_inbox[i].name, COPROC_LINK_HELLO) == 0) {
      s_cop_listening = false;   // hello resets its BLE client
      to_main(COPROC_LINK_REPLY, id, COPROC_LINK_OK, HELLO_FIELDS);
    } else if (strcmp(s_inbox[i].name, COPROC_LINK_BLE_STATE) == 0) {
      s_looks++;
      if (s_state_mode != DEAF) {
        to_main(COPROC_LINK_REPLY, id, COPROC_LINK_OK, s_state_mode == OLD ? OLD_STATE_FIELDS : STATE_FIELDS);
      }
    } else if (n_uuids < 0) {
      // a ping's fields are optional to the client; anything else: OK
      reply(id, COPROC_LINK_OK);
    } else if (s_mode != DEAF) {
      if (s_mode != ANSWER || s_status == COPROC_LINK_OK) {
        s_cop_listening = n_uuids != 0;
      } else if (s_status == COPROC_LINK_E_STATE) {
        s_cop_listening = false;   // its scanner did not start: the listen is dropped
      }
      if (s_mode == ANSWER) {
        reply(id, s_status);
      } else if (s_mode == HOLD) {
        s_held_id = id;
        s_held_on = n_uuids != 0;
      }
    }
  }
  s_n_inbox = 0;
}

static void deliver(int64_t status)
{
  reply(s_held_id, status);
}

// The coprocessor resets: its boot event ends the session, and the client's
// next hello starts another.
static void coproc_boot(void)
{
  s_cop_listening = false;
  to_main(COPROC_LINK_BOOT, 0, 0, NO_FIELDS);
}

// Time passes: the client's tick runs (its timeouts, hello and ping), and the
// coprocessor answers.
static void advance(uint32_t ms)
{
  s_now += ms;
  coproc_link_client_poll();
  coproc();
  run_main();
  coproc();
}

static void session(void)
{
  coproc_boot();
  advance(100);
  CHECK(coproc_link_client_up());
}

// ---------------------------------------------------- the console and the VM

void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  (void)name;
  (void)fn;
  (void)help;
}
uint32_t cli_defer(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
void cli_reply(uint32_t seq, const char *text) { (void)seq; (void)text; }
void vm_post_ble(void) {}

// ------------------------------------------------------------------ tests


static const ble_listen_cfg_t BTHOME = { .uuids = { 0xFCD2 }, .n_uuids = 1, .duty_pct = 25, .window_ms = 1000 };
static const ble_listen_cfg_t OFF = { .n_uuids = 0 };

// Past the client's request timeout: what still waits gets E_TIMEOUT.
static void time_out(void)
{
  advance(COPROC_LINK_CLIENT_TIMEOUT_MS + 100);
  s_released = 0;   // the late answer's wake, which the VM no longer waits for
}

// Two seconds on, the core's periodic event: true when it looked, and the
// coprocessor has answered.
static bool look(void)
{
  int looks = s_looks;
  if (s_periodic != NULL) {
    s_periodic(NULL);
  }
  coproc();
  return s_looks == looks + 1;
}

// Each test starts with a session up, the coprocessor answering OK, nothing
// running, no look due and the counts at zero.
static void reset(void)
{
  s_mode = ANSWER;
  s_state_mode = ANSWER;
  s_status = COPROC_LINK_OK;
  if (coproc_link_client_suspended()) {
    coproc_link_client_resume();
  }
  ble_core_release();
  run_main();
  coproc();
  time_out();
  session();
  s_listens = 0;
  s_stops = 0;
  s_looks = 0;
  s_released = 0;
  CHECK(!ble_core_listening() && !s_cop_listening && !look());
}

static void test_ok_to_a_listen_and_to_a_stop(void)
{
  reset();
  CHECK(!ble_core_listening());
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(ble_core_listening() && s_cop_listening);
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);   // the same again: still on
  CHECK(ble_core_listening() && s_listens == 2);
  CHECK(look() && ble_core_listening());
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_OK);
  CHECK(!ble_core_listening() && !s_cop_listening && s_stops == 1);
}

// The core looks every two seconds while a listen is wanted or runs, and
// stops looking once neither holds.
static void test_looks_only_while_a_listen_is_wanted_or_runs(void)
{
  reset();
  CHECK(!look());
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(look() && look());
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_OK);
  CHECK(!look() && !look());   // nothing wanted, nothing runs: no more looks
  CHECK(s_looks == 2 && s_stops == 1);
}

// A coprocessor that predates ble_listen answers ble_state with six fields:
// no listen runs.
static void test_an_old_coprocessors_state_reads_as_not_listening(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_state_mode = OLD;
  CHECK(look() && !ble_core_listening());
  s_state_mode = ANSWER;
  CHECK(look() && ble_core_listening());
}

// A look that is not answered changes nothing; the next one tells.
static void test_a_look_that_fails_changes_nothing(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_state_mode = DEAF;
  CHECK(look());
  time_out();
  CHECK(ble_core_listening());
  s_cop_listening = false;
  CHECK(look());
  time_out();
  CHECK(ble_core_listening());
  s_state_mode = ANSWER;
  CHECK(look() && !ble_core_listening());
}

static void test_a_new_session_clears_it_and_nothing_is_replayed(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  coproc_boot();
  CHECK(!coproc_link_client_up() && !ble_core_listening());   // session down
  CHECK(!look());                                             // no look while the link is down
  advance(100);
  CHECK(coproc_link_client_up() && !ble_core_listening());    // the new session's coprocessor runs none
  CHECK(s_listens == 1);                                      // and the core sends none
  CHECK(look() && !ble_core_listening());                     // looking again: wanted
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);      // the application asks again
  CHECK(ble_core_listening() && s_cop_listening);
}

static void test_a_refusal_changes_nothing_until_the_look(void)
{
  reset();
  s_status = COPROC_LINK_E_UNKNOWN;   // a coprocessor too old to know ble_listen
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_UNKNOWN);
  CHECK(!ble_core_listening());
  session();
  session();
  CHECK(s_listens == 1);              // nothing sent by itself
  s_status = COPROC_LINK_OK;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);   // not dropped: asked again, accepted
  CHECK(ble_core_listening());
}

// The coprocessor's E_STATE to a listen while one runs: its scanner did not
// start, and it dropped the listen. The next look shows it.
static void test_e_state_to_a_listen_while_one_runs(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_status = COPROC_LINK_E_STATE;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_STATE);
  CHECK(ble_core_listening() && !s_cop_listening);   // the answer alone changes nothing
  CHECK(look() && !ble_core_listening());
  s_status = COPROC_LINK_OK;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);   // the application asks again
  CHECK(ble_core_listening() && s_cop_listening);
}

// A scan whose scanner does not start again drops the listen; the scan is
// still answered OK. The next look shows it.
static void test_a_scanner_that_does_not_restart_for_a_scan(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_cop_listening = false;
  CHECK(look() && !ble_core_listening() && s_stops == 0);
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(look() && ble_core_listening());
}

static void test_a_listen_with_the_link_down_is_not_held(void)
{
  reset();
  coproc_boot();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_STATE);
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_OK);   // a new session starts with none
  CHECK(s_listens == 0 && s_stops == 0 && !look());
  advance(100);
  CHECK(coproc_link_client_up() && !ble_core_listening() && s_listens == 0);
}

// A listen applied with its answer lost: the next look shows it runs. While
// the application still wants it nothing more is sent; once it asks for none,
// the stop goes.
static void test_a_listen_whose_answer_is_lost(void)
{
  reset();
  s_mode = DEAF;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);   // the VM gave up waiting
  time_out();                                                     // and then the client did
  CHECK(!ble_core_listening() && look() && !ble_core_listening());
  s_mode = LOST;                      // applied, and the answer lost
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);
  time_out();
  CHECK(!ble_core_listening() && s_cop_listening);   // it runs; the answer was lost
  CHECK(look() && ble_core_listening() && s_stops == 0);
  s_mode = ANSWER;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_OK);
  CHECK(!ble_core_listening() && !s_cop_listening);
}

// A stop applied with its answer lost: the next look shows none runs, and an
// application that wants the listen again sends it.
static void test_a_stop_whose_answer_is_lost(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_mode = LOST;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_TIMEOUT);
  time_out();
  CHECK(ble_core_listening() && !s_cop_listening);
  CHECK(look() && !ble_core_listening());
  CHECK(!look());   // nothing wanted, nothing runs
  s_mode = ANSWER;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(ble_core_listening() && s_cop_listening);
}

// A stop that never reached the coprocessor: the look sees the listen run with
// nothing wanting it, and the core sends the stop again.
static void test_a_stop_that_never_lands_is_sent_again_by_the_look(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_mode = DEAF;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_TIMEOUT);
  time_out();
  CHECK(ble_core_listening() && s_cop_listening && s_stops == 1);
  s_mode = ANSWER;
  CHECK(look() && s_stops == 2 && !ble_core_listening() && !s_cop_listening);
  CHECK(!look());
}

// A listen applied with its answer lost, then a stop the coprocessor never
// saw, before any look: nothing is wanted and the core believes nothing runs,
// but the coprocessor listens. The core keeps looking, sees the listen, and
// stops it.
static void test_a_lost_listen_then_a_lost_stop(void)
{
  reset();
  s_mode = LOST;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);
  time_out();
  CHECK(!ble_core_listening() && s_cop_listening);
  s_mode = DEAF;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_TIMEOUT);
  time_out();
  CHECK(!ble_core_listening() && s_cop_listening && s_stops == 1);
  s_mode = ANSWER;
  CHECK(look() && s_stops == 2 && !ble_core_listening() && !s_cop_listening);
  CHECK(!look());
}

// While a listen or a stop not answered OK leaves it unsure, the core looks,
// however many looks go unanswered, until one is answered.
static void test_looks_while_unsure_until_a_look_is_answered(void)
{
  reset();
  s_status = COPROC_LINK_E_UNKNOWN;   // a coprocessor that refuses both
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_UNKNOWN);
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_UNKNOWN);
  s_state_mode = DEAF;
  for (int i = 0; i < 3; i++) {
    CHECK(look());
    time_out();
  }
  s_state_mode = OLD;
  CHECK(look() && !ble_core_listening());
  CHECK(!look() && s_stops == 1);
}

// The link client's own E_STATE: suspended for the coprocessor's bootloader,
// it fails what waits. The listen is not dropped: after the session that
// follows, asked again, it runs.
static void test_the_clients_e_state(void)
{
  reset();
  s_mode = DEAF;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);
  coproc_link_client_suspend();       // fails the waiting listen with E_STATE
  CHECK(!ble_core_listening());
  CHECK(!look()); // no look while suspended
  s_released = 0;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_STATE);   // suspended: the link is down
  coproc_link_client_resume();
  s_mode = ANSWER;
  advance(100);
  CHECK(coproc_link_client_up() && !ble_core_listening());
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(ble_core_listening());
}

// The link client's own E_NO_SPACE: its request table is full. Neither a
// listen, a stop nor a look it could not send changes what the core reports.
static void test_the_clients_e_no_space(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  int held = 0;
  while (coproc_link_client_request("hold", NULL, NULL, 0) != NULL) {
    (void)coproc_link_client_send();   // the coprocessor does not answer "hold"
    held++;
  }
  CHECK(held > 0);
  s_n_inbox = 0;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_NO_SPACE);
  CHECK(ble_core_listening() && s_cop_listening && s_stops == 0);
  CHECK(!look() && ble_core_listening());
  time_out();                         // the table empties
  CHECK(look() && s_stops == 1 && !ble_core_listening() && !s_cop_listening);   // seen running, stopped
  while (coproc_link_client_request("hold", NULL, NULL, 0) != NULL) {
    (void)coproc_link_client_send();
  }
  s_n_inbox = 0;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_NO_SPACE);
  CHECK(!ble_core_listening() && s_listens == 1);
  time_out();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(ble_core_listening());
}

// A stop from the last session, still waiting when the coprocessor reset,
// times out after the new session's listen was accepted: that listen stands.
static void test_a_stale_answer_after_a_new_session(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_mode = DEAF;
  CHECK(ble_core_set_listen(&OFF) == COPROC_LINK_E_TIMEOUT);
  session();
  s_mode = ANSWER;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(ble_core_listening());
  time_out();                         // the old stop's E_TIMEOUT
  CHECK(ble_core_listening() && s_cop_listening);
}

// An OK that arrives once the session has ended is not believed: the next
// session's hello stops whatever it answered.
static void test_an_ok_with_the_session_down(void)
{
  reset();
  s_mode = HOLD;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);
  coproc_boot();
  deliver(COPROC_LINK_OK);
  s_released = 0;
  CHECK(!ble_core_listening());
  s_mode = ANSWER;
  advance(100);
  CHECK(coproc_link_client_up() && !ble_core_listening() && !s_cop_listening);
}

static void test_release_stops(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  ble_core_release();
  run_main();
  coproc();
  CHECK(!ble_core_listening() && !s_cop_listening && s_stops == 1);
  CHECK(!look());
}

// The release's stop is not answered: the looks send it again while the
// listen runs, and stop once it does not.
static void test_release_sends_the_stop_again_while_the_listen_runs(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_mode = DEAF;
  ble_core_release();
  run_main();
  coproc();
  time_out();                          // the stop is not answered
  CHECK(ble_core_listening() && s_cop_listening && s_stops == 1);
  CHECK(look() && s_stops == 2);       // seen running: again, not answered
  time_out();
  s_mode = LOST;
  CHECK(look() && s_stops == 3 && !s_cop_listening);   // again: applied, answer lost
  time_out();
  CHECK(ble_core_listening());
  CHECK(look() && !ble_core_listening() && s_stops == 3);   // seen stopped
  CHECK(!look());
}

// The stop at release goes out even while the listen waits for its answer.
static void test_release_stops_a_listen_waiting_for_its_answer(void)
{
  reset();
  s_mode = HOLD;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_E_TIMEOUT);
  s_released = 0;
  s_mode = ANSWER;
  ble_core_release();
  run_main();
  deliver(COPROC_LINK_OK);             // the listen's answer, then the stop's
  coproc();
  CHECK(!ble_core_listening() && !s_cop_listening && s_stops == 1);
}

// While the application wants a listen again, a look does not stop it.
static void test_the_stop_is_not_resent_once_the_application_listens(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  s_mode = DEAF;
  ble_core_release();
  run_main();
  coproc();
  time_out();
  s_mode = ANSWER;
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  CHECK(look() && ble_core_listening() && s_cop_listening && s_stops == 1);
}

static void test_release_with_the_link_down_sends_nothing(void)
{
  reset();
  CHECK(ble_core_set_listen(&BTHOME) == COPROC_LINK_OK);
  coproc_boot();
  ble_core_release();
  run_main();
  CHECK(s_stops == 0 && !look());
  advance(100);
  CHECK(coproc_link_client_up() && !ble_core_listening() && !s_cop_listening);
}

int main(void)
{
  coproc_link_client_init(NULL);
  ble_core_init();

  test_ok_to_a_listen_and_to_a_stop();
  test_looks_only_while_a_listen_is_wanted_or_runs();
  test_an_old_coprocessors_state_reads_as_not_listening();
  test_a_look_that_fails_changes_nothing();
  test_a_new_session_clears_it_and_nothing_is_replayed();
  test_a_refusal_changes_nothing_until_the_look();
  test_e_state_to_a_listen_while_one_runs();
  test_a_scanner_that_does_not_restart_for_a_scan();
  test_a_listen_with_the_link_down_is_not_held();
  test_a_listen_whose_answer_is_lost();
  test_a_stop_whose_answer_is_lost();
  test_a_stop_that_never_lands_is_sent_again_by_the_look();
  test_a_lost_listen_then_a_lost_stop();
  test_looks_while_unsure_until_a_look_is_answered();
  test_the_clients_e_state();
  test_the_clients_e_no_space();
  test_a_stale_answer_after_a_new_session();
  test_an_ok_with_the_session_down();
  test_release_stops();
  test_release_sends_the_stop_again_while_the_listen_runs();
  test_release_stops_a_listen_waiting_for_its_answer();
  test_the_stop_is_not_resent_once_the_application_listens();
  test_release_with_the_link_down_sends_nothing();

  CHECK(s_queued == 0);
  if (s_failures != 0) {
    printf("test_ble_core_listen: %d failed\n", s_failures);
    return 1;
  }
  printf("test_ble_core_listen: ok\n");
  return 0;
}
