// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The header port's requests that do not wait (port_core.h,
// port_core_vm_start() and the calls after it, behind nodescale.port.call_async),
// against firmware/node/port_core.c with the coprocessor link client, AppMain's queue,
// the RTOS and the VM stubbed. One thread plays both sides: the test is the
// VM, and run_main() runs what the VM posted to AppMain.
//
// It checks that a reply reaches the request that sent it and wakes the VM,
// that a reply or a send for a request the VM forgot is dropped even when the
// slot has a new request, that failures (port closed, timeout, AppMain's queue
// full) finish the request, that release frees every slot, and that the slot
// lock is never taken twice or left held.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "coproc_link_client.h"
#include "port_core.h"
#include "vm.h"

static int s_failures;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

// ----------------------------------------------------------- the RTOS

static uint64_t s_now_ms = 1000;
static int s_locks_held;
static int s_lock_errors;
static int s_mutex_objs[4];
static int s_mutexes;
static osTimerFunc_t s_timer_fn;
static int s_timer_obj;

uint32_t osKernelGetTickCount(void) { return (uint32_t)s_now_ms; }
uint32_t osKernelGetTickFreq(void) { return 1000; }

osMutexId_t osMutexNew(const osMutexAttr_t *attr)
{
  (void)attr;
  return &s_mutex_objs[s_mutexes++];
}

osStatus_t osMutexAcquire(osMutexId_t mutex, uint32_t timeout)
{
  (void)timeout;
  int *held = mutex;
  if (*held) {
    s_lock_errors++;   // one thread: a second take would deadlock on the device
  }
  *held = 1;
  s_locks_held++;
  return osOK;
}

osStatus_t osMutexRelease(osMutexId_t mutex)
{
  int *held = mutex;
  if (!*held) {
    s_lock_errors++;
  }
  *held = 0;
  s_locks_held--;
  return osOK;
}

osSemaphoreId_t osSemaphoreNew(uint32_t max_count, uint32_t initial_count, const osSemaphoreAttr_t *attr)
{
  (void)max_count;
  (void)initial_count;
  (void)attr;
  static int sem;
  return &sem;
}

osStatus_t osSemaphoreAcquire(osSemaphoreId_t semaphore, uint32_t timeout)
{
  (void)semaphore;
  (void)timeout;
  return osErrorTimeout;
}

osStatus_t osSemaphoreRelease(osSemaphoreId_t semaphore)
{
  (void)semaphore;
  return osOK;
}

osTimerId_t osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument, const osTimerAttr_t *attr)
{
  (void)type;
  (void)argument;
  (void)attr;
  s_timer_fn = func;
  return &s_timer_obj;
}

// The one-shot timer as Micrium OS's CMSIS layer runs it on the node: a start
// is sl_sleeptimer_start_timer(), which refuses a timer already running
// (osErrorResource), so aiming a running timer elsewhere needs a stop first.
static bool s_timer_running;
static uint64_t s_timer_due_ms;

osStatus_t osTimerStart(osTimerId_t timer, uint32_t ticks)
{
  (void)timer;
  if (ticks == 0 || s_timer_running) {
    return s_timer_running ? osErrorResource : osErrorParameter;
  }
  s_timer_running = true;
  s_timer_due_ms = s_now_ms + ticks;   // 1000 ticks a second
  return osOK;
}

osStatus_t osTimerStop(osTimerId_t timer)
{
  (void)timer;
  if (!s_timer_running) {
    return osErrorResource;
  }
  s_timer_running = false;
  return osOK;
}

uint32_t osTimerIsRunning(osTimerId_t timer)
{
  (void)timer;
  return s_timer_running ? 1u : 0u;
}

// The timer task: the timer fires once it is due.
static void timer_task(void)
{
  if (s_timer_running && s_now_ms >= s_timer_due_ms) {
    s_timer_running = false;
    s_timer_fn(NULL);
  }
}

