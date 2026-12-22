// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.Pin on the node's main SoC (TheoryOfOps.md 5.10).
//
// An application may drive the pins the board's machine_board.h lists (on a
// WP2, the twelve of the mikroBUS socket); its board.py names them. Every
// other pin is the core's. A pin stays disabled, its reset
// state, until an application uses it, and goes back to disabled when the VM
// restarts (machine_pin_deinit_all()). Nothing stops a Pin on a pin a bus
// class holds (I2C on SCL/SDA, SPI, UART, PWM): that is the application's
// choice, as on any port. A pin a safe output holds (nodescale.safe, safe_out.c) is
// the core's: every machine class refuses it, so no Python drives it raw.
//
// Pin.irq() never runs Python in the interrupt (8.4 rule 3). The GPIO
// interrupt marks the pin pending and wakes the VM; the VM's event hook
// schedules the handler (machine_pin_dispatch()), which then runs between
// bytecodes like any other scheduled callback.

#include "py/runtime.h"
#include "py/mphal.h"
#include "extmod/modmachine.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "sl_gpio.h"
#include "machine_port.h"
#include "safe_out.h"
#include "vm.h"

#define PIN_COUNT        MACHINE_PIN_COUNT

enum { MODE_NONE = -1, MODE_IN = 0, MODE_OUT = 1, MODE_OPEN_DRAIN = 2 };
enum { PULL_NONE = 0, PULL_UP = 1, PULL_DOWN = 2 };
enum { IRQ_RISING = 1, IRQ_FALLING = 2 };

#define PIN(idx, n, p, i)  [idx] = { { &machine_pin_type }, MP_QSTR_ ## n, gpioPort ## p, i, idx }

// MACHINE_PINS gives each index from 0 to MACHINE_PIN_COUNT - 1 once: an
// index given twice is an error here, and with as many entries as the count
// and none past it, none is left out.
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Woverride-init"
static const machine_pin_obj_t s_pins[PIN_COUNT] = {
  MACHINE_PINS
};
#undef PIN
#define PIN(idx, n, p, i)  [(i) < 16 ? gpioPort##p * 16 + (i) : -1] = 1
_Static_assert(sizeof((char[]){ MACHINE_PINS }) > 0, "and here, a port and pin given twice, or a pin past 15, is one");
#undef PIN
#pragma GCC diagnostic pop

#define PIN(idx, n, p, i)  1
_Static_assert(sizeof((char[]){ MACHINE_PINS }) == PIN_COUNT, "MACHINE_PINS: not MACHINE_PIN_COUNT entries");
#undef PIN
#define PIN(idx, n, p, i)  [idx] = 1
_Static_assert(sizeof((char[]){ MACHINE_PINS }) == PIN_COUNT, "MACHINE_PINS: an index past MACHINE_PIN_COUNT");
#undef PIN

// Each bus drives the pins its indices name: one that is none of its signals
// goes past the count.
#define IS(p, i, signal)  (gpioPort##p == signal##_PORT && (i) == signal##_PIN)
#define PIN(idx, n, p, i) \
  [MACHINE_I2C_USES(idx) && !(IS(p, i, MACHINE_I2C_SCL) || IS(p, i, MACHINE_I2C_SDA)) \
   ? PIN_COUNT + (idx) : (idx)] = 1
_Static_assert(__builtin_popcount(MACHINE_I2C_PINS) == 2 && sizeof((char[]){ MACHINE_PINS }) == PIN_COUNT,
               "MACHINE_I2C: a _PORT and _PIN are not MACHINE_PINS' for the pins it uses");
#undef PIN
#define PIN(idx, n, p, i) \
  [MACHINE_SPI_USES(idx) && !(IS(p, i, MACHINE_SPI_SCK) || IS(p, i, MACHINE_SPI_MOSI) || IS(p, i, MACHINE_SPI_MISO)) \
   ? PIN_COUNT + (idx) : (idx)] = 1
_Static_assert(__builtin_popcount(MACHINE_SPI_PINS) == 3 && sizeof((char[]){ MACHINE_PINS }) == PIN_COUNT,
               "MACHINE_SPI: a _PORT and _PIN are not MACHINE_PINS' for the pins it uses");
#undef PIN
#define PIN(idx, n, p, i) \
  [MACHINE_UART_USES(idx) && !(IS(p, i, MACHINE_UART_TX) || IS(p, i, MACHINE_UART_RX)) \
   ? PIN_COUNT + (idx) : (idx)] = 1
