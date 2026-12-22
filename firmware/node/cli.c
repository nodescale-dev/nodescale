// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The core's line CLI (cli.h).

#include "cli.h"
#include "app.h"
#include "app_log.h"
#include "cmsis_os2.h"
#include "console.h"
#include "coproc_link_client.h"
#include "core_port.h"
#include "reset.h"
#include "sl_memory_manager.h"
#include "vm.h"
#include "sl_iostream.h"
#if defined(NODESCALE_SECURE_BUILD)
#include "cli_policy.h"
#endif
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define PROMPT          "node> "
// Every C command this tree registers fits: tools/check_mesh_classes.py fails on
// a tree whose registrations outnumber it. A tree that outgrows it raises it
// here, where the check reads it; a product whose own commands live in its own
// sources, outside this tree, raises it with -DMAX_COMMANDS=<n>.
#ifndef MAX_COMMANDS
#define MAX_COMMANDS    40
#endif
#define MAX_ARGS        16   // a line with more is refused
// A Python command that has not answered by then is reported and dropped: the
// supervisor deals with a stuck VM, the CLI only stops waiting for it.
#define PY_REPLY_TIMEOUT_MS 10000

#define CHAR_CTRL_A 0x01
#define CHAR_CTRL_C 0x03
#define CHAR_ESC    0x1b

typedef struct {
  const char *name;
  cli_fn_t fn;
  const char *help;
} command_t;

typedef struct {
  char name[CLI_NAME_MAX];   // "" when the slot is free
  char help[CLI_HELP_MAX];
} py_command_t;

static command_t s_commands[MAX_COMMANDS];
static int s_n_commands;

// Written by the VM task (register, clear), read by AppMain (lookup, help).
static py_command_t s_py[CLI_PY_MAX];
static osMutexId_t s_py_lock;

static char s_line[CLI_LINE_MAX];
static size_t s_len;
static bool s_last_cr;

// The last line run, recalled by the up arrow (one entry).
static char s_history[CLI_LINE_MAX];

// An arrow key arrives as ESC [ <params> <final>.
static enum { ESC_NONE, ESC_GOT_ESC, ESC_GOT_CSI } s_esc;

// A command answering later (a Python command, or a C one that asked the
// coprocessor) is in flight: input waits until it answers or times out.
// Each has a sequence number, so a late answer is not taken for the next.
static bool s_pending;
static uint32_t s_seq;           // every deferred command's number, whoever waits for it
static uint32_t s_console_seq;   // the one the console waits for
static volatile uint32_t s_reply_seq;
static uint64_t s_deadline_ms;
static char s_reply[CLI_REPLY_MAX];

// Where a running command's output goes: the console, the gateway's `cmd`
// (cli_exec_capture()) or the VM (nodescale.cli.run(), cli_vm_post()).
static enum { TO_CONSOLE, TO_GATEWAY, TO_VM } s_capture_to;

// The same for a command run by the gateway's `cmd` (cli_exec_capture()): its
// answer goes to s_remote_answer, not the console. Its number comes from the
// same count, so the two are never confused.
static bool s_remote_pending;
static uint32_t s_remote_seq;
static volatile uint32_t s_remote_reply_seq;
static uint64_t s_remote_deadline_ms;
static char s_remote_reply[CLI_REPLY_MAX];
static cli_answer_fn_t s_remote_answer;

// The same for a command the VM runs: AppMain writes its output into s_vm_out
// and releases s_vm_done, the VM waiting there (cli_vm_wait()). Requests are
// numbered by the VM; one at a time, and a new one only once AppMain has taken
// the last, so the line is never rewritten under AppMain.
static char s_vm_line[CLI_LINE_MAX];
static char s_vm_out[CLI_REPLY_MAX];
static uint32_t s_vm_req;                // the VM's latest request
static volatile bool s_vm_taken = true;  // AppMain has taken it
static volatile uint32_t s_vm_done_req;  // the request s_vm_out answers
static uint32_t s_vm_answer_seq;         // the cli_defer() number its later answer comes with (AppMain)
static uint32_t s_vm_answer_req;
static osSemaphoreId_t s_vm_done;

static void prompt(void)
{
  printf("\r\n" PROMPT);
  fflush(stdout);
}

void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  if (s_n_commands < MAX_COMMANDS) {
    s_commands[s_n_commands++] = (command_t){ name, fn, help };
    return;
  }
  core_log(APP_LOG_LEVEL_ERROR, "ERROR: cli: no room for command '%s' (%d held)\n", name, MAX_COMMANDS);
}

