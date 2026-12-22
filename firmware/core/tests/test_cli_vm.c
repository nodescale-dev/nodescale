// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// nodescale.cli.run()'s gate in firmware/node/cli.c (cli_vm_post()), against
// every line of shared/mesh_commands.py's vectors: a secure build
// (test_cli_vm_secure) takes from the VM exactly the lines it answers over the
// mesh and refuses the rest with CLI_VM_E_REFUSED; a dev build (test_cli_vm)
// takes every C command. `py <statement>` waits for the VM in either build,
// so it is refused as Python first. The policy and the command split words
// alike (spaces and tabs), and a secure build refuses whole a line that would
// run cut short (a NUL, CLI_LINE_MAX), where a dev build runs it up to the cut.
//
// Every command a vector names is registered as a stub that records it ran
// (MAX_COMMANDS raised to hold them all); AppMain is the test's one thread,
// and a posted request runs at once.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app.h"
#include "cli.h"
#include "cli_policy.h"
#include "cmsis_os2.h"
#include "console.h"
#include "coproc_link_client.h"
#include "reset.h"
#include "sl_iostream.h"
#include "sl_memory_manager.h"
#include "vm.h"

#include "mesh_vectors.h"

static int s_failures;
static int s_checks;

#define CHECK(cond, ...)                                  \
  do {                                                    \
    s_checks++;                                           \
    if (!(cond)) {                                        \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                       \
      fprintf(stderr, "\n");                              \
      s_failures++;                                       \
    }                                                     \
  } while (0)

// ------------------------------------------------------------------ stubs

static int s_ran;
static int s_vm_posts;   // lines handed to the VM as an application's command
static int s_argc;   // the last run's words, as cli.c split them

static void stub_command(int argc, char *argv[])
{
  (void)argv;
  s_argc = argc;
  s_ran++;
}

// A line as nodescale.cli.run() posts it: the whole str, its length included.
static int32_t post(const char *line) { return cli_vm_post(line, strlen(line)); }

bool post_event_handler(AppEventHandler_t handler, void *arg)
{
  handler(arg);   // AppMain takes the request at once
  return true;
}

void post_event_sure(app_sure_t *place, AppEventHandler_t handler, void *arg)
{
  (void)place;
  handler(arg);
}

uint64_t get_system_time_ms(void) { return 0; }
uint64_t core_uptime_ms(void) { return 0; }   // the log's timestamps (cli_register's error line)

osMutexId_t osMutexNew(const osMutexAttr_t *attr) { (void)attr; return (osMutexId_t)1; }
osStatus_t osMutexAcquire(osMutexId_t m, uint32_t t) { (void)m; (void)t; return osOK; }
osStatus_t osMutexRelease(osMutexId_t m) { (void)m; return osOK; }
static int s_sem;
osSemaphoreId_t osSemaphoreNew(uint32_t max, uint32_t initial, const osSemaphoreAttr_t *attr)
{
  (void)max;
  (void)attr;
  s_sem = (int)initial;
  return (osSemaphoreId_t)&s_sem;
}
osStatus_t osSemaphoreAcquire(osSemaphoreId_t s, uint32_t t)
{
  (void)s;
  (void)t;
  if (s_sem == 0) {
    return osErrorResource;
  }
  s_sem--;
  return osOK;
}
osStatus_t osSemaphoreRelease(osSemaphoreId_t s) { (void)s; s_sem++; return osOK; }

static sl_iostream_t *s_default;
sl_iostream_t *sl_iostream_get_default(void) { return s_default; }
sl_status_t sl_iostream_set_default(sl_iostream_t *stream) { s_default = stream; return SL_STATUS_OK; }
sl_status_t sl_memory_get_heap_info(sl_memory_heap_info_t *info) { memset(info, 0, sizeof *info); return SL_STATUS_OK; }
size_t sl_memory_get_heap_high_watermark(void) { return 0; }

