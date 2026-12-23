// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The MG24's end of the coprocessor link (link_server.h).

#include "link_server.h"

#include <string.h>
#include "app.h"
#include "antenna.h"
#include "app_log.h"
#include "device_config.h"
#include "btl_interface.h"
#include "em_device.h"
#include "reset.h"
#include "sl_memory_manager.h"
#include "svc_ble.h"
#include "svc_net.h"
#include "svc_port.h"
#include "uart_hal.h"
#include "uart_rpc.h"

// FG_UART: USART0 TX PC06 / RX PC07, no flow control.
#define LINK_UART_NAME "FG_UART"

// How long a reboot waits after its reply, so the reply leaves the UART.
#define REBOOT_DELAY_MS 50

static coproc_link_t s_link;

QCBOREncodeContext *link_reply_begin(int64_t id, int64_t status)
{
  QCBOREncodeContext *e = coproc_link_begin(&s_link, COPROC_LINK_REPLY);
  QCBOREncode_AddInt64(e, id);
  QCBOREncode_AddInt64(e, status);
  return e;
}

void link_reply(int64_t id, int64_t status)
{
  (void)link_reply_begin(id, status);
  link_send();
}

QCBOREncodeContext *link_event_begin(const char *name)
{
  return coproc_link_begin(&s_link, name);
}

void link_send(void)
{
  if (coproc_link_send(&s_link) != 0) {
    app_log_level(APP_LOG_LEVEL_ERROR, "Coprocessor link: message too large, not sent\n");
  }
}

static void add_identity(QCBOREncodeContext *e)
{
  uint8_t eui64[8];
  svc_net_get_eui64(eui64);
  QCBOREncode_AddFloat(e, FW_COPROC_VERSION);
  QCBOREncode_AddBytes(e, (UsefulBufC){ eui64, sizeof eui64 });
}

// ----------------------------------------------------------------------- ctl

static void do_reboot(void *arg)
{
  (void)arg;
  reset_reboot("Coprocessor link: reboot");
}

static void do_bootloader(void *arg)
{
  (void)arg;
  (void)reset_mark_software("Coprocessor link: bootloader");
  bootloader_rebootAndInstall();
}

static bool ctl_handle(const char *cmd, QCBORDecodeContext *args)
{
  if (strcmp(cmd, COPROC_LINK_ANTENNA) == 0) {
    coproc_link_args_enter(args);
    int64_t id = coproc_link_get_int(args);
    int64_t port = coproc_link_get_int(args);
    if (coproc_link_args_exit(args)) {
      if (port == 0 || port == 1) {
        antenna_select((uint8_t)port);
        app_log_info("Antenna: port %d\n", (int)port);
        link_reply(id, COPROC_LINK_OK);
      } else {
        link_reply(id, COPROC_LINK_E_ARGS);
      }
    }
    return true;
  }
  bool hello = strcmp(cmd, COPROC_LINK_HELLO) == 0;
  bool ping = strcmp(cmd, COPROC_LINK_PING) == 0;
  bool reboot = strcmp(cmd, COPROC_LINK_REBOOT) == 0;
  bool bootloader = strcmp(cmd, COPROC_LINK_BOOTLOADER) == 0;
  if (!hello && !ping && !reboot && !bootloader) {
    return false;
  }
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  if (!coproc_link_args_exit(args)) {
    return true;   // no id to answer
  }
  if (hello) {
    // A new session: the FG25 replays what it wants.
    svc_net_reset_client();
    svc_ble_reset_client();
    svc_port_reset_client();
    app_log_info("Coprocessor link: hello\n");
    QCBOREncodeContext *e = link_reply_begin(id, COPROC_LINK_OK);
    add_identity(e);
    QCBOREncode_AddUInt64(e, get_system_time_ms() / 1000U);
    QCBOREncode_AddUInt64(e, reset_cause());
    link_send();
  } else if (ping) {
    sl_memory_heap_info_t heap = { 0 };
    (void)sl_memory_get_heap_info(&heap);
    QCBOREncodeContext *e = link_reply_begin(id, COPROC_LINK_OK);
    QCBOREncode_AddUInt64(e, get_system_time_ms() / 1000U);
    QCBOREncode_AddUInt64(e, heap.total_size);
    QCBOREncode_AddUInt64(e, heap.used_size);
    QCBOREncode_AddUInt64(e, sl_memory_get_heap_high_watermark());
    QCBOREncode_AddUInt64(e, antenna_port());
    QCBOREncode_AddUInt64(e, get_event_loop_stats()->t_ev_max_us);
    QCBOREncode_AddUInt64(e, get_event_loop_stats()->t_poll_max_us);
    clear_event_loop_stats();
    link_send();
  } else {
    link_reply(id, COPROC_LINK_OK);
    static app_sure_t s_post;
    post_event_sure_delayed(&s_post, reboot ? do_reboot : do_bootloader, NULL, REBOOT_DELAY_MS);
  }
  return true;
}

// ------------------------------------------------------------------ dispatch

// Every request's arguments are consumed, or the frame fails to finish.
static void link_rx(const char *command, QCBORDecodeContext *args)
{
  if (ctl_handle(command, args) || svc_net_handle(command, args) || svc_ble_handle(command, args)
      || svc_port_handle(command, args)) {
    return;
  }
  app_log_level(APP_LOG_LEVEL_WARNING, "Coprocessor link: unknown request '%s'\n", command);
  coproc_link_args_enter(args);
  int64_t id = coproc_link_get_int(args);
  if (coproc_link_args_exit(args)) {
    link_reply(id, COPROC_LINK_E_UNKNOWN);
  }
}

void link_server_poll(void)
{
  // uart_hal reads only between frames (runtime/efr32/uart_hal.c).
  uart_rpc_rx_poll(s_link.rpc);
  svc_port_poll();
}

void link_server_init(void)
{
  uart_hal_handle_t uart = uart_hal_init(LINK_UART_NAME, COPROC_LINK_BAUD);
  coproc_link_init(&s_link, uart_rpc_init(uart, link_rx));
  // An FG25 that is already running learns of the reset from this.
  QCBOREncodeContext *e = link_event_begin(COPROC_LINK_BOOT);
  add_identity(e);
  QCBOREncode_AddUInt64(e, reset_cause());
  link_send();
}
