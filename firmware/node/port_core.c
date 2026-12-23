// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The board on the 40-pin header, through the coprocessor's port (port_core.h).

#include "port_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "coproc_link_client.h"
#include "hex_decode.h"
#include "log_ring.h"
#include "vm.h"

#define MAX_PENDING  4
// How much longer than a request's own timeout the VM waits for AppMain.
#define VM_MARGIN_MS 500
// Events kept for the VM, oldest first; a full ring drops the newest.
#define EVENT_SLOTS  4
#define EVENT_MAX    256

// The port as the clients asked for it (AppMain).
static bool s_open;
static uint32_t s_baud = PORT_CORE_DEFAULT_BAUD;

static struct {
  bool used;
  int64_t id;
  uint64_t deadline_ms;
  port_reply_cb_t cb;
  void *ctx;
} s_pending[MAX_PENDING];

static struct {
  uint32_t calls;
  uint32_t replies;
  uint32_t timeouts;
  uint32_t events;
  uint32_t events_dropped;   // the VM's ring was full, or the event too long
  uint32_t strays;           // replies no request waited for
  uint32_t armed;            // the expiry timer started
  uint32_t fired;            // expire_now() ran
} s_stats;

// The VM's one request at a time: the VM fills it, AppMain applies it.
enum { REQ_OPEN, REQ_CLOSE, REQ_CALL };
static struct {
  int kind;
  uint32_t seq;
  uint32_t baud;
  uint32_t timeout_ms;
  size_t len;
  uint8_t msg[COPROC_LINK_PORT_MAX];
} s_req;
static uint32_t s_req_seq;          // the VM's
static int64_t s_vm_id;             // the VM's
static bool s_vm_opened;            // the VM's: nodescale.port opened the port
static osSemaphoreId_t s_done;
static volatile int s_done_status;
static volatile uint32_t s_done_seq;
static uint8_t s_vm_reply[COPROC_LINK_PORT_MAX];
static size_t s_vm_reply_len;

// The VM's requests that do not wait (port_core.h). A slot is FREE, or the
// VM's: SENT (posted to AppMain, waiting for the reply) or DONE. The VM fills
// msg and takes a FREE slot; AppMain writes reply and status, then DONE, only
// while the slot's generation is still the one it was sent with, so a reply
// for a forgotten request is dropped. State and generation change inside
// s_async_lock; the buffers are each written by one side at a time.
enum { SLOT_FREE, SLOT_SENT, SLOT_DONE };
static struct {
  volatile uint8_t state;
  uint32_t gen;
  uint32_t timeout_ms;
  int status;
  size_t len;
  size_t reply_len;
  uint8_t msg[COPROC_LINK_PORT_MAX];
  uint8_t reply[COPROC_LINK_PORT_MAX];
} s_async[PORT_CORE_VM_ASYNC_SLOTS];
static osMutexId_t s_async_lock;

static osMutexId_t s_events_lock;
static struct {
  uint16_t len;
  uint8_t data[EVENT_MAX];
} s_events[EVENT_SLOTS];
static size_t s_events_head;
static size_t s_events_count;
static volatile bool s_listening;

// ------------------------------------------------------------ frames

// The name of frame ["name", [first, ...]] into @p name and its first
// argument, when an integer, into *@p id: a request's id, or a reply's. False
// when it is not such a frame; *@p has_id says whether there was an id.
static bool frame_head(const uint8_t *data, size_t len, char *name, size_t name_size, int64_t *id,
                       bool *has_id)
{
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, (UsefulBufC){ data, len }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  coproc_link_get_text(&d, name, name_size);
  coproc_link_args_enter(&d);
  if (QCBORDecode_GetError(&d) != QCBOR_SUCCESS || name[0] == '\0') {
    return false;
  }
  *id = coproc_link_get_int(&d);
  *has_id = QCBORDecode_GetError(&d) == QCBOR_SUCCESS;
  return true;
}

