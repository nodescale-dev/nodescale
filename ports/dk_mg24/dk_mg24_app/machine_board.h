// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/*
 * What a Python application on the xG24 dev kit (BRD2606A) may drive
 * (TheoryOfOps.md 5.10): the pins and buses of MicroPython's machine classes
 * (firmware/node/mp/machine_*.c), which find this header on the image's
 * include path. board.py, beside it, names them for applications. They are
 * the Qwiic connector, the kit's IMU (an ICM-40627 on its own SPI bus, its
 * supply switched by PC09) and the two buttons, from the Simplicity SDK's
 * brd2606a board configuration. Every other pin is the core's or the kit's
 * (the VCOM, the LEDs, the antenna switch), and machine refuses it. The kit
 * has no free EUSART for a UART, so machine.UART is left out.
 */
#pragma once

// The application pins, by index. PIN(index, name, port, pin) is machine_pin.c's.
#define MACHINE_PIN_COUNT 9
#define MACHINE_PINS \
  PIN(0, PB00, B, 0),    /* IMU_CS */ \
  PIN(1, PB01, B, 1),    /* IMU_SCK */ \
  PIN(2, PB02, B, 2),    /* IMU_MISO, the IMU's SDO */ \
  PIN(3, PB03, B, 3),    /* IMU_MOSI, the IMU's SDI */ \
  PIN(4, PC09, C, 9),    /* IMU_EN, high powers the IMU */ \
  PIN(5, PC04, C, 4),    /* QWIIC_SCL */ \
  PIN(6, PC05, C, 5),    /* QWIIC_SDA */ \
  PIN(7, PB04, B, 4),    /* BTN0, low while pressed */ \
  PIN(8, PB05, B, 5),    /* BTN1, low while pressed */
#define MACHINE_PIN_ID_HINT      MP_ERROR_TEXT("Pin id: a name from board, such as board.BTN0")
#define MACHINE_COUNTER_SRC_HINT MP_ERROR_TEXT("src: the pin to count, such as board.BTN0")
// vm.c's help() line for machine.
#define MACHINE_HELP_LINE \
  "  machine: Pin, I2C, SoftI2C, SPI, ADC, PWM on the pins board names (board.BTN0, ...)\n"

// I2C(0): I2C1 on the Qwiic connector, SCL PC04 / SDA PC05 (pins 5 and 6),
// named board.QWIIC_I2C. The kit has no pull-ups on these lines (with nothing
// attached they read low), so a Qwiic module must bring its own, as most do.
#define MACHINE_I2C_NO         1   // I2C1
#define MACHINE_I2C_SCL_PORT   gpioPortC
#define MACHINE_I2C_SCL_PIN    4
#define MACHINE_I2C_SDA_PORT   gpioPortC
#define MACHINE_I2C_SDA_PIN    5
#define MACHINE_I2C_PINS       ((1u << 5) | (1u << 6))   // SCL, SDA
#define MACHINE_I2C_USES(i)    ((i) == 5 || (i) == 6)

// SPI(0): EUSART1 on the IMU's bus, SCK PB01, MOSI PB03, MISO PB02 (pins 1
// to 3), named board.IMU_SPI. Chip select is the application's: a Pin on
// board.IMU_CS or on any other application pin.
#define MACHINE_SPI_EUSART_NO  1   // EUSART1
#define MACHINE_SPI_SCK_PORT   gpioPortB
#define MACHINE_SPI_SCK_PIN    1
#define MACHINE_SPI_MOSI_PORT  gpioPortB
#define MACHINE_SPI_MOSI_PIN   3
#define MACHINE_SPI_MISO_PORT  gpioPortB
#define MACHINE_SPI_MISO_PIN   2
#define MACHINE_SPI_PINS       ((1u << 1) | (1u << 2) | (1u << 3))   // SCK, MISO, MOSI
#define MACHINE_SPI_USES(i)    ((i) >= 1 && (i) <= 3)
#define MACHINE_SPI_ONE_BUS    MP_ERROR_TEXT("SPI(0) is the one bus (board.IMU_SPI)")
