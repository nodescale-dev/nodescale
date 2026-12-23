// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The NodeScale runtime: what a pass of the AppMain event loop does, the post
// API, and the loop's statistics. See app.h. The queue, the wait and the
// timers are the build's: app_rtos.c or app_bare.c (app_port.h).
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "app.h"
#include "app_port.h"
#include "app_log.h"
#include "sl_core.h"
#include "sl_sleeptimer.h"

// The image's loop poll (app_set_loop_poll).
static void (*g_loop_poll)(void);

enum { FOR_QUEUE = 1, FOR_TIMER };   // app_sure_t's `waiting`

typedef struct {
  app_sure_t *first;
  app_sure_t *last;
} waiting_t;

static waiting_t g_held;      // FOR_QUEUE, after the first `mark` events queued
static waiting_t g_delayed;   // FOR_TIMER, due at `mark` in milliseconds
static uint32_t g_queued;     // events queued since the start
static uint32_t g_taken;      // of those, how many AppMain has taken; AppMain's alone

// Event loop statistics tracking
#define MSQ_WARN_TIMEOUT_MS 50  // Warning threshold for event handler execution time

static EventLoopStats_t g_event_loop_stats = {0};
static volatile uint32_t g_evt_queue_full_count = 0;
static volatile bool g_evt_overflow_logged = false;
static uint64_t g_last_warn_time_ms = 0;
static void track_evt_loop_stats(uint64_t start_ticks, uint64_t end_ticks, uint32_t queue_count,
                                 AppEventHandler_t func);
static void track_poll_stats(uint64_t start_ticks, uint64_t end_ticks);

static void run_event(const AppEvent_t *e, uint32_t queue_count);

void app_loop_pass(const AppEvent_t *e, uint32_t queue_count)
{
  if (e != NULL) {
    g_taken++;
  }
  run_event(e, queue_count);
}

static void run_event(const AppEvent_t *e, uint32_t queue_count)
{
  uint64_t start_ticks = sl_sleeptimer_get_tick_count64();

  //---- Event dispatch ----
  if (e != NULL) {
    g_evt_overflow_logged = false;  // Reset so next burst gets one log
    app_loop_mark(APP_LOOP_EVENT, e->func);
    e->func(e->arg);
  }

  uint64_t end_ticks = sl_sleeptimer_get_tick_count64();
  track_evt_loop_stats(start_ticks, end_ticks, queue_count,
                       (e != NULL) ? e->func : NULL);

  // The poll is timed apart from the handlers: it is where the image's
  // link I/O runs, synchronous UART writes included.
  if (g_loop_poll != NULL) {
    app_loop_mark(APP_LOOP_POLL, NULL);
    g_loop_poll();
    track_poll_stats(end_ticks, sl_sleeptimer_get_tick_count64());
  }
}

__attribute__((weak)) void app_loop_mark(app_loop_stage_t stage, AppEventHandler_t what)
{
  (void)stage;
  (void)what;
}

void app_loop_dropped(uint32_t count)
{
  g_evt_queue_full_count += count;
  if (!g_evt_overflow_logged) {
    g_evt_overflow_logged = true;
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: Event queue full, event lost\n");
  }
}

void app_set_loop_poll(void (*poll)(void), uint32_t period_ms)
{
  g_loop_poll = poll;
  app_port_set_poll_period((poll == NULL) ? 0 : period_ms);
}

