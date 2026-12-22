// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#include "sl_main_init.h"
#include "sl_main_kernel.h"
#include "reset.h"

// Latch why we rebooted before any other code can clear EMU_RSTCAUSE. It is
// an accumulating register, and SDK components may classify it before main()
// runs, so it is latched from the first hook sl_main_init() offers.
void app_init_pre_clock(void)
{
  reset_capture_cause();
}

int main(void)
{
  // Initialize Silicon Labs device, system, service(s) and protocol stack(s).
  sl_main_second_stage_init();

  // Start the AppMain task (app_init.c).
  app_init();

  while (sl_main_start_task_should_continue()) {
    app_process_action();
  }
}
