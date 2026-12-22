// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The nodescale package: nodescale.sys, nodescale.led, nodescale.cli (TheoryOfOps.md 5.10);
// nodescale.dm is modnodescale_dm.c, nodescale.ble modnodescale_ble.c, nodescale.port modnodescale_port.c, nodescale.nv modnodescale_nv.c,
// nodescale.net modnodescale_net.c.
//
// Natives never block AppMain and never touch its state directly: what AppMain
// owns (the LED, the CLI's prompt) is reached by posting to its event queue.

#include <stdio.h>
#include <string.h>

#include "py/compile.h"
#include "py/lexer.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/parse.h"
#include "py/objint.h"
#include "py/objstr.h"
#include "py/builtin.h"
#include "py/runtime.h"
#include "py/smallint.h"

#include "app.h"
#include "em_system_generic.h"
#include "app_log.h"
#include "cli.h"
#include "led_mgr.h"
#include "log_ring.h"
#include "core_port.h"
#include "net_core.h"
#include "reset.h"
#include "nodescale_int.h"
#include "utc_s.h"
#include "modnodescale.h"
#include "build_id.h"
#include "vm.h"

// The application's CLI handlers, by cli.c slot. A root pointer, so the GC
// keeps them; mp_init() clears it with the rest of the VM state.
MP_REGISTER_ROOT_POINTER(mp_obj_t nodescale_cli_handlers[CLI_PY_MAX]);

// ------------------------------------------------------------------- sys

static bool s_ready;

// ready(): the application is up. After a bundle install it starts the
// trial's quiet window (5.8, 6.3), at whose end the new directory becomes
// the active one.
static mp_obj_t sys_ready(void)
{
  if (!s_ready) {
    s_ready = true;
    modnodescale_bundle_ready();
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_ready_obj, sys_ready);

mp_obj_t nodescale_int64(int64_t v)
{
  if (v >= MP_SMALL_INT_MIN && v <= MP_SMALL_INT_MAX) {
    return MP_OBJ_NEW_SMALL_INT((mp_int_t)v);
  }
  return mp_obj_new_int_from_ll(v);
}

mp_obj_t nodescale_uint64(uint64_t v)
{
  if (v <= (uint64_t)MP_SMALL_INT_MAX) {
    return MP_OBJ_NEW_SMALL_INT((mp_int_t)v);
  }
  return mp_obj_new_int_from_ull(v);
}

static mp_obj_t sys_uptime_ms(void)
{
  return nodescale_uint64(get_system_time_ms());
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_uptime_ms_obj, sys_uptime_ms);

static mp_obj_t sys_reset_cause(void)
{
  char buf[96];
  reset_cause_str(buf, sizeof(buf));
  return mp_obj_new_str(buf, strlen(buf));
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_reset_cause_obj, sys_reset_cause);

static mp_obj_t sys_versions(void)
{
  mp_obj_t d = mp_obj_new_dict(2);
  char core[64];   // `"NodeScale core "` (15), a commit (15 at most), ", built " (8), a time (20)
  (void)snprintf(core, sizeof core, "NodeScale core %s, built %s", build_id_commit, build_id_time);
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_core), mp_obj_new_str(core, strlen(core)));
  const char *mpy = vm_version();
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_micropython), mp_obj_new_str(mpy, strlen(mpy)));
  return d;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_versions_obj, sys_versions);

static mp_obj_t sys_restart_app(void)
{
  vm_restart();
  mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);   // abort now
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_restart_app_obj, sys_restart_app);

// utc(): the gateway's clock, ms since 1970 UTC, synced from its
// advertisements (core/utc_sync.h); None until three consistent ones. time.time() reads the same clock (modtime_port.c).
static mp_obj_t sys_utc(void)
{
  uint64_t ms = net_core_utc_ms();
  return ms == 0 ? mp_const_none : nodescale_uint64(ms);
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_utc_obj, sys_utc);

// utc_s(): the same clock in whole seconds since 2026-01-01 00:00 UTC, a small
// int until 2060 (a long int after, never a wrap), so an application reading
// it allocates nothing; None until synced (utc_s.h).
_Static_assert(UTC_S_SMALL_MAX == MP_SMALL_INT_MAX && UTC_S_SMALL_MIN == MP_SMALL_INT_MIN,
               "utc_s.h's small-int bounds are the port's");