// ------------------------------------------------------------ AppMain

#define QUEUE_MAX 16
static struct {
  AppEventHandler_t fn;
  void *arg;
} s_queue[QUEUE_MAX];
static int s_queued;
static bool s_queue_full;   // the test fills AppMain's queue

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (s_queue_full || s_queued == QUEUE_MAX) {
    return false;
  }
  s_queue[s_queued].fn = func;
  s_queue[s_queued].arg = arg;
  s_queued++;
  return true;
}

void post_event_sure(app_sure_t *place, AppEventHandler_t func, void *arg)
{
  (void)place;
  CHECK(post_event_handler(func, arg));
}

uint64_t get_system_time_ms(void) { return s_now_ms; }
uint64_t core_uptime_ms(void) { return s_now_ms; }   // the log ring's clock

static void run_main(void)
{
  for (int i = 0; i < s_queued; i++) {
    s_queue[i].fn(s_queue[i].arg);
  }
  s_queued = 0;
}

// ------------------------------------------------------- the coprocessor link

static bool s_link_up;
static coproc_link_event_cb_t s_port_rx;
static coproc_link_session_cb_t s_on_session;
static uint8_t s_tx_buf[COPROC_LINK_PORT_MAX + 64];
static QCBOREncodeContext s_tx;
static int s_sent;   // port_send messages
static uint8_t s_last_sent[COPROC_LINK_PORT_MAX];
static size_t s_last_sent_len;

bool coproc_link_client_up(void) { return s_link_up; }

void coproc_link_client_on_event(const char *name, coproc_link_event_cb_t cb)
{
  if (strcmp(name, COPROC_LINK_PORT_RX) == 0) {
    s_port_rx = cb;
  }
}

void coproc_link_client_on_session(coproc_link_session_cb_t cb) { s_on_session = cb; }

QCBOREncodeContext *coproc_link_client_request(const char *name, coproc_link_reply_cb_t cb, void *ctx, uint32_t timeout_ms)
{
  (void)name;
  (void)cb;
  (void)ctx;
  (void)timeout_ms;
  return NULL;   // the port's own requests (open, close, state) are not under test
}

QCBOREncodeContext *coproc_link_client_message(const char *name)
{
  CHECK(strcmp(name, COPROC_LINK_PORT_SEND) == 0);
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
  UsefulBufC frame = coproc_link_get_bytes(&d);
  CHECK(QCBORDecode_GetError(&d) == QCBOR_SUCCESS);
  memcpy(s_last_sent, frame.ptr, frame.len);
  s_last_sent_len = frame.len;
  s_sent++;
  return 0;
}

void uart_send_packet(uart_hal_handle_t uart_handle, uint8_t *payload, size_t length)
{
  (void)uart_handle;
  (void)payload;
  (void)length;
}

// --------------------------------------------------- the CLI and the VM

static int s_wakes;

void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  (void)name;
  (void)fn;
  (void)help;
}

uint32_t cli_defer(uint32_t timeout_ms)
{
  (void)timeout_ms;
  return 1;
}

void cli_reply(uint32_t seq, const char *text)
{
  (void)seq;
  (void)text;
}

void vm_wake(void) { s_wakes++; }
void vm_post_port(void) {}

// ------------------------------------------------------------ frames

// Request ["name", [id, arg]] into @p out; its length.
static size_t request(uint8_t *out, size_t cap, const char *name, int64_t id, int64_t arg)
{
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ out, cap });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, name);
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddInt64(&e, id);
  QCBOREncode_AddInt64(&e, arg);
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC done;
  CHECK(QCBOREncode_Finish(&e, &done) == QCBOR_SUCCESS);
  return done.len;
}

