// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* app.h — the NodeScale runtime: the AppMain event loop and its post API.
 *
 * Every handler posted here runs in AppMain, one at a time, so application
 * code needs no locks between its own handlers. Shared by the node's images on
 * both chips and by bare-metal coprocessor images.
 * The image starts the runtime from app_init() (app_main_start()) and
 * supplies app_start().
 *
 * Two builds implement it, and an image compiles app.c with one of them:
 * app_rtos.c, where AppMain is a CMSIS-OS2 task (the radios, beside their
 * stacks' tasks), and app_bare.c, where AppMain is the bare-metal main loop
 * (an image with no RTOS). Where they differ, the comments below say so.
 */

#ifndef APP_H
#define APP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "sl_component_catalog.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Application event handler function pointer type
 * @param arg User-defined argument passed to the handler
 */
typedef void (*AppEventHandler_t)(void *);

/**
 * @brief Application event structure
 */
typedef struct {
  AppEventHandler_t func;  ///< Handler function to execute
  void *arg;               ///< Argument to pass to handler
} AppEvent_t;

/**
 * @brief Periodic event handler function pointer type
 * @param arg User-defined argument passed to the handler
 */
typedef void (*PeriodicEventHandler_t)(void *);

/** Where an event waits when there is no room for it: static and zeroed, one
 *  for each event, its poster's (post_event_sure(), post_event_sure_delayed()). */
typedef struct app_sure {
  struct app_sure *next;
  AppEvent_t event;
  uint32_t mark;            // app.c's: when its turn comes
  volatile uint8_t waiting; // app.c's: what it waits for, 0 for nothing
} app_sure_t;

/** A periodic event's timer, for app_timer_cancel(); NULL is none. */
typedef void *app_timer_t;

/**
 * @brief Post an event to the application event queue
 * @param e Pointer to event structure containing handler and argument
 * @return true if queued; false if the queue was full and the event was lost
 * @note For an event whose loss something else makes up for: a dropped periodic
 *       tick is caught by the next one. An event nothing would make up for goes
 *       through post_event_sure(), or its poster checks the result and posts
 *       again (usb_dfu.c's staged chunk write).
 */
bool post_event(const AppEvent_t *e);

/**
 * @brief Post an event handler to the application event queue
 * @param func Handler function to call (executed in AppMain task context)
 * @param arg Argument to pass to handler
 * @return true if queued; false if the queue was full and the event was lost
 */
bool post_event_handler(AppEventHandler_t func, void *arg);

/**
 * @brief Post an event that is never lost, once app_main_start() has made the queue
 * @param place Where it waits when the queue is full: static, this event's alone
 * @param func Handler function to call (executed in AppMain task context)
 * @param arg Argument to pass to handler
 * @note It keeps its turn: AppMain runs it after the events that filled the
 *       queue, and before any posted after it.
 * @note Posted again while it waits, it runs once, with the last @p arg.
 */
void post_event_sure(app_sure_t *place, AppEventHandler_t func, void *arg);

/**
 * @brief Post an event after a delay
 * @param place Where it waits when 16 delayed events are pending: static, this event's alone
 * @param func Handler function to call (executed in AppMain task context)
 * @param arg Argument to pass to handler
 * @param delay_ms Delay in milliseconds before event is posted; 0 is post_event_sure()
 * @note It is never lost, but may be late: with 16 pending its delay goes on in
 *       @p place until one of them has run, and a full queue holds it as
 *       post_event_sure()'s. Posted again while it waits in @p place, it runs
 *       once, with the last @p arg and delay.
 * @note There is no cancelling it: a handler checks that it still applies.
 * @note Not from an interrupt in app_rtos.c, whose timers do not start in one.
 */
void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t delay_ms);

/**
 * @brief Register a periodic event that will be called at regular intervals
 * @param handler Function to call periodically (executed in AppMain task context)
 * @param period_ms Period in milliseconds between calls
 * @return The timer, for app_timer_cancel(), or NULL on failure
 */
app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms);

/**
 * @brief Register a periodic handler that runs in the timer's own context
 * @param handler Function to call periodically (NOT AppMain — bypasses the event queue)
 * @param period_ms Period in milliseconds between calls
 * @return The timer, for app_timer_cancel(), or NULL on failure
 * @note For hard deadlines a queued handler cannot meet: register_periodic_event()
 *       handlers run behind every other event, so one long handler delays them all.
 *       The handler runs in the RTOS timer-service task (app_rtos.c) or in the
 *       sleeptimer's interrupt (app_bare.c). It must be short and must not log
 *       or sleep — it stalls every other timer — and must guard any state it
 *       shares with AppMain.
 */