// The id of request ["name", [id, ...]]. False when it has none.
static bool request_id(const uint8_t *msg, size_t len, int64_t *id)
{
  char name[32];
  bool has_id = false;
  return frame_head(msg, len, name, sizeof name, id, &has_id) && has_id && strcmp(name, COPROC_LINK_REPLY) != 0;
}

// ------------------------------------------------------------ requests

static void finish(size_t i, int status, const uint8_t *reply, size_t len)
{
  port_reply_cb_t cb = s_pending[i].cb;
  void *ctx = s_pending[i].ctx;
  s_pending[i].used = false;
  if (cb != NULL) {
    cb(status, reply, len, ctx);
  }
}

static void fail_all(int status)
{
  for (size_t i = 0; i < MAX_PENDING; i++) {
    if (s_pending[i].used) {
      finish(i, status, NULL, 0);
    }
  }
}

// The requests' timeouts share one one-shot RTOS timer, aimed at the earliest
// pending deadline. One delayed event per request held a slot of the
// runtime's shared pool (16) for the whole timeout, even after its reply, so
// an application making more than about 16 requests a second starved every
// other module of delayed events. The timer's callback runs in the timer
// task: it only queues expire_now() for AppMain.
static osTimerId_t s_expiry;

static void expire_now(void *arg);

static void expiry_fired(void *arg)
{
  (void)arg;
  static app_sure_t s_post;
  post_event_sure(&s_post, expire_now, NULL);
}

// Aim the timer at the earliest pending deadline, or leave it idle.
static void expiry_arm(void)
{
  uint64_t earliest = UINT64_MAX;
  for (size_t i = 0; i < MAX_PENDING; i++) {
    if (s_pending[i].used && s_pending[i].deadline_ms < earliest) {
      earliest = s_pending[i].deadline_ms;
    }
  }
  if (earliest == UINT64_MAX || s_expiry == NULL) {
    return;
  }
  uint64_t now = get_system_time_ms();
  uint64_t ms = (earliest > now) ? earliest - now : 1u;
  uint32_t ticks = (uint32_t)((ms * osKernelGetTickFreq() + 999u) / 1000u);
  // Micrium's osTimerStart() refuses a timer already running (it is
  // sl_sleeptimer_start_timer()), so a request sent while the timer still ran
  // for an earlier, answered one kept that deadline and lost its own. Stop it
  // first; a fire already posted only finds nothing due.
  if (osTimerIsRunning(s_expiry)) {
    (void)osTimerStop(s_expiry);
  }
  if (osTimerStart(s_expiry, ticks > 0 ? ticks : 1u) == osOK) {
    s_stats.armed++;
  }
}

static void expire_now(void *arg)
{
  (void)arg;
  s_stats.fired++;
  uint64_t now = get_system_time_ms();
  for (size_t i = 0; i < MAX_PENDING; i++) {
    if (s_pending[i].used && now >= s_pending[i].deadline_ms) {
      s_stats.timeouts++;
      finish(i, COPROC_LINK_E_TIMEOUT, NULL, 0);
    }
  }
  expiry_arm();
}

int port_core_call(const uint8_t *msg, size_t len, uint32_t timeout_ms, port_reply_cb_t cb, void *ctx)
{
  int64_t id;
  if (len == 0 || len > COPROC_LINK_PORT_MAX || !request_id(msg, len, &id)) {
    return COPROC_LINK_E_ARGS;
  }
  if (!s_open || !coproc_link_client_up()) {
    return COPROC_LINK_E_STATE;
  }
  size_t slot = MAX_PENDING;
  for (size_t i = 0; i < MAX_PENDING; i++) {
    if (s_pending[i].used && s_pending[i].id == id) {
      return COPROC_LINK_E_ARGS;
    }
    if (!s_pending[i].used && slot == MAX_PENDING) {
      slot = i;
    }
  }
  if (slot == MAX_PENDING) {
    return COPROC_LINK_E_NO_SPACE;
  }
  QCBOREncodeContext *e = coproc_link_client_message(COPROC_LINK_PORT_SEND);
  if (e == NULL) {
    return COPROC_LINK_E_STATE;
  }
  QCBOREncode_AddBytes(e, (UsefulBufC){ msg, len });
  if (coproc_link_client_send() != 0) {
    return COPROC_LINK_E_ARGS;
  }
  if (timeout_ms == 0) {
    timeout_ms = PORT_CORE_TIMEOUT_MS;
  }
  s_pending[slot].used = true;
  s_pending[slot].id = id;
  s_pending[slot].deadline_ms = get_system_time_ms() + timeout_ms;
  s_pending[slot].cb = cb;
  s_pending[slot].ctx = ctx;
  s_stats.calls++;
  expiry_arm();
  return COPROC_LINK_OK;
}

