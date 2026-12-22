// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* firmware/node/fw_trial_port.h on a kit that applies no core.
 *
 * The kit takes the node core's OTA manager and slot whole to stage a WP2's
 * images from a multicast campaign, and applies none of them (coproc_dfu is never
 * started, and its own core is never replaced), so no core is ever on trial
 * here and the self-recovery port, with its record in NVM3, is not linked.
 * This links in its place: nothing is on trial, so the trial owns no goal.
 */

#include <stdbool.h>
#include <stdio.h>

#include "fw_trial_port.h"

void fw_trial_port_init(void)
{
}

bool fw_trial_port_committing(float version)
{
  (void)version;
  return true;
}

void fw_trial_port_rebooting(void)
{
}

bool fw_trial_port_owns_goal(float goal)
{
  (void)goal;
  return false;
}

bool fw_trial_port_keeps_armed(float armed)
{
  (void)armed;
  return false;
}

bool fw_trial_port_drop_owed(void)
{
  return false;
}

void fw_trial_port_show(void)
{
  printf("\r\ntrial: none (this kit applies no core)");
}
