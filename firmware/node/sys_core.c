// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The system commands (sys_core.h).

#include "build_id.h"
#include "sys_core.h"
#include "console_contract.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "data_model.h"
#include "dm_core.h"
#include "features.h"
#include "coproc_link_client.h"
#include "net_core.h"
#include "nv_keys.h"
#include "nvm3_default.h"
#include "reset.h"
#include "sl_component_catalog.h"
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
#include "FreeRTOS.h"   // FreeRTOS kernel (a one-chip kit): the task list
#include "task.h"
#else
#include "os.h"   // Micrium kernel: the task list
#endif
#include "vm.h"
#include "log_ring.h"
#include "led_mgr.h"
#include "identify.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define NV_LIST_MAX        64     // objects `nv user` and `nv sys` list
#define NV_RESET_DELAY_MS  2000   // for the reply to reach the console or the gateway
#define REBOOT_DELAY_MS    2000   // the same, for `sys reboot`

// ------------------------------------------------------------- version

// The line tools read first (console_contract.h), then the
// build. The coprocessor's version is the one it gave in its last hello (`coproc`).
static void cmd_version(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  if (!data_model_lock(0)) {   // AppMain does not wait out an application's dm.batch()
    printf(DM_CORE_BUSY_REPLY);
    return;
  }
  float main_ver = features_get_node()->fwMainCur;
  float coproc_ver = features_get_node()->fwCoprocCur;
  data_model_unlock();
  printf("\r\n" CONSOLE_VERSION_LINE, (double)main_ver, (double)coproc_ver);
  printf("\r\nNodeScale core %s, built %s; %s", build_id_commit, build_id_time, vm_version());
}

// ----------------------------------------------------------------- sys

static bool s_reset_pending;   // `sys reboot` or `nv reset`: one at a time

static void sys_reboot(void *arg)
{
  (void)arg;
  reset_reboot("sys reboot from CLI");
}

// The status block and its labels (tools read "Last reset:", console_contract.h),
// with the coprocessor's reset cause beside the main SoC's. The node has one
// LED, the core's: no LEDs line. While an application holds the data model
// past SYS_CORE_LOCK_MS, the data model's three fields read "busy" and every
// other line prints as usual, so a tool reading them needs no retry.
static void cmd_sys(int argc, char *argv[])
{
  if (argc >= 2 && strcasecmp(argv[1], "reboot") == 0) {
    if (s_reset_pending) {
      printf("\r\nsys reboot refused: a reboot is already pending");
      return;
    }
    // Late enough that the reply reaches the console or the gateway's `cmd`.
    s_reset_pending = true;
    post_event_handler_delayed(sys_reboot, NULL, REBOOT_DELAY_MS);
    printf("\r\nRebooting in ~2 s...");
    return;
  }
  if (argc >= 2) {
    printf("\r\nsys [reboot]");
    return;
  }
  printf("\r\nSystem Status:");
  if (data_model_lock(SYS_CORE_LOCK_MS)) {   // never the whole of an application's dm.batch()
    uint32_t uptime = features_get_node()->uptime;
    float temp = features_get_node()->sysTmp;
    float vbat = features_get_pwr()->vBat;
    data_model_unlock();
    printf("\r\n  Uptime:     %lu s", (unsigned long)uptime);
    printf("\r\n  Battery:    %.2f V", (double)vbat);
    printf("\r\n  Sys Temp:   %.1f C", (double)temp);
  } else {
    printf("\r\n  Uptime:     busy");
    printf("\r\n  Battery:    busy");
    printf("\r\n  Sys Temp:   busy");
  }
  uint64_t utc_ms = net_core_utc_ms();
  if (utc_ms > 0) {
    printf("\r\n  UTC Time:   %llu (synced)", (unsigned long long)(utc_ms / 1000U));
  } else {
    printf("\r\n  UTC Time:   (not synced)");
  }
  char rst[96];
  reset_cause_str(rst, sizeof rst);
  printf("\r\n  " CONSOLE_LAST_RESET "%s", rst);
  if (coproc_link_client_up()) {
    printf("\r\n  Coproc reset: 0x%08lx", (unsigned long)coproc_link_client_peer()->reset_cause);
  }
}