// ------------------------------------------------------------ receiving

static void keep_event(const uint8_t *data, size_t len)
{
  s_stats.events++;
  if (!s_listening) {
    return;
  }
  bool kept = false;
  (void)osMutexAcquire(s_events_lock, osWaitForever);
  if (len <= EVENT_MAX && s_events_count < EVENT_SLOTS) {
    size_t tail = (s_events_head + s_events_count) % EVENT_SLOTS;
    memcpy(s_events[tail].data, data, len);
    s_events[tail].len = (uint16_t)len;
    s_events_count++;
    kept = true;
  }
  (void)osMutexRelease(s_events_lock);
  if (kept) {
    vm_post_port();
  } else {
    s_stats.events_dropped++;
  }
}

static void on_port_rx(QCBORDecodeContext *args)
{
  UsefulBufC data = coproc_link_get_bytes(args);
  if (QCBORDecode_GetError(args) != QCBOR_SUCCESS || data.len == 0) {
    return;
  }
  char name[32];
  int64_t id = 0;
  bool has_id = false;
  if (!frame_head(data.ptr, data.len, name, sizeof name, &id, &has_id)) {
    core_log(APP_LOG_LEVEL_WARNING, "Port: a frame that is not [name, [args]]\n");
    return;
  }
  if (strcmp(name, COPROC_LINK_REPLY) != 0) {
    keep_event(data.ptr, data.len);
    return;
  }
  if (!has_id) {
    s_stats.strays++;
    return;
  }
  for (size_t i = 0; i < MAX_PENDING; i++) {
    if (s_pending[i].used && s_pending[i].id == id) {
      s_stats.replies++;
      finish(i, COPROC_LINK_OK, data.ptr, data.len);
      return;
    }
  }
  s_stats.strays++;
}

// ------------------------------------------------------------ the port

static void log_open(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  (void)ctx;
  if (status != COPROC_LINK_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Port: the coprocessor did not open the header UART (%d)\n", (int)status);
  }
}

static void send_open(coproc_link_reply_cb_t cb, void *ctx)
{
  QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_PORT_OPEN, cb, ctx, 0);
  if (e == NULL) {
    if (cb != NULL) {
      cb(COPROC_LINK_E_NO_SPACE, NULL, ctx);
    }
    return;
  }
  QCBOREncode_AddUInt64(e, s_baud);
  (void)coproc_link_client_send();
}

void port_core_open(uint32_t baud, coproc_link_reply_cb_t cb, void *ctx)
{
  s_open = true;
  s_baud = baud;
  if (coproc_link_client_up()) {
    send_open(cb, ctx);
  } else if (cb != NULL) {
    cb(COPROC_LINK_OK, NULL, ctx);   // opened when the session starts
  }
}

void port_core_close(void)
{
  if (!s_open) {
    return;
  }
  s_open = false;
  fail_all(COPROC_LINK_E_STATE);
  if (coproc_link_client_up()) {
    QCBOREncodeContext *e = coproc_link_client_request(COPROC_LINK_PORT_CLOSE, NULL, NULL, 0);
    if (e != NULL) {
      (void)coproc_link_client_send();
    }
  }
}

bool port_core_is_open(void)
{
  return s_open;
}

// Each session starts with the coprocessor's port closed (hello closes it).
static void on_session(bool up)
{
  if (!up) {
    fail_all(COPROC_LINK_E_STATE);
    return;
  }
  if (s_open) {
    send_open(log_open, NULL);
  }
}