// The board answers request @p id with ["re", [id, 0, value]]: the
// coprocessor's port_rx event, as the link client hands it to port_core.
static void board_replies(int64_t id, int64_t value)
{
  uint8_t frame[64];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ frame, sizeof frame });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, COPROC_LINK_REPLY);
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddInt64(&e, id);
  QCBOREncode_AddInt64(&e, 0);
  QCBOREncode_AddInt64(&e, value);
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC reply;
  CHECK(QCBOREncode_Finish(&e, &reply) == QCBOR_SUCCESS);

  uint8_t event[96];
  QCBOREncode_Init(&e, (UsefulBuf){ event, sizeof event });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddSZString(&e, COPROC_LINK_PORT_RX);
  QCBOREncode_OpenArray(&e);
  QCBOREncode_AddBytes(&e, reply);
  QCBOREncode_CloseArray(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC out;
  CHECK(QCBOREncode_Finish(&e, &out) == QCBOR_SUCCESS);

  QCBORDecodeContext d;
  QCBORDecode_Init(&d, out, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  char name[16];
  coproc_link_get_text(&d, name, sizeof name);
  coproc_link_args_enter(&d);
  s_port_rx(&d);
}

// The value in reply ["re", [id, 0, value]], or -1.
static int64_t reply_value(const uint8_t *reply, size_t len, int64_t id)
{
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, (UsefulBufC){ reply, len }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  char name[8];
  coproc_link_get_text(&d, name, sizeof name);
  coproc_link_args_enter(&d);
  int64_t got_id = coproc_link_get_int(&d);
  int64_t status = coproc_link_get_int(&d);
  int64_t value = coproc_link_get_int(&d);
  if (QCBORDecode_GetError(&d) != QCBOR_SUCCESS || strcmp(name, COPROC_LINK_REPLY) != 0 || got_id != id || status != 0) {
    return -1;
  }
  return value;
}

// ------------------------------------------------------------- tests

static uint8_t s_msg[64];
static uint8_t s_reply[COPROC_LINK_PORT_MAX];

// Start request ["ping", [id, arg]]; its handle.
static uint32_t start(int64_t id, int64_t arg, uint32_t timeout_ms, int expect)
{
  size_t len = request(s_msg, sizeof s_msg, "ping", id, arg);
  uint32_t handle = 0xFFFFFFFFu;
  CHECK(port_core_vm_start(s_msg, len, timeout_ms, &handle) == expect);
  return handle;
}

static void test_port_closed(void)
{
  int wakes = s_wakes;
  uint32_t h = start(1, 0, 0, COPROC_LINK_OK);
  CHECK(!port_core_vm_done(h));
  run_main();
  CHECK(s_sent == 0);
  CHECK(port_core_vm_done(h));
  CHECK(s_wakes == wakes + 1);
  size_t n = 0;
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_STATE);
  port_core_vm_forget(h);
  CHECK(!port_core_vm_done(h));
}

static void open_port(void)
{
  port_core_open(PORT_CORE_DEFAULT_BAUD, NULL, NULL);   // link down: opened when it comes up
  s_link_up = true;
}

static void test_reply(void)
{
  int wakes = s_wakes;
  int sent = s_sent;
  uint32_t h = start(10, 7, 0, COPROC_LINK_OK);
  size_t n = 0;
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_STATE);   // not done
  CHECK(s_sent == sent);   // AppMain sends it, not the VM
  run_main();
  CHECK(s_sent == sent + 1);
  CHECK(s_last_sent_len == request(s_msg, sizeof s_msg, "ping", 10, 7));
  CHECK(memcmp(s_last_sent, s_msg, s_last_sent_len) == 0);
  CHECK(!port_core_vm_done(h));
  CHECK(s_wakes == wakes);

  board_replies(10, 4242);
  CHECK(port_core_vm_done(h));
  CHECK(s_wakes == wakes + 1);
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK);
  CHECK(reply_value(s_reply, n, 10) == 4242);
  // Taking it again gives the same, until forgotten.
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK);
  port_core_vm_forget(h);
  CHECK(!port_core_vm_done(h));
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_STATE);
}