// ---------------------------------------------------------------- built-ins

static void cmd_help(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  for (int i = 0; i < s_n_commands; i++) {
    if (s_commands[i].help == NULL) {
      continue;   // an alias
    }
    printf("\r\n  %-10s %s", s_commands[i].name, s_commands[i].help);
  }
  (void)osMutexAcquire(s_py_lock, osWaitForever);
  for (int i = 0; i < CLI_PY_MAX; i++) {
    if (s_py[i].name[0] != '\0') {
      printf("\r\n  %-10s %s (Python)", s_py[i].name, s_py[i].help);
    }
  }
  (void)osMutexRelease(s_py_lock);
}

static void cmd_mem(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  sl_memory_heap_info_t h;
  if (sl_memory_get_heap_info(&h) == SL_STATUS_OK) {
    printf("\r\nHeap:   total %u, used %u, free %u (largest block %u), peak used %u",
           (unsigned)h.total_size, (unsigned)h.used_size, (unsigned)h.free_size,
           (unsigned)h.free_block_largest_size, (unsigned)sl_memory_get_heap_high_watermark());
  }
  vm_status_t vm;
  vm_status(&vm);
  printf("\r\nGC:     total %lu, free %lu (largest block %lu), free at VM start %lu",
         (unsigned long)vm.gc_total, (unsigned long)vm.gc_free,
         (unsigned long)vm.gc_max_free, (unsigned long)vm.gc_free_at_start);
  if (vm.gc_collections != 0) {
    printf("\r\n        after the last of %lu collections: free %lu (largest block %lu)",
           (unsigned long)vm.gc_collections, (unsigned long)vm.gc_free_after_gc,
           (unsigned long)vm.gc_max_free_after_gc);
  }
  printf("\r\nVM:     stack unused %lu, soft restarts %lu",
         (unsigned long)vm.stack_free, (unsigned long)vm.restarts);
}

// The event loops on each chip: the longest handler and loop poll are the 50 ms a stretch of AppMain must stay
// inside, and the poll is where the coprocessor link is read and written.
static void cmd_events(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
    clear_event_loop_stats();
    coproc_link_client_clear_loop_max();
    printf("\r\ncleared");
    return;
  }
  if (argc >= 2) {
    printf("\r\nevents [clear]");
    return;
  }
  const EventLoopStats_t *st = get_event_loop_stats();
  printf("\r\nMain:   longest handler %lu us, average %lu us, longest poll %lu us",
         (unsigned long)st->t_ev_max_us, (unsigned long)st->t_ev_avg_us, (unsigned long)st->t_poll_max_us);
  printf("\r\n        %llu handlers run; queue peak %lu, %lu dropped; delayed peak %lu",
         (unsigned long long)st->total_iterations, (unsigned long)st->max_queue_count,
         (unsigned long)st->evt_drops, (unsigned long)st->delayed_max);
  if (coproc_link_client_up()) {
    const coproc_link_peer_t *peer = coproc_link_client_peer();
    printf("\r\nCoproc: longest handler %lu us, longest poll %lu us, as of the last ping",
           (unsigned long)peer->loop_max_us, (unsigned long)peer->poll_max_us);
  }
}


// --------------------------------------------------------- Python commands

int cli_py_register(const char *name, const char *help)
{
  int slot = -1;
  (void)osMutexAcquire(s_py_lock, osWaitForever);
  bool taken = false;
  for (int i = 0; i < s_n_commands; i++) {
    taken |= strcasecmp(s_commands[i].name, name) == 0;
  }
  for (int i = 0; i < CLI_PY_MAX; i++) {
    taken |= strcasecmp(s_py[i].name, name) == 0;
    if (slot < 0 && s_py[i].name[0] == '\0') {
      slot = i;
    }
  }
  if (taken || name[0] == '\0' || strlen(name) >= CLI_NAME_MAX) {
    slot = -1;
  } else if (slot >= 0) {
    strncpy(s_py[slot].name, name, CLI_NAME_MAX - 1);
    strncpy(s_py[slot].help, help, CLI_HELP_MAX - 1);
  }
  (void)osMutexRelease(s_py_lock);
  return slot;
}

void cli_py_clear(void)
{
  (void)osMutexAcquire(s_py_lock, osWaitForever);
  memset(s_py, 0, sizeof(s_py));
  (void)osMutexRelease(s_py_lock);
}

