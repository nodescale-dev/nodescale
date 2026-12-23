// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A data file from the gateway into the image slot (data_fetch.h). */

#include "data_fetch.h"

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "bundle_mgr.h"
#include "cmsis_os2.h"
#include "fw_fetch.h"
#include "fw_slot_owner.h"
#include "net_core.h"
#include "ota_mgr.h"

static data_fetch_status_t s;     /* under df_lock() */
static uint32_t s_ready_gen;      /* the slot's generation once READY */
static uint32_t s_asked;          /* counts start() and release(), so a late
                                     outcome of one never lands on the next */
static uint32_t s_fetch_of;       /* the s_asked the fetch under way belongs to */

static int32_t df_lock(void)
{
  return osKernelLock();
}

static void df_unlock(int32_t l)
{
  (void)osKernelRestoreLock(l);
}

static void fail_locked(const char *why)
{
  s.state = DATA_FETCH_FAILED;
  s.pct = 0;
  (void)snprintf(s.why, sizeof s.why, "%s", why);
}

// The outcome of request @p ask, dropped when a release() or a newer start()
// came meanwhile.
static void fail(uint32_t ask, const char *why)
{
  int32_t l = df_lock();
  bool mine = ask == s_asked && s.state == DATA_FETCH_FETCHING;
  if (mine) {
    fail_locked(why);
  }
  df_unlock(l);
  if (mine) {
    app_log_info("Data: %s not fetched: %s\n", s.name, why);
  }
}

// AppMain: the fetch's outcome.
static void fetch_done(fw_fetch_result_t result)
{
  int32_t l = df_lock();
  uint32_t ask = s_fetch_of;
  bool mine = ask == s_asked && s.state == DATA_FETCH_FETCHING;
  if (mine && result == FW_FETCH_OK) {
    s.state = DATA_FETCH_READY;
    s.pct = 100;
    s.size = fw_fetch_size();
    s.crc = fw_fetch_crc();
    s_ready_gen = fw_slot_generation();
  }
  df_unlock(l);
  if (!mine) {
    return;
  }
  if (result == FW_FETCH_OK) {
    app_log_info("Data: %s in the slot, %lu B\n", s.name, (unsigned long)s.size);
  } else if (result == FW_FETCH_SLOT) {
    fail(ask, "the slot is busy");
  } else {
    fail(ask, fw_fetch_result_name(result));
  }
}

// AppMain: the refusals that depend on the node's state, then the fetch.
static void start_on_appmain(void *arg)
{
  (void)arg;
  int32_t l = df_lock();
  bool asked = s.state == DATA_FETCH_FETCHING && s_fetch_of != s_asked;
  uint32_t ask = s_asked;
  char name[DATA_FETCH_NAME_MAX];
  memcpy(name, s.name, sizeof name);
  df_unlock(l);
  if (!asked) {
    return;   // released before AppMain got to it
  }
  // The lowest writer: a firmware or bundle goal under way or waiting, or
  // anything staged or armed in the slot, comes first.
  if (ota_mgr_updating()) {
    fail(ask, "busy: a firmware update is under way or waiting");
    return;
  }
  if (bundle_mgr_goal_pending()) {
    fail(ask, "busy: a bundle is being installed or waiting");
    return;
  }
  if (fw_slot_any_staged()) {
    fail(ask, "busy: the slot holds a staged image");
    return;
  }
  // A USB session writes the slot (usb_dfu.c): a download begun now would
  // land after it, over what it wrote.
  if (fw_slot_held()) {
    fail(ask, "busy: a USB update session holds the slot");
    return;
  }
  net_addr_t gateway;
  if (!net_core_gateway(&gateway)) {
    fail(ask, "no gateway to fetch from");
    return;
  }
  l = df_lock();
  asked = ask == s_asked;
  if (asked) {
    s_fetch_of = ask;
  }
  df_unlock(l);
  if (!asked) {
    return;   // released, or asked again, while AppMain was refusing
  }
  if (!fw_fetch_start_file(FW_IMAGE_DATA, name, 0.0f, &gateway, fetch_done)) {
    fail(ask, "busy: another download is running");
    return;
  }
  app_log_info("Data: fetching %s\n", name);
}

