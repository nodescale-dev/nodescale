// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// machine.UART on the node's main SoC (TheoryOfOps.md 5.10), included by
// extmod/machine_uart.c through MICROPY_PY_MACHINE_UART_INCLUDEFILE.
//
// One port, UART(0), on the EUSART and pins the board's machine_board.h names
// (on a WP2, EUSART2 on the mikroBUS socket). No flow control. The pins stay
// disabled until an application constructs the port, and go back to disabled
// when the VM restarts (machine_uart_deinit_all()).
//
// Reception is interrupt driven: the RX interrupt empties the EUSART's FIFO
// into a 1 KB ring and wakes the VM, so read() and select/asyncio wait without
// polling. 1 KB holds about 90 ms at 115200 baud; a byte that arrives to a full
// ring is counted and dropped. Transmission is interrupt driven too: write()
// copies into a 256-byte ring (waiting while it is full) and the TX interrupt
// keeps the 16-frame FIFO fed, so a write leaves the wire without a gap however
// long the VM is preempted. Both interrupts run at the interrupt manager's
// default priority (5), at which the kernel may be called (vm_wake()).
//
// RS-485 (de=Pin): the core raises DE before the first byte of a write and
// drops it from the transmit-complete interrupt, once the ring and the FIFO are
// empty and the last stop bit has gone, a few microseconds after it, where a
// drop from Python would be late by however long the VM is preempted (a Modbus
// device may answer 1.8 ms after a request at 19200). What arrives while DE is
// up is discarded: the node's own echo, or nothing with the receiver off. The
// rest is the application's: framing, parity per transaction (init(parity=)),
// and a glitch byte the transceiver may make as the bus turns around (a
// leading 0xFF, which an application may drop).

#include "py/mperrno.h"
#include "py/ringbuf.h"
#include "py/stream.h"
#include "em_cmu.h"
#include "em_eusart.h"
#include "em_gpio.h"
#include "machine_port.h"
#include "vm.h"

#define UART_EUSART       MACHINE_NAME(EUSART, MACHINE_UART_EUSART_NO, )
#define UART_EUSART_NO    MACHINE_UART_EUSART_NO
#define UART_CLOCK        MACHINE_NAME(cmuClock_EUSART, MACHINE_UART_EUSART_NO, )
#define UART_RX_IRQn      MACHINE_NAME(EUSART, MACHINE_UART_EUSART_NO, _RX_IRQn)
#define UART_TX_IRQn      MACHINE_NAME(EUSART, MACHINE_UART_EUSART_NO, _TX_IRQn)
#define UART_RX_IRQHandler MACHINE_NAME(EUSART, MACHINE_UART_EUSART_NO, _RX_IRQHandler)
#define UART_TX_IRQHandler MACHINE_NAME(EUSART, MACHINE_UART_EUSART_NO, _TX_IRQHandler)
#define UART_TX_PORT      MACHINE_UART_TX_PORT
#define UART_TX_PIN       MACHINE_UART_TX_PIN
#define UART_RX_PORT      MACHINE_UART_RX_PORT
#define UART_RX_PIN       MACHINE_UART_RX_PIN
#define UART_RXBUF        1024
#define UART_TXBUF        256
#define UART_TX_TIMEOUT_MS 100   // the ring stays full this long: the EUSART stopped

#define MICROPY_PY_MACHINE_UART_CLASS_CONSTANTS

struct _machine_uart_obj_t {
  mp_obj_base_t base;
  bool active;
  uint32_t baudrate;
  uint8_t bits;
  int8_t parity;      // -1 none, 0 even, 1 odd
  uint8_t stop;
  uint16_t timeout;       // ms to wait for the first byte of a read
  uint16_t timeout_char;  // ms to wait between bytes
  mp_hal_pin_obj_t de;    // RS-485 driver enable, NULL for none
};

static machine_uart_obj_t s_uart;
static uint8_t s_rx_storage[UART_RXBUF];
static ringbuf_t s_rx = { s_rx_storage, sizeof(s_rx_storage), 0, 0 };
static volatile uint32_t s_rx_dropped;
static uint8_t s_tx_storage[UART_TXBUF];
static ringbuf_t s_tx = { s_tx_storage, sizeof(s_tx_storage), 0, 0 };
static volatile bool s_de_up;   // DE is raised: a write is on the wire

static void de_set(bool up)
{
  const machine_pin_obj_t *de = s_uart.de;
  if (up) {
    GPIO_PinOutSet((GPIO_Port_TypeDef)de->port, de->pin);
  } else {
    GPIO_PinOutClear((GPIO_Port_TypeDef)de->port, de->pin);
  }
  s_de_up = up;
}