static mp_obj_t sys_utc_s(void)
{
  uint64_t ms = net_core_utc_ms();
  return utc_s_synced(ms) ? nodescale_int64(utc_s_of_ms(ms)) : mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_utc_s_obj, sys_utc_s);

// unique_id(): the main SoC's factory EUI-64, 8 bytes, most significant first.
// A read-only register, so any task may read it; on Wi-SUN it is also the
// node's identity to the gateway (on Thread it is the coprocessor's).
static mp_obj_t sys_unique_id(void)
{
  uint64_t uid = SYSTEM_GetUnique();
  uint8_t b[8];
  for (int i = 0; i < 8; i++) {
    b[i] = (uint8_t)(uid >> (56 - 8 * i));
  }
  return mp_obj_new_bytes(b, sizeof b);
}
static MP_DEFINE_CONST_FUN_OBJ_0(sys_unique_id_obj, sys_unique_id);

// An integer argument of a record: the value as a signed 64-bit integer,
// truncated as C would (a big int's low 64 bits).
static int64_t log_int(mp_obj_t o)
{
  if (mp_obj_is_small_int(o)) {
    return MP_OBJ_SMALL_INT_VALUE(o);
  }
  if (mp_obj_is_int(o)) {
    uint8_t b[8];
    mp_obj_int_to_bytes(o, sizeof b, b, false, true, false);
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | b[i];
    return (int64_t)v;
  }
  if (mp_obj_is_float(o)) {
    return (int64_t)mp_obj_get_float(o);   // '%d' % 2.7 is '2'
  }
  return mp_obj_get_int(o);   // a bool
}

// The record of an application's line (core/log_ring.h), its arguments taken
// in the format's order. The text was formatted first, so the arguments
// already fit the format: a wrong one raised there.
static void log_record(uint8_t level, const char *fmt, size_t fmt_len, size_t n_args, const mp_obj_t *args)
{
  log_rec_t rec;
  log_rec_begin(&rec, log_ring_token(fmt, fmt_len), level, LOG_SRC_APP, core_uptime_ms());
  if (n_args == 0) {
    log_rec_verbatim(&rec);
  }
  size_t i = 0;
  const char *p = fmt;
  log_conv_t c;
  char conv;
  while (n_args > 0 && (conv = log_fmt_next(&p, &c)) != '\0' && !rec.truncated) {
    if (c.star_width && i < n_args) log_rec_int(&rec, log_int(args[i++]));
    if (c.star_prec && i < n_args) log_rec_int(&rec, log_int(args[i++]));
    if (i >= n_args) {
      break;
    }
    mp_obj_t a = args[i++];
    switch (conv) {
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
        log_rec_float(&rec, (float)mp_obj_get_float(a));
        break;
      case 's': case 'r': {
        mp_obj_t text = conv == 'r' ? mp_call_function_1(MP_OBJ_FROM_PTR(&mp_builtin_repr_obj), a)
                                    : (mp_obj_is_str(a) ? a : mp_call_function_1(MP_OBJ_FROM_PTR(&mp_type_str), a));
        size_t len;
        const char *data = mp_obj_str_get_data(text, &len);
        log_rec_str(&rec, data, len);
        break;
      }
      case 'c':
        if (mp_obj_is_str(a)) {
          size_t len;
          const char *data = mp_obj_str_get_data(a, &len);
          log_rec_int(&rec, len > 0 ? (uint8_t)data[0] : 0);
        } else {
          log_rec_int(&rec, log_int(a));
        }
        break;
      default:   // d i u o x X
        log_rec_int(&rec, log_int(a));
        break;
    }
  }
  log_rec_commit(&rec);
}