// ------------------------------------------------------- the VM's requests

static void vm_done(int status, uint32_t seq)
{
  s_done_status = status;
  s_done_seq = seq;
  (void)osSemaphoreRelease(s_done);
}

static void vm_open_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  vm_done((int)status, (uint32_t)(uintptr_t)ctx);
}

static void vm_call_reply(int status, const uint8_t *reply, size_t len, void *ctx)
{
  if (status == COPROC_LINK_OK) {
    memcpy(s_vm_reply, reply, len);
    s_vm_reply_len = len;
  }
  vm_done(status, (uint32_t)(uintptr_t)ctx);
}

static void apply_req(void *arg)
{
  (void)arg;
  void *seq = (void *)(uintptr_t)s_req.seq;
  if (s_req.kind == REQ_OPEN) {
    port_core_open(s_req.baud, vm_open_reply, seq);
  } else if (s_req.kind == REQ_CLOSE) {
    port_core_close();
    vm_done(COPROC_LINK_OK, s_req.seq);
  } else {
    int status = port_core_call(s_req.msg, s_req.len, s_req.timeout_ms, vm_call_reply, seq);
    if (status != COPROC_LINK_OK) {
      vm_done(status, s_req.seq);
    }
  }
}

static int vm_request(uint32_t wait_ms)
{
  uint32_t seq = s_req.seq;
  if (!post_event_handler(apply_req, NULL)) {
    return COPROC_LINK_E_NO_SPACE;
  }
  uint32_t until = osKernelGetTickCount() + wait_ms * osKernelGetTickFreq() / 1000U;
  for (;;) {
    int32_t left = (int32_t)(until - osKernelGetTickCount());
    if (left <= 0 || osSemaphoreAcquire(s_done, (uint32_t)left) != osOK) {
      return COPROC_LINK_E_TIMEOUT;
    }
    if (s_done_seq == seq) {
      return s_done_status;
    }
    // an earlier call's late answer: keep waiting for ours
  }
}

int port_core_vm_open(uint32_t baud)
{
  s_req.kind = REQ_OPEN;
  s_req.baud = baud;
  s_req.seq = ++s_req_seq;
  int status = vm_request(COPROC_LINK_CLIENT_TIMEOUT_MS + VM_MARGIN_MS);
  s_vm_opened = s_vm_opened || status == COPROC_LINK_OK;
  return status;
}

int port_core_vm_close(void)
{
  s_req.kind = REQ_CLOSE;
  s_req.seq = ++s_req_seq;
  s_vm_opened = false;
  return vm_request(VM_MARGIN_MS);
}

int64_t port_core_vm_next_id(void)
{
  s_vm_id = s_vm_id % 0x7FFFFFFF + 1;
  return s_vm_id;
}

int port_core_vm_call(const uint8_t *msg, size_t len, uint32_t timeout_ms, uint8_t *reply, size_t cap,
                      size_t *reply_len)
{
  if (len > sizeof s_req.msg) {
    return COPROC_LINK_E_ARGS;
  }
  if (timeout_ms == 0) {
    timeout_ms = PORT_CORE_TIMEOUT_MS;
  }
  s_req.kind = REQ_CALL;
  memcpy(s_req.msg, msg, len);
  s_req.len = len;
  s_req.timeout_ms = timeout_ms;
  s_req.seq = ++s_req_seq;
  int status = vm_request(timeout_ms + VM_MARGIN_MS);
  if (status == COPROC_LINK_OK) {
    // AppMain wrote the reply before it answered, and writes it again only
    // for a later request.
    *reply_len = s_vm_reply_len < cap ? s_vm_reply_len : cap;
    memcpy(reply, s_vm_reply, *reply_len);
  }
  return status;
}

// A handle: the slot in the low byte, its generation above.
static uint32_t async_handle(size_t slot) { return (s_async[slot].gen << 8) | (uint32_t)slot; }

