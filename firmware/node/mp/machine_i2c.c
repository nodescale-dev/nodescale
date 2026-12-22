// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.I2C on the node's main SoC (TheoryOfOps.md 5.10).
//
// The board's buses (its machine_board.h: on a WP2 one, I2C0 on the shared
// mikroBUS and Qwiic pins). The board pulls the lines up, so the pins are
// open drain with no pull of their own. They stay disabled until an application constructs the bus,
// and go back to disabled when the VM restarts (machine_i2c_deinit_all()).
//
// Transfers run in the VM task, polled with a timeout: a stuck bus costs the
// VM that long, never AppMain. The controller always ends a transaction with
// a STOP, so a write without one (writeto(..., stop=False)) is only honoured
// when a read follows in the same call, as readfrom_mem() does: that becomes
// one write-read with a repeated start.
//
// A timeout or a bus error clears the bus (bus_clear()): a follower left
// holding SDA mid-byte, by a glitch on SCL or a reset of this chip
// mid-transfer, holds every later transfer otherwise, until a reboot. The
// error is still raised from the call that hit it, never retried or hidden: the device may have lost its state, and
// only the application can set it up again. A clear ends whatever every
// device on the bus was doing, so the bus counts its clears (stats()), and a
// driver that keeps the count from its own init re-initialises when it moves.
//
// The core writes to a device of its own on the bus (safe_out.c: an output
// behind an expander, made safe), from its tick interrupt, through
// machine_i2c_core_write(): never during a VM transfer (s_vm_busy), and bounded
// to a few ms, since it runs in an interrupt.

#include "py/runtime.h"
#include "py/mphal.h"
#include "py/mperrno.h"
#include "extmod/modmachine.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "em_i2c.h"
#include "machine_port.h"
#include "app_log.h"
#include "log_ring.h"

#define I2C_BUS_COUNT        1   // I2C(0), the board's MACHINE_I2C_NO
#define I2C_DEFAULT_FREQ     100000
#define I2C_TIMEOUT_MS       100
#define CLEAR_HALF_PERIOD_US 5      // 100 kHz, whatever the bus's own clock
#define CLEAR_STRETCH_US     1000   // how long a follower may hold SCL low
#define CLEAR_LOG_FIRST      3      // log the first clears, then every 64th
#define IDLE_RECHECK_US      10     // a line still rising from the last STOP

typedef struct {
  mp_obj_base_t base;
  uint8_t id;
  bool active;
  uint32_t freq;
} machine_i2c_obj_t;

typedef struct {
  I2C_TypeDef *periph;
  CMU_Clock_TypeDef clock;
  GPIO_Port_TypeDef scl_port;
  uint8_t scl_pin;
  GPIO_Port_TypeDef sda_port;
  uint8_t sda_pin;
} i2c_bus_t;

static const i2c_bus_t s_buses[I2C_BUS_COUNT] = {
  { MACHINE_NAME(I2C, MACHINE_I2C_NO, ), MACHINE_NAME(cmuClock_I2C, MACHINE_I2C_NO, ), MACHINE_I2C_SCL_PORT,
    MACHINE_I2C_SCL_PIN, MACHINE_I2C_SDA_PORT, MACHINE_I2C_SDA_PIN },
};

// Bus id's pin route: its controller's, not its index's.
#define I2C_ROUTE(id) GPIO->I2CROUTE[MACHINE_I2C_NO + (id)]

static machine_i2c_obj_t s_objs[I2C_BUS_COUNT];

// Since boot, across soft restarts, so a driver's count outlives its VM.
typedef struct {
  uint32_t nack;
  uint32_t timeout;
  uint32_t buserr;
  uint32_t clears;
} i2c_stats_t;

static i2c_stats_t s_stats[I2C_BUS_COUNT];
static volatile bool s_vm_busy;   // a VM transfer, clear or set-up is using the controller

#define CORE_WRITE_TIMEOUT_US 3000   // a few bytes at 100 kHz take under 1 ms

static void bus_release(uint8_t id)
{
  const i2c_bus_t *bus = &s_buses[id];
  I2C_Reset(bus->periph);
  I2C_Enable(bus->periph, false);
  I2C_ROUTE(id).ROUTEEN = 0;
  GPIO_PinModeSet(bus->scl_port, bus->scl_pin, gpioModeDisabled, 0);
  GPIO_PinModeSet(bus->sda_port, bus->sda_pin, gpioModeDisabled, 0);
  s_objs[id].active = false;
}