app_timer_t register_periodic_timer_direct(PeriodicEventHandler_t handler, uint32_t period_ms);

/**
 * @brief Stop a periodic event or direct timer and free it
 * @param timer From register_periodic_event() or register_periodic_timer_direct()
 * @note A tick already queued still runs.
 */
void app_timer_cancel(app_timer_t timer);

/**
 * @brief Get the current system uptime in milliseconds
 * @return Uptime in milliseconds since system start
 */
uint64_t get_system_time_ms(void);

/**
 * @brief Event loop statistics
 */
typedef struct {
  uint32_t t_ev_max_us;           ///< Maximum event handler execution time (microseconds)
  uint32_t t_ev_avg_us;           ///< Average event handler execution time (microseconds)
  uint32_t max_queue_count;       ///< Maximum observed queue depth
  uint64_t total_iterations;      ///< Total event loop iterations
  uint64_t total_exec_time_us;    ///< Accumulated execution time for average calculation
  uint32_t evt_drops;             ///< Total events lost due to queue full
  uint32_t t_poll_max_us;         ///< Maximum loop poll time (app_set_loop_poll; microseconds)
  uint32_t delayed_max;           ///< Most delayed events pending at once, of 16
} EventLoopStats_t;

/**
 * @brief Get current event loop statistics
 * @return Pointer to event loop stats structure
 */
const EventLoopStats_t* get_event_loop_stats(void);

/**
 * @brief Clear event loop statistics (reset to zero)
 */
void clear_event_loop_stats(void);

/**
 * @brief Create the event queue, then start AppMain, which runs the loop
 * @param stack_bytes AppMain's stack (app_rtos.c); unused by app_bare.c, where
 *        the loop runs on the main stack (SL_STACK_SIZE)
 * @note Call from the image's app_init(). app_rtos.c creates the AppMain task
 *       and returns, before the kernel starts: the queue exists before any task
 *       runs, so a stack task the kernel starts ahead of AppMain (the BLE
 *       stack's boot event) can post at once. app_bare.c runs the loop in place
 *       and never returns.
 */
void app_main_start(uint32_t stack_bytes);

/**
 * @brief Implemented by the image: runs once in AppMain, after the event queue
 *        exists and before the first event is dispatched
 * @note Register periodic events and post the first handlers here.
 */
void app_start(void);

/**
 * @brief Run @p poll on every pass of the loop, at least every @p period_ms
 * @param poll Called in AppMain after each dispatch, and after each wait that
 *             found the queue empty; NULL stops polling
 * @param period_ms The longest the loop waits for an event while polling
 * @note For input with no event of its own (the CLI's console). Without a
 *       poll the loop sleeps until an event arrives (app_bare.c: in EM1, until
 *       an interrupt). Call from app_start().
 */
void app_set_loop_poll(void (*poll)(void), uint32_t period_ms);

/** What AppMain is doing, as app_loop_mark() hears it. */
typedef enum {
  APP_LOOP_WAIT = 0,   ///< waiting for an event (app_bare.c: asleep until an interrupt)
  APP_LOOP_EVENT = 1,  ///< running an event's handler
  APP_LOOP_POLL = 2,   ///< running the image's loop poll (app_set_loop_poll)
  APP_LOOP_SDK = 3,    ///< the loop's own work: app_bare.c's sl_main_process_action()
} app_loop_stage_t;

/**
 * @brief The loop moves to @p stage
 * @param stage What AppMain does next
 * @param what  The handler, for APP_LOOP_EVENT; NULL otherwise
 * @note Weak, and nothing by default: an image that keeps a record of what its
 *       loop was doing when its watchdog fired implements it, for example in
 *       RAM the reset keeps, so the boot after says where the loop was stuck.
 *       It runs in AppMain several times a pass, so it must be a few stores,
 *       never a log or a wait. app_rtos.c's wait is not marked.
 */
void app_loop_mark(app_loop_stage_t stage, AppEventHandler_t what);

#ifdef __cplusplus
}
#endif

#endif  // APP_H
