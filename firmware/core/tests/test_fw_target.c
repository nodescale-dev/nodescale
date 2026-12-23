// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The reference board's firmware target table (ports/wp2/wp2_fg25_app/fw_targets.c)
// through the OTA core that reads it: for each entry, the bytes and strings the
// core produces are the reference node's wire values, written here as literals. The
// target bytes on the multicast wire and in the staged record (1 the main
// SoC, 2 the coprocessor, 3 a bundle, 4 a data file), the file names the gateway serves
// (main-vM_m.gbl, coproc-vM_m.gbl), the base set's properties each target reads
// and writes (fwMain*, fwCoproc*), the receiver's console lines, and the log
// record's source numbers.
//
// fw_fetch.c and mfota_rx.c are compiled into this file, so their static
// helpers can be checked; mfota_asm.c is linked as is. The slot owner, TFTP,
// the network and the gateway protocol are stubs that record what the core
// asked of them.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ota/fw_fetch.c"
#include "../ota/mfota_rx.c"

#include "fw_slot_owner.h"
#include "log_ring.h"

static int s_failed;
static int s_checks;

#define CHECK(cond)                                                    \
  do {                                                                 \
    s_checks++;                                                        \
    if (!(cond)) {                                                     \
      s_failed++;                                                      \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
    }                                                                  \
  } while (0)

#define CHECK_STR(got, want)                                                                  \
  do {                                                                                        \
    s_checks++;                                                                               \
    if (strcmp((got), (want)) != 0) {                                                         \
      s_failed++;                                                                             \
      fprintf(stderr, "%s:%d: \"%s\", not \"%s\"\n", __FILE__, __LINE__, (got), (want));      \
    }                                                                                         \
  } while (0)

// ------------------------------------------------------------------ stubs

uint64_t core_uptime_ms(void) { return 1000; }

// The slot owner: records the target each call names.
static struct {
  bool refuse;                 // fw_slot_begin() refuses
  bool refuse_write;           // fw_slot_write_at() refuses
  bool refused_image;          // fw_slot_refused_image()
  int begins;
  fw_image_target_t begin_target;
  uint32_t begin_size;
  uint32_t gen;
  fw_image_target_t check_target;
  fw_slot_check_done_fn check_done;
  int stages;
  fw_image_target_t stage_target;
  int reports;
  fw_image_target_t report_target;
  float report_version;
} slot;

bool fw_slot_begin(fw_image_target_t target, uint32_t image_size)
{
  slot.begins++;
  slot.begin_target = target;
  slot.begin_size = image_size;
  if (slot.refuse) {
    return false;
  }
  slot.gen++;
  return true;
}
uint32_t fw_slot_generation(void) { return slot.gen; }
bool fw_slot_write_at(uint32_t offset, const uint8_t *buf, size_t len) { (void)offset; (void)buf; (void)len; return !slot.refuse_write; }
bool fw_slot_refused_image(void) { return slot.refused_image; }
bool fw_slot_read_at(uint32_t offset, uint8_t *buf, size_t len) { (void)offset; memset(buf, 0, len); return true; }
bool fw_slot_check_pending(void) { return false; }
bool fw_slot_check_start(fw_image_target_t target, float version, uint32_t size, uint32_t expect_crc,
                         fw_slot_check_done_fn done)
{
  (void)version;
  (void)size;
  (void)expect_crc;
  slot.check_target = target;
  slot.check_done = done;
  return true;
}
void fw_slot_stage_record(fw_image_target_t target, float version, uint32_t image_id, uint32_t size)
{
  (void)version;
  (void)image_id;
  (void)size;
  slot.stages++;
  slot.stage_target = target;
}
bool fw_slot_holds_staged(fw_image_target_t target, float version, uint32_t image_id)
{
  (void)target;
  (void)version;
  (void)image_id;
  return false;
}
void fw_slot_report_staged(fw_image_target_t target, float enrolled_version)
{
  slot.reports++;
  slot.report_target = target;
  slot.report_version = enrolled_version;
}

// TFTP: records the file asked for and keeps the sink for the test to drive.
static char s_tftp_name[TFTP_GET_FILENAME_MAX];
static const tftp_get_sink_t *s_tftp_sink;
static bool s_tftp_active;

