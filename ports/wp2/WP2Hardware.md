<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# WP2 hardware

The Firia WP2 board for firmware: both chips pin by pin, peripheral routing and allocation, the
shared mikroBUS and Qwiic bus, the Raspberry Pi header, reset and bootloader entry, and what each
image may drive. Audience: firmware developers maintaining NodeScale on the WP2, or porting it to
a board like it. It is the WP2's page of the porting guide, [`ports/README.md`](../README.md).
This document describes hardware, and the constraints it puts on firmware; how the core uses it
is [`TheoryOfOps.md`](../../firmware/docs/TheoryOfOps.md).

The WP2 runs in two roles. **Standalone**, it is a mesh node: the FG25 runs the core and the
application, and the MG24 is its coprocessor for Thread and BLE. **On a Raspberry Pi**, as a HAT,
it is a gateway's radio: each chip runs a radio co-processor (RCP) image on its own UART to the
Pi.

## Sources and how to re-check

The pin tables (sections 2 and 3) are the reference for how the board is wired: each pin is
traced from the WP2 schematic (Rev A) through series resistors and 0 Ω links. The schematic is
not part of this repository. A wiring question the tables leave open can be asked in an issue on
this repository ([`GOVERNANCE.md`](../../GOVERNANCE.md)) or sent to Firia through the contact in
[`README.md`](../../README.md). Peripheral routing limits are from the EFR32FG25 datasheet Rev
1.1 Table 6.5 and the EFR32MG24 datasheet Table 6.7 (DBUS routing). What the images configure
is in each image's `.slcp` (`ports/wp2/wp2_*/`) and, for the mikroBUS socket,
`wp2_fg25_app/machine_board.h` and `board.py`, which `firmware/node/mp/machine_*.c` read.

| Ref | Part | Flash / RAM | Crystals |
|---|---|---|---|
| U4 | EFR32FG25A221F1920IM56-B (QFN56, sub-GHz, 16 dBm OFDM PA) | 1920 kB / 512 kB | HFXO 39.0 MHz, LFXO 32.768 kHz |
| U6 | EFR32MG24A010F1024IM40-B (QFN40, 2.4 GHz, 10 dBm PA) | 1024 kB / 128 kB | HFXO 40 MHz, LFXO 32.768 kHz |

Common to both chips: the HFXO on its dedicated pins and the LFXO on PD00/PD01; SWD and SWO on
PA01/PA02/PA03, each chip on its own Tag-Connect footprint (J1 the FG25, J9 the MG24). The FG25's
VREGVDD, AVDD and PAVDD are on 3.6 V and its I/O supply (VDDIO) on 3.3 V, so the mikroBUS and
Qwiic signals are 3.3 V; the MG24's PAVDD comes from its DCDC. USB D+ and D- are on FG25
PD06/PD07, with 22 Ω, 47 pF and ESD protection on each line. Radio PA configuration, CTUNE and
RAIL/PHY settings are each image's own (its `.slcp` and `config/`).

## 1. The board at a glance

