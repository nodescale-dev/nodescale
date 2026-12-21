// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* coproc_link — the link between the main SoC and the coprocessor
 * (TheoryOfOps.md 7.2).
 *
 * The frames are core/uart_rpc's: COBS with a CRC16, each carrying one CBOR
 * message ["<name>", [args...]], at COPROC_LINK_BAUD with no flow control. This
 * header is the protocol both ends compile: the message names, the argument
 * order of each, the status codes and the limits. The main SoC is the client
 * (core/coproc_link/coproc_link_client.c), the coprocessor the server (on the
 * reference port, wp2_mg24_app/link_server.c).
 *
 * Requests (main SoC to coprocessor) whose name is listed with an id
 * carry a request id as their first argument, and the coprocessor answers
 * each with exactly one reply,
 * COPROC_LINK_REPLY [id, status, results...], status 0 on success or a negative
 * COPROC_LINK_E_*. `udp_send` carries no id and gets no reply. Events
 * (coprocessor to main SoC) carry no id.
 *
 * Byte strings are CBOR byte strings: an IPv6 address is 16 bytes, an EUI-64
 * or extended address 8, a BLE address 6, an AltBeacon ID 20. An absent
 * optional byte string is an empty one.
 *
 *  ctl
 *   hello      [id]                     -> [id, 0, version, eui64, uptime_s, reset_cause]
 *              The main SoC starts every session with it, at its own boot
 *              and after a coprocessor boot event. The coprocessor
 *              closes every UDP endpoint and stops BLE scanning, listening and
 *              advertising (the main SoC replays the scan and advertisement it
 *              wants; the application sends a listen again), and leaves
 *              Thread as it is: a main SoC reboot costs no rejoin. version is
 *              the coprocessor's firmware version, a float stepping by 0.1
 *              (node.fwCoprocCur), eui64 its EUI-64 (its link MAC on Thread),
 *              reset_cause its reset cause register at boot (EMU_RSTCAUSE on
 *              the reference port).
 *   ping       [id]                     -> [id, 0, uptime_s, heap_size, heap_used,
 *                                           heap_peak, antenna, loop_max_us,
 *                                           poll_max_us]
 *              The main SoC's keepalive: an uptime that went backwards is a
 *              coprocessor reset whose boot event was lost. The heap
 *              figures are the coprocessor's general-purpose heap in
 *              bytes, peak its high watermark
 *              since boot; antenna the switch port in use; loop_max_us and
 *              poll_max_us AppMain's longest handler and longest loop poll
 *              (the link's reads and writes) since the previous ping, which
 *              the coprocessor clears with each reply.
 *   antenna    [id, port]               -> [id, 0]
 *              Select the 2.4 GHz antenna: port 0 the board's default, 1 the
 *              switch's other throw. The coprocessor boots on port 0; the
 *              main SoC replays its choice each session.
 *   reboot     [id]                     -> [id, 0], then a reset
 *   bootloader [id]                     -> [id, 0], then the serial bootloader
 *   boot       event [version, eui64, reset_cause]: the coprocessor has
 *              started
 *
 *  net (OpenThread, a full Thread device)
 *   ot_start   [id, name, dataset]      -> [id, 0]
 *              Join the network: with dataset (active dataset TLVs) exactly
 *              that one. Without, the network a commissioner admitted this
 *              coprocessor to before, which it keeps; else as a Thread joiner
 *              with its own joining code (`pskd` on its CLI, below): a commissioner on the
 *              network that was given this node's EUI-64 and that code sends
 *              the network's credentials, encrypted to this node alone. A
 *              joiner attempt that finds no such commissioner is tried again
 *              every COPROC_LINK_JOINER_RETRY_MS (with no name); a build that
 *              joins by name instead looks between attempts for the network named name,
 *              found by MLE discovery on COPROC_LINK_THREAD_CHANNELS first and
 *              then the rest of the band, with COPROC_LINK_THREAD_DEFAULT_KEY
 *              ("Thread credentials" in firmware/docs/TheoryOfOps.md
 *              section 12). A network formed with another key can be joined
 *              only with a dataset carrying it, or as a joiner.
 *              Progress arrives as link events. Starting with what is already
 *              running is a no-op.
 *   ot_stop    [id]                     -> [id, 0]
 *   ot_cli     [id, line]               -> [id, 0, text, truncated]
 *              One line to OpenThread's CLI; text is its output up to and
 *              including "Done" or "Error ...", or what came before
 *              COPROC_LINK_OT_CLI_TIMEOUT_MS. One at a time: COPROC_LINK_E_BUSY.
 *              Beside OpenThread's own commands the CLI has two of the
 *              coprocessor's: `pskd` prints its joining code
 *              (core/thread_pskd.h), made from its random number generator the
 *              first time and kept, and `pskd new` makes a new one; `forget`
 *              leaves the network and forgets the one a commissioner admitted
 *              it to, and starts again as the last ot_start asked: at once
 *              on Thread (with the dataset given, else as a joiner), else at
 *              the next ot_start. The code is a secret: the
 *              coprocessor never logs it.
 *   state      [id, gateway]            -> [id, 0, link, role, rloc16, ext_addr,
 *                                           up_rloc16, up_ext_addr, path_cost,
 *                                           up_rssi, up_margin, br_rloc16,
 *                                           rx_dropped, tx_failed]
 *              Where the node sits (the thrdnet set). gateway is the gateway's
 *              address (16 bytes) for finding the border router, or empty.
 *   udp_open   [id, handle, port, hop_limit] -> [id, 0]
 *              The main SoC chooses the handle (0 to COPROC_LINK_MAX_UDP - 1), so
 *              it can send on it at once: requests are handled in order.
 *              Opening a handle that is open reopens it.
 *   udp_reopen [id, handle]             -> [id, 0]
 *   udp_close  [id, handle]             -> [id, 0]
 *   udp_send   [handle, dst, port, data]  no reply; a failure is counted (tx_failed)
 *   tx_power   [id, dbm]                -> [id, 0, radio_dbm]
 *              Thread's transmit power, dBm, from now on (node.txPwrCoproc):
 *              the coprocessor holds it to COPROC_LINK_TX_POWER_LEAST up to
 *              its build's default, the radio holds that to what its part
 *              delivers, and radio_dbm is
 *              what it runs after that (a coprocessor that cannot read it back
 *              replies [id, 0], and the main SoC reads that as applied). The
 *              coprocessor boots on its build's default; the main SoC sends
 *              its setting each session and whenever it changes.
 *   link       event [state, rejoined]: net_link_state_t, as net_port.h
 *   udp_rx     event [handle, src, port, hop_limit, data]
 *
 *  ble (AltBeacons and service data, non-connectable; 7.3)
 *   ble_scan   [id, enable, window_ms, mfg_id, id_prefix, duty_pct] -> [id, 0]
 *              window_ms is the coalescing window; mfg_id -1 for any
 *              manufacturer; id_prefix up to 20 bytes the beacon ID must start
 *              with (empty: any); duty_pct the share of the radio's time spent
 *              scanning (1 to 100), which a Thread router gives up.
 *              When the scanner does not start again for it, a listen is
 *              dropped (as ble_listen's E_STATE drops it) and the reply is
 *              still OK.
 *   ble_listen [id, [uuid, ...], window_ms, duty_pct] -> [id, 0]
 *              Report service data (AD type 0x16: a 16-bit service UUID,
 *              then the service's bytes) whose UUID is one of up to
 *              COPROC_LINK_MAX_LISTEN_UUIDS; an empty array stops, and its
 *              window_ms and duty_pct are not read. window_ms and duty_pct as
 *              ble_scan's. Independent of ble_scan: the radio scans while
 *              either is on, at the larger duty, and each keeps its own
 *              window. The coprocessor reads no format: it matches the UUID
 *              and passes the bytes. OK to a listen means the radio scans for
 *              it; when the scanner does not start (the BLE stack has not
 *              booted, or refuses), the reply is COPROC_LINK_E_STATE and no
 *              listen is kept.
 *   ble_adv    [id, beacon_id, ref_rssi, mfg_rsvd, mfg_id, interval_ms, tx_dbm] -> [id, 0]
 *   ble_adv_stop [id]                   -> [id, 0]
 *   ble_state  [id]                     -> [id, 0, scanning, advertising, windows,
 *                                           reports, matched, overflow,
 *                                           listening, svc_windows, svc_matched,
 *                                           svc_overflow]
 *              scanning is the radio's, for either; listening is true while
 *              the scanner runs a listen, so a listen a failed scanner start
 *              dropped reads false. The main SoC asks every two seconds while
 *              a listen is wanted or runs, and reports listening to the
 *              application (ble_core.h). The svc_ fields count
 *              listen's windows, matches and overflow as the three before
 *              them count the scan's. A coprocessor that predates ble_listen
 *              sends only the first six: a reader takes the rest as absent,
 *              and listening as false.
 *   beacons    event [overflow, [[beacon_id, count, rssi_last, rssi_max,
 *                                 ref_rssi, mfg_rsvd, mfg_id, addr], ...]]
 *              One per scan window with anything heard, coalesced per beacon
 *              ID; overflow counts the IDs past COPROC_LINK_MAX_BEACONS.
 *   svcdata    event [overflow, [[addr, uuid, count, rssi_last, rssi_max, data], ...]]
 *              One per listen window with anything heard, coalesced per
 *              advertiser address and UUID: data is the bytes after the UUID
 *              in the last report heard (up to COPROC_LINK_SVC_DATA_MAX);
 *              overflow counts the pairs past COPROC_LINK_MAX_SVC_REPORTS.
 *
 *  port (the header UART: the coprocessor's UART on the board's
 *  expansion header, with RTS and CTS)
 *   port_open  [id, baud]               -> [id, 0]
 *              Carry frames on the header UART at baud (COPROC_LINK_PORT_BAUD_MIN to _MAX).
 *              The coprocessor relays each payload as one core/uart_rpc
 *              frame (COBS with a CRC16) and never decodes it, so what the
 *              board on the header speaks grows with no coprocessor
 *              release. Opening an open port
 *              changes its rate. hello closes it.
 *   port_close [id]                     -> [id, 0]
 *   port_send  [data]                   no reply; dropped, and counted, when
 *              the port is closed or CTS holds the coprocessor off
 *   port_state [id]                     -> [id, 0, open, baud, rx_frames,
 *                                           tx_frames, tx_failed, rx_errors]
 *              rx_errors counts frames that failed their CRC or overflowed.
 *   port_rx    event [data]: one frame's payload, its CRC checked
 */

#ifndef COPROC_LINK_H
#define COPROC_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "qcbor/qcbor_decode.h"
#include "qcbor/qcbor_spiffy_decode.h"
#include "qcbor/qcbor_encode.h"
#include "uart_rpc/uart_rpc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Each chip's UART config sets the rate too (on the reference port,
 * sl_iostream_usart_FG_UART_config.h on the coprocessor and
 * sl_iostream_eusart_XG_UART_config.h on the main SoC); keep the three
 * equal. 921600 sends a 1 KB frame in 11 ms, inside the event loop's 50 ms. */
#define COPROC_LINK_BAUD  921600

/* COPROC_LINK_MAX_PAYLOAD, the largest CBOR message, and COPROC_LINK_MAX_DATAGRAM. */
#include "coproc_link_sizes.h"

/* Status codes in a reply. */
#define COPROC_LINK_OK            0
#define COPROC_LINK_E_ARGS      (-1)   /* malformed or out-of-range arguments */
#define COPROC_LINK_E_NO_SPACE  (-2)   /* no free endpoint, buffer or slot */
#define COPROC_LINK_E_STATE     (-3)   /* not possible now (Thread not started, ...) */
#define COPROC_LINK_E_BUSY      (-4)   /* one already in progress */
#define COPROC_LINK_E_STACK     (-5)   /* the stack refused it */
#define COPROC_LINK_E_UNKNOWN   (-6)   /* no such request */
#define COPROC_LINK_E_TIMEOUT   (-7)   /* the client's own: no reply in time */

#define COPROC_LINK_REPLY  "re"

/* ctl */
#define COPROC_LINK_HELLO       "hello"
#define COPROC_LINK_PING        "ping"
#define COPROC_LINK_REBOOT      "reboot"
#define COPROC_LINK_BOOTLOADER  "bootloader"
#define COPROC_LINK_ANTENNA     "antenna"
#define COPROC_LINK_BOOT        "boot"
/* net */
#define COPROC_LINK_OT_START    "ot_start"
#define COPROC_LINK_OT_STOP     "ot_stop"
#define COPROC_LINK_OT_CLI      "ot_cli"
#define COPROC_LINK_STATE       "state"
#define COPROC_LINK_UDP_OPEN    "udp_open"
#define COPROC_LINK_UDP_REOPEN  "udp_reopen"
#define COPROC_LINK_UDP_CLOSE   "udp_close"
#define COPROC_LINK_UDP_SEND    "udp_send"
#define COPROC_LINK_TX_POWER    "tx_power"
/** The least power tx_power takes, dBm: the node's NODE_TX_POWER_LEAST. */
#define COPROC_LINK_TX_POWER_LEAST (-20)
/** The coprocessor's default power, dBm, and the most tx_power takes: its
 *  build's OPENTHREAD_CONFIG_DEFAULT_TRANSMIT_POWER and the node's
 *  NODE_TX_POWER_COPROC_DEFAULT, each image checking its own at build. */
#define COPROC_LINK_TX_POWER_DEFAULT 10
#define COPROC_LINK_LINK        "link"
#define COPROC_LINK_UDP_RX      "udp_rx"
/* ble */
#define COPROC_LINK_BLE_SCAN      "ble_scan"
#define COPROC_LINK_BLE_ADV       "ble_adv"
#define COPROC_LINK_BLE_ADV_STOP  "ble_adv_stop"
#define COPROC_LINK_BLE_STATE     "ble_state"
#define COPROC_LINK_BLE_LISTEN    "ble_listen"
#define COPROC_LINK_BEACONS       "beacons"
#define COPROC_LINK_SVCDATA       "svcdata"
/* port */
#define COPROC_LINK_PORT_OPEN     "port_open"
#define COPROC_LINK_PORT_CLOSE    "port_close"
#define COPROC_LINK_PORT_SEND     "port_send"
#define COPROC_LINK_PORT_STATE    "port_state"
#define COPROC_LINK_PORT_RX       "port_rx"

/* Limits both ends hold to. */
#define COPROC_LINK_THREAD_NAME_MAX     16   /* OT_NETWORK_NAME_MAX_SIZE */
#define COPROC_LINK_DATASET_MAX        254   /* OT_OPERATIONAL_DATASET_MAX_LENGTH */
#define COPROC_LINK_JOINER_RETRY_MS  30000   /* between joiner attempts that found no commissioner */
#define COPROC_LINK_OT_CLI_LINE_MAX    200   /* one CLI line in, without its NUL */
#define COPROC_LINK_OT_CLI_OUT_MAX    1200   /* CLI output in one reply */
#define COPROC_LINK_OT_CLI_TIMEOUT_MS 10000
#define COPROC_LINK_MAX_UDP              6   /* endpoints open at once */
#define COPROC_LINK_BEACON_ID_LEN       20
#define COPROC_LINK_MAX_BEACONS         24   /* beacon IDs in one window's event */
#define COPROC_LINK_MAX_LISTEN_UUIDS    4   /* service UUIDs one ble_listen matches */
#define COPROC_LINK_MAX_SVC_REPORTS    16   /* address and UUID pairs in one svcdata event */
#define COPROC_LINK_SVC_DATA_MAX       27   /* a legacy advertisement's 31 bytes, less the AD's
                                               length, type and UUID */
#define COPROC_LINK_BLE_WINDOW_MIN_MS  100
#define COPROC_LINK_BLE_WINDOW_MAX_MS 60000
#define COPROC_LINK_PORT_MAX          1024   /* one header frame's payload */
#define COPROC_LINK_PORT_BAUD_MIN     9600
#define COPROC_LINK_PORT_BAUD_MAX   921600

/* A full svcdata event fits one message: each report is at most 1 (array)
 * + 7 (address) + 3 (UUID) + 3 (count) + 2 + 2 (RSSIs) + 2 + 27 (data) = 47
 * bytes of CBOR, and the envelope and overflow take under 32. */
#if COPROC_LINK_MAX_SVC_REPORTS * (20 + COPROC_LINK_SVC_DATA_MAX) + 32 > COPROC_LINK_MAX_PAYLOAD
#error "a full svcdata event does not fit COPROC_LINK_MAX_PAYLOAD"
#endif

/* The channels a Thread gateway forms on (deploy/openthread/entrypoint.sh),
 * which a node's discovery scan tries first ("Thread credentials" in
 * firmware/docs/TheoryOfOps.md section 12). */
#define COPROC_LINK_THREAD_CHANNELS  ((1UL << 15) | (1UL << 20) | (1UL << 25))
#define COPROC_LINK_THREAD_ALL_CHANNELS  0x07FFF800UL   /* 11 to 26 */

/* The default Thread network key ("Thread credentials" in
 * firmware/docs/TheoryOfOps.md section 12): a gateway with no key
 * configured forms with it (OT_DEV_NETWORK_KEY in
 * deploy/openthread/entrypoint.sh), so a node that finds that network by name
 * can join it. It is a public, insecure
 * development default: anyone can join a network formed with it. An owner
 * sets a key of their own on the gateway (OT_NETWORK_KEY) and gives it to the
 * nodes in an ot_start dataset. This one is the framework's; a downstream
 * build that wants a different default names it in NODESCALE_THREAD_DEFAULT_KEY
 * at configure, and cmake/thread_key.cmake defines it here instead. */
#if defined(COPROC_LINK_THREAD_KEY_FROM_BUILD)
#include "coproc_link_thread_key.h"
#else
#define COPROC_LINK_THREAD_DEFAULT_KEY \
  { 0x6b, 0xa0, 0x78, 0x5e, 0xfb, 0xf6, 0xc9, 0xa9, 0x15, 0x6e, 0x2d, 0x15, 0x3b, 0xa2, 0xfa, 0xab }
#endif
/* fdde:ad00:beef:0::/64, the gateway's OT_MESH_LOCAL_PREFIX default. */
#define COPROC_LINK_THREAD_MESH_LOCAL_PREFIX  { 0xfd, 0xde, 0xad, 0x00, 0xbe, 0xef, 0x00, 0x00 }

/* ------------------------------------------------------------------ encoding
 *
 * One outgoing message at a time per link, built in place:
 *
 *   QCBOREncodeContext *e = coproc_link_begin(link, COPROC_LINK_REPLY);
 *   QCBOREncode_AddInt64(e, id);
 *   ...
 *   coproc_link_send(link);
 *
 * The encoder writes into the link's own buffer, so a message is finished
 * and sent before the next begins. Both ends call these from one task only.
 */

typedef struct {
  uart_rpc_context_t *rpc;
  QCBOREncodeContext enc;
  uint8_t buf[COPROC_LINK_MAX_PAYLOAD + 2];   /* + uart_send_packet's CRC */
  uint32_t tx_errors;                     /* messages that did not encode */
} coproc_link_t;

/** Wrap @p rpc for sending. @p rpc's handler receives what arrives. */
void coproc_link_init(coproc_link_t *link, uart_rpc_context_t *rpc);

/** Start a message: the envelope and its name, with the args array open. */
QCBOREncodeContext *coproc_link_begin(coproc_link_t *link, const char *name);

/** Close the args array and the envelope and send the frame.
 *  @return 0, or -1 when the message did not fit (counted in tx_errors). */
int coproc_link_send(coproc_link_t *link);

/* ------------------------------------------------------------------ decoding
 *
 * A handler's args decoder sits before the args array; coproc_link_args_enter()
 * enters it. Each getter reads the next argument and returns false, with
 * the decoder's error set, when it is missing or of another type; the
 * handler checks once, at the end, with coproc_link_args_exit().
 */

void coproc_link_args_enter(QCBORDecodeContext *d);
int64_t coproc_link_get_int(QCBORDecodeContext *d);
bool coproc_link_get_bool(QCBORDecodeContext *d);
float coproc_link_get_float(QCBORDecodeContext *d);
/** A byte string, by reference into the frame (valid during the handler). */
UsefulBufC coproc_link_get_bytes(QCBORDecodeContext *d);
/** A text string, copied with a NUL into @p out (truncated to fit). */
void coproc_link_get_text(QCBORDecodeContext *d, char *out, size_t out_size);
/** Leave the args array. @return true when every argument decoded. */
bool coproc_link_args_exit(QCBORDecodeContext *d);

#ifdef __cplusplus
}
#endif

#endif /* COPROC_LINK_H */
