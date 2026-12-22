// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The NodeScale runtime on bare metal (app.h, app_port.h): AppMain is the main
// loop itself, on the main stack. Events wait in a ring that interrupts post
// to; delayed and periodic events are sleeptimer timers, whose callbacks run
// in the sleeptimer's interrupt and post. With nothing to do the core sleeps
// in EM1 until the next interrupt. For an image with no RTOS (a
// coprocessor's); the radios use app_rtos.c.
#include <stdbool.h>
#include <stddef.h>

#include "app.h"
#include "app_port.h"
#include "app_log.h"
#include "em_device.h"
#include "sl_component_catalog.h"
#include "sl_core.h"
#include "sl_main_process_action.h"
#include "sl_sleeptimer.h"

#if defined(SL_CATALOG_KERNEL_PRESENT)
#error "app_bare.c is the runtime for an image with no kernel; use app_rtos.c"
#endif

// The ring holds one fewer than its size.
#define QUEUE_SIZE 16
const uint32_t app_port_queue_events = QUEUE_SIZE - 1;
#define MAX_PENDING_DELAYED_EVENTS 16
#define MAX_PERIODIC_TIMERS 8

static AppEvent_t s_queue[QUEUE_SIZE];
static volatile uint32_t s_head;   // next to dispatch; AppMain moves it
static volatile uint32_t s_tail;   // next free; post_event() moves it
static volatile uint32_t s_drops;  // lost since AppMain last reported

// A delayed event's place: taken until its timer has fired, and then while the
// event waits for room in the ring.
typedef struct {
  sl_sleeptimer_timer_handle_t handle;
  AppEventHandler_t func;
  void *arg;
  app_sure_t sure;
  volatile bool taken;
} delayed_t;

typedef struct {
  sl_sleeptimer_timer_handle_t handle;
  PeriodicEventHandler_t handler;
  bool direct;
  volatile bool in_use;
} periodic_t;

static delayed_t s_delayed[MAX_PENDING_DELAYED_EVENTS];
static periodic_t s_periodic[MAX_PERIODIC_TIMERS];

// Wakes the loop for its poll while one is set; its callback does nothing.
static sl_sleeptimer_timer_handle_t s_poll_timer;
static bool s_polling;

static uint32_t queue_depth(void)
{
  return (s_tail + QUEUE_SIZE - s_head) % QUEUE_SIZE;
}

bool app_port_post(const AppEvent_t *e)
{
  bool ok;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  uint32_t next = (s_tail + 1) % QUEUE_SIZE;
  ok = (next != s_head);
  if (ok) {
    s_queue[s_tail] = *e;
    s_tail = next;
  }
  CORE_EXIT_ATOMIC();
  return ok;
}