| Subsystem | WP2 | Firmware impact |
|---|---|---|
| Power input | USB-C 5 V (J8), or 5 V from the Pi header when docked, ORed by an LM66100 ideal diode. No USB PD sink, no battery, charger, fuel gauge or heater | No power path for firmware to control. A standalone node measures no battery, so the core reports the battery as not measured. A power board fitted on the 40-pin header is not part of the WP2: check its pinout against section 6 before enabling any header pin |
| Radios and antennas | FG25: sub-GHz on the U.FL J4 (SubG); there is no on-board sub-GHz antenna. MG24: 2.4 GHz through an RF switch to the on-board F antenna or the U.FL J6 (2.4G PRI). J5 (2.4G SEC) is a second 2.4 GHz antenna site, not fitted | The MG24 drives the switch (PA00) to the on-board antenna before its radio stacks start; left undriven the switch floats and the radio hears through neither throw. `coproc antenna 0\|1` on the FG25's console stores the choice |
| mikroBUS | One socket (MB1, J2/J3), wired to **both** radios in parallel | One radio owns it; the other keeps those pins disabled (section 5). The FG25 owns it in the standalone images |
| Qwiic | One connector (J7), on the mikroBUS socket's I2C pair | One I2C bus, reachable by both radios and the Pi |
| External flash | None | The FG25's storage slot is in its internal flash (section 7) |
| Buttons | None | No user button. FG25 PD05 floats with no pull-up, so nothing should read it. The boot pins are driven by the Pi only |
| LEDs | FG25: one green, "D1", on PD04. MG24: one green, "D2", on PD03. Direct drive through 270 Ω, active high | About 4 mA at 3.3 V each |
| FG25 to MG24 link | FG25 PA06 (TX) / PA07 (RX) to MG24 PC07 (RX) / PC06 (TX), direct, no series resistors. No flow-control lines, and no reset or boot line in either direction | 921600 baud in the standalone images. The MG24's EUSART0 cannot reach port C, so the MG24 uses USART0 (section 4) |
| Pi interface | 40-pin header: one UART with RTS/CTS to each radio, plus a reset and a bootloader-request line for each | The RCP images use the SDK's stock UART path to the Pi, with hardware flow control |
| USB VBUS sense | Resistor divider from connector VBUS (47 kΩ / 68 kΩ) on FG25 PD02 | Active high, which is what the SDK USB driver assumes |
| Pi-side extras (not radio related) | HAT ID EEPROM (CAT24C256) on the Pi's ID_SD/ID_SC; LED "D3" on Pi GPIO13 (header pin 33); on the WP2-TPM variant, an ST33KTPM2X TPM 2.0 on Pi SPI0 CE0 | None for radio firmware: neither radio connects to them |

## 1a. The standalone pin set

What the standalone images (`wp2_fg25_app`, `wp2_mg24_app`) drive before an application asks
for the socket. Everything not listed stays in the reset (disabled) state on both radios.

| Chip | Function | Pins | Notes |
|---|---|---|---|
| both | SWD / SWO | PA01, PA02, PA03 | Tag-Connect J1 (FG25), J9 (MG24) |
| both | HFXO, LFXO | dedicated pins, PD00/PD01 | FG25 39.0 MHz, MG24 40 MHz; both LFXOs 32.768 kHz |
| FG25 | Status LED | PD04, active high | Green |
| FG25 | FG-MG link | TX PA06, RX PA07 | EUSART1 (section 4) |
| FG25 | USB device (console and local update) | PD06/PD07, VBUS sense PD02 | |
| FG25 | I2C for a Qwiic sensor | SCL PC09, SDA PC10 | I2C0, on the application's request (`machine.I2C`). Bus has 10 kΩ pull-ups to 3.3 V on board |
| MG24 | Status LED | PD03, active high | Green |
| MG24 | FG-MG link | TX PC06, RX PC07 | USART0 (section 4; EUSART0 cannot reach port C) |
| MG24 | 2.4 GHz antenna switch | PA00 | High: the on-board F antenna. Low: the U.FL J6 |

Qwiic (J7) shares its I2C pair with the mikroBUS socket and with MG24 PB02/PB03. The FG25
reads the sensor, so the MG24 leaves PB02/PB03 disabled (section 5). Only one radio may drive
the bus.

## 2. FG25 (U4) pin table

"Shared MB1" means the net also lands on the MG24 (pin given) and on the mikroBUS socket. Pins
not listed are supply, RF and crystal pins.