static void reply_handler(void *arg)
{
  (void)arg;
  if (!s_pending || s_reply_seq != s_console_seq) {
    return;   // the request timed out; this answer is too late
  }
  s_pending = false;
  if (s_reply[0] != '\0') {
    // A terminal's lines: a Python answer ends its lines with \n alone.
    printf("\r\n");
    for (const char *p = s_reply; *p != '\0'; p++) {
      if (*p == '\n' && (p == s_reply || p[-1] != '\r')) {
        putchar('\r');
      }
      putchar(*p);
    }
  }
  prompt();
}

static void remote_reply_handler(void *arg)
{
  (void)arg;
  if (!s_remote_pending || s_remote_reply_seq != s_remote_seq) {
    return;   // timed out, or a newer `cmd` replaced it
  }
  s_remote_pending = false;
  if (s_remote_answer != NULL) {
    s_remote_answer(s_remote_seq, s_remote_reply);
  }
}

static void vm_answered(uint32_t req)
{
  s_vm_done_req = req;
  (void)osSemaphoreRelease(s_vm_done);
}

void cli_reply(uint32_t seq, const char *text)
{
  if (seq == s_vm_answer_seq) {
    // After what the command printed, on its own line, as the gateway's `cmd`
    // has it; a terminal's carriage returns dropped.
    s_vm_answer_seq = 0;
    size_t len = strlen(s_vm_out);
    if (len > 0 && len + 1 < CLI_REPLY_MAX) {
      s_vm_out[len++] = '\n';
    }
    for (const char *p = text; *p != '\0' && len + 1 < CLI_REPLY_MAX; p++) {
      if (*p != '\r') {
        s_vm_out[len++] = *p;
      }
    }
    s_vm_out[len] = '\0';
    vm_answered(s_vm_answer_req);
    return;
  }
  if (seq == s_remote_seq) {
    s_remote_reply_seq = seq;
    strncpy(s_remote_reply, text, CLI_REPLY_MAX - 1);
    s_remote_reply[CLI_REPLY_MAX - 1] = '\0';
    static app_sure_t s_post;
    post_event_sure(&s_post, remote_reply_handler, NULL);
    return;
  }
  s_reply_seq = seq;
  strncpy(s_reply, text, CLI_REPLY_MAX - 1);
  s_reply[CLI_REPLY_MAX - 1] = '\0';
  static app_sure_t s_post;
  post_event_sure(&s_post, reply_handler, NULL);
}

void cli_on_remote_answer(cli_answer_fn_t fn)
{
  s_remote_answer = fn;
}

bool cli_capturing(void)
{
  return s_capture_to != TO_CONSOLE;
}

uint32_t cli_defer(uint32_t timeout_ms)
{
  if (s_capture_to == TO_VM) {
    s_vm_answer_seq = ++s_seq;   // the VM keeps its own deadline
    return s_vm_answer_seq;
  }
  if (s_capture_to == TO_GATEWAY) {
    s_remote_pending = true;
    s_remote_deadline_ms = get_system_time_ms() + timeout_ms;
    s_remote_seq = ++s_seq;
    return s_remote_seq;
  }
  s_pending = true;
  s_deadline_ms = get_system_time_ms() + timeout_ms;
  // Its own copy: a `cmd` or nodescale.cli.run() deferring while the console
  // waits (a `py` statement that runs `ot`) moves s_seq on.
  s_console_seq = ++s_seq;
  return s_console_seq;
}

static int py_lookup(const char *name)
{
  int slot = -1;
  (void)osMutexAcquire(s_py_lock, osWaitForever);
  for (int i = 0; i < CLI_PY_MAX; i++) {
    if (strcasecmp(s_py[i].name, name) == 0) {
      slot = i;
    }
  }
  (void)osMutexRelease(s_py_lock);
  return slot;
}

// ------------------------------------------------------------- dispatch

// The line's words into @p argv; -1 when it has more than MAX_ARGS.
static int split(char *line, char *argv[])
{
  int argc = 0;
  for (char *tok = strtok(line, " \t"); tok != NULL; tok = strtok(NULL, " \t")) {
    if (argc == MAX_ARGS) {
      return -1;
    }
    argv[argc++] = tok;
  }
  return argc;
}

// The statement of `py <statement>`, as typed: the CLI's split would lose its
// spacing. NULL for any other line, bare `py` included (its C command).
static const char *py_statement(const char *line)
{
  line += strspn(line, " \t");
  if (strncasecmp(line, "py", 2) != 0 || (line[2] != ' ' && line[2] != '\t')) {
    return NULL;
  }
  line += 2 + strspn(line + 2, " \t");
  return *line != '\0' ? line : NULL;
}

