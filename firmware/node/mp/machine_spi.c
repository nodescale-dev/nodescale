// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.SPI on the node's main SoC (TheoryOfOps.md 5.10).
//
// One bus, SPI(0), on the EUSART and pins the board's machine_board.h names
// (on a WP2, EUSART3 on the mikroBUS socket). Controller only. Chip select is
// the application's: a Pin on any application pin. The pins
// stay disabled until an application constructs the bus, and go back to
// disabled when the VM restarts (machine_spi_deinit_all()).
//
// Transfers are polled in the VM task, a byte at a time through the FIFO: a
// transfer costs the VM its length in bit times and never AppMain. The clock
// divider is 8 bits, so with the 39 MHz HFXO the slowest clock is about 153 kHz
// and the fastest the EUSART allows, half its clock.
//
// The core sends frames of its own on the bus (safe_out.c: a safe state's
// frames, a keepalive), from its tick interrupt, through
// machine_spi_core_xfer(): never during a VM transfer (s_vm_busy, which a
// transfer sets before it touches the EUSART), each with its own clock and
// mode, and the VM's configuration put back at once, while every chip select
// is still high: set again inside the application's own chip select, a
// different clock polarity would be an edge on the selected device.

#include "py/mperrno.h"
#include "py/runtime.h"
#include "py/mphal.h"
#include "extmod/modmachine.h"
#include "em_cmu.h"
#include "em_eusart.h"
#include "em_gpio.h"
#include "machine_port.h"

#define SPI_DEFAULT_BAUDRATE 1000000
#define SPI_EUSART           MACHINE_NAME(EUSART, MACHINE_SPI_EUSART_NO, )
#define SPI_EUSART_NO        MACHINE_SPI_EUSART_NO
#define SPI_CLOCK            MACHINE_NAME(cmuClock_EUSART, MACHINE_SPI_EUSART_NO, )
#define SPI_SCK_PORT         MACHINE_SPI_SCK_PORT
#define SPI_SCK_PIN          MACHINE_SPI_SCK_PIN
#define SPI_MOSI_PORT        MACHINE_SPI_MOSI_PORT
#define SPI_MOSI_PIN         MACHINE_SPI_MOSI_PIN
#define SPI_MISO_PORT        MACHINE_SPI_MISO_PORT
#define SPI_MISO_PIN         MACHINE_SPI_MISO_PIN

enum { FIRSTBIT_MSB = 0, FIRSTBIT_LSB = 1 };

typedef struct {
  mp_obj_base_t base;
  bool active;
  uint32_t baudrate;
  uint8_t polarity;
  uint8_t phase;
  uint8_t firstbit;
} machine_spi_obj_t;

static machine_spi_obj_t s_spi;
static volatile bool s_vm_busy;   // a VM transfer, or its configuration, is using the EUSART

static void spi_release(void)
{
  EUSART_Reset(SPI_EUSART);
  GPIO->EUSARTROUTE[SPI_EUSART_NO].ROUTEEN = 0;
  GPIO_PinModeSet(SPI_SCK_PORT, SPI_SCK_PIN, gpioModeDisabled, 0);
  GPIO_PinModeSet(SPI_MOSI_PORT, SPI_MOSI_PIN, gpioModeDisabled, 0);
  GPIO_PinModeSet(SPI_MISO_PORT, SPI_MISO_PIN, gpioModeDisabled, 0);
  s_spi.active = false;
}