// ------------------------------------------------------------------ os

#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
// Each task's stack, from FreeRTOS's task list. FreeRTOS keeps no task's
// stack size, only the least it has had free, so that is what is shown.
#define OS_TASKS_MAX 16
static void cmd_os(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  static TaskStatus_t tasks[OS_TASKS_MAX];   // AppMain only
  printf("\r\nOS Tasks:");
  printf("\r\n  %-20s %5s %8s", "Name", "Prio", "StkFree");
  printf("\r\n  -------------------- ----- --------");
  UBaseType_t n = uxTaskGetSystemState(tasks, OS_TASKS_MAX, NULL);
  for (UBaseType_t i = 0; i < n; i++) {
    printf("\r\n  %-20.20s %5u %8u", tasks[i].pcTaskName, (unsigned)tasks[i].uxCurrentPriority,
           (unsigned)(tasks[i].usStackHighWaterMark * sizeof(StackType_t)));
  }
  printf("\r\nTotal tasks: %u", (unsigned)uxTaskGetNumberOfTasks());
}
#else
// Each task's stack, from the kernel's debug list: Micrium's CMSIS layer
// creates every task with stack checking and a cleared stack, so the used
// part is the high-water mark.
static void cmd_os(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  printf("\r\nOS Tasks:");
  printf("\r\n  %-20s %5s %8s %8s %5s", "Name", "Prio", "StkSize", "StkUsed", "%Used");
  printf("\r\n  -------------------- ----- -------- -------- -----");
  int n = 0;
  for (OS_TCB *t = OSTaskDbgListPtr; t != DEF_NULL; t = t->DbgNextPtr) {
    n++;
    const char *name = t->NamePtr != DEF_NULL ? t->NamePtr : "<unnamed>";
    unsigned size = (unsigned)(t->StkSize * sizeof(CPU_STK));
    CPU_STK_SIZE free_stk;
    CPU_STK_SIZE used_stk;
    RTOS_ERR err;
    OSTaskStkChk(t, &free_stk, &used_stk, &err);
    if (err.Code == RTOS_ERR_NONE) {
      unsigned used = (unsigned)(used_stk * sizeof(CPU_STK));
      printf("\r\n  %-20.20s %5u %8u %8u %5u", name, (unsigned)t->Prio, size, used,
             size > 0 ? (100u * used + size / 2) / size : 0u);
    } else {
      printf("\r\n  %-20.20s %5u %8u %8s %5s", name, (unsigned)t->Prio, size, "N/A", "N/A");
    }
  }
  printf("\r\nTotal tasks: %d", n);
}
#endif

// ------------------------------------------------------------------ nv

static void list_objects(nvm3_ObjectKey_t lo, nvm3_ObjectKey_t hi, const char *title)
{
  nvm3_ObjectKey_t keys[NV_LIST_MAX];
  size_t n = nvm3_enumObjects(nvm3_defaultHandle, keys, NV_LIST_MAX, lo, hi);
  printf("\r\n%s (0x%05lx - 0x%05lx):", title, (unsigned long)lo, (unsigned long)hi);
  if (n == 0) {
    printf("\r\n  (none)");
    return;
  }
  for (size_t i = 0; i < n; i++) {
    uint32_t type;
    size_t len;
    if (nvm3_getObjectInfo(nvm3_defaultHandle, keys[i], &type, &len) == ECODE_NVM3_OK) {
      printf("\r\n  0x%05lx: %4u bytes (%s)", (unsigned long)keys[i], (unsigned)len,
             type == NVM3_OBJECTTYPE_COUNTER ? "ctr" : "dat");
    }
  }
  size_t total = nvm3_enumObjects(nvm3_defaultHandle, NULL, 0, lo, hi);
  if (total > NV_LIST_MAX) {
    printf("\r\n  ... and %u more", (unsigned)(total - NV_LIST_MAX));
  }
}

