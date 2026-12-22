// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The core's side of the data model (dm_core.h).

#include "dm_core.h"
#include "app.h"
#include "app_log.h"
#include "cli.h"
#include "data_model.h"
#include "device_config.h"
#include "features.h"
#include "float_text.h"
#include "log_ring.h"
#include "net_core.h"
#include "nv_mgr.h"
#include "nvm3_default.h"
#include "sl_hal_emu.h"
#include "vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// How often the core refreshes the node values it owns.
#define NODE_TICK_MS 1000


static uint8_t s_reply[COAP_RPC_RESPONSE_BUFFER_SIZE];

void dm_core_props_written(uint32_t mask)
{
  if (mask == 0) {
    return;
  }
  (void)commit_nv();
  vm_post_written(mask);
}

void dm_core_guards_pending(uint32_t mask)
{
  vm_post_validate(mask);
}

// The VM's latest verdict for each guard, (generation << 8) | code, 0 for
// none: written by the VM task, taken by AppMain. A later verdict replaces
// an earlier one not yet taken, which is stale anyway.
static uint32_t s_verdicts[DM_MAX_GUARDS];

static void apply_verdicts(void *arg)
{
  (void)arg;
  if (!data_model_lock(0)) {   // the application holds it (dm.batch()): shortly
    static app_sure_t s_later;
    post_event_sure_delayed(&s_later, apply_verdicts, NULL, 20);
    return;
  }
  for (int g = 0; g < DM_MAX_GUARDS; g++) {
    uint32_t v = __atomic_exchange_n(&s_verdicts[g], 0u, __ATOMIC_RELAXED);
    if (v != 0u) {
      (void)data_model_guard_verdict(g, v >> 8, (uint8_t)v);
    }
  }
  dm_core_props_written(data_model_take_written_mask());
  data_model_unlock();
}

void dm_core_guard_verdict(int guard, uint32_t generation, uint8_t code)
{
  if (guard < 0 || guard >= DM_MAX_GUARDS) {
    return;
  }
  __atomic_store_n(&s_verdicts[guard], ((generation & DM_GUARD_GEN_MASK) << 8) | code, __ATOMIC_RELAXED);
  static app_sure_t s_post;
  post_event_sure(&s_post, apply_verdicts, NULL);
}

// ------------------------------------------------------------------- dm

static const feature_set_t *set_named(const char *name)
{
  for (size_t i = 0; i < data_model_set_count(); i++) {
    const feature_set_t *fs = data_model_set_at(i);
    if (strcasecmp(fs->name, name) == 0) {
      return fs;
    }
  }
  return NULL;
}

static const prop_descriptor_t *prop_named(const feature_set_t *fs, const char *name)
{
  char *end;
  long key = strtol(name, &end, 0);
  if (*end == '\0') {
    return data_model_find_prop(fs, key);
  }
  for (size_t i = 0; i < fs->prop_count; i++) {
    if (strcasecmp(fs->props[i].cbor_name, name) == 0) {
      return &fs->props[i];
    }
  }
  return NULL;
}

static void print_value(const feature_set_t *fs, const prop_descriptor_t *p)
{
  const void *v = data_model_value(fs, p);
  switch (p->type) {
    case PROP_TYPE_BOOL:   printf("%s", *(const bool *)v ? "true" : "false"); break;
    case PROP_TYPE_UINT8:  printf("%u", *(const uint8_t *)v); break;
    case PROP_TYPE_UINT16: printf("%u", *(const uint16_t *)v); break;
    case PROP_TYPE_UINT32: printf("%lu", (unsigned long)*(const uint32_t *)v); break;
    case PROP_TYPE_INT32:  printf("%ld", (long)*(const int32_t *)v); break;
    case PROP_TYPE_UINT64: printf("0x%llx", (unsigned long long)*(const uint64_t *)v); break;
    case PROP_TYPE_INT64:  printf("%lld", (long long)*(const int64_t *)v); break;
    case PROP_TYPE_FLOAT:  printf("%.3f", (double)*(const float *)v); break;
    case PROP_TYPE_TEXT:   printf("\"%.*s\"", (int)p->array_count, (const char *)v); break;
    default: {
      uint32_t n = data_model_array_len(fs, p);
      printf("[%lu of %u]", (unsigned long)n, p->array_count);
      for (uint32_t i = 0; i < n && i < 8; i++) {
        if (p->type == PROP_TYPE_FLOAT_ARRAY) {
          printf(" %.2f", (double)((const float *)v)[i]);
        } else if (p->type == PROP_TYPE_UINT64_ARRAY) {
          printf(" 0x%llx", (unsigned long long)((const uint64_t *)v)[i]);
        } else {
          printf(" %u", ((const uint8_t *)v)[i]);
        }
      }
      if (n > 8) {
        printf(" ...");
      }
    }
  }
}

