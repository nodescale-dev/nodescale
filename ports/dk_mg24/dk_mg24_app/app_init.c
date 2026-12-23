// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Starts the AppMain task, which runs the NodeScale runtime's event loop
// (firmware/runtime/app.c), and says what it does first. The node core (the
// data model, the network and the CLI) runs on the kit's one chip beside
// OpenThread, which it calls directly (ports/thread/node/net_thread_ot.c),
// with the simulated envsensor (env_app.c) where the VM would be. The kit
// has no coprocessor and no BLE. The console and the log are on the kit's
// VCOM.

#include <stdio.h>

#include "sl_main_init.h"
#include "cmsis_os2.h"
#include "antenna.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "console.h"
#include "dm_core.h"
#include "features.h"
#include "led_mgr.h"
#include "net_core.h"
#include "ota_mgr.h"
#include "reset.h"
#include "sl_simple_led_instances.h"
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

void app_init(void)
{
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
  // The VCOM carries the log. Unlike USB it needs no host to be attached.
  sl_iostream_t *console = uart_console_init(CONSOLE_UART_NAME);
  const console_vm_hooks_t vm_hooks = { vm_wake, vm_interrupt };
  console_init(console, uart_console_rx_start, &vm_hooks);
  sl_iostream_set_system_default(console_out_stream());
  app_log_iostream_set(console_log_stream());

  app_log_info("--- MG24 dev kit (BRD2606A): a Thread envsensor node, one chip ---\n");
  led_mgr_init();

  reset_log_cause();

  // envsns is compiled in and its application always runs, so it is reported
  // whatever the stored mask says, as a core set is.
  dm_core_init(net_core_sets() | FEATURE_ENVSNS_ENABLED);
  net_core_init();
  thread_radio_ot_init();
  ota_mgr_init();
  cli_init();
  vm_start();
  app_set_loop_poll(loop_poll, LOOP_POLL_MS);

  // Armed last: the loop is about to start draining the queue, which is the
  // precondition for the feed ever running.
  if (reset_wdog_start(WDOG_PERIOD_SEL) == SL_STATUS_OK) {
    register_periodic_event(wdog_feed, WDOG_FEED_PERIOD_MS);
  } else {
    app_log_level(APP_LOG_LEVEL_ERROR, "ERROR: watchdog NOT armed\n");
  }
}
