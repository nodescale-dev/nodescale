// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* cli — the core's line CLI on the USB console (TheoryOfOps.md 5.7).
 *
 * Runs in AppMain. C modules register their commands at start-up; a Python
 * application registers its own through nodescale.cli, and those run in the VM.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLI_NAME_MAX   16   // including the terminator
#define CLI_HELP_MAX   48
#define CLI_LINE_MAX   528  // with its terminator; `thread join` takes a whole dataset as hex
#define CLI_PY_MAX     8    // commands a Python application may register
#define CLI_REPLY_MAX  1280 // a deferred answer (cli_reply()), with its terminator

typedef void (*cli_fn_t)(int argc, char *argv[]);

// Register the built-in commands and print the first prompt.
void cli_init(void);

// Add a C command. Call from AppMain, before or after cli_init(). Names
// match whatever their case, except where a secure build applies its mesh
// policy (the mesh's `cmd`, cli_vm_post()), which compares words exactly
// (cli_policy.h); subcommands are each command's. A NULL @p help keeps it
// out of help's list (an alias, such as `?`).
void cli_register(const char *name, cli_fn_t fn, const char *help);

// Run @p line as typed at the prompt, writing what the command prints into
// @p out (NUL-terminated, truncated to fit) instead of the console: the
// gateway's `cmd`. Returns 0 when @p out is the whole answer. A command that
// answers later (cli_defer(): a Python command, or one that asks the coprocessor)
// returns its number instead, and its answer, or "(no answer)" at its timeout,
// goes to the cli_on_remote_answer() function with that number. A secure
// build refuses every Python command here. One at a time: a new one drops the
// answer still to come. Call from AppMain.
uint32_t cli_exec_capture(const char *line, char *out, size_t out_len);

// True while cli_exec_capture() or the VM (cli_vm_post()) runs a command: it
// came from the gateway's `cmd` or the application, with nobody at the console.
bool cli_capturing(void);

// nodescale.cli.run(): the VM task runs C command @p line (@p len bytes) in
// AppMain, as the gateway's `cmd` does, and waits for what it prints. Returns
// the request's number for cli_vm_wait(), or a CLI_VM_E_*. One at a time; a
// request the VM stopped waiting for is dropped once AppMain has taken it.
// A secure build runs only the lines it answers over the mesh
// (shared/mesh_commands.py), and refuses a line that would not run whole.
// A dev build runs a line up to its first NUL, cut to CLI_LINE_MAX - 1.
#define CLI_VM_E_EMPTY    (-1)
#define CLI_VM_E_UNKNOWN  (-2)
#define CLI_VM_E_PYTHON   (-3)   // `py <statement>` or a Python command: it would wait for the VM
#define CLI_VM_E_BUSY     (-4)   // AppMain has not taken the last request, or its queue is full
#define CLI_VM_E_ARGS     (-5)   // more words than a command takes
#define CLI_VM_E_REFUSED  (-6)   // a secure build: a line the mesh may not run either (cli_policy.h)
#define CLI_VM_E_LONG     (-7)   // a secure build: CLI_LINE_MAX bytes or more
#define CLI_VM_E_NUL      (-8)   // a secure build: a NUL within @p len
int32_t cli_vm_post(const char *line, size_t len);

// Wait up to @p timeout_ms for request @p req's output (and the answer of a
// command that answers later, on its own line): true once it is in @p out,
// NUL-terminated and truncated to fit. VM task.
bool cli_vm_wait(uint32_t req, uint32_t timeout_ms, char *out, size_t out_len);

// How long nodescale.cli.run() waits: past `ot`'s own limit (net_thread_mesh.c), short
// of the supervisor's 30 s heartbeat.
#define CLI_VM_WAIT_MS 15000

// Where a captured command's later answer goes (AppMain).
typedef void (*cli_answer_fn_t)(uint32_t seq, const char *text);
void cli_on_remote_answer(cli_answer_fn_t fn);

// Collect what the calling command prints into @p buf (@p len bytes) until
// cli_buffer_end(), which prints it, truncated to fit. For a command that holds
// a lock while it formats: writing to the console can block, and the lock's
// other users would wait for the USB. One at a time, from AppMain.
void cli_buffer_begin(char *buf, size_t len);
void cli_buffer_end(void);

// Read and act on console input while the CLI owns the console. Called from
// the AppMain loop poll.
void cli_poll(void);

// Python commands (nodescale.cli). Registered and cleared by the VM task, looked up
// by AppMain. Returns the slot (below CLI_PY_MAX), or -1 when the name is taken
// or the table full.
int cli_py_register(const char *name, const char *help);
void cli_py_clear(void);

// A command that answers later (from the VM, or once the coprocessor replies) calls
// this before it returns: the prompt and input wait, as for a Python command,
// until cli_reply() with the number it returns, or @p timeout_ms. Under
// cli_exec_capture() the answer goes to the gateway's `cmd` instead, and the
// console is not held. Pass the number to the reply's callback (not a global):
// the console and the gateway may each have one in flight.
uint32_t cli_defer(uint32_t timeout_ms);

// The answer to the command cli_defer() (or vm_post_cli()) numbered @p seq:
// printed by AppMain, which then re-prompts. Any task. An answer to an
// earlier, timed-out request is dropped.
void cli_reply(uint32_t seq, const char *text);
