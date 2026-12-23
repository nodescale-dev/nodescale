// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// AppMain's loop (runtime/app.c) with each of its two builds: app_rtos.c over a
// message queue and timers that this file plays, and app_bare.c (APP_BARE) over
// its own ring and a sleeptimer. One thread plays everything: time goes on, and
// timers fire, where AppMain would sleep, or inside a handler that takes long.
//
// It checks that a delayed event whose time comes while the queue is full runs,
// once; that one posted again while it waits runs once, with the last argument;
// that the events that wait keep their turn, before any posted after them; that
// nothing runs, the watchdog's feed included, while AppMain is stuck; and that
// a delayed event is late, not lost, when 16 others are pending; and, with
// app_rtos.c, that a download (ota/tftp_get.c) ends.

#include <setjmp.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "app_port.h"
#ifdef APP_BARE
#include "em_device.h"
#include "sl_sleeptimer.h"
#define BUILD_NAME "app_bare"
#else
#include "cmsis_os2.h"
#include "core_port.h"
#include "net_port.h"
#include "ota/tftp_get.h"
#include "sl_sleeptimer.h"
#define BUILD_NAME "app_rtos"
#endif

#include "../../runtime/app.c"   // for its counts of the events queued and taken

#define PLACES 16   // MAX_PENDING_DELAYED_EVENTS

static int s_failures;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      printf("FAIL %s %s:%d: %s\n", BUILD_NAME, __FILE__, __LINE__, #cond); \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

// ------------------------------------------------------------ time and timers

typedef struct {
  void *key;                 // the handle its owner names it by
  void (*fire)(void *key, void *data);
  void *data;
  uint64_t due;              // 0: not running
  uint32_t period;
} fake_timer_t;

static uint64_t s_now = 1000;
static uint64_t s_until;
static jmp_buf s_out;
static fake_timer_t s_timers[64];
static bool s_no_timers;     // a timer does not start

uint64_t sl_sleeptimer_get_tick_count64(void) { return s_now; }
uint32_t sl_sleeptimer_get_timer_frequency(void) { return 1000; }

static bool timer_start(void *key, void (*fire)(void *, void *), void *data, uint32_t ms, uint32_t period)
{
  if (s_no_timers) {
    return false;
  }
  for (size_t i = 0; i < sizeof s_timers / sizeof s_timers[0]; i++) {
    if (s_timers[i].due == 0) {
      s_timers[i] = (fake_timer_t){ key, fire, data, s_now + ms, period };
      return true;
    }
  }
  abort();
}

static void timer_stop(void *key)
{
  for (size_t i = 0; i < sizeof s_timers / sizeof s_timers[0]; i++) {
    if (s_timers[i].key == key) {
      s_timers[i].due = 0;
    }
  }
}

// Fires the next timer due by @p until, in the timers' own context. False: none.
static bool fire_next(uint64_t until)
{
  fake_timer_t *next = NULL;
  for (size_t i = 0; i < sizeof s_timers / sizeof s_timers[0]; i++) {
    if (s_timers[i].due != 0 && s_timers[i].due <= until && (next == NULL || s_timers[i].due < next->due)) {
      next = &s_timers[i];
    }
  }
  if (next == NULL) {
    return false;
  }
  if (next->due > s_now) {
    s_now = next->due;
  }
  next->due = next->period != 0 ? next->due + next->period : 0;
  next->fire(next->key, next->data);
  return true;
}

// AppMain would sleep: a timer ends that, or the run's time does.
static void idle(void)
{
  if (!fire_next(s_until)) {
    s_now = s_until;
    longjmp(s_out, 1);
  }
}

// A handler that takes @p ms.
static void take_ms(uint32_t ms)
{
  uint64_t end = s_now + ms;
  while (fire_next(end)) {
  }
  s_now = end;
}

#ifdef APP_BARE
typedef struct {
  sl_sleeptimer_timer_callback_t callback;
  void *data;
} sleeptimer_call_t;
static sleeptimer_call_t s_calls[256];
static int s_ncalls;

static void call_fire(void *key, void *data)
{
  sleeptimer_call_t *c = data;
  c->callback(key, c->data);
}

static sl_status_t start(sl_sleeptimer_timer_handle_t *handle, uint32_t ms, sl_sleeptimer_timer_callback_t callback,
                         void *data, uint32_t period)
{
  sleeptimer_call_t *c = &s_calls[s_ncalls++ % 256];
  *c = (sleeptimer_call_t){ callback, data };
  return timer_start(handle, call_fire, c, ms, period) ? SL_STATUS_OK : (sl_status_t)1;
}

sl_status_t sl_sleeptimer_start_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                         sl_sleeptimer_timer_callback_t callback, void *data,
                                         uint8_t priority, uint16_t flags)
{
  (void)priority;
  (void)flags;
  return start(handle, ms, callback, data, 0);
}

