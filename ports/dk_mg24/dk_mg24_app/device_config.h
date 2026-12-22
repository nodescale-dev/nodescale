// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* dk_mg24_app's build configuration, read by the generated features.c and by
 * the node core's sources (firmware/node), which find it first on the include
 * path: the node side's version and factory feature mask are wp2_fg25_app's,
 * as its code is. The sources compiled from wp2_mg24_app/ read that image's
 * device_config.h whatever the include path says (a quoted include looks in
 * the including file's directory first), so nothing board-specific may live
 * in one: the kit's own facts are in board/ (antenna_config.h) and in this
 * directory's flash_layout.h and machine_board.h. */
#pragma once

#include "../../wp2/wp2_fg25_app/device_config.h"