// Two at once, answered out of order; a third waits for a slot.
static void test_two_and_full(void)
{
  uint32_t a = start(20, 1, 0, COPROC_LINK_OK);
  uint32_t b = start(21, 2, 0, COPROC_LINK_OK);
  CHECK(a != b);
  (void)start(22, 3, 0, COPROC_LINK_E_NO_SPACE);
  run_main();
  board_replies(21, 2100);
  CHECK(!port_core_vm_done(a));
  CHECK(port_core_vm_done(b));
  board_replies(20, 2000);
  size_t n = 0;
  CHECK(port_core_vm_result(a, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK && reply_value(s_reply, n, 20) == 2000);
  CHECK(port_core_vm_result(b, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK && reply_value(s_reply, n, 21) == 2100);
  port_core_vm_forget(a);
  uint32_t c = start(22, 3, 0, COPROC_LINK_OK);   // a's slot is free again
  CHECK(c != a);
  port_core_vm_forget(b);
  port_core_vm_forget(c);
  run_main();   // c was forgotten before AppMain took it: nothing is sent
}

// A reply for a request the VM forgot is dropped, even when its slot holds a
// new request by then, and wakes nothing.
static void test_forgotten_reply(void)
{
  uint32_t old = start(30, 0, 0, COPROC_LINK_OK);
  run_main();
  port_core_vm_forget(old);
  uint32_t now = start(31, 0, 0, COPROC_LINK_OK);
  CHECK((now & 0xFFu) == (old & 0xFFu));   // the same slot
  CHECK(now != old);
  run_main();
  int wakes = s_wakes;
  board_replies(30, 3000);
  CHECK(s_wakes == wakes);
  CHECK(!port_core_vm_done(now));
  CHECK(!port_core_vm_done(old));
  board_replies(31, 3100);
  size_t n = 0;
  CHECK(port_core_vm_result(now, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK && reply_value(s_reply, n, 31) == 3100);
  CHECK(port_core_vm_result(old, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_STATE);
  port_core_vm_forget(now);
}

// A request forgotten before AppMain sends it is never sent; the request that
// took its slot meanwhile is sent once.
static void test_forgotten_before_send(void)
{
  int sent = s_sent;
  uint32_t old = start(40, 0, 0, COPROC_LINK_OK);
  port_core_vm_forget(old);
  uint32_t now = start(41, 5, 0, COPROC_LINK_OK);
  run_main();
  CHECK(s_sent == sent + 1);
  CHECK(s_last_sent_len == request(s_msg, sizeof s_msg, "ping", 41, 5));
  CHECK(memcmp(s_last_sent, s_msg, s_last_sent_len) == 0);
  board_replies(41, 1);
  CHECK(port_core_vm_done(now));
  port_core_vm_forget(now);
}

static void test_timeout(void)
{
  uint32_t h = start(50, 0, 30, COPROC_LINK_OK);
  run_main();
  s_now_ms += 29;
  s_timer_fn(NULL);   // early: the timer task posts expire_now(), which finds nothing due
  run_main();
  CHECK(!port_core_vm_done(h));
  s_now_ms += 1;
  timer_task();
  run_main();
  CHECK(port_core_vm_done(h));
  size_t n = 0;
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_TIMEOUT);
  int wakes = s_wakes;
  board_replies(50, 1);   // too late: a stray
  CHECK(s_wakes == wakes);
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_TIMEOUT);
  port_core_vm_forget(h);
}

// A request sent while the timer still runs for an earlier one's deadline
// (answered, so nothing is due then) times out at its own, shorter deadline.
// Were the timer left aimed at the old deadline and the new start refused, a
// 1 ms request after an answered 1000 ms one would wait 38 ms for its reply
// instead.
static void test_timeout_after_an_answered_request(void)
{
  uint32_t a = start(80, 0, 1000, COPROC_LINK_OK);
  run_main();
  board_replies(80, 1);
  CHECK(port_core_vm_done(a));
  port_core_vm_forget(a);
  uint32_t b = start(81, 0, 5, COPROC_LINK_OK);
  run_main();
  s_now_ms += 5;
  timer_task();
  run_main();
  CHECK(port_core_vm_done(b));
  size_t n = 0;
  CHECK(port_core_vm_result(b, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_TIMEOUT);
  port_core_vm_forget(b);
  s_now_ms += 1000;
  timer_task();   // the old deadline, if the timer still held it: nothing is due
  run_main();
}

// AppMain's queue is full: the request is not started and keeps no slot.
static void test_queue_full(void)
{
  s_queue_full = true;
  (void)start(60, 0, 0, COPROC_LINK_E_NO_SPACE);
  (void)start(61, 0, 0, COPROC_LINK_E_NO_SPACE);
  s_queue_full = false;
  uint32_t a = start(62, 0, 0, COPROC_LINK_OK);
  uint32_t b = start(63, 0, 0, COPROC_LINK_OK);
  run_main();
  board_replies(62, 0);
  board_replies(63, 0);
  port_core_vm_forget(a);
  port_core_vm_forget(b);
}

// The link drops: every request waiting fails with E_STATE.
static void test_link_down(void)
{
  uint32_t h = start(70, 0, 0, COPROC_LINK_OK);
  run_main();
  s_on_session(false);
  CHECK(port_core_vm_done(h));
  size_t n = 0;
  CHECK(port_core_vm_result(h, s_reply, sizeof s_reply, &n) == COPROC_LINK_E_STATE);
  port_core_vm_forget(h);
}

// The VM restarts: its slots are freed, and the old requests' replies dropped.
static void test_release(void)
{
  uint32_t a = start(80, 0, 0, COPROC_LINK_OK);
  uint32_t b = start(81, 0, 0, COPROC_LINK_OK);
  run_main();
  port_core_release();
  CHECK(!port_core_vm_done(a));
  CHECK(!port_core_vm_done(b));
  int wakes = s_wakes;
  board_replies(80, 0);
  board_replies(81, 0);
  CHECK(s_wakes == wakes);
  uint32_t c = start(82, 0, 0, COPROC_LINK_OK);
  uint32_t d = start(83, 0, 0, COPROC_LINK_OK);
  run_main();
  board_replies(82, 8200);
  board_replies(83, 8300);
  size_t n = 0;
  CHECK(port_core_vm_result(d, s_reply, sizeof s_reply, &n) == COPROC_LINK_OK && reply_value(s_reply, n, 83) == 8300);
  port_core_vm_forget(c);
  port_core_vm_forget(d);
}

static void test_bad_args(void)
{
  uint32_t h = 0;
  static uint8_t big[COPROC_LINK_PORT_MAX + 1];
  CHECK(port_core_vm_start(big, sizeof big, 0, &h) == COPROC_LINK_E_ARGS);
  CHECK(port_core_vm_start(big, 0, 0, &h) == COPROC_LINK_E_ARGS);
  CHECK(!port_core_vm_done(0xFFFFFF07u));   // no such slot
  port_core_vm_forget(0xFFFFFF07u);
}

int main(void)
{
  port_core_init();
  CHECK(s_port_rx != NULL && s_on_session != NULL && s_timer_fn != NULL);

  test_bad_args();
  test_port_closed();
  open_port();
  test_reply();
  test_two_and_full();
  test_forgotten_reply();
  test_forgotten_before_send();
  test_timeout();
  test_timeout_after_an_answered_request();
  test_queue_full();
  test_release();
  test_link_down();

  CHECK(s_locks_held == 0);
  CHECK(s_lock_errors == 0);
  CHECK(s_queued == 0);
  if (s_failures != 0) {
    printf("test_port_core: %d failed\n", s_failures);
    return 1;
  }
  printf("test_port_core: ok\n");
  return 0;
}
