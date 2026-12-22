// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The console commands that read the data model (`version` and `sys` in
// sys_core.c, `features` and `dm` in dm_core.c) while an application holds
// the data model's lock with dm.batch(), against firmware/node's own files
// and the real engine, with the commands' peers stubbed.
//
// AppMain runs these commands, from the USB console and from the gateway's
// `cmd`. It must never wait out the lock: that wait lasts as long as the
// batch, and while AppMain waits the gateway protocol and the watchdog feed
// stop, so a batch past the watchdog's ~65 s resets the node. Here the lock
// is the test's: while "the application" holds it, a take longer than
// SYS_CORE_LOCK_MS is counted as AppMain stopping, a bounded take is added
// to AppMain's time for that second, and every take fails, as on the target.
//
// For 70 simulated seconds of a held batch, AppMain's second runs each
// command and the core's 1 s tick: `version`, `features` and `dm` answer
// busy, `sys` prints every line that needs no data model (the box-build
// station reads "Last reset:") and marks the others busy, no take waits
// longer than SYS_CORE_LOCK_MS, and the tick keeps running (it skips its
// update). Once the batch ends each command answers in its usual words.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "app.h"
#include "build_id.h"
#include "cli.h"
#include "core_port.h"
#include "data_model.h"
#include "dm_core.h"
#include "features.h"
#include "coproc_link_client.h"
#include "led_mgr.h"
#include "net_core.h"
#include "nv_mgr.h"
#include "nvm3_default.h"
#include "os.h"
#include "py/parsenum.h"
#include "reset.h"
#include "sl_hal_emu.h"
#include "sys_core.h"
#include "vm.h"

static int s_failures;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

// ------------------------------------------------- the lock and the clock

static bool s_app_holds;       // the application is inside dm.batch()
static int s_appmain_waits;    // takes that would have stopped AppMain
static uint32_t s_bounded_ms;  // AppMain's bounded waits in the current second
static uint64_t s_now_ms = 1000;

bool core_dm_lock(uint32_t timeout_ms)
{
  if (s_app_holds) {
    if (timeout_ms > SYS_CORE_LOCK_MS) {
      s_appmain_waits++;   // on the target AppMain stops here until the batch ends
    } else {
      s_bounded_ms += timeout_ms;
    }
    return false;
  }
  return true;
}

void core_dm_unlock(void)
{
}

uint64_t core_uptime_ms(void)
{
  return s_now_ms;
}

uint64_t get_system_time_ms(void)
{
  return s_now_ms;
}

// ------------------------------------------------- AppMain's queue and the CLI

#define MAX_PERIODIC 4
static PeriodicEventHandler_t s_periodic[MAX_PERIODIC];
static int s_periodic_count;

app_timer_t register_periodic_event(PeriodicEventHandler_t handler, uint32_t period_ms)
{
  (void)period_ms;
  if (s_periodic_count == MAX_PERIODIC) {
    return NULL;
  }
  s_periodic[s_periodic_count++] = handler;
  return (app_timer_t)&s_periodic[s_periodic_count - 1];
}

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  (void)func;
  (void)arg;
  return true;
}

void post_event_sure(app_sure_t *place, AppEventHandler_t func, void *arg)
{
  (void)place;
  (void)post_event_handler(func, arg);
}

void post_event_sure_delayed(app_sure_t *place, AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)delay_ms;
  post_event_sure(place, func, arg);
}

void post_event_handler_delayed(AppEventHandler_t func, void *arg, uint32_t delay_ms)
{
  (void)func;
  (void)arg;
  (void)delay_ms;
}

#define MAX_COMMANDS 16
static struct {
  const char *name;
  cli_fn_t fn;
} s_commands[MAX_COMMANDS];
static int s_command_count;

void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  (void)help;
  if (s_command_count < MAX_COMMANDS) {
    s_commands[s_command_count].name = name;
    s_commands[s_command_count].fn = fn;
    s_command_count++;
  }
}

void cli_buffer_begin(char *buf, size_t len)
{
  (void)buf;
  (void)len;
}

void cli_buffer_end(void)
{
}

