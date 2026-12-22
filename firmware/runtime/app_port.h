// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* app_port.h — between the runtime's loop (app.c) and the build that hosts it
 * (app_rtos.c or app_bare.c). Private to runtime/; images use app.h.
 *
 * The build owns the queue, the wait and the timers; app.c owns what a pass
 * of the loop does with an event and the statistics it keeps. */

#ifndef APP_PORT_H
#define APP_PORT_H

#include <stdint.h>
#include "app.h"

/** One pass of the loop, after the wait: run @p e (NULL when the wait found
 *  nothing), then the image's poll, and keep the statistics. @p queue_count
 *  is the queue's depth before the wait. */
void app_loop_pass(const AppEvent_t *e, uint32_t queue_count);

/** The queue was full and @p count events were lost: count them, and log
 *  the first of a burst. It logs, so app_bare.c, whose posts come from
 *  interrupts, tallies drops there and reports them from AppMain. */
void app_loop_dropped(uint32_t count);

/** How many events the queue holds: the build's. */
extern const uint32_t app_port_queue_events;

/** Queue @p e if there is room, counting nothing: the build's. Any context. */
bool app_port_post(const AppEvent_t *e);

/** Have @p func(@p arg), which the full queue refused, wait in @p place for
 *  AppMain. Any context. */
void app_hold(app_sure_t *place, AppEventHandler_t func, void *arg);

/** Whether an event waits: the loop then waits for nothing else. */
bool app_held(void);

/** Run the events that wait whose turn has come, oldest first: the events that
 *  were queued before them have run, and none queued since. AppMain calls it
 *  after each pass; an event that waits again takes a new turn.
 *  @p empty: the pass found the queue empty. @p queue_count as app_loop_pass()'s. */
void app_run_held(bool empty, uint32_t queue_count);

/** Room to time one delayed event, or NULL with all 16 taken: the build's. Any
 *  context. app_port_delay() uses it, app_port_drop() gives it back. */
void *app_port_take(void);
void app_port_drop(void *room);

/** Post @p e after @p delay_ms, in @p room: the build's. Any context. */
void app_port_delay(void *room, const AppEvent_t *e, uint32_t delay_ms);

/** Room for a delayed event was given back: time the ones that wait for it. Any context. */
void app_start_delayed(void);

/** @p count delayed events are pending. */
void app_delayed_pending(uint32_t count);

/** The image set (period_ms > 0) or cleared (0) its loop poll: the build
 *  bounds its wait for an event to @p period_ms. */
void app_port_set_poll_period(uint32_t period_ms);

#endif /* APP_PORT_H */