bool tftp_get_start(const net_addr_t *server, const char *filename, uint8_t timeout_s, const tftp_get_sink_t *sink,
                    void *ctx)
{
  (void)server;
  (void)timeout_s;
  (void)ctx;
  (void)snprintf(s_tftp_name, sizeof s_tftp_name, "%s", filename);
  s_tftp_sink = sink;
  s_tftp_active = true;
  return true;
}
void tftp_get_abort(void) {}
bool tftp_get_active(void) { return s_tftp_active; }
void tftp_get_get_status(tftp_get_status_t *out)
{
  memset(out, 0, sizeof *out);
  (void)snprintf(out->filename, sizeof out->filename, "%s", s_tftp_name);
}

// The network and the gateway protocol, for the receiver.
static int s_udp_dummy;
static int s_udp_opens;
static uint16_t s_udp_port;
net_udp_t net_udp_open(uint16_t port, uint8_t hop_limit, net_udp_rx_cb_t rx_cb, void *ctx)
{
  (void)hop_limit;
  (void)rx_cb;
  (void)ctx;
  s_udp_opens++;
  s_udp_port = port;
  return (net_udp_t)&s_udp_dummy;
}
int net_udp_reopen(net_udp_t udp) { (void)udp; return 0; }
void net_udp_close(net_udp_t udp) { (void)udp; }
void node_proto_get_stats(node_proto_stats_t *stats) { memset(stats, 0, sizeof *stats); }

// -------------------------------------------------------------- the table

static fw_base_props_t *W;

// The base code's file name, as it wrote it: target 2 is coproc, any other main.
static void base_filename(char *buf, size_t size, uint8_t target, float version)
{
  int tenths = (int)lroundf(version * 10.0f);
  (void)snprintf(buf, size, "%s-v%d_%d.gbl", target == 2 ? "coproc" : "main", tenths / 10, tenths % 10);
}

static void test_table(void)
{
  CHECK(fw_target_count == 2);

  const fw_target_t *main_t = &fw_targets[0];
  CHECK(main_t->target == 1 && FW_IMAGE_MAIN == 1);
  CHECK(main_t->apply == FW_APPLY_SELF);
  CHECK_STR(main_t->name, "main");
  CHECK_STR(main_t->tag, "Main");
  CHECK_STR(main_t->file_prefix, "main");
  CHECK(main_t->goal == offsetof(fw_base_props_t, fwMainSet));
  CHECK(main_t->cur == offsetof(fw_base_props_t, fwMainCur));
  CHECK(main_t->pct == offsetof(fw_base_props_t, fwMainPct));
  CHECK(main_t->sta == offsetof(fw_base_props_t, fwMainSta));
  CHECK(main_t->err == offsetof(fw_base_props_t, fwMainErr));
  CHECK(main_t->arm == offsetof(fw_base_props_t, fwMainArm));
  CHECK(main_t->cmt == offsetof(fw_base_props_t, fwMainCmt));

  const fw_target_t *coproc_t = &fw_targets[1];
  CHECK(coproc_t->target == 2 && FW_IMAGE_COPROC == 2);
  CHECK(coproc_t->apply == FW_APPLY_FED);
  CHECK_STR(coproc_t->name, "coproc");
  CHECK_STR(coproc_t->tag, "Coproc");
  CHECK_STR(coproc_t->file_prefix, "coproc");
  CHECK(coproc_t->goal == offsetof(fw_base_props_t, fwCoprocSet));
  CHECK(coproc_t->cur == offsetof(fw_base_props_t, fwCoprocCur));
  CHECK(coproc_t->pct == offsetof(fw_base_props_t, fwCoprocPct));
  CHECK(coproc_t->sta == offsetof(fw_base_props_t, fwCoprocSta));
  CHECK(coproc_t->err == offsetof(fw_base_props_t, fwCoprocErr));
  CHECK(coproc_t->arm == FW_PROP_NONE && coproc_t->cmt == FW_PROP_NONE);

  // The core's own bytes, which no table entry takes.
  CHECK(FW_IMAGE_APP == 3 && FW_IMAGE_DATA == 4);
  CHECK(fw_target_find(FW_IMAGE_APP) == NULL && fw_target_find(FW_IMAGE_DATA) == NULL);
  CHECK(fw_target_find(1) == main_t && fw_target_find(2) == coproc_t && fw_target_find(0) == NULL);
  CHECK(fw_target_applied(FW_APPLY_SELF) == main_t && fw_target_applied(FW_APPLY_FED) == coproc_t);

  // The props resolve to the generated struct's own fields.
  fw_target_props_t p = fw_target_props(main_t, W);
  CHECK(p.goal == &W->fwMainSet && p.cur == &W->fwMainCur && p.pct == &W->fwMainPct && p.sta == &W->fwMainSta &&
        p.err == &W->fwMainErr && p.arm == &W->fwMainArm && p.cmt == &W->fwMainCmt);
  p = fw_target_props(coproc_t, W);
  CHECK(p.goal == &W->fwCoprocSet && p.cur == &W->fwCoprocCur && p.pct == &W->fwCoprocPct && p.sta == &W->fwCoprocSta &&
        p.err == &W->fwCoprocErr && p.arm == NULL && p.cmt == NULL);

  // The log record's sources (shared/log_record.py SRC_CORE, SRC_COPROC, SRC_APP).
  CHECK(LOG_SRC_CORE == 0 && LOG_SRC_COPROC == 1 && LOG_SRC_APP == 2);
}