static const char *access_str(uint8_t a)
{
  if (a & PROP_ACCESS_NV) {
    return "rw-nv";
  }
  if ((a & PROP_ACCESS_RW) == PROP_ACCESS_RW) {
    return "rw";
  }
  return (a & PROP_ACCESS_VOLATILE) ? "ro-vol" : "ro";
}

static void dm_list(void)
{
  uint32_t enabled = features_get_enabled_mask();
  dm_stats_t st;
  data_model_stats(&st);
  printf("\r\nset      key bit  enabled  owner  props  bytes  schema");
  for (size_t i = 0; i < data_model_set_count(); i++) {
    const feature_set_t *fs = data_model_set_at(i);
    unsigned bit = (unsigned)__builtin_ctz(fs->feature_bit);
    const char *owner = data_model_is_compiled(fs) ? (data_model_app_owns(fs) ? "app*" : "core") : "app";
    printf("\r\n%-8s %3d %3u  %-7s  %-5s  %5u  %5u  ", fs->name, fs->cbor_key, bit,
           (enabled & fs->feature_bit) ? "yes" : "no", owner, (unsigned)fs->prop_count,
           (unsigned)fs->data_size);
    if (data_model_is_compiled(fs)) {
      printf("compiled");
    } else {
      printf("%08lx", (unsigned long)data_model_schema_hash(fs));
    }
  }
  printf("\r\npool %u of %u bytes; snapshot %s; app* = a core set the application took over",
         (unsigned)st.pool_used, (unsigned)DM_POOL_SIZE, st.snapshot_valid ? "valid" : "invalid (next get is full)");
  printf("\r\nlock held over %u ms %lu times, longest %lu ms", (unsigned)DM_LONG_HOLD_MS,
         (unsigned long)st.long_holds, (unsigned long)st.longest_hold_ms);
}

static void dm_show(const feature_set_t *fs)
{
  for (size_t i = 0; i < fs->prop_count; i++) {
    const prop_descriptor_t *p = &fs->props[i];
    printf("\r\n  %3d %-16s %-6s ", p->cbor_key, p->cbor_name, access_str(p->access));
    print_value(fs, p);
  }
}

static void dm_show_prop(const feature_set_t *fs, const prop_descriptor_t *p)
{
  printf("\r\n%s.%s = ", fs->name, p->cbor_name);
  print_value(fs, p);
}

static bool parse_bool(const char *text, bool *out)
{
  static const char *const truths[] = { "true", "1", "on", "yes" };
  static const char *const falsehoods[] = { "false", "0", "off", "no" };
  for (size_t i = 0; i < sizeof truths / sizeof truths[0]; i++) {
    if (strcasecmp(text, truths[i]) == 0) {
      *out = true;
      return true;
    }
    if (strcasecmp(text, falsehoods[i]) == 0) {
      *out = false;
      return true;
    }
  }
  return false;
}