sl_status_t sl_sleeptimer_start_periodic_timer_ms(sl_sleeptimer_timer_handle_t *handle, uint32_t ms,
                                                  sl_sleeptimer_timer_callback_t callback, void *data,
                                                  uint8_t priority, uint16_t flags)
{
  (void)priority;
  (void)flags;
  return start(handle, ms, callback, data, ms);
}

sl_status_t sl_sleeptimer_stop_timer(sl_sleeptimer_timer_handle_t *handle)
{
  timer_stop(handle);
  return SL_STATUS_OK;
}

void __WFI(void) { idle(); }
#else
// ------------------------------------------------------------ the RTOS

static struct {
  uint32_t cap, size, head, count;
  AppEvent_t item[32];
} s_queue;
static bool s_refuse_next;   // the next put finds the queue full, though AppMain has since emptied it
static void unmasked(void);
static void (*s_on_take)(void);   // once, as AppMain has taken an event and done nothing with it yet

osMessageQueueId_t osMessageQueueNew(uint32_t msg_count, uint32_t msg_size, const osMessageQueueAttr_t *attr)
{
  (void)attr;
  CHECK(msg_count <= 32 && msg_size == sizeof(AppEvent_t));
  s_queue.cap = msg_count;
  return &s_queue;
}

osStatus_t osMessageQueuePut(osMessageQueueId_t queue, const void *msg, uint8_t prio, uint32_t timeout)
{
  (void)queue;
  (void)prio;
  CHECK(timeout == 0);
  if (s_refuse_next || s_queue.count == s_queue.cap) {
    s_refuse_next = false;
    return osErrorResource;
  }
  s_queue.item[(s_queue.head + s_queue.count++) % s_queue.cap] = *(const AppEvent_t *)msg;
  unmasked();   // a task above the poster may run now, unless interrupts are masked
  return osOK;
}

osStatus_t osMessageQueueGet(osMessageQueueId_t queue, void *msg, uint8_t *prio, uint32_t timeout)
{
  (void)queue;
  (void)prio;
  uint64_t end = timeout == osWaitForever ? UINT64_MAX : s_now + timeout;
  while (s_queue.count == 0) {
    if (end > s_until) {
      idle();
    } else if (!fire_next(end)) {
      s_now = end;
      return osErrorTimeout;
    }
  }
  *(AppEvent_t *)msg = s_queue.item[s_queue.head];
  s_queue.head = (s_queue.head + 1) % s_queue.cap;
  s_queue.count--;
  if (s_on_take != NULL) {
    void (*then)(void) = s_on_take;
    s_on_take = NULL;
    then();
  }
  return osOK;
}

uint32_t osMessageQueueGetCount(osMessageQueueId_t queue)
{
  (void)queue;
  return s_queue.count;
}

static osThreadFunc_t s_appmain;

osThreadId_t osThreadNew(osThreadFunc_t func, void *argument, const osThreadAttr_t *attr)
{
  (void)attr;
  s_appmain = func;
  func(argument);
  return NULL;
}

uint32_t osKernelGetTickFreq(void) { return 1000; }

typedef struct {
  osTimerFunc_t func;
  osTimerType_t type;
  void *arg;
  bool used;
} os_timer_t;
static os_timer_t s_os_timers[64];


