# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The board's names for what an application may drive, by role.

Frozen into the core (the reference board's is
``ports/wp2/wp2_fg25_app/board.py``). The names are the reference board's: the pins are the mikroBUS socket's twelve, and the
buses its I2C, SPI and UART. Every other pin is the core's, and ``machine``
refuses it. The socket's I2C
pair is also the Qwiic connector (J7): one bus, with the board's 10 kOhm
pull-ups. Board facts beyond these are
``ports/wp2/WP2Hardware.md``.

::

    import machine, board
    i2c = machine.I2C(board.QWIIC_I2C, freq=400_000)
    spi = machine.SPI(board.MB1_SPI, baudrate=4_000_000)
    cs = machine.Pin(board.MB1_CS, machine.Pin.OUT, value=1)
    uart = machine.UART(board.MB1_UART, 9600)
    adc = machine.ADC(board.MB1_AN)
    pwm = machine.PWM(board.MB1_PWM, freq=1000, duty_u16=32768)
    irq = machine.Pin(board.MB1_INT, machine.Pin.IN, machine.Pin.PULL_UP)
"""

from typing import Final

QWIIC_I2C: Final = 0
"""The one I2C bus, I2C0, on :data:`MB1_SCL` and :data:`MB1_SDA` (also the Qwiic connector's)."""

MB1_I2C: Final = 0
"""The same bus as :data:`QWIIC_I2C`, by its mikroBUS name."""

MB1_SPI: Final = 0
"""The one SPI bus, EUSART3, on :data:`MB1_SCK`, :data:`MB1_MOSI`, :data:`MB1_MISO`; chip select is a ``Pin``."""

MB1_UART: Final = 0
"""The one UART, EUSART2: the node sends on :data:`MB1_TX` and receives on :data:`MB1_RX`."""

MB1_AN: Final = "PC00"
"""Analog; ``machine.ADC(board.MB1_AN)``."""

MB1_RST: Final = "PC01"
"""10 kOhm pull-up on the board (the module out of reset)."""

MB1_CS: Final = "PB03"
"""SPI chip select, a ``Pin``; 10 kOhm pull-up on the board."""

MB1_SCK: Final = "PB02"
"""SPI clock."""

MB1_MISO: Final = "PB00"
"""SPI data in."""

MB1_MOSI: Final = "PB01"
"""SPI data out."""

MB1_PWM: Final = "PC05"
"""PWM; ``machine.PWM(board.MB1_PWM, ...)``."""

MB1_INT: Final = "PC06"
"""Interrupt from the module."""

MB1_RX: Final = "PC07"
"""UART: the node receives."""

MB1_TX: Final = "PC08"
"""UART: the node sends."""

MB1_SCL: Final = "PC09"
"""I2C clock, also Qwiic SCL; 10 kOhm pull-up on the board."""

MB1_SDA: Final = "PC10"
"""I2C data, also Qwiic SDA; 10 kOhm pull-up on the board."""