static void bus_init(machine_i2c_obj_t *self)
{
  const i2c_bus_t *bus = &s_buses[self->id];
  CMU_ClockEnable(cmuClock_GPIO, true);
  CMU_ClockEnable(bus->clock, true);
  // Released high, so the lines do not glitch low on the way in.
  GPIO_PinModeSet(bus->scl_port, bus->scl_pin, gpioModeWiredAndFilter, 1);
  GPIO_PinModeSet(bus->sda_port, bus->sda_pin, gpioModeWiredAndFilter, 1);
  I2C_ROUTE(self->id).SDAROUTE = ((uint32_t)bus->sda_port << _GPIO_I2C_SDAROUTE_PORT_SHIFT)
                                      | ((uint32_t)bus->sda_pin << _GPIO_I2C_SDAROUTE_PIN_SHIFT);
  I2C_ROUTE(self->id).SCLROUTE = ((uint32_t)bus->scl_port << _GPIO_I2C_SCLROUTE_PORT_SHIFT)
                                      | ((uint32_t)bus->scl_pin << _GPIO_I2C_SCLROUTE_PIN_SHIFT);
  I2C_ROUTE(self->id).ROUTEEN = GPIO_I2C_ROUTEEN_SDAPEN | GPIO_I2C_ROUTEEN_SCLPEN;

  I2C_Init_TypeDef init = I2C_INIT_DEFAULT;
  init.freq = self->freq;
  init.clhr = self->freq > I2C_FREQ_STANDARD_MAX ? i2cClockHLRAsymetric : i2cClockHLRStandard;
  I2C_Init(bus->periph, &init);
  self->active = true;
}

// Release SCL and wait for it to rise: a follower may stretch the clock.
static bool scl_release(const i2c_bus_t *bus)
{
  GPIO_PinOutSet(bus->scl_port, bus->scl_pin);
  mp_uint_t start = mp_hal_ticks_us();
  while (!GPIO_PinInGet(bus->scl_port, bus->scl_pin)) {
    if (mp_hal_ticks_us() - start > CLEAR_STRETCH_US) {
      return false;
    }
  }
  mp_hal_delay_us(CLEAR_HALF_PERIOD_US);
  return true;
}

// Free a follower holding SDA: take the pins from the controller, clock SCL
// nine times so it finishes its byte and sees a NACK, send a STOP, and give
// the pins back to a reset controller. Harmless on an idle bus: clocks with
// no START are ignored. Returns whether both lines are high at the end; false
// when something holds SCL low, which no clear can free.
static bool bus_clear(machine_i2c_obj_t *self)
{
  const i2c_bus_t *bus = &s_buses[self->id];
  CMU_ClockEnable(cmuClock_GPIO, true);
  CMU_ClockEnable(bus->clock, true);
  GPIO_PinModeSet(bus->scl_port, bus->scl_pin, gpioModeWiredAndFilter, 1);
  GPIO_PinModeSet(bus->sda_port, bus->sda_pin, gpioModeWiredAndFilter, 1);
  I2C_ROUTE(self->id).ROUTEEN = 0;

  bool scl_ok = scl_release(bus);
  for (int i = 0; scl_ok && i < 9; i++) {
    GPIO_PinOutClear(bus->scl_port, bus->scl_pin);
    mp_hal_delay_us(CLEAR_HALF_PERIOD_US);
    scl_ok = scl_release(bus);
  }
  if (scl_ok) {
    // STOP: SDA rises while SCL is high.
    GPIO_PinOutClear(bus->scl_port, bus->scl_pin);
    mp_hal_delay_us(CLEAR_HALF_PERIOD_US);
    GPIO_PinOutClear(bus->sda_port, bus->sda_pin);
    mp_hal_delay_us(CLEAR_HALF_PERIOD_US);
    scl_ok = scl_release(bus);
    GPIO_PinOutSet(bus->sda_port, bus->sda_pin);
    mp_hal_delay_us(CLEAR_HALF_PERIOD_US);
  }
  GPIO_PinOutSet(bus->scl_port, bus->scl_pin);
  GPIO_PinOutSet(bus->sda_port, bus->sda_pin);
  bool released = scl_ok
              && GPIO_PinInGet(bus->scl_port, bus->scl_pin)
              && GPIO_PinInGet(bus->sda_port, bus->sda_pin);

  I2C_Reset(bus->periph);
  bus_init(self);
  return released;
}