// Empty the RX FIFO: into the ring, or away while DE is up (the echo).
static void rx_drain(void)
{
  while (UART_EUSART->STATUS & EUSART_STATUS_RXFL) {
    uint8_t c = (uint8_t)UART_EUSART->RXDATA;
    if (!s_de_up && ringbuf_put(&s_rx, c) < 0) {
      s_rx_dropped++;
    }
  }
}

void UART_RX_IRQHandler(void)
{
  bool was_empty = ringbuf_avail(&s_rx) == 0;
  rx_drain();
  EUSART_IntClear(UART_EUSART, EUSART_IF_RXFL | EUSART_IF_RXOF);
  if (was_empty && ringbuf_avail(&s_rx) != 0) {
    vm_wake();
  }
}

// While TXFL is enabled: feed the FIFO from the ring, by the STATUS level (the
// flag is an event, and tx_kick() pends this handler without one); with the
// ring empty, wait for TXC instead. TXC: the last stop bit has gone, so drop
// DE, after taking the echo of that last byte out of the RX FIFO. A write that
// adds to the ring goes back to TXFL (tx_kick()), so TXC is only acted on with
// the ring empty.
void UART_TX_IRQHandler(void)
{
  uint32_t ien = UART_EUSART->IEN;
  if (ien & EUSART_IEN_TXFL) {
    EUSART_IntClear(UART_EUSART, EUSART_IF_TXFL);
    while ((UART_EUSART->STATUS & EUSART_STATUS_TXFL) && ringbuf_avail(&s_tx) > 0) {
      UART_EUSART->TXDATA = (uint32_t)ringbuf_get(&s_tx);
    }
    if (ringbuf_avail(&s_tx) == 0) {
      EUSART_IntDisable(UART_EUSART, EUSART_IEN_TXFL);
      EUSART_IntClear(UART_EUSART, EUSART_IF_TXC);
      EUSART_IntEnable(UART_EUSART, EUSART_IEN_TXC);
      ien = EUSART_IEN_TXC;   // and look at once: it may have gone already
    }
    vm_wake();   // a writer may wait for room
  }
  if ((ien & EUSART_IEN_TXC) && (UART_EUSART->STATUS & EUSART_STATUS_TXC)) {
    EUSART_IntDisable(UART_EUSART, EUSART_IEN_TXC);
    EUSART_IntClear(UART_EUSART, EUSART_IF_TXC);
    if (s_de_up) {
      rx_drain();
      de_set(false);
    }
    vm_wake();   // flush() waits for this
  }
}

// After bytes go into the ring: DE up if it is down, and the FIFO fed from the
// interrupt.
static void tx_kick(void)
{
  NVIC_DisableIRQ(UART_TX_IRQn);
  if (s_uart.de != NULL && !s_de_up) {
    NVIC_DisableIRQ(UART_RX_IRQn);
    rx_drain();   // what came before the write is the application's
    de_set(true);
    NVIC_EnableIRQ(UART_RX_IRQn);
  }
  EUSART_IntDisable(UART_EUSART, EUSART_IEN_TXC);
  EUSART_IntEnable(UART_EUSART, EUSART_IEN_TXFL);
  NVIC_SetPendingIRQ(UART_TX_IRQn);   // TXFL is a level: start feeding now
  NVIC_EnableIRQ(UART_TX_IRQn);
}

// Everything written has left the wire (and DE, if any, is down).
static bool tx_idle(void)
{
  return ringbuf_avail(&s_tx) == 0 && (UART_EUSART->STATUS & EUSART_STATUS_TXC) && !s_de_up;
}

static void de_release(void)
{
  if (s_uart.de != NULL) {
    GPIO_PinModeSet((GPIO_Port_TypeDef)s_uart.de->port, s_uart.de->pin, gpioModeDisabled, 0);
    s_uart.de = NULL;
  }
  s_de_up = false;
}

static void uart_release(void)
{
  NVIC_DisableIRQ(UART_RX_IRQn);
  NVIC_DisableIRQ(UART_TX_IRQn);
  EUSART_Reset(UART_EUSART);
  GPIO->EUSARTROUTE[UART_EUSART_NO].ROUTEEN = 0;
  GPIO_PinModeSet(UART_TX_PORT, UART_TX_PIN, gpioModeDisabled, 0);
  GPIO_PinModeSet(UART_RX_PORT, UART_RX_PIN, gpioModeDisabled, 0);
  de_release();
  s_uart.active = false;
}