static const command_t *lookup(const char *name)
{
  for (int i = 0; i < s_n_commands; i++) {
    if (strcasecmp(s_commands[i].name, name) == 0) {
      return &s_commands[i];
    }
  }
  return NULL;
}

static void execute(char *line)
{
  char full[CLI_LINE_MAX];
  strcpy(full, line);   // the Python handler gets the line as typed

  char *argv[MAX_ARGS];
  int argc = split(line, argv);
  if (argc <= 0) {
    if (argc < 0) {
      printf("\r\ntoo many arguments (%d at most)", MAX_ARGS - 1);
    }
    prompt();
    return;
  }
  const char *stmt = py_statement(full);
  const command_t *cmd = stmt == NULL ? lookup(argv[0]) : NULL;
  if (cmd != NULL) {
    cmd->fn(argc, argv);
    if (!s_pending && console_owner() == CONSOLE_CLI) {
      prompt();
    }
    return;
  }
  int slot = stmt != NULL ? (int)VM_SLOT_EXEC : py_lookup(argv[0]);
  if (slot >= 0 && vm_post_cli((uint8_t)slot, s_seq + 1, stmt != NULL ? stmt : full)) {
    (void)cli_defer(PY_REPLY_TIMEOUT_MS);
    return;
  }
  printf("\r\n%s: %s", argv[0], slot >= 0 ? "the VM is busy" : "unknown command; try ?");
  prompt();
}

// --------------------------------------------------------- remote capture

// stdout's destination while a command's output is captured: AppMain's own
// default stream (the SDK keeps one per task), so the log and anything another
// task prints still reach the console. cli_exec_capture() drops carriage
// returns, because its reply is text, not a terminal stream.
typedef struct {
  char *out;
  size_t len;
  size_t cap;
  bool keep_cr;
} capture_t;

static sl_status_t capture_write(void *context, const void *buffer, size_t len)
{
  capture_t *c = context;
  const char *p = buffer;
  for (size_t i = 0; i < len && c->len + 1 < c->cap; i++) {
    if (c->keep_cr || p[i] != '\r') {
      c->out[c->len++] = p[i];
    }
  }
  c->out[c->len] = '\0';
  return SL_STATUS_OK;
}

// cli_buffer_begin() and cli_buffer_end(): one at a time, from AppMain.
static capture_t s_buffer;
static sl_iostream_t s_buffer_stream = { .write = capture_write, .context = &s_buffer };
static sl_iostream_t *s_buffer_prev;

void cli_buffer_begin(char *buf, size_t len)
{
  s_buffer = (capture_t){ buf, 0, len, true };
  buf[0] = '\0';
  fflush(stdout);
  s_buffer_prev = sl_iostream_get_default();
  (void)sl_iostream_set_default(&s_buffer_stream);
}

void cli_buffer_end(void)
{
  fflush(stdout);
  (void)sl_iostream_set_default(s_buffer_prev);
  fputs(s_buffer.out, stdout);
  if (s_buffer.len + 1 >= s_buffer.cap) {
    printf("\r\n(output truncated)");
  }
}

// Run C command @p cmd with its output into @p out, NUL-terminated and
// truncated to fit, for the gateway's `cmd` or the VM (@p to).
static void run_captured(const command_t *cmd, int argc, char *argv[], char *out, size_t out_len, int to)
{
  out[0] = '\0';
  capture_t cap = { out, 0, out_len, false };
  sl_iostream_t stream = { .write = capture_write, .context = &cap };
  sl_iostream_t *console = sl_iostream_get_default();
  fflush(stdout);
  (void)sl_iostream_set_default(&stream);
  s_capture_to = to;
  cmd->fn(argc, argv);
  s_capture_to = TO_CONSOLE;
  fflush(stdout);
  (void)sl_iostream_set_default(console);
  // Commands print for a terminal, each line led by a newline.
  if (out[0] == '\n') {
    memmove(out, out + 1, cap.len);
  }
}