static void spi_configure(machine_spi_obj_t *self)
{
  CMU_ClockEnable(cmuClock_GPIO, true);
  CMU_ClockEnable(SPI_CLOCK, true);
  // SCK idles at the clock's polarity, so a device sees no edge on the way in.
  GPIO_PinModeSet(SPI_SCK_PORT, SPI_SCK_PIN, gpioModePushPull, self->polarity);
  GPIO_PinModeSet(SPI_MOSI_PORT, SPI_MOSI_PIN, gpioModePushPull, 0);
  GPIO_PinModeSet(SPI_MISO_PORT, SPI_MISO_PIN, gpioModeInput, 0);

  static const EUSART_ClockMode_TypeDef modes[2][2] = {
    { eusartClockMode0, eusartClockMode1 },
    { eusartClockMode2, eusartClockMode3 },
  };
  // Without advanced settings the EUSART sends the least significant bit first
  // and drives a chip select of its own; this bus has neither.
  EUSART_SpiAdvancedInit_TypeDef adv = EUSART_SPI_ADVANCED_INIT_DEFAULT;
  adv.autoCsEnable = false;
  adv.msbFirst = self->firstbit == FIRSTBIT_MSB;
  EUSART_SpiInit_TypeDef init = EUSART_SPI_MASTER_INIT_DEFAULT_HF;
  init.bitRate = self->baudrate;
  init.clockMode = modes[self->polarity][self->phase];
  init.advancedSettings = &adv;
  EUSART_SpiInit(SPI_EUSART, &init);

  GPIO->EUSARTROUTE[SPI_EUSART_NO].SCLKROUTE = ((uint32_t)SPI_SCK_PORT << _GPIO_EUSART_SCLKROUTE_PORT_SHIFT)
                                               | ((uint32_t)SPI_SCK_PIN << _GPIO_EUSART_SCLKROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[SPI_EUSART_NO].TXROUTE = ((uint32_t)SPI_MOSI_PORT << _GPIO_EUSART_TXROUTE_PORT_SHIFT)
                                             | ((uint32_t)SPI_MOSI_PIN << _GPIO_EUSART_TXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[SPI_EUSART_NO].RXROUTE = ((uint32_t)SPI_MISO_PORT << _GPIO_EUSART_RXROUTE_PORT_SHIFT)
                                             | ((uint32_t)SPI_MISO_PIN << _GPIO_EUSART_RXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[SPI_EUSART_NO].ROUTEEN = GPIO_EUSART_ROUTEEN_TXPEN | GPIO_EUSART_ROUTEEN_SCLKPEN;
  self->active = true;
}

void machine_spi_deinit_all(void)
{
  s_vm_busy = true;
  if (s_spi.active) {
    spi_release();
  }
  s_vm_busy = false;
}

static void machine_spi_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  machine_spi_obj_t *self = MP_OBJ_TO_PTR(self_in);
  mp_printf(print, "SPI(0, baudrate=%u, polarity=%u, phase=%u, firstbit=%s, "
            "sck=P%c%02u, mosi=P%c%02u, miso=P%c%02u)",
            (unsigned)self->baudrate, self->polarity, self->phase, self->firstbit == FIRSTBIT_MSB ? "MSB" : "LSB",
            'A' + SPI_SCK_PORT, SPI_SCK_PIN, 'A' + SPI_MOSI_PORT, SPI_MOSI_PIN, 'A' + SPI_MISO_PORT, SPI_MISO_PIN);
}

// init() and the constructor share these: absent ones keep their value.
static void spi_init_args(machine_spi_obj_t *self, size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
  enum { ARG_baudrate, ARG_polarity, ARG_phase, ARG_bits, ARG_firstbit };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_baudrate, MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_polarity, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_phase, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_bits, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = 8 } },
    { MP_QSTR_firstbit, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  if (args[ARG_bits].u_int != 8) {
    mp_raise_ValueError(MP_ERROR_TEXT("bits: 8"));
  }
  if (args[ARG_baudrate].u_int != -1) {
    if (args[ARG_baudrate].u_int <= 0) {
      mp_raise_ValueError(MP_ERROR_TEXT("baudrate"));
    }
    self->baudrate = (uint32_t)args[ARG_baudrate].u_int;
  }
  if (args[ARG_polarity].u_int != -1) {
    self->polarity = args[ARG_polarity].u_int ? 1 : 0;
  }
  if (args[ARG_phase].u_int != -1) {
    self->phase = args[ARG_phase].u_int ? 1 : 0;
  }
  if (args[ARG_firstbit].u_int != -1) {
    if (args[ARG_firstbit].u_int != FIRSTBIT_MSB && args[ARG_firstbit].u_int != FIRSTBIT_LSB) {
      mp_raise_ValueError(MP_ERROR_TEXT("firstbit"));
    }
    self->firstbit = (uint8_t)args[ARG_firstbit].u_int;
  }
}

static void spi_configure_vm(machine_spi_obj_t *self)
{
  s_vm_busy = true;
  spi_configure(self);
  s_vm_busy = false;
}

static mp_obj_t machine_spi_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                     const mp_obj_t *all_args)
{
  mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
  if (mp_obj_get_int(all_args[0]) != 0) {
    mp_raise_ValueError(MACHINE_SPI_ONE_BUS);
  }
  machine_pin_check_bus(MACHINE_SPI_PINS);
  machine_spi_obj_t *self = &s_spi;
  self->base.type = type;
  self->baudrate = SPI_DEFAULT_BAUDRATE;
  self->polarity = 0;
  self->phase = 0;
  self->firstbit = FIRSTBIT_MSB;
  mp_map_t kw_args;
  mp_map_init_fixed_table(&kw_args, n_kw, all_args + n_args);
  spi_init_args(self, n_args - 1, all_args + 1, &kw_args);
  spi_configure_vm(self);
  return MP_OBJ_FROM_PTR(self);
}