// A clear for a reason the application must hear of: counted, and logged
// (the first few, then every 64th, so a bus held for hours does not flood).
static bool bus_recover(machine_i2c_obj_t *self, const char *why)
{
  bool was_busy = s_vm_busy;
  s_vm_busy = true;
  bool released = bus_clear(self);
  s_vm_busy = was_busy;
  uint32_t n = ++s_stats[self->id].clears;
  if (n <= CLEAR_LOG_FIRST || (n % 64) == 0) {
    if (released) {
      core_log(APP_LOG_LEVEL_WARNING, "I2C%u: bus cleared after %s (#%lu): both lines high\n", self->id, why,
                      (unsigned long)n);
    } else {
      core_log(APP_LOG_LEVEL_ERROR, "I2C%u: bus cleared after %s (#%lu): a line is still held low\n", self->id, why,
                    (unsigned long)n);
    }
  }
  return released;
}

void machine_i2c_deinit_all(void)
{
  s_vm_busy = true;
  for (uint8_t id = 0; id < I2C_BUS_COUNT; id++) {
    if (s_objs[id].active) {
      bus_release(id);
    }
  }
  s_vm_busy = false;
}

static void machine_i2c_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  machine_i2c_obj_t *self = MP_OBJ_TO_PTR(self_in);
  const i2c_bus_t *bus = &s_buses[self->id];
  mp_printf(print, "I2C(%u, freq=%u, scl=P%c%02u, sda=P%c%02u)", self->id, (unsigned)self->freq,
            'A' + bus->scl_port, bus->scl_pin, 'A' + bus->sda_port, bus->sda_pin);
}

static mp_obj_t machine_i2c_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                     const mp_obj_t *all_args)
{
  enum { ARG_id, ARG_freq };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_id, MP_ARG_REQUIRED | MP_ARG_INT, { .u_int = 0 } },
    { MP_QSTR_freq, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = I2C_DEFAULT_FREQ } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all_kw_array(n_args, n_kw, all_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  mp_int_t id = args[ARG_id].u_int;
  if (id < 0 || id >= I2C_BUS_COUNT) {
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("I2C(%d) doesn't exist"), (int)id);
  }
  // Fast mode tops out a little under 400 kHz with this part's clock
  // dividers (I2C_FREQ_FAST_MAX), so 400 kHz means as fast as fast mode goes.
  mp_int_t freq = args[ARG_freq].u_int;
  if (freq <= 0 || freq > 400000) {
    mp_raise_ValueError(MP_ERROR_TEXT("freq"));
  }
  if (freq > I2C_FREQ_FAST_MAX) {
    freq = I2C_FREQ_FAST_MAX;
  }
  machine_pin_check_bus(MACHINE_I2C_PINS);
  s_vm_busy = true;   // before the object changes: the core's write reads it
  machine_i2c_obj_t *self = &s_objs[id];
  self->base.type = type;
  self->id = (uint8_t)id;
  self->freq = (uint32_t)freq;
  // A follower may still hold SDA from before a reset. Not counted: no driver
  // on this bus has set its device up yet.
  bus_clear(self);
  s_vm_busy = false;
  return MP_OBJ_FROM_PTR(self);
}

// Whether both lines are high, as they are on an idle bus. Two pad reads; a
// low one is read again after IDLE_RECHECK_US, in case it is still rising
// from the last STOP.
static bool bus_idle(const i2c_bus_t *bus)
{
  for (int i = 0; i < 2; i++) {
    if (GPIO_PinInGet(bus->scl_port, bus->scl_pin) && GPIO_PinInGet(bus->sda_port, bus->sda_pin)) {
      return true;
    }
    if (i == 0) {
      mp_hal_delay_us(IDLE_RECHECK_US);
    }
  }
  return false;
}