_Static_assert(__builtin_popcount(MACHINE_UART_PINS) == 2 && sizeof((char[]){ MACHINE_PINS }) == PIN_COUNT,
               "MACHINE_UART: a _PORT and _PIN are not MACHINE_PINS' for the pins it uses");
#undef PIN
#undef IS

// The handlers of Pin.irq(), by pin. A root pointer, so the GC keeps them.
MP_REGISTER_ROOT_POINTER(mp_obj_t machine_pin_irq_handler[MACHINE_PIN_COUNT]);

static int8_t s_mode[PIN_COUNT] = { [0 ... PIN_COUNT - 1] = MODE_NONE };
static int32_t s_int_no[PIN_COUNT] = { [0 ... PIN_COUNT - 1] = -1 };
static uint32_t s_used;              // pins an application has configured
static volatile uint32_t s_pending;  // pins whose interrupt has fired (atomic)

// ----------------------------------------------------------- the table

// The pin @p id names, a Pin or a board name, whoever holds it.
static const machine_pin_obj_t *pin_lookup(mp_obj_t id)
{
  if (mp_obj_is_type(id, &machine_pin_type)) {
    return MP_OBJ_TO_PTR(id);
  }
  if (mp_obj_is_str(id)) {
    qstr name = mp_obj_str_get_qstr(id);
    for (size_t i = 0; i < PIN_COUNT; i++) {
      if (s_pins[i].name == name) {
        return &s_pins[i];
      }
    }
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("Pin(%q) is not an application pin"), name);
  }
  mp_raise_TypeError(MACHINE_PIN_ID_HINT);
}

// The same, for a machine class that will drive or configure the pin: never
// one a safe output holds.
static const machine_pin_obj_t *pin_find(mp_obj_t id)
{
  const machine_pin_obj_t *pin = pin_lookup(id);
  if (safe_out_holds(pin->index)) {
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%q is a safe output's: drive it through nodescale.safe"),
                      pin->name);
  }
  return pin;
}

mp_hal_pin_obj_t machine_pin_lookup(mp_obj_t id)
{
  return pin_lookup(id);
}

void machine_pin_check_bus(uint32_t mask)
{
  for (unsigned int i = 0; i < PIN_COUNT; i++) {
    if ((mask & (1u << i)) && safe_out_holds(i)) {
      mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%q is a safe output's: the bus cannot have it"),
                        s_pins[i].name);
    }
  }
}

mp_hal_pin_obj_t machine_pin_by_index(unsigned int index)
{
  return index < PIN_COUNT ? &s_pins[index] : NULL;
}

static void pin_set_mode(const machine_pin_obj_t *self, GPIO_Mode_TypeDef mode, unsigned int out)
{
  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet((GPIO_Port_TypeDef)self->port, self->pin, mode, out);
  s_used |= 1U << self->index;
}

void machine_pin_claim_input(mp_hal_pin_obj_t pin)
{
  if (s_mode[pin->index] == MODE_NONE) {
    pin_set_mode(pin, gpioModeInput, 0);
    s_mode[pin->index] = MODE_IN;
  }
  s_used |= 1U << pin->index;
}

// --------------------------------------------- the HAL the extmod buses use

mp_hal_pin_obj_t mp_hal_get_pin_obj(mp_obj_t pin_in)
{
  return pin_find(pin_in);
}

// The soft buses' open drain also turns on the pin's own weak pull-up (about
// 40 kOhm), beside the board's 10 kOhm on SCL and SDA or the module's own.
void mp_hal_pin_open_drain(mp_hal_pin_obj_t pin)
{
  pin_set_mode(pin, gpioModeWiredAndPullUp, 1);
  s_mode[pin->index] = MODE_OPEN_DRAIN;
}

void mp_hal_pin_od_low(mp_hal_pin_obj_t pin)
{
  GPIO_PinOutClear((GPIO_Port_TypeDef)pin->port, pin->pin);
}

void mp_hal_pin_od_high(mp_hal_pin_obj_t pin)
{
  GPIO_PinOutSet((GPIO_Port_TypeDef)pin->port, pin->pin);
}

int mp_hal_pin_read(mp_hal_pin_obj_t pin)
{
  return (int)GPIO_PinInGet((GPIO_Port_TypeDef)pin->port, pin->pin);
}

