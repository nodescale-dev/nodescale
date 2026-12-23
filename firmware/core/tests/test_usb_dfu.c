// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The USB update session's commit (ports/wp2/wp2_fg25_app/usb_dfu.c), the file
// itself over the real frame, COBS, CRC and CBOR code, driven through the
// console as a host drives it, with the slot and AppMain's queue stubbed.
//
// A core image's commit is an event on AppMain's queue (fw_slot.c), which can
// be full. A commit refused for that is answered as refused, with the image
// still armed and the session still open, and a second fg_commit then commits
// it; an accepted commit is answered once its event has set the reboot, before
// that reboot, or once it has failed. Each other refusal has a status of its
// own, so a host that sends a refused commit again never repeats a final one.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "bundle_mgr.h"
#include "cli.h"
#include "console.h"
#include "coproc_dfu.h"
#include "data_fetch.h"
#include "features.h"
#include "fw_fetch.h"
#include "fw_slot_owner.h"
#include "mfota_asm.h"
#include "ota_mgr.h"
#include "qcbor/qcbor_encode.h"
#include "qcbor/qcbor_spiffy_decode.h"
#include "uart_frame.h"
#include "usb_dfu.h"

static int s_failures;

#define CHECK(cond)                                                     \
  do {                                                                  \
    if (!(cond)) {                                                      \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
      s_failures++;                                                     \
    }                                                                   \
  } while (0)

enum { ST_OK = 0, ST_REFUSED = 1, ST_STATE = 2, ST_ARGS = 3, ST_FLASH = 5 };   // usb_dfu.c's status_t

// ------------------------------------------------------- AppMain's queue

#define QUEUE_MAX 8
static struct { AppEventHandler_t fn; void *arg; } s_queue[QUEUE_MAX];
static int s_queued;
static bool s_queue_full;
static uint64_t s_now_ms = 1000;

bool post_event_handler(AppEventHandler_t func, void *arg)
{
  if (s_queue_full || s_queued == QUEUE_MAX) {
    return false;
  }
  s_queue[s_queued].fn = func;
  s_queue[s_queued].arg = arg;
  s_queued++;
  return true;
}

static void run_queue(void)
{
  while (s_queued > 0) {
    AppEventHandler_t fn = s_queue[0].fn;
    void *arg = s_queue[0].arg;
    memmove(s_queue, s_queue + 1, (size_t)--s_queued * sizeof s_queue[0]);
    fn(arg);
  }
}

uint64_t get_system_time_ms(void)
{
  return s_now_ms;
}

// ------------------------------------------------------------------ slot

static float s_armed;              // fw_slot.c's armed version
static fw_slot_check_done_fn s_check_done;
static int s_commits_run;          // commit events AppMain ran that set the reboot
static bool s_committing;          // from an accepted commit to its reboot or its failure
static bool s_commit_fails;        // the bootloader does not take the image
static bool s_reboot_due;
static bool s_rebooted;            // the port is gone

static void commit_event(void *arg)
{
  (void)arg;
  if (s_commit_fails) {
    s_committing = false;
    return;
  }
  s_commits_run++;
  s_reboot_due = true;
}

bool fw_slot_committing(void) { return s_committing; }
bool fw_slot_rebooting(void) { return s_reboot_due; }

// As fw_slot.c's: the commit is an event, and a full queue leaves the image armed.
bool fw_slot_commit_if_armed(float version)
{
  if (s_armed <= 0.0f || !fw_version_eq(version, s_armed) || s_check_done != NULL) {
    return false;
  }
  if (!post_event_handler(commit_event, NULL)) {
    return false;
  }
  s_armed = 0.0f;
  s_committing = true;
  return true;
}