// ------------------------------------------------------------- file names

static void test_filenames(void)
{
  char got[TFTP_GET_FILENAME_MAX], want[TFTP_GET_FILENAME_MAX];
  fw_fetch_filename(got, sizeof got, FW_IMAGE_MAIN, 0.6f);
  CHECK_STR(got, "main-v0_6.gbl");
  fw_fetch_filename(got, sizeof got, FW_IMAGE_COPROC, 0.4f);
  CHECK_STR(got, "coproc-v0_4.gbl");
  fw_fetch_filename(got, sizeof got, FW_IMAGE_MAIN, 12.3f);
  CHECK_STR(got, "main-v12_3.gbl");
  fw_fetch_filename(got, sizeof got, FW_IMAGE_COPROC, 1.0f);
  CHECK_STR(got, "coproc-v1_0.gbl");

  static const float versions[] = { 0.1f, 0.2f, 0.4f, 0.6f, 0.9f, 1.0f, 1.25f, 2.5f, 9.9f, 12.3f, 99.9f };
  for (uint8_t i = 0; i < fw_target_count; i++) {
    for (size_t v = 0; v < sizeof versions / sizeof versions[0]; v++) {
      fw_fetch_filename(got, sizeof got, fw_targets[i].target, versions[v]);
      base_filename(want, sizeof want, fw_targets[i].target, versions[v]);
      CHECK_STR(got, want);
    }
  }
  // The reference table sets no extension: every file is .gbl.
  for (uint8_t i = 0; i < fw_target_count; i++) {
    CHECK(fw_targets[i].file_ext == NULL);
  }
  // A port whose images are not .gbl names their extension.
  const fw_target_t bin = { .target = FW_IMAGE_MAIN, .file_prefix = "main", .file_ext = "bin" };
  target_filename(got, sizeof got, &bin, 0.6f);
  CHECK_STR(got, "main-v0_6.bin");
  const fw_target_t gbl = { .target = FW_IMAGE_MAIN, .file_prefix = "main" };
  target_filename(got, sizeof got, &gbl, 12.3f);
  CHECK_STR(got, "main-v12_3.gbl");

  // A byte the board does not take names no file, and starts no fetch.
  fw_fetch_filename(got, sizeof got, (fw_image_target_t)5, 0.6f);
  CHECK_STR(got, "");
  net_addr_t gw = { 0 };
  CHECK(!fw_fetch_start((fw_image_target_t)5, 0.6f, &gw, NULL));
}

// ---------------------------------------------------------------- fetches

static fw_fetch_result_t s_fetch_result;
static int s_fetch_dones;
static void fetch_done(fw_fetch_result_t r)
{
  s_fetch_result = r;
  s_fetch_dones++;
}

