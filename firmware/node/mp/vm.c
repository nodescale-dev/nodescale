// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The MicroPython VM task (vm.h). TheoryOfOps.md 5.2 and 5.8.
//
// The task's loop is one VM lifetime per pass: start the VM, mount the file
// system and enter the application directory (the frozen _boot.py), run boot.py
// and main.py, then serve the REPL whenever the console is handed over. A soft
// restart (Ctrl-D, app restart, SystemExit at the top level) ends the pass:
// everything the VM holds is released and the next pass starts clean.

#include <string.h>

#include "py/cstack.h"
#include "py/compile.h"
#include "py/gc.h"
#include "py/mphal.h"
#include "py/lexer.h"
#include "py/nlr.h"
#include "py/parse.h"
#include "py/runtime.h"
#include "py/stackctrl.h"
#include "extmod/vfs.h"
#include "genhdr/mpversion.h"
#include "shared/readline/readline.h"
#include "shared/runtime/gchelper.h"
#include "shared/runtime/pyexec.h"

#include "app_log.h"
#include "bundle_mgr.h"
#include "cmsis_os2.h"
#include "sl_component_catalog.h"
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
#include "FreeRTOS.h"
#include "task.h"
// FreeRTOS's CMSIS layer takes a static stack only with a static control block.
static StaticTask_t s_tcb;
#endif
#include "cli.h"
#include "console.h"
#include "machine_port.h"
#include "modnodescale.h"
#include "safe_out.h"
#include "vm.h"
#include "log_ring.h"

// Below AppMain (AboveNormal) and the console's receive task (Normal): a busy
// or stuck VM delays neither the gateway protocol nor input (5.2).
#define VM_TASK_PRIORITY   osPriorityBelowNormal
#define VM_FLAG_WAKE       0x1u
#define QUEUE_DEPTH        4
#define GC_SAMPLE_MS       1000
#define ATEXIT_LIMIT_MS    2000   // sys.atexit's handler, then it is aborted
#define NET_CHANGED        0x1u
#define NET_REJOINED       0x2u

typedef struct {
  uint32_t seq;
  uint8_t slot;
  char line[CLI_LINE_MAX];
} vm_msg_t;

static uint64_t s_stack[MICROPY_VM_STACK_SIZE / sizeof(uint64_t)];
static uint8_t s_gc_heap[MICROPY_GC_HEAP_SIZE];   // 5.11: static, so the linker enforces it

static osThreadId_t s_thread;
static osMessageQueueId_t s_queue;
static osTimerId_t s_atexit_timer;
static volatile uint32_t s_heartbeat;
static volatile bool s_restart;      // a soft restart is wanted
static volatile bool s_in_exec;      // Python is executing, not waiting in the REPL
static volatile bool s_hung;         // the core's last interrupt was the heartbeat's
static uint32_t s_written;           // sets the gateway wrote, not yet dispatched (atomic)
static uint32_t s_validate;          // guards with a candidate to check, not yet dispatched (atomic)
static uint32_t s_ble;           // a BLE window waits for the VM (atomic, 0 or 1)
static uint32_t s_port;              // a header board's event waits (atomic, 0 or 1)
static uint32_t s_net;               // NET_CHANGED, NET_REJOINED: not yet dispatched (atomic)
static uint32_t s_passed;            // a trial's window passed, its rename waits (atomic, 0 or 1)
static bool s_repl_jump_ok;          // an nlr in run_repl() can catch a restart jump
static uint32_t s_last_gc_sample_ms;

static vm_status_t s_status = { .gc_total = MICROPY_GC_HEAP_SIZE };

const char vm_help_text[] =
  "NodeScale core, MicroPython.\n"
  "  nodescale.sys, nodescale.led, nodescale.cli, nodescale.dm, nodescale.ble, nodescale.nv, nodescale.net: the core's services (TheoryOfOps.md 5.10)\n"
  MACHINE_HELP_LINE
  "  Ctrl-D: soft restart (boot.py, then main.py)\n"
  "  Ctrl-X: back to the core's CLI\n";

const char *vm_version(void)
{
  return MICROPY_BANNER_NAME_AND_VERSION;
}

// ------------------------------------------------------- the core's side

uint32_t vm_heartbeat(void)
{
  return s_heartbeat;
}

void vm_wake(void)
{
  if (s_thread != NULL) {
    (void)osThreadFlagsSet(s_thread, VM_FLAG_WAKE);
  }
}

