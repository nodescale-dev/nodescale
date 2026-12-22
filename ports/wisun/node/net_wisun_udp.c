// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* net_port UDP over the Wi-SUN stack's socket API.
 *
 * The stack reports "data available" on its event-manager task, one
 * indication per socket event. That task only ever posts the socket id — by
 * value — into the application task, which then drains the socket without
 * blocking and hands each datagram to the endpoint's callback. The indication
 * itself belongs to the stack and is gone once the event callback returns, so
 * nothing from it may be read later.
 */

#include "net_port.h"
#include "net_wisun_udp.h"
#include <stdint.h>
#include <string.h>
#include "socket/socket.h"
#include "sl_wisun_event_mgr.h"
#include "core_port.h"
#include "app_log.h"
#include "log_ring.h"

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------

// Advertisement listener, CoAP server, the transient send endpoint
// registration opens, and the multicast firmware receiver while enrolled,
// plus headroom for one more user. The headroom matters: a full pool fails
// registration's transient open, and a node that cannot register is one the
// gateway never polls.
#define NET_WISUN_MAX_UDP      5

// Largest datagram received in one piece: the IPv6 minimum MTU. Everything the
// gateway sends is far smaller; a larger datagram is truncated and the
// truncated bytes fail to parse.
#define NET_WISUN_RX_BUF_SIZE  1280

struct net_udp {
  bool in_use;
  int32_t socket_id;
  uint16_t port;
  uint8_t hop_limit;
  net_udp_rx_cb_t rx_cb;
  void *ctx;
};

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------
static struct net_udp s_udp[NET_WISUN_MAX_UDP];
static uint8_t s_rx_buf[NET_WISUN_RX_BUF_SIZE];
static bool s_data_cb_registered = false;

// -----------------------------------------------------------------------------
//                          Static Function Definitions
// -----------------------------------------------------------------------------

// Create the endpoint's socket, apply its hop limit and hop-limit reception,
// and bind it when it has a port. On failure the socket is closed and left
// SOCKET_INVALID_ID. Returns 0 on success.
static int open_socket(struct net_udp *udp)
{
  int32_t result;

  // Non-blocking so the application task can drain a socket until empty
  // without ever waiting on the radio.
  udp->socket_id = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
  if (udp->socket_id == SOCKET_INVALID_ID) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Failed to create UDP socket (port %u)\n", udp->port);
    return -1;
  }

  if (udp->hop_limit != 0) {
    int32_t hop_limit = udp->hop_limit;
    result = setsockopt(udp->socket_id, IPPROTO_IPV6, IPV6_UNICAST_HOPS,
                        &hop_limit, sizeof(hop_limit));
    if (result != 0) {
      core_log(APP_LOG_LEVEL_WARNING, "Failed to set UDP unicast hop limit\n");
    }
    result = setsockopt(udp->socket_id, IPPROTO_IPV6, IPV6_MULTICAST_HOPS,
                        &hop_limit, sizeof(hop_limit));
    if (result != 0) {
      core_log(APP_LOG_LEVEL_WARNING, "Failed to set UDP multicast hop limit\n");
    }
  }

  if (udp->port == 0) {
    return 0;  // send-only: the stack picks an ephemeral port on first send
  }

  // Report the hop limit of received datagrams, a mesh-routing health signal.
  int enable = 1;
  result = setsockopt(udp->socket_id, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &enable, sizeof(enable));
  if (result != 0) {
    core_log(APP_LOG_LEVEL_WARNING, "Failed to enable hop limit reception\n");
  }

  sockaddr_in6_t local_addr = { 0 };
  local_addr.sin6_family = AF_INET6;
  local_addr.sin6_addr = in6addr_any;
  local_addr.sin6_port = htons(udp->port);
  result = bind(udp->socket_id, (const struct sockaddr *)&local_addr, sizeof(local_addr));
  if (result != 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: Failed to bind UDP socket to port %u (result: %ld)\n",
                  udp->port, (long)result);
    close(udp->socket_id);
    udp->socket_id = SOCKET_INVALID_ID;
    return -1;
  }

  return 0;
}