// log(level, fmt, *args): app_log's levels, which number downward from
// CRITICAL (0) to DEBUG (4). Use the constants, never the numbers. The line
// is fmt % args, or fmt as it is with no arguments; at WARNING and above it
// is also a record in the tokenized log, its token the hash of fmt.
static mp_obj_t sys_log(size_t n_args, const mp_obj_t *args)
{
  mp_int_t level = mp_obj_get_int(args[0]);
  if (level < APP_LOG_LEVEL_CRITICAL || level > APP_LOG_LEVEL_DEBUG) {
    mp_raise_ValueError(MP_ERROR_TEXT("level"));
  }
  size_t fmt_len;
  const char *fmt = mp_obj_str_get_data(args[1], &fmt_len);
  mp_obj_t text = args[1];
  if (n_args > 2) {
    text = mp_binary_op(MP_BINARY_OP_MODULO, args[1], mp_obj_new_tuple(n_args - 2, args + 2));
  }
  app_log_level((uint8_t)level, "py: %s\n", mp_obj_str_get_str(text));
  if (level <= APP_LOG_LEVEL_WARNING) {
    log_record((uint8_t)level, fmt, fmt_len, n_args - 2, args + 2);
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(sys_log_obj, 2, MP_OBJ_FUN_ARGS_MAX, sys_log);

static const mp_rom_map_elem_t sys_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale_dot_sys) },
  { MP_ROM_QSTR(MP_QSTR_ready), MP_ROM_PTR(&sys_ready_obj) },
  { MP_ROM_QSTR(MP_QSTR_uptime_ms), MP_ROM_PTR(&sys_uptime_ms_obj) },
  { MP_ROM_QSTR(MP_QSTR_utc), MP_ROM_PTR(&sys_utc_obj) },
  { MP_ROM_QSTR(MP_QSTR_utc_s), MP_ROM_PTR(&sys_utc_s_obj) },
  { MP_ROM_QSTR(MP_QSTR_reset_cause), MP_ROM_PTR(&sys_reset_cause_obj) },
  { MP_ROM_QSTR(MP_QSTR_versions), MP_ROM_PTR(&sys_versions_obj) },
  { MP_ROM_QSTR(MP_QSTR_unique_id), MP_ROM_PTR(&sys_unique_id_obj) },
  { MP_ROM_QSTR(MP_QSTR_restart_app), MP_ROM_PTR(&sys_restart_app_obj) },
  { MP_ROM_QSTR(MP_QSTR_log), MP_ROM_PTR(&sys_log_obj) },
  { MP_ROM_QSTR(MP_QSTR_DEBUG), MP_ROM_INT(APP_LOG_LEVEL_DEBUG) },
  { MP_ROM_QSTR(MP_QSTR_INFO), MP_ROM_INT(APP_LOG_LEVEL_INFO) },
  { MP_ROM_QSTR(MP_QSTR_WARNING), MP_ROM_INT(APP_LOG_LEVEL_WARNING) },
  { MP_ROM_QSTR(MP_QSTR_ERROR), MP_ROM_INT(APP_LOG_LEVEL_ERROR) },
  { MP_ROM_QSTR(MP_QSTR_CRITICAL), MP_ROM_INT(APP_LOG_LEVEL_CRITICAL) },
};
static MP_DEFINE_CONST_DICT(sys_globals, sys_globals_table);

static const mp_obj_module_t nodescale_sys_module = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&sys_globals,
};

// ------------------------------------------------------------------- led

enum { LED_OK, LED_JOINING, LED_FAULT, LED_IDENTIFY, LED_CUSTOM };

// The states mapped onto the board's one LED. Each blinks, so the LED still
// shows the core's loop is alive (led_mgr.h); OK is the plain heartbeat.
static const uint16_t s_led_patterns[][2] = {
  [LED_OK]       = { LED_MGR_HEARTBEAT_ON_MS, LED_MGR_HEARTBEAT_OFF_MS },
  [LED_JOINING]  = { 500, 500 },
  [LED_FAULT]    = { 100, 100 },
  [LED_IDENTIFY] = { 250, 250 },
};
static uint16_t s_custom_on = 500;
static uint16_t s_custom_off = 500;

// The LED belongs to AppMain; the pattern travels packed in the event's arg.
static void led_apply(void *arg)
{
  uintptr_t p = (uintptr_t)arg;
  led_mgr_set_pattern((uint16_t)(p >> 16), (uint16_t)p);
}

static void led_post(uint16_t on_ms, uint16_t off_ms)
{
  static app_sure_t s_post;
  post_event_sure(&s_post, led_apply, (void *)(((uintptr_t)on_ms << 16) | off_ms));
}

