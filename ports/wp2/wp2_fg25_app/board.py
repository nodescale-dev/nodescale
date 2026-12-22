# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# The node's names for what an application may drive (TheoryOfOps.md
# 5.10, ports/wp2/WP2Hardware.md section 5). Frozen into the core image.
#
# The pins are the mikroBUS socket's twelve; every other pin is the core's, and
# machine refuses it. The socket's I2C pair is also the Qwiic connector (J7):
# one bus, I2C0 on SCL PC09 / SDA PC10, with the board's 10 kOhm pull-ups.
#
#     import machine, board
#     i2c = machine.I2C(board.QWIIC_I2C, freq=400_000)
#     spi = machine.SPI(board.MB1_SPI, baudrate=4_000_000)
#     cs = machine.Pin(board.MB1_CS, machine.Pin.OUT, value=1)
#     uart = machine.UART(board.MB1_UART, 9600)
#     adc = machine.ADC(board.MB1_AN)
#     pwm = machine.PWM(board.MB1_PWM, freq=1000, duty_u16=32768)
#     irq = machine.Pin(board.MB1_INT, machine.Pin.IN, machine.Pin.PULL_UP)

# Buses, by id.
QWIIC_I2C = 0
MB1_I2C = 0
MB1_SPI = 0     # EUSART3: SCK, MOSI, MISO below; CS is a Pin
MB1_UART = 0    # EUSART2: the node's TX on MB1_TX, RX on MB1_RX

# Pins, for machine.Pin, ADC, PWM, SoftI2C, onewire and time_pulse_us.
MB1_AN = "PC00"
MB1_RST = "PC01"    # 10 kOhm pull-up on the board: the module out of reset
MB1_CS = "PB03"     # 10 kOhm pull-up on the board
MB1_SCK = "PB02"
MB1_MISO = "PB00"
MB1_MOSI = "PB01"
MB1_PWM = "PC05"
MB1_INT = "PC06"
MB1_RX = "PC07"     # the node receives
MB1_TX = "PC08"     # the node sends
MB1_SCL = "PC09"    # also Qwiic SCL; 10 kOhm pull-up
MB1_SDA = "PC10"    # also Qwiic SDA; 10 kOhm pull-up
