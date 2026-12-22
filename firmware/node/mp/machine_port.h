// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The port's machine classes (TheoryOfOps.md 5.10): what the VM calls.
#pragma once

#include "mphalport.h"
#include "machine_board.h"   // the board's application pins and buses

// What the board's header states twice must agree, and fit the pin masks.
// A peripheral is named by its number alone (MACHINE_I2C_NO and the like), and
// MACHINE_NAME(EUSART, 2, _RX_IRQn) gives EUSART2_RX_IRQn.
#define MACHINE_NAME_(a, n, b)  a##n##b
#define MACHINE_NAME(a, n, b)   MACHINE_NAME_(a, n, b)
#define MACHINE_MASK_OF_(uses, i)  ((uses(i)) ? (1u << (i)) : 0u)
#define MACHINE_MASK_OF8_(uses, i) \
  (MACHINE_MASK_OF_(uses, (i)) | MACHINE_MASK_OF_(uses, (i) + 1) | MACHINE_MASK_OF_(uses, (i) + 2) | \
   MACHINE_MASK_OF_(uses, (i) + 3) | MACHINE_MASK_OF_(uses, (i) + 4) | MACHINE_MASK_OF_(uses, (i) + 5) | \
   MACHINE_MASK_OF_(uses, (i) + 6) | MACHINE_MASK_OF_(uses, (i) + 7))
// The mask of the pins uses(i) is true for.
#define MACHINE_MASK_OF(uses) \
  (MACHINE_MASK_OF8_(uses, 0) | MACHINE_MASK_OF8_(uses, 8) | MACHINE_MASK_OF8_(uses, 16) | MACHINE_MASK_OF8_(uses, 24))
_Static_assert(MACHINE_PIN_COUNT >= 1 && MACHINE_PIN_COUNT <= 32, "the pin masks are 32 bits");
_Static_assert(MACHINE_MASK_OF(MACHINE_I2C_USES) == MACHINE_I2C_PINS, "MACHINE_I2C_USES and _PINS disagree");
_Static_assert((MACHINE_I2C_PINS >> MACHINE_PIN_COUNT) == 0, "an I2C pin beyond MACHINE_PIN_COUNT");
_Static_assert(MACHINE_MASK_OF(MACHINE_SPI_USES) == MACHINE_SPI_PINS, "MACHINE_SPI_USES and _PINS disagree");
_Static_assert((MACHINE_SPI_PINS >> MACHINE_PIN_COUNT) == 0, "an SPI pin beyond MACHINE_PIN_COUNT");
#if defined(MACHINE_UART_EUSART_NO)   // a board may have no UART for applications
_Static_assert(MACHINE_MASK_OF(MACHINE_UART_USES) == MACHINE_UART_PINS, "MACHINE_UART_USES and _PINS disagree");
_Static_assert((MACHINE_UART_PINS >> MACHINE_PIN_COUNT) == 0, "a UART pin beyond MACHINE_PIN_COUNT");
#endif

// Release everything an application constructed: controllers reset, pins
// back to disabled, Pin interrupts off. Called by the VM at each soft restart
// (TheoryOfOps.md 5.8); modmachine_port.c.
void machine_port_deinit_all(void);

// Schedule the handlers of the Pin interrupts that fired since the last call.
// The VM's event hook calls it (machine_pin.c).
void machine_pin_dispatch(void);

// Each class's own part of machine_port_deinit_all().
void machine_pin_deinit_all(void);
void machine_i2c_deinit_all(void);
void machine_spi_deinit_all(void);
void machine_adc_deinit_all(void);
void machine_pwm_deinit_all(void);
void machine_counter_deinit_all(void);

// Make @p pin an input if the application has not configured it (a pull it
// set stays), and count it among the pins a VM restart returns to disabled.
// For a class that reads a pin it does not drive (Counter).
void machine_pin_claim_input(mp_hal_pin_obj_t pin);

// The application pin a Pin or board name names, whoever holds it: nodescale.safe
// takes the pins it holds through this (mp_hal_get_pin_obj() refuses them).
mp_hal_pin_obj_t machine_pin_lookup(mp_obj_t id);

// Raise ValueError if a safe output holds any pin in @p mask (bits by index):
// for a bus's constructor, whose pins are fixed.
void machine_pin_check_bus(uint32_t mask);

// The machine class that drives or reads application pin
// @p index now, as "PWM", or NULL: nodescale.safe refuses such a pin.
const char *machine_port_pin_user(unsigned int index);
bool machine_pwm_uses_pin(unsigned int index);
#if MICROPY_PY_MACHINE_UART
void machine_uart_deinit_all(void);
bool machine_uart_uses_pin(unsigned int index);
#else
// A board with no UART (machine_board.h): nothing to release, no pin held.
static inline void machine_uart_deinit_all(void) {}
static inline bool machine_uart_uses_pin(unsigned int index) { (void)index; return false; }
#endif
bool machine_spi_uses_pin(unsigned int index);
bool machine_i2c_uses_pin(unsigned int index);
bool machine_counter_uses_pin(unsigned int index);

// The application pin by its index (0 to 11, mikroBUS order), or NULL: for the
// core's C, which keeps pins by index.
mp_hal_pin_obj_t machine_pin_by_index(unsigned int index);

// The core's frames on the application buses (safe_out.c), from its tick
// interrupt or a task with it masked: never while the VM's own transfer runs.
bool machine_spi_vm_busy(void);
void machine_spi_core_xfer(mp_hal_pin_obj_t cs, uint32_t baudrate, uint8_t mode, const uint8_t *tx, uint8_t *rx,
                           size_t len);
bool machine_i2c_vm_busy(void);
int machine_i2c_core_write(uint32_t freq, uint8_t addr, const uint8_t *data, size_t len);