static mp_obj_t led_indicate(mp_obj_t state_in)
{
  mp_int_t state = mp_obj_get_int(state_in);
  if (state == LED_CUSTOM) {
    led_post(s_custom_on, s_custom_off);
  } else if (state >= LED_OK && state < LED_CUSTOM) {
    led_post(s_led_patterns[state][0], s_led_patterns[state][1]);
  } else {
    mp_raise_ValueError(MP_ERROR_TEXT("state"));
  }
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(led_indicate_obj, led_indicate);

// pattern(ms_on, ms_off): the CUSTOM state's timing, 50 ms to 10 s each.
static mp_obj_t led_pattern(mp_obj_t on_in, mp_obj_t off_in)
{
  mp_int_t on = mp_obj_get_int(on_in);
  mp_int_t off = mp_obj_get_int(off_in);
  if (on < 50 || on > 10000 || off < 50 || off > 10000) {
    mp_raise_ValueError(MP_ERROR_TEXT("50 to 10000 ms"));
  }
  s_custom_on = (uint16_t)on;
  s_custom_off = (uint16_t)off;
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(led_pattern_obj, led_pattern);

static const mp_rom_map_elem_t led_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale_dot_led) },
  { MP_ROM_QSTR(MP_QSTR_indicate), MP_ROM_PTR(&led_indicate_obj) },
  { MP_ROM_QSTR(MP_QSTR_pattern), MP_ROM_PTR(&led_pattern_obj) },
  { MP_ROM_QSTR(MP_QSTR_OK), MP_ROM_INT(LED_OK) },
  { MP_ROM_QSTR(MP_QSTR_JOINING), MP_ROM_INT(LED_JOINING) },
  { MP_ROM_QSTR(MP_QSTR_FAULT), MP_ROM_INT(LED_FAULT) },
  { MP_ROM_QSTR(MP_QSTR_IDENTIFY), MP_ROM_INT(LED_IDENTIFY) },
  { MP_ROM_QSTR(MP_QSTR_CUSTOM), MP_ROM_INT(LED_CUSTOM) },
};
static MP_DEFINE_CONST_DICT(led_globals, led_globals_table);

static const mp_obj_module_t nodescale_led_module = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&led_globals,
};

// ------------------------------------------------------------------- cli