// A fetch of each target asks for its file, begins the slot with its byte,
// reports progress on its own pct and no other, and checks and stages with
// its byte.
static void test_fetch(void)
{
  static const char *const names[] = { "main-v0_6.gbl", "coproc-v0_6.gbl" };
  int32_t *pcts[] = { &W->fwMainPct, &W->fwCoprocPct };
  net_addr_t gw = { 0 };
  uint8_t block[500] = { 0 };

  for (uint8_t i = 0; i < fw_target_count; i++) {
    fw_image_target_t target = fw_targets[i].target;
    memset(&slot, 0, sizeof slot);
    W->fwMainPct = W->fwCoprocPct = -7;
    s_tftp_active = false;
    s_fetch_dones = 0;

    CHECK(fw_fetch_start(target, 0.6f, &gw, fetch_done));
    CHECK_STR(s_tftp_name, names[i]);
    CHECK(s_tftp_sink->on_start(1000, NULL));
    CHECK(slot.begins == 1 && slot.begin_target == target && slot.begin_size == 1000);
    CHECK(s_tftp_sink->on_block(0, block, sizeof block, false, NULL));
    CHECK(*pcts[i] == 50 && *pcts[1 - i] == -7);
    CHECK(s_tftp_sink->on_block(500, block, sizeof block, true, NULL));
    CHECK(*pcts[i] == 99 && *pcts[1 - i] == -7);
    s_tftp_active = false;
    s_tftp_sink->on_done(TFTP_GET_OK, NULL);
    CHECK(slot.check_target == target && slot.check_done != NULL);
    slot.check_done(FW_SLOT_CHECK_ARMED);
    CHECK(slot.stages == 1 && slot.stage_target == target);
    CHECK(s_fetch_dones == 1 && s_fetch_result == FW_FETCH_OK);
  }

  // A bundle's progress is the core's own, on neither target's property.
  memset(&slot, 0, sizeof slot);
  W->fwMainPct = W->fwCoprocPct = -7;
  CHECK(fw_fetch_start_file(FW_IMAGE_APP, "envsensor-1.0.sfpk", 0.0f, &gw, fetch_done));
  CHECK_STR(s_tftp_name, "envsensor-1.0.sfpk");
  CHECK(s_tftp_sink->on_start(1000, NULL) && slot.begin_target == FW_IMAGE_APP);
  CHECK(s_tftp_sink->on_block(0, block, sizeof block, false, NULL));
  CHECK(fw_fetch_app_pct() == 50 && W->fwMainPct == -7 && W->fwCoprocPct == -7);
  s_tftp_active = false;
  s_tftp_sink->on_done(TFTP_GET_NOT_FOUND, NULL);

  // So is one in transit's, though no table names its target.
  memset(&slot, 0, sizeof slot);
  CHECK(fw_fetch_start_file(FW_IMAGE_APP_Z, "envsensor-1.0.fpz", 0.0f, &gw, fetch_done));
  CHECK_STR(s_tftp_name, "envsensor-1.0.fpz");
  CHECK(s_tftp_sink->on_start(1000, NULL) && slot.begin_target == FW_IMAGE_APP_Z);
  CHECK(s_tftp_sink->on_block(0, block, sizeof block, false, NULL));
  CHECK(fw_fetch_app_pct() == 50 && W->fwMainPct == -7 && W->fwCoprocPct == -7);
  s_tftp_active = false;
  s_tftp_sink->on_done(TFTP_GET_NOT_FOUND, NULL);

  // The slot refusing the image itself, at its begin or its first block, is
  // REFUSED; a slot that is busy, or a write that fails, is SLOT.
  static const struct {
    bool at_begin;
    bool image;
    fw_fetch_result_t want;
  } refusals[] = {
    { true, true, FW_FETCH_REFUSED },
    { true, false, FW_FETCH_SLOT },
    { false, true, FW_FETCH_REFUSED },
    { false, false, FW_FETCH_SLOT },
  };
  for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
    memset(&slot, 0, sizeof slot);
    s_fetch_dones = 0;
    CHECK(fw_fetch_start_file(FW_IMAGE_APP_Z, "envsensor-1.0.fpz", 0.0f, &gw, fetch_done));
    slot.refuse = refusals[i].at_begin;
    slot.refuse_write = !refusals[i].at_begin;
    slot.refused_image = refusals[i].image;
    if (refusals[i].at_begin) {
      CHECK(!s_tftp_sink->on_start(1000, NULL));
    } else {
      CHECK(s_tftp_sink->on_start(1000, NULL));
      CHECK(!s_tftp_sink->on_block(0, block, sizeof block, false, NULL));
    }
    s_tftp_active = false;
    s_tftp_sink->on_done(TFTP_GET_REFUSED, NULL);
    CHECK(s_fetch_dones == 1 && s_fetch_result == refusals[i].want);
  }
}