osTimerId_t osTimerNew(osTimerFunc_t func, osTimerType_t type, void *argument, const osTimerAttr_t *attr)
{
  (void)attr;
  for (size_t i = 0; i < sizeof s_os_timers / sizeof s_os_timers[0]; i++) {
    if (!s_os_timers[i].used) {
      s_os_timers[i] = (os_timer_t){ func, type, argument, true };
      return &s_os_timers[i];
    }
  }
  return NULL;
}

static void os_fire(void *key, void *data)
{
  (void)data;
  os_timer_t *t = key;
  t->func(t->arg);
}

osStatus_t osTimerStart(osTimerId_t timer, uint32_t ticks)
{
  os_timer_t *t = timer;
  return timer_start(t, os_fire, NULL, ticks, t->type == osTimerPeriodic ? ticks : 0) ? osOK : osError;
}

osStatus_t osTimerDelete(osTimerId_t timer)
{
  timer_stop(timer);
  ((os_timer_t *)timer)->used = false;
  return osOK;
}
#endif

static int s_masked;                // critical sections open
static void (*s_on_unmask)(void);   // as the outermost ends

// Where another task or an interrupt may come.
static void unmasked(void)
{
  if (s_masked == 0 && s_on_unmask != NULL) {
    s_on_unmask();
  }
}

void core_enter(void) { s_masked++; }
void core_exit(void)
{
  CHECK(s_masked > 0);
  s_masked--;
  unmasked();
}

// ------------------------------------------------------------ the image

void app_start(void) { }

// Runs AppMain for @p ms, or on for @p ms once started.
static void run(uint32_t ms)
{
  s_until = s_now + ms;
  if (setjmp(s_out) == 0) {
#ifndef APP_BARE
    if (s_appmain != NULL) {
      s_appmain(NULL);
    }
#endif
    app_main_start(4096);
  }
}

// What ran, in order.
static int s_ran[256];
static int s_nran;

static void note(void *arg)
{
  if (s_nran == (int)(sizeof s_ran / sizeof s_ran[0])) {
    printf("FAIL %s: AppMain runs without end\n", BUILD_NAME);
    exit(1);
  }
  s_ran[s_nran++] = (int)(intptr_t)arg;
}

static int times(int id)
{
  int n = 0;
  for (int i = 0; i < s_nran; i++) {
    n += s_ran[i] == id;
  }
  return n;
}

#define ID(n) ((void *)(intptr_t)(n))

// Queued events note 1, 2 and so on, until the queue is full: how many it took.
static int fill(void)
{
  int n = 0;
  while (post_event_handler(note, ID(n + 1))) {
    n++;
  }
  return n;
}

// ------------------------------------------------------------ the cases

static app_sure_t s_place[PLACES + 4];   // post_event_sure()'s
static app_sure_t s_later[2 * PLACES];   // post_event_sure_delayed()'s

// A handler that keeps AppMain for 20 ms, the queue full from its start.
static void busy_20(void *arg)
{
  (void)arg;
  (void)fill();
  take_ms(20);
}

static void a_delayed_event_outlives_a_full_queue(void)
{
  s_nran = 0;
  post_event_sure_delayed(&s_later[0], note, ID(100), 10);
  CHECK(post_event_handler(busy_20, NULL));
  run(1000);
  CHECK(times(100) == 1);
  post_event_sure_delayed(&s_later[0], note, ID(101), 0);
  run(1000);
  CHECK(times(101) == 1);
  (void)fill();
  post_event_sure_delayed(&s_later[0], note, ID(102), 0);
  run(1000);
  CHECK(times(102) == 1);
}


static void events_that_wait_keep_their_order(void)
{
  s_nran = 0;
  int n = fill();
  post_event_sure(&s_place[0], note, ID(100));
  post_event_sure(&s_place[1], note, ID(101));
  run(1000);
  CHECK(s_nran == n + 2);
  for (int i = 0; i < n; i++) {
    CHECK(s_ran[i] == i + 1);
  }
  CHECK(s_ran[n] == 100 && s_ran[n + 1] == 101);
}

