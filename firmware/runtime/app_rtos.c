// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The NodeScale runtime on CMSIS-OS2 (app.h, app_port.h): AppMain is a task
// waiting on a message queue, and delayed and periodic events are RTOS
// timers, whose callbacks run in the timer service task and post to it. The
// radios' images use it, beside their stacks' own tasks.
#include <assert.h>
#include <stdbool.h>

#include "app.h"
#include "app_port.h"
#include "app_log.h"
#include "cmsis_os2.h"
#include "sl_core.h"

static osMessageQueueId_t g_evtq;
const uint32_t app_port_queue_events = 10;

// How long the loop waits for an event while a loop poll is set, in kernel
// ticks.
static uint32_t g_loop_poll_ticks = osWaitForever;

// A delayed event's place, of a static pool: taken until its timer has fired,
// and then while the event waits for room in the queue.
typedef struct {
  AppEventHandler_t func;
  void *arg;
  osTimerId_t timer_id;
  app_sure_t sure;
  volatile bool taken;
} DelayedEventContext_t;

#define MAX_PENDING_DELAYED_EVENTS 16
static DelayedEventContext_t g_delayed_events[MAX_PENDING_DELAYED_EVENTS];

// Main application task "AppMain" - runs the main event loop
static void app_task(void *args)
{
  (void) args;

  app_start();

  // Main event loop
  while (1) {
    // Track queue depth
    uint32_t queue_count = osMessageQueueGetCount(g_evtq);

    AppEvent_t e;
    osStatus_t status = osMessageQueueGet(g_evtq, &e, NULL, app_held() ? 0 : g_loop_poll_ticks);

    app_loop_pass((status == osOK) ? &e : NULL, queue_count);
    app_run_held(status != osOK, queue_count);
  }
}

void app_port_set_poll_period(uint32_t period_ms)
{
  if (period_ms == 0) {
    g_loop_poll_ticks = osWaitForever;
    return;
  }
  uint32_t ticks = (uint32_t)(((uint64_t)period_ms * osKernelGetTickFreq()) / 1000U);
  g_loop_poll_ticks = (ticks == 0) ? 1 : ticks;
}

void app_main_start(uint32_t stack_bytes)
{
  g_evtq = osMessageQueueNew(app_port_queue_events, sizeof(AppEvent_t), NULL);
  assert(g_evtq != NULL);

  const osThreadAttr_t attr = {
    .name       = "AppMain",
    .attr_bits  = osThreadDetached,
    .stack_size = stack_bytes,
    .priority   = osPriorityAboveNormal,
  };
  osThreadId_t id = osThreadNew(app_task, NULL, &attr);
  assert(id != NULL);
  (void)id;  // assert() compiles out of release builds
}

bool app_port_post(const AppEvent_t *e)
{
  return osMessageQueuePut(g_evtq, e, 0, 0) == osOK;
}

bool post_event(const AppEvent_t *e)
{
  if (!app_port_post(e)) {
    app_loop_dropped(1);
    return false;
  }
  return true;
}

// A place for a delayed event, or NULL. Any task.
static DelayedEventContext_t *take_place(AppEventHandler_t func, void *arg)
{
  DelayedEventContext_t *ctx = NULL;
  uint32_t pending = 1;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  for (int i = 0; i < MAX_PENDING_DELAYED_EVENTS; i++) {
    DelayedEventContext_t *c = &g_delayed_events[i];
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
static void deliver(DelayedEventContext_t *ctx)
{
  if (!app_port_post(&(AppEvent_t){ .func = ctx->func, .arg = ctx->arg })) {
    app_hold(&ctx->sure, ctx->func, ctx->arg);
  }
}

// One-shot timer callback - executes in timer service task context
static void delayed_event_timer_callback(void *arg)
{
  DelayedEventContext_t *ctx = (DelayedEventContext_t *)arg;

  deliver(ctx);

  // Clean up: delete the timer and free the place
  osTimerDelete(ctx->timer_id);
  ctx->taken = false;
}

bool app_port_post_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  if (delay_ms == 0 && app_port_post(&(AppEvent_t){ .func = func, .arg = arg })) {
    return true;
  }

  DelayedEventContext_t *ctx = take_place(func, arg);
  if (ctx == NULL) {
    return false;
  }
  if (delay_ms == 0) {
    deliver(ctx);
    ctx->taken = false;
    return true;
  }

  // Create a one-shot timer
  osTimerAttr_t timer_attr = {
    .name = "DelayedEvent",
    .attr_bits = 0,
    .cb_mem = NULL,
    .cb_size = 0
  };

  ctx->timer_id = osTimerNew(delayed_event_timer_callback, osTimerOnce, ctx, &timer_attr);
  if (ctx->timer_id == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to create delayed event timer\n");
    ctx->taken = false;
    return false;
  }

  // Start the one-shot timer
  if (osTimerStart(ctx->timer_id, delay_ms) != osOK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to start delayed event timer\n");
    osTimerDelete(ctx->timer_id);
    ctx->taken = false;
    return false;
  }
  return true;
}

// Periodic timer callback - executes in timer service task context
static void periodic_timer_callback(void *arg)
{
  PeriodicEventHandler_t handler = (PeriodicEventHandler_t)arg;

  // Post the periodic event to the main event loop (AppMain task)
  post_event_handler(handler, NULL);
}

// Direct periodic timer callback - runs the handler in timer service task
// context, skipping the AppMain queue
static void direct_timer_callback(void *arg)
{
  PeriodicEventHandler_t handler = (PeriodicEventHandler_t)arg;

  handler(NULL);
}

static osTimerId_t start_periodic_timer(osTimerFunc_t callback, PeriodicEventHandler_t handler,
                                        uint32_t period_ms, const char *name)
{
  if (handler == NULL || period_ms == 0) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Invalid periodic event parameters\n");
    return NULL;
  }

  // Create the CMSIS-OS2 timer with the handler function as the argument
  osTimerAttr_t timer_attr = {
    .name = name,
    .attr_bits = 0,
    .cb_mem = NULL,
    .cb_size = 0
  };

  osTimerId_t timer_id = osTimerNew(callback, osTimerPeriodic, (void*)handler, &timer_attr);
  if (timer_id == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to create periodic timer\n");
    return NULL;
  }

  // Start the timer
  if (osTimerStart(timer_id, period_ms) != osOK) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Failed to start periodic timer\n");
    osTimerDelete(timer_id);
    return NULL;
  }

  return timer_id;
}

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  osTimerId_t timer_id = start_periodic_timer(periodic_timer_callback, handler,
                                              period_ms, "PeriodicTimer");
  if (timer_id != NULL) {
    app_log_level(APP_LOG_LEVEL_INFO, "Registered periodic event: handler=%p, period=%lu ms\n", (void*)handler, (unsigned long)period_ms);
  }

  return timer_id;
}

app_timer_t register_periodic_timer_direct(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  osTimerId_t timer_id = start_periodic_timer(direct_timer_callback, handler,
                                              period_ms, "DirectTimer");
  if (timer_id != NULL) {
    app_log_level(APP_LOG_LEVEL_INFO, "Registered direct timer: handler=%p, period=%lu ms\n", (void*)handler, (unsigned long)period_ms);
  }

  return timer_id;
}

void app_timer_cancel(app_timer_t timer)
{
  if (timer != NULL) {
    (void)osTimerDelete((osTimerId_t)timer);
  }
}