float fw_slot_armed_version(void) { return s_armed; }
bool fw_slot_check_pending(void) { return s_check_done != NULL; }
void fw_slot_hold(bool held) { (void)held; }
bool fw_slot_begin_held(fw_image_target_t target, uint32_t size) { return true; }
bool fw_slot_write_at(uint32_t offset, const uint8_t *buf, size_t len) { return true; }
uint32_t fw_slot_size(void) { return 0x80000; }
uint32_t fw_slot_staged_image_id(void) { return 0; }
fw_image_target_t fw_slot_staged_target(void) { return 0; }
float fw_slot_staged_version(void) { return 0.0f; }
void fw_slot_stage_record(fw_image_target_t target, float version, uint32_t image_id, uint32_t size) {}

static float s_check_version;
bool fw_slot_check_start(fw_image_target_t target, float version, uint32_t size, uint32_t expect_crc,
                         fw_slot_check_done_fn done)
{
  s_check_done = done;
  s_check_version = version;
  return true;
}

// The check reports, as fw_slot.c's last slice does.
static void check_reports_armed(void)
{
  fw_slot_check_done_fn done = s_check_done;
  if (done == NULL) {
    return;   // no check started: the caller's CHECK has failed
  }
  s_check_done = NULL;
  s_armed = s_check_version;
  done(FW_SLOT_CHECK_ARMED);
}

// ----------------------------------------------------- the session's peers

bool fw_fetch_active(void) { return false; }
bool coproc_dfu_active(void) { return false; }
void mfota_asm_get_status(mfota_asm_status_t *status) { memset(status, 0, sizeof *status); }
bool bundle_mgr_busy(void) { return false; }
const char *bundle_mgr_last(void) { return ""; }
bool bundle_mgr_install_staged(void) { return false; }
bool ota_mgr_apply_coproc(float version) { return false; }
const char *data_fetch_usb_refusal(void) { return NULL; }
void data_fetch_adopt(const char *name, uint32_t size, uint32_t crc) {}

static cli_fn_t s_cmd_dfu;
void cli_register(const char *name, cli_fn_t fn, const char *help)
{
  if (strcmp(name, "dfu") == 0) {
    s_cmd_dfu = fn;
  }
}
bool cli_capturing(void) { return false; }

// ------------------------------------------------------------- the port

static uint8_t s_in[4096];
static size_t s_in_len, s_in_pos;
static uint8_t s_out[4096];
static size_t s_out_len, s_out_pos;
static bool s_cli_owns = true;
static int s_replies_after_reboot;

int console_dfu_getc(void)
{
  return s_in_pos < s_in_len ? s_in[s_in_pos++] : -1;
}

void console_write_raw(const void *buf, size_t len)
{
  if (s_rebooted) {
    s_replies_after_reboot++;   // on the node the port is gone by now
  }
  if (len > sizeof s_out - s_out_len) {
    printf("FAIL: the port's output is full\n");
    s_failures++;
    return;
  }
  memcpy(s_out + s_out_len, buf, len);
  s_out_len += len;
}

void console_give_to_cli(void) { s_cli_owns = true; }
void console_give_to_dfu(void) { s_cli_owns = false; }

// ------------------------------------------------------------- the host

static int64_t s_slot;

// Frames ["cmd", [slot, args...]] into the port's input. @p version < 0: none sent.
static void send_cmd(const char *cmd, int64_t a, double version, int64_t target, const uint8_t *bytes, size_t n)
{
  uint8_t payload[512];
  QCBOREncodeContext enc;
  UsefulBufC out;
  QCBOREncode_Init(&enc, (UsefulBuf){ payload, sizeof payload - UART_FRAME_CRC_SIZE });
  QCBOREncode_OpenArray(&enc);
  QCBOREncode_AddSZString(&enc, cmd);
  QCBOREncode_OpenArray(&enc);
  QCBOREncode_AddInt64(&enc, ++s_slot);
  if (strcmp(cmd, "fg_init") == 0) {
    QCBOREncode_AddInt64(&enc, a);
    QCBOREncode_AddDoubleNoPreferred(&enc, version);   // as cbor2 sends a float
    QCBOREncode_AddInt64(&enc, target);
  } else if (strcmp(cmd, "fg_chunk") == 0) {
    QCBOREncode_AddInt64(&enc, a);
    QCBOREncode_AddBytes(&enc, (UsefulBufC){ bytes, n });
  } else if (strcmp(cmd, "fg_commit") == 0) {
    QCBOREncode_AddDoubleNoPreferred(&enc, version);   // as cbor2 sends a float
  }
  QCBOREncode_CloseArray(&enc);
  QCBOREncode_CloseArray(&enc);
  if (QCBOREncode_Finish(&enc, &out) != QCBOR_SUCCESS) {
    printf("FAIL: %s did not encode\n", cmd);
    s_failures++;
    return;
  }
  if (UART_FRAME_ENCODED_MAX(out.len) > sizeof s_in - s_in_len) {
    printf("FAIL: the port's input is full\n");
    s_failures++;
    return;
  }
  s_in_len += uart_frame_encode(payload, out.len, s_in + s_in_len);
}