static void one_posted_again_runs_once_with_the_last_argument(void)
{
  s_nran = 0;
  (void)fill();
  post_event_sure(&s_place[0], note, ID(100));
  post_event_sure(&s_place[0], note, ID(101));
  run(1000);
  CHECK(times(100) == 0 && times(101) == 1);
  post_event_sure(&s_place[0], note, ID(102));   // its place is free again
  run(1000);
  CHECK(times(102) == 1);
}

// Posts again the event that waits, now that the queue has room.
static void post_103(void *arg)
{
  (void)arg;
  post_event_sure(&s_place[0], note, ID(103));
}

static void one_posted_again_with_room_runs_once(void)
{
  s_nran = 0;
  CHECK(post_event_handler(post_103, NULL));
  int n = fill();
  post_event_sure(&s_place[0], note, ID(100));
  run(1000);
  CHECK(s_nran == n + 1 && s_ran[n] == 103);
}

// Takes the room an event left, then posts again the one that waits.
static void post_60_and_103(void *arg)
{
  CHECK(post_event_handler(note, ID(60)));
  post_103(arg);
}

static void one_posted_again_keeps_its_turn(void)
{
  s_nran = 0;
  CHECK(post_event_handler(post_60_and_103, NULL));
  int n = fill();
  post_event_sure(&s_place[0], note, ID(100));
  run(1000);
  CHECK(s_nran == n + 2 && s_ran[n] == 103 && s_ran[n + 1] == 60);
}

// The last post says when, whatever the event waits for.
static void one_posted_again_takes_the_last_delay(void)
{
  s_nran = 0;
  (void)fill();
  post_event_sure(&s_place[0], note, ID(100));
  post_event_sure(&s_place[1], note, ID(101));
  post_event_sure(&s_place[2], note, ID(102));
  post_event_sure_delayed(&s_place[1], note, ID(103), 500);
  post_event_sure_delayed(&s_place[2], note, ID(104), 500);
  post_event_sure(&s_place[3], note, ID(105));
  run(499);
  CHECK(times(100) == 1 && times(105) == 1 && times(103) == 0 && times(104) == 0);
  run(2);
  CHECK(times(103) == 1 && times(104) == 1 && times(101) == 0 && times(102) == 0);

  s_nran = 0;
  for (int i = 0; i < PLACES; i++) {
    post_event_sure_delayed(&s_later[i], note, ID(100 + i), 5000);
  }
  post_event_sure_delayed(&s_later[PLACES], note, ID(150), 9000);   // no room: it waits for one
  post_event_sure(&s_later[PLACES], note, ID(151));
  run(1);
  CHECK(s_nran == 1 && s_ran[0] == 151);
  run(10000);
  CHECK(times(150) == 0 && s_nran == PLACES + 1);
}

// The loop's poll, after AppMain found the queue empty: fills it, and one waits.
static int s_filled;
static void poll_fills(void)
{
  if (s_filled == 0) {
    s_filled = fill();
    post_event_sure(&s_place[0], note, ID(100));
  }
}

static void one_that_waits_from_an_empty_pass_keeps_its_turn(void)
{
  s_nran = 0;
  s_filled = 0;
  app_set_loop_poll(poll_fills, 10);
  run(1000);
  app_set_loop_poll(NULL, 0);
  CHECK(s_filled > 0 && s_nran == s_filled + 1 && s_ran[s_nran - 1] == 100);
  run(1000);
}

// New work: an event that posts the next, for a while.
static int s_work;
static void work(void *arg)
{
  note(ID(200));
  if (--s_work > 0) {
    CHECK(post_event_handler(work, arg));
  }
}

static void new_work_runs_after_them_and_is_not_kept_out(void)
{
  s_nran = 0;
  s_work = 40;
  CHECK(post_event_handler(work, NULL));   // its next is posted after the events that wait
  int n = fill();
  for (int i = 0; i < PLACES; i++) {
    post_event_sure(&s_place[i], note, ID(100 + i));
  }
  run(1000);
  CHECK(s_nran == n + PLACES + 40);
  CHECK(s_ran[0] == 200);
  for (int i = 0; i < n; i++) {
    CHECK(s_ran[1 + i] == i + 1);
  }
  for (int i = 0; i < PLACES; i++) {
    CHECK(s_ran[1 + n + i] == 100 + i);
  }
  CHECK(times(200) == 40);
}

