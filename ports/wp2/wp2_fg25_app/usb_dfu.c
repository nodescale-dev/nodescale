// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The USB update session (usb_dfu.h).
 *
 * The session and its target, the slot, are one file. The console's receive
 * task already reads the USB with backpressure (console.c), so the session
 * needs no read timeouts of its own: it takes bytes from the ring like the CLI.
 *
 * Shaped around AppMain's budget:
 *   - A chunk is written from an event of its own, not from the poll that read
 *     it: the first write into a page erases it. No further input is read
 *     until the write has answered, so a chunk the host re-sends meanwhile is
 *     read afterwards and acknowledged as already written.
 *   - fg_verify starts the slot's check, which runs in slices (fw_slot.c), and
 *     is answered when the check reports.
 *   - fg_commit is started first and then answered, so a commit the node
 *     could not start is answered as refused and can be sent again. An FG25
 *     image's runs as an event, and is answered once that event has either
 *     set the reboot, which comes late enough for the answer to go out before
 *     the port does, or failed.
 *
 * A data file (such as another board's image an application sends on) is
 * written as data_fetch.c writes one from the gateway, under its rules: the
 * slot's lowest writer, refused while a firmware or bundle goal is under way
 * or waiting, or anything is staged or armed. Its check is the CRC alone; once
 * checked it is handed to data_fetch as READY under the name fg_init gave, so
 * the application reads it as it reads a fetched file. Its commit does nothing
 * but end the session: the file stays in the slot, readable, until another
 * writer takes the slot.
 */

#include "usb_dfu.h"

#include <stdio.h>
#include <string.h>

#include "app.h"
#include "app_log.h"
#include "bundle_mgr.h"
#include "cli.h"
#include "console.h"
#include "features.h"
#include "fw_fetch.h"
#include "fw_slot_owner.h"
#include "crc32.h"
#include "data_fetch.h"
#include "mfota_asm.h"
#include "coproc_dfu.h"
#include "ota_mgr.h"
#include "qcbor/qcbor_encode.h"
#include "qcbor/qcbor_spiffy_decode.h"
#include "uart_rpc/uart_frame.h"

#define PROTOCOL_VERSION   2       // 1: no target; 2: this, with a target
#define FRAME_MAX          300     // the host's MAX_FRAME_SIZE (wp_rpc.py)
#define CHUNK_MAX          240     // payload bytes per fg_chunk
#define RET_MAX            192     // fg_get's ret, the largest
#define IDLE_MS            30000u
#define CAP_MS             600000u
#define ESCAPE_EMPTIES     4       // consecutive empty frames end the session
#define PUMP_MAX           512     // bytes read per poll

typedef enum {
  ST_OK = 0,
  ST_REFUSED,     // preconditions not met: the slot busy, the image too big; a core's commit to send again
  ST_STATE,       // the op does not belong in the session's state, or the armed image is gone
  ST_ARGS,        // unknown op, malformed arguments, or a commit of another version
  ST_SEQUENCE,    // the chunk is not where the stream is
  ST_FLASH,       // the slot write failed, or the commit did and no reboot follows
  ST_VERIFY,      // the image does not verify
} status_t;

typedef enum {
  SESS_IDLE,      // nothing declared
  SESS_WRITING,   // fg_init accepted; chunks expected
  SESS_VERIFYING, // the slot's check runs
  SESS_ARMED,     // checked and staged; only the commit remains
} sess_state_t;

typedef enum { EXIT_NONE, EXIT_DTR, EXIT_IDLE, EXIT_CAP, EXIT_ESCAPE, EXIT_DONE } exit_t;
static const char *const EXIT_NAMES[] = { "none", "DTR", "idle", "cap", "escape", "done" };

static bool (*s_connected)(void);

static struct {
  bool active;
  uint64_t start_ms;
  uint64_t last_ms;          // the last byte either way
  uint8_t frame[FRAME_MAX];
  size_t len;
  bool overflow;
  int empties;
  bool done;
  sess_state_t state;
  fw_image_target_t target;
  float version;
  uint32_t declared;
  uint32_t written;
  uint32_t crc;
  int64_t verify_slot;
  bool committing;           // a core's commit runs: commit_slot is answered when it ends
  int64_t commit_slot;
  char name[DATA_FETCH_NAME_MAX];   // a data file's, from fg_init
} s;

// The last session, for `dfu status`.
static struct {
  exit_t exit;
  fw_image_target_t target;
  uint32_t declared;
  uint32_t written;
  uint32_t frames;
  uint32_t bad_frames;
  uint32_t repeats;
  uint32_t replies;
  uint32_t unencoded;
  uint32_t rx_bytes;
  uint32_t polls;        // replies that did not fit RET_MAX
  const char *cmd;
  status_t status;
} s_last = { .cmd = "none" };

// The chunk waiting for its own event. Word-aligned for the slot's writes.
static struct {
  bool busy;
  bool posted;
  uint32_t seq;
  uint32_t offset;
  size_t len;
  int64_t slot;
} s_pend;
static uint32_t s_chunk[(CHUNK_MAX + 3) / 4];

static uint8_t s_rx[FRAME_MAX];
static uint8_t s_ret[RET_MAX + 2];
static uint8_t s_tx[RET_MAX + 2 + RET_MAX / 254 + 3];

// ----------------------------------------------------------------- replies

typedef struct {
  enum { V_INT, V_FLT, V_STR } kind;
  int64_t i;
  float f;
  const char *str;
} val_t;

#define V_I(x) ((val_t){ .kind = V_INT, .i = (int64_t)(x) })
#define V_F(x) ((val_t){ .kind = V_FLT, .f = (float)(x) })
#define V_S(x) ((val_t){ .kind = V_STR, .str = (x) })

static void send_ret(const val_t *vals, size_t n)
{
  if (!s.active) {
    return;   // a write or a check that outlived the session
  }
  QCBOREncodeContext enc;
  UsefulBufC out;
  QCBOREncode_Init(&enc, (UsefulBuf){ s_ret, RET_MAX });
  QCBOREncode_OpenArray(&enc);
  QCBOREncode_AddSZString(&enc, "ret");
  QCBOREncode_OpenArray(&enc);
  for (size_t i = 0; i < n; i++) {
    if (vals[i].kind == V_FLT) {
      QCBOREncode_AddFloat(&enc, vals[i].f);
    } else if (vals[i].kind == V_STR) {
      QCBOREncode_AddSZString(&enc, vals[i].str);
    } else {
      QCBOREncode_AddInt64(&enc, vals[i].i);
    }
  }
  QCBOREncode_CloseArray(&enc);
  QCBOREncode_CloseArray(&enc);
  if (QCBOREncode_Finish(&enc, &out) != QCBOR_SUCCESS) {
    s_last.unencoded++;
    return;   // the host times out and asks again; nothing was applied
  }
  size_t n_tx = uart_frame_encode(s_ret, out.len, s_tx);
  console_write_raw(s_tx, n_tx);
  s_last.replies++;
  s.last_ms = get_system_time_ms();
}

static void send_status(int64_t slot, status_t status)
{
  val_t v[2] = { V_I(slot), V_I(status) };
  s_last.status = status;
  send_ret(v, 2);
}

// ------------------------------------------------------------- interlocks

// Why the slot cannot take an image now, or NULL.
static const char *slot_busy(void)
{
  mfota_asm_status_t img;
  mfota_asm_get_status(&img);
  if (fw_fetch_active()) {
    return "a download from the gateway runs";
  }
  if (img.in_progress) {
    return "a multicast image is being received";
  }
  if (coproc_dfu_active()) {
    return "an MG24 update runs";
  }
  if (fw_slot_check_pending()) {
    return "the slot is being checked";
  }
  if (fw_slot_armed_version() > 0.0f) {
    return "a core image is armed: commit it, or change the goal";
  }
  if (bundle_mgr_busy()) {
    return "a bundle is being installed";
  }
  if (features_get_node()->fwMainSta == FW_OTA_COMMITTING) {
    return "an FG25 image is being committed";
  }
  return NULL;
}

// --------------------------------------------------------------------- ops

static bool arg_int(QCBORDecodeContext *d, int64_t *out)
{
  QCBORItem item;
  if (QCBORDecode_GetNext(d, &item) != QCBOR_SUCCESS || item.uDataType != QCBOR_TYPE_INT64) {
    return false;
  }
  *out = item.val.int64;
  return true;
}

// cbor2 sends a Python float as a double; a whole version may come as an int.
static bool arg_float(QCBORDecodeContext *d, float *out)
{
  QCBORItem item;
  if (QCBORDecode_GetNext(d, &item) != QCBOR_SUCCESS) {
    return false;
  }
  switch (item.uDataType) {
    case QCBOR_TYPE_DOUBLE: *out = (float)item.val.dfnum; return true;
    case QCBOR_TYPE_FLOAT:  *out = item.val.fnum;         return true;
    case QCBOR_TYPE_INT64:  *out = (float)item.val.int64; return true;
    default:                return false;
  }
}

static bool arg_bytes(QCBORDecodeContext *d, const uint8_t **ptr, size_t *len)
{
  QCBORItem item;
  if (QCBORDecode_GetNext(d, &item) != QCBOR_SUCCESS || item.uDataType != QCBOR_TYPE_BYTE_STRING) {
    return false;
  }
  *ptr = item.val.string.ptr;
  *len = item.val.string.len;
  return true;
}

static bool arg_text(QCBORDecodeContext *d, char *out, size_t cap)
{
  QCBORItem item;
  if (QCBORDecode_GetNext(d, &item) != QCBOR_SUCCESS || item.uDataType != QCBOR_TYPE_TEXT_STRING ||
      item.val.string.len == 0 || item.val.string.len >= cap) {
    return false;
  }
  memcpy(out, item.val.string.ptr, item.val.string.len);
  out[item.val.string.len] = '\0';
  return strchr(out, '/') == NULL;
}

// Answerable in any state, so the host can look first and follow an MG24
// update or a bundle's trial once the session that started it has ended:
// [slot, 0, fwMainCur, fwMainSta, fwMainArm, slot size] as in protocol 1, then
// [2, fwCoprocCur, fwCoprocSta, fwCoprocErr, staged target, staged version, app.cur,
//  app.sta, app.err, the last install's outcome, why the slot is busy or ""].
static void op_get(int64_t slot)
{
  const node_properties_t *w = features_get_node();
  const app_properties_t *a = features_get_app();
  const char *busy = slot_busy();
  val_t v[] = {
    V_I(slot), V_I(ST_OK), V_F(w->fwMainCur), V_I(w->fwMainSta), V_F(w->fwMainArm), V_I(fw_slot_size()),
    V_I(PROTOCOL_VERSION), V_F(w->fwCoprocCur), V_I(w->fwCoprocSta), V_I(w->fwCoprocErr),
    V_I(fw_slot_staged_image_id() != 0 ? fw_slot_staged_target() : 0), V_F(fw_slot_staged_version()),
    V_S(a->cur), V_I(a->sta), V_I(a->err), V_S(bundle_mgr_last()), V_S(busy != NULL ? busy : ""),
  };
  s_last.status = ST_OK;
  send_ret(v, sizeof v / sizeof v[0]);
}

static void cancel_pending(void)
{
  s_pend.busy = false;
  s_pend.posted = false;
  s_pend.seq++;
}

static void op_init(QCBORDecodeContext *d, int64_t slot)
{
  int64_t size = 0;
  int64_t target = FW_IMAGE_MAIN;
  float version = 0.0f;
  if (!arg_int(d, &size) || !arg_float(d, &version)) {
    send_status(slot, ST_ARGS);
    return;
  }
  (void)arg_int(d, &target);   // absent from a protocol-1 host: an FG25 image
  bool versioned = target == FW_IMAGE_MAIN || target == FW_IMAGE_COPROC;
  if (!versioned && target != FW_IMAGE_APP && target != FW_IMAGE_DATA) {
    send_status(slot, ST_ARGS);
    return;
  }
  // A data file is named, as the gateway's would be: data_fetch holds it under it.
  char name[DATA_FETCH_NAME_MAX] = "";
  if (size <= 0 || (versioned && version <= 0.0f) ||
      (target == FW_IMAGE_DATA && !arg_text(d, name, sizeof name))) {
    send_status(slot, ST_ARGS);
    return;
  }
  if (slot_busy() != NULL || (target == FW_IMAGE_DATA && data_fetch_usb_refusal() != NULL) ||
      !fw_slot_begin_held((fw_image_target_t)target, (uint32_t)size)) {
    send_status(slot, ST_REFUSED);
    return;
  }
  // A fresh fg_init starts over: the slot is written again from offset 0.
  cancel_pending();
  s.state = SESS_WRITING;
  s.target = (fw_image_target_t)target;
  s.version = versioned ? version : 0.0f;
  memcpy(s.name, name, sizeof s.name);
  s.declared = (uint32_t)size;
  s.written = 0;
  s.crc = 0;
  s_last.target = s.target;
  send_status(slot, ST_OK);
}

static void write_event(void *arg)
{
  if (!s_pend.busy || (uint32_t)(uintptr_t)arg != s_pend.seq) {
    return;   // the session ended, or fg_init reset the stream under it
  }
  s_pend.busy = false;
  s_pend.posted = false;
  // The last chunk of a bundle need not be whole words: pad it, as a download is.
  size_t n = (s_pend.len + 3u) & ~(size_t)3u;
  memset((uint8_t *)s_chunk + s_pend.len, 0xFF, n - s_pend.len);
  if (!fw_slot_write_at(s_pend.offset, (const uint8_t *)s_chunk, n)) {
    s.state = SESS_IDLE;
    send_status(s_pend.slot, ST_FLASH);
    return;
  }
  s.crc = crc32_update(s.crc, (const uint8_t *)s_chunk, s_pend.len);
  s.written = s_pend.offset + (uint32_t)s_pend.len;
  s_last.written = s.written;
  send_status(s_pend.slot, ST_OK);
}

static void op_chunk(QCBORDecodeContext *d, int64_t slot)
{
  int64_t offset = 0;
  const uint8_t *data = NULL;
  size_t len = 0;
  if (s.state != SESS_WRITING) {
    send_status(slot, ST_STATE);
    return;
  }
  if (!arg_int(d, &offset) || !arg_bytes(d, &data, &len) || offset < 0 || len == 0 || len > CHUNK_MAX) {
    send_status(slot, ST_ARGS);
    return;
  }
  // Whole words, but for the last chunk.
  if ((uint64_t)offset + len > s.declared || ((len & 3u) && (uint64_t)offset + len != s.declared)) {
    send_status(slot, ST_ARGS);
    return;
  }
  // Already written: an answer the host lost. Acknowledged, not written again.
  if ((uint64_t)offset + len <= s.written) {
    s_last.repeats++;
    send_status(slot, ST_OK);
    return;
  }
  if ((uint32_t)offset != s.written) {
    send_status(slot, ST_SEQUENCE);
    return;
  }
  memcpy(s_chunk, data, len);
  s_pend.offset = (uint32_t)offset;
  s_pend.len = len;
  s_pend.slot = slot;
  s_pend.busy = true;
  s_pend.seq++;
  s_pend.posted = post_event_handler(write_event, (void *)(uintptr_t)s_pend.seq);
}

static void check_done(fw_slot_check_result_t result)
{
  if (!s.active || s.state != SESS_VERIFYING) {
    return;
  }
  if (result == FW_SLOT_CHECK_NOT_RUN) {
    // Not checked, not wrong: the image is still whole, for fg_verify again.
    s.state = SESS_WRITING;
    send_status(s.verify_slot, ST_REFUSED);
    return;
  }
  if (result != FW_SLOT_CHECK_ARMED) {
    s.state = SESS_IDLE;
    send_status(s.verify_slot, ST_VERIFY);
    return;
  }
  // As a download's: an FG25 image armed for its commit, an MG24 image or a
  // bundle staged, the record surviving a reboot; a data file never staged,
  // but READY for the application to read.
  if (s.target == FW_IMAGE_DATA) {
    data_fetch_adopt(s.name, s.declared, s.crc);
  } else {
    fw_slot_stage_record(s.target, s.version, s.crc, s.declared);
  }
  s.state = SESS_ARMED;
  send_status(s.verify_slot, ST_OK);
}

static void op_verify(int64_t slot)
{
  if (s.state == SESS_VERIFYING) {
    s.verify_slot = slot;   // a re-sent verify: the check under way answers it
    return;
  }
  if (s.state != SESS_WRITING || s.written != s.declared || s_pend.busy) {
    send_status(slot, ST_STATE);
    return;
  }
  if (!fw_slot_check_start(s.target, s.version, s.declared, s.crc, check_done)) {
    send_status(slot, ST_REFUSED);
    return;
  }
  s.state = SESS_VERIFYING;
  s.verify_slot = slot;
}

static void op_commit(QCBORDecodeContext *d, int64_t slot)
{
  float version = 0.0f;
  if (s.state != SESS_ARMED) {
    send_status(slot, ST_STATE);
    return;
  }
  bool versioned = s.target == FW_IMAGE_MAIN || s.target == FW_IMAGE_COPROC;
  if (!arg_float(d, &version) || (versioned && !fw_version_eq(version, s.version))) {
    send_status(slot, ST_ARGS);
    return;
  }
  if (s.target == FW_IMAGE_DATA) {
    // Nothing to apply: the file stays READY for the application.
    send_status(slot, ST_OK);
    s.done = true;
    return;
  }
  if (s.target == FW_IMAGE_MAIN) {
    if (!fw_version_eq(fw_slot_armed_version(), s.version)) {
      send_status(slot, ST_STATE);
      return;
    }
    // The commit runs from AppMain's queue: commit_poll() answers it. Refused
    // (the queue full), the image stays armed and the session with it, for the
    // host to send fg_commit again.
    s.committing = fw_slot_commit_if_armed(s.version);
    s.commit_slot = slot;
    if (!s.committing) {
      send_status(slot, ST_REFUSED);
    }
    return;
  }
  bool started = s.target == FW_IMAGE_COPROC ? ota_mgr_apply_coproc(s.version) : bundle_mgr_install_staged();
  send_status(slot, started ? ST_OK : ST_REFUSED);
  s.done = started;
}

// A core's commit has ended once its reboot is set, or once the slot commits
// no more: the bootloader did not take the image, or the trial's record did not
// write, and the node runs on.
static void commit_poll(void)
{
  if (fw_slot_rebooting()) {
    s.committing = false;
    s.done = true;
    send_status(s.commit_slot, ST_OK);
  } else if (!fw_slot_committing()) {
    s.committing = false;
    s.state = SESS_IDLE;
    send_status(s.commit_slot, ST_FLASH);
  }
}

static void dispatch(const char *cmd, QCBORDecodeContext *d)
{
  int64_t slot = 0;
  QCBORDecode_EnterArray(d, NULL);
  if (QCBORDecode_GetError(d) != QCBOR_SUCCESS || !arg_int(d, &slot)) {
    s_last.bad_frames++;
    return;
  }
  s_last.cmd = "unknown";
  if (strcmp(cmd, "fg_get") == 0) {
    s_last.cmd = "fg_get";
    op_get(slot);
  } else if (strcmp(cmd, "fg_init") == 0) {
    s_last.cmd = "fg_init";
    op_init(d, slot);
  } else if (strcmp(cmd, "fg_chunk") == 0) {
    s_last.cmd = "fg_chunk";
    op_chunk(d, slot);
  } else if (strcmp(cmd, "fg_verify") == 0) {
    s_last.cmd = "fg_verify";
    op_verify(slot);
  } else if (strcmp(cmd, "fg_commit") == 0) {
    s_last.cmd = "fg_commit";
    op_commit(d, slot);
  } else {
    send_status(slot, ST_ARGS);
  }
  s_last.declared = s.declared;
}

// One frame, the delimiter stripped: COBS, the CRC, then ["cmd", [args]].
static void frame(const uint8_t *buf, size_t len)
{
  int n = uart_frame_decode(buf, len, s_rx);
  if (n < 0) {
    s_last.bad_frames++;
    return;
  }
  size_t payload = (size_t)n;
  QCBORDecodeContext d;
  UsefulBufC cmd;
  char name[16];
  QCBORDecode_Init(&d, (UsefulBufC){ s_rx, payload }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterArray(&d, NULL);
  QCBORDecode_GetTextString(&d, &cmd);
  if (QCBORDecode_GetError(&d) != QCBOR_SUCCESS || cmd.len >= sizeof name) {
    s_last.bad_frames++;
    return;
  }
  memcpy(name, cmd.ptr, cmd.len);
  name[cmd.len] = '\0';
  s_last.frames++;
  dispatch(name, &d);
}

// ----------------------------------------------------------------- session

static void end(exit_t why)
{
  cancel_pending();
  s.active = false;
  s.state = SESS_IDLE;
  s_last.exit = why;
  s_last.written = s.written;
  fw_slot_hold(false);
  console_give_to_cli();
  app_log_info("dfu: the session ended (%s) after %lu frames; %lu of %lu B written\n", EXIT_NAMES[why],
               (unsigned long)s_last.frames, (unsigned long)s.written, (unsigned long)s.declared);
}

void usb_dfu_poll(void)
{
  if (!s.active) {
    return;
  }
  uint64_t now = get_system_time_ms();
  if (s.done) {
    end(EXIT_DONE);
    return;
  }
  if (s_connected != NULL && !s_connected()) {
    end(EXIT_DTR);
    return;
  }
  if (s.committing) {
    s.last_ms = now;
    commit_poll();   // no more input is read until it has answered, nor does the cap end it
    return;
  }
  if (now - s.start_ms >= CAP_MS) {
    end(EXIT_CAP);
    return;
  }
  if (s_pend.busy) {
    // The write answers first; a write event the queue refused is offered again.
    if (!s_pend.posted) {
      s_pend.posted = post_event_handler(write_event, (void *)(uintptr_t)s_pend.seq);
    }
    s.last_ms = now;
    return;
  }
  s_last.polls++;
  int c;
  for (int i = 0; i < PUMP_MAX && !s_pend.busy && !s.committing && !s.done && (c = console_dfu_getc()) >= 0; i++) {
    s.last_ms = now;
    s_last.rx_bytes++;
    if (c != 0) {
      s.empties = 0;
      if (s.len < sizeof s.frame) {
        s.frame[s.len++] = (uint8_t)c;
      } else {
        s.overflow = true;
      }
      continue;
    }
    if (s.len == 0) {
      if (++s.empties >= ESCAPE_EMPTIES) {
        end(EXIT_ESCAPE);
        return;
      }
      continue;
    }
    if (s.overflow) {
      s_last.bad_frames++;
    } else {
      frame(s.frame, s.len);
    }
    s.len = 0;
    s.overflow = false;
  }
  // Fresh: a reply sent in this poll stamped last_ms after `now`.
  if (get_system_time_ms() - s.last_ms >= IDLE_MS && s.state != SESS_VERIFYING) {
    end(EXIT_IDLE);
  }
}

static void show_status(void)
{
  static const char *const targets[] = { "none", "FG25", "MG24", "bundle", "data" };
  printf("\r\ndfu: %s; last session: exit %s, %s, %lu of %lu B, %lu frames (%lu bad, %lu chunks again), "
         "%lu replies (%lu too long), %lu B in, %lu polls, last %s (status %d)",
         s.active ? "in a session" : "idle", EXIT_NAMES[s_last.exit], targets[s_last.target <= 4 ? s_last.target : 0],
         (unsigned long)s_last.written, (unsigned long)s_last.declared, (unsigned long)s_last.frames,
         (unsigned long)s_last.bad_frames, (unsigned long)s_last.repeats, (unsigned long)s_last.replies,
         (unsigned long)s_last.unencoded, (unsigned long)s_last.rx_bytes, (unsigned long)s_last.polls, s_last.cmd,
         (int)s_last.status);
  const char *busy = slot_busy();
  if (busy != NULL) {
    printf("\r\nthe slot is busy: %s", busy);
  }
}

static void cmd_dfu(int argc, char *argv[])
{
  if (argc >= 2 && strcmp(argv[1], "status") == 0) {
    show_status();
    return;
  }
  if (argc >= 2 && strcmp(argv[1], "fg") != 0) {
    printf("\r\ndfu [status]: hand this port to an update session (wp_dfu.py)");
    return;
  }
  // From the gateway's `cmd` nobody is at the port to drive or end it.
  if (cli_capturing()) {
    printf("\r\ndfu: only at the USB console");
    return;
  }
  if (s_connected != NULL && !s_connected()) {
    printf("\r\ndfu: no terminal holds the port (DTR)");
    return;
  }
  memset(&s, 0, sizeof s);
  memset(&s_last, 0, sizeof s_last);
  s_last.cmd = "none";
  cancel_pending();
  s.active = true;
  s.start_ms = get_system_time_ms();
  s.last_ms = s.start_ms;
  fw_slot_hold(true);
  app_log_info("dfu: a session starts; the log is muted until it ends\n");
  // The banner is the last text before the port goes binary; the host waits for it.
  printf("\r\nDFUFG READY %d wp2 chunk=%d idle=%u cap=%u targets=fg25,mg24,app,data\r\n", PROTOCOL_VERSION, CHUNK_MAX,
         IDLE_MS / 1000u, CAP_MS / 1000u);
  fflush(stdout);
  // A delimiter after it: whatever of the banner a host has not read yet ends
  // as a frame of its own, which fails its CRC, rather than as the head of the
  // first reply.
  console_write_raw("", 1);
  console_give_to_dfu();
}

void usb_dfu_init(bool (*connected)(void))
{
  s_connected = connected;
  cli_register("dfu", cmd_dfu, "USB update; dfu status");
}