// The slot @p handle names while it is still that request's, else -1.
// Call with s_async_lock held.
static int async_slot(uint32_t handle)
{
  size_t slot = handle & 0xFFu;
  if (slot >= PORT_CORE_VM_ASYNC_SLOTS || s_async[slot].state == SLOT_FREE
      || s_async[slot].gen != (handle >> 8)) {
    return -1;
  }
  return (int)slot;
}

// AppMain: the reply, or the failure, of an async request.
static void async_reply(int status, const uint8_t *reply, size_t len, void *ctx)
{
  uint32_t handle = (uint32_t)(uintptr_t)ctx;
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  int slot = async_slot(handle);
  if (slot >= 0 && s_async[slot].state == SLOT_SENT) {
    if (status == COPROC_LINK_OK) {
      size_t n = len < sizeof s_async[slot].reply ? len : sizeof s_async[slot].reply;
      memcpy(s_async[slot].reply, reply, n);
      s_async[slot].reply_len = n;
    }
    s_async[slot].status = status;
    s_async[slot].state = SLOT_DONE;
  }
  (void)osMutexRelease(s_async_lock);
  if (slot >= 0) {
    vm_wake();
  }
}

// AppMain: send a started request, copied out under the lock, unless the VM
// has forgotten it (and perhaps started another in its slot) since.
static void apply_async(void *arg)
{
  static uint8_t out[COPROC_LINK_PORT_MAX];
  uint32_t handle = (uint32_t)(uintptr_t)arg;
  size_t len = 0;
  uint32_t timeout_ms = 0;
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  int slot = async_slot(handle);
  if (slot >= 0 && s_async[slot].state == SLOT_SENT) {
    len = s_async[slot].len;
    timeout_ms = s_async[slot].timeout_ms;
    memcpy(out, s_async[slot].msg, len);
  }
  (void)osMutexRelease(s_async_lock);
  if (len == 0) {
    return;
  }
  int status = port_core_call(out, len, timeout_ms, async_reply, arg);
  if (status != COPROC_LINK_OK) {
    async_reply(status, NULL, 0, arg);
  }
}

int port_core_vm_start(const uint8_t *msg, size_t len, uint32_t timeout_ms, uint32_t *handle)
{
  if (len == 0 || len > COPROC_LINK_PORT_MAX) {
    return COPROC_LINK_E_ARGS;
  }
  int slot = -1;
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  for (size_t i = 0; i < PORT_CORE_VM_ASYNC_SLOTS && slot < 0; i++) {
    if (s_async[i].state == SLOT_FREE) {
      slot = (int)i;
      s_async[i].gen = (s_async[i].gen + 1) & 0xFFFFFFu;
      s_async[i].state = SLOT_SENT;
      memcpy(s_async[i].msg, msg, len);
      s_async[i].len = len;
      s_async[i].timeout_ms = timeout_ms == 0 ? PORT_CORE_TIMEOUT_MS : timeout_ms;
      s_async[i].reply_len = 0;
      *handle = async_handle(i);
    }
  }
  (void)osMutexRelease(s_async_lock);
  if (slot < 0) {
    return COPROC_LINK_E_NO_SPACE;
  }
  if (!post_event_handler(apply_async, (void *)(uintptr_t)*handle)) {
    port_core_vm_forget(*handle);
    return COPROC_LINK_E_NO_SPACE;
  }
  return COPROC_LINK_OK;
}

bool port_core_vm_done(uint32_t handle)
{
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  int slot = async_slot(handle);
  bool done = slot >= 0 && s_async[slot].state == SLOT_DONE;
  (void)osMutexRelease(s_async_lock);
  return done;
}

int port_core_vm_result(uint32_t handle, uint8_t *reply, size_t cap, size_t *reply_len)
{
  if (!port_core_vm_done(handle)) {
    return COPROC_LINK_E_STATE;
  }
  // DONE: AppMain writes this slot again only after the VM forgets it.
  size_t slot = handle & 0xFFu;
  int status = s_async[slot].status;
  if (status == COPROC_LINK_OK) {
    *reply_len = s_async[slot].reply_len < cap ? s_async[slot].reply_len : cap;
    memcpy(reply, s_async[slot].reply, *reply_len);
  }
  return status;
}