// An event that fills the queue and waits again, each time it runs.
static int s_again;
static app_sure_t s_again_place;
static void again(void *arg)
{
  note(ID(300));
  if (--s_again > 0) {
    (void)fill();
    post_event_sure(&s_again_place, again, arg);
  }
}

static void one_that_waits_again_takes_a_new_turn(void)
{
  s_nran = 0;
  int n = fill();
  s_again = 5;
  post_event_sure(&s_again_place, again, NULL);
  run(1000);
  CHECK(times(300) == 5 && s_nran == 5 * (n + 1));
  for (int i = 0; i < 5; i++) {
    CHECK(s_ran[i * (n + 1) + n] == 300);
  }
}

#ifndef APP_BARE
// The same when AppMain found the queue empty as the first ran.
static void one_that_waits_again_leaves_the_queue_its_turn(void)
{
  s_nran = 0;
  s_again = 2;
  s_refuse_next = true;
  post_event_sure(&s_again_place, again, NULL);
  run(1000);
  int n = s_nran - 2;
  CHECK(n >= 10 && s_ran[0] == 300 && s_ran[s_nran - 1] == 300);
}
#endif

#ifndef APP_BARE
// A task above AppMain fills the place of the event AppMain has just taken, and
// one waits, before AppMain goes on.
static void refill(void)
{
  CHECK(post_event_handler(note, ID(50)));
  post_event_sure(&s_place[0], note, ID(100));
}

static void one_that_waits_as_an_event_is_taken_keeps_its_turn(void)
{
  s_nran = 0;
  int n = fill();
  s_on_take = refill;
  run(1000);
  CHECK(s_nran == n + 2 && s_ran[n] == 50 && s_ran[n + 1] == 100);
}
#endif

static int s_fed;
static void feed(void *arg)
{
  (void)arg;
  s_fed++;
}

static int s_ran_while_stuck;
static void stuck(void *arg)
{
  (void)arg;
  (void)fill();
  int ran = s_nran;
  int fed = s_fed;
  take_ms(60000);
  s_ran_while_stuck = (s_nran - ran) + (s_fed - fed);
}

static void a_stuck_appmain_stays_stuck(void)
{
  s_nran = 0;
  app_timer_t t = register_periodic_event(feed, 1000);
  CHECK(t != NULL);
  post_event_sure_delayed(&s_later[0], note, ID(100), 10);
  run(5000);
  CHECK(s_fed >= 4 && times(100) == 1);
  s_ran_while_stuck = -1;
  post_event_sure_delayed(&s_later[0], note, ID(101), 10);
  CHECK(post_event_handler(stuck, NULL));
  post_event_sure(&s_place[0], note, ID(102));
  run(61000);
  CHECK(s_ran_while_stuck == 0);
  CHECK(times(101) == 1 && times(102) == 1);
  app_timer_cancel(t);
  run(1000);
}

static void one_too_many_is_late_and_not_lost(void)
{
  s_nran = 0;
  clear_event_loop_stats();
  for (int i = 0; i < PLACES; i++) {
    post_event_sure_delayed(&s_later[i], note, ID(100 + i), 5000);
  }
  CHECK(get_event_loop_stats()->delayed_max == PLACES);
  post_event_sure_delayed(&s_later[PLACES], note, ID(150), 2000);       // due before there is room
  post_event_sure_delayed(&s_later[PLACES + 1], note, ID(151), 9000);   // after
  post_event_sure_delayed(&s_later[PLACES + 2], note, ID(152), 2000);
  post_event_sure_delayed(&s_later[PLACES + 2], note, ID(153), 8000);   // posted again while it waits
  run(4999);
  CHECK(s_nran == 0);
  run(2);
  for (int i = 0; i < PLACES; i++) {
    CHECK(times(100 + i) == 1);
  }
  CHECK(times(150) == 1 && s_nran == PLACES + 1);
  run(2998);
  CHECK(times(153) == 0);
  run(1);
  CHECK(times(153) == 1 && times(152) == 0 && times(151) == 0);
  run(1000);
  CHECK(times(151) == 1);

  // The timers do not start: early, not lost.
  s_no_timers = true;
  post_event_sure_delayed(&s_later[0], note, ID(160), 2000);
  s_no_timers = false;
  run(1);
  CHECK(times(160) == 1);
}