| Pin | GPIO | Function | Notes |
|---|---|---|---|
| 1 | PC00 | MB1_AN, shared MB1 (MG24 PC00) | Analog in. IADC0 can reach any port |
| 2 | PC01 | MB1_RST, shared MB1 (MG24 PC01), 10 kΩ pull-up | mikroBUS RST is active low; the pull-up holds the module out of reset |
| 3 | PC02 | Unconnected (NC flag) | |
| 4 | PC03 | Unconnected (NC flag) | |
| 5 | PC04 | Unconnected (no NC flag on the schematic) | |
| 6 | PC05 | MB1_PWM, shared MB1 (MG24 PB04) | TIMER0/1/3/5/7 can route to port C |
| 7 | PC06 | MB1_INT, shared MB1 (MG24 PA04) | EM4WU8 capable |
| 9 | PC07 | MB1_RX, shared MB1 (MG24 PB00) | mikroBUS "RX" is the MCU's receive pin. No series resistor |
| 10 | PC08 | MB1_TX, shared MB1 (MG24 PB01) | |
| 11 | PC09 | MB1_SCL: shared I2C bus (MG24 PB02, Qwiic J7, Pi GPIO3 via R31 0 Ω), 10 kΩ pull-up | |
| 12 | PC10 | MB1_SDA: shared I2C bus (MG24 PB03, Qwiic J7, Pi GPIO2 via R30 0 Ω), 10 kΩ pull-up | |
| 15 | RESETn | FG25_nRST: Tag-Connect + Pi GPIO24 (header pin 18), 10 kΩ pull-up R35 | The Pi can reset the FG25 |
| 23 | PB05 | Unconnected (NC flag) | |
| 24 | PB04 | Unconnected (NC flag) | |
| 25 | PB03 | MB1_CS, shared MB1 (MG24 PC02), 10 kΩ pull-up | |
| 26 | PB02 | MB1_SCK, shared MB1 (MG24 PC03) | |
| 27 | PB01 | MB1_MOSI, shared MB1 (MG24 PC05) | |
| 28 | PB00 | MB1_MISO, shared MB1 (MG24 PC04) | |
| 29 | PA00 | Unconnected (NC flag) | |
| 30 | PA01 | SWCLK | |
| 31 | PA02 | SWDIO | |
| 32 | PA03 | SWO | |
| 33 | PA04 | Unconnected (NC flag) | |
| 34 | PA05 | Unconnected (NC flag) | |
| 35 | PA06 | UART_FG2MG: **FG25 TX** to MG24 PC07 | FG-MG link. No pull-up, no series resistor |
| 36 | PA07 | UART_MG2FG: **FG25 RX** from MG24 PC06 | FG-MG link |
| 37 | PA08 | FG25_TXD: **FG25 TX** to Pi GPIO5 (header pin 29) | Pi UART (RCP host link) |
| 38 | PA09 | FG25_RXD: **FG25 RX** from Pi GPIO4 (header pin 7) | |
| 39 | PA10 | FG25_CTS: **FG25 CTS in** from Pi GPIO7 (header pin 26), 100 kΩ pull-up | Idles high (deasserted) when nothing drives it |
| 40 | PA11 | FG25_RTS: **FG25 RTS out** to Pi GPIO6 (header pin 31) | |
| 48 | PD07 | USB D- | 22 Ω + 47 pF + ESD |
| 49 | PD06 | USB D+ | 22 Ω + 47 pF + ESD |
| 51 | PD05 | Unconnected (NC flag) | No button and no pull-up. Floating input |
| 52 | PD04 | FG_LED, 270 Ω to green LED "D1", active high | Direct drive, about 4 mA at 3.3 V |
| 53 | PD03 | FG25_BOOT: input from Pi GPIO12 (header pin 32), 10 kΩ pull-down | Active-high bootloader request. **Never drive as an output** |
| 54 | PD02 | VBUS_SENSE: connector VBUS via 47 kΩ / 68 kΩ divider | About 2.96 V with 5 V present, 0 V absent. Reads low when docked on a Pi with no USB cable (the LM66100 blocks reverse current) |
| 55 | PD01 | LFXTAL_I | |
| 56 | PD00 | LFXTAL_O | |

FG25 spare GPIO (unconnected): PA00, PA04, PA05, PB04, PB05, PC02, PC03, PC04, PD05. Leave them
in the reset (disabled) state or set a pull. None are routed to test points.

## 3. MG24 (U6) pin table