// The next reply's status for the last command sent, or -1 for none.
static int64_t reply(void)
{
  while (s_out_pos < s_out_len) {
    uint8_t *start = s_out + s_out_pos;
    uint8_t *end = memchr(start, 0, s_out_len - s_out_pos);
    if (end == NULL) {
      return -1;
    }
    size_t len = (size_t)(end - start);
    s_out_pos += len + 1;
    if (len == 0) {
      continue;   // the delimiter after the banner
    }
    uint8_t buf[512];
    int n = uart_frame_decode(start, len, buf);
    if (n < 0) {
      return -1;
    }
    QCBORDecodeContext d;
    UsefulBufC ret;
    int64_t slot = 0, status = -1;
    QCBORDecode_Init(&d, (UsefulBufC){ buf, (size_t)n }, QCBOR_DECODE_MODE_NORMAL);
    QCBORDecode_EnterArray(&d, NULL);
    QCBORDecode_GetTextString(&d, &ret);
    QCBORDecode_EnterArray(&d, NULL);
    QCBORDecode_GetInt64(&d, &slot);
    QCBORDecode_GetInt64(&d, &status);
    if (QCBORDecode_GetError(&d) != QCBOR_SUCCESS || slot != s_slot) {
      return -1;
    }
    return status;
  }
  return -1;
}

// One command, AppMain's poll and then its queue, as on the node; its status.
static int64_t ask(const char *cmd, int64_t a, double version, int64_t target, const uint8_t *bytes, size_t n)
{
  send_cmd(cmd, a, version, target, bytes, n);
  s_now_ms += 10;
  usb_dfu_poll();
  int64_t status = reply();
  run_queue();
  if (status < 0) {
    status = reply();
  }
  if (status < 0) {
    usb_dfu_poll();   // a commit's answer follows its event
    status = reply();
  }
  return status;
}

static void start_session(void)
{
  char a0[] = "dfu", a1[] = "fg";
  char *argv[] = { a0, a1 };
  s_cmd_dfu(2, argv);
  CHECK(!s_cli_owns);
}

