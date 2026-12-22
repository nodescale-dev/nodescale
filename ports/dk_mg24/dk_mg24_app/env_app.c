// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The application: packs/demo/apps/envsensor in C, on a simulated sensor.
 *
 * On a WP2 the application is Python in the MicroPython VM's task, and the
 * core reaches it through vm.h. This image has no VM: this task stands where
 * the VM's does (below AppMain, so a slow application never delays the
 * gateway protocol), implements vm.h for the core, and does what envsensor
 * does with the core's own interfaces, the way nodescale.dm does:
 *
 *   - every sample_interval seconds, or at once when the gateway writes
 *     envsns, a reading from the simulated SHT40 (python/lib/sht4x_sim.py:
 *     a 20-minute drift around 22 C and 45 %RH, warmed by the heater) goes
 *     into envsns with its threshold alarms (packs/demo/apps/envsensor/
 *     envalarms.py: latched, with hysteresis);
 *   - `env` shows the last reading.
 *
 * Unlike envsensor it neither advertises a beacon nor scans for tags: the
 * image has no BLE.
 * envsns is compiled into this image's data model rather than registered.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "cmsis_os2.h"
#include "console.h"
#include "data_model.h"
#include "features.h"
#include "vm.h"

#define APP_TASK_PRIORITY   osPriorityBelowNormal
#define APP_STACK_BYTES     3072u
#define FLAG_WRITTEN        0x1u

// sht4x_sim.py
#define SIM_PERIOD_MS   (20u * 60u * 1000u)
#define SIM_HEAT_C      1.5f
#define SIM_HEAT_TAU_MS 60000.0f
#define TWO_PI          6.2831853f

static osThreadId_t s_thread;
static volatile uint32_t s_heartbeat;
static uint32_t s_t0_ms;
static uint32_t s_heated_ms;
static bool s_heated;

static uint32_t now_ms(void)
{
  return (uint32_t)get_system_time_ms();
}

static void read_sensor(float *temp, float *hum)
{
  uint32_t now = now_ms();
  float phase = TWO_PI * (float)((now - s_t0_ms) % SIM_PERIOD_MS) / (float)SIM_PERIOD_MS;
  float t = 22.0f + 2.0f * sinf(phase);
  float rh = 45.0f - 8.0f * sinf(phase);
  if (s_heated) {
    t += SIM_HEAT_C * expf(-(float)(now - s_heated_ms) / SIM_HEAT_TAU_MS);
  }
  *temp = roundf(t * 100.0f) / 100.0f;
  *hum = roundf(rh * 100.0f) / 100.0f;
}

// envalarms.py's _latch(): a high alarm latches above its threshold and
// clears below threshold minus the hysteresis; a low alarm the mirror image.
static uint64_t latch(uint64_t active, unsigned bit, float value, float threshold, float hyst, bool high)
{
  bool on = (active >> bit) & 1u;
  if (high) {
    on = on ? value >= threshold - hyst : value > threshold;
  } else {
    on = on ? value <= threshold + hyst : value < threshold;
  }
  return on ? active | (1ull << bit) : active & ~(1ull << bit);
}

// One sample into envsns, as envsensor's sample(). Returns the interval to
// the next, in ms.
static uint32_t sample(void)
{
  float t, rh;
  read_sensor(&t, &rh);

  const feature_set_t *fs = data_model_find(FEATURE_KEY_ENVSNS);
  (void)data_model_lock(UINT32_MAX);
  envsns_properties_t *e = features_get_envsns();
  uint64_t active = e->alarms_active;
  uint64_t now = active;
  now = latch(now, ENVSNS_ALM_TEMP_HIGH, t, e->temp_high, e->alarm_hyst, true);
  now = latch(now, ENVSNS_ALM_TEMP_LOW, t, e->temp_low, e->alarm_hyst, false);
  now = latch(now, ENVSNS_ALM_HUM_HIGH, rh, e->hum_high, e->alarm_hyst, true);
  now = latch(now, ENVSNS_ALM_HUM_LOW, rh, e->hum_low, e->alarm_hyst, false);
  now &= ~(1ull << ENVSNS_ALM_BRD_ABSENT);   // the simulated sensor always answers
  e->air_temp = t;
  e->humidity = rh;
  e->sensor_ok = true;
  for (unsigned bit = 0; bit <= ENVSNS_ALM_BRD_ABSENT; bit++) {
    if (((now ^ active) >> bit) & 1u) {
      (void)data_model_alarm_set(fs, bit, (now >> bit) & 1u);
    }
  }
  bool heat = e->heater_en;
  uint32_t interval_s = e->sample_interval > 0 ? e->sample_interval : 1u;
  data_model_unlock();

  if (heat) {
    s_heated = true;
    s_heated_ms = now_ms();
  }
  return interval_s * 1000u;
}

static void app_task(void *arg)
{
  (void)arg;
  s_t0_ms = now_ms();
  app_log_info("env: simulated envsensor running\n");
  for (;;) {
    s_heartbeat++;
    uint32_t wait_ms = sample();
    (void)osThreadFlagsWait(FLAG_WRITTEN, osFlagsWaitAny, wait_ms);
  }
}

static void cmd_env(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  (void)data_model_lock(UINT32_MAX);
  envsns_properties_t *e = features_get_envsns();
  float t = e->air_temp;
  float rh = e->humidity;
  bool ok = e->sensor_ok;
  uint64_t alarms = e->alarms_active;
  data_model_unlock();
  printf("\r\nT=%.2f C RH=%.2f %% ok=%s alarms=%#lx (simulated)", (double)t, (double)rh, ok ? "True" : "False",
         (unsigned long)alarms);
}

// ----------------------------------------------------------------- vm.h

void vm_start(void)
{
  cli_register("env", cmd_env, "envsensor: last reading and alarms");
  const osThreadAttr_t attr = {
    .name = "App",
    .stack_size = APP_STACK_BYTES,
    .priority = APP_TASK_PRIORITY,
  };
  s_thread = osThreadNew(app_task, NULL, &attr);
  if (s_thread == NULL) {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: the application task did not start\n");
  }
}

uint32_t vm_heartbeat(void)
{
  return s_heartbeat;
}

// The gateway wrote envsns: sample now, as envsensor's written() does.
void vm_post_written(uint32_t mask)
{
  if ((mask & FEATURE_ENVSNS_ENABLED) && s_thread != NULL) {
    (void)osThreadFlagsSet(s_thread, FLAG_WRITTEN);
  }
}

// No Python, so nothing calls nodescale.dm.validate() and no guard exists.
void vm_post_validate(uint32_t mask)
{
  (void)mask;
}

// No REPL: the console stays the CLI's.
void vm_attach_console(void)
{
  console_give_to_cli();
}

void vm_status(vm_status_t *out)
{
  memset(out, 0, sizeof *out);
  out->app = s_thread != NULL ? VM_APP_RUNNING : VM_APP_NONE;
  strcpy(out->app_dir, "envsensor (C)");
}

const char *vm_version(void)
{
  return "no MicroPython: envsensor simulated in C";
}

bool vm_post_cli(uint8_t slot, uint32_t seq, const char *line)
{
  (void)slot;
  (void)seq;
  (void)line;
  return false;   // no command is registered from Python
}

void vm_wake(void) {}
void vm_interrupt(void) {}
void vm_restart(void) {}
void vm_post_ble(void) {}   // no tag scan or listen, so no window ever waits
void vm_post_net(bool rejoined) { (void)rejoined; }   // no nodescale.net to tell