// ---------------------------------------------------------------- irq

static void pin_isr(uint8_t int_no, void *context)
{
  (void)int_no;
  __atomic_fetch_or(&s_pending, 1U << (uintptr_t)context, __ATOMIC_RELAXED);
  vm_wake();
}

static void irq_off(const machine_pin_obj_t *self)
{
  if (s_int_no[self->index] >= 0) {
    (void)sl_gpio_deconfigure_external_interrupt(s_int_no[self->index]);
    s_int_no[self->index] = -1;
  }
  __atomic_fetch_and(&s_pending, ~(1U << self->index), __ATOMIC_RELAXED);
  MP_STATE_PORT(machine_pin_irq_handler)[self->index] = MP_OBJ_NULL;
}

void machine_pin_dispatch(void)
{
  uint32_t pending = __atomic_exchange_n(&s_pending, 0U, __ATOMIC_RELAXED);
  while (pending != 0U) {
    unsigned int i = (unsigned int)__builtin_ctz(pending);
    pending &= pending - 1U;
    mp_obj_t handler = MP_STATE_PORT(machine_pin_irq_handler)[i];
    if (handler != MP_OBJ_NULL && !mp_sched_schedule(handler, MP_OBJ_FROM_PTR(&s_pins[i]))) {
      __atomic_fetch_or(&s_pending, 1U << i, __ATOMIC_RELAXED);   // the scheduler is full: next time
    }
  }
}

void machine_pin_deinit_all(void)
{
  for (size_t i = 0; i < PIN_COUNT; i++) {
    if ((s_used & (1U << i)) && !safe_out_holds(i)) {
      irq_off(&s_pins[i]);
      GPIO_PinModeSet((GPIO_Port_TypeDef)s_pins[i].port, s_pins[i].pin, gpioModeDisabled, 0);
    }
    s_mode[i] = MODE_NONE;
    s_int_no[i] = -1;
  }
  s_used = 0;
  s_pending = 0;
}

// ---------------------------------------------------------------- Pin

static void machine_pin_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  const machine_pin_obj_t *self = MP_OBJ_TO_PTR(self_in);
  mp_printf(print, "Pin(%q)", self->name);
}

// A Pin made before its pin was declared safe may not drive it after.
static void pin_check_free(const machine_pin_obj_t *self)
{
  if (safe_out_holds(self->index)) {
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%q is a safe output's: drive it through nodescale.safe"),
                      self->name);
  }
}

static mp_obj_t pin_init_helper(const machine_pin_obj_t *self, size_t n_args, const mp_obj_t *pos_args,
                                mp_map_t *kw_args)
{
  pin_check_free(self);
  enum { ARG_mode, ARG_pull, ARG_value };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_mode, MP_ARG_INT, { .u_int = MODE_NONE } },
    { MP_QSTR_pull, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    { MP_QSTR_value, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  mp_int_t mode = args[ARG_mode].u_int;
  mp_int_t pull = args[ARG_pull].u_obj == mp_const_none ? PULL_NONE : mp_obj_get_int(args[ARG_pull].u_obj);
  if (mode == MODE_NONE) {
    if (args[ARG_pull].u_obj == mp_const_none && args[ARG_value].u_obj == mp_const_none) {
      return mp_const_none;   // Pin(id): the pin as it is
    }
    mode = s_mode[self->index] == MODE_NONE ? MODE_IN : s_mode[self->index];
  }
  if (pull < PULL_NONE || pull > PULL_DOWN) {
    mp_raise_ValueError(MP_ERROR_TEXT("pull"));
  }
  unsigned int out = 0;
  if (args[ARG_value].u_obj != mp_const_none) {
    out = mp_obj_is_true(args[ARG_value].u_obj) ? 1U : 0U;
  } else if (mode != MODE_IN) {
    out = GPIO_PinOutGet((GPIO_Port_TypeDef)self->port, self->pin);
  }

  switch (mode) {
    case MODE_IN:
      // An input's DOUT chooses its pull's direction.
      if (pull == PULL_NONE) {
        pin_set_mode(self, gpioModeInput, 0);
      } else {
        pin_set_mode(self, gpioModeInputPull, pull == PULL_UP ? 1U : 0U);
      }
      break;
    case MODE_OUT:
      if (pull != PULL_NONE) {
        mp_raise_ValueError(MP_ERROR_TEXT("an output has no pull"));
      }
      pin_set_mode(self, gpioModePushPull, out);
      break;
    case MODE_OPEN_DRAIN:
      if (pull == PULL_DOWN) {
        mp_raise_ValueError(MP_ERROR_TEXT("open drain pulls up or not at all"));
      }
      pin_set_mode(self, pull == PULL_UP ? gpioModeWiredAndPullUp : gpioModeWiredAnd, out);
      break;
    default:
      mp_raise_ValueError(MP_ERROR_TEXT("mode"));
  }
  s_mode[self->index] = (int8_t)mode;
  return mp_const_none;
}

mp_obj_t mp_pin_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
  (void)type;
  mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
  const machine_pin_obj_t *self = pin_find(args[0]);
  if (n_args > 1 || n_kw > 0) {
    mp_map_t kw_args;
    mp_map_init_fixed_table(&kw_args, n_kw, args + n_args);
    pin_init_helper(self, n_args - 1, args + 1, &kw_args);
  }
  return MP_OBJ_FROM_PTR(self);
}