void port_core_vm_forget(uint32_t handle)
{
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  int slot = async_slot(handle);
  if (slot >= 0) {
    s_async[slot].state = SLOT_FREE;   // a later reply finds the generation moved on
  }
  (void)osMutexRelease(s_async_lock);
}

void port_core_vm_listen(bool on)
{
  (void)osMutexAcquire(s_events_lock, osWaitForever);
  s_listening = on;
  s_events_count = 0;
  (void)osMutexRelease(s_events_lock);
}

bool port_core_take_event(uint8_t *out, size_t cap, size_t *len)
{
  bool had = false;
  (void)osMutexAcquire(s_events_lock, osWaitForever);
  if (s_events_count > 0) {
    size_t n = s_events[s_events_head].len;
    *len = n < cap ? n : cap;
    memcpy(out, s_events[s_events_head].data, *len);
    s_events_head = (s_events_head + 1) % EVENT_SLOTS;
    s_events_count--;
    had = true;
  }
  (void)osMutexRelease(s_events_lock);
  return had;
}

static void release(void *arg)
{
  (void)arg;
  port_core_close();
}

void port_core_release(void)
{
  port_core_vm_listen(false);
  (void)osMutexAcquire(s_async_lock, osWaitForever);
  for (size_t i = 0; i < PORT_CORE_VM_ASYNC_SLOTS; i++) {
    s_async[i].state = SLOT_FREE;   // the old heap's requests: late replies are dropped
  }
  (void)osMutexRelease(s_async_lock);
  if (s_vm_opened) {
    s_vm_opened = false;
    static app_sure_t s_post;
    post_event_sure(&s_post, release, NULL);
  }
}

// ---------------------------------------------------------------- `port`

// @p ctx: the cli_defer() number it answers.
static void cli_call_reply(int status, const uint8_t *reply, size_t len, void *ctx)
{
  static char text[CLI_REPLY_MAX];
  if (status != COPROC_LINK_OK) {
    snprintf(text, sizeof text, "port: no reply (%d)", status);
  } else if (2 * len + 1 > sizeof text) {
    snprintf(text, sizeof text, "port: a %u-byte reply, too long to show", (unsigned)len);
  } else {
    for (size_t i = 0; i < len; i++) {
      snprintf(&text[2 * i], 3, "%02x", reply[i]);
    }
  }
  cli_reply((uint32_t)(uintptr_t)ctx, text);
}

static void cli_open_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  (void)r;
  char text[48];
  if (status == COPROC_LINK_OK) {
    snprintf(text, sizeof text, "port: open at %lu baud", (unsigned long)s_baud);
  } else {
    snprintf(text, sizeof text, "port: the coprocessor refused (%d)", (int)status);
  }
  cli_reply((uint32_t)(uintptr_t)ctx, text);
}

static void cli_state_reply(int64_t status, QCBORDecodeContext *r, void *ctx)
{
  char text[160];
  if (status == COPROC_LINK_OK) {
    bool open = coproc_link_get_bool(r);
    uint32_t baud = (uint32_t)coproc_link_get_int(r);
    uint32_t rx = (uint32_t)coproc_link_get_int(r);
    uint32_t tx = (uint32_t)coproc_link_get_int(r);
    uint32_t tx_failed = (uint32_t)coproc_link_get_int(r);
    uint32_t rx_errors = (uint32_t)coproc_link_get_int(r);
    snprintf(text, sizeof text, "Coproc: %s at %lu baud; %lu frames in, %lu out, %lu not sent, %lu bad",
             open ? "open" : "closed", (unsigned long)baud, (unsigned long)rx, (unsigned long)tx,
             (unsigned long)tx_failed, (unsigned long)rx_errors);
  } else {
    snprintf(text, sizeof text, "Coproc: no answer (%d)", (int)status);
  }
  cli_reply((uint32_t)(uintptr_t)ctx, text);
}