// Only while Python executes (main.py, a REPL statement, or any scheduled
// callback, which holds the scheduler lock): in the REPL's line editor a
// KeyboardInterrupt would escape the REPL rather than stop a program, and with
// the VM waiting it would land in whatever Python ran next. The core's interrupt is
// MicroPython's one preallocated KeyboardInterrupt (mp_kbd_exception), which
// is how run_main() tells it from anything the application raises; s_hung
// says which of the core's requests it was, the latest winning, so one an
// application caught and swallowed colours nothing after it.
static void interrupt(bool hung)
{
  if (s_in_exec || MP_STATE_VM(sched_state) < 0) {
    s_hung = hung;
    mp_sched_keyboard_interrupt();
    vm_wake();
  }
}

void vm_interrupt(void)
{
  interrupt(false);
}

void vm_interrupt_hung(void)
{
  interrupt(true);
}

void vm_restart(void)
{
  s_restart = true;
  mp_sched_vm_abort();
  vm_wake();
}

void vm_attach_console(void)
{
  if (s_status.app == VM_APP_RUNNING) {
    vm_interrupt();
  }
  vm_wake();
}

// The VM task stack's low-water mark. FreeRTOS fills a stack with its own
// pattern and keeps the mark itself.
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
static uint32_t stack_unused(void)
{
  return s_thread != NULL ? (uint32_t)uxTaskGetStackHighWaterMark((TaskHandle_t)s_thread) * sizeof(StackType_t) : 0u;
}
#else
// Micrium zeroes a stack when it creates the task, and the stack grows down,
// so count the zero words from the bottom.
static uint32_t stack_unused(void)
{
  const uint32_t *p = (const uint32_t *)s_stack;
  const uint32_t *end = (const uint32_t *)((const uint8_t *)s_stack + sizeof(s_stack));
  while (p < end && *p == 0) {
    p++;
  }
  return (uint32_t)((const uint8_t *)p - (const uint8_t *)s_stack);
}
#endif

void vm_status(vm_status_t *out)
{
  *out = s_status;   // word fields, each written by the VM alone
  out->stack_free = stack_unused();
  out->restart_pending = s_restart;
}

bool vm_post_cli(uint8_t slot, uint32_t seq, const char *line)
{
  vm_msg_t msg = { .seq = seq, .slot = slot };
  strncpy(msg.line, line, sizeof(msg.line) - 1);
  if (osMessageQueuePut(s_queue, &msg, 0, 0) != osOK) {
    return false;
  }
  vm_wake();
  return true;
}

void vm_post_written(uint32_t mask)
{
  __atomic_fetch_or(&s_written, mask, __ATOMIC_RELAXED);
  vm_wake();
}

void vm_post_validate(uint32_t mask)
{
  __atomic_fetch_or(&s_validate, mask, __ATOMIC_RELAXED);
  vm_wake();
}

void vm_post_ble(void)
{
  __atomic_store_n(&s_ble, 1U, __ATOMIC_RELAXED);
  vm_wake();
}

void vm_post_port(void)
{
  __atomic_store_n(&s_port, 1U, __ATOMIC_RELAXED);
  vm_wake();
}

void vm_post_net(bool rejoined)
{
  __atomic_fetch_or(&s_net, NET_CHANGED | (rejoined ? NET_REJOINED : 0U), __ATOMIC_RELAXED);
  vm_wake();
}

void vm_post_trial_passed(void)
{
  __atomic_store_n(&s_passed, 1U, __ATOMIC_RELAXED);
  vm_wake();
}

// ------------------------------------------------------------ the VM's side

void vm_wait(uint32_t timeout_ms)
{
  (void)osThreadFlagsWait(VM_FLAG_WAKE, osFlagsWaitAny, timeout_ms);
}

void vm_exec_begin(void)
{
  s_in_exec = true;
}

void vm_exec_end(void)
{
  s_in_exec = false;
}