static mp_obj_t pin_value_get(const machine_pin_obj_t *self)
{
  // An output reads back what it drives; anything else reads the pad.
  unsigned int v = s_mode[self->index] == MODE_OUT
                   ? GPIO_PinOutGet((GPIO_Port_TypeDef)self->port, self->pin)
                   : GPIO_PinInGet((GPIO_Port_TypeDef)self->port, self->pin);
  return MP_OBJ_NEW_SMALL_INT(v);
}

static void pin_value_set(const machine_pin_obj_t *self, bool v)
{
  pin_check_free(self);
  if (v) {
    GPIO_PinOutSet((GPIO_Port_TypeDef)self->port, self->pin);
  } else {
    GPIO_PinOutClear((GPIO_Port_TypeDef)self->port, self->pin);
  }
}

// pin() reads, pin(v) writes.
static mp_obj_t machine_pin_call(mp_obj_t self_in, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
  mp_arg_check_num(n_args, n_kw, 0, 1, false);
  const machine_pin_obj_t *self = MP_OBJ_TO_PTR(self_in);
  if (n_args == 0) {
    return pin_value_get(self);
  }
  pin_value_set(self, mp_obj_is_true(args[0]));
  return mp_const_none;
}

static mp_obj_t machine_pin_obj_init(size_t n_args, const mp_obj_t *args, mp_map_t *kw_args)
{
  return pin_init_helper(MP_OBJ_TO_PTR(args[0]), n_args - 1, args + 1, kw_args);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(machine_pin_init_obj, 1, machine_pin_obj_init);

static mp_obj_t machine_pin_value(size_t n_args, const mp_obj_t *args)
{
  return machine_pin_call(args[0], n_args - 1, 0, args + 1);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(machine_pin_value_obj, 1, 2, machine_pin_value);

static mp_obj_t machine_pin_on(mp_obj_t self_in)
{
  pin_value_set(MP_OBJ_TO_PTR(self_in), true);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_pin_on_obj, machine_pin_on);

static mp_obj_t machine_pin_off(mp_obj_t self_in)
{
  pin_value_set(MP_OBJ_TO_PTR(self_in), false);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_pin_off_obj, machine_pin_off);

static mp_obj_t machine_pin_toggle(mp_obj_t self_in)
{
  const machine_pin_obj_t *self = MP_OBJ_TO_PTR(self_in);
  pin_check_free(self);
  GPIO_PinOutToggle((GPIO_Port_TypeDef)self->port, self->pin);
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_pin_toggle_obj, machine_pin_toggle);

// irq(handler=None, trigger=IRQ_FALLING | IRQ_RISING): handler(pin) runs in the
// VM soon after the edge (no hard=True: 8.4 rule 3). handler=None turns it off.
// The GPIO's external interrupts serve groups of pins, so not every pin can have
// one at once: on a WP2, four among PB00-PB03, PC00 and PC01, and four among
// PC05-PC10.
static mp_obj_t machine_pin_irq(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
  enum { ARG_handler, ARG_trigger, ARG_hard };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_handler, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_NONE } },
    { MP_QSTR_trigger, MP_ARG_INT, { .u_int = IRQ_FALLING | IRQ_RISING } },
    { MP_QSTR_hard, MP_ARG_BOOL, { .u_bool = false } },
  };
  const machine_pin_obj_t *self = MP_OBJ_TO_PTR(pos_args[0]);
  pin_check_free(self);
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args - 1, pos_args + 1, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);
  if (args[ARG_hard].u_bool) {
    mp_raise_ValueError(MP_ERROR_TEXT("hard IRQs: handlers run in the VM"));
  }

  irq_off(self);
  mp_obj_t handler = args[ARG_handler].u_obj;
  if (handler == mp_const_none) {
    return mp_const_none;
  }
  if (!mp_obj_is_callable(handler)) {
    mp_raise_TypeError(MP_ERROR_TEXT("handler"));
  }
  sl_gpio_interrupt_flag_t flags;
  switch (args[ARG_trigger].u_int) {
    case IRQ_RISING: flags = SL_GPIO_INTERRUPT_RISING_EDGE; break;
    case IRQ_FALLING: flags = SL_GPIO_INTERRUPT_FALLING_EDGE; break;
    case IRQ_RISING | IRQ_FALLING: flags = SL_GPIO_INTERRUPT_RISING_FALLING_EDGE; break;
    default: mp_raise_ValueError(MP_ERROR_TEXT("trigger"));
  }
  if (s_mode[self->index] == MODE_NONE) {
    pin_set_mode(self, gpioModeInput, 0);
    s_mode[self->index] = MODE_IN;
  }
  MP_STATE_PORT(machine_pin_irq_handler)[self->index] = handler;
  sl_gpio_t gpio = { .port = self->port, .pin = self->pin };
  int32_t int_no = SL_GPIO_INTERRUPT_UNAVAILABLE;
  if (sl_gpio_configure_external_interrupt(&gpio, &int_no, flags, pin_isr,
                                           (void *)(uintptr_t)self->index) != SL_STATUS_OK) {
    MP_STATE_PORT(machine_pin_irq_handler)[self->index] = MP_OBJ_NULL;
    mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("no interrupt free for Pin(%q)"), self->name);
  }
  s_int_no[self->index] = int_no;
  return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(machine_pin_irq_obj, 1, machine_pin_irq);