// One command line, run as AppMain runs it; its output, captured from stdout.
static const char *run(const char *line)
{
  static char out[8192];
  char copy[128];
  char *argv[8];
  int argc = 0;
  snprintf(copy, sizeof copy, "%s", line);
  for (char *tok = strtok(copy, " "); tok != NULL && argc < 8; tok = strtok(NULL, " ")) {
    argv[argc++] = tok;
  }
  cli_fn_t fn = NULL;
  for (int i = 0; i < s_command_count; i++) {
    if (strcmp(s_commands[i].name, argv[0]) == 0) {
      fn = s_commands[i].fn;
    }
  }
  if (fn == NULL) {
    printf("FAIL: no command %s registered\n", argv[0]);
    s_failures++;
    return "";
  }
  fflush(stdout);
  FILE *f = tmpfile();
  int saved = dup(STDOUT_FILENO);
  if (f == NULL || saved < 0 || dup2(fileno(f), STDOUT_FILENO) < 0) {
    printf("FAIL: cannot capture stdout\n");
    exit(1);
  }
  fn(argc, argv);
  fflush(stdout);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  rewind(f);
  size_t n = fread(out, 1, sizeof out - 1, f);
  out[n] = '\0';
  fclose(f);
  return out;
}

// ------------------------------------------------- the commands' peers

const char build_id_commit[] = "0123abcde";
const char build_id_time[] = "2026-01-01 00:00";

const char *vm_version(void)
{
  return "MicroPython (test)";
}

void vm_post_written(uint32_t mask)
{
  (void)mask;
}

void vm_post_validate(uint32_t mask)
{
  (void)mask;
}

bool coproc_link_client_up(void)
{
  return false;
}

const coproc_link_peer_t *coproc_link_client_peer(void)
{
  static coproc_link_peer_t peer;
  return &peer;
}

uint64_t net_core_utc_ms(void)
{
  return 0;
}

bool net_core_utc_synced(void)
{
  return false;
}

void reset_cause_str(char *buf, size_t size)
{
  snprintf(buf, size, "POR");
}

void reset_reboot(const char *reason)
{
  printf("FAIL: reset_reboot(%s)\n", reason);
  exit(1);
}

sl_status_t commit_nv(void)
{
  return SL_STATUS_OK;
}

sl_status_t restore_nv(void)
{
  return SL_STATUS_OK;
}

float sl_hal_emu_get_temperature(void)
{
  return 31.5f;
}

const char *mp_parse_float_internal(const char *str, size_t len, mp_float_t *res)
{
  (void)len;
  char *end;
  *res = strtof(str, &end);
  return end;
}

static uint16_t s_led_on_ms = LED_MGR_HEARTBEAT_ON_MS;
static uint16_t s_led_off_ms = LED_MGR_HEARTBEAT_OFF_MS;

void led_mgr_set_pattern(uint16_t on_ms, uint16_t off_ms)
{
  s_led_on_ms = on_ms;
  s_led_off_ms = off_ms;
}

void led_mgr_get_pattern(uint16_t *on_ms, uint16_t *off_ms)
{
  *on_ms = s_led_on_ms;
  *off_ms = s_led_off_ms;
}

OS_TCB *OSTaskDbgListPtr;

void OSTaskStkChk(OS_TCB *p_tcb, CPU_STK_SIZE *p_free, CPU_STK_SIZE *p_used, RTOS_ERR *p_err)
{
  (void)p_tcb;
  *p_free = 0;
  *p_used = 0;
  p_err->Code = RTOS_ERR_NONE;
}

static nvm3_Handle_t s_nvm3;
nvm3_Handle_t *nvm3_defaultHandle = &s_nvm3;

Ecode_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key, uint32_t *type, size_t *len)
{
  (void)h;
  (void)key;
  (void)type;
  (void)len;
  return ECODE_NVM3_ERR_KEY_NOT_FOUND;
}

Ecode_t nvm3_deleteObject(nvm3_Handle_t *h, nvm3_ObjectKey_t key)
{
  (void)h;
  (void)key;
  return ECODE_NVM3_ERR_KEY_NOT_FOUND;
}

size_t nvm3_enumObjects(nvm3_Handle_t *h, nvm3_ObjectKey_t *keys, size_t n, nvm3_ObjectKey_t min,
                        nvm3_ObjectKey_t max)
{
  (void)h;
  (void)keys;
  (void)n;
  (void)min;
  (void)max;
  return 0;
}