// MICROPY_INTERNAL_EVENT_HOOK: runs whenever the VM waits, and between
// bytecodes only when it polls. A `while True: pass` never gets here, which is
// exactly what stops the heartbeat.
void vm_event_hook(void)
{
  s_heartbeat++;

  // A restart while the REPL waits for a line: unwind to run_repl(). Inside
  // executing Python, mp_handle_pending() does it through the VM abort instead.
  if (s_restart && s_repl_jump_ok && nlr_get_abort() == NULL) {
    nlr_jump(NULL);
  }

  vm_msg_t msg;
  while (osMessageQueueGet(s_queue, &msg, NULL, 0) == osOK) {
    modnodescale_cli_post(msg.slot, msg.seq, msg.line);
  }

  uint32_t written = __atomic_exchange_n(&s_written, 0, __ATOMIC_RELAXED);
  if (written != 0 && !modnodescale_dm_written(written)) {
    __atomic_fetch_or(&s_written, written, __ATOMIC_RELAXED);   // the scheduler is full: next time
  }

  uint32_t validate = __atomic_exchange_n(&s_validate, 0, __ATOMIC_RELAXED);
  if (validate != 0 && !modnodescale_dm_validate(validate)) {
    __atomic_fetch_or(&s_validate, validate, __ATOMIC_RELAXED);   // the scheduler is full: next time
  }

  if (__atomic_exchange_n(&s_ble, 0U, __ATOMIC_RELAXED) != 0U && !modnodescale_ble_window()) {
    __atomic_store_n(&s_ble, 1U, __ATOMIC_RELAXED);   // the scheduler is full: next time
  }

  if (__atomic_exchange_n(&s_port, 0U, __ATOMIC_RELAXED) != 0U && !modnodescale_port_events()) {
    __atomic_store_n(&s_port, 1U, __ATOMIC_RELAXED);   // the scheduler is full: next time
  }

  uint32_t net = __atomic_exchange_n(&s_net, 0U, __ATOMIC_RELAXED);
  if (net != 0U && !modnodescale_net_changed((net & NET_REJOINED) != 0U)) {
    __atomic_fetch_or(&s_net, net, __ATOMIC_RELAXED);   // the scheduler is full: next time
  }

  if (__atomic_exchange_n(&s_passed, 0U, __ATOMIC_RELAXED) != 0U) {
    modnodescale_bundle_passed();
  }

  machine_pin_dispatch();

  uint32_t now = mp_hal_ticks_ms();
  if (now - s_last_gc_sample_ms >= GC_SAMPLE_MS) {
    s_last_gc_sample_ms = now;
    gc_info_t info;
    gc_info(&info);
    s_status.gc_free = info.free;
    s_status.gc_max_free = info.max_free * MICROPY_BYTES_PER_GC_BLOCK;   // gc_info counts it in blocks
  }
}

void gc_collect(void)
{
  gc_collect_start();
  gc_helper_collect_regs_and_stack();
  gc_collect_end();
  // What a collection leaves is what the application really holds: the
  // supervisor's heap-low check reads it (5.8 item 4).
  gc_info_t info;
  gc_info(&info);
  s_status.gc_free_after_gc = info.free;
  s_status.gc_max_free_after_gc = info.max_free * MICROPY_BYTES_PER_GC_BLOCK;
  __atomic_fetch_add(&s_status.gc_collections, 1u, __ATOMIC_RELEASE);
}

void nlr_jump_fail(void *val)
{
  (void)val;
  // An exception with no handler: nothing above can recover the VM. Let the
  // heartbeat stop, so the supervisor reboots the chip.
  for (;;) {
    osDelay(osWaitForever);
  }
}

// Serve the REPL until a soft restart is wanted.
static void run_repl(void)
{
  for (;;) {
    while (console_owner() != CONSOLE_VM) {
      if (s_restart) {
        return;
      }
      mp_event_wait_ms(1000);
    }
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
      s_repl_jump_ok = true;
      int ret = (pyexec_mode_kind == PYEXEC_MODE_RAW_REPL) ? pyexec_raw_repl() : pyexec_friendly_repl();
      s_repl_jump_ok = false;
      nlr_pop();
      if (ret != 0 || s_restart) {
        return;   // Ctrl-D, SystemExit, or app restart
      }
    } else {
      s_repl_jump_ok = false;
      if (s_restart) {
        return;
      }
      if (nlr.ret_val != NULL) {
        // Escaped the line editor (a KeyboardInterrupt racing the end of a
        // statement): report it and carry on.
        mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
      }
    }
  }
}

// A bounded printer into s_status.exc: printing an exception must not
// allocate, since a MemoryError is one of the things it describes.
typedef struct {
  char *buf;
  size_t size;
  size_t len;
} exc_out_t;

static void exc_strn(void *data, const char *str, size_t len)
{
  exc_out_t *o = data;
  while (len-- > 0 && o->len + 1 < o->size) {
    o->buf[o->len++] = *str == '\n' ? ' ' : *str;
    str++;
  }
  o->buf[o->len] = '\0';
}

