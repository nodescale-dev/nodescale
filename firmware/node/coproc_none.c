// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* A board with one chip and no coprocessor (nodescale_core's ONECHIP).
 *
 * The node core reaches a coprocessor through three interfaces: the link
 * client (coproc_link_client.h), the coprocessor's firmware update
 * (coproc_dfu.h) and BLE, which the coprocessor's radio runs (ble_core.h).
 * Here each answers as a link that is never up does: no request is sent, no
 * update starts, and BLE is unavailable. Every caller already handles a link
 * that is down, since a coprocessor can be down on a two-chip board too, so
 * the core needs no other change for a board without one. Thread on such a
 * board runs on the chip itself (ports/thread/node/net_thread_ot.c). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ble_core.h"
#include "coproc_dfu.h"
#include "coproc_link_client.h"

// ------------------------------------------------------------ the link

bool coproc_link_client_up(void)
{
  return false;
}

int coproc_link_client_send(void)
{
  return -1;
}

QCBOREncodeContext *coproc_link_client_request(const char *name, coproc_link_reply_cb_t cb, void *ctx,
                                               uint32_t timeout_ms)
{
  (void)name;
  (void)cb;
  (void)ctx;
  (void)timeout_ms;
  return NULL;
}

QCBOREncodeContext *coproc_link_client_message(const char *name)
{
  (void)name;
  return NULL;
}

void coproc_link_client_clear_loop_max(void)
{
}

// A link that never comes up sends no event and starts no session, so a
// handler is never called.
void coproc_link_client_on_event(const char *name, coproc_link_event_cb_t cb)
{
  (void)name;
  (void)cb;
}

void coproc_link_client_on_session(coproc_link_session_cb_t cb)
{
  (void)cb;
}

const coproc_link_peer_t *coproc_link_client_peer(void)
{
  static const coproc_link_peer_t s_none;
  return &s_none;
}

void coproc_link_get_text(QCBORDecodeContext *d, char *out, size_t out_size)
{
  (void)d;
  if (out_size > 0) {
    out[0] = '\0';
  }
}

int64_t coproc_link_get_int(QCBORDecodeContext *d)
{
  (void)d;
  return 0;
}

bool coproc_link_get_bool(QCBORDecodeContext *d)
{
  (void)d;
  return false;
}

UsefulBufC coproc_link_get_bytes(QCBORDecodeContext *d)
{
  (void)d;
  return (UsefulBufC){ NULL, 0 };
}

void coproc_link_args_enter(QCBORDecodeContext *d)
{
  (void)d;
}

// ------------------------------------------------ the coprocessor's update

bool coproc_dfu_start(coproc_dfu_done_fn done)
{
  (void)done;
  return false;
}

bool coproc_dfu_active(void)
{
  return false;
}

const char *coproc_dfu_result_name(coproc_dfu_result_t result)
{
  (void)result;
  return "none";
}

void coproc_dfu_get_status(coproc_dfu_status_t *out)
{
  memset(out, 0, sizeof *out);
}

// --------------------------------------------------------------------- BLE

int ble_core_set_adv(const ble_adv_cfg_t *cfg)
{
  (void)cfg;
  return -1;
}

int ble_core_set_scan(const ble_scan_cfg_t *cfg)
{
  (void)cfg;
  return -1;
}

int ble_core_set_listen(const ble_listen_cfg_t *cfg)
{
  (void)cfg;
  return -1;
}

size_t ble_core_take_window(ble_beacon_t *out, size_t max, bool *had)
{
  (void)out;
  (void)max;
  if (had != NULL) {
    *had = false;
  }
  return 0;
}

size_t ble_core_take_svc_window(ble_svc_report_t *out, size_t max, bool *had)
{
  (void)out;
  (void)max;
  if (had != NULL) {
    *had = false;
  }
  return 0;
}

void ble_core_release(void)
{
}

bool ble_core_listening(void)
{
  return false;
}

void ble_core_get_stats(ble_core_stats_t *out)
{
  memset(out, 0, sizeof *out);
}
