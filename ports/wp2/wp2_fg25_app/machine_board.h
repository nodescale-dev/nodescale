// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/*
 * What a Python application on a WP2 may drive (TheoryOfOps.md 5.10): the
 * pins and buses of MicroPython's machine classes (firmware/node/mp/
 * machine_*.c), which find this header on the image's include path, as the
 * node core finds device_config.h. board.py, beside it, names them for
 * applications. They are the twelve pins of the mikroBUS socket (MB1), whose
 * I2C pair is also the Qwiic connector's (ports/wp2/WP2Hardware.md §4, §5).
 * Every other pin is the core's, and machine refuses it.
 */
#pragma once

// The application pins, by index, in mikroBUS order: AN RST CS SCK MISO MOSI
// | PWM INT RX TX SCL SDA. PIN(index, name, port, pin) is machine_pin.c's.
#define MACHINE_PIN_COUNT 12
#define MACHINE_PINS \
  PIN( 0, PC00, C, 0),    /* MB1_AN */ \
  PIN( 1, PC01, C, 1),    /* MB1_RST, 10 kOhm pull-up on the board */ \
  PIN( 2, PB03, B, 3),    /* MB1_CS, 10 kOhm pull-up */ \
  PIN( 3, PB02, B, 2),    /* MB1_SCK */ \
  PIN( 4, PB00, B, 0),    /* MB1_MISO */ \
  PIN( 5, PB01, B, 1),    /* MB1_MOSI */ \
  PIN( 6, PC05, C, 5),    /* MB1_PWM */ \
  PIN( 7, PC06, C, 6),    /* MB1_INT */ \
  PIN( 8, PC07, C, 7),    /* MB1_RX, the node receives */ \
  PIN( 9, PC08, C, 8),    /* MB1_TX, the node sends */ \
  PIN(10, PC09, C, 9),    /* MB1_SCL, Qwiic SCL, 10 kOhm pull-up */ \
  PIN(11, PC10, C, 10),   /* MB1_SDA, Qwiic SDA, 10 kOhm pull-up */
#define MACHINE_PIN_ID_HINT      MP_ERROR_TEXT("Pin id: a name from board, such as board.MB1_INT")
#define MACHINE_COUNTER_SRC_HINT MP_ERROR_TEXT("src: the pin to count, such as board.MB1_INT")
// vm.c's help() line for machine.
#define MACHINE_HELP_LINE \
  "  machine: Pin, I2C, SoftI2C, SPI, UART, ADC, PWM on the pins board names (board.MB1_INT, ...)\n"

// I2C(0): I2C0 on the shared mikroBUS and Qwiic pins, SCL PC09 / SDA PC10
// (pins 10 and 11), named board.QWIIC_I2C and board.MB1_I2C. The board pulls
// both lines up (10 kOhm).
#define MACHINE_I2C_BUS_COUNT 1
#define MACHINE_I2C_BUSES \
  { I2C0, cmuClock_I2C0, gpioPortC, 9, gpioPortC, 10 },
#define MACHINE_I2C_PINS       ((1u << 10) | (1u << 11))   // SCL, SDA
#define MACHINE_I2C_USES(i)    ((i) == 10 || (i) == 11)

// SPI(0): EUSART3 on the mikroBUS socket, SCK PB02, MOSI PB01, MISO PB00
// (pins 3 to 5; EUSART3 is one of the two that reach port B), named
// board.MB1_SPI. Chip select is the application's: a Pin on board.MB1_CS
// (PB03, pulled up on the board) or on any other application pin.
#define MACHINE_SPI_EUSART     EUSART3
#define MACHINE_SPI_EUSART_NO  3
#define MACHINE_SPI_CLOCK      cmuClock_EUSART3
#define MACHINE_SPI_SCK_PORT   gpioPortB
#define MACHINE_SPI_SCK_PIN    2
#define MACHINE_SPI_MOSI_PORT  gpioPortB
#define MACHINE_SPI_MOSI_PIN   1
#define MACHINE_SPI_MISO_PORT  gpioPortB
#define MACHINE_SPI_MISO_PIN   0
#define MACHINE_SPI_PINS       ((1u << 3) | (1u << 4) | (1u << 5))   // SCK, MISO, MOSI
#define MACHINE_SPI_USES(i)    ((i) >= 3 && (i) <= 5)
#define MACHINE_SPI_ONE_BUS    MP_ERROR_TEXT("SPI(0) is the one bus (board.MB1_SPI)")

// UART(0): EUSART2 on the mikroBUS socket, the node's TX on PC08 (board.MB1_TX)
// and RX on PC07 (board.MB1_RX), pins 9 and 8, named board.MB1_UART. No flow
// control: the socket has no RTS/CTS.
#define MACHINE_UART_EUSART        EUSART2
#define MACHINE_UART_EUSART_NO     2
#define MACHINE_UART_CLOCK         cmuClock_EUSART2
#define MACHINE_UART_RX_IRQn       EUSART2_RX_IRQn
#define MACHINE_UART_TX_IRQn       EUSART2_TX_IRQn
#define MACHINE_UART_RX_IRQHandler EUSART2_RX_IRQHandler
#define MACHINE_UART_TX_IRQHandler EUSART2_TX_IRQHandler
#define MACHINE_UART_TX_PORT       gpioPortC
#define MACHINE_UART_TX_PIN        8
#define MACHINE_UART_RX_PORT       gpioPortC
#define MACHINE_UART_RX_PIN        7
#define MACHINE_UART_PINS          ((1u << 8) | (1u << 9))   // RX, TX
#define MACHINE_UART_USES(i)       ((i) == 8 || (i) == 9)
#define MACHINE_UART_ONE_PORT      MP_ERROR_TEXT("UART(0) is the one port (board.MB1_UART)")
