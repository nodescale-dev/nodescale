// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The trial port's stand-in on a kit that applies no core
// (ports/dk_mg24/dk_mg24_app/no_trial.c) links in place of
// firmware/node/fw_trial_port.c, so it must define every function
// fw_trial_port.h declares: this calls each, and links against the stand-in
// alone. The Makefile fails the build when the header declares a function this
// does not call, so one added without its stand-in fails here, not in the
// kit's firmware build.

#include <stdio.h>

#include "fw_trial_port.h"

int main(void)
{
  fw_trial_port_init();
  if (!fw_trial_port_committing(1.0f)) {
    printf("test_no_trial: the stand-in refuses a commit\n");
    return 1;
  }
  fw_trial_port_rebooting();
  if (fw_trial_port_owns_goal(1.0f)) {
    printf("test_no_trial: the stand-in owns a goal\n");
    return 1;
  }
  if (fw_trial_port_keeps_armed(1.0f)) {
    printf("test_no_trial: the stand-in keeps an armed image\n");
    return 1;
  }
  if (fw_trial_port_drop_owed()) {
    printf("test_no_trial: the stand-in owes a drop\n");
    return 1;
  }
  fw_trial_port_show();
  printf("\ntest_no_trial: ok\n");
  return 0;
}