| Pin | GPIO | Function | Notes |
|---|---|---|---|
| 1 | PC00 | MB1_AN, shared MB1 (FG25 PC00) | IADC0 can reach any port |
| 2 | PC01 | MB1_RST, shared MB1 (FG25 PC01), 10 kΩ pull-up | |
| 3 | PC02 | MB1_CS, shared MB1 (FG25 PB03), 10 kΩ pull-up | |
| 4 | PC03 | MB1_SCK, shared MB1 (FG25 PB02) | |
| 5 | PC04 | MB1_MISO, shared MB1 (FG25 PB00) | |
| 6 | PC05 | MB1_MOSI, shared MB1 (FG25 PB01) | |
| 7 | PC06 | UART_MG2FG: **MG24 TX** to FG25 PA07 | FG-MG link |
| 8 | PC07 | UART_FG2MG: **MG24 RX** from FG25 PA06 | FG-MG link |
| 11 | RESETn | Tag-Connect + Pi GPIO23 (header pin 16), 10 kΩ pull-up R34 | Net is labelled `GPIO23` in the schematic. The FG25 cannot reset the MG24 |
| 16 | PB04 | MB1_PWM, shared MB1 (FG25 PC05) | |
| 17 | PB03 | MB1_SDA, shared I2C bus, 10 kΩ pull-up | Only I2C0 can route to port B |
| 18 | PB02 | MB1_SCL, shared I2C bus, 10 kΩ pull-up | |
| 19 | PB01 | MB1_TX, shared MB1 (FG25 PC08) | |
| 20 | PB00 | MB1_RX, shared MB1 (FG25 PC07) | |
| 21 | PA00 | 2G4_SW: the antenna switch's V1, and through an inverter its V2 | Switch port J1 is the on-board F antenna, J2 the U.FL J6. High selects the on-board antenna |
| 22 | PA01 | SWCLK | |
| 23 | PA02 | SWDIO | |
| 24 | PA03 | SWO | |
| 25 | PA04 | MB1_INT, shared MB1 (FG25 PC06) | |
| 26 | PA05 | **MG24 TX** to Pi GPIO15/RXD0 (header pin 10) | The net name `GPIO15/RXD0` is from the Pi's side |
| 27 | PA06 | **MG24 RX** from Pi GPIO14/TXD0 (header pin 8) | Net `GPIO14/TXD0` |
| 28 | PA07 | **MG24 CTS in** from Pi GPIO17/RTS0 (header pin 11), 100 kΩ pull-up | See caveat C2 |
| 29 | PA08 | **MG24 RTS out** to Pi GPIO16/CTS0 (header pin 36) | Net `GPIO16/CTS0` |
| 37 | PD03 | MG_LED, 270 Ω to green LED "D2", active high | |
| 38 | PD02 | MG24 BOOT: input from Pi GPIO25 (header pin 22), 10 kΩ pull-down | Active-high bootloader request. Net labelled `GPIO25`. **Never drive as an output** |
| 39 | PD01 | LFXTAL_I | |
| 40 | PD00 | LFXTAL_O | |

The MG24 has **no spare GPIO**. All 26 are assigned.

## 4. Peripheral routing constraints and the allocation

The EFR32 DBUS limits which peripheral instance can reach which port. These are the limits that
matter on the WP2:

| Chip | Instance | Ports it can reach |
|---|---|---|
| FG25 | EUSART0, EUSART3 | A, B |
| FG25 | EUSART1 | A, B, C, D |
| FG25 | EUSART2, EUSART4 | C, D |
| FG25 | I2C0 / I2C1 | any / C, D |
| FG25 | TIMER0, TIMER1 / TIMER2, 4, 6 / TIMER3, 5, 7 | any / A, B / C, D |
| MG24 | EUSART0 | A, B |
| MG24 | EUSART1, USART0 | A, B, C, D |
| MG24 | I2C0 / I2C1 | any / C, D |
| MG24 | TIMER0, TIMER1 / TIMER2, 4 / TIMER3 | any / A, B / C, D |
| both | IADC0 (ABUS) | any port, single ended |

What those limits decide:

1. **FG25 mikroBUS SPI** is on port B (PB00 MISO, PB01 MOSI, PB02 SCK, PB03 CS). Only EUSART0
   and EUSART3 reach port B; the images use EUSART3.
2. **MG24 FG-MG link** is on port C (PC06 TX, PC07 RX). EUSART0 cannot reach port C; USART0 and
   EUSART1 can. The application and the bootloader (`wp2_mg24_boot_app`) both use USART0.
3. **MG24 mikroBUS I2C** is on port B (PB02 SCL, PB03 SDA). Only I2C0 reaches it, so the MG24
   has a single I2C instance for the socket and Qwiic.
4. **FG25 shared I2C** is on PC09 SCL / PC10 SDA. I2C0 and I2C1 both reach port C; the images
   use I2C0.

The allocation the images use (each image's `.slcp`, and `firmware/node/mp/machine_*.c` for the
socket):