bool machine_uart_uses_pin(unsigned int index)
{
  return s_uart.active && (MACHINE_UART_USES(index) || (s_uart.de != NULL && s_uart.de->index == index));
}

void machine_uart_deinit_all(void)
{
  if (s_uart.active) {
    uart_release();
  }
}

static void uart_configure(machine_uart_obj_t *self)
{
  NVIC_DisableIRQ(UART_RX_IRQn);
  NVIC_DisableIRQ(UART_TX_IRQn);
  CMU_ClockEnable(cmuClock_GPIO, true);
  CMU_ClockEnable(UART_CLOCK, true);
  GPIO_PinModeSet(UART_TX_PORT, UART_TX_PIN, gpioModePushPull, 1);   // idles high
  GPIO_PinModeSet(UART_RX_PORT, UART_RX_PIN, gpioModeInputPull, 1);  // a floating RX reads idle

  EUSART_UartInit_TypeDef init = EUSART_UART_INIT_DEFAULT_HF;
  init.baudrate = self->baudrate;
  init.databits = self->bits == 7 ? eusartDataBits7 : eusartDataBits8;
  init.parity = self->parity < 0 ? eusartNoParity : self->parity == 0 ? eusartEvenParity : eusartOddParity;
  init.stopbits = self->stop == 2 ? eusartStopbits2 : eusartStopbits1;
  EUSART_UartInitHf(UART_EUSART, &init);

  GPIO->EUSARTROUTE[UART_EUSART_NO].TXROUTE = ((uint32_t)UART_TX_PORT << _GPIO_EUSART_TXROUTE_PORT_SHIFT)
                                              | ((uint32_t)UART_TX_PIN << _GPIO_EUSART_TXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[UART_EUSART_NO].RXROUTE = ((uint32_t)UART_RX_PORT << _GPIO_EUSART_RXROUTE_PORT_SHIFT)
                                              | ((uint32_t)UART_RX_PIN << _GPIO_EUSART_RXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[UART_EUSART_NO].ROUTEEN = GPIO_EUSART_ROUTEEN_TXPEN | GPIO_EUSART_ROUTEEN_RXPEN;

  // A reconfiguration drops whatever was still queued, as a new EUSART would.
  s_rx.iget = s_rx.iput = 0;
  s_tx.iget = s_tx.iput = 0;
  s_rx_dropped = 0;
  if (self->de != NULL) {
    GPIO_PinModeSet((GPIO_Port_TypeDef)self->de->port, self->de->pin, gpioModePushPull, 0);
  }
  s_de_up = false;
  EUSART_IntClear(UART_EUSART, _EUSART_IF_MASK);
  EUSART_IntEnable(UART_EUSART, EUSART_IEN_RXFL);
  NVIC_ClearPendingIRQ(UART_RX_IRQn);
  NVIC_ClearPendingIRQ(UART_TX_IRQn);
  NVIC_EnableIRQ(UART_RX_IRQn);
  NVIC_EnableIRQ(UART_TX_IRQn);
  self->active = true;
}

static void check_active(machine_uart_obj_t *self)
{
  if (!self->active) {
    mp_raise_OSError(MP_EPERM);   // deinit(), or the VM restarted under this object
  }
}

static void mp_machine_uart_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
  (void)kind;
  machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
  mp_printf(print, "UART(0, baudrate=%u, bits=%u, parity=", (unsigned)self->baudrate, self->bits);
  if (self->parity < 0) {
    mp_print_str(print, "None");
  } else {
    mp_printf(print, "%d", self->parity);
  }
  mp_printf(print, ", stop=%u, tx=P%c%02u, rx=P%c%02u", self->stop, 'A' + UART_TX_PORT, UART_TX_PIN,
            'A' + UART_RX_PORT, UART_RX_PIN);
  if (self->de != NULL) {
    mp_printf(print, ", de=%q", self->de->name);
  }
  mp_printf(print, ", timeout=%u, timeout_char=%u, rxbuf=%u, txbuf=%u, dropped=%u)",
            self->timeout, self->timeout_char, UART_RXBUF, UART_TXBUF, (unsigned)s_rx_dropped);
}

// init() and the constructor share these: absent ones keep their value.
static void mp_machine_uart_init_helper(machine_uart_obj_t *self, size_t n_args, const mp_obj_t *pos_args,
                                        mp_map_t *kw_args)
{
  enum { ARG_baudrate, ARG_bits, ARG_parity, ARG_stop, ARG_timeout, ARG_timeout_char, ARG_de };
  static const mp_arg_t allowed_args[] = {
    { MP_QSTR_baudrate, MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_bits, MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_parity, MP_ARG_OBJ, { .u_rom_obj = MP_ROM_INT(-2) } },
    { MP_QSTR_stop, MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_timeout, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_timeout_char, MP_ARG_KW_ONLY | MP_ARG_INT, { .u_int = -1 } },
    { MP_QSTR_de, MP_ARG_KW_ONLY | MP_ARG_OBJ, { .u_rom_obj = MP_ROM_INT(-1) } },
  };
  mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
  mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);

  if (args[ARG_baudrate].u_int != -1) {
    if (args[ARG_baudrate].u_int < 300 || args[ARG_baudrate].u_int > 3000000) {
      mp_raise_ValueError(MP_ERROR_TEXT("baudrate"));
    }
    self->baudrate = (uint32_t)args[ARG_baudrate].u_int;
  }
  if (args[ARG_bits].u_int != -1) {
    // The receive ring holds bytes, so no 9-bit frames.
    if (args[ARG_bits].u_int != 7 && args[ARG_bits].u_int != 8) {
      mp_raise_ValueError(MP_ERROR_TEXT("bits: 7 or 8"));
    }
    self->bits = (uint8_t)args[ARG_bits].u_int;
  }
  mp_obj_t parity = args[ARG_parity].u_obj;
  if (parity == mp_const_none) {
    self->parity = -1;
  } else if (parity != MP_OBJ_NEW_SMALL_INT(-2)) {
    self->parity = (int8_t)(mp_obj_get_int(parity) & 1);
  }
  if (args[ARG_stop].u_int != -1) {
    if (args[ARG_stop].u_int != 1 && args[ARG_stop].u_int != 2) {
      mp_raise_ValueError(MP_ERROR_TEXT("stop: 1 or 2"));
    }
    self->stop = (uint8_t)args[ARG_stop].u_int;
  }
  if (args[ARG_timeout].u_int != -1) {
    self->timeout = (uint16_t)MIN(args[ARG_timeout].u_int, 0xFFFF);
  }
  if (args[ARG_timeout_char].u_int != -1) {
    self->timeout_char = (uint16_t)MIN(args[ARG_timeout_char].u_int, 0xFFFF);
  }
  mp_obj_t de = args[ARG_de].u_obj;
  if (de != MP_OBJ_NEW_SMALL_INT(-1)) {
    mp_hal_pin_obj_t pin = de == mp_const_none ? NULL : mp_hal_get_pin_obj(de);
    if (pin != NULL && pin->port == UART_TX_PORT && (pin->pin == UART_TX_PIN || pin->pin == UART_RX_PIN)) {
      mp_raise_ValueError(MP_ERROR_TEXT("de: not the UART's own TX or RX"));
    }
    if (self->active && self->de != pin) {
      NVIC_DisableIRQ(UART_TX_IRQn);
      de_release();   // the old pin goes back to disabled
    }
    self->de = pin;
  }
  uart_configure(self);
}