// register(name, handler, help=""): handler(line) runs in the VM when the
// command is typed; what it returns is the reply.
static mp_obj_t cli_register_fn(size_t n_args, const mp_obj_t *args)
{
  const char *name = mp_obj_str_get_str(args[0]);
  const char *help = n_args > 2 ? mp_obj_str_get_str(args[2]) : "";
  if (!mp_obj_is_callable(args[1])) {
    mp_raise_TypeError(MP_ERROR_TEXT("handler must be callable"));
  }
  int slot = cli_py_register(name, help);
  if (slot < 0) {
    mp_raise_ValueError(MP_ERROR_TEXT("name taken, too long, or too many commands"));
  }
  MP_STATE_PORT(nodescale_cli_handlers)[slot] = args[1];
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(cli_register_obj, 2, 3, cli_register_fn);

// Scheduled by modnodescale_cli_post(): (slot, seq, line). An exception in the
// handler is the reply, and the application keeps running (5.8).
static mp_obj_t cli_run(mp_obj_t arg)
{
  mp_obj_t *item;
  mp_obj_get_array_fixed_n(arg, 3, &item);
  mp_obj_t handler = MP_STATE_PORT(nodescale_cli_handlers)[MP_OBJ_SMALL_INT_VALUE(item[0])];
  vstr_t reply;
  vstr_init(&reply, 64);
  mp_print_t print;
  vstr_init_print(&reply, 64, &print);
  nlr_buf_t nlr;
  if (nlr_push(&nlr) == 0) {
    mp_obj_t res = mp_call_function_1(handler, item[2]);
    if (res != mp_const_none) {
      mp_obj_print_helper(&print, res, PRINT_STR);
    }
    nlr_pop();
  } else {
    mp_obj_print_exception(&print, MP_OBJ_FROM_PTR(nlr.ret_val));
  }
  cli_reply((uint32_t)mp_obj_get_int_truncated(item[1]), vstr_null_terminated_str(&reply));
  vstr_clear(&reply);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(cli_run_obj, cli_run);

// Scheduled by modnodescale_cli_post() for `py <statement>` (5.9): (seq, source).
// Compiled as the REPL compiles a line, so an expression prints its repr, and
// run in __main__'s namespace whatever module the scheduler interrupted, so a
// name it binds stays for the next (a bundle's globals are app_main's, 5.9).
// What it prints is the reply. It runs between the application's own steps,
// as any callback does: the application and its other callbacks wait until it
// ends, and the heartbeat interrupts one that never yields (5.8 item 3).
static mp_obj_t exec_run(mp_obj_t arg)
{
  mp_obj_t *item;
  mp_obj_get_array_fixed_n(arg, 2, &item);
  uint32_t seq = (uint32_t)mp_obj_get_int_truncated(item[0]);
  char *out = m_new_maybe(char, CLI_REPLY_MAX);
  if (out == NULL) {
    cli_reply(seq, "MemoryError: no room for the reply");
    return mp_const_none;
  }
  mp_obj_dict_t *globals = mp_globals_get();
  mp_obj_dict_t *locals = mp_locals_get();
  mp_globals_set(&MP_STATE_VM(dict_main));
  mp_locals_set(&MP_STATE_VM(dict_main));
  mp_hal_stdout_capture(out, CLI_REPLY_MAX);
  nlr_buf_t nlr;
  if (nlr_push(&nlr) == 0) {
    size_t len;
    const char *src = mp_obj_str_get_data(item[1], &len);
    mp_lexer_t *lex = mp_lexer_new_from_str_len(MP_QSTR__lt_stdin_gt_, src, len, 0);
    qstr source_name = lex->source_name;
    mp_parse_tree_t tree = mp_parse(lex, MP_PARSE_SINGLE_INPUT);
    mp_call_function_0(mp_compile(&tree, source_name, true));
    nlr_pop();
  } else {
    mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
  }
  mp_hal_stdout_capture(NULL, 0);
  mp_globals_set(globals);
  mp_locals_set(locals);
  size_t n = strlen(out);
  while (n > 0 && out[n - 1] == '\n') {
    out[--n] = '\0';   // the CLI ends the reply's last line itself
  }
  cli_reply(seq, out);
  m_del(char, out, CLI_REPLY_MAX);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(exec_run_obj, exec_run);

void modnodescale_cli_post(uint8_t slot, uint32_t seq, const char *line)
{
  if (slot == VM_SLOT_EXEC) {
    mp_obj_t args[2] = { mp_obj_new_int_from_uint(seq), mp_obj_new_str(line, strlen(line)) };
    if (!mp_sched_schedule(MP_OBJ_FROM_PTR(&exec_run_obj), mp_obj_new_tuple(2, args))) {
      cli_reply(seq, "the VM is busy");
    }
    return;
  }
  if (slot >= CLI_PY_MAX || MP_STATE_PORT(nodescale_cli_handlers)[slot] == MP_OBJ_NULL) {
    cli_reply(seq, "the command is gone (the application restarted)");
    return;
  }
  mp_obj_t args[3] = { MP_OBJ_NEW_SMALL_INT(slot), mp_obj_new_int_from_uint(seq),
                       mp_obj_new_str(line, strlen(line)) };
  if (!mp_sched_schedule(MP_OBJ_FROM_PTR(&cli_run_obj), mp_obj_new_tuple(3, args))) {
    cli_reply(seq, "the VM is busy");
  }
}

// run(line): run one of the core's own commands as the gateway's `cmd` does,
// and return what it printed. The VM waits for AppMain (and for the coprocessor,
// for `ot`), up to CLI_VM_WAIT_MS; Ctrl-C, app stop and a restart still end the
// wait. An escape hatch for what has no nodescale call yet, not an API: a
// command's output may change with the core.
static mp_obj_t cli_run_line(mp_obj_t line_in)
{
  size_t len;
  const char *line = mp_obj_str_get_data(line_in, &len);
  if (modnodescale_dm_batch_held()) {
    mp_raise_msg(&mp_type_RuntimeError, MP_ERROR_TEXT("not inside dm.batch()"));
  }
  int32_t req = cli_vm_post(line, len);
  switch (req) {
    case CLI_VM_E_EMPTY:
      mp_raise_ValueError(MP_ERROR_TEXT("empty command"));
    case CLI_VM_E_UNKNOWN:
      mp_raise_ValueError(MP_ERROR_TEXT("unknown command"));
    case CLI_VM_E_ARGS:
      mp_raise_ValueError(MP_ERROR_TEXT("too many arguments"));
    case CLI_VM_E_PYTHON:
      mp_raise_ValueError(MP_ERROR_TEXT("a Python command: call it directly"));
    case CLI_VM_E_BUSY:
      mp_raise_OSError(MP_EBUSY);
#if defined(NODESCALE_SECURE_BUILD)
    case CLI_VM_E_REFUSED:
      mp_raise_OSError(MP_EPERM);   // a line a secure build does not answer over the mesh
    case CLI_VM_E_LONG:
      mp_raise_ValueError(MP_ERROR_TEXT("line too long"));
    case CLI_VM_E_NUL:
      mp_raise_ValueError(MP_ERROR_TEXT("a NUL in the line"));
#endif
    default:
      break;
  }
  char *out = m_new(char, CLI_REPLY_MAX);   // on the GC heap: an exception below leaves it to the collector
  uint32_t start = mp_hal_ticks_ms();
  // In slices, so the core's interrupt and a restart's abort are taken while
  // the command runs; scheduled callbacks wait until it returns.
  while (!cli_vm_wait((uint32_t)req, 50, out, CLI_REPLY_MAX)) {
    if (MP_STATE_VM(vm_abort) || MP_STATE_THREAD(mp_pending_exception) != MP_OBJ_NULL) {
      mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
    }
    if (mp_hal_ticks_ms() - start >= CLI_VM_WAIT_MS) {
      mp_raise_OSError(MP_ETIMEDOUT);
    }
  }
  size_t n = strlen(out);
  while (n > 0 && out[n - 1] == '\n') {
    n--;
  }
  mp_obj_t res = mp_obj_new_str(out, n);
  m_del(char, out, CLI_REPLY_MAX);
  return res;
}
static MP_DEFINE_CONST_FUN_OBJ_1(cli_run_line_obj, cli_run_line);

static const mp_rom_map_elem_t cli_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale_dot_cli) },
  { MP_ROM_QSTR(MP_QSTR_register), MP_ROM_PTR(&cli_register_obj) },
  { MP_ROM_QSTR(MP_QSTR_run), MP_ROM_PTR(&cli_run_line_obj) },
};
static MP_DEFINE_CONST_DICT(cli_globals, cli_globals_table);