static size_t count(nvm3_ObjectKey_t lo, nvm3_ObjectKey_t hi)
{
  return nvm3_enumObjects(nvm3_defaultHandle, NULL, 0, lo, hi);
}

static void show_nv(void)
{
  printf("\r\nNVM3 Status:");
  nvm3_MemInfo_t mem;
  Ecode_t ec = nvm3_getMemInfo(nvm3_defaultHandle, &mem);
  if (ec == ECODE_NVM3_OK) {
    printf("\r\n  Available Memory: %u bytes", (unsigned)mem.availableMemory);
    printf("\r\n  Memory Low:       %s", mem.isMemoryLow ? "YES" : "no");
    printf("\r\n  Cache Low:        %s", mem.isCacheLow ? "YES" : "no");
    if (mem.isCacheLow) {
      printf("\r\n  Additional Cache Needed: %u entries", (unsigned)mem.additionalCacheNeeded);
    }
  } else {
    printf("\r\n  Failed to get memory info (0x%04lx)", (unsigned long)ec);
  }
  uint32_t erases = 0;
  (void)nvm3_getEraseCount(nvm3_defaultHandle, &erases);
  printf("\r\n  Valid Objects:    %u (user: %u, sys: %u)", (unsigned)nvm3_countObjects(nvm3_defaultHandle),
         (unsigned)count(0x00000, NV_KEY_USER_MAX), (unsigned)count(NV_KEY_USER_MAX + 1, NVM3_KEY_MAX));
  // The user region's owners (nv_keys.h).
  printf("\r\n    data model %u, core %u, application (nodescale.nv) %u, staged on trial %u",
         (unsigned)count(NV_KEY_FEATURE_MIN, NV_KEY_USER_MIN - 1),
         (unsigned)count(NV_KEY_USER_MIN, NV_KEY_APP_MIN - 1),
         (unsigned)count(NV_KEY_APP_MIN, NV_KEY_APP_MIN + NV_KEY_APP_COUNT - 1),
         (unsigned)count(NV_KEY_APP_STAGE_MIN, NV_KEY_APP_STAGE_MIN + NV_KEY_APP_COUNT - 1));
  printf("\r\n  Deleted Objects:  %u", (unsigned)nvm3_countDeletedObjects(nvm3_defaultHandle));
  printf("\r\n  Erase Count:      %lu", (unsigned long)erases);
  printf("\r\n  Repack Needed:    %s", nvm3_repackNeeded(nvm3_defaultHandle) ? "YES" : "no");
}

// Late enough that the reply has gone. Every record goes: the feature mask,
// the network's name and Thread dataset, the goal, the data model's NV
// properties, nodescale.nv's records, the Wi-SUN stack's own. The file system
// (the application) is not NVM3 and stays: `fs format` erases it.
static void nv_reset(void *arg)
{
  (void)arg;
  core_log(APP_LOG_LEVEL_WARNING, "NV: erasing NVM3 (nv reset)\n");
  Ecode_t ec = nvm3_eraseAll(nvm3_defaultHandle);
  if (ec != ECODE_NVM3_OK) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: NV: the erase failed (0x%lx); rebooting anyway\n", (unsigned long)ec);
  }
  reset_reboot("nv reset");
}

static void cmd_nv(int argc, char *argv[])
{
  if (argc < 2) {
    show_nv();
  } else if (strcmp(argv[1], "user") == 0) {
    list_objects(0x00000, NV_KEY_USER_MAX, "User Objects");
  } else if (strcmp(argv[1], "sys") == 0) {
    list_objects(NV_KEY_USER_MAX + 1, NVM3_KEY_MAX, "System Objects");
  } else if (strcmp(argv[1], "reset") == 0) {
    if (s_reset_pending) {
      printf("\r\nnv reset refused: a reboot is already pending");
      return;
    }
    s_reset_pending = true;
    post_event_handler_delayed(nv_reset, NULL, NV_RESET_DELAY_MS);
    printf("\r\nnv reset: erasing NVM3 and rebooting in ~2 s...");
  } else {
    // user: keys below 0x10000; sys: 0x10000 up; reset: erase all of NVM3
    // and reboot (the file system stays: fs format).
    printf("\r\nnv [user|sys|reset]");
  }
}

