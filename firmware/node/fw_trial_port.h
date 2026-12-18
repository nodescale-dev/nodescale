// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* fw_trial_port — the self-recovery policy (core/ota/fw_trial.h) on the main SoC:
 * its record in NVM3, its once-a-second tick, the fetch and the install. */

#ifndef FW_TRIAL_PORT_H
#define FW_TRIAL_PORT_H

#include <stdbool.h>

/** At boot, before the coprocessor link and the network: count the boot of a core on trial. */
void fw_trial_port_init(void);

/**
 * The slot is about to reboot into @p version: put it on trial, in NVM before
 * the reset. False if the record could not be written: the trial is left as it
 * was, and the slot must not reboot into a core with no trial to replace it.
 */
bool fw_trial_port_committing(float version);

/**
 * True while the trial owns the main SoC's update state for the goal @p goal
 * (reverting, awaiting, or the goal names the reverted version): the OTA
 * manager then acts on no main-SoC goal.
 */
bool fw_trial_port_owns_goal(float goal);

/** mfota's line: "trial: <state>, v<new> (previous v<prev>), boot <n>, <n> fetches". */
void fw_trial_port_show(void);

#endif /* FW_TRIAL_PORT_H */