// What a gateway poll would do with one desired value: the same CBOR, through
// the same decode, then the same commit and notification.
static bool dm_write(const feature_set_t *fs, const prop_descriptor_t *p, const char *text)
{
  uint8_t buf[96];
  QCBOREncodeContext e;
  QCBOREncode_Init(&e, (UsefulBuf){ buf, sizeof buf });
  QCBOREncode_OpenArray(&e);
  QCBOREncode_OpenMap(&e);
  QCBOREncode_OpenMapInMapN(&e, fs->cbor_key);
  char *end = (char *)text + strlen(text);
  switch (p->type) {
    case PROP_TYPE_BOOL: {
      bool b;
      if (!parse_bool(text, &b)) {
        printf("\r\nnot a bool: %s (true/false, 1/0, on/off, yes/no)", text);
        return false;
      }
      QCBOREncode_AddBoolToMapN(&e, p->cbor_key, b);
      break;
    }
    case PROP_TYPE_FLOAT: {
      float f;
      if (!float_text_parse(text, &f)) {
        printf("\r\nnot a float: %s (a decimal such as 21.5, -0.25 or 1e-3)", text);
        return false;
      }
      QCBOREncode_AddFloatToMapN(&e, p->cbor_key, f);
      break;
    }
    case PROP_TYPE_UINT64:
      QCBOREncode_AddUInt64ToMapN(&e, p->cbor_key, strtoull(text, &end, 0));
      break;
    case PROP_TYPE_UINT8: case PROP_TYPE_UINT16: case PROP_TYPE_UINT32:
    case PROP_TYPE_INT32: case PROP_TYPE_INT64:
      QCBOREncode_AddInt64ToMapN(&e, p->cbor_key, strtoll(text, &end, 0));
      break;
    case PROP_TYPE_TEXT:
      // "" (the two characters) writes the empty string.
      QCBOREncode_AddSZStringToMapN(&e, p->cbor_key, strcmp(text, "\"\"") == 0 ? "" : text);
      break;
    default:
      printf("\r\n%s.%s is an array, which the gateway protocol does not write", fs->name, p->cbor_name);
      return false;
  }
  if (*end != '\0') {
    printf("\r\nnot a value: %s", text);
    return false;
  }
  QCBOREncode_CloseMap(&e);
  QCBOREncode_CloseMap(&e);
  QCBOREncode_CloseArray(&e);
  UsefulBufC args;
  if (QCBOREncode_Finish(&e, &args) != QCBOR_SUCCESS) {
    return false;
  }
  QCBORDecodeContext d;
  QCBORDecode_Init(&d, args, QCBOR_DECODE_MODE_NORMAL);
  uint64_t targeted[DM_MAX_SETS];
  int rc = data_model_process_args(&d, targeted);
  uint32_t written = data_model_take_written_mask();
  uint32_t ask = data_model_take_guard_mask();
  if (ask != 0) {
    dm_core_guards_pending(ask);   // whatever else the write came to
  }
  if (rc == 0 && ask != 0) {
    printf("\r\nheld for the application's check");
    return true;
  }
  if (rc != 0 || written == 0) {
    printf("\r\nnot written: see the log");
    return false;
  }
  dm_core_props_written(written);
  dm_show_prop(fs, p);
  return true;
}

static void dm_fget(void)
{
  rpc_reply_t r = data_model_build_fget_reply((UsefulBuf){ s_reply, sizeof s_reply });
  if (r.code != RPC_CODE_CONTENT) {
    printf("\r\nfget failed: code 0x%02x", r.code);
    return;
  }
  printf("\r\nfget: %u bytes of CBOR, sets", (unsigned)r.body.len);
  for (size_t i = 0; i < NODE_MAX_FEATURE_SETS && features_get_node()->featSets[i]; i++) {
    printf(" %u", features_get_node()->featSets[i]);
  }
  const uint8_t *b = r.body.ptr;
  for (size_t i = 0; i < r.body.len; i++) {
    printf("%s%02x", (i % 32) == 0 ? "\r\n  " : "", b[i]);
  }
}

#define DM_USAGE "dm | dm <set> [<prop> [<value>]] | dm fget"

// dm                       the sets present
// dm <set>                 every property of one set
// dm <set> <prop>          one property
// dm <set> <prop> <value>  write it, as a gateway poll would
// dm fget                  a full report as CBOR hex
static void cmd_dm(int argc, char *argv[])
{
  if (argc > 4) {
    printf("\r\n" DM_USAGE);
    return;
  }
  if (!data_model_lock(0)) {   // AppMain does not wait out an application's dm.batch()
    printf(DM_CORE_BUSY_REPLY);
    return;
  }
  // Formatted into a buffer under the lock and printed once it is released,
  // so a gateway poll is not refused while the console drains.
  static char out[2048];
  cli_buffer_begin(out, sizeof out);
  const feature_set_t *fs = argc >= 2 ? set_named(argv[1]) : NULL;
  const prop_descriptor_t *p = (fs != NULL && argc >= 3) ? prop_named(fs, argv[2]) : NULL;
  if (argc == 1) {
    dm_list();
    printf("\r\n" DM_USAGE);
  } else if (argc == 2 && strcmp(argv[1], "fget") == 0) {
    dm_fget();
  } else if (fs == NULL) {
    printf("\r\nno set %s present (dm lists them)", argv[1]);
  } else if (argc == 2) {
    dm_show(fs);
  } else if (p == NULL) {
    printf("\r\n%s has no property %s (dm %s lists them)", fs->name, argv[2], fs->name);
  } else if (argc == 3) {
    dm_show_prop(fs, p);
  } else if (!PROP_IS_WRITABLE(p->access)) {
    printf("\r\n%s.%s is read-only", fs->name, p->cbor_name);
  } else {
    (void)dm_write(fs, p, argv[3]);
  }
  data_model_unlock();
  cli_buffer_end();
}