// What cli.c reaches for that the gate never calls.
console_owner_t console_owner(void) { return CONSOLE_CLI; }
int console_cli_getc(void) { return -1; }
bool console_cli_handover(uint32_t *dropped) { (void)dropped; return false; }
void console_give_to_vm(bool raw) { (void)raw; }
void vm_attach_console(void) {}
static EventLoopStats_t s_stats;
const EventLoopStats_t *get_event_loop_stats(void) { return &s_stats; }
void clear_event_loop_stats(void) {}
bool coproc_link_client_up(void) { return false; }
const coproc_link_peer_t *coproc_link_client_peer(void) { return NULL; }
void coproc_link_client_clear_loop_max(void) {}
void vm_status(vm_status_t *out) { memset(out, 0, sizeof *out); }
bool vm_post_cli(uint8_t slot, uint32_t seq, const char *line) { (void)slot; (void)seq; (void)line; s_vm_posts++; return true; }

// ------------------------------------------------------------------ the test

int main(void)
{
  // What the commands print (`mem`, `events`) is not the test's: its own
  // lines go to stderr.
  if (freopen("/dev/null", "w", stdout) == NULL) {
    return 2;
  }
  cli_init();
  // An application's command of a name the core has on other boards, before the
  // stubs take the name: the gateway's `cmd` runs it on a dev build only.
  char reply[128];
  CHECK(cli_py_register("radio", "an application's") >= 0, "the name is free");
  s_vm_posts = 0;
  (void)cli_exec_capture("radio", reply, sizeof reply);
#if defined(NODESCALE_SECURE_BUILD)
  CHECK(s_vm_posts == 0, "a secure build runs no application's command over the mesh");
  CHECK(strcmp(reply, CLI_POLICY_REFUSAL) == 0, "it is refused: %s", reply);
#else
  CHECK(s_vm_posts == 1, "a dev build runs an application's command over the mesh");
#endif
  cli_py_clear();
  // Each vector's command, once.
  static char names[MAX_COMMANDS][CLI_NAME_MAX];
  int n_names = 0;
  for (size_t i = 0; i < sizeof MESH_VECTORS / sizeof MESH_VECTORS[0]; i++) {
    char word[CLI_NAME_MAX] = { 0 };
    size_t len = strcspn(MESH_VECTORS[i].line, " ");
    if (len == 0 || len >= sizeof word) {
      continue;
    }
    memcpy(word, MESH_VECTORS[i].line, len);
    bool seen = strcasecmp(word, "help") == 0 || strcmp(word, "?") == 0 || strcasecmp(word, "mem") == 0
                || strcasecmp(word, "events") == 0;   // cli_init()'s own
    for (int k = 0; k < n_names && !seen; k++) {
      seen = strcmp(names[k], word) == 0;
    }
    if (!seen && n_names < MAX_COMMANDS) {
      strcpy(names[n_names], word);
      cli_register(names[n_names], stub_command, "a stub");
      n_names++;
    }
  }

  int refused = 0;
  for (size_t i = 0; i < sizeof MESH_VECTORS / sizeof MESH_VECTORS[0]; i++) {
    const char *line = MESH_VECTORS[i].line;
    int32_t got = post(line);
    bool py = strncmp(line, "py ", 3) == 0;
#if defined(NODESCALE_SECURE_BUILD)
    int32_t want_refusal = py ? CLI_VM_E_PYTHON : CLI_VM_E_REFUSED;
    if (MESH_VECTORS[i].answered) {
      CHECK(got > 0, "`%s` is answered over the mesh, so the VM runs it (got %ld)", line, (long)got);
    } else {
      CHECK(got == want_refusal, "`%s` is refused over the mesh, so the VM refuses it (got %ld)", line,
            (long)got);
      refused += got == CLI_VM_E_REFUSED;
    }
#else
    if (py) {
      CHECK(got == CLI_VM_E_PYTHON, "`%s` waits for the VM (got %ld)", line, (long)got);
    } else {
      CHECK(got > 0, "a dev build runs `%s` from the VM (got %ld)", line, (long)got);
    }
#endif
    if (got > 0) {
      char out[64];
      CHECK(cli_vm_wait((uint32_t)got, 0, out, sizeof out), "`%s` is answered", line);
    }
  }
  CHECK(post("") == CLI_VM_E_EMPTY, "an empty line");
  CHECK(post("no-such-command") == CLI_VM_E_UNKNOWN, "an unknown command");
#if defined(NODESCALE_SECURE_BUILD)
  CHECK(refused > 10, "the vectors refuse lines (%d)", refused);
  // Words match exactly, as over the mesh: a case or spacing of a usb-only
  // line is refused too, and extra spaces do not hide a read.
  CHECK(post("SITE KEY 00") == CLI_VM_E_REFUSED, "a usb-only line in capitals");
  CHECK(post("  nv   reset ") == CLI_VM_E_REFUSED, "a usb-only line with extra spaces");
  CHECK(post("  version  ") > 0, "a read with extra spaces");
  int ran = s_ran;
  (void)post("nv reset");
  CHECK(s_ran == ran, "a refused line never runs");
  // The policy and the command split words alike, on spaces and tabs: a tab
  // hides neither a write nor a usb-only line, and a read runs with the words
  // the policy counted.
  CHECK(post("site\tkey\t00") == CLI_VM_E_REFUSED, "a usb-only line split by tabs");
  CHECK(post("dm\tnode\tname\tx") == CLI_VM_E_REFUSED, "a write split by tabs");
  CHECK(post("\tversion\t") > 0, "a read between tabs");
  CHECK(post("dm\tnode \tname") > 0 && s_argc == 3, "a read split by tabs and spaces runs as 3 words (%d)",
        s_argc);
  CHECK(post("dfu\tstatus") > 0 && s_argc == 2, "`dfu status` split by a tab runs as 2 words (%d)", s_argc);
  // The policy judges the line that runs: a line past CLI_LINE_MAX would run
  // cut short, so `dfu` padded until `status` falls off is refused whole, and
  // the usb-only `dfu` never runs.
  static char padded[CLI_LINE_MAX + 16];
  snprintf(padded, sizeof padded, "dfu%*sstatus", CLI_LINE_MAX - 4, "");
  ran = s_ran;
  CHECK(post(padded) == CLI_VM_E_LONG, "a line of %zu characters is refused", strlen(padded));
  CHECK(s_ran == ran, "a padded usb-only line never runs");
  snprintf(padded, sizeof padded, "version%*s", CLI_LINE_MAX - 7, "");
  CHECK(post(padded) == CLI_VM_E_LONG, "a read of %zu characters is refused as too long, not as words",
        strlen(padded));
  snprintf(padded, sizeof padded, "dfu%*sstatus", CLI_LINE_MAX - 10, "");
  CHECK(strlen(padded) == CLI_LINE_MAX - 1, "the longest line that runs whole");
  CHECK(post(padded) > 0 && s_argc == 2, "a mesh-read line that fits whole runs whole (%d words)", s_argc);
  // A NUL would cut the line too: refused whole.
  ran = s_ran;
  CHECK(cli_vm_post("version\0nv reset", 16) == CLI_VM_E_NUL, "a line holding a NUL");
  CHECK(s_ran == ran, "a line holding a NUL never runs");
#else
  (void)refused;
  // A dev build runs a line up to its cut, the same words with spaces or
  // tabs.
  CHECK(post("dm\tnode \tname") > 0 && s_argc == 3, "tabs and spaces split alike (%d)", s_argc);
  CHECK(cli_vm_post("version\0nv reset", 16) > 0 && s_argc == 1, "a line runs up to its NUL (%d)", s_argc);
  static char padded[CLI_LINE_MAX + 16];
  snprintf(padded, sizeof padded, "dfu%*sstatus", CLI_LINE_MAX - 4, "");
  CHECK(post(padded) > 0 && s_argc == 1, "a long line runs cut short (%d)", s_argc);
#endif
  fprintf(stderr, "test_cli_vm%s: %d checks, %d failed\n",
#if defined(NODESCALE_SECURE_BUILD)
         " (secure build)",
#else
         "",
#endif
         s_checks, s_failures);
  return s_failures ? 1 : 0;
}