static void track_evt_loop_stats(uint64_t start_ticks, uint64_t end_ticks, uint32_t queue_count,
                                 AppEventHandler_t func)
{
    if (queue_count > g_event_loop_stats.max_queue_count) {
      g_event_loop_stats.max_queue_count = queue_count;
    }

    uint32_t frequency = sl_sleeptimer_get_timer_frequency();
    uint32_t exec_time_us = (uint32_t)((end_ticks - start_ticks) * 1000000 / frequency);

    g_event_loop_stats.total_iterations++;
    g_event_loop_stats.total_exec_time_us += exec_time_us;

    if (exec_time_us > g_event_loop_stats.t_ev_max_us) {
      g_event_loop_stats.t_ev_max_us = exec_time_us;
    }

    g_event_loop_stats.t_ev_avg_us = (uint32_t)(g_event_loop_stats.total_exec_time_us / g_event_loop_stats.total_iterations);
    g_event_loop_stats.evt_drops = g_evt_queue_full_count;

    // Warn if execution time exceeds threshold (rate-limit to once per second)
    if (exec_time_us > (MSQ_WARN_TIMEOUT_MS * 1000)) {
      uint64_t now_ms = get_system_time_ms();
      if ((now_ms - g_last_warn_time_ms) >= 1000) {
        // handler=%p matches the address printed by register_periodic_event()
        app_log_level(APP_LOG_LEVEL_WARNING, "WARNING: Event loop handler=%p exceeded %u ms (actual: %lu us, queue: %lu)\n",
                     (void*)func, MSQ_WARN_TIMEOUT_MS, (unsigned long)exec_time_us, (unsigned long)queue_count);
        g_last_warn_time_ms = now_ms;
      }
    }
}

static void track_poll_stats(uint64_t start_ticks, uint64_t end_ticks)
{
  uint32_t poll_us = (uint32_t)((end_ticks - start_ticks) * 1000000 / sl_sleeptimer_get_timer_frequency());
  if (poll_us > g_event_loop_stats.t_poll_max_us) {
    g_event_loop_stats.t_poll_max_us = poll_us;
  }
  if (poll_us > (MSQ_WARN_TIMEOUT_MS * 1000)) {
    uint64_t now_ms = get_system_time_ms();
    if ((now_ms - g_last_warn_time_ms) >= 1000) {
      app_log_level(APP_LOG_LEVEL_WARNING, "WARNING: Loop poll exceeded %u ms (actual: %lu us)\n",
                    MSQ_WARN_TIMEOUT_MS, (unsigned long)poll_us);
      g_last_warn_time_ms = now_ms;
    }
  }
}

uint64_t get_system_time_ms(void)
{
  // Get the raw tick count
   uint64_t uptime_ticks = sl_sleeptimer_get_tick_count64();

   // Get the sleeptimer frequency
   uint32_t frequency = sl_sleeptimer_get_timer_frequency();

   // Calculate uptime in milliseconds
   uint64_t uptime_ms = uptime_ticks * 1000 / frequency;

   return uptime_ms;
}

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  // Post the event to the main application thread
  AppEvent_t e = {
      .func = func,
      .arg = arg
  };
  return post_event(&e);
}

bool app_queue(const AppEvent_t *e)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();   // so that an event that waits counts exactly those ahead of it
  bool ok = app_port_put(e);
  if (ok) {
    g_queued++;
  }
  CORE_EXIT_ATOMIC();
  return ok;
}

static void wake(void *arg)
{
  (void)arg;
}

// In a critical section: @p place no longer waits.
static void leave(app_sure_t *place)
{
  waiting_t *w = place->waiting == FOR_QUEUE ? &g_held : &g_delayed;
  app_sure_t *before = NULL;
  for (app_sure_t *p = w->first; p != place; p = p->next) {
    before = p;
  }
  if (before == NULL) {
    w->first = place->next;
  } else {
    before->next = place->next;
  }
  if (w->last == place) {
    w->last = before;
  }
  place->waiting = 0;
}

// In a critical section: @p place waits for @p what, with the new event. One
// that waits for the queue already keeps its turn.
static void wait_for(uint8_t what, app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t mark)
{
  waiting_t *w = what == FOR_QUEUE ? &g_held : &g_delayed;
  place->event = (AppEvent_t){ .func = func, .arg = arg };
  if (place->waiting == what) {
    if (what == FOR_TIMER) {
      place->mark = mark;
    }
    return;
  }
  if (place->waiting != 0) {
    leave(place);
  }
  place->mark = mark;
  place->waiting = what;
  place->next = NULL;
  if (w->first == NULL) {
    w->first = place;
  } else {
    w->last->next = place;
  }
  w->last = place;
}