Ecode_t nvm3_getMemInfo(nvm3_Handle_t *h, nvm3_MemInfo_t *mem)
{
  (void)h;
  memset(mem, 0, sizeof *mem);
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_getEraseCount(nvm3_Handle_t *h, uint32_t *count)
{
  (void)h;
  *count = 0;
  return ECODE_NVM3_OK;
}

size_t nvm3_countObjects(nvm3_Handle_t *h)
{
  (void)h;
  return 0;
}

size_t nvm3_countDeletedObjects(nvm3_Handle_t *h)
{
  (void)h;
  return 0;
}

int nvm3_repackNeeded(nvm3_Handle_t *h)
{
  (void)h;
  return 0;
}

Ecode_t nvm3_eraseAll(nvm3_Handle_t *h)
{
  (void)h;
  return ECODE_NVM3_OK;
}

// ------------------------------------------------- the test

static const char *const READERS[] = { "version", "sys", "features", "dm" };
#define READER_COUNT (sizeof READERS / sizeof READERS[0])

int main(void)
{
  dm_core_init(0);
  sys_core_init();
  CHECK(s_periodic_count == 2);   // the core's node tick and sys_core's identify tick

  features_get_node()->fwMainCur = 1.4f;
  features_get_node()->fwCoprocCur = 2.3f;
  features_get_pwr()->vBat = 26.38f;

  // The application's batch: 70 s, past the watchdog's ~65 s. Each second
  // AppMain runs every command (a gateway `cmd` and a console line) and the
  // core's tick; a second in which nothing waited is a second it fed the dog.
  s_app_holds = true;
  int fed = 0;
  for (int second = 0; second < 70; second++) {
    s_now_ms += 1000;
    int waits_before = s_appmain_waits;
    s_bounded_ms = 0;
    for (size_t i = 0; i < READER_COUNT; i++) {
      const char *out = run(READERS[i]);
      bool ok;
      if (strcmp(READERS[i], "sys") == 0) {
        ok = strncmp(out, "\r\nSystem Status:", strlen("\r\nSystem Status:")) == 0
             && strstr(out, "\r\n  Sys Temp:   busy") != NULL
             && strstr(out, "\r\n  UTC Time:   (not synced)") != NULL
             && strstr(out, "\r\n  Last reset: POR") != NULL;
      } else {
        ok = strcmp(out, DM_CORE_BUSY_REPLY) == 0;
      }
      if (!ok) {
        printf("FAIL: `%s` during a batch replied \"%s\"\n", READERS[i], out);
        s_failures++;
      }
    }
    for (int i = 0; i < s_periodic_count; i++) {
      s_periodic[i](NULL);
    }
    if (s_appmain_waits == waits_before && s_bounded_ms < 1000) {
      fed++;
    }
  }
  CHECK(s_appmain_waits == 0);
  CHECK(fed == 70);
  CHECK(features_get_node()->uptime == 0);   // the tick skipped its update while held

  // The batch ends: the same commands answer as they always have.
  s_app_holds = false;
  for (int i = 0; i < s_periodic_count; i++) {
    s_periodic[i](NULL);
  }
  CHECK(features_get_node()->uptime == (uint32_t)(s_now_ms / 1000U));

  const char *out = run("version");
  CHECK(strncmp(out, "\r\nFirmware: main v1.4, coproc v2.3\r\nNodeScale core 0123abcde, built ",
                strlen("\r\nFirmware: main v1.4, coproc v2.3\r\nNodeScale core 0123abcde, built ")) == 0);

  out = run("sys");
  CHECK(strncmp(out, "\r\nSystem Status:\r\n  Uptime:     71 s\r\n  Battery:    26.38 V\r\n  Sys Temp:   31.5 C",
                strlen("\r\nSystem Status:\r\n  Uptime:     71 s\r\n  Battery:    26.38 V\r\n  Sys Temp:   31.5 C")) == 0);
  CHECK(strstr(out, "\r\n  Last reset: POR") != NULL);

  out = run("features");
  CHECK(strncmp(out, "\r\nfeature mask 0x", strlen("\r\nfeature mask 0x")) == 0);
  CHECK(strstr(out, "] node ") != NULL);

  out = run("dm");
  CHECK(strstr(out, "node") != NULL);
  CHECK(strstr(out, "busy") == NULL);

  CHECK(s_appmain_waits == 0);

  if (s_failures != 0) {
    printf("test_console_busy: %d failure(s)\n", s_failures);
    return 1;
  }
  printf("test_console_busy: ok (70 s of a held batch, %zu commands each second, no unbounded wait)\n",
         READER_COUNT);
  return 0;
}