uint32_t cli_exec_capture(const char *line, char *out, size_t out_len)
{
  if (out_len == 0) {
    return 0;
  }
  out[0] = '\0';
  // A new `cmd` replaces one still waiting: its answer is dropped.
  s_remote_pending = false;
  char buf[CLI_LINE_MAX];
  strncpy(buf, line, sizeof buf - 1);
  buf[sizeof buf - 1] = '\0';
  char *argv[MAX_ARGS];
  int argc = split(buf, argv);
  if (argc <= 0) {
    snprintf(out, out_len, argc < 0 ? "too many arguments" : "empty command");
    return 0;
  }
  const char *stmt = py_statement(line);
  const command_t *cmd = stmt == NULL ? lookup(argv[0]) : NULL;
  if (cmd == NULL) {
    int slot = stmt != NULL ? (int)VM_SLOT_EXEC : py_lookup(argv[0]);
    if (slot < 0) {
      snprintf(out, out_len, "%s: unknown command; try ?", argv[0]);
      return 0;
    }
#if defined(NODESCALE_SECURE_BUILD)
    // cli_policy.h names the core's lines: an application's command of the same
    // name, on a board without the core's, is not one of them.
    snprintf(out, out_len, "%s", CLI_POLICY_REFUSAL);
    return 0;
#endif
    // The VM answers it, through cli_reply().
    if (!vm_post_cli((uint8_t)slot, s_seq + 1, stmt != NULL ? stmt : line)) {
      snprintf(out, out_len, "%s: the VM is busy", argv[0]);
      return 0;
    }
    s_capture_to = TO_GATEWAY;
    (void)cli_defer(PY_REPLY_TIMEOUT_MS);
    s_capture_to = TO_CONSOLE;
    return s_remote_seq;
  }
  run_captured(cmd, argc, argv, out, out_len, TO_GATEWAY);
  return s_remote_pending ? s_remote_seq : 0;
}

// --------------------------------------------------------- from the VM

// Whether @p line (@p len bytes) names a command the VM may run: a C command,
// not `py` with a statement or a Python command, either of which would wait
// for the VM.
static int vm_check(const char *line, size_t len)
{
#if defined(NODESCALE_SECURE_BUILD)
  // A secure build runs for the VM only the lines it answers over the mesh
  // (cli_policy.h), so the policy must judge every byte that runs: a line
  // that would run cut short, at a NUL or at CLI_LINE_MAX (s_vm_line), is
  // refused whole. A dev build runs such a line up to the cut.
  if (memchr(line, '\0', len) != NULL) {
    return CLI_VM_E_NUL;
  }
  if (len >= CLI_LINE_MAX) {
    return CLI_VM_E_LONG;
  }
#else
  (void)len;
#endif
  char buf[CLI_LINE_MAX];
  strncpy(buf, line, sizeof buf - 1);
  buf[sizeof buf - 1] = '\0';
  char *argv[MAX_ARGS];
  int argc = split(buf, argv);
  if (argc <= 0) {
    return argc < 0 ? CLI_VM_E_ARGS : CLI_VM_E_EMPTY;
  }
  if (py_statement(line) != NULL || (lookup(argv[0]) == NULL && py_lookup(argv[0]) >= 0)) {
    return CLI_VM_E_PYTHON;
  }
#if defined(NODESCALE_SECURE_BUILD)
  if (lookup(argv[0]) != NULL && !cli_policy_mesh_allowed(line)) {
    return CLI_VM_E_REFUSED;
  }
#endif
  return lookup(argv[0]) != NULL ? 0 : CLI_VM_E_UNKNOWN;
}

// AppMain: run the VM's request @p arg, unless a newer one has replaced it.
static void vm_exec(void *arg)
{
  uint32_t req = (uint32_t)(uintptr_t)arg;
  if (req != s_vm_req) {
    return;
  }
  char line[CLI_LINE_MAX];
  strcpy(line, s_vm_line);
  s_vm_taken = true;
  s_vm_answer_seq = 0;   // a late answer to the last request is dropped
  char *argv[MAX_ARGS];
  int argc = split(line, argv);
  const command_t *cmd = argc > 0 ? lookup(argv[0]) : NULL;
  if (cmd == NULL) {
    s_vm_out[0] = '\0';   // vm_check() let it through: nothing to say
    vm_answered(req);
    return;
  }
  run_captured(cmd, argc, argv, s_vm_out, sizeof s_vm_out, TO_VM);
  if (s_vm_answer_seq != 0) {
    s_vm_answer_req = req;   // it answers later, through cli_reply()
  } else {
    vm_answered(req);
  }
}