// The wake is queued next after what the event waits for, or the queue is full.
// AppMain has a pass to make either way, so it never sleeps on an event that
// waits, nor runs one queued since before it.
void app_hold(app_sure_t *place, AppEventHandler_t func, void *arg)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  wait_for(FOR_QUEUE, place, func, arg, g_queued);
  (void)app_queue(&(AppEvent_t){ .func = wake });
  CORE_EXIT_ATOMIC();
}

void app_run_held(uint32_t queue_count)
{
  while (*(app_sure_t *volatile *)&g_held.first != NULL) {
    AppEvent_t e = { 0 };
    CORE_DECLARE_IRQ_STATE;
    CORE_ENTER_ATOMIC();
    // Until then, events queued before it are still to run.
    if (g_held.first != NULL && (int32_t)(g_taken - g_held.first->mark) >= 0) {
      e = g_held.first->event;
      leave(g_held.first);
    }
    CORE_EXIT_ATOMIC();
    if (e.func == NULL) {
      return;
    }
    app_start_delayed();   // a delayed event waits for the queue in the room it was timed in
    run_event(&e, queue_count);
  }
}

void post_event_sure(app_sure_t *place, AppEventHandler_t func, void *arg)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  bool held = place->waiting == FOR_QUEUE;
  if (held) {
    // Only the event changes: a second in the queue would run it twice.
    wait_for(FOR_QUEUE, place, func, arg, 0);
  } else if (place->waiting == FOR_TIMER) {
    leave(place);   // due now
  }
  CORE_EXIT_ATOMIC();
  if (!held && !app_queue(&(AppEvent_t){ .func = func, .arg = arg })) {
    app_hold(place, func, arg);
  }
}

void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  if (delay_ms == 0) {
    post_event_sure(place, func, arg);
    return;
  }
  uint32_t due = (uint32_t)get_system_time_ms() + delay_ms;
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_ATOMIC();
  wait_for(FOR_TIMER, place, func, arg, due);
  CORE_EXIT_ATOMIC();
  app_start_delayed();
}

// Every event is linked in before its poster comes here, and every room is
// given back before its owner does: whichever is last finds both.
void app_start_delayed(void)
{
  while (*(app_sure_t *volatile *)&g_delayed.first != NULL) {
    void *room = app_port_take();
    if (room == NULL) {
      return;
    }
    AppEvent_t e = { 0 };
    uint32_t due = 0;
    CORE_DECLARE_IRQ_STATE;
    CORE_ENTER_ATOMIC();
    if (g_delayed.first != NULL) {
      e = g_delayed.first->event;
      due = g_delayed.first->mark;
      leave(g_delayed.first);
    }
    CORE_EXIT_ATOMIC();
    if (e.func == NULL) {
      app_port_drop(room);
      continue;
    }
    int32_t left = (int32_t)(due - (uint32_t)get_system_time_ms());
    app_port_delay(room, &e, left > 0 ? (uint32_t)left : 1U);
  }
}

void app_delayed_pending(uint32_t count)
{
  if (count > g_event_loop_stats.delayed_max) {
    g_event_loop_stats.delayed_max = count;
  }
}

const EventLoopStats_t* get_event_loop_stats(void)
{
  return &g_event_loop_stats;
}

void clear_event_loop_stats(void)
{
  g_event_loop_stats.t_ev_max_us = 0;
  g_event_loop_stats.t_ev_avg_us = 0;
  g_event_loop_stats.max_queue_count = 0;
  g_event_loop_stats.total_iterations = 0;
  g_event_loop_stats.total_exec_time_us = 0;
  g_event_loop_stats.evt_drops = 0;
  g_event_loop_stats.t_poll_max_us = 0;
  g_event_loop_stats.delayed_max = 0;
  g_evt_queue_full_count = 0;
}
