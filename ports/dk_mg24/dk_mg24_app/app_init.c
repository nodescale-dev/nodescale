// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Starts the AppMain task, which runs the NodeScale runtime's event loop
// (firmware/runtime/app.c), and says what it does first. The node core (the
// data model, the network, the CLI and the MicroPython VM and its
// supervisor) runs on the kit's one chip beside OpenThread, which it calls
// directly (ports/thread/node/net_thread_ot.c). The kit has no coprocessor
// and no BLE. The console and the log are on the kit's VCOM.

#include <stdio.h>

#include "sl_main_init.h"
#include "cmsis_os2.h"
#include "antenna.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "console.h"
#include "core_port.h"
#include "dm_core.h"
#include "fault.h"
#include "features.h"
#include "fw_trial_port.h"
#include "led_mgr.h"
#include "log_ring.h"
#include "modnodescale.h"
#include "net_core.h"
#include "ota_mgr.h"
#include "port_core.h"
#include "reset.h"
#include "safe_out.h"
#include "site_key.h"
#include "sl_simple_led_instances.h"
#include "supervisor.h"
#include "sys_core.h"
#include "thread_radio_ot.h"
#include "uart_console.h"
#include "vm.h"

// LED0 (PD04) and LED1 (PC08), owned by led_mgr.
const sl_led_t *const led_mgr_leds[LED_MGR_COUNT] = {
  [LED_MGR_GREEN] = &sl_led_led0,
  [LED_MGR_RED]   = &sl_led_led1,
};

// MCU watchdog: 262145 cycles of the 32.768 kHz LF branch, 8.0 s, as on
// wp2_mg24_app: WDOG0CLK is the LF clock, the LFXO.
#define WDOG_PERIOD_SEL wdogPeriod_256k
#define WDOG_FEED_PERIOD_MS 1000

// The console's iostream instance: EUSART0 TX PA05 / RX PA06, RTS/CTS on
// PA07/PA08, 115200 baud, through the kit's J-Link.
#define CONSOLE_UART_NAME   "vcom"

// The console's input is read from the loop every LOOP_POLL_MS.
#define LOOP_POLL_MS  5

#define APP_STACK_SIZE_BYTES  (8192UL)

// The tokenized log's ring (core/log_ring.h): kept across a reset, so a
// crash's last records reach the gateway after it.
#define LOG_RING_BYTES (LOG_RING_HEADER_SIZE + 2048)
static uint32_t s_log_ring[LOG_RING_BYTES / sizeof(uint32_t)] __attribute__((section(".noinit")));

void app_init(void)
{
  // First: an output an application declared safe goes to its safe state
  // before any task runs (safe_out.h).
  safe_out_boot();
  // Before the kernel starts the radio stacks' tasks.
  antenna_init();
  app_main_start(APP_STACK_SIZE_BYTES);
}

static void wdog_feed(void *arg)
{
  (void)arg;
  reset_wdog_feed();
}

static void loop_poll(void)
{
  cli_poll();
}

void app_start(void)
{
  bool log_kept = log_ring_init(s_log_ring, sizeof s_log_ring, core_random32());

  // The VCOM carries the log. Unlike USB it needs no host to be attached.
  sl_iostream_t *console = uart_console_init(CONSOLE_UART_NAME);
  const console_vm_hooks_t vm_hooks = { vm_wake, vm_interrupt };
  console_init(console, uart_console_rx_start, &vm_hooks);
  sl_iostream_set_system_default(console_out_stream());
  app_log_iostream_set(console_log_stream());

  app_log_info("--- MG24 dev kit (BRD2606A): a Thread node with Python, one chip ---\n");
  led_mgr_init();

  fault_report();
  reset_log_cause();
  // Each boot leaves a record, so the gateway sees a reset in the log's order.
  char cause[RESET_REASON_LEN];
  reset_cause_str(cause, sizeof cause);
  log_ring_put(APP_LOG_LEVEL_INFO, LOG_SRC_CORE, "boot: %s, log %s\n", cause,
               log_kept ? "kept" : "new");
  fw_trial_port_init();  // before anything a bad core could hang in: counts its boot

  // The data model, with its NV values, before the VM: an application's
  // registration finds its compiled-in sets and the feature mask in place.
  dm_core_init(net_core_sets() | FEATURE_APP_ENABLED);
  fault_publish();
  modnodescale_nv_boot();

  // The configured network and the gateway protocol on it, before the VM:
  // the network never waits on Python.
  net_core_init();
  thread_radio_ot_init();
  port_core_init();
  ota_mgr_init();

  // The console's input feeds the CLI, or the Python REPL once handed over.
  sys_core_init();
  cli_init();
  site_key_init();
  safe_out_init();
  supervisor_init();
  app_set_loop_poll(loop_poll, LOOP_POLL_MS);

  // Armed last: the loop is about to start draining the queue, which is the
  // precondition for the feed ever running.
  if (reset_wdog_start(WDOG_PERIOD_SEL) == SL_STATUS_OK) {
    register_periodic_event(wdog_feed, WDOG_FEED_PERIOD_MS);
  } else {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: watchdog NOT armed\n");
  }
}
