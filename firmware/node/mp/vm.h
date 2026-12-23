// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* vm — the MicroPython VM task, as the core sees it (TheoryOfOps.md 5.2, 5.8).
 *
 * Only the VM task touches the VM. Everything here is safe to call from any
 * other task: requests are flags and a queue that the VM's event hook drains.
 * No MicroPython header is needed to use it.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What became of the application's main.py on the last VM start.
typedef enum {
  VM_APP_NONE,      // no application directory, or it has no main.py
  VM_APP_RUNNING,   // main.py is running
  VM_APP_EXITED,    // main.py returned
  VM_APP_STOPPED,   // main.py was interrupted on purpose: app stop, py, Ctrl-C
  VM_APP_CRASHED,   // main.py ended with an uncaught exception
  VM_APP_HUNG,      // main.py was interrupted by the heartbeat (vm_interrupt_hung())
} vm_app_state_t;

#define VM_EXC_LEN 64   // app.exc's buffer, the NUL included

typedef struct {
  vm_app_state_t app;
  uint32_t restarts;        // soft restarts since boot
  uint32_t gc_total;        // GC heap, bytes
  uint32_t gc_free;         // free at the last sample (about once a second)
  uint32_t gc_max_free;     // largest free block at the last sample
  uint32_t gc_free_at_start; // free after the last VM start, before boot.py
  uint32_t gc_collections;  // collections since boot
  uint32_t gc_free_after_gc;      // free after the last collection
  uint32_t gc_max_free_after_gc;  // largest free block after it
  uint32_t stack_free;      // the VM task stack's unused bytes, low-water
  bool restart_pending;     // vm_restart() was called and the VM has not started again
  char app_dir[24];         // "" when there is no application directory
  uint32_t failures;        // main.py endings that were failures (crashed, exited, hung) since boot
  char exc[VM_EXC_LEN];     // what ended the last of them
} vm_status_t;

// Create the VM task. It mounts the file system, runs boot.py and main.py
// from the application directory, then waits for the console.
void vm_start(void);

// Bumped by the VM's event hook. It stops while Python runs without yielding
// (a `while True: pass`), which is what the supervisor watches.
uint32_t vm_heartbeat(void);

// Input for the REPL has arrived (console.h's wake hook).
void vm_wake(void);

// Raise KeyboardInterrupt in whatever Python is running.
void vm_interrupt(void);

// The same, for the heartbeat: main.py ends hung, a failure, not stopped.
void vm_interrupt_hung(void);

// Soft restart: abort whatever Python is doing, release everything the VM
// holds and start again from boot.py.
void vm_restart(void);

// The console has just been handed to the VM (console_give_to_vm()): stop the
// application if it is running, so the REPL can start.
void vm_attach_console(void);

void vm_status(vm_status_t *out);

// "MicroPython v1.29.0 on <date>", for ver.
const char *vm_version(void);

// The slot vm_post_cli() takes for `py <statement>`: @p line is the statement,
// run in __main__ beside the application (5.9).
#define VM_SLOT_EXEC 0xFFu

// Run a Python-registered CLI command (cli.h), or a statement (VM_SLOT_EXEC),
// in the VM. The VM answers with cli_reply(@p seq, ...). False when the VM's
// queue is full.
bool vm_post_cli(uint8_t slot, uint32_t seq, const char *line);

// The gateway wrote properties of the sets whose slots (data_model_index())
// are in @p mask: the application's nodescale.dm.on_written callbacks for them
// run in the VM. Masks posted before the VM gets to them are merged.
void vm_post_written(uint32_t mask);

// The gateway wrote to the guarded groups (data_model.h) in @p mask: the
// application's nodescale.dm.validate callbacks for them run in the VM, which
// answers through dm_core_guard_verdict(). Masks are merged.
void vm_post_validate(uint32_t mask);

// A BLE window, a scan's or a listen's, waits for the application
// (ble_core.h): its nodescale.ble.on_beacon or on_service_data callback runs
// in the VM. Any task.
void vm_post_ble(void);

// The header board sent an event (port_core.h): the application's
// nodescale.port.on_event callback runs in the VM. Any task.
void vm_post_port(void);

// The link or the registration changed, or the node rejoined (net_core.h):
// the application's nodescale.net.on_change callback runs in the VM. Changes
// posted before the VM gets to them are merged, a rejoin in any of them kept.
void vm_post_net(bool rejoined);

// A trial's quiet window passed (bundle_mgr.c): the VM renames /apps/next to
// /apps/active (modnodescale_bundle_passed()). Any task.
void vm_post_trial_passed(void);
