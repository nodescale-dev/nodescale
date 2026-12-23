// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* LED Manager Module Implementation
 *
 * Owns the GREEN and RED indicator LEDs and overlays a once-per-second heartbeat
 * wink on the GREEN LED. See led_mgr.h for the ownership contract.
 */

#include "led_mgr.h"
#include "app.h"
#include "app_log.h"

// -----------------------------------------------------------------------------
//                              Configuration
// -----------------------------------------------------------------------------

#define PHASE_MIN_MS  50
#define PHASE_MAX_MS  10000

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------

// Steady state each LED should hold between winks. Written by led_mgr_set() from
// any task context (word-atomic); read by the heartbeat handlers in AppMain.
static bool s_base[LED_MGR_COUNT] = { false, false };

// Heartbeat enable and timing -- touched only from AppMain (the phase handler,
// led_mgr_set_heartbeat() and led_mgr_set_pattern()).
static bool s_hb_enabled = true;
static uint16_t s_on_ms = LED_MGR_HEARTBEAT_ON_MS;
static uint16_t s_off_ms = LED_MGR_HEARTBEAT_OFF_MS;
static bool s_wink;          // GREEN is in the inverted phase

// -----------------------------------------------------------------------------
//                          Static Function Declarations
// -----------------------------------------------------------------------------

static void drive(led_mgr_id_t id, bool on);
static void phase(void *arg);

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

void led_mgr_init(void)
{
    app_log_level(APP_LOG_LEVEL_INFO, "Initializing LED manager\n");
    static app_sure_t s_later;
    post_event_sure_delayed(&s_later, phase, NULL, s_off_ms);
}

void led_mgr_set(led_mgr_id_t id, bool on)
{
    s_base[id] = on;
    drive(id, on);
}

bool led_mgr_get(led_mgr_id_t id)
{
    return s_base[id];
}

void led_mgr_set_heartbeat(bool enable)
{
    s_hb_enabled = enable;
}

static uint16_t clamp_phase(uint16_t ms)
{
    return ms < PHASE_MIN_MS ? PHASE_MIN_MS : (ms > PHASE_MAX_MS ? PHASE_MAX_MS : ms);
}

void led_mgr_set_pattern(uint16_t on_ms, uint16_t off_ms)
{
    s_on_ms = clamp_phase(on_ms);
    s_off_ms = clamp_phase(off_ms);
}

void led_mgr_get_pattern(uint16_t *on_ms, uint16_t *off_ms)
{
    *on_ms = s_on_ms;
    *off_ms = s_off_ms;
}

// -----------------------------------------------------------------------------
//                          Static Function Definitions
// -----------------------------------------------------------------------------

static void drive(led_mgr_id_t id, bool on)
{
    const sl_led_t *led = led_mgr_leds[id];
    if (led == NULL) {
        return;
    }
    if (on) {
        sl_led_turn_on(led);
    } else {
        sl_led_turn_off(led);
    }
}

// Alternate GREEN between inverted (the wink) and its base state. Each phase
// is an AppMain event that schedules the next, so the blinking stops when the
// loop does. While the heartbeat is off, hold the base state but keep phasing.
static void phase(void *arg)
{
    (void)arg;
    s_wink = s_hb_enabled && !s_wink;
    drive(LED_MGR_GREEN, s_wink ? !s_base[LED_MGR_GREEN] : s_base[LED_MGR_GREEN]);
    static app_sure_t s_later;
    post_event_sure_delayed(&s_later, phase, NULL, s_wink ? s_on_ms : s_off_ms);
}