// Application task: drain one socket, delivering each datagram.
static void drain_socket(void *arg)
{
  int32_t socket_id = (int32_t)(intptr_t)arg;
  struct net_udp *udp = NULL;

  for (size_t i = 0; i < NET_WISUN_MAX_UDP; i++) {
    if (s_udp[i].in_use && s_udp[i].socket_id == socket_id) {
      udp = &s_udp[i];
      break;
    }
  }
  if (udp == NULL || udp->rx_cb == NULL) {
    return;  // not ours (the TFTP client polls its own), or since closed
  }

  for (;;) {
    sockaddr_in6_t src = { 0 };
    uint8_t control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { .iov_base = s_rx_buf, .iov_len = sizeof(s_rx_buf) };
    struct msghdr msg = {
      .msg_name = &src,
      .msg_namelen = sizeof(src),
      .msg_iov = &iov,
      .msg_iovlen = 1,
      .msg_control = control,
      .msg_controllen = sizeof(control),
      .msg_flags = 0,
    };

    ssize_t received = recvmsg(udp->socket_id, &msg, 0);
    if (received <= 0) {
      return;  // drained (a non-blocking socket reports empty as -1)
    }

    int hop_limit = -1;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level == IPPROTO_IPV6 && cmsg->cmsg_type == IPV6_HOPLIMIT) {
        hop_limit = *(int *)CMSG_DATA(cmsg);
        break;
      }
    }

    net_addr_t src_addr;
    memcpy(src_addr.bytes, &src.sin6_addr, sizeof(src_addr.bytes));
    udp->rx_cb(udp, &src_addr, ntohs(src.sin6_port), s_rx_buf, (size_t)received, hop_limit, udp->ctx);

    if (!udp->in_use) {
      return;  // the callback closed this endpoint
    }
  }
}

// Wi-SUN event-manager task: hand the socket id to the application task.
static void data_available_cb(sl_wisun_evt_t *evt)
{
  int32_t socket_id = evt->evt.socket_data_available.socket_id;
  net_wisun_post(drain_socket, (void *)(intptr_t)socket_id);
}

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

net_udp_t net_wisun_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx)
{
  struct net_udp *udp = NULL;
  for (size_t i = 0; i < NET_WISUN_MAX_UDP; i++) {
    if (!s_udp[i].in_use) {
      udp = &s_udp[i];
      break;
    }
  }
  if (udp == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: No free UDP endpoint (port %u)\n", port);
    return NULL;
  }

  // One registration serves every socket: the callback is keyed to the event
  // id, and drain_socket matches the socket id against the table.
  if (rx_cb != NULL && !s_data_cb_registered) {
    int32_t result = app_wisun_em_custom_callback_register(SL_WISUN_MSG_SOCKET_DATA_AVAILABLE_IND_ID,
                                                           data_available_cb);
    if (result != 0) {
      core_log(APP_LOG_LEVEL_ERROR, "ERROR: Failed to register socket data callback (result: %ld)\n",
                    (long)result);
      return NULL;
    }
    s_data_cb_registered = true;
  }

  *udp = (struct net_udp){
    .in_use = true,
    .socket_id = SOCKET_INVALID_ID,
    .port = port,
    .hop_limit = hop_limit,
    .rx_cb = rx_cb,
    .ctx = ctx,
  };
  if (open_socket(udp) != 0) {
    udp->in_use = false;
    return NULL;
  }
  return udp;
}

int net_wisun_udp_reopen(net_udp_t udp)
{
  if (udp == NULL || !udp->in_use) {
    return -1;
  }
  if (udp->socket_id != SOCKET_INVALID_ID) {
    close(udp->socket_id);
    udp->socket_id = SOCKET_INVALID_ID;
  }
  return open_socket(udp);
}

void net_wisun_udp_close(net_udp_t udp)
{
  if (udp == NULL || !udp->in_use) {
    return;
  }
  if (udp->socket_id != SOCKET_INVALID_ID) {
    close(udp->socket_id);
  }
  udp->in_use = false;
  udp->socket_id = SOCKET_INVALID_ID;
}

int net_wisun_udp_sendto(net_udp_t udp, const net_addr_t *dst, uint16_t dst_port,
                   const uint8_t *data, size_t len)
{
  if (udp == NULL || udp->socket_id == SOCKET_INVALID_ID || dst == NULL || data == NULL || len == 0) {
    return -1;
  }

  sockaddr_in6_t remote = { 0 };
  remote.sin6_family = AF_INET6;
  memcpy(&remote.sin6_addr, dst->bytes, sizeof(dst->bytes));
  remote.sin6_port = htons(dst_port);

  ssize_t result = sendto(udp->socket_id, data, len, 0,
                          (const struct sockaddr *)&remote, sizeof(remote));
  if (result < 0) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: UDP send failed (result: %ld)\n", (long)result);
    return -1;
  }
  if ((size_t)result != len) {
    core_log(APP_LOG_LEVEL_WARNING, "WARNING: Partial send - sent %ld of %zu bytes\n",
                  (long)result, len);
    return -1;
  }
  return 0;
}
