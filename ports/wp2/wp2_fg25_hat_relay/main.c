// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* wp2_fg25_hat_relay: the WP2 HAT's FG25 as a byte relay between the
 * Raspberry Pi's UART and the MG24.
 *
 * The MG24's node bootloader (wp2_mg24_boot_app) listens only on the FG-MG
 * link, which the Pi cannot reach. With this image on the FG25 the Pi speaks
 * to it through the FG25, and so can send it the RCP bootloader as an upgrade
 * (deploy/host/nodescale-radio). The relay reads and changes nothing: each
 * byte that arrives on one UART is written to the other, in order. Both run
 * at 921600, polled byte by byte from the two EUSARTs' FIFOs with no
 * interrupts or DMA. The Pi's writes are paced by the MG24's replies, so the
 * MG24's side never needs flow control; the Pi's side has RTS/CTS. Toward the
 * Pi, a byte is dropped when the transmit FIFO is full, as it is while no
 * program holds the Pi's port open: a write that waited for the Pi would
 * stop the relay in both directions. Leaving the relay is a reset
 * into the FG25's RCP bootloader, which the Pi drives with the board's boot
 * and reset lines.
 */

#include <stdbool.h>
#include <stdint.h>

#include "em_eusart.h"
#include "em_gpio.h"
#include "sl_clock_manager.h"
#include "sl_main_init.h"

#define BAUD 921600

// The Pi's UART on EUSART0, with flow control.
#define HOST_TX   8
#define HOST_RX   9
#define HOST_CTS 10
#define HOST_RTS 11
// The FG-MG link on EUSART1.
#define MG_TX 6
#define MG_RX 7

static void uart_init(EUSART_TypeDef *eusart, EUSART_HwFlowControl_TypeDef flow)
{
  EUSART_UartInit_TypeDef init = EUSART_UART_INIT_DEFAULT_HF;
  EUSART_AdvancedInit_TypeDef advanced = EUSART_ADVANCED_INIT_DEFAULT;
  advanced.hwFlowControl = flow;
  init.baudrate = BAUD;
  init.advancedSettings = &advanced;
  EUSART_UartInitHf(eusart, &init);
}

static void route(void)
{
  GPIO_PinModeSet(gpioPortA, HOST_TX, gpioModePushPull, 1);
  GPIO_PinModeSet(gpioPortA, HOST_RX, gpioModeInputPull, 1);
  GPIO_PinModeSet(gpioPortA, HOST_CTS, gpioModeInputPull, 1);
  GPIO_PinModeSet(gpioPortA, HOST_RTS, gpioModePushPull, 0);
  GPIO->EUSARTROUTE[0].TXROUTE = (gpioPortA << _GPIO_EUSART_TXROUTE_PORT_SHIFT) | (HOST_TX << _GPIO_EUSART_TXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[0].RXROUTE = (gpioPortA << _GPIO_EUSART_RXROUTE_PORT_SHIFT) | (HOST_RX << _GPIO_EUSART_RXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[0].CTSROUTE = (gpioPortA << _GPIO_EUSART_CTSROUTE_PORT_SHIFT) | (HOST_CTS << _GPIO_EUSART_CTSROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[0].RTSROUTE = (gpioPortA << _GPIO_EUSART_RTSROUTE_PORT_SHIFT) | (HOST_RTS << _GPIO_EUSART_RTSROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[0].ROUTEEN = GPIO_EUSART_ROUTEEN_TXPEN | GPIO_EUSART_ROUTEEN_RTSPEN;

  GPIO_PinModeSet(gpioPortA, MG_TX, gpioModePushPull, 1);
  GPIO_PinModeSet(gpioPortA, MG_RX, gpioModeInputPull, 1);
  GPIO->EUSARTROUTE[1].TXROUTE = (gpioPortA << _GPIO_EUSART_TXROUTE_PORT_SHIFT) | (MG_TX << _GPIO_EUSART_TXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[1].RXROUTE = (gpioPortA << _GPIO_EUSART_RXROUTE_PORT_SHIFT) | (MG_RX << _GPIO_EUSART_RXROUTE_PIN_SHIFT);
  GPIO->EUSARTROUTE[1].ROUTEEN = GPIO_EUSART_ROUTEEN_TXPEN;
}

static bool rx_ready(EUSART_TypeDef *eusart)
{
  return (eusart->STATUS & EUSART_STATUS_RXFL) != 0;
}

static bool tx_room(EUSART_TypeDef *eusart)
{
  return (eusart->STATUS & EUSART_STATUS_TXFL) != 0;
}

int main(void)
{
  // Device, clocks (the crystal) and the GPIO; no kernel, no other service.
  sl_main_init();
  sl_clock_manager_enable_bus_clock(SL_BUS_CLOCK_GPIO);
  sl_clock_manager_enable_bus_clock(SL_BUS_CLOCK_EUSART0);
  sl_clock_manager_enable_bus_clock(SL_BUS_CLOCK_EUSART1);
  route();
  uart_init(EUSART0, eusartHwFlowControlCtsAndRts);
  uart_init(EUSART1, eusartHwFlowControlNone);

  for (;;) {
    // Pi to MG24: the MG24's side has no flow control, so wait for room.
    if (rx_ready(EUSART0)) {
      uint8_t b = (uint8_t)EUSART0->RXDATA;
      while (!tx_room(EUSART1)) { }
      EUSART1->TXDATA = b;
    }
    // MG24 to Pi: drop the byte when the Pi is not taking them.
    if (rx_ready(EUSART1)) {
      uint8_t b = (uint8_t)EUSART1->RXDATA;
      if (tx_room(EUSART0)) {
        EUSART0->TXDATA = b;
      }
    }
  }
}