| Chip | Function | Pins | Instance | Builds |
|---|---|---|---|---|
| FG25 | FG-MG link | TX PA06, RX PA07 | EUSART1 (`XG_UART`), 921600 | wp2_fg25_app |
| FG25 | Pi host UART, HW flow control | TX PA08, RX PA09, CTS PA10, RTS PA11 | EUSART0, 460800 in the RCP | wp2_fg25_rcp_wisun, wp2_fg25_boot_rcp |
| FG25 | mikroBUS SPI | MISO PB00, MOSI PB01, SCK PB02, CS PB03 (GPIO) | EUSART3 | wp2_fg25_app (`machine.SPI`) |
| FG25 | mikroBUS UART | RX PC07, TX PC08 | EUSART2 | wp2_fg25_app (`machine.UART`) |
| FG25 | Shared I2C | SCL PC09, SDA PC10 | I2C0 | wp2_fg25_app (`machine.I2C`: Qwiic and mikroBUS) |
| FG25 | mikroBUS PWM | PC05 | TIMER1 CC0 (TIMER0, 3, 5 and 7 also reach port C) | wp2_fg25_app (`machine.PWM`) |
| FG25 | mikroBUS AN | PC00 | IADC0 | wp2_fg25_app (`machine.ADC`) |
| FG25 | USB device | PD06/PD07, VBUS PD02 | USB | wp2_fg25_app |
| MG24 | Pi host UART, HW flow control | TX PA05, RX PA06, CTS PA07, RTS PA08 | USART0 (EUSART0 also reaches), 460800 in the RCP | wp2_mg24_rcp_ot, wp2_mg24_boot_rcp |
| MG24 | The header port: a board on the header (its coprocessor), HW flow control | TX PA05, RX PA06, CTS PA07, RTS PA08 | EUSART0 (`HDR_UART`, 921600) | wp2_mg24_app ([`TheoryOfOps.md`](../../firmware/docs/TheoryOfOps.md) 7.4) |
| MG24 | FG-MG link | TX PC06, RX PC07 | USART0, 921600 in the application and in the bootloader | wp2_mg24_app, wp2_mg24_boot_app |

Were the MG24 ever to own MB1, the instances that reach its pins are: SPI on EUSART1 (CS PC02 as
a GPIO, SCK PC03, MISO PC04, MOSI PC05), UART on EUSART0 (RX PB00, TX PB01; free in the
standalone build), I2C on I2C0 only (SCL PB02, SDA PB03), PWM on TIMER0, 1, 2 or 4 (PB04).

MG24 LDMA budget: each UART or SPI driver instance takes 2 of the MG24's 8 channels. The FG link
and the header port take 4 of 8 in `wp2_mg24_app`; a mikroBUS UART and SPI on top would make 8.

## 5. Shared mikroBUS / Qwiic / I2C bus rules

Every mikroBUS signal (AN, RST, CS, SCK, MISO, MOSI, PWM, INT, RX, TX, SCL, SDA) is wired to a
GPIO on **both** radios with no isolation. The I2C pair also goes to the Qwiic connector (J7) and,
through 0 Ω links R30/R31, to the Pi's I2C1 (GPIO2/GPIO3).

Rules for firmware:

- Exactly one radio owns MB1 in a given build. The other must leave **all twelve** MB1 pins in
  `gpioModeDisabled` (the reset state). Do not apply pulls on the non-owner either; the board
  already has 10 kΩ pull-ups on CS, RST, SCL and SDA.
- Bootloaders must not touch MB1 pins. EFR32 GPIO resets to disabled, so a bootloader that does
  not configure them is already correct.
- RCP builds should leave every MB1 pin disabled on both radios. When docked, the Pi may use
  I2C1 (and therefore Qwiic) for itself, with its own 1.8 kΩ pull-ups on GPIO2/GPIO3.
- In the standalone images the FG25 owns MB1 and the MG24 leaves all twelve pins disabled
  ([`TheoryOfOps.md`](../../firmware/docs/TheoryOfOps.md) §2): the FG25 is the node, and
  applications reach the socket through its `machine` classes. If the MG24 ever owns MB1, the
  FG25 must disable its side first, and the handover needs a defined order over the FG-MG link.
- The pin names differ per chip for the same signal. Quick cross-reference:

| mikroBUS | FG25 | MG24 | Pull |
|---|---|---|---|
| AN | PC00 | PC00 | |
| RST | PC01 | PC01 | 10 kΩ up (R2) |
| CS | PB03 | PC02 | 10 kΩ up (R1) |
| SCK | PB02 | PC03 | |
| MISO | PB00 | PC04 | |
| MOSI | PB01 | PC05 | |
| PWM | PC05 | PB04 | |
| INT | PC06 | PA04 | |
| RX (MCU receives) | PC07 | PB00 | |
| TX (MCU sends) | PC08 | PB01 | |
| SCL | PC09 | PB02 | 10 kΩ up (R3) |
| SDA | PC10 | PB03 | 10 kΩ up (R4) |

## 6. Pi header connections to the radios (RCP role)

Net names in the schematic for the FG25 UART are from the FG25's side (`FG25_TXD` is FG25
transmit). Net names for the MG24 UART are from the Pi's side (`GPIO15/RXD0` is Pi receive).

| Header pin | Pi GPIO | Pi function | Radio pin | Direction | Board pull |
|---|---|---|---|---|---|
| 7 | GPIO4 | TXD3 (Pi 4) / TXD2 (Pi 5) | FG25 PA09 RX | Pi to FG25 | Pi default pull-up |
| 29 | GPIO5 | RXD3 / RXD2 | FG25 PA08 TX | FG25 to Pi | Pi default pull-up |
| 31 | GPIO6 | CTS3 / CTS2 | FG25 PA11 RTS | FG25 to Pi | Pi default pull-up |
| 26 | GPIO7 | RTS3 / RTS2 | FG25 PA10 CTS | Pi to FG25 | 100 kΩ up (R21) |
| 18 | GPIO24 | GPIO | FG25 RESETn | Pi to FG25 | 10 kΩ up (R35) |
| 32 | GPIO12 | GPIO | FG25 PD03 BOOT | Pi to FG25 | 10 kΩ down (R9) |
| 8 | GPIO14 | TXD0 | MG24 PA06 RX | Pi to MG24 | |
| 10 | GPIO15 | RXD0 | MG24 PA05 TX | MG24 to Pi | |
| 36 | GPIO16 | CTS0 | MG24 PA08 RTS | MG24 to Pi | Pi default pull-down |
| 11 | GPIO17 | RTS0 | MG24 PA07 CTS | Pi to MG24 | 100 kΩ up (R19) vs Pi default pull-down |
| 16 | GPIO23 | GPIO | MG24 RESETn | Pi to MG24 | 10 kΩ up (R34) |
| 22 | GPIO25 | GPIO | MG24 PD02 BOOT | Pi to MG24 | 10 kΩ down (R11) |
| 3, 5 | GPIO2/3 | SDA1/SCL1 | Shared MB1 I2C (FG25 PC10/PC09, MG24 PB03/PB02) | bidirectional | 10 kΩ up on board + 1.8 kΩ on Pi |

Pi-side notes for the host software (not radio firmware, listed so the pairing is clear): the
FG25 UART is UART3 on a Pi 4 (UART2 on a Pi 5) and needs the `ctsrts` overlay parameter. The MG24
UART is UART0 (PL011) on GPIO14/15 with CTS0/RTS0 on GPIO16/17 (ALT3); on a Pi 3 or 4 the
Bluetooth module normally owns PL011, so `disable-bt` or `miniuart-bt` is needed.

## 7. Reset and bootloader entry

| Path | How |
|---|---|
| Pi resets FG25 | GPIO24 low (open-drain style: drive low, release to the pull-up) |
| Pi resets MG24 | GPIO23 low |
| Pi requests FG25 bootloader | Hold GPIO12 high through reset release. The FG25 samples PD03 |
| Pi requests MG24 bootloader | Hold GPIO25 high through reset release. The MG24 samples PD02 |
| FG25 resets MG24 | No wire. There is no reset or boot line between the radios |
| Bootloader entry in the standalone images | Software only: `bootloader_rebootAndInstall()`. The RCP bootloaders add GPIO activation |

Consequences:

- `wp2_fg25_boot_rcp` and `wp2_mg24_boot_rcp` (the SDK's standard UART XMODEM bootloader):
  GPIO activation on PD03 (FG25) / PD02 (MG24) with **active-high** polarity and no internal pull
  (the board pull-down defines the idle level). UART pins and flow control are the Pi UART rows
  in section 4. Pi GPIO defaults leave both boot lines low, so a Pi that has not configured them
  boots the application.
- `wp2_mg24_boot_app` (uart_rpc serial bootloader on the FG link): the FG25 cannot pull the MG24
  into its bootloader by hardware, so entry is by software: the FG25 sends an RPC, the MG24
  application calls `bootloader_rebootAndInstall()`, and the bootloader listens only after a
  SYSREQ reset with the RAM flag set. Recovery from a bad MG24 image depends on the bootloader
  keeping control when the application is invalid
  ([`FirmwareUpdate.md`](../../firmware/docs/FirmwareUpdate.md) §3). Its USART0 is on PC06 TX /
  PC07 RX; PA05/PA06 go to the Pi header and float in standalone use.
- `wp2_fg25_boot_app` (the Silicon Labs application bootloader): the running application writes
  an image into an internal storage slot, validates it, then calls the bootloader to install.
  The bootloader itself uses no peripherals: no USB, no UART, no LED, and no external flash,
  since the board has none. The slot's place and size are `TheoryOfOps.md` 6.1; how the
  images reach it, 6.2 and section 7a.
- `wp2_fg25_rcp_wisun` and `wp2_mg24_rcp_ot`: each RCP is built with the bootloader interface and
  an application start address that matches its RCP bootloader (`wp2_fg25_boot_rcp`,
  `wp2_mg24_boot_rcp`). Both RCPs are linked at `0x08006000`, after the bootloaders' 24 kB.
- On the HAT, the Pi flashes both radios through their RCP bootloaders with no probe
  (`nodescale-gateway radio`, [`deploy/README.md`](../../deploy/README.md)). An MG24 that runs
  the standalone images has no bootloader on the Pi's UART, so the FG25 runs
  `wp2_fg25_hat_relay` for the time it takes: a byte relay from its Pi UART (EUSART0, PA08-PA11,
  with flow control) to the MG24's FG link (EUSART1, TX PA06, RX PA07), both at 921600. Through
  it the Pi asks the MG24's application to enter `wp2_mg24_boot_app`, and sends that bootloader
  `wp2_mg24_boot_rcp` as a bootloader upgrade while it holds PD02 high, so the new bootloader
  comes up listening on the Pi's UART. A blank MG24, or one whose application does not answer,
  needs J9 once.
- The Pi's GPIO lines keep their last state after libgpiod's `gpioset` releases them: a reset or
  boot line set by hand stays an output at its last level until something makes it an input
  again (`gpioget <line>`). A boot line left high sends its radio to its bootloader at every
  reset, and the MG24's standalone application stops answering its link while PD02 is high.
- The two boot pins have no hardware use in standalone mode (nothing drives them, the pull-downs
  hold them low). Application bootloaders may ignore them. Application firmware must not
  configure PD03 (FG25) or PD02 (MG24) as outputs in any build: in the RCP role the Pi drives
  them.

## 7a. Standalone firmware update architecture

**The FG25 stores and installs every image, whichever radio carries the network.** It has the
flash (1920 kB against the MG24's 1024 kB). The bootloader pair is the same on every standalone
node: `wp2_fg25_boot_app`, the application bootloader with the internal storage slot, and
`wp2_mg24_boot_app`, the MG24's serial bootloader on the FG-MG link (PC06/PC07), entered by
software only. The stock Gecko bootloaders install only on their own chip, so pushing an image
into the MG24's serial bootloader is the FG25 application's code. How the core does it is
`TheoryOfOps.md` 6.2; on Thread, image chunks reach the FG25 as ordinary UDP through the
MG24's proxy (5.6), so the MG24 relays nothing of its own.

Why the roles are not swapped for a Thread node (an MG24 application bootloader, an FG25 serial
bootloader):

1. It would mean different bootloaders per product line. Bootloader field updates are the
   riskiest updates, so a single fixed pair is preferred.
2. MG24 flash is tight for an application bootloader. After its 64 kB bootloader and NVM3, the
   application and the staging slot would each need to fit in roughly 450 to 470 kB, and that
   slot would also have to hold FG25 images.
3. There is no reset or boot wire in either direction between the radios, so an FG25 serial
   bootloader would still be reachable only through a healthy FG25 application. It gains
   nothing.

What the hardware requires of the firmware:

- **The FG25 must run a healthy application on a Thread node too,** since it stores and installs
  every image. A bad FG25 image that boots but breaks the FG-MG link blocks updates to both chips.
  A new FG25 core is therefore on trial until the FG link answers and the gateway confirms its
  registration, and puts the previous core back otherwise
  ([`FirmwareUpdate.md`](../../firmware/docs/FirmwareUpdate.md) §2.3). The trial fetches the
  previous core over the network, so a core that never joins it still needs a cable, and SWD
  (Tag-Connect) is the way back from one that breaks USB too.
- **Low power, if a radio ever sleeps** while the other may start a transfer: the link RX pin has
  to wake it, FG25 PA07 (port A), MG24 PC07 (port C). Confirm EM2 wake capability for a port C pin
  interrupt in the MG24 reference manual before depending on it.
- **A Thread node that must update with the FG25 unpowered** would need the MG24 to update
  itself, with its own application bootloader and slot inside its flash budget.

## 8. Per-build pin summary

| Build | Pins it configures | Pins it must leave alone |
|---|---|---|
| wp2_fg25_app | FG link PA06/PA07; MB1 set (through `machine`, on the application's request); USB PD06/PD07 + VBUS PD02; LED PD04; LFXO | PA08 to PA11 (Pi UART, floating when standalone); PD03 (boot) |
| wp2_fg25_boot_app | None (application bootloader, no peripheral drivers) | Every GPIO |
| wp2_mg24_app | FG link PC06/PC07; LED PD03; PA00 antenna switch; the header port PA05 to PA08 (`HDR_UART`: closed, it reads and sends nothing) | MB1 pins (the FG25 owns them); PD02 (boot) |
| wp2_mg24_boot_app | FG link PC06/PC07 | MB1 pins, PA05 to PA08, PD02 as output |
| wp2_fg25_rcp_wisun | Pi UART PA08/PA09/PA10/PA11 with RTS/CTS | MB1 pins (the Pi may be using I2C1), FG link, USB |
| wp2_fg25_boot_rcp | Pi UART with RTS/CTS; GPIO activation PD03 active high | MB1 pins, USB |
| wp2_mg24_rcp_ot | Pi UART PA05/PA06/PA07/PA08 with RTS/CTS; PA00 antenna switch | MB1 pins, FG link |
| wp2_mg24_boot_rcp | Pi UART with RTS/CTS; GPIO activation PD02 active high | MB1 pins |

Floating pins when standalone: the Pi UART pins on both radios go to an empty header. The
FG25's CTS (PA10) has a 100 kΩ pull-up and the MG24's CTS (PA07) has one too. The RX pins
(FG25 PA09, MG24 PA06) and both RTS pins have no pull. Disabled mode is fine for floating pins.
Before enabling any of these pins with a board fitted on the header, check that board's pinout
against section 6.

## 9. Bring-up caveats

- **C1. Run only images built for the WP2.** Every mikroBUS net reaches both chips, and the two
  boot inputs (FG25 PD03, MG24 PD02) are pins another board's image may drive as outputs. An
  image built for another pinout can put two push-pull outputs, one on each chip, on the same
  net, where they short each other, or drive a boot input. A WP2 core arms only a GBL whose
  product ID is the board's (`TheoryOfOps.md` 6.1); an image flashed over SWD gets no such
  check.
- **C2. MG24 CTS before the Pi configures its UART.** PA07 has a 100 kΩ pull-up, but Pi GPIO17
  powers up with its roughly 50 kΩ pull-down, so the line sits near 1.1 V, between VIL and VIH,
  until Linux sets up RTS0. Treat CTS as unreliable until the host is up. The FG25 side does not
  have this issue (GPIO7 defaults to pull-up). A 10 kΩ pull-up at R19 would fix it in hardware.
- **C3. No hardware role detection.** There is no strap telling firmware whether the board is on
  a Pi or standalone. The build selects the role. VBUS_SENSE high means a USB cable is
  connected, not that the board is standalone (a Pi-docked board can also have a cable).
- **C4. No series resistors** on the FG-MG link or on the mikroBUS UART and SPI lines. Keep GPIO
  drive strength at default or lower on the FG-MG link and the SPI clock if ringing shows up at
  bring-up.