int32_t cli_vm_post(const char *line, size_t len)
{
  int check = vm_check(line, len);
  if (check != 0) {
    return check;
  }
  if (!s_vm_taken) {
    return CLI_VM_E_BUSY;   // AppMain has not got to the last one yet
  }
  while (osSemaphoreAcquire(s_vm_done, 0) == osOK) {
    // a timed-out request's late release
  }
  strncpy(s_vm_line, line, sizeof s_vm_line - 1);
  s_vm_line[sizeof s_vm_line - 1] = '\0';
  uint32_t req = ++s_vm_req;
  if (req > INT32_MAX) {
    req = s_vm_req = 1;
  }
  s_vm_taken = false;
  if (!post_event_handler(vm_exec, (void *)(uintptr_t)req)) {
    s_vm_taken = true;
    return CLI_VM_E_BUSY;
  }
  return (int32_t)req;
}

bool cli_vm_wait(uint32_t req, uint32_t timeout_ms, char *out, size_t out_len)
{
  if (osSemaphoreAcquire(s_vm_done, timeout_ms) != osOK || s_vm_done_req != req) {
    return false;
  }
  strncpy(out, s_vm_out, out_len - 1);
  out[out_len - 1] = '\0';
  return true;
}

static void erase_line(void)
{
  for (; s_len > 0; s_len--) {
    printf("\b \b");
  }
}

// The final byte of an escape sequence: up recalls the last line, down clears
// the line; the rest are ignored.
static void escape(int c)
{
  if (c == 'A') {
    erase_line();
    s_len = strlen(s_history);
    memcpy(s_line, s_history, s_len);
    printf("%.*s", (int)s_len, s_line);
  } else if (c == 'B') {
    erase_line();
  }
  fflush(stdout);
}

static void input(int c)
{
  if (s_esc == ESC_GOT_ESC) {
    s_esc = (c == '[') ? ESC_GOT_CSI : ESC_NONE;
    return;
  }
  if (s_esc == ESC_GOT_CSI) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '~') {
      s_esc = ESC_NONE;
      escape(c);
    }
    return;   // a parameter byte
  }
  if (c == '\r' || c == '\n') {
    bool lf_after_cr = (c == '\n' && s_last_cr);
    s_last_cr = (c == '\r');
    if (lf_after_cr) {
      return;
    }
    s_line[s_len] = '\0';
    if (s_len > 0) {
      memcpy(s_history, s_line, s_len + 1);
    }
    s_len = 0;
    execute(s_line);
    return;
  }
  s_last_cr = false;
  if (c == CHAR_ESC) {
    s_esc = ESC_GOT_ESC;
  } else if (c == CHAR_CTRL_A && s_len == 0) {
    // What mpremote sends to enter the raw REPL.
    console_give_to_vm(true);
    vm_attach_console();
  } else if (c == CHAR_CTRL_C) {
    s_len = 0;
    printf("^C");
    prompt();
  } else if ((c == '\b' || c == 0x7f) && s_len > 0) {
    s_len--;
    printf("\b \b");
    fflush(stdout);
  } else if (c >= 0x20 && c < 0x7f && s_len < CLI_LINE_MAX - 1) {
    s_line[s_len++] = (char)c;
    putchar(c);
    fflush(stdout);
  }
}

void cli_poll(void)
{
  if (s_remote_pending && get_system_time_ms() >= s_remote_deadline_ms) {
    s_remote_pending = false;
    if (s_remote_answer != NULL) {
      s_remote_answer(s_remote_seq, "(no answer)");
    }
  }
  if (s_pending) {
    if (get_system_time_ms() < s_deadline_ms) {
      return;
    }
    s_pending = false;
    printf("\r\n(no answer)");
    prompt();
  }
  uint32_t dropped = 0;
  if (console_cli_handover(&dropped)) {
    s_len = 0;
    s_esc = ESC_NONE;
    if (dropped > 0) {
      printf("\r\n(%lu log writes dropped while the console was handed over)", (unsigned long)dropped);
    }
    prompt();
  }
  int c;
  while (!s_pending && console_owner() == CONSOLE_CLI && (c = console_cli_getc()) >= 0) {
    input(c);
  }
}

void cli_init(void)
{
  s_py_lock = osMutexNew(NULL);
  s_vm_done = osSemaphoreNew(1, 0, NULL);
  cli_register("help", cmd_help, "commands (or ?)");
  cli_register("?", cmd_help, NULL);
  cli_register("mem", cmd_mem, "heaps, VM stack");
  cli_register("events", cmd_events, "event loops; events clear");
  prompt();
}