// app.exc for an ending by an exception: the innermost frame's file and line
// (traceback entries are added as it unwinds, so the first is the innermost),
// then the exception, or "hung" for the heartbeat's KeyboardInterrupt.
static void describe(mp_obj_t exc, vm_app_state_t result)
{
  exc_out_t out = { s_status.exc, sizeof s_status.exc, 0 };
  mp_print_t print = { &out, exc_strn };
  s_status.exc[0] = '\0';
  size_t n, *values;
  mp_obj_exception_get_traceback(exc, &n, &values);
  if (n >= 3) {
    mp_printf(&print, "%q:%d ", (qstr)values[0], (int)values[1]);
  }
  if (result == VM_APP_HUNG) {
    mp_print_str(&print, "hung");
    return;
  }
  // An exception's __str__ is the application's code: it may raise too.
  nlr_buf_t nlr;
  if (nlr_push(&nlr) == 0) {
    mp_obj_print_helper(&print, exc, PRINT_EXC);
    nlr_pop();
    while (out.len > 0 && (s_status.exc[out.len - 1] == ' ' || s_status.exc[out.len - 1] == ':')) {
      s_status.exc[--out.len] = '\0';   // an exception with no message prints "Type: "
    }
  } else {
    mp_printf(&print, "%q", mp_obj_get_type(exc)->name);
  }
}

// main.py, run as pyexec_file() runs it, keeping what ended it: the state,
// and for a failure the line app.exc reports (supervisor.c). SystemExit
// (sys.exit(), machine.soft_reset()) soft-restarts the application at once,
// as MicroPython's ports do after main.py: asked for, so not a failure.
static vm_app_state_t run_main(void)
{
  vm_app_state_t result;
  vm_exec_begin();   // what MICROPY_BOARD_BEFORE_PYTHON_EXEC does for pyexec
  nlr_buf_t nlr;
  nlr.ret_val = NULL;
  if (nlr_push(&nlr) == 0) {
    nlr_set_abort(&nlr);
    mp_lexer_t *lex = mp_lexer_new_from_file(qstr_from_str("main.py"));
    qstr source_name = lex->source_name;
    #if MICROPY_MODULE___FILE__
    mp_store_global(MP_QSTR___file__, MP_OBJ_NEW_QSTR(source_name));
    #endif
    mp_parse_tree_t tree = mp_parse(lex, MP_PARSE_FILE_INPUT);
    mp_obj_t module_fun = mp_compile(&tree, source_name, false);
    mp_hal_set_interrupt_char(CHAR_CTRL_C);
    mp_call_function_0(module_fun);
    mp_hal_set_interrupt_char(-1);
    mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);
    nlr_pop();
    strcpy(s_status.exc, "main.py returned");
    result = VM_APP_EXITED;
  } else {
    mp_hal_set_interrupt_char(-1);
    mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_CLEAR_EXCEPTIONS);
    if (nlr.ret_val == NULL) {
      result = VM_APP_STOPPED;   // a VM abort: the soft restart someone asked for
    } else {
      mp_obj_t exc = MP_OBJ_FROM_PTR(nlr.ret_val);
      if (mp_obj_is_subclass_fast(MP_OBJ_FROM_PTR(mp_obj_get_type(exc)), MP_OBJ_FROM_PTR(&mp_type_SystemExit))) {
        app_log_info("App: main.py raised SystemExit; restarting it\n");
        vm_restart();
        result = VM_APP_STOPPED;
      } else {
        mp_obj_print_exception(&mp_plat_print, exc);
        bool core = exc == MP_OBJ_FROM_PTR(&MP_STATE_VM(mp_kbd_exception));
        result = !core ? VM_APP_CRASHED : s_hung ? VM_APP_HUNG : VM_APP_STOPPED;
      }
      if (result != VM_APP_STOPPED) {
        describe(exc, result);
      }
    }
  }
  nlr_set_abort(NULL);
  vm_exec_end();
  return result;
}

static void atexit_expired(void *arg)
{
  (void)arg;
  mp_sched_vm_abort();
  vm_wake();
}

