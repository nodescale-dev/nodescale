// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The nodescale package (nodescale.sys, nodescale.led, nodescale.cli, nodescale.dm, nodescale.ble, nodescale.nv, nodescale.net), as vm.c drives it.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// nodescale.API_VERSION: what an application, and a bundle's "api", may count on.
// 2: nodescale.dm; 3: nodescale.ble; 4: nodescale.sys.utc(), time.time() and gmtime(), and
// machine's Pin, SoftI2C, SPI, UART, ADC, PWM, time_pulse_us, with onewire;
// 5: nodescale.sys.log() works (on 4 and below it raises for every level);
// 6: sys.atexit(), run at a soft restart; 7: nodescale.nv; 8: nodescale.net and
// nodescale.cli.run(); 9: machine.I2C clears a held bus, recover() and stats();
// 10: nodescale.safe, machine.Counter, UART's de= and transmit ring;
// 11: nodescale.sys.log(level, fmt, *args), at WARNING and above also a record in
// the tokenized log the gateway reads; 12: nodescale.port; 13: nodescale.net's
// gateway_status() and contact(), and dm.set() resets an RW command property;
// 14: nodescale.port's call_async() and Request; 15: nodescale.dm.validate() and its
// REFUSED_ codes, and app.wrRefused; 16: nodescale.port.call_into(), floats in
// the object word (mpconfigport.h), nodescale.sys.utc_s(), and nodescale.net's
// gateway_status(out) and contact(out) filling the caller's list; 17: a
// trial passes after ready() and its window, and an application of another
// pack on trial has nodescale.nv records of its own, empty at its start, that
// become the node's only when it passes (EACCES before ready() is gone); 18: the
// module is named nodescale; 19: nodescale.capture, added in 10, is removed;
// 20: firia, the module's former name, is removed.
#define NODESCALE_API_VERSION 21

// The .mpy files this core's MicroPython loads, as a bundle's "mpy" names them:
// the format version in the low byte and, for a bundle with native code, the
// .mpy header's feature byte (native architecture and sub-version) above it.
uint32_t modnodescale_mpy_version(void);

// Whether this core loads a bundle whose "mpy" is @p mpy: the same format
// version, and native code (if any) for an architecture this core runs at its
// native sub-version.
bool modnodescale_mpy_loads(uint32_t mpy);

// A CLI line for the Python command in @p slot. Called in the VM task's event
// hook; the handler runs from the scheduler and answers cli_reply(@p seq).
void modnodescale_cli_post(uint8_t slot, uint32_t seq, const char *line);

// Release what the application held before a soft restart: its CLI commands
// (mp_init() clears the handler table with the rest of the VM state), and the
// LED back to the heartbeat, the core's safe default (5.8).
void modnodescale_deinit(void);

// Sets the gateway wrote (vm_post_written()): schedule their on_written
// callbacks. Called in the VM task's event hook. False when the scheduler is
// full; the caller keeps the mask for the next call.
bool modnodescale_dm_written(uint32_t mask);

// Guards with a candidate to check (vm_post_validate()): schedule their
// nodescale.dm.validate callbacks. As modnodescale_dm_written().
bool modnodescale_dm_validate(uint32_t mask);

// nodescale.sys.ready() during a bundle's trial: tell bundle_mgr, whose quiet
// window then begins. In the VM task.
void modnodescale_bundle_ready(void);

// The trial's window passed (vm_post_trial_passed()): rename /apps/next to
// /apps/active and tell bundle_mgr. In the VM task.
void modnodescale_bundle_passed(void);

// nodescale.dm's part of modnodescale_deinit(): release a lock dm.batch() held.
void modnodescale_dm_deinit(void);

// A BLE window waits (vm_post_ble()): schedule the application's on_beacon
// callback with a scan window and its on_service_data callback with a listen
// window. Called in the VM task's event hook. Always true: a window the full
// scheduler cannot take is lost, as one a slow application leaves is.
bool modnodescale_ble_window(void);

// nodescale.ble's part of modnodescale_deinit(): stop the application's scan,
// listen and advertisement.
void modnodescale_ble_deinit(void);

// A header board's event waits (vm_post_port()): schedule the application's
// on_event callback with each. Called in the VM task's event hook. False when
// the scheduler is full; the caller tries again at the next call.
bool modnodescale_port_events(void);

// nodescale.port's part of modnodescale_deinit(): forget on_event, close the port the
// application opened.
void modnodescale_port_deinit(void);

// nodescale.net's part: forget the application's on_change callback.
void modnodescale_net_deinit(void);

// nodescale.nv's write budget at boot (nv_budget.h): the bucket a reset kept, or
// a full one at power-on, and app.nvBudgetRefused from it. After the data model.
void modnodescale_nv_boot(void);

// nodescale.dm holds the data model's lock (dm.batch()): nodescale.cli.run() refuses,
// since the command it runs in AppMain may wait for that lock.
bool modnodescale_dm_batch_held(void);

// The network changed (vm_post_net()): schedule the application's on_change
// callback. Called in the VM task's event hook. False when the scheduler is
// full; the caller tries again at the next call.
bool modnodescale_net_changed(bool rejoined);