// Run one controller transaction to its end, or give up after the timeout.
// A timeout or a bus error clears the bus so the next transfer starts on a
// free one; the error goes back to the caller all the same. A bus that is
// not idle to begin with is not used: the controller reads SDA held low as an
// ACK on every byte and zeros as data, so a transfer would "succeed".
static int run(machine_i2c_obj_t *self, I2C_TransferSeq_TypeDef *seq)
{
  I2C_TypeDef *periph = s_buses[self->id].periph;
  i2c_stats_t *st = &s_stats[self->id];
  if (!bus_idle(&s_buses[self->id])) {
    st->buserr++;
    bus_recover(self, "a line held low");
    return -MP_EIO;
  }
  I2C_TransferReturn_TypeDef ret = I2C_TransferInit(periph, seq);
  mp_uint_t start = mp_hal_ticks_ms();
  while (ret == i2cTransferInProgress) {
    if (mp_hal_ticks_ms() - start > I2C_TIMEOUT_MS) {
      st->timeout++;
      bus_recover(self, "a timeout");
      return -MP_ETIMEDOUT;
    }
    ret = I2C_Transfer(periph);
  }
  switch (ret) {
    case i2cTransferDone: return 0;
    case i2cTransferNack:
      st->nack++;
      return -MP_ENODEV;
    default:
      st->buserr++;
      bus_recover(self, "a bus error");
      return -MP_EIO;
  }
}

static int machine_i2c_transfer(mp_obj_base_t *self_in, uint16_t addr, size_t n,
                                mp_machine_i2c_buf_t *bufs, unsigned int flags)
{
  machine_i2c_obj_t *self = (machine_i2c_obj_t *)self_in;
  if (!self->active) {
    mp_raise_OSError(MP_EPERM);   // the VM restarted under this object
  }
  int ret;
  s_vm_busy = true;
  I2C_TransferSeq_TypeDef seq = { .addr = (uint16_t)(addr << 1) };
  size_t total = 0;
  if (n == 1) {
    seq.flags = (flags & MP_MACHINE_I2C_FLAG_READ) ? I2C_FLAG_READ : I2C_FLAG_WRITE;
    seq.buf[0].data = bufs[0].buf;
    seq.buf[0].len = (uint16_t)bufs[0].len;
    total = bufs[0].len;
  } else if (n == 2) {
    // The first buffer is always a write (MICROPY_PY_MACHINE_I2C_TRANSFER_WRITE1).
    seq.flags = (flags & MP_MACHINE_I2C_FLAG_READ) ? I2C_FLAG_WRITE_READ : I2C_FLAG_WRITE_WRITE;
    for (size_t i = 0; i < 2; i++) {
      seq.buf[i].data = bufs[i].buf;
      seq.buf[i].len = (uint16_t)bufs[i].len;
      total += bufs[i].len;
    }
  } else {
    s_vm_busy = false;
    return -MP_EINVAL;
  }
  ret = run(self, &seq);
  s_vm_busy = false;
  return ret < 0 ? ret : (int)total;
}

// ----------------------------------------------------- the core's writes

bool machine_i2c_uses_pin(unsigned int index)
{
  return s_objs[0].active && MACHINE_I2C_USES(index);
}

bool machine_i2c_vm_busy(void)
{
  return s_vm_busy;
}

// Write @p len bytes to the device at @p addr (7 bits) for the core, at the
// application's bus frequency if it has the bus, else @p freq. From the core's
// tick interrupt, or a task with it masked; the caller has checked
// machine_i2c_vm_busy(). 0, or -MP_ENODEV (no acknowledge), -MP_EIO (a line
// held low, a bus error) or -MP_ETIMEDOUT. Nothing is cleared or logged here:
// the core retries on its next tick, and the application's next transfer
// clears a held bus as it always does. With no I2C object the pins are the
// core's for the write and back to disabled after.
int machine_i2c_core_write(uint32_t freq, uint8_t addr, const uint8_t *data, size_t len)
{
  // The application's object when it has the bus; else one of the core's own,
  // so nothing the application will construct is touched.
  machine_i2c_obj_t core_obj = { .id = 0, .freq = freq > I2C_FREQ_FAST_MAX ? I2C_FREQ_FAST_MAX : freq };
  bool vm_active = s_objs[0].active;
  machine_i2c_obj_t *bus_obj = vm_active ? &s_objs[0] : &core_obj;
  const i2c_bus_t *bus = &s_buses[0];
  if (!vm_active) {
    bus_init(bus_obj);
  }
  int ret;
  if (!bus_idle(bus)) {
    ret = -MP_EIO;
  } else {
    I2C_TransferSeq_TypeDef seq = { .addr = (uint16_t)(addr << 1), .flags = I2C_FLAG_WRITE };
    seq.buf[0].data = (uint8_t *)data;
    seq.buf[0].len = (uint16_t)len;
    I2C_TransferReturn_TypeDef r = I2C_TransferInit(bus->periph, &seq);
    mp_uint_t start = mp_hal_ticks_us();
    while (r == i2cTransferInProgress && mp_hal_ticks_us() - start < CORE_WRITE_TIMEOUT_US) {
      r = I2C_Transfer(bus->periph);
    }
    if (r == i2cTransferInProgress) {
      I2C_Reset(bus->periph);   // abandon it; the controller is set up again below
      I2C_Init_TypeDef init = I2C_INIT_DEFAULT;
      init.freq = bus_obj->freq;
      init.clhr = bus_obj->freq > I2C_FREQ_STANDARD_MAX ? i2cClockHLRAsymetric : i2cClockHLRStandard;
      I2C_Init(bus->periph, &init);
      ret = -MP_ETIMEDOUT;
    } else {
      ret = r == i2cTransferDone ? 0 : r == i2cTransferNack ? -MP_ENODEV : -MP_EIO;
    }
  }
  if (!vm_active) {
    bus_release(0);
  }
  return ret;
}

