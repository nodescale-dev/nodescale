// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// nodescale.nv: the application's own NVM3 records (TheoryOfOps.md 5.10, 6.4).
//
// 256 keys, 0 to 255 in Python, NV_KEY_APP_MIN up in NVM3, each holding up to
// NVM3_DEFAULT_MAX_OBJECT_SIZE bytes. NVM3 sits at the top of flash, so they
// outlive core updates, file system formats and bundle installs.
//
// They belong to one pack, like the application sets' records (nv_mgr.h,
// nv_set_app_sets_kept()): the pack NV_KEY_APP_PACK names. An application of
// another pack on trial reads and writes the same keys in a staging range,
// empty at its trial's start; its pass moves them in, the old pack's records
// deleted, and a failure drops them, so a rollback finds the installed pack's
// records as they were (nv_stage.h). Which range an application sees is
// nv_stage_view()'s: the pack's own to the records' pack, the staging range to
// the pack whose records it holds (NV_KEY_APP_STAGE: a trial, or a pass not
// yet moved in, and its safe hold), none to any other, which may not write. A
// staged put() keeps the pass's room (NV_STAGE_RESERVE) and raises EIO as a
// full store does. While a committed move is unfinished, its staged records
// read as the pack's own until a write or a delete replaces them.
//
// put() and delete() spend from the node's one write budget, which every
// pack's application shares: 900 B an hour up to 8 KB of flash bytes, kept
// across a reset (nv_budget.h). An empty budget raises EIO, as a full store
// does, and app.nvBudgetRefused counts the refusals.
//
// NVM3 takes its own lock (a critical section on Series 2), so the VM task
// calls it directly, as AppMain does.

#include <string.h>

#include "py/runtime.h"
#include "py/mperrno.h"

#include "app_log.h"
#include "nvm3_default.h"
#include "nvm3_default_config.h"
#include "nv_keys.h"
#include "nv_mgr.h"
#include "nv_stage.h"
#include "bundle_mgr.h"
#include "features.h"
#include "modnodescale.h"
#include "log_ring.h"
#include "core_port.h"
#include "nv_refused.h"
#include "nv_budget.h"

#define NV_APP_MAX_SIZE NVM3_DEFAULT_MAX_OBJECT_SIZE

// A write refused, by NVM3 (@p ec) or by the budget (0): one line, then one a
// minute at most with the count since (nv_refused.h).
static void refused(int key, Ecode_t ec)
{
  static nv_refused_t s_refused;
  uint32_t unlogged;
  if (!nv_refused_log(&s_refused, core_uptime_ms(), &unlogged)) {
    return;
  }
  if (ec == 0 && unlogged == 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: nodescale.nv: key %u not written: over the write budget, 900 B an hour\n",
             (unsigned)key);
  } else if (ec == 0) {
    core_log(APP_LOG_LEVEL_ERROR,
             "ERROR: nodescale.nv: key %u not written: over the write budget, 900 B an hour; %lu more refused since the last line\n",
             (unsigned)key, (unsigned long)unlogged);
  } else if (unlogged == 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: nodescale.nv: key %u not written: 0x%lx\n", (unsigned)key, (unsigned long)ec);
  } else {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: nodescale.nv: key %u not written: 0x%lx; %lu more refused since the last line\n",
             (unsigned)key, (unsigned long)ec, (unsigned long)unlogged);
  }
}

// The write budget, in RAM a reset keeps, as the log ring's (app_init.c).
static nv_budget_t s_budget __attribute__((section(".noinit")));

static void publish_budget(void)
{
  features_get_app()->nvBudgetRefused = s_budget.refused;
}

void modnodescale_nv_boot(void)
{
  (void)nv_budget_boot(&s_budget, core_uptime_ms());
  publish_budget();
}

// A write of @p cost bytes taken from the budget, or EIO with its line.
static void spend(int key, uint32_t cost)
{
  if (!nv_budget_take(&s_budget, core_uptime_ms(), cost)) {
    publish_budget();
    refused(key, 0);
    mp_raise_OSError(MP_EIO);
  }
}

// The records' range: the pack's, or the staging range for the pack whose
// records it holds (another pack's application on trial, or one whose pass
// could not move them in, and its safe hold); none for any other
// (nv_stage.h).
static nv_view_t view(void)
{
  char staged[NV_STAGE_PACK_MAX];
  bool any = bundle_mgr_trial_pack(staged);
  return nv_stage_view(nv_app_sets_kept(), features_get_app()->pack, any ? staged : NULL);
}

static bool staged(void)
{
  return view() == NV_VIEW_STAGED;
}

// A write with no records to write to (a safe hold of another pack): refused.
static void writable(void)
{
  if (view() == NV_VIEW_NONE) {
    mp_raise_OSError(MP_EACCES);
  }
}

static int key_of(mp_obj_t key_in)
{
  mp_int_t key = mp_obj_get_int(key_in);
  if (key < 0 || key >= NV_KEY_APP_COUNT) {
    mp_raise_ValueError(MP_ERROR_TEXT("key 0 to 255"));
  }
  return (int)key;
}