static void cmd_port(int argc, char *argv[])
{
  static uint8_t msg[(CLI_LINE_MAX - 10) / 2];
  if (argc >= 2 && strcmp(argv[1], "open") == 0) {
    long baud = argc >= 3 ? atol(argv[2]) : PORT_CORE_DEFAULT_BAUD;
    if (baud < COPROC_LINK_PORT_BAUD_MIN || baud > COPROC_LINK_PORT_BAUD_MAX) {
      printf("\r\nport open [%d to %d baud]", COPROC_LINK_PORT_BAUD_MIN, COPROC_LINK_PORT_BAUD_MAX);
      return;
    }
    uint32_t seq = cli_defer(COPROC_LINK_CLIENT_TIMEOUT_MS + 500);
    port_core_open((uint32_t)baud, cli_open_reply, (void *)(uintptr_t)seq);
    return;
  }
  if (argc >= 2 && strcmp(argv[1], "close") == 0) {
    port_core_close();
    printf("\r\nport: closed");
    return;
  }
  if (argc >= 3 && strcmp(argv[1], "call") == 0) {
    int len = hex_decode(argv[2], msg, sizeof msg);
    long timeout_ms = argc >= 4 ? atol(argv[3]) : PORT_CORE_TIMEOUT_MS;
    if (len < 0 || timeout_ms <= 0 || timeout_ms > PORT_CORE_TIMEOUT_MAX_MS) {
      printf("\r\nport call <request as hex, up to %u bytes> [timeout ms, up to %d]", (unsigned)sizeof msg,
             PORT_CORE_TIMEOUT_MAX_MS);
      return;
    }
    uint32_t seq = cli_defer((uint32_t)timeout_ms + 500);
    int status = port_core_call(msg, (size_t)len, (uint32_t)timeout_ms, cli_call_reply, (void *)(uintptr_t)seq);
    if (status != COPROC_LINK_OK) {
      cli_call_reply(status, NULL, 0, (void *)(uintptr_t)seq);
    }
    return;
  }
  if (argc >= 2) {
    printf("\r\nport [open [baud] | close | call <hex> [timeout ms]]");
    return;
  }
  printf("\r\nPort:   %s", s_open ? "open" : "closed");
  if (s_open) {
    printf(" at %lu baud", (unsigned long)s_baud);
  }
  printf("\r\nCalls:  %lu, %lu replies, %lu timed out, %lu stray replies; %lu events, %lu not kept",
         (unsigned long)s_stats.calls, (unsigned long)s_stats.replies, (unsigned long)s_stats.timeouts,
         (unsigned long)s_stats.strays, (unsigned long)s_stats.events, (unsigned long)s_stats.events_dropped);
  printf("\r\nExpiry: %s, %lu armed, %lu fired", s_expiry == NULL ? "no timer" :
         (osTimerIsRunning(s_expiry) ? "running" : "idle"),
         (unsigned long)s_stats.armed, (unsigned long)s_stats.fired);
  if (!coproc_link_client_up()) {
    printf("\r\nCoproc: not answering");
    return;
  }
  uint32_t seq = cli_defer(COPROC_LINK_CLIENT_TIMEOUT_MS + 500);
  if (coproc_link_client_request(COPROC_LINK_PORT_STATE, cli_state_reply, (void *)(uintptr_t)seq, 0) == NULL) {
    cli_reply(seq, "Coproc: the link is busy");
    return;
  }
  (void)coproc_link_client_send();
}

void port_core_init(void)
{
  s_done = osSemaphoreNew(1, 0, NULL);
  s_events_lock = osMutexNew(NULL);
  s_async_lock = osMutexNew(NULL);
  s_expiry = osTimerNew(expiry_fired, osTimerOnce, NULL, &(osTimerAttr_t){ .name = "PortExpiry" });
  if (s_expiry == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "port: no expiry timer, requests will not time out\n");
  }
  coproc_link_client_on_event(COPROC_LINK_PORT_RX, on_port_rx);
  coproc_link_client_on_session(on_session);
  cli_register("port", cmd_port, "port [open [baud]|close|call <hex>]");
}
