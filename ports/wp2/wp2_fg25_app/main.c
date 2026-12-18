// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#include "sl_main_init.h"
#include "sl_main_kernel.h"
#include "fault.h"
#include "reset.h"
#include "usb_drv.h"

// Latch why we rebooted before any other code can clear EMU_RSTCAUSE. It is
// an accumulating register, and SDK components classify it before main() runs
// (OpenThread's crash handler reads and clears it in sl_main_init()), so it is
// latched from the first hook sl_main_init() offers.
void app_init_pre_clock(void)
{
  reset_capture_cause();
  fault_init();
}

// A throwaway: 1 KB more than the debug image has to spare, to see CI fail.
static volatile const unsigned char s_margin_probe[1024] = { 1 };

int main(void)
{
  (void)s_margin_probe[0];
  // Populate usb_serial_str from the EFR32 unique ID before the SDK builds
  // its USB string-descriptor table inside sl_main_second_stage_init().
  usb_serial_init();

  // Initialize Silicon Labs device, system, service(s) and protocol stack(s).
  sl_main_second_stage_init();

  // Start the AppMain task (app_init.c).
  app_init();

  while (sl_main_start_task_should_continue()) {
    app_process_action();
  }
}