static mp_obj_t mp_machine_uart_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw,
                                         const mp_obj_t *args)
{
  mp_arg_check_num(n_args, n_kw, 1, MP_OBJ_FUN_ARGS_MAX, true);
  if (mp_obj_get_int(args[0]) != 0) {
    mp_raise_ValueError(MACHINE_UART_ONE_PORT);
  }
  machine_pin_check_bus(MACHINE_UART_PINS);
  machine_uart_obj_t *self = &s_uart;
  self->base.type = type;
  self->baudrate = 115200;
  self->bits = 8;
  self->parity = -1;
  self->stop = 1;
  self->timeout = 0;
  self->timeout_char = 1;
  if (self->active) {
    NVIC_DisableIRQ(UART_TX_IRQn);
    de_release();   // a new port starts without DE, as with every other default
  }
  self->de = NULL;
  mp_map_t kw_args;
  mp_map_init_fixed_table(&kw_args, n_kw, args + n_args);
  mp_machine_uart_init_helper(self, n_args - 1, args + 1, &kw_args);
  return MP_OBJ_FROM_PTR(self);
}

static void mp_machine_uart_deinit(machine_uart_obj_t *self)
{
  (void)self;
  machine_uart_deinit_all();
}

static mp_int_t mp_machine_uart_any(machine_uart_obj_t *self)
{
  check_active(self);
  return ringbuf_avail(&s_rx);
}

