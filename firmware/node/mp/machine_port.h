// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The port's machine classes (TheoryOfOps.md 5.10): what the VM calls.
#pragma once

#include "mphalport.h"
#include "machine_board.h"   // the board's application pins and buses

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
void machine_uart_deinit_all(void);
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
bool machine_uart_uses_pin(unsigned int index);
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