bool post_event(const AppEvent_t *e)
{
  if (app_port_post(e)) {
    return true;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  s_drops++;
  CORE_EXIT_ATOMIC();
  return false;
}

static bool take(AppEvent_t *e)
{
  // Only AppMain moves the head, and a post never moves it, so the copy
  // needs no lock: the slot is not reused until the head passes it.
  if (s_head == s_tail) {
    return false;
  }
  *e = s_queue[s_head];
  s_head = (s_head + 1) % QUEUE_SIZE;
  return true;
}

// Sleep in EM1 until an interrupt, unless an event is already waiting. With
// interrupts masked, a post that lands between the check and the WFI still
// wakes it: a pending interrupt ends WFI whatever PRIMASK says.
static void sleep_until_interrupt(void)
{
  __disable_irq();
  if (s_head == s_tail) {
    __DSB();
    __WFI();
  }
  __enable_irq();
}

static void report_drops(void)
{
  if (s_drops == 0) {
    return;
  }
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  uint32_t n = s_drops;
  s_drops = 0;
  CORE_EXIT_ATOMIC();
  app_loop_dropped(n);
}

void app_main_start(uint32_t stack_bytes)
{
  (void)stack_bytes;  // the loop runs on the main stack

  app_start();

  while (1) {
    app_loop_mark(APP_LOOP_SDK, NULL);
    report_drops();
    sl_main_process_action();

    uint32_t queue_count = queue_depth();
    AppEvent_t e;
    bool got = take(&e);
    if (!got && !app_held()) {
      app_loop_mark(APP_LOOP_WAIT, NULL);
      sleep_until_interrupt();
      queue_count = queue_depth();
      got = take(&e);
    }
    // A wake with nothing queued is a pass only for the poll.
    if (got || s_polling) {
      app_loop_pass(got ? &e : NULL, queue_count);
    }
    app_run_held(!got, queue_count);
  }
}

static void poll_wake(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
}

void app_port_set_poll_period(uint32_t period_ms)
{
  (void)sl_sleeptimer_stop_timer(&s_poll_timer);
  s_polling = (period_ms != 0);
  if (s_polling) {
    (void)sl_sleeptimer_start_periodic_timer_ms(&s_poll_timer, period_ms, poll_wake,
                                                NULL, 0, 0);
  }
}

// A place for a delayed event, or NULL.
static delayed_t *take_place(AppEventHandler_t func, void *arg)
{
  delayed_t *ctx = NULL;
  uint32_t pending = 1;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  for (int i = 0; i < MAX_PENDING_DELAYED_EVENTS; i++) {
    delayed_t *c = &s_delayed[i];
    if (c->taken || c->sure.waiting) {
      pending++;
    } else if (ctx == NULL) {
      ctx = c;
      ctx->taken = true;
    }
  }
  CORE_EXIT_ATOMIC();
  if (ctx == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: No free slots for delayed event\n");
    return NULL;
  }
  app_delayed_pending(pending);
  ctx->func = func;
  ctx->arg = arg;
  return ctx;
}

// Its time has come: queue it, or have it wait where it is.
static void deliver(delayed_t *ctx)
{
  if (!app_port_post(&(AppEvent_t){ .func = ctx->func, .arg = ctx->arg })) {
    app_hold(&ctx->sure, ctx->func, ctx->arg);
  }
  ctx->taken = false;
}

// One-shot timer callback - executes in the sleeptimer's interrupt
static void delayed_event_timer_callback(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  deliver(data);
}

bool app_port_post_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  if (delay_ms == 0 && app_port_post(&(AppEvent_t){ .func = func, .arg = arg })) {
    return true;
  }
  delayed_t *ctx = take_place(func, arg);
  if (ctx == NULL) {
    return false;
  }
  if (delay_ms == 0) {
    deliver(ctx);
    return true;
  }
  if (sl_sleeptimer_start_timer_ms(&ctx->handle, delay_ms, delayed_event_timer_callback,
                                   ctx, 0, 0) != SL_STATUS_OK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to start delayed event timer\n");
    ctx->taken = false;
    return false;
  }
  return true;
}

// Periodic timer callback - executes in the sleeptimer's interrupt
static void periodic_timer_callback(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  periodic_t *ctx = data;
  if (ctx->direct) {
    ctx->handler(NULL);
  } else {
    (void)post_event_handler(ctx->handler, NULL);
  }
}

static app_timer_t start_periodic_timer(PeriodicEventHandler_t handler, uint32_t period_ms,
                                        bool direct)
{
  if (handler == NULL || period_ms == 0) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Invalid periodic event parameters\n");
    return NULL;
  }

  periodic_t *ctx = NULL;
  for (int i = 0; i < MAX_PERIODIC_TIMERS; i++) {
    if (!s_periodic[i].in_use) {
      ctx = &s_periodic[i];
      break;
    }
  }
  if (ctx == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: No free slots for a periodic timer\n");
    return NULL;
  }

  ctx->handler = handler;
  ctx->direct = direct;
  if (sl_sleeptimer_start_periodic_timer_ms(&ctx->handle, period_ms, periodic_timer_callback,
                                            ctx, 0, 0) != SL_STATUS_OK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to start periodic timer\n");
    return NULL;
  }
  ctx->in_use = true;
  app_log_level(APP_LOG_LEVEL_INFO, "Registered %s: handler=%p, period=%lu ms\n",
                direct ? "direct timer" : "periodic event", (void *)handler,
                (unsigned long)period_ms);
  return ctx;
}

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  return start_periodic_timer(handler, period_ms, false);
}

app_timer_t register_periodic_timer_direct(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  return start_periodic_timer(handler, period_ms, true);
}

void app_timer_cancel(app_timer_t timer)
{
  periodic_t *ctx = timer;
  if (ctx != NULL && ctx->in_use) {
    (void)sl_sleeptimer_stop_timer(&ctx->handle);
    ctx->in_use = false;
  }
}