static bool mp_machine_uart_txdone(machine_uart_obj_t *self)
{
  check_active(self);
  return tx_idle();
}

// Queue @p size bytes, waiting while the ring is full; how many went in, fewer
// when it stayed full for the timeout (the EUSART stopped).
static mp_uint_t tx_queue(const uint8_t *buf, mp_uint_t size)
{
  mp_uint_t n = 0;
  mp_uint_t start = mp_hal_ticks_ms();
  while (n < size) {
    mp_uint_t put = 0;
    NVIC_DisableIRQ(UART_TX_IRQn);
    while (n < size && ringbuf_put(&s_tx, buf[n]) == 0) {
      n++;
      put++;
    }
    NVIC_EnableIRQ(UART_TX_IRQn);
    if (put != 0) {
      tx_kick();
      start = mp_hal_ticks_ms();
      continue;
    }
    mp_uint_t elapsed = mp_hal_ticks_ms() - start;
    if (elapsed > UART_TX_TIMEOUT_MS) {
      break;
    }
    mp_event_wait_ms(UART_TX_TIMEOUT_MS - elapsed);
  }
  return n;
}

static mp_int_t mp_machine_uart_readchar(machine_uart_obj_t *self)
{
  uint8_t c;
  int errcode;
  return mp_machine_uart_read(MP_OBJ_FROM_PTR(self), &c, 1, &errcode) == 1 ? c : -1;
}

static void mp_machine_uart_writechar(machine_uart_obj_t *self, uint16_t data)
{
  check_active(self);
  uint8_t c = (uint8_t)data;
  if (tx_queue(&c, 1) != 1) {
    mp_raise_OSError(MP_ETIMEDOUT);
  }
}

// Wait up to timeout for the first byte, then up to timeout_char for each
// next one, returning what arrived when a wait runs out.
static mp_uint_t mp_machine_uart_read(mp_obj_t self_in, void *buf_in, mp_uint_t size, int *errcode)
{
  machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
  check_active(self);
  uint8_t *buf = buf_in;
  mp_uint_t n = 0;
  mp_uint_t wait = self->timeout;
  mp_uint_t start = mp_hal_ticks_ms();
  while (n < size) {
    int c = ringbuf_get(&s_rx);
    if (c >= 0) {
      buf[n++] = (uint8_t)c;
      wait = self->timeout_char;
      start = mp_hal_ticks_ms();
      continue;
    }
    mp_uint_t elapsed = mp_hal_ticks_ms() - start;
    if (elapsed >= wait) {
      break;
    }
    mp_event_wait_ms(wait - elapsed);
  }
  if (n == 0 && size > 0) {
    *errcode = MP_EAGAIN;
    return MP_STREAM_ERROR;
  }
  return n;
}

static mp_uint_t mp_machine_uart_write(mp_obj_t self_in, const void *buf_in, mp_uint_t size, int *errcode)
{
  machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
  check_active(self);
  mp_uint_t n = tx_queue(buf_in, size);
  if (n == 0 && size > 0) {
    *errcode = MP_ETIMEDOUT;
    return MP_STREAM_ERROR;
  }
  return n;
}

static mp_uint_t mp_machine_uart_ioctl(mp_obj_t self_in, mp_uint_t request, uintptr_t arg, int *errcode)
{
  machine_uart_obj_t *self = MP_OBJ_TO_PTR(self_in);
  if (request == MP_STREAM_POLL) {
    mp_uint_t ret = 0;
    if (!self->active) {
      return MP_STREAM_POLL_NVAL;
    }
    if ((arg & MP_STREAM_POLL_RD) && ringbuf_avail(&s_rx) > 0) {
      ret |= MP_STREAM_POLL_RD;
    }
    if ((arg & MP_STREAM_POLL_WR) && ringbuf_free(&s_tx) > 0) {
      ret |= MP_STREAM_POLL_WR;
    }
    return ret;
  }
  if (request == MP_STREAM_FLUSH) {
    check_active(self);
    // Long enough for a full ring at 2400 baud; at 300 a full one takes 8.5 s.
    mp_uint_t start = mp_hal_ticks_ms();
    while (!tx_idle()) {
      if (mp_hal_ticks_ms() - start > 1000) {
        *errcode = MP_ETIMEDOUT;
        return MP_STREAM_ERROR;
      }
      mp_event_wait_ms(1);
    }
    return 0;
  }
  if (request == MP_STREAM_CLOSE) {
    machine_uart_deinit_all();
    return 0;
  }
  *errcode = MP_EINVAL;
  return MP_STREAM_ERROR;
}