// A core image written and checked: armed, the session waiting for fg_commit.
static void arm_core_image(float version)
{
  static const uint8_t image[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
  start_session();
  CHECK(ask("fg_init", sizeof image, version, FW_IMAGE_MAIN, NULL, 0) == ST_OK);
  CHECK(ask("fg_chunk", 0, -1, 0, image, sizeof image) == ST_OK);
  send_cmd("fg_verify", 0, -1, 0, NULL, 0);
  usb_dfu_poll();
  CHECK(s_check_done != NULL);
  check_reports_armed();
  CHECK(reply() == ST_OK);
  CHECK(s_armed == version);
}

// -------------------------------------------------------------- the tests

static void a_commit_the_queue_refuses_is_answered_refused_and_can_be_sent_again(void)
{
  arm_core_image(2.5f);

  s_queue_full = true;
  CHECK(ask("fg_commit", 0, 2.5, 0, NULL, 0) == ST_REFUSED);
  CHECK(s_armed == 2.5f);   // still armed
  usb_dfu_poll();
  CHECK(!s_cli_owns);       // the session is still open
  CHECK(s_commits_run == 0);

  s_queue_full = false;
  send_cmd("fg_commit", 0, 2.5, 0, NULL, 0);
  usb_dfu_poll();
  usb_dfu_poll();
  CHECK(reply() == -1 && s_commits_run == 0);   // not answered before the commit has run
  run_queue();
  CHECK(s_commits_run == 1);
  usb_dfu_poll();
  CHECK(reply() == ST_OK);
  s_rebooted = true;
  usb_dfu_poll();
  CHECK(s_cli_owns);           // the session ended: done
  CHECK(s_replies_after_reboot == 0);
}

// A node fresh from the last test's reboot, whatever that test left.
static void fresh_node(void)
{
  s_commits_run = 0;
  s_committing = s_commit_fails = s_reboot_due = s_rebooted = false;
  s_queue_full = false;
  s_queued = 0;
  s_armed = 0.0f;
  s_check_done = NULL;
  s_in_len = s_in_pos = 0;
  s_out_pos = s_out_len;
}

static void a_commit_of_another_version_is_refused_and_the_session_stays(void)
{
  fresh_node();
  arm_core_image(2.6f);
  CHECK(ask("fg_commit", 0, 2.7, 0, NULL, 0) == ST_ARGS);
  usb_dfu_poll();
  CHECK(!s_cli_owns);
  CHECK(ask("fg_commit", 0, 2.6, 0, NULL, 0) == ST_OK);
  CHECK(s_commits_run == 1);
  usb_dfu_poll();
  CHECK(s_cli_owns);
}

// The bootloader does not take the image: the host is told, and not left
// waiting for a reboot that never comes. A command sent meanwhile is answered
// after it.
static void a_commit_that_fails_is_answered_as_failed(void)
{
  fresh_node();
  arm_core_image(2.8f);
  s_commit_fails = true;
  send_cmd("fg_commit", 0, 2.8, 0, NULL, 0);
  s_slot--;   // both commands under one slot number, so reply() takes either's answer
  send_cmd("fg_commit", 0, 2.8, 0, NULL, 0);
  usb_dfu_poll();
  CHECK(reply() == -1);
  run_queue();
  usb_dfu_poll();
  CHECK(reply() == ST_FLASH);
  CHECK(!s_cli_owns && s_commits_run == 0);
  usb_dfu_poll();
  CHECK(reply() == ST_STATE);
}

// The armed image went (the goal moved on): sending the commit again cannot help.
static void a_commit_of_an_image_gone_is_no_refusal_to_retry(void)
{
  fresh_node();
  arm_core_image(2.9f);
  s_armed = 0.0f;
  CHECK(ask("fg_commit", 0, 2.9, 0, NULL, 0) == ST_STATE);
  CHECK(s_commits_run == 0);
}

// A commit accepted as the session's cap comes is answered all the same.
static void a_commit_at_the_cap_is_answered(void)
{
  fresh_node();
  arm_core_image(3.1f);
  send_cmd("fg_commit", 0, 3.1, 0, NULL, 0);
  usb_dfu_poll();
  s_now_ms += 600000;
  run_queue();
  usb_dfu_poll();
  CHECK(reply() == ST_OK && s_commits_run == 1);
}

int main(void)
{
  usb_dfu_init(NULL);
  CHECK(s_cmd_dfu != NULL);
  a_commit_the_queue_refuses_is_answered_refused_and_can_be_sent_again();
  a_commit_of_another_version_is_refused_and_the_session_stays();
  a_commit_that_fails_is_answered_as_failed();
  a_commit_of_an_image_gone_is_no_refusal_to_retry();
  a_commit_at_the_cap_is_answered();
  if (s_failures != 0) {
    printf("test_usb_dfu: %d failure(s)\n", s_failures);
    return 1;
  }
  printf("test_usb_dfu: OK\n");
  return 0;
}