// A delayed event is posted again, due now, as the first post has taken a room
// for it: nothing is left to time, and the room is given back.
static int s_unmasked;
static void due_now(void)
{
  if (++s_unmasked == 2) {   // linked in, then the room taken
    s_on_unmask = NULL;
    post_event_sure(&s_later[0], note, ID(100));
  }
}

static void a_room_with_nothing_to_time_is_given_back(void)
{
  s_nran = 0;
  s_unmasked = 0;
  s_on_unmask = due_now;
  post_event_sure_delayed(&s_later[0], note, ID(101), 10);
  CHECK(s_on_unmask == NULL);
  run(1000);
  CHECK(s_nran == 1 && s_ran[0] == 100);
  for (int i = 0; i < PLACES; i++) {
    post_event_sure_delayed(&s_later[i], note, ID(110 + i), i < PLACES - 1 ? 5000 : 1000);
  }
  run(1001);
  CHECK(times(110 + PLACES - 1) == 1);   // the last has a room too
  run(5000);
}

// All 16, and as many again, come while the queue is full: each waits for
// the queue in the room it was timed in, and gives it to the next.
static void they_wait_for_the_queue_and_for_room_at_once(void)
{
  s_nran = 0;
  for (int i = 0; i < 2 * PLACES; i++) {
    post_event_sure_delayed(&s_later[i], note, ID(100 + i), 10);
  }
  CHECK(post_event_handler(busy_20, NULL));
  run(1000);
  for (int i = 0; i < 2 * PLACES; i++) {
    CHECK(times(100 + i) == 1);
  }
}

// An event that posts itself again, as a download's poll does: the latest
// always goes on, at its own pace.
static uintptr_t s_session;
static int s_polls;
static app_sure_t s_poll_later;
static void session_poll(void *arg)
{
  if ((uintptr_t)arg == s_session) {
    s_polls++;
    post_event_sure_delayed(&s_poll_later, session_poll, arg, 500);
  }
}

static void a_poll_goes_on(void)
{
  for (int i = 0; i < 3 * PLACES; i++) {
    s_session++;
    post_event_sure_delayed(&s_poll_later, session_poll, (void *)s_session, 500);
    run(5);
  }
  s_polls = 0;
  run(10000);
  CHECK(s_polls >= 18 && s_polls <= 20);
  s_session++;
  run(1000);
}

#ifndef APP_BARE
// ------------------------------------------------------------ a real download

static net_udp_rx_cb_t s_rx;
static int s_sent;
static int s_done;

bool core_post(core_fn_t fn, void *arg) { return post_event_handler(fn, arg); }
void core_post_delayed(core_place_t *place, core_fn_t fn, void *arg, uint32_t delay_ms)
{
  post_event_sure_delayed((app_sure_t *)place, fn, arg, delay_ms);
}
uint32_t core_random32(void) { return 1234; }
uint64_t core_uptime_ms(void) { return s_now; }

net_udp_t net_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx)
{
  (void)port, (void)hop_limit, (void)ctx;
  s_rx = rx_cb;
  return (net_udp_t)&s_rx;
}
void net_udp_close(net_udp_t udp) { (void)udp; }
int net_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t dst_port, const uint8_t *data, size_t len)
{
  (void)udp, (void)dst, (void)dst_port, (void)data, (void)len;
  s_sent++;
  return 0;
}

static void download_done(tftp_get_result_t result, void *ctx)
{
  (void)result, (void)ctx;
  s_done++;
}

