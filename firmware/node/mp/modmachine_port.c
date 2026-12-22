// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// The port's part of the machine module (extmod/modmachine.c includes this
// file through MICROPY_PY_MACHINE_INCLUDEFILE). TheoryOfOps.md 5.10: the
// classes for the board's application pins and buses (Pin, I2C, SoftI2C,
// SPI, UART, ADC, PWM, time_pulse_us, and onewire beside them; machine_board.h),
// each restricted to the pins board.py names. No reset, bootloader, sleep or raw register access: the
// core owns the chip.

#include "mphalport.h"
#include "machine_port.h"

static void mp_machine_idle(void)
{
  mp_hal_wfe(1);
}

const char *machine_port_pin_user(unsigned int index)
{
  return machine_pwm_uses_pin(index) ? "PWM"
         : machine_uart_uses_pin(index) ? "UART"
         : machine_spi_uses_pin(index) ? "SPI"
         : machine_i2c_uses_pin(index) ? "I2C"
         : machine_counter_uses_pin(index) ? "Counter"
         : NULL;
}

void machine_port_deinit_all(void)
{
  machine_counter_deinit_all();
  machine_pwm_deinit_all();
  machine_adc_deinit_all();
  machine_uart_deinit_all();
  machine_spi_deinit_all();
  machine_i2c_deinit_all();
  machine_pin_deinit_all();
}