// The record's bytes into @p buf, or false. While a passed trial's move is
// unfinished, a staged record stands in for one not yet moved.
static bool read_record(int key, uint8_t buf[NV_APP_MAX_SIZE], size_t *len)
{
  uint32_t at;
  if (view() == NV_VIEW_NONE || !nv_stage_get(staged(), key, &at, len) || *len > NV_APP_MAX_SIZE) {
    return false;
  }
  if (nvm3_readData(nvm3_defaultHandle, at, buf, *len) != ECODE_NVM3_OK) {
    mp_raise_OSError(MP_EIO);
  }
  return true;
}

// get(key): the record's bytes, or None.
static mp_obj_t nv_get(mp_obj_t key_in)
{
  uint8_t buf[NV_APP_MAX_SIZE];
  size_t len;
  if (!read_record(key_of(key_in), buf, &len)) {
    return mp_const_none;
  }
  return mp_obj_new_bytes(buf, len);
}
static MP_DEFINE_CONST_FUN_OBJ_1(nv_get_obj, nv_get);

// put(key, value): 1 to 254 bytes. A record that already holds them is not
// written again, so flash wears only on a change.
static mp_obj_t nv_put(mp_obj_t key_in, mp_obj_t value_in)
{
  int key = key_of(key_in);
  writable();
  mp_buffer_info_t value;
  mp_get_buffer_raise(value_in, &value, MP_BUFFER_READ);
  if (value.len == 0 || value.len > NV_APP_MAX_SIZE) {
    mp_raise_ValueError(MP_ERROR_TEXT("1 to 254 bytes"));
  }
  uint8_t stored[NV_APP_MAX_SIZE];
  size_t len;
  if (read_record(key, stored, &len) && len == value.len && memcmp(stored, value.buf, len) == 0) {
    return mp_const_none;
  }
  // The budget first: a refusal spends nothing, and a write NVM3 does not
  // make is given back. On the staging range, a write that would take the
  // room the trial's own pass needs fails as a full store does
  // (nv_stage_put()).
  uint32_t cost = nv_budget_put_cost(value.len);
  spend(key, cost);
  Ecode_t ec = nv_stage_put(staged(), key, value.buf, value.len);
  if (ec != ECODE_NVM3_OK) {
    nv_budget_give(&s_budget, cost);
    refused(key, ec);
    mp_raise_OSError(MP_EIO);
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(nv_put_obj, nv_put);

// delete(key): the record goes; a key with none is not an error, and costs
// nothing.
static mp_obj_t nv_delete(mp_obj_t key_in)
{
  int key = key_of(key_in);
  writable();
  uint32_t at;
  size_t len;
  if (!nv_stage_get(staged(), key, &at, &len)) {
    return mp_const_none;
  }
  spend(key, NV_BUDGET_DELETE);
  Ecode_t ec = nv_stage_delete(staged(), key);
  if (ec != ECODE_NVM3_OK) {
    nv_budget_give(&s_budget, NV_BUDGET_DELETE);
  }
  if (ec != ECODE_NVM3_OK && ec != ECODE_NVM3_ERR_KEY_NOT_FOUND) {
    mp_raise_OSError(MP_EIO);
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(nv_delete_obj, nv_delete);

_Static_assert(NV_KEY_APP_COUNT % NV_STAGE_CHUNK == 0, "whole chunks");

// keys(): the keys that hold a record, ascending.
static mp_obj_t nv_keys(void)
{
  mp_obj_t list = mp_obj_new_list(0, NULL);
  if (view() == NV_VIEW_NONE) {
    return list;
  }
  bool st = staged();
  for (int first = 0; first < NV_KEY_APP_COUNT; first += NV_STAGE_CHUNK) {
    uint32_t present = nv_stage_present(st, first);
    for (int k = 0; k < NV_STAGE_CHUNK; k++) {
      if (present & (1u << k)) {
        mp_obj_list_append(list, MP_OBJ_NEW_SMALL_INT(first + k));
      }
    }
  }
  return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(nv_keys_obj, nv_keys);

static const mp_rom_map_elem_t nv_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale_dot_nv) },
  { MP_ROM_QSTR(MP_QSTR_get), MP_ROM_PTR(&nv_get_obj) },
  { MP_ROM_QSTR(MP_QSTR_put), MP_ROM_PTR(&nv_put_obj) },
  { MP_ROM_QSTR(MP_QSTR_delete), MP_ROM_PTR(&nv_delete_obj) },
  { MP_ROM_QSTR(MP_QSTR_keys), MP_ROM_PTR(&nv_keys_obj) },
  { MP_ROM_QSTR(MP_QSTR_KEYS), MP_ROM_INT(NV_KEY_APP_COUNT) },
  { MP_ROM_QSTR(MP_QSTR_MAX_SIZE), MP_ROM_INT(NV_APP_MAX_SIZE) },
};
static MP_DEFINE_CONST_DICT(nv_globals, nv_globals_table);

const mp_obj_module_t nodescale_nv_module = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&nv_globals,
};