// The handler the application gave sys.atexit(), once, before a soft restart
// tears the VM down (5.8 item 5): ATEXIT_LIMIT_MS to put an output in a safe
// state or close a file, then it is aborted. Not at a reboot or a power loss.
static void run_atexit(void)
{
  mp_obj_t fn = MP_STATE_VM(sys_exitfunc);
  MP_STATE_VM(sys_exitfunc) = mp_const_none;
  if (fn == mp_const_none) {
    return;
  }
  MP_STATE_VM(vm_abort) = false;   // the restart's own, when it found no Python to end
  (void)osTimerStart(s_atexit_timer, ATEXIT_LIMIT_MS);
  vm_exec_begin();
  nlr_buf_t nlr;
  nlr.ret_val = NULL;
  if (nlr_push(&nlr) == 0) {
    nlr_set_abort(&nlr);
    mp_call_function_0(fn);
    nlr_pop();
  } else if (nlr.ret_val == NULL) {
    core_log(APP_LOG_LEVEL_WARNING, "App: the atexit handler ran past %u ms; abandoned\n", ATEXIT_LIMIT_MS);
  } else {
    mp_obj_print_exception(&mp_plat_print, MP_OBJ_FROM_PTR(nlr.ret_val));
    core_log(APP_LOG_LEVEL_WARNING, "App: the atexit handler raised\n");
  }
  nlr_set_abort(NULL);
  vm_exec_end();
  (void)osTimerStop(s_atexit_timer);
  MP_STATE_VM(vm_abort) = false;   // the timer's, if it fired as the handler returned
}

static void vm_task(void *arg)
{
  (void)arg;
  mp_hal_port_init();
  for (;;) {
    s_restart = false;
    s_hung = false;
    mp_cstack_init_with_top((uint8_t *)s_stack + sizeof(s_stack), sizeof(s_stack));
    gc_init(s_gc_heap, s_gc_heap + sizeof(s_gc_heap));
    mp_init();
    // mp_init() leaves a pending VM abort in place. One requested while no
    // Python ran (app restart at the REPL prompt) would otherwise abort the
    // new VM's _boot.py at its first poll, leaving the file system unmounted.
    MP_STATE_VM(vm_abort) = false;
    bundle_mgr_vm_starts();   // _boot.py's trial() answers afresh
    readline_init0();
    {
      gc_info_t info;
      gc_info(&info);
      s_status.gc_free_at_start = info.free;
    }

    // Mount the file system and enter the application directory (installing
    // a bundle first, bundle_mgr.h). The state says NONE from here, so the
    // trial never reads the previous start's ending as this one's.
    s_status.app = VM_APP_NONE;
    pyexec_frozen_module("_boot.py", false);
    mp_obj_t cwd = mp_vfs_getcwd();
    const char *dir = mp_obj_str_get_str(cwd);
    strncpy(s_status.app_dir, strcmp(dir, "/") == 0 ? "" : dir, sizeof(s_status.app_dir) - 1);

    if (!s_restart) {
      pyexec_file_if_exists("boot.py");
    }
    // Raw mode survives a soft restart, and then main.py does not run: mpremote
    // soft-resets to get a clean VM, not to start the application.
    if (!s_restart && pyexec_mode_kind == PYEXEC_MODE_FRIENDLY_REPL
        && s_status.app_dir[0] != '\0' && mp_import_stat("main.py") == MP_IMPORT_STAT_FILE) {
      s_status.app = VM_APP_RUNNING;
      vm_app_state_t result = run_main();
      if (result == VM_APP_CRASHED || result == VM_APP_EXITED || result == VM_APP_HUNG) {
        __atomic_fetch_add(&s_status.failures, 1u, __ATOMIC_RELEASE);   // after exc: a reader takes it once this moves
      }
      s_status.app = result;
    }
    if (!s_restart) {
      run_repl();
    }
    mp_hal_stdout_capture(NULL, 0);   // a restart's abort may have ended a `py` statement

    run_atexit();
    safe_out_all_safe("soft restart");   // after atexit, which may have stopped them in order
    mp_hal_stdout_tx_str("MPY: soft reboot\r\n");
    modnodescale_deinit();
    machine_port_deinit_all();
    gc_sweep_all();
    mp_deinit();
    s_status.restarts++;
  }
}

void vm_start(void)
{
  s_queue = osMessageQueueNew(QUEUE_DEPTH, sizeof(vm_msg_t), NULL);
  s_atexit_timer = osTimerNew(atexit_expired, osTimerOnce, NULL, NULL);
  const osThreadAttr_t attr = {
    .name       = "VM",
    .stack_mem  = s_stack,
    .stack_size = sizeof(s_stack),
#if defined(SL_CATALOG_FREERTOS_KERNEL_PRESENT)
    .cb_mem     = &s_tcb,
    .cb_size    = sizeof(s_tcb),
#endif
    .priority   = VM_TASK_PRIORITY,
  };
  s_thread = osThreadNew(vm_task, NULL, &attr);
}