// --------------------------------------------------------------- multicast

#define FRAG 16u

static size_t mfota_datagram(uint8_t *out, uint8_t target, float version, uint16_t index)
{
  uint32_t vbits;
  memcpy(&vbits, &version, sizeof vbits);
  const uint32_t image_id = 0x12345678u, size = 2 * FRAG;
  uint8_t h[MFOTA_HDR_LEN] = {
    'F', (uint8_t)(MFOTA_PROTO << 4 | MFOTA_KIND_DATA), target,
    (uint8_t)(vbits >> 24), (uint8_t)(vbits >> 16), (uint8_t)(vbits >> 8), (uint8_t)vbits,
    (uint8_t)(image_id >> 24), (uint8_t)(image_id >> 16), (uint8_t)(image_id >> 8), (uint8_t)image_id,
    (uint8_t)(size >> 24), (uint8_t)(size >> 16), (uint8_t)(size >> 8), (uint8_t)size,
    0, FRAG, (uint8_t)(index >> 8), (uint8_t)index, 0, 1,
  };
  memcpy(out, h, sizeof h);
  memset(out + sizeof h, 0xA5, FRAG);
  return sizeof h + FRAG;
}

// Header byte 1 is matched against fwMainSet's enrollment and reports on
// fwMain*; byte 2 against fwCoprocSet's and fwCoproc*.
static void test_multicast(void)
{
  uint8_t pkt[MFOTA_HDR_LEN + FRAG];
  struct {
    int32_t *pct;
    fw_ota_state_t *sta;
    fw_ota_err_t *err;
  } words[] = { { &W->fwMainPct, &W->fwMainSta, &W->fwMainErr }, { &W->fwCoprocPct, &W->fwCoprocSta, &W->fwCoprocErr } };

  for (uint8_t i = 0; i < fw_target_count; i++) {
    uint8_t byte = (uint8_t)fw_targets[i].target;
    float enrolled[FW_TARGET_MAX] = { 0 };
    float wrong[FW_TARGET_MAX] = { 0 };
    enrolled[i] = 0.3f;
    wrong[1 - i] = 0.3f;   // the other target enrolled at the same version
    for (int k = 0; k < 2; k++) {
      *words[k].pct = -7;
      *words[k].sta = FW_OTA_IDLE;
      *words[k].err = FW_OTA_ERR_NONE;
    }

    mfota_asm_reset();
    memset(&slot, 0, sizeof slot);
    uint32_t rejected = mfota_asm_get_stats()->rejected;
    mfota_asm_datagram(pkt, mfota_datagram(pkt, byte, 0.3f, 0), wrong, 0);
    CHECK(mfota_asm_get_stats()->rejected == rejected + 1 && slot.begins == 0);

    slot.refuse = true;
    mfota_asm_datagram(pkt, mfota_datagram(pkt, byte, 0.3f, 0), enrolled, 0);
    CHECK(slot.begins == 1 && slot.begin_target == byte);
    CHECK(*words[i].sta == FW_OTA_ERROR && *words[i].err == FW_OTA_ERR_SLOT_BUSY && *words[i].pct == 0);
    CHECK(*words[1 - i].sta == FW_OTA_IDLE && *words[1 - i].pct == -7);

    slot.refuse = false;
    mfota_asm_datagram(pkt, mfota_datagram(pkt, byte, 0.3f, 0), enrolled, 0);
    CHECK(slot.begins == 2 && slot.begin_target == byte);
    CHECK(*words[i].pct == 50 && *words[1 - i].pct == -7);
    mfota_asm_datagram(pkt, mfota_datagram(pkt, byte, 0.3f, 1), enrolled, 0);
    CHECK(slot.check_target == byte);
    slot.check_done(FW_SLOT_CHECK_ARMED);
    CHECK(slot.stages == 1 && slot.stage_target == byte);
  }

  // Bytes the board does not take, 0 and 5, are dropped whatever is enrolled.
  float all[FW_TARGET_MAX] = { 0.3f, 0.3f };
  uint32_t rejected = mfota_asm_get_stats()->rejected;
  mfota_asm_datagram(pkt, mfota_datagram(pkt, 0, 0.3f, 0), all, 0);
  mfota_asm_datagram(pkt, mfota_datagram(pkt, 5, 0.3f, 0), all, 0);
  CHECK(mfota_asm_get_stats()->rejected == rejected + 2);
}

