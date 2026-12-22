# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# The xG24 dev kit's (BRD2606A) names for what an application may drive
# (TheoryOfOps.md 5.10, machine_board.h beside this file). Frozen into the
# kit's core image. Every other pin is the core's or the kit's, and machine
# refuses it. The kit has no machine.UART.
#
#     import machine, board
#     i2c = machine.I2C(board.QWIIC_I2C, freq=400_000)
#     machine.Pin(board.IMU_EN, machine.Pin.OUT, value=1)   # power the IMU
#     spi = machine.SPI(board.IMU_SPI, baudrate=4_000_000)
#     cs = machine.Pin(board.IMU_CS, machine.Pin.OUT, value=1)
#     btn = machine.Pin(board.BTN0, machine.Pin.IN, machine.Pin.PULL_UP)

# Buses, by id.
QWIIC_I2C = 0   # I2C1: SCL PC04, SDA PC05; no pull-ups on the kit: the module brings them
IMU_SPI = 0     # EUSART1: SCK, MOSI, MISO below; CS is a Pin

# Pins, for machine.Pin, ADC, PWM, SoftI2C, onewire and time_pulse_us.
IMU_CS = "PB00"
IMU_SCK = "PB01"
IMU_MISO = "PB02"
IMU_MOSI = "PB03"
IMU_EN = "PC09"     # high powers the IMU
QWIIC_SCL = "PC04"
QWIIC_SDA = "PC05"
BTN0 = "PB04"       # low while pressed
BTN1 = "PB05"       # low while pressed