// -------------------------------------------------------------- features

// Read-only: the core decides every compiled set (dm_core_init()), and an
// application's sets take no bit (TheoryOfOps.md 5.3), so there is no mask
// for anyone to set.
static void cmd_features(int argc, char *argv[])
{
  (void)argv;
  if (argc >= 2) {
    printf("\r\nfeatures: the core enables its sets itself; nothing to set");
    return;
  }
  if (!data_model_lock(0)) {   // AppMain does not wait out an application's dm.batch()
    printf(DM_CORE_BUSY_REPLY);
    return;
  }
  uint32_t enabled = features_get_enabled_mask();
  printf("\r\nfeature mask 0x%lx", (unsigned long)enabled);
  for (size_t i = 0; i < data_model_set_count(); i++) {
    const feature_set_t *fs = data_model_set_at(i);
    if (data_model_is_compiled(fs)) {
      printf("\r\n  [%c] %-8s key %3d  bit %2u  core", (enabled & fs->feature_bit) ? 'x' : ' ', fs->name,
             fs->cbor_key, (unsigned)__builtin_ctz(fs->feature_bit));
    } else {
      printf("\r\n  [x] %-8s key %3d          registered", fs->name, fs->cbor_key);
    }
  }
  data_model_unlock();
}

// ------------------------------------------------ an application's core sets

static uint32_t s_core_mask;   // the sets the core enables itself (dm_core_init())

bool dm_core_required_mask(const char *const *names, size_t n, uint32_t *mask, char *why, size_t why_size)
{
  size_t model_count;
  const feature_set_info_t *model = features_get_model(&model_count);
  *mask = 0;
  for (size_t i = 0; i < n; i++) {
    bool found = false;
    for (size_t j = 0; j < model_count && !found; j++) {
      if (strcmp(model[j].name, names[i]) == 0) {
        *mask |= model[j].feature_bit;
        found = true;
      }
    }
    if (!found) {
      (void)snprintf(why, why_size, "needs core set %s, which this core does not have", names[i]);
      return false;
    }
  }
  return true;
}

void dm_core_require(uint32_t required)
{
  uint32_t enabled = s_core_mask | required;
  if (enabled != features_get_enabled_mask()) {
    features_set_enabled_mask(enabled);
    data_model_refresh_enabled();
  }
}

// ----------------------------------------------------------- node upkeep

// The node values the core measures. A tick that finds the application
// holding the data model skips: the next one is a second away.
static void node_tick(void *arg)
{
  (void)arg;
  if (!data_model_lock(0)) {
    return;
  }
  node_properties_t *w = features_get_node();
  w->uptime = (uint32_t)(get_system_time_ms() / 1000U);
  w->sysTmp = sl_hal_emu_get_temperature();
  w->logSeq = log_ring_seq();   // a second stale at most: the gateway reads on from its cursor
  w->utcSync = net_core_utc_synced();
  // A guarded write the application has not answered for 2 s is refused
  // busy: checked here, so within a second after that.
  data_model_guard_tick(get_system_time_ms());
  data_model_unlock();
}

// ------------------------------------------------------------------ init

void dm_core_init(uint32_t core_sets)
{
  // The core's own sets, whatever feature mask NV holds: a stored mask record
  // is deleted, since it means nothing here (an application's required sets
  // come from its bundle).
  if (nvm3_deleteObject(nvm3_defaultHandle, NV_KEY_FEATURE_MASK) == ECODE_NVM3_OK) {
    app_log_info("Feature mask: the stored mask is no longer used; deleted\n");
  }
  s_core_mask = CFG_FEATURE_SETS | features_get_always_on_mask() | core_sets;
  features_set_enabled_mask(s_core_mask);
  data_model_init();
  (void)restore_nv();
  // No application measures the battery until one takes pwr over (5.1).
  features_get_pwr()->batSoc = PWR_BATSOC_NOT_MEASURED;

  if (register_periodic_event(node_tick, NODE_TICK_MS) == NULL) {
    core_log(APP_LOG_LEVEL_ERROR, "ERROR: the node tick did not start\n");
  }

  cli_register("dm", cmd_dm, "dm [<set> [<prop> [<value>]] | fget]");
  cli_register("features", cmd_features, "feature sets");
}