// ------------------------------------------------------------------ log

// The tokenized log's ring (core/log_ring.h): what the gateway's lget reads.
static void cmd_log(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  log_ring_stats_t st;
  if (!log_ring_stats(&st)) {
    printf("\r\nLog ring: not started");
    return;
  }
  if (st.adopted) {
    printf("\r\nLog ring: id 0x%08lx, kept across the last reset", (unsigned long)st.ring_id);
  } else {
    printf("\r\nLog ring: id 0x%08lx, made anew at this boot: %s", (unsigned long)st.ring_id, st.why);
  }
  printf("\r\n  Records:  %lu to %lu (%lu held, %lu overwritten)", (unsigned long)st.first,
         (unsigned long)st.end, (unsigned long)(st.end - st.first), (unsigned long)st.first);
  printf("\r\n  Bytes:    %lu of %lu", (unsigned long)st.used, (unsigned long)st.size);
}

// ------------------------------------------------------------- identify and reboot

// The gateway's node.do_id and node.rebootTmo writes (core/identify.h): the
// identify pattern while do_id is true, the pattern before it once it is
// false, and a reset rebootTmo seconds after the node takes the value. The
// network (joining) and the application (nodescale.led) set the LED's pattern
// too; one they set while identify shows becomes the pattern identify puts
// back, and identify takes the LED again within a tick.
#define IDENTIFY_TICK_MS   1000
#define IDENTIFY_ON_MS     250    // nodescale.led's IDENTIFY pattern
#define IDENTIFY_OFF_MS    250

static identify_state_t s_identify;
static uint16_t s_saved_on_ms;
static uint16_t s_saved_off_ms;

static void identify_reboot(void *arg)
{
  (void)arg;
  reset_reboot("rebootTmo from gateway");
}

static void identify_poll(void *arg)
{
  (void)arg;
  node_properties_t *w = features_get_node();
  identify_actions_t a = identify_tick(&s_identify, w->do_identify, &w->rebootTmo, IDENTIFY_TICK_MS);
  uint16_t on_ms;
  uint16_t off_ms;
  led_mgr_get_pattern(&on_ms, &off_ms);
  bool showing = on_ms == IDENTIFY_ON_MS && off_ms == IDENTIFY_OFF_MS;
  if (a.start_identify) {
    s_saved_on_ms = on_ms;
    s_saved_off_ms = off_ms;
    led_mgr_set_pattern(IDENTIFY_ON_MS, IDENTIFY_OFF_MS);
    core_log(APP_LOG_LEVEL_INFO, "Identify on\n");
  } else if (a.stop_identify) {
    led_mgr_set_pattern(s_saved_on_ms, s_saved_off_ms);
    core_log(APP_LOG_LEVEL_INFO, "Identify off\n");
  } else if (s_identify.identifying && !showing) {
    // The network or the application set the LED while identify showed: that
    // is the pattern to come back to, and identify takes the LED again.
    s_saved_on_ms = on_ms;
    s_saved_off_ms = off_ms;
    led_mgr_set_pattern(IDENTIFY_ON_MS, IDENTIFY_OFF_MS);
  }
  if (a.reboot_scheduled) {
    core_log(APP_LOG_LEVEL_WARNING, "Reboot scheduled in %lu ms\n",
             (unsigned long)s_identify.reboot_countdown_ms);
  }
  if (a.reboot_now && !s_reset_pending) {
    s_reset_pending = true;
    post_event_handler(identify_reboot, NULL);
  }
}

void sys_core_init(void)
{
  if (register_periodic_event(identify_poll, IDENTIFY_TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the identify tick did not start\n");
  }
  cli_register("version", cmd_version, "versions");
  cli_register("sys", cmd_sys, "sys [reboot]");
  cli_register("os", cmd_os, "task stacks");
  cli_register("nv", cmd_nv, "nv [user|sys|reset]");
  cli_register("log", cmd_log, "tokenized log ring");
}