static const mp_rom_map_elem_t machine_pin_locals_dict_table[] = {
  { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&machine_pin_init_obj) },
  { MP_ROM_QSTR(MP_QSTR_value), MP_ROM_PTR(&machine_pin_value_obj) },
  { MP_ROM_QSTR(MP_QSTR_on), MP_ROM_PTR(&machine_pin_on_obj) },
  { MP_ROM_QSTR(MP_QSTR_off), MP_ROM_PTR(&machine_pin_off_obj) },
  { MP_ROM_QSTR(MP_QSTR_high), MP_ROM_PTR(&machine_pin_on_obj) },
  { MP_ROM_QSTR(MP_QSTR_low), MP_ROM_PTR(&machine_pin_off_obj) },
  { MP_ROM_QSTR(MP_QSTR_toggle), MP_ROM_PTR(&machine_pin_toggle_obj) },
  { MP_ROM_QSTR(MP_QSTR_irq), MP_ROM_PTR(&machine_pin_irq_obj) },

  { MP_ROM_QSTR(MP_QSTR_IN), MP_ROM_INT(MODE_IN) },
  { MP_ROM_QSTR(MP_QSTR_OUT), MP_ROM_INT(MODE_OUT) },
  { MP_ROM_QSTR(MP_QSTR_OPEN_DRAIN), MP_ROM_INT(MODE_OPEN_DRAIN) },
  { MP_ROM_QSTR(MP_QSTR_PULL_UP), MP_ROM_INT(PULL_UP) },
  { MP_ROM_QSTR(MP_QSTR_PULL_DOWN), MP_ROM_INT(PULL_DOWN) },
  { MP_ROM_QSTR(MP_QSTR_IRQ_RISING), MP_ROM_INT(IRQ_RISING) },
  { MP_ROM_QSTR(MP_QSTR_IRQ_FALLING), MP_ROM_INT(IRQ_FALLING) },
};
static MP_DEFINE_CONST_DICT(machine_pin_locals_dict, machine_pin_locals_dict_table);

MP_DEFINE_CONST_OBJ_TYPE(
  machine_pin_type,
  MP_QSTR_Pin,
  MP_TYPE_FLAG_NONE,
  make_new, mp_pin_make_new,
  print, machine_pin_print,
  call, machine_pin_call,
  locals_dict, &machine_pin_locals_dict
);