static const mp_obj_module_t nodescale_cli_module = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&cli_globals,
};

// ----------------------------------------------------------------- nodescale

extern const mp_obj_module_t nodescale_dm_module;
extern const mp_obj_module_t nodescale_ble_module;
extern const mp_obj_module_t nodescale_nv_module;
extern const mp_obj_module_t nodescale_net_module;
extern const mp_obj_module_t nodescale_safe_module;
extern const mp_obj_module_t nodescale_bundle_module;
extern const mp_obj_module_t nodescale_fetch_module;
extern const mp_obj_module_t nodescale_port_module;

static void show_link(void *arg)
{
  (void)arg;
  net_core_show_link();
}

void modnodescale_deinit(void)
{
  modnodescale_dm_deinit();
  modnodescale_ble_deinit();
  modnodescale_net_deinit();
  modnodescale_port_deinit();
  cli_py_clear();
  s_ready = false;
  static app_sure_t s_post;
  post_event_sure(&s_post, show_link, NULL);   // whatever the application indicated
}

static const mp_rom_map_elem_t nodescale_globals_table[] = {
  { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nodescale) },
  { MP_ROM_QSTR(MP_QSTR_API_VERSION), MP_ROM_INT(NODESCALE_API_VERSION) },
  { MP_ROM_QSTR(MP_QSTR_sys), MP_ROM_PTR(&nodescale_sys_module) },
  { MP_ROM_QSTR(MP_QSTR_led), MP_ROM_PTR(&nodescale_led_module) },
  { MP_ROM_QSTR(MP_QSTR_cli), MP_ROM_PTR(&nodescale_cli_module) },
  { MP_ROM_QSTR(MP_QSTR_dm), MP_ROM_PTR(&nodescale_dm_module) },
  { MP_ROM_QSTR(MP_QSTR_ble), MP_ROM_PTR(&nodescale_ble_module) },
  { MP_ROM_QSTR(MP_QSTR_nv), MP_ROM_PTR(&nodescale_nv_module) },
  { MP_ROM_QSTR(MP_QSTR_net), MP_ROM_PTR(&nodescale_net_module) },
  { MP_ROM_QSTR(MP_QSTR_safe), MP_ROM_PTR(&nodescale_safe_module) },
  { MP_ROM_QSTR(MP_QSTR_port), MP_ROM_PTR(&nodescale_port_module) },
  { MP_ROM_QSTR(MP_QSTR__bundle), MP_ROM_PTR(&nodescale_bundle_module) },
  { MP_ROM_QSTR(MP_QSTR__fetch), MP_ROM_PTR(&nodescale_fetch_module) },
};
static MP_DEFINE_CONST_DICT(nodescale_globals, nodescale_globals_table);

const mp_obj_module_t mp_module_nodescale = {
  .base = { &mp_type_module },
  .globals = (mp_obj_dict_t *)&nodescale_globals,
};

MP_REGISTER_MODULE(MP_QSTR_nodescale, mp_module_nodescale);