static void machine_spi_init(mp_obj_base_t *self_in, size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args)
{
  machine_spi_obj_t *self = (machine_spi_obj_t *)self_in;
  spi_init_args(self, n_args, pos_args, kw_args);
  spi_configure_vm(self);
}

static void machine_spi_deinit(mp_obj_base_t *self_in)
{
  (void)self_in;
  machine_spi_deinit_all();
}

static void machine_spi_transfer(mp_obj_base_t *self_in, size_t len, const uint8_t *src, uint8_t *dest)
{
  machine_spi_obj_t *self = (machine_spi_obj_t *)self_in;
  if (!self->active) {
    mp_raise_OSError(MP_EPERM);   // deinit(), or the VM restarted under this object
  }
  s_vm_busy = true;
  for (size_t i = 0; i < len; i++) {
    uint8_t rx = (uint8_t)EUSART_Spi_TxRx(SPI_EUSART, src != NULL ? src[i] : 0xFF);
    if (dest != NULL) {
      dest[i] = rx;
    }
  }
  s_vm_busy = false;
}

// ----------------------------------------------------- the core's frames

bool machine_spi_uses_pin(unsigned int index)
{
  return s_spi.active && MACHINE_SPI_USES(index);
}

bool machine_spi_vm_busy(void)
{
  return s_vm_busy;
}

// One frame for the core, with chip select @p cs (active low) around it, at
// @p baudrate in SPI mode @p mode (polarity << 1 | phase), MSB first. From the
// core's tick interrupt, or a task with that interrupt masked; the caller has
// checked machine_spi_vm_busy() and that every chip select is high. With an
// application bus whose configuration differs, the EUSART is set for the frame
// and back at once; with none, the pins are the core's for the frame and back
// to disabled after.
void machine_spi_core_xfer(mp_hal_pin_obj_t cs, uint32_t baudrate, uint8_t mode, const uint8_t *tx, uint8_t *rx,
                           size_t len)
{
  machine_spi_obj_t cfg = { .baudrate = baudrate, .polarity = (mode >> 1) & 1U, .phase = mode & 1U,
                            .firstbit = FIRSTBIT_MSB };
  bool vm_active = s_spi.active;
  bool same = vm_active && s_spi.baudrate == cfg.baudrate && s_spi.polarity == cfg.polarity
              && s_spi.phase == cfg.phase && s_spi.firstbit == cfg.firstbit;
  if (!same) {
    spi_configure(&cfg);
  }
  GPIO_PinModeSet((GPIO_Port_TypeDef)cs->port, cs->pin, gpioModePushPull, 1);
  GPIO_PinOutClear((GPIO_Port_TypeDef)cs->port, cs->pin);
  for (size_t i = 0; i < len; i++) {
    uint8_t b = (uint8_t)EUSART_Spi_TxRx(SPI_EUSART, tx[i]);
    if (rx != NULL) {
      rx[i] = b;
    }
  }
  GPIO_PinOutSet((GPIO_Port_TypeDef)cs->port, cs->pin);
  if (vm_active && !same) {
    spi_configure(&s_spi);
  } else if (!vm_active) {
    spi_release();   // no application bus: the pins go back to disabled
  }
}

static const mp_machine_spi_p_t machine_spi_p = {
  .init = machine_spi_init,
  .deinit = machine_spi_deinit,
  .transfer = machine_spi_transfer,
};

MP_DEFINE_CONST_OBJ_TYPE(
  machine_spi_type,
  MP_QSTR_SPI,
  MP_TYPE_FLAG_NONE,
  make_new, machine_spi_make_new,
  print, machine_spi_print,
  protocol, &machine_spi_p,
  locals_dict, &mp_machine_spi_locals_dict
);