// --------------------------------------------------------------- receiver

// The receiver reads each target's enrollment from its goal property, reports
// a fed target's staged image against a new enrollment, and writes the lines
// the base code wrote.
static void test_receiver(void)
{
  mfota_rx_status_t st;
  W->fwMainSet = -0.3f;   /* NV-WRITE-OK: the test plays the gateway, whose goal this is */
  W->fwCoprocSet = 0.0f;    /* NV-WRITE-OK: the test plays the gateway, whose goal this is */
  memset(&slot, 0, sizeof slot);
  mfota_rx_tick();
  mfota_rx_get_status(&st);
  CHECK(st.enrolled && fw_version_eq(st.version[0], 0.3f) && st.version[1] == 0.0f);
  CHECK(st.open && s_udp_opens == 1 && s_udp_port == 2114);
  CHECK(slot.reports == 0);   // the main SoC's image is applied by its commit: nothing to report

  W->fwCoprocSet = -0.4f;   /* NV-WRITE-OK: the test plays the gateway, whose goal this is */
  mfota_rx_tick();
  mfota_rx_get_status(&st);
  CHECK(fw_version_eq(st.version[1], 0.4f));
  CHECK(slot.reports == 1 && slot.report_target == 2 && fw_version_eq(slot.report_version, 0.4f));

  // A download goal is no enrollment.
  W->fwMainSet = 0.6f;    /* NV-WRITE-OK: the test plays the gateway, whose goal this is */
  W->fwCoprocSet = 0.0f;    /* NV-WRITE-OK: the test plays the gateway, whose goal this is */
  mfota_rx_tick();
  mfota_rx_get_status(&st);
  CHECK(!st.enrolled && !st.open && st.version[0] == 0.0f && st.version[1] == 0.0f);
  CHECK(slot.reports == 1);

  // The lines, against the base code's formats.
  static const float from[][2] = { { 0.0f, 0.0f }, { 0.3f, 0.0f }, { 1.2f, 0.4f }, { 12.3f, 9.9f } };
  static const float to[][2] = { { 0.3f, 0.0f }, { 0.3f, 0.4f }, { 0.0f, 0.0f }, { 0.1f, 99.9f } };
  for (size_t k = 0; k < sizeof from / sizeof from[0]; k++) {
    char text[FW_TARGET_MAX * 32], got[256], want[256];
    versions_text(text, sizeof text, from[k], to[k]);
    (void)snprintf(got, sizeof got, "MFOTA: enrollment %sbundle %08lX -> %08lX\n", text, 0x1234ABCDul, 0ul);
    (void)snprintf(want, sizeof want, "MFOTA: enrollment Main %.1f -> %.1f, Coproc %.1f -> %.1f, bundle %08lX -> %08lX\n",
                   (double)from[k][0], (double)to[k][0], (double)from[k][1], (double)to[k][1], 0x1234ABCDul, 0ul);
    CHECK_STR(got, want);

    char text2[FW_TARGET_MAX * 16];
    versions_text(text2, sizeof text2, to[k], NULL);
    (void)snprintf(got, sizeof got, "MFOTA: enrolled (%sbundle %08lX), listening on port %u\n", text2, 0ul, 2114u);
    (void)snprintf(want, sizeof want, "MFOTA: enrolled (Main %.1f, Coproc %.1f, bundle %08lX), listening on port %u\n",
                   (double)to[k][0], (double)to[k][1], 0ul, 2114u);
    CHECK_STR(got, want);
  }
}

int main(void)
{
  W = features_get_node();
  test_table();
  test_filenames();
  test_fetch();
  test_multicast();
  test_receiver();
  printf("test_fw_target: %d checks, %d failed\n", s_checks, s_failed);
  return s_failed == 0 ? 0 : 1;
}