bool data_fetch_start(const char *name)
{
  size_t n = strlen(name);
  if (n == 0 || n >= DATA_FETCH_NAME_MAX || strchr(name, '/') != NULL) {
    return false;
  }
  int32_t l = df_lock();
  if (s.state == DATA_FETCH_FETCHING) {
    df_unlock(l);
    return false;
  }
  memset(&s, 0, sizeof s);
  memcpy(s.name, name, n + 1);
  s.state = DATA_FETCH_FETCHING;
  s_asked++;
  df_unlock(l);
  if (!post_event_handler(start_on_appmain, NULL)) {
    post_event_handler_delayed(start_on_appmain, NULL, 10);
  }
  return true;
}

bool data_fetch_fetching(void)
{
  int32_t l = df_lock();
  bool fetching = s.state == DATA_FETCH_FETCHING;
  df_unlock(l);
  return fetching;
}

const char *data_fetch_usb_refusal(void)
{
  if (data_fetch_fetching()) {
    return "a data file is being fetched";
  }
  // The session holds the slot itself: only an update beside that hold refuses.
  if (ota_mgr_updating()) {
    return "a firmware update is under way or waiting";
  }
  if (bundle_mgr_goal_pending()) {
    return "a bundle is being installed or waiting";
  }
  if (fw_slot_any_staged()) {
    return "the slot holds a staged image";
  }
  return NULL;
}

void data_fetch_adopt(const char *name, uint32_t size, uint32_t crc)
{
  int32_t l = df_lock();
  memset(&s, 0, sizeof s);
  (void)snprintf(s.name, sizeof s.name, "%s", name);
  s.state = DATA_FETCH_READY;
  s.pct = 100;
  s.size = size;
  s.crc = crc;
  s_ready_gen = fw_slot_generation();
  s_asked++;   // an outcome of an earlier request never lands on this file
  df_unlock(l);
  app_log_info("Data: %s in the slot over USB, %lu B\n", name, (unsigned long)size);
}

void data_fetch_status(data_fetch_status_t *out)
{
  int32_t l = df_lock();
  *out = s;
  if (s.state == DATA_FETCH_FETCHING && s_fetch_of == s_asked) {
    out->pct = fw_fetch_data_pct();
  }
  df_unlock(l);
}

bool data_fetch_read(uint32_t offset, uint8_t *buf, size_t n)
{
  const uint8_t *slot = fw_slot_mapped();
  int32_t l = df_lock();
  bool ok = s.state == DATA_FETCH_READY && slot != NULL && offset <= s.size && n <= s.size - offset;
  uint32_t gen = s_ready_gen;
  df_unlock(l);
  if (!ok) {
    return false;
  }
  // No lease: a writer that begins meanwhile moves the generation before it
  // writes anything, so the same generation after the copy means the copy is
  // the file's.
  if (fw_slot_generation() != gen) {
    ok = false;
  } else {
    memcpy(buf, slot + offset, n);
    ok = fw_slot_generation() == gen;
  }
  if (!ok) {
    l = df_lock();
    if (s.state == DATA_FETCH_READY && s_ready_gen == gen) {
      fail_locked("the slot was taken: fetch it again");
    }
    df_unlock(l);
  }
  return ok;
}

// AppMain: stops a data fetch no longer asked for. One begun for the request
// now current (a start() queued behind the release()) is left to run.
static void abort_fetch(void *arg)
{
  (void)arg;
  int32_t l = df_lock();
  bool stale = s_fetch_of != s_asked;
  df_unlock(l);
  if (stale && fw_fetch_active() && fw_fetch_target() == FW_IMAGE_DATA) {
    fw_fetch_abort();
  }
}

void data_fetch_release(void)
{
  int32_t l = df_lock();
  bool fetching = s.state == DATA_FETCH_FETCHING;
  memset(&s, 0, sizeof s);
  s_asked++;
  df_unlock(l);
  if (fetching && !post_event_handler(abort_fetch, NULL)) {
    post_event_handler_delayed(abort_fetch, NULL, 10);
  }
}