// tftp_get.c itself: one its server never answers asks again and gives up,
// whatever else is pending.
static void a_download_always_ends(void)
{
  static const net_addr_t gateway = { .bytes = { 0xfd, 1 } };
  static const tftp_get_sink_t sink = { .on_done = download_done };
  static const uint8_t not_found[] = { 0, 5, 0, 1, 'n', 0 };
  for (int i = 0; i < 3 * PLACES; i++) {
    CHECK(tftp_get_start(&gateway, "f", 1, &sink, NULL));
    run(5);
    s_rx((net_udp_t)&s_rx, &gateway, 40000, not_found, sizeof not_found, 64, NULL);
    run(1);
  }
  CHECK(s_done == 3 * PLACES);
  s_sent = 0;
  CHECK(tftp_get_start(&gateway, "f", 1, &sink, NULL));
  run(600000);
  CHECK(s_sent > 1);
  CHECK(s_done == 3 * PLACES + 1 && !tftp_get_active());
}

// The queue refused it, and AppMain emptied the queue and slept before the
// event was linked in.
static void appmain_wakes_for_an_event_that_waits(void)
{
  s_nran = 0;
  s_refuse_next = true;
  post_event_sure(&s_place[0], note, ID(100));
  run(1000);
  CHECK(times(100) == 1);

  post_event_sure_delayed(&s_later[0], note, ID(101), 10);
  s_refuse_next = true;
  run(1000);
  CHECK(times(101) == 1);
}

// The same, and another event comes as soon as that one waits.
static void come_after(void)
{
  if (s_place[0].waiting != 0) {
    s_on_unmask = NULL;
    CHECK(post_event_handler(note, ID(60)));
  }
}

static void nothing_comes_before_one_that_waits(void)
{
  s_nran = 0;
  s_refuse_next = true;
  s_on_unmask = come_after;
  post_event_sure(&s_place[0], note, ID(100));
  CHECK(s_on_unmask == NULL);
  run(1000);
  CHECK(s_nran == 2 && s_ran[0] == 100 && s_ran[1] == 60);
}

// A task above the poster waits as soon as the queue is full: the event that
// filled the queue is ahead of it.
static void wait_once_full(void)
{
  if (s_queue.count == s_queue.cap) {
    s_on_unmask = NULL;
    post_event_sure(&s_place[0], note, ID(100));
  }
}

static void one_that_waits_as_an_event_is_queued_comes_after_it(void)
{
  s_nran = 0;
  s_on_unmask = wait_once_full;
  int n = fill();
  CHECK(s_on_unmask == NULL);
  run(1000);
  CHECK(s_nran == n + 1 && s_ran[n - 1] == n && s_ran[n] == 100);
}
#endif

int main(void)
{
  run(0);   // the queue is made as AppMain starts
  a_delayed_event_outlives_a_full_queue();
  events_that_wait_keep_their_order();
  g_queued = g_taken = UINT32_MAX - 5;   // the counts pass 32 bits as events wait
  events_that_wait_keep_their_order();
  one_posted_again_runs_once_with_the_last_argument();
  one_posted_again_with_room_runs_once();
  one_posted_again_keeps_its_turn();
  one_posted_again_takes_the_last_delay();
  one_that_waits_from_an_empty_pass_keeps_its_turn();
  new_work_runs_after_them_and_is_not_kept_out();
  one_that_waits_again_takes_a_new_turn();
  a_stuck_appmain_stays_stuck();
  one_too_many_is_late_and_not_lost();
  they_wait_for_the_queue_and_for_room_at_once();
  a_room_with_nothing_to_time_is_given_back();
  a_poll_goes_on();
#ifndef APP_BARE
  one_that_waits_again_leaves_the_queue_its_turn();
  one_that_waits_as_an_event_is_taken_keeps_its_turn();
  appmain_wakes_for_an_event_that_waits();
  nothing_comes_before_one_that_waits();
  one_that_waits_as_an_event_is_queued_comes_after_it();
  a_download_always_ends();
#endif
  if (s_failures != 0) {
    printf("test_app_loop (%s): %d failed\n", BUILD_NAME, s_failures);
    return 1;
  }
  printf("test_app_loop (%s): ok\n", BUILD_NAME);
  return 0;
}