// recover(): clear the bus now; whether both lines came back high.
static mp_obj_t machine_i2c_recover(mp_obj_t self_in)
{
  machine_i2c_obj_t *self = MP_OBJ_TO_PTR(self_in);
  if (!self->active) {
    mp_raise_OSError(MP_EPERM);
  }
  return mp_obj_new_bool(bus_recover(self, "recover()"));
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_i2c_recover_obj, machine_i2c_recover);

// stats(): the bus's counts since boot.
static mp_obj_t machine_i2c_stats(mp_obj_t self_in)
{
  machine_i2c_obj_t *self = MP_OBJ_TO_PTR(self_in);
  const i2c_stats_t *st = &s_stats[self->id];
  mp_obj_t d = mp_obj_new_dict(4);
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_nack), mp_obj_new_int_from_uint(st->nack));
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_timeout), mp_obj_new_int_from_uint(st->timeout));
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_buserr), mp_obj_new_int_from_uint(st->buserr));
  mp_obj_dict_store(d, MP_OBJ_NEW_QSTR(MP_QSTR_clears), mp_obj_new_int_from_uint(st->clears));
  return d;
}
static MP_DEFINE_CONST_FUN_OBJ_1(machine_i2c_stats_obj, machine_i2c_stats);

// The hardware bus's own methods, beside extmod's shared table
// (mp_machine_i2c_locals_dict, which SoftI2C also has). A native type looks
// in one locals dict only, so attr() looks here first and lets every other
// name through to extmod's.
static const mp_rom_map_elem_t machine_i2c_port_locals_table[] = {
  { MP_ROM_QSTR(MP_QSTR_recover), MP_ROM_PTR(&machine_i2c_recover_obj) },
  { MP_ROM_QSTR(MP_QSTR_stats), MP_ROM_PTR(&machine_i2c_stats_obj) },
};
static MP_DEFINE_CONST_DICT(machine_i2c_port_locals, machine_i2c_port_locals_table);

static void machine_i2c_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest)
{
  if (dest[0] == MP_OBJ_NULL) {
    mp_map_elem_t *elem = mp_map_lookup((mp_map_t *)&machine_i2c_port_locals.map,
                                        MP_OBJ_NEW_QSTR(attr), MP_MAP_LOOKUP);
    if (elem != NULL) {
      dest[0] = elem->value;
      dest[1] = self_in;
      return;
    }
  }
  dest[1] = MP_OBJ_SENTINEL;   // not ours: on to extmod's table
}

static const mp_machine_i2c_p_t machine_i2c_p = {
  .transfer_supports_write1 = true,
  .transfer = machine_i2c_transfer,
};

MP_DEFINE_CONST_OBJ_TYPE(
  machine_i2c_type,
  MP_QSTR_I2C,
  MP_TYPE_FLAG_NONE,
  make_new, machine_i2c_make_new,
  print, machine_i2c_print,
  attr, machine_i2c_attr,
  protocol, &machine_i2c_p,
  locals_dict, &mp_machine_i2c_locals_dict
);
