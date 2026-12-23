// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* svc_ble — the coprocessor link's ble service: AltBeacon scanning, service
 * data and AltBeacon advertising, nothing connection-oriented
 * (TheoryOfOps.md 7.3).
 *
 * Every AD structure of every report is read (firmware/core/ble_ad.h). A scan matches
 * AltBeacons against the FG25's filter and coalesces them per beacon ID over
 * each window, sending one `beacons` event per window with anything heard, so
 * the link carries a bounded report whatever the beacons' advertising rate. A
 * listen does the same for service data whose 16-bit UUID the FG25 named,
 * per advertiser and UUID, in `svcdata` events on its own window; it passes
 * the bytes and reads no format. The radio scans while either is on.
 * Advertising sends one AltBeacon the FG25 describes. The application on the
 * FG25 owns all three; none is in the core.
 */
#pragma once

#include <stdbool.h>
#include "qcbor/qcbor_decode.h"

// Handle a ble request. Returns false when @p cmd is not one of the service's.
bool svc_ble_handle(const char *cmd, QCBORDecodeContext *args);

// A new FG25 session: stop scanning, listening and advertising.
void svc_ble_reset_client(void);
