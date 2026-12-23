<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale firmware: theory of operations

How the NodeScale node firmware works: a fixed C core and, beside it, the application in
MicroPython. A node has a main SoC that runs the core, the application and its own mesh radio,
and may have a coprocessor that hosts the 2.4 GHz stacks (Thread and BLE) and serves them to it;
a one-chip node runs everything on one SoC (section 2). The supported boards and what each
brings are [`ports/README.md`](../../ports/README.md); this document names a board fact only where
the platform depends on it, and links the board's own document for the rest. Facts that hold
only for the reference implementation are collected in
[On the reference implementation](#on-the-reference-implementation); the images are named for its
board (`wp2_fg25_app`, `wp2_mg24_app` and the rest).

How a node's software is updated is [`FirmwareUpdate.md`](FirmwareUpdate.md). The design
principles are section 11, node identity and Thread credentials section 12; where something is
not built, this document says so where it matters. Writing an
application is [`AppGuide.md`](../python/docs/AppGuide.md), and the Python API's reference
[`html/api/`](../python/docs/html/api/index.html), generated from the stubs in
[`firmware/python/stubs/`](../python/stubs/).

## 1. Goals and non-goals

Goals:

1. **Small application updates without leaving the mesh.** An application change is a few KB
   of Python, delivered over the air and started by restarting the Python VM. The radio stack,
   routing, the gateway protocol and the data model keep running throughout.
2. **New applications without new C.** A new product is a Python application plus,
   where it needs its own feature sets or properties, its pack's fragment in `shared/`. The core
   images are reused unchanged: a new feature set, role or pack is a bundle and a gateway update
   (5.3).
3. **One core on every board.** The C core is the same on every board; a board brings its pins,
   its vendor toolchain configuration and its frozen `board` module, and hardware peculiar to one board (a
   charger, an actuator and its sensors) is driven from Python application modules where it can be.
4. **One folder per build.** Each image is built from one named folder, its board's port
   under `ports/`. No device manifests, no generated build layer.
5. **One gateway contract.** Nodes speak the gateway protocol and data model
   ([`GatewayProtocol.md`](GatewayProtocol.md)) whatever their board or mesh. The gateway identifies an application by its feature mask and the feature sets in
   `shared/features_desc.py`.
6. **Field experimentation.** A Python REPL on the USB console (`repl`), and Python statements
   beside the running application from USB or over the mesh (`py`, 5.9), ungated.

Non-goals:

- Firmware for a board with no port. An application for a board is written in Python once the
  board has a port.
- Sandboxing between Python packages, or restarting one package without the others.
- Hard real-time work in Python. Anything with sub-millisecond timing, DMA, or a safety
  interlock is C in the core.
- Generating a port's toolchain configuration from a board description (section 11).

## 2. System overview

A node with a coprocessor:

```
                       NodeScale node, standalone
 ┌────────────────────────── Main SoC (master) ────────────────────────────┐
 │  Python app  /apps/app/main.py + *.mpy  (ROMFS, run from flash)         │
 │      │  import nodescale.dm, .cli, .ble, .led, .sys, .net, .safe, .port │
 │      │         machine (I2C/SPI/UART/Pin on the board's expansion I/O)  │
 │  ────▼──────────────────────────────────────────────────────────────    │
 │  MicroPython VM task: GC heap, REPL                                     │
 │  ─────────────────────────────────────────────────────────────────────  │
 │  Core (C), AppMain task: gateway protocol (node_proto, CoAP), data model│
 │  engine + NV, USB CLI, app supervisor, OTA (both chips' images, bundles)│
 │  net_port: Wi-SUN (own sub-GHz radio) | Thread (UDP proxy, coproc link) │
 │  runtime/: event loop, LED, watchdog, reset cause, UART HAL, USB CDC    │
 └───────────────────────────────┬─────────────────────────────────────────┘
                                 │ Coprocessor link: uart_rpc (COBS + CRC16) on a UART
 ┌───────────────────────────────▼──────── Coprocessor ────────────────────┐
 │  Link server: control, net (OpenThread UDP proxy), ble (AltBeacon), port│
 │  OpenThread FTD, BLE (advertise + scan, no connections), 2.4 GHz radio  │
 │  runtime/: event loop, LED, watchdog, UART HAL                          │
 └─────────────────────────────────────────────────────────────────────────┘
```

**The main SoC is the node** on every board, whichever radio carries the traffic. It runs the
gateway protocol, owns the data model and runs the application. On Wi-SUN its own stack carries
the traffic; on Thread the coprocessor runs OpenThread and the main SoC sends and receives UDP
through it. The main SoC also owns the board's expansion I/O, which Python reaches through
`machine` (5.10); the coprocessor leaves those pins disabled in every build.

**The coprocessor** hosts the 2.4 GHz stacks and serves them to the main SoC over the coprocessor link,
the inter-chip link (7.2). It runs no Python, no data model and no gateway protocol, and is
updated only for SDK, stack or hardware changes.

**A one-chip node** runs the core and OpenThread on one SoC (`dk_mg24_app`, 4): no coprocessor link, and
Thread is the only network.

**What the platform needs of a board with a coprocessor:** the two chips joined by a UART with no flow
control (the coprocessor link), over which the main SoC also sends the coprocessor into its serial
bootloader, so no reset or boot wire between the chips is needed (4); USB on the main SoC for
the console; and a debug port (SWD) on each chip for the bootloaders. Everything else a board
carries (its pins and sockets, a charger, a role as a gateway's radio HAT) is the board's, in
[`ports/README.md`](../../ports/README.md) and the board's own document.

### On the reference implementation

The reference node is the WP2 board ([`WP2Hardware.md`](../../ports/wp2/WP2Hardware.md)): an
EFR32FG25 main SoC (sub-GHz Wi-SUN; 1920 KB of flash, 512 KB of RAM; Micrium OS) and an EFR32MG24
coprocessor (OpenThread and BLE concurrently through the SDK's dynamic multiprotocol; FreeRTOS,
the pairing Silicon Labs tests with OpenThread). Its expansion I/O is the mikroBUS socket and
Qwiic (`WP2Hardware.md` §5), twelve MB1 pins. The dev kits are for evaluation without a Firia board: `dk_fg25_app` on
the xG25 kit (BRD4270B) and `dk_mg24_app`, the one-chip node, on the xG24 kit (BRD2606A). Where
this document gives a peripheral, a pin, an address or a size, it is the reference node's.
Otherwise specific to these parts and their SDK:

- **The vendor bootloader** on the main SoC is the SDK's Gecko bootloader; update image files are
  in its format (`.gbl`), lzma-compressed. The product ID that tells flash layouts apart (6.1) is
  `Firia WP2 FG25`, 0, 2.
- **The vendor toolchain** is the Silicon Labs SDK, configured by each image's `.slcp` and
  `slc_inputs.toml` and regenerated by its tools; the runtime (and, in the core, MicroPython) is
  added by each image's hand-written `CMakeLists.txt`, so a regenerate cannot drop it.
- **The NV store** is the SDK's NVM3 (6.4), which on these parts takes a critical section around
  each call, so the VM task calls it directly.
- **Clocks.** The FG25's SYSCLK runs from the RFFPLL, fed by the HFXO, and the clock manager's
  default starts the HFXO only when RAIL (the SDK's radio layer) is linked, so both images enable
  the HFXO explicitly; an image without a radio would otherwise switch to a PLL that never starts
  and lose SWD until `commander device recover`. The MG24's LFRCO runs about 4650 ppm fast
  (7 minutes a day), hence the LFXO (7.1, 8.4 rule 5).
- **Sleep.** The bare-metal loop sleeps in EM1 (peripherals running); the 1 MHz timer behind
  `ticks_us` stops in EM2, deep sleep (8.4 rule 4).
- **Strings a tool reads:** the USB device's product is `WP2`, the first line of `version` is
  `Firmware: main vX.Y, coproc vX.Y`, and `sys` gives the coprocessor's reset cause on a line
  `Coproc reset:`.
- The Wi-SUN demonstration certificates and key this repository ships are Silicon Labs' (5.6).

## 3. Repository

### 3.2 Layout

```
firmware/
  node/                  the node core: MicroPython port (mp/), natives, CLI, OTA
  core/                  shared C: gateway protocol, data model engine, QCBOR, uart_rpc, coproc_link, ota
  runtime/               the NodeScale runtime, shared by the standalone images (4.1)
  runtime/efr32/         the chip family's side of core_port.h and uart_hal.h (4.1)
  net/                   the choice of core/net_port.h's implementation (net_port_select.c)
  micropython/           MicroPython, vendored at a pinned release tag
  python/                Python applications, libraries and tools (section 8)
  tools/  docs/  patches/
ports/
  wp2/wp2_fg25_app/      the core's project: main, board headers, USB DFU, the hat console
  wp2/wp2_fg25_boot_app/ the main SoC's application bootloader, one storage slot
  wp2/wp2_mg24_app/      the coprocessor: link server, OpenThread, BLE
  wp2/wp2_mg24_boot_app/ the coprocessor's serial bootloader on the coprocessor link
  wp2/wp2_fg25_rcp_wisun/  Wi-SUN RCP for the board as a gateway's HAT
  wp2/wp2_fg25_boot_rcp/ its UART XMODEM bootloader, GPIO entry PD03
  wp2/wp2_mg24_rcp_ot/   OpenThread RCP for the board as a gateway's HAT
  wp2/wp2_mg24_boot_rcp/ its UART XMODEM bootloader, GPIO entry PD02
  wp2/wp2_fg25_hat_relay/  the HAT FG25 as a relay from the Pi to its MG24, while it is converted
  dk_fg25/dk_fg25_app/  dk_mg24/dk_mg24_app/   the node on the two dev kits
  wisun/node/            core/net_port.h on Wi-SUN
  thread/node/           core/net_port.h on Thread, through the coprocessor or on the chip itself
```

**Who uses the shared C folders:**

| Folder | Images |
|---|---|
| `core/cbor/` | the standalone images |
| `core/uart_rpc/` | the standalone images |
| `core/` protocol and data model (`node_proto`, `coap_server`, `data_model`, `rpc_*`, `net_port.h`, `core_port.h`) | `wp2_fg25_app` |
| `runtime/` | all four standalone images |
| `net/` | `wp2_fg25_app` |

### 3.3 Boundaries

- **The test tiers** are the core's own (9): the engine's C and the Python on the host, and the
  gateway's pytest tiers (`unit`, `integration`, `e2e`, `golden`, and `perf`, which runs only when
  asked for). No tier runs the node firmware itself: the demo mock fleet is written in Python, its
  nodes measure no battery and report `batSoc` as not measured, as a NodeScale node with no
  battery application does. A product may add tiers of its own, registering its markers with
  pytest; a node simulated from the core is not built (9.2).
- **The boundary rules** are two, over `core/`, `runtime/`, `net/`, `node/`, the meshes' node code
  and `wp2_fg25_app/` and `wp2_mg24_app/`: the Wi-SUN API appears only under `ports/wisun/node/` and
  OpenThread only in `wp2_mg24_app/` (the coprocessor runs the Thread stack itself) and in
  `ports/thread/node/` in `net_thread_ot.c` and `thread_radio_ot.c` (a one-chip node does), and every quoted
  include in `core/` resolves inside `core/` apart from the image's `features.h`, so `core/`
  reaches the radio only through `net_port.h`.

## 4. Images

| Image | Chip | Based on | Linked at | Notes |
|---|---|---|---|---|
| `wp2_fg25_boot_app` | main SoC | the vendor bootloader | `0x08000000` | application bootloader, internal storage, **one slot** (6.1), compressed images; touches no GPIO |
| `wp2_fg25_app` | main SoC | | `0x08006000` | The core (section 5) |
| `wp2_mg24_boot_app` | coprocessor | | `0x08000000` | uart_rpc serial bootloader on the coprocessor link at 921600 on the HFXO (version -102), software entry only, keeps control on an invalid app |
| `wp2_mg24_app` | coprocessor | | `0x08010000` | The coprocessor (section 7) |
| `wp2_fg25_rcp_wisun` | main SoC | SDK `wisun_rcp` | `0x08006000` | Wi-SUN RCP on a gateway's HAT |
| `wp2_fg25_boot_rcp` | main SoC | SDK UART XMODEM bootloader | `0x08000000` | The RCP's bootloader |
| `wp2_mg24_rcp_ot` | coprocessor | SDK `ot-rcp` | `0x08006000` | OpenThread RCP on a gateway's HAT |
| `wp2_mg24_boot_rcp` | coprocessor | SDK UART XMODEM bootloader | `0x08000000` | The RCP's bootloader; version 2, so it installs over `wp2_mg24_boot_app` as an upgrade |
| `wp2_fg25_hat_relay` | main SoC | | `0x08006000` | A byte relay from the Pi's UART to the coprocessor link, run only while `nodescale-gateway radio convert` puts an RCP on the HAT's MG24 |
| `ports/dk_fg25/dk_fg25_app` | the main SoC's part, on its dev kit | `wp2_fg25_app`'s sources | `0x08006000` | The core on a dev kit, for evaluation |
| `ports/dk_mg24/dk_mg24_app` | a one-chip dev kit: the core and Thread on one SoC | `wp2_mg24_app`'s and `wp2_fg25_app`'s sources | | A NodeScale Thread node on one chip, for evaluation |

The four standalone images are the platform's; the four RCP images and the relay serve the board's other role,
a gateway's radio HAT, and run none of the NodeScale core. Pins per image are the board's
document ([`WP2Hardware.md`](../../ports/wp2/WP2Hardware.md) §8), and no application image
configures the RCP bootloaders' entry pins (PD03 on the main SoC, PD02 on the coprocessor) as an
output.

**Factory programming of a standalone unit:** the four standalone images over SWD; provisioning
over the USB CLI (`net use`, network credentials); the application bundle, built
with `python3 firmware/python/tools/bundle.py build <app>` (8.3), installed over the air from the
gateway's goal ([`FirmwareUpdate.md`](FirmwareUpdate.md) §4.4). A unit with no bundle is a
valid, reachable node with only its core sets (5.1).

### 4.1 The NodeScale runtime

The four standalone images run one event loop, `firmware/runtime/`, and so can a bare-metal
image on a coprocessor, such as the microcontroller of a board on the 40-pin header (7.4).

| File | What it is |
|---|---|
| `app.h`, `app.c` | The AppMain loop: `post_event_handler`, `post_event_sure`, `post_event_sure_delayed`, `register_periodic_event`, `register_periodic_timer_direct` (both cancelled by `app_timer_cancel`), `get_system_time_ms`, the loop statistics (`get_event_loop_stats`) and `app_set_loop_poll()`, for input that has no event of its own (the coprocessor link, the console). The loop warns past 50 ms in a handler or a loop poll. The queue is short (10 events; 15 in `app_bare.c`) and a post it has no room for returns false: right for a periodic tick, which the next makes up for. An event nothing makes up for is posted with `post_event_sure()`, or after a delay with `post_event_sure_delayed()`, whose callers keep a place for it to wait in: AppMain runs it after what filled the queue, and before anything posted after it. Nothing retries on a timer, so a stuck AppMain runs neither them nor the watchdog's feed. At most 16 delayed events are timed at once (`events` shows the peak); one more waits in its place until one of them has run, and is late if its time comes first |
| `app_rtos.c`, `app_bare.c` | The two builds of the loop; an image compiles `app.c` with one (`app_port.h` is the seam). `app_rtos.c`: AppMain is a CMSIS-OS2 task on a message queue, the timers RTOS timers (the radios). `app_bare.c`: AppMain is the bare-metal main loop on the main stack, events wait in a ring interrupts post to, the timers are sleeptimer timers whose callbacks run in its interrupt, and the core sleeps (peripherals running) when there is nothing to do (a coprocessor's image with no RTOS) |
| `led_mgr.h`, `led_mgr.c` | The LED manager: sole owner of the indicator LEDs, with the heartbeat wink (100 ms on, once a second) on GREEN. The image names its LEDs in `led_mgr_leds[]`; the reference board has only GREEN ("D1" on the main SoC, PD04; "D2" on the coprocessor, PD03), so RED is `NULL` |
| `reset.h`, `reset.c` | Why the chip last reset and the watchdog that resets it: `EMU_RSTCAUSE` latched first thing in `main()` and logged at boot, a software reset's reason carried across the reset in `.noinit`, and arming and feeding WDOG0 |
| `nv_mgr.h`, `nv_mgr.c` | The NV manager: commits and restores every NV-flagged data-model property over every set present, and `nv_restore_set()` for a set just registered. Compiled by `wp2_fg25_app` |
| `efr32/core_port.c`, `core_port_lock.c` | `core/core_port.h` on top of the loop, PSA for `core_random32`, the data model's lock (one recursive mutex), and `core_log_vprint`, which prints a `core_log()` line at the SDK's log level of the same number (`CORE_LOG_*`, 5.7) |
| `efr32/uart_hal.c` | `core/uart_rpc`'s UART over an SDK iostream: the coprocessor link, written by DMA where the instance is in async TX mode (the coprocessor, 7.2) |
| `usb_drv.h`, `usb_drv.c` | The USB CDC ACM console as an `sl_iostream`, with the chip's unique ID as its serial number, and its receive task (5.7) |
| `uart_console.h`, `uart_console.c` | A console on a UART, for the dev kits' VCOM |

Each image keeps `main.c` and `app_init.c`, which starts the AppMain task with its stack (8 KB
on the main SoC, 6 KB on the coprocessor) and implements `app_start()`; the loop calls it once,
after the queue exists and before the first dispatch. The runtime is added by each image's
hand-written `CMakeLists.txt`, so regenerating the vendor configuration cannot drop it.

**Watchdog.** Each image arms WDOG0 with `debugRun` off (it freezes with a halted core) and
feeds it once a second from a periodic event: about 65 s on the main SoC (ULFRCO), 8 s on the
coprocessor (LFXO). A stopped loop resets the chip and the next boot says `WDOG0`.

**Clocks.** Both images enable the HFXO explicitly (`SL_CLOCK_MANAGER_HFXO_EN = ENABLE`), since
the main SoC's system clock depends on it and the SDK's default (AUTO) starts it only with a
radio linked (On the reference implementation). Both run their LF branches from the board's
32.768 kHz crystal, the LFXO (7.1, 8.4 rule 5).

**Logs.** The main SoC logs to its USB console (5.7): the device enumerates with its unique ID
as serial number, waits up to 2 s at boot for a terminal, and drops writes while
none is attached. The coprocessor has no USB and logs to SEGGER RTT channel 0. It sets RTT as its
console first thing in `app_start()`: the SDK's `sl_iostream_set_console_instance()` prefers any
UART, which would put log text on the coprocessor link with no COBS delimiter and break every frame.

## 5. The core (`wp2_fg25_app`)

### 5.1 Responsibilities

- Gateway protocol: `node_proto` and `coap_server` from `core/`.
- Data model engine and NV persistence (`core/data_model.c`, `runtime/nv_mgr.c`), with
  application feature sets registered at run time (5.3).
- Core-owned feature sets, compiled in: `node` always; `app` (`FirmwareUpdate.md` §4.4) on
  every node; `thrdnet` when Thread is the network; `pwr` reporting `PWR_BATSOC_NOT_MEASURED`
  unless an application takes it over.
- Network: start and keep the network chosen in NV configuration (5.6), independent of Python.
- USB CDC console: the CLI, and the Python REPL behind it (5.7).
- OTA: both chips' images and Python application bundles
  ([`FirmwareUpdate.md`](FirmwareUpdate.md)); the flash and NV they use are section 6.
- The MicroPython VM and the application supervisor (5.2, 5.8).
- LED indicator, watchdog, reset cause, time sync (`runtime/`).

**With no application installed** the core boots, starts the configured network (none by
default), answers the gateway with its core sets, accepts OTA, and serves the CLI and REPL.
The network and OTA never depend on Python, so a broken application can always be replaced
over the air.

### 5.2 Tasks and threading

| Task | Priority | Runs | Stack |
|---|---|---|---|
| Wi-SUN stack tasks | SDK default | the Wi-SUN stack (Wi-SUN nodes only) | SDK |
| `ws_evt` | AboveNormal | the SDK's Wi-SUN event manager, its own handlers (which print) and then ours, which only post to AppMain (`ports/wisun/node/net_wisun.c`) | 2 KB (SDK 1000 B; `ports/wisun/node/ws_evt_stack.h`) |
| AppMain | AboveNormal | `runtime/app.c` loop: gateway protocol, data model encode and decode, CLI, OTA, network, coprocessor link client, watchdog feed | 8 KB |
| USB receive | Normal | the console's input (5.7) | |
| VM | BelowNormal | MicroPython: `_boot.py`, `boot.py`, `main.py`, callbacks, REPL | 16 KB |

The VM runs in **its own task**, below AppMain and the console's input, not inside AppMain:

- A slow or stuck Python handler cannot delay a gateway poll, the watchdog feed or OTA. This is
  what keeps a misbehaving application from dropping the node off the mesh.
- Standard MicroPython semantics work unmodified: a blocking REPL, `time.sleep_ms`, `asyncio`.

Rules:

1. **Only the VM task touches the VM.** Other tasks reach Python through `firmware/node/mp/vm.c`:
   a CLI line for a Python command goes on a four-deep queue (`vm_post_cli()`), and a gateway
   write (`vm_post_written()`), a BLE window (`vm_post_ble()`) and a `Pin` interrupt are
   flags; each wakes the VM task. The VM's event hook (`vm_event_hook()`, which also bumps the
   heartbeat, 5.8) drains them and schedules the registered callbacks. The VM waits on a thread
   flag, so the chip idles when Python does.
2. **The data model has one lock.** AppMain holds it while encoding or decoding a gateway
   request. Each `nodescale.dm` call holds it for that call only; `with dm.batch():` holds it
   across several writes so a poll never sees a half-updated set. No native holds it while
   calling into Python.
3. **Natives never block AppMain.** A native that needs AppMain (sending on the coprocessor link, for
   example) posts to AppMain and, if it needs a result, waits in the VM task, always with a
   timeout.

### 5.3 Data model: runtime registration

Where each part of a generated `features.c` lives:

| Part | Core sets (`node`, `pwr`, `thrdnet`, `app`) | Application sets |
|---|---|---|
| Schema: `feature_set_t` and `prop_descriptor_t` tables (keys, types, access, change detection, array sizes, offsets) | generated C, compiled in | generated Python (5.4), in the application's files in flash; the core builds the tables in RAM from it |
| Storage: the C struct for live values and its snapshot | compiled in | allocated by the core from a fixed data-model pool at registration |
| Init values and the `init_fn` | compiled in | carried in the schema; applied by the core at allocation |
| C accessors (`features_get_envsns()`) | compiled in | none: Python uses `nodescale.dm` |

The generated Python plus the compiled-in core sets are together the flash-resident equivalent
of `features.c`. An application set's values live in a RAM pool allocated at run time rather
than in a compiled struct; the engine is descriptor-driven (encode, decode and change detection
read `offset`, `type`, `array_count`), so the same code serves both.

Registration, when Python calls `dm.register(envsns)` (`core/data_model.c`,
`data_model_register()`):

1. Check the schema blob (`core/dm_schema.c`): its version, lengths, 1 to 64 properties, known
   types and flags, unique keys, each array's count property an unsigned integer. Then check its
   identity (`check_identity()`): no present set of another key has its name, and its NV
   properties fit the extended NV layout. A compiled set's key refuses registration (below).
2. Lay its values out at natural alignment and take one region of the 8 KB pool for its
   descriptors, names, live values and snapshot (fails cleanly, saying so, when the pool is
   full). Initialise every value from the blob.
3. Add it to the set table (the compiled sets, then up to 8 registered ones).
4. Restore the set's `RW_NV` properties from the NV store (6.4). A record whose size differs from the
   property's is not read.
5. Invalidate the snapshot, so the next `get` is a full `fget`, and refresh `node.featSets`.

**Feature sets the core was not built with.** The core's model is its compiled sets, the core
pack's (5.4), and an application's set need not be in it: the schema blob its bundle carries is
the set's identity. A set key is unique within the core and one pack, not across every
application, and the build checks it (`shared/feature_allocation.lock.yaml`); the node cannot see
another pack's allocation and does not need to. So a new feature set, a new role or a new pack
is a bundle and a gateway update, never a core release. The pieces:

- **The pack.** A bundle names its pack (`app.json`'s `pack`, the header's `pack`, 6.3), and the
  core reports it in `app.pack`. The gateway reads the node's other set keys in that pack's
  namespace beside the core's, so two packs may use one key. Before `main.py` runs
  (`bundle_mgr_app_started()`), an application of another pack than the last finds no set
  registered: `data_model_clear_registered()` drops the last pack's sets and hands `pwr` back.
- **No enable bit.** A registered set takes no bit in `node.featureMask`: it is reported from
  the moment it registers, whatever position its blob names (`0xFF`, none, for a pack's new set).
  The mask names only compiled sets. State that was indexed by bit (the written mask,
  `nodescale.dm.on_written`'s callbacks) is indexed by the set's slot in the table.
- **Roles are the gateway's.** The application is the node's role; the gateway classifies a node
  by its pack and `featSets`. No mask is stored: the core enables `node` and `pwr` always,
  `thrdnet` on Thread and `app` itself, so the CLI's `features set` has nothing to set (5.7), and a
  stored mask found at boot is deleted.
- **Required core sets.** `app.json`'s `core` names the core sets the application needs (the
  header's `core`); the core enables them on top of its own sets while it runs, with no
  reboot, and refuses a bundle naming one it does not have, at install and at every VM start.
- **NV across a change of pack** (6.4): the registered sets' records belong to one pack.

The blob's layout is documented beside `FeatureRegistry.schema_blob()` in
`shared/feature_encoder.py`, and the schema hash is FNV-1a over the blob. A compiled set refuses
registration, except that `take_over=True` hands `pwr` to the application when the blob matches
the compiled set property for property; from then the core writes none of it.

Lifetime:

- **Re-registration across VM restarts is idempotent.** Sets are keyed by feature key and a
  schema hash. Same hash: the existing set and its values are kept, and nothing is invalidated.
  New hash (the update changed the set): build the new set in the same table slot, copy the
  values whose key, type and length are unchanged, free the old region (the pool is compacted:
  what lies above it moves down and its sets are re-pointed), invalidate the snapshot.
- **Sets outlive the VM.** A VM restart unregisters nothing, so the gateway sees no gap. A
  reboot clears application sets, and so does an application of another pack; they
  re-register when the application starts.
- **What the gateway sees:** compiled sets enabled in `node.featureMask`, and every registered
  set. `node.featSets` names exactly those, the compiled ones first. Between boot and
  registration an application set is absent from every report, and a desired value the gateway
  sends for it is skipped without error; registration triggers a full `fget` (section 11).
- **The lock.** One recursive mutex (`core_dm_lock()` in `core/core_port.h`). The VM takes it
  only to copy a value in or out, after converting between Python and C, so a Python exception
  never leaves it held; `dm.batch()` holds it across its block, and a soft restart releases a
  hold the unwinding skipped. A gateway poll does not wait for it: it answers 5.03 at once, and
  the gateway asks again each second for up to 3 s, then counts the poll as answered but
  refused, never as missed. Nothing in AppMain waits on the lock: what a poll's writes set off
  (the NV commit, the notice to Python) runs inside the poll's own hold, and the CLI's `dm`
  formats its output under the lock and prints it after. The engine counts holds over 50 ms
  (`dm` shows them, with the longest) and logs each.
- **Array counts** are read at their count property's own width, whatever the array's element
  type.

### 5.4 Where Python's data model comes from

`shared/features_desc.py` (with its fragments and `feature_allocation.lock.yaml`) is the single
source of truth, because the gateway decodes every node with it. **The on-device definition of
an application set is Python, generated from that source, and changing it needs no core
firmware.**

- A generator target, `features_desc.py --generate-mpy`, writes
  `firmware/python/gen/nodescale_features/<set>.py` for every set of the core and demo packs, core
  sets included: an application that takes `pwr` over registers it from its module, and reads a
  core set's keys from it. Each file holds the schema blob the core registers (`SCHEMA`, 5.3), the
  set's `KEY`, and, for application code, the property keys, enums and alarm IDs as constants. A
  set whose init value is a C build macro (`node.fwMainCur`) has `SCHEMA = None`: only the core
  has it. Those are committed; another pack's modules are generated
  into its bundle by `bundle.py`, so the committed output is the same whether or not the tree
  carries them.
- The core's own C side is generated the same way, with `--runtime-sets`
  (`node`, `pwr` and `app`, with `thrdnet` by default, named in `wp2_fg25_app_cmake/CMakeLists.txt`'s
  `nodescale_core()` call, and `--nv-layout extended --runtime-sets` in
  `firmware/cmake/nodescale_core.cmake`): the compiled sets, the core pack's, are its whole model,
  and it carries no roles. A gateway test checks that the reference core compiles only core sets.
- `tagctl` and `thrdnet` are optional (`OPTIONAL_SETS` in `shared/features_core.py`): an image
  names the ones it compiles in `NODESCALE_OPTIONAL_SETS` (`firmware/cmake/optional_sets.cmake`;
  the reference core and the dev kits default to `thrdnet`, their `nodescale_core()` call's
  `OPTIONAL_SETS`), and core C fills one only under
  `#if defined(FEATURE_<SET>_ENABLED)`, which `firmware/tools/check_optional_sets.py` holds it to.
  A node whose image leaves a set out never reports it; the gateway refuses a write to it by
  name, and no role is told apart by it.
- Applications import it: `from nodescale_features import envsns`. It ships in the application's
  bundle like any other module, and is not frozen into the image: MicroPython finds a package in
  one place on `sys.path`, so a frozen `nodescale_features` would hide a newer set an application
  brought, and freezing them all would make a new set a core change.
- The bundle carries a set's module with the constants its application's sources cannot reach
  made private (`bundle.py`, `used_names()`): a public constant is a global of the module on the
  node, a dictionary entry and an interned name held from load, and a private one is folded in
  at compile time. What the sources reach is read from them: a name they spell, in code or in a
  string a table looks it up by; the upper case of any name-like string (a lookup by
  `n.upper()`); and every name under a prefix a string of theirs spells ending in `_` (a lookup
  by prefix, or `dir()` filtered by one). The module's head (`NAME`, `KEY`, `SCHEMA`, which the
  core reads) is never touched. A lookup built any other way must go through one of those three,
  and an application's tests resolve its lookups through its bundle (`bundle.used_names()` and
  `bundle.strip_unused()`, run over the bundle the application ships).
- Generated files are committed and CI fails on drift
  (`tests/unit/mesh/test_feature_runtime_sets.py` in the gateway), like `features.{h,c}`.

Adding or changing a property or a set: edit the pack's fragment and the lock file, regenerate,
update the application, ship a gateway image to gateways and then the bundle to nodes (an older
gateway skips a property key it does not know, but a set it does not know is skipped whole). No
`wp2_fg25_app` change. A property that is not in `shared/` cannot be sent, because the gateway
could not decode it.

Ownership: a set is either core-owned or registered by exactly one application
package. `pwr` is the one core set an application may take over
(`dm.register(pwr, take_over=True)`). Until one does, the core reports `pwr`
generically: a USB-powered node measures no battery, so `batSoc` reads `PWR_BATSOC_NOT_MEASURED`.

### 5.5 Rules the data model keeps (gateway contract)

These are behaviours the gateway depends on, implemented by `core/data_model.c`, `nv_mgr.c` and
`node_proto.c`. The Python API must not open a way around them.

| Rule | Enforced where |
|---|---|
| An `fget` response fits `COAP_RPC_RESPONSE_BUFFER_SIZE` (1024), mirrored by `FGET_RESPONSE_BUDGET_BYTES` in `shared/feature_encoder.py` | engine; the generator rejects sets that cannot fit |
| Deadband, diff retention, sparse deltas, freshness after a lost response | engine |
| **Firmware never writes an `RW_NV` property** (Twin Wins; `test_invariant_firmware_never_writes_nv.py`) | `nodescale.dm.set()` raises on any `RW_NV` property. Python reads the gateway's configuration and writes `RO` properties, and resets an `RW` command of its own set once acted on (API 13) |
| The gateway re-sends a written value every poll until it converges | `on_written` callbacks must be idempotent (documented in the API) |
| A guarded group (`nodescale.dm.validate()`, API 15) applies whole or not at all, and never before the application accepts it | engine: a write touching the group is decoded into the group's held candidate, never the live values, and the reply reports the live ones. The candidate is asked about under a generation (the VM's callback, `vm_post_validate()`), and AppMain applies the verdict (`dm_core.c`): accepted, the group becomes live, NV commits and `on_written` runs; refused, the live values stay. A refusal is remembered against the exact candidate until the group accepts a write or is armed again, so the gateway's per-poll resend is refused unasked; no answer in 2 s (busy) and no application armed (no-app, after a soft restart) are not remembered. A registration of the set drops its guards no application armed again since the restart, and an update of its schema drops them all, only once the update has succeeded. No CoAP error is returned: this gateway takes a 4.xx as refusing the whole poll. `app.wrRefused` reports the last refusal (set key, code, sequence) for the gateway to show; up to 4 guards, 16 members each, held in the data-model pool |
| Feature keys and mask bits are permanent; images carry subsets, never renumber | generator and lock file |
| Alarm IDs per set, keyed by (node, set, alarm) on the gateway | generated constants; `dm.alarm_set()` keeps `alarm`, `alarms_active` and `alarms_rtn` consistent, and the engine applies the gateway's `alarms_ack` as it lands |
| A set enabled but not registered is absent, and its desired values are skipped without error; `node.featSets` is always sent and names the sets present (section 11) | engine |

### 5.6 Network

`core/node_proto` sends and receives through `core/net_port.h`, a small C interface (UDP open,
send, receive, reopen; link state; routable; EUI-64). It keeps the protocol code free of any
radio stack, puts two networks behind one image, chosen at boot, and leaves room for a host
implementation (9.2). Each mesh's implementation of `net_port.h` is its node code in
`ports/<mesh>/node/`, and `firmware/net/` chooses between them:

| Folder | Network | Notes |
|---|---|---|
| `ports/wisun/node/` | Wi-SUN on the main SoC's sub-GHz radio | The Wi-SUN node code behind `net_port.h`: the join, its watchdog, UDP |
| `ports/thread/node/` | Thread through the coprocessor, or on the node's own chip | `net_thread_link.c`: `net_port` over the coprocessor link's `net` service (7.2). `net_thread_ot.c`, on a one-chip node: `net_port` straight over OpenThread |

`firmware/node/net_core.c` holds the selection, the gateway protocol's hooks (time, gateway
writes to `dm_core`, the remote `cmd`), the LED, the UTC and the `net`, `nb` and `utc`
commands, and names no mesh. Each mesh describes itself to it in one `net_mesh_t`
(`firmware/net/net_mesh.h`) beside its adapter: its port, its `net use` word and stored kind,
its start and tick, its lines in `net` and `nb`, and its commands. `ports/wisun/node/net_wisun_mesh.c`
holds Wi-SUN's (the rejoin escalation, `net deny`, `wisun`, `rf`) and
`ports/thread/node/net_thread_mesh.c` Thread's (thrdnet, `thread`, and `ot` with a coprocessor). Each board lists the
meshes it carries in its `net_meshes.c`. The NV records are in `nv_keys.h`.

**Transmit power.** Each radio's transmit power is a setting of the node set, in dBm:
`node.txPwrMain` for Wi-SUN, on the main SoC's own radio, and `node.txPwrCoproc` for Thread,
which always runs on the coprocessor's 802.15.4 radio (on a board with no second chip, the
coprocessor's half in the same image). A node on Thread stores `node.txPwrMain` and never uses
it. They default to what the border routers ask for with none set (20 and 10), are kept in NV
like every RW_NV property, and are written by the gateway (any property write) or at the console
(`dm node txPwrMain -6`). Each takes -20 dBm up to its default, which is also its ceiling: the
setting turns a radio down, never above the power the device is certified at, even on a part that
delivers more. The gateway refuses a value outside that range, and the node holds
whatever NV holds to the same bounds (`node/tx_power.h`); the radio then holds it to what its
part delivers. Turned down on every radio of a site, they shorten each link, so a small site
takes several hops. The main SoC's mesh reads its setting when the network starts, since a
Wi-SUN stack takes a power only before it connects: a new value applies at the node's next
restart (`node.rebootTmo`), and `wisun` shows the power in use and any stored one waiting. The
coprocessor forgets its power when it resets, so the main SoC sends `node.txPwrCoproc` at each
link session's start and within a second of any change (7.2); `coproc` shows the power the
radio runs, as the coprocessor reads it back (less than was sent on a part that delivers less),
or that the coprocessor refused it.
BLE advertising keeps its own power, which the application sets per advertisement (7.3).

A power turned down too far takes a node off the mesh, so the node comes back by itself: the
**transmit power fallback** (`node/tx_power.h`). With no gateway contact on either clock for
30 minutes, a node runs each radio turned below its default at the default until its next
restart. Thread falls back at once; Wi-SUN, which takes a power only as
its network starts, restarts into it with the reset reason `transmit power fallback`, after the
same per-node offset as the rejoin escalation (up to 30 minutes more) so a site does not restart
together. A boot after that restart, or after the rejoin escalation's, runs each radio stored
below its default at the default. On Wi-SUN a link that is up holds the fallback off: the
power reaches the border router's mesh, so a silent gateway is not its doing. Thread decides on
gateway contact alone, on every node (one whose mesh is Wi-SUN included), since its link is up
too for turned-down nodes that hear only each other in a partition of their own; its fallback is
live and costs no restart. NV is never written,
`wisun` and `coproc` each say when a fallback is in force and what is stored, and the next
ordinary restart (`node.rebootTmo`, an update) runs the stored settings again. On Thread a new
setting of another value ends the fallback at once (the same value written again changes
nothing the node can see). `node.txPwrFallback` says which radios run a fallback (bit 0 Wi-SUN,
bit 1 Thread), so the gateway sees one.

- The network is **core configuration in NV**, set over the CLI: `net use wisun|thread|none`,
  plus `wisun name <name>` and `thread name <name>` (section 12, Thread credentials; until one is stored, `WISUN_DEFAULT_NAME`
  and `THREAD_DEFAULT_NAME` in `net/net_mesh.h`: `NodeScale`, which
  `deploy/openthread/entrypoint.sh` forms a Thread network with when given no name, unless the
  board's port builds in a name of its own), or `thread join <dataset TLV hex>` to store a full
  active dataset in place of the name (`thread clear` drops it). `ot <command>` passes a line to
  the coprocessor's OpenThread CLI and prints its reply (7.2), so everything else OpenThread offers
  during development needs no command of its own. **One network at a time**: Wi-SUN and Thread are never
  both up. The core starts the configured one at boot, before Python runs, and a change takes
  effect at the next reboot. A new board joins nothing. Applications never start or stop the
  network; they read it through `nodescale.net` (5.10): the link (`state()`, the words `net`
  prints), `kind()`, and `registered()`, with `on_change(callback)` called on a change of either
  or a rejoin. `net_core` publishes the link and the registration for the VM: at each link change
  and on the network's tick (1 s on Wi-SUN, 5 s on Thread), since a registration that lapses with
  lost contact has no event of its own (`node_proto` re-checks it wherever it is read).
  `gateway_status(out)` gives the last advertisement's status word and its age, and
  `contact(out)` the gateway's two contact clocks (`core/node_contact.h`), both from
  `node_proto_contact()`, which any task may call (API 13). Each fills the caller's list of 2
  and returns it, so a loop reading them every tick allocates nothing, with each age held at
  2**30 - 1 ms, a small int (API 16). The core leaves the word's
  bits to the application.
- **A secure build carries no default credential.** The defaults this repository ships are
  public: the default Thread key (section 12) and the SDK's Wi-SUN demonstration certificates
  and key. So a secure build joins Thread only with the dataset typed at its USB
  (`thread join <hex>`): `thread name` is refused, and neither the coprocessor nor a one-chip node
  (`ports/thread/node/net_thread_ot.c`) has a join by name: each refuses to start Thread
  without a dataset. A secure Wi-SUN build is built with the owner's chain, from
  the folder `NODESCALE_WISUN_CREDENTIALS` names (`ca.pem`, `device.pem`, `device.key`;
  `ports/wisun/node/wisun_creds.h`), and its configure fails with no folder or with the demonstration
  chain in it. `tools/secure_build.sh` scans every secure image and fails on any of those bytes
  or on the join by name's text (`tools/check_no_default_creds.py`). On the gateway,
  `gw-site-join` prints the two lines to type at a node's USB: `thread join` with the network's
  dataset, and `site key` (4.2 of `FirmwareUpdate.md`).
- **BLE is not network configuration.** It is the application's (7.3): Python starts and stops
  scanning, listening and advertising, with the parameters it chooses, and they stop when the
  VM restarts. BLE is available whatever the network: beside Thread it shares the coprocessor's
  radio with it; with Wi-SUN or no network, the coprocessor runs BLE alone. The CLI's `ble`
  command shows the scan, listen and advertising state and can run a short scan on the bench; it does not configure the
  application's use of BLE.
- Both implementations are linked into one `wp2_fg25_app` (section 11); only the configured one starts,
  so the Wi-SUN stack's heap is allocated only on a Wi-SUN node (its stack initializes at every
  boot all the same). Each adapter exports its functions as a
  `net_port_ops_t`, and `net/net_port_select.c` implements `net_port.h` by forwarding to the one
  `net_core` chose at boot, so `node_proto` is unchanged.
- **A node has one device id and a link per radio (section 12, node identity).** The device id is the unit: the
  main SoC's EUI-64, read from its factory information whichever network runs (also the USB
  serial number and prodtest's `mac=`; on a one-chip node, its one radio's). Each radio keeps its
  own MAC on its mesh: on Wi-SUN the main SoC's, equal to the device id; on Thread the
  coprocessor's EUI-64, which the gateway's topology sweep learns (netdiag TLV 23) and matches node
  reports against. The main SoC learns it in the coprocessor link's `hello` (7.2). `register` carries
  `[link_mac, device_id]` (`node_proto`; `net` prints both); the gateway keys its record on the
  device id and holds the links, one active, so a unit moved between meshes keeps its record
  (gateway-server `README.md`, "A device and its links").
- **The rejoin escalation** (a reboot after 3 h plus jitter without gateway contact) is
  Wi-SUN's only. On Thread the coprocessor rescans for the network by name after 3 minutes detached
  (7.2), which covers a gateway that re-formed.
- **What the core keeps current**, once a second: `node.uptime`, `node.sysTmp` (the die
  temperature) and `node.meshRssi`, the signal of the node's link to its mesh parent: on Wi-SUN, the primary
  parent's smoothed levels in and out averaged, or its last packet's RSSI when neither is known,
  and -255 with no parent; on Thread, the uplink RSSI from the coprocessor's `state`. A second in which
  the application holds the data model skips the update.
- **The LED** blinks 500/500 ms while the configured network is not up and returns to the plain
  heartbeat once it is. An application may indicate something else (`nodescale.led`); a VM restart
  and the next link change put the network's indication back.
- **Identify and reboot** (`node.do_id`, `node.rebootTmo`) act and then clear: while
  `do_id` is true the LED shows the identify pattern (250/250 ms) in place of the heartbeat, and
  the pattern before it comes back when it is false; a `rebootTmo` of N is taken within a second,
  reads 0 from then on, and the node resets N seconds later, a countdown nothing cancels
  (`core/identify.h`, `firmware/node/sys_core.c`).
- **The gateway protocol's verbs** are `get`, `fget`, `cmd`, `cmore`, `lget` and `tst`
  (`GatewayProtocol.md` §4.1). No verb fetches a file: a node downloads images and bundles over
  TFTP when a goal names them (`core/ota/fw_fetch.c`; `FirmwareUpdate.md` §2.1).
- **On the reference node, Wi-SUN on the main SoC is 2-FSK only.** The radio configuration (the SDK's, with the second
  channel group `wp2_fg25_app/slc_inputs.toml` adds) carries the two FSK PHYs of channel plan 1
  (`phy_mode_id` 2 and 3, the base 3) and no OFDM, and the SoC's soft modem, which demodulates only
  SUN-OFDM and SUN-O-QPSK (FSK is the hardware demodulator's), loads no image
  (`SL_RAIL_UTIL_SFM_SEQUENCER_SUN_MODULATIONS_EMPTY`, set in `wp2_fg25_app.slcp`),
  which saves about 62 KB of flash. Neither end mode-switches: the node never calls
  `sl_wisun_set_mode_switch`. OFDM, if it is ever wanted, is a core update: the OFDM PHY back in
  the radio configuration (a channel group in `slc_inputs.toml`, `firmware/AGENTS.md` "The
  SDK"), and the soft modem's OFDM image.
- No power manager comes with the Wi-SUN FFN (the router stays awake), so 8.4 rule 6
  does not arise. TIMER0, the VM's `ticks_us`, is untouched by the stack.
- On Thread, image and file chunks reach the main SoC as ordinary UDP through the proxy. No
  chunk relay on the coprocessor is needed (`ports/wp2/WP2Hardware.md` §7a).

### 5.7 Console, CLI and REPL

The USB CDC console runs a line CLI in AppMain (`firmware/node/cli.c`) and, on request, the VM's
REPL.

| File | What it is |
|---|---|
| `runtime/usb_drv.c` | The output stream (any task may write; a lock keeps transfers whole) and the receive task |
| `firmware/node/console.c` | The input ring and who owns it: the CLI, the VM or the USB update session; the output a line at a time |
| `wp2_fg25_app/usb_dfu.c` | `dfu`: the USB update session that fills the slot (`FirmwareUpdate.md` §7) |
| `firmware/node/cli.c` | The line CLI in AppMain, its built-in commands, and the commands a Python application registers |
| `firmware/node/supervisor.c` | The VM's heartbeat watch, `app`, `fs`, `fault`, `py`'s usage and `repl` |
| `firmware/node/sys_core.c` | `os` and `nv` |

- **Input** is read by a USB receive task (`runtime/usb_drv.c`) that blocks in the SDK's read
  with no timeout (8.4 rule 1) and hands each 64-byte packet to one 2 KB ring
  (`firmware/node/console.c`). A full ring blocks the task, so the host waits; nothing is
  dropped. Whoever owns the console reads the ring: the CLI from the AppMain loop poll, or the
  VM. Ownership passes to the VM on `repl` or Ctrl-A, and back on Ctrl-X; to the USB update
  session on `dfu` (`usb_dfu.c`, `FirmwareUpdate.md` §7), and back when it ends. While the
  session holds it, Python's output is dropped as the log is.
- **Output** from any task goes to one USB stream, serialised by a lock that keeps each transfer
  whole. Every writer sends a character at a time, so `console.c`'s output stream (the image's
  default) also keeps each **line** whole: a line belongs to the task that wrote its first
  character until it writes `\n`, and another task waits for it. The wait is bounded: a line 20 ms
  old with nothing added over a waiter's 1 ms poll (the `node>` prompt, an echoed keystroke) is
  free, and no task waits more than 100 ms. So lines two tasks write at once (the SDK's Wi-SUN prints
  in its event task, AppMain's log of the same join state) never mix. The **log** goes there
  only while the CLI owns the console: a log line inside the raw REPL's byte protocol breaks
  `mpremote`, so while the REPL has it the log is dropped, and the CLI reports how many writes it
  dropped when it gets the console back. Writes with no terminal attached (no DTR) are dropped.
  A terminal that holds the port open without reading it would make every write wait out its
  100 ms timeout, several per log line, stalling whichever task logs. So the first write that
  times out marks the console stalled, and later writes are dropped at once. One asynchronous
  write, the note `(console: output dropped until this terminal reads)`, stays queued on the
  endpoint, and its completion is the sign the host reads again: the next write first reports
  `(console: N bytes of output dropped)`. A stall costs AppMain one 100 ms wait. A terminal that
  reopens the port starts afresh.
- **The log's level** is fixed at build time. The core logs at the five levels of
  `core/core_port.h`, `CORE_LOG_CRITICAL` (0) to `CORE_LOG_DEBUG` (4), and the port's
  `core_log_vprint` prints each at its SDK's level of the same number. The reference image prints
  INFO and above (`APP_LOG_LEVEL_FILTER_THRESHOLD` in `wp2_fg25_app.slcp`), and DEBUG lines are
  compiled out. The CoAP path's DEBUG lines, several a
  poll and some inside the data model's hold, would make each poll hold it over 50 ms and overrun
  the AppMain budget with a terminal attached. A development build that wants them sets the threshold to `APP_LOG_LEVEL_DEBUG` there. A
  line written under the data model's lock is formatted there and logged after the release
  (`Gateway wrote <sets>`, `Data model held N ms`). An application's `nodescale.sys.log()` lines
  are the same log, prefixed `py:`.
- **The tokenized log** (`core/log_ring.h`): every line at WARNING and above, the core's
  (`core_log()`) and the application's (`nodescale.sys.log()`), is also a record in a 2 KB ring in
  `.noinit`, which the gateway reads with `lget` (`GatewayProtocol.md` §4.6). A record is the
  hash of the line's format, its level and source, the uptime and the arguments, some 6 to 12
  bytes; its layout and the reference decoder are `shared/log_record.py`, which the core's host
  tests hold the encoder to. The ring checks its header's magic and CRC and walks its records at
  boot, so a software reset keeps it (a reboot, and a processor fault, which ends in one: 5.8) and
  memory the reset did not keep makes it anew with a new ring id: a power-on, and a pin reset
  too. Each boot puts a record of the reset
  cause, and `log` at the console shows the ring: its id, the records held, and whether it was
  kept or why it was made anew. `node.logSeq` counts the records
  written; it is VOLATILE, so the node reports it only when a poll targets it. Only the
  main SoC writes records: the coprocessor's lines, and the files the coprocessor shares (`runtime/app.c`,
  `reset.c`, `led_mgr.c`, `efr32/uart_hal.c`, `core/coproc_link/coproc_link.c`, `core/uart_rpc/`), log
  text alone.
- The interrupt character (Ctrl-C while Python executes) is taken out of the stream by the
  receive task and becomes a KeyboardInterrupt at once, as on every MicroPython port.
- **Line editing:** the up arrow recalls the last line and the down arrow clears it;
  Backspace and Ctrl-C work, nothing else edits mid-line. A line is at most 527
  characters (`CLI_LINE_MAX`), enough for `thread join` with a whole dataset, and at most 15
  arguments: a line with more is refused, not cut. Command names match whatever their case.
- **Over the mesh**, the gateway's `cmd` runs a line through the same CLI and returns what it
  printed. A secure build answers that way only the read-only lines `shared/mesh_commands.py`
  classes mesh-read, matched word for word and case for case, and refuses the rest with
  `refused: USB only in a secure build` (`core/cli_policy.h`, `GatewayProtocol.md` §8). In the
  table below, everything that changes the node (`py`, `fs format`, `nv reset`, the `app`,
  `thread`, `net`, `coproc` and `ble` subcommands, `radio antenna 0|1`, `wisun name <name>`, `ot`, `dm` writes,
  `sys reboot`) is USB only on a secure build, and so is every command an application
  registers. The bare `wisun name` read is answered: the network name is in every Wi-SUN
  advertisement, and the gateway's rename reads it from a secure node it could not rename.

The core's commands, as registered (`cli.c`, `sys_core.c`, `supervisor.c`, `net_core.c` and
the meshes' `net_wisun_mesh.c`, `net_thread_mesh.c` and `thread_radio_ot.c`, `dm_core.c`, `coproc_core.c`, `ble_core.c`,
`ota_mgr.c`). Where a tool outside the firmware parses a reply, the command keeps the name and
layout that tool reads:

| Command | Purpose | External consumer |
|---|---|---|
| `help`, `?` | the commands, the core's and the application's | |
| `mem` | the SDK heap with its high watermark (`sl_memory_get_heap_high_watermark()`), the GC heap and the VM stack | tools that parse this layout |
| `os` | each task's priority, stack size and stack high-water mark | tools that parse this layout |
| `nv`, `nv user`, `nv sys` | the NV store's state (the space before a repack, objects by owner: data model, core, `nodescale.nv`); its objects by key | tools that parse this layout |
| `nv reset` | erase all of the NV store and reboot 2 s later (after the reply): the feature mask, the network and its name or Thread dataset, the goal, every NV property and `nodescale.nv` record, the Wi-SUN stack's own. The file system, and with it the application, stays (`fs format`). The node comes back on no network | provisioning |
| `utc` | the node's UTC (epoch and ISO), or how many of the three consistent samples it has before it syncs; when it last synced; the advertisements that carried a time, the outliers rejected, the resyncs and the catch-ups; and their drift, each sample less the filtered clock (arrival jitter, not the clock's error), its min and max since the clock synced, last resynced or `utc clear`, so a burst queued during a join does not stay on show; `utc clear` starts the statistics again. The rules (`core/utc_sync.h`): no time before three consistent samples, an outlier past 0.5 s rejected, a jump past 5 s taken only after three in a row; three outliers in a row ahead of the filter (an advertisement is never early, so the filter is behind) catch it up to the earliest of them, so a late first advertisement does not leave the clock behind; and the three samples of a resync must span 15 s of the node's time, so a burst of advertisements queued during a join (seconds late, a second apart) never moves the clock; `node.utcSync` reports it | tools that parse this layout |
| `version` | both chips' firmware versions in the one line tools parse (its text is in On the reference implementation), then the build and MicroPython version | tools that parse this layout |
| `sys`, `sys reboot` | status: uptime, battery, temperature, UTC, the last reset (and the coprocessor's reset cause); reboot 2 s later, after the reply | the gateway's diagnostics; provisioning reads `Last reset:` |
| `events`, `events clear` | the event loops: the main SoC's longest and average handler, longest loop poll, handlers run, queue peak and drops, and the most delayed events pending at once, of 16; the coprocessor's longest handler and poll as of its last ping; all since the last clear | development; the gateway's diagnostics (bare `events` only) |
| `app` | the application's state, directory and soft-restart count, the bundle (and whether `/apps/dev` is present), the rollback copy (`previous`), the goal, the file system, and the application's area in the slot (`app area: image N, copy M of the slot's 80 pages`) | |
| `app restart`, `app stop` | soft-restart the VM; interrupt `main.py` (5.8) | |
| `app install [<app> <version>]` | install a bundle from the gateway, or the one staged in the slot, outside the goal (`FirmwareUpdate.md` §4.3) | development |
| `app rollback` | return to the rollback copy, the bundle that ran before the last install; `app` names it as `previous`. The image it replaces is gone: no rolling forward, no second rollback (`FirmwareUpdate.md` §4.3) | support |
| `py <statement>` | run one Python statement beside the application, in `__main__`; its output is the reply (5.9) | development, support, over the mesh's `cmd` |
| `repl` | stop `main.py` and enter the Python REPL on this console; USB only, refused over the mesh | |
| `fault` | the last processor fault and the count (5.8) | |
| `log` | the tokenized log's ring: its id, the records held and overwritten, the bytes used, and whether it was kept across the last reset or why it was made anew | |
| `fs`, `fs format` | the file system: its size, place and format count; erase it at a VM restart, now (over the mesh's `cmd` too) | the gateway, to recover a node |
| `dm`, `dm <set> [<prop> [<value>]]`, `dm fget` | the data model (below) | development, the demo web app's terminal |
| `features` | the compiled sets, their bits and whether enabled (the core decides each), and the sets registered (which take none) | |
| `net`, `net use wisun\|thread\|none`, `net deny <mac>\|clear` | network status (link, device id and link MAC, gateway, advertisements, registration) and selection; on Wi-SUN, refuse a neighbour until a reset (a development tool) | development, the demo web app's terminal |
| `wisun`, `wisun name [<name>]` | join state, MAC, addresses, network name, PAN id and hop count; show or store the network name | the gateway's network rename (it reads the reply), its diagnostics, provisioning |
| `thread`, `thread name <name>`, `thread join <hex>`, `thread clear` | Thread network name or dataset | |
| `ot <line>` | the coprocessor's OpenThread CLI, tunnelled over the coprocessor link (7.2); a one-chip node has none | development, support |
| `nb` | the neighbour table: on Wi-SUN type, MAC, RPL rank, ETX, the smoothed signal in and out, the last RSSI and the lifetime; on Thread OpenThread's `neighbor table`, from the coprocessor's CLI or, on a one-chip node, printed the same by the node | the demo web app's Mesh neighbors card |
| `rf`, `rf start [<channel>]`, `rf rx`, `rf send <n> [<bytes>] [<ms>]`, `rf stop`, `rf power <dBm>` | the sub-GHz RF test on the node's own PHY (the SDK's `wisun_rf_test` plugin, `ports/wisun/node/net_wisun_rf.c`): `start` takes the node off the mesh until a reboot and receives on a channel of the plan once the stack has disconnected; `rx` clears the counts and receives; `send` sends test frames (it runs to its end); bare `rf` gives the mode, the frames received with their RSSI (first, last, min, max, mean) and the frames sent. A Thread node can use it too, since its Wi-SUN stack never joins. Release builds only (`NET_WISUN_RF_TEST`): a debug core keeps the flash it takes for node code | RF and production testing |
| `coproc`, `coproc reboot`, `coproc bootloader`, `coproc antenna 0\|1` | the coprocessor link: whether the coprocessor answers, its version, EUI-64, uptime, reset cause, heap and antenna, the session counts; reset it, enter its bootloader, choose its antenna (7.1) | development |
| `radio`, `radio antenna [0\|1]` | a one-chip node's radio: the transmit power in use, and the antenna port; show or store the antenna (0 the board's own, 1 the U.FL) | development |
| `ble`, `ble scan [<s> [<duty>]]` | BLE scan and advertising state; a bench scan logging every AltBeacon heard each second (50 % duty by default) | bench |
| `mfota` | firmware OTA: enrollment, the image in progress, the slot, the last download and the coprocessor's DFU ([`MulticastUpdate.md`](MulticastUpdate.md)) | development |

**Commands the core leaves out**, on purpose:
- `loglevel`: the level is fixed at build time (above). A run-time filter costs 12.5 KB of the
  debug core's flash, which it has not got, and DEBUG at run time is the poll overrun above.
- `features set|add|rm|roles|default`: an application registers its own sets (5.3) and the
  core enables its own, so there is no mask to set. A set's name as a command: `dm <set>`, which cannot collide with an
  application's commands.
- An application's own commands (an actuator's, a sensor's, a production test's): the
  application registers them (`nodescale.cli.register`).

Output that only a person reads (`nb`, `net`, `mem`, `utc`, `mfota`) follows no outside layout.

`version`, `sys`, `features` and `dm` read the data model, and none of them waits out its lock.
While an application holds it (`dm.batch()`), `version`, `features` and `dm` reply `the data
model is busy (the application holds it); try again` and nothing else; a tool that reads one of
these treats that line as "ask again". `sys` waits at most 100 ms (`SYS_CORE_LOCK_MS`), then
prints its whole block with `busy` in place of the uptime, battery and temperature, so the lines
a manufacturing tool reads (`Last reset:`, `UTC Time:`, and the coprocessor's reset line) are always there.
Waiting out a batch would stop AppMain for as long as the batch, and with it the gateway protocol
and the watchdog feed.

**The data model at the console.** `dm` reaches every set:

| Command | What it does |
|---|---|
| `dm` | the sets present (owner, size, schema hash), the pool, and how often the lock was held over 50 ms (a gateway poll meanwhile answers busy) |
| `dm <set>` | every property of the set: key, name, access (`ro`, `ro-vol`, `rw`, `rw-nv`) and value |
| `dm <set> <prop>` | one property, as `set.prop = value` |
| `dm <set> <prop> <value>` | writes it as a gateway poll would, through the same decode, NV commit and `on_written`, then prints it back; a write to a guarded group (`dm.validate()`) is held for the application's check, as a poll's is |
| `dm fget` | a full report as CBOR hex (it advances the report state, as a real poll does) |

Names match without regard to case, and a property may be given by its key. Integers take `0x`
hex; a bool takes `true`/`false`, `1`/`0`, `on`/`off` or `yes`/`no`. A float takes a decimal with
an optional sign, fraction and exponent (`21.5`, `-0.25`, `1e-3`), read by MicroPython's own
parser as `float()` reads it; hex, `nan`, `inf` and a value past a float's range are refused
with "not a float". Arrays are read-only here
because the gateway protocol does not write them either. The gateway is the authority over a
node's settings: a `dm` write changes the node until the next poll, which sends the gateway's
target again. A set is reported only when it is both enabled and present.

**The REPL.**

- **`repl`** hands the console to the VM task's REPL, interrupting `main.py` if it is running, as
  Ctrl-C would. Ctrl-D soft-restarts the application, as in stock MicroPython; Ctrl-X returns to
  the CLI and leaves the REPL waiting for the next `repl`. Over the mesh's `cmd` it is refused
  (`cli_capturing()`): it would leave the application stopped with no one at the USB to type.
  To run Python without stopping the application, `py <statement>` (5.9). While the REPL owns USB, `cmd` over the
  mesh still works.
- **The REPL speaks MicroPython's raw REPL**, so `mpremote` works unmodified over USB (`fs cp`,
  `run`, `repl`). The CLI enters it on Ctrl-A at an empty prompt, which is what `mpremote`
  sends. Raw mode survives a soft restart, and then `main.py` does not run: `mpremote`
  soft-resets to get a clean VM, not to start the application.

**Python extends the CLI:** `nodescale.cli.register("env", handler, "help")`, up to eight
commands (`CLI_PY_MAX`). The command appears in `help`, runs from USB and, except on a secure
build, from `cmd` over the mesh, and its handler runs in the VM task with the line as argument
and its return value as the reply; an exception in it is the reply, and the application keeps
running. Registrations are released when the VM restarts. A reply that has not come in 10 s is
reported and dropped (the supervisor, not the CLI, deals with a stuck VM); each request carries
a sequence number, so a late answer is not taken for the next.

**Python runs the CLI:** `nodescale.cli.run(line)` runs one of the core's C commands as `cmd` does,
captured, and returns what it printed, a later answer (`ot`) on its own line. The VM posts the
line to AppMain and waits on a semaphore in 50 ms slices, taking the core's interrupt and a
restart's abort between them, for 15 s at most (`CLI_VM_WAIT_MS`: past `ot`'s 12 s, short of the
heartbeat's 30 s). It refuses what would wait for the VM itself (`py <statement>`, a Python
command) and is refused inside `dm.batch()`, whose lock a command may need; `cli_capturing()` is
true for it as for `cmd`, so `repl` and `dfu` refuse. A secure build runs from it only the lines
it answers over the mesh (`core/cli_policy.h`), its words compared exactly, and refuses the rest
with `EPERM`; it refuses whole, with `ValueError`, a line it would run cut short (a NUL, or
`CLI_LINE_MAX` bytes or more), where a dev build runs the line up to the cut. One request at a time, and a new one only
once AppMain has taken the last. It is an escape hatch for what has no `nodescale` call yet, not an
API: a command's output is free to change.

**Over the mesh.** `cmd` and `cmore` (chunked replies) carry any CLI line; the core's
C commands run through `cli_exec_capture()`, which returns what they print. A command that
answers later (`cli_defer()`: a Python command, `ot`, `ble`, and `nb` on Thread with a coprocessor) is answered the
same way: `cmd` replies an empty chunk with `more` set, and so does each `cmore` until the
answer comes (`node_proto_cli_defer()`, `node_proto_cli_answer()`); the answer follows what the
command printed first. The gateway asks again every 250 ms for up to 15 s (`mesh/service.py`).
Paging never sends an empty chunk with more to come, so the two cannot be confused. One at a
time: a new `cmd` drops an answer still to come. The reply is capped at 2048 bytes
(`NODE_PROTO_CLI_RESPONSE_MAX`).

### 5.8 Application supervisor

Core C in AppMain (`firmware/node/supervisor.c`) and the VM task's loop (`mp/vm.c`); it owns the
application's lifecycle. What an application sees of it is `AppGuide.md`.

1. **Start.** Each VM start runs the frozen `_boot.py`: it mounts the file system (formatting it
   first when it must, 6.1), the application's image at `/apps/app` and its rollback copy at
   `/apps/prev` (6.1), writes a bundle waiting to be installed into the image
   (`FirmwareUpdate.md` §4.3), returns to the copy when a trial ended without `ready()`, checks
   the image's `bundle.json` against this core and its files' CRC-32s (`FirmwareUpdate.md`
   §4.5; one that fails goes back to the copy, or to no application), sets
   `sys.path` to `/apps/dev` (if present), `/apps/app`, its `lib/`, `/lib` and the frozen modules,
   and changes into `/apps/app`. Then `boot.py`, then `main.py`. No image and no `/apps/dev`:
   the VM starts with no application and the REPL is available. `/apps/dev`, put there by hand for
   development, is found first and runs as the application when no bundle is installed; `app`
   says when it is present, and `app.dev` tells the gateway, so a node left so in the field shows.
   A secure build (`NODESCALE_SECURE_BUILD`) runs only what a signed bundle installed: it never
   runs `/apps/dev`, and its `sys.path` is the directory, its `lib/` and the frozen modules, with
   no `/lib` and no current folder (`mp/modules/_paths.py`, the build's `_profile.py`).
   The `networks` of the application's `app.json` (`/apps/dev`'s when present, else the bundle's
   own copy) are checked against the node's (`net_core_name()`): a node on a mesh it does not name
   runs it anyway, logs it and reports `app.wrongNet`; one on no network is not checked.
2. **Trial after an install.** A newly installed application must call `nodescale.sys.ready()`
   within its bundle's `trial` seconds (60 by default, `BUNDLE_TRIAL_DEFAULT_S`), and then run
   that long again with no failure, the quiet window (`trial_plan.h`, `bundle_mgr.c`'s tick). A
   failure is `main.py` crashing, ending, being stopped or hanging, or, in the window, a heap-low
   restart, which the supervisor reports to the trial rather than restarting the VM itself. The
   guard acts only after `HEAP_LOW_S` (60 s) of a low heap, longer than the window from the
   collection that starts its count, so a pass waits while the guard counts: its restart fails
   the trial, and a collection showing the heap recovered lets it pass.
   `ready()` itself renames nothing: it records the time. The trial's flags and its `nodescale.nv`
   staging are set up in the VM task as the install reports, before `main.py` can call it. Once
   the window has passed, the tick asks the VM's event hook to rename `/apps/next` to
   `/apps/active` (`modnodescale_bundle_passed()`), and only on its answer is the bundle installed.
   Just before the rename the hook marks the trial's record passed
   (`bundle_mgr_trial_renaming()`): a reset after that, of any cause, ends the trial passed at
   the next start (`trial_at_boot()`), the VM completing it as it starts the image
   (`trial_gate()`). The pass and a failure each claim the trial atomically before they end it
   (`trial_claim()`), so the VM never renames a pass the core has failed. The hook renames
   nothing once the trial has ended or when the image on
   trial is not what runs (it failed its check and the copy came back, which fails the trial
   with `damaged`, no restart). Failure, or a reset that is not a power loss: the next start writes the rollback copy back as
   the image and runs it, or runs no application when there is no copy
   (`FirmwareUpdate.md` §4.3). A power loss is the supply's: the trial's NV record
   (`NV_KEY_APP_TRIAL`, written as the trial starts and deleted at its end) is found at boot with
   a power-on or brownout reset cause and nothing else latched, and the trial starts again from
   the beginning, the new application kept, three times at most for one trial
   (`TRIAL_POWER_RESTARTS`, counted in the record and logged). The fourth fails it with
   `trial_reset`: an application whose start-up draw browns the board out is the one to roll
   back. The failed bundle's safe hold goes with it, but for one case,
   chosen on purpose: a node with no `/apps/hold` yet keeps it and settles it, though it never had
   its trial. The hold runs only when no application can, and only if it passes its check against
   this core; one that may be wrong beats none, which would leave the outputs as the failed
   application left them (`AppPartitions.md` 10.8, `back()` in `_install.py`).
3. **Heartbeat.** The VM's event hook bumps a counter whenever the VM waits or polls. If it stops
   for 30 s, the supervisor raises `KeyboardInterrupt` in the VM
   (`mp_sched_keyboard_interrupt()`), whenever Python executes: `main.py`, a REPL statement, or
   a scheduled callback (`on_written`, `on_beacon`, a `Pin` or `nodescale.cli` handler, `py`), even
   with `main.py` stopped. A callback runs with the scheduler locked, and stock MicroPython
   without threads never raises a pending exception there; `MICROPY_VM_HOOK_LOOP`
   (`mp/mpconfigport.h`) checks for one while the lock is held, so the interrupt ends the
   callback and is reported as its exception.
   If that does not recover it in 5 s (stuck inside a native), the supervisor reboots the chip
   (`VM stuck`). That reboot and a processor fault (item 6) are
   the only application faults that cost a mesh drop.
4. **Exceptions and endings.** One in a callback (`on_written`, `on_beacon`, a `Pin` handler) is
   caught by the dispatcher, logged and counted; the application keeps running. One that ends
   `main.py` is `crashed`, a `main.py` that returns is `exited`, and one the heartbeat
   interrupted is `hung` (`vm_interrupt_hung()`); each is a failure, and the
   supervisor's once-a-second watch soft-restarts the application after it: at once the first
   time, then 5 s doubling to 300 s, for ever, the count reset by 600 s of running
   (`RESTART_*` in `supervisor.c`). It leaves alone an ending someone else restarts (a restart
   already pending, an install, a trial, whose rollback decides, `FirmwareUpdate.md` §4.3),
   and waits while the REPL owns the console. `SystemExit` out of `main.py` (`sys.exit()`,
   `machine.soft_reset()`) soft-restarts it at once, as MicroPython's ports do, and is not a
   failure. `app stop`, `repl` and Ctrl-C interrupt `main.py` on purpose (`stopped`), which is never
   restarted. The core's interrupts are MicroPython's one preallocated `KeyboardInterrupt`
   (`mp_kbd_exception`), so `run_main()` tells them by identity from anything the application
   raises, and an interrupt the application caught and swallowed colours no later ending; after `app stop` a failed application waits
   too, until it runs again. `vm.c` runs `main.py` itself, as `pyexec_file()` would, so it keeps
   what ended it: each failure is counted (`vm_status_t.failures`) with a line for it (the
   innermost frame's `file:line`, then the exception, `hung` or `main.py returned`), and the
   supervisor adds every one, a trial's included, to `NV_KEY_APP_CRASHES` as `app.crashCnt` and
   `app.exc`, logs it and shows it in `app`. **Heap low** is a failure too: a collection
   (`gc_collect()` in `vm.c` records what each leaves) under `HEAP_LOW_FREE` (8 KB) free or with
   no free block of `HEAP_LOW_BLOCK` (1 KB; both in `heap_guard.h`), and nothing since showing
   more (a collection, or the
   once-a-second sample, which counts garbage as used), for `HEAP_LOW_S` (60 s, or the backoff the
   next failure in a row would wait, when longer) soft-restarts a running application, which
   sweeps the heap: the backstop for a leak or fragmentation (11). It is counted, one more in a
   row, with `heap low: <free>, largest block <bytes>` in `app.exc`. The block floor is four times the largest request a running application may make (256 B,
   `AppGuide.md` 9.1): MicroPython's collector does not compact, so a floor far above the real
   requests would restart a healthy application with plenty of heap free. Below it, an allocation that
   finds no block raises `MemoryError`, a failure like any other. The gateway raises an
   `app_failure` alarm when `crashCnt` rises (`app_failure_alarm_handler.py`): an event, active and returned to normal at
   once, for the operator to acknowledge; `app` has no alarm bits, so the acknowledgement writes
   nothing to the node.
5. **Soft restart** (`app restart`, Ctrl-D, an install, `fs format`): the VM aborts whatever runs,
   runs the handler the application gave `sys.atexit()` (`run_atexit()` in `vm.c`), aborted by a
   one-shot timer after `ATEXIT_LIMIT_MS` (2 s), so it can put an output in a safe state or close a
   file; then `modnodescale_deinit()` releases what the application asked of the core (`on_written`
   subscriptions and a `dm.batch()` hold, BLE scanning and advertising, CLI commands, the LED
   indication), `machine_port_deinit_all()` resets every `machine` controller and returns its
   pins to disabled, the heap is swept and the VM re-initialised, and the start (item 1) runs
   again. Feature sets and their values are kept (5.3).
6. **A processor fault** (`firmware/node/fault.c`): a HardFault, MemManage, BusFault or
   UsageFault from any task, the VM's native code included. Each vector (MemManage, BusFault and
   UsageFault enabled as their own, so a bad access is not a forced HardFault) records `CFSR`,
   `HFSR`, `MMFAR`, `BFAR`, the stacked PC, LR and xPSR, the running task's name from the
   kernel's current TCB (`ISR` from an interrupt), and whether its stack pointer had left its own
   stack (an overflow, whose frame is then not read), in a `.noinit` record, and resets at once:
   about a second, USB re-enumeration included, where the startup file's default would park the
   chip for WDOG0's 65 s. The next boot decodes it into one line, `BusFault PRECISERR@0xf0000000
   in VM at 0x20025c88`, logged with the raw registers, named as the reset's reason (`SYSREQ
   (fault: ...)`, so in `nodescale.sys.reset_cause()`) and kept in NV (`NV_KEY_FAULTS`) as
   `app.faultCnt` and `app.fault` for the gateway. A PC in RAM is native code from a `.mpy`.
   `fault` at the console shows the last.

**Actuator safety:** an output that matters is a safe output (5.12): the core holds its safe
state at boot, at a soft restart (item 5, after `atexit`), when the heartbeat interrupt fires
(item 3), before every reset it makes on purpose and at a processor fault (item 6), and
energises it only for a lease the application renews. Python never drives such an output
through `machine`, which refuses its pin. The temperature/humidity application has none.

### 5.9 Python beside the application (`py`)

`py <statement>` runs one Python statement in the running VM and replies with what it printed,
on USB and over the mesh's `cmd` alike, so the gateway's terminal page is a line-at-a-time
remote REPL. The application keeps running: nothing is stopped and nothing is gated. It is a
tool for deep diagnosis and for patching what was not foreseen, and it can do anything the
application can; anyone with the console can do as much harm with `fs format`.

- **The path** is a Python CLI command's (5.7): the CLI takes the statement verbatim (its split
  would lose the spacing), posts it to the VM's queue as `VM_SLOT_EXEC`, and defers the reply;
  the VM's event hook schedules `exec_run()` (`mp/modnodescale.c`), which runs it the next time the
  application waits. A statement and the application never run at once: the application's
  coroutine is suspended under the scheduler until the statement ends.
- **Compiled as the REPL compiles a line** (`MP_PARSE_SINGLE_INPUT`): an expression prints its
  repr, and `;` and a one-line compound statement work (`for i in range(3): print(i)`). A line is
  at most 527 characters. A block takes `exec("...\n...")`.
- **In `__main__`'s namespace** whatever module the scheduler interrupted, so a name it binds is
  there for the next statement until a soft restart. An application installed from a bundle runs
  as `app_main` (its `main.py` is `import app_main`, `FirmwareUpdate.md` §4), so its globals
  are `import app_main as a; a.sensor`; one in `/apps/dev` as source runs in `__main__` itself.
- **The reply** is what it printed, an exception's traceback included, captured from the VM's
  stdout (`mp_hal_stdout_capture()` in `mp/mphalport.c`) with carriage returns dropped and the
  last newline trimmed, up to 1279 bytes (`CLI_REPLY_MAX`). It has the same 10 s as any Python
  command: a statement still running then is reported `(no answer)` and runs on.
- **It is a callback like any other**, so the application's other callbacks wait for it, and
  the heartbeat interrupts one that never yields (5.8 item 3), with or without `main.py`
  running: `while True: pass` ends with `KeyboardInterrupt` after 30 s and the application
  carries on. A statement that waits (`time.sleep(60)`) keeps the heartbeat moving and holds the
  application for as long as it waits.
- **A soft restart** aborts a statement mid-run; the VM task gives stdout back
  (`mp_hal_stdout_capture(NULL, 0)`) before `atexit` runs, and the reply is never sent.
- **The audit**: the gateway records every `cmd` with who sent it and from where
  (`waypoint_routes_cmd.py`), a `py` line included.

### 5.10 Python API (natives)

The reference is [`html/api/`](../python/docs/html/api/index.html), generated from the stubs in
[`firmware/python/stubs/`](../python/stubs/); this section is its shape and the rules the core
enforces behind it.

The core gives an application one package, `nodescale` (`firmware/node/mp/modnodescale*.c`): `nodescale.sys` (the
trial's `ready()`, uptime, the gateway's clock, reset cause, versions, the unique ID, logging),
`nodescale.led`, `nodescale.cli` (5.7), `nodescale.dm` (5.3 to 5.5), `nodescale.ble` (7.3), `nodescale.nv`
(6.4), `nodescale.net` (5.6, read-only), `nodescale.safe` (5.12), with
`nodescale.API_VERSION`, an integer that increases when the API changes (20 in this
core, `NODESCALE_API_VERSION` in `mp/modnodescale.h`); a bundle's header names the
minimum it needs (`FirmwareUpdate.md` §4.2). Beside it,
`machine` on the mikroBUS socket's twelve pins, named by the frozen `board` module, and the standard
modules 8.3 lists. No `_thread`, no `network` or `socket` (the core owns networking), no
`os.dupterm` on the USB port.

Rules the core enforces:

- **Data model.** `dm.register()` takes a set the core need not know, identified by its schema
  blob, unless its key is a compiled set's or its name another present set's (5.3); at most 8
  registered sets in the 8 KB pool; only `pwr` can be taken over.
  `dm.set()` writes only a set the application owns: `RO` properties, and an `RW` command to
  reset it once acted on; `RW_NV` is the gateway's alone. `on_written` callbacks must be idempotent (5.5).
  `dm.validate()` puts up to 4 groups of `RW_NV` scalars behind the application's approval,
  each applied whole or refused (5.5).
- **Callbacks** never run in interrupt context: a gateway write, a BLE window or a `Pin`
  interrupt wakes the VM, whose event hook schedules the callback (5.2, 8.4 rule 3). To wake an
  asyncio task from one, set an `asyncio.ThreadSafeFlag`: an `asyncio.Event` set there takes
  effect only when asyncio's current wait times out.
- **NV:** `nodescale.nv` keys 0 to 255, 1 to 254 bytes each, the installed pack's alone: a trial of
  another pack's application reads and writes its own, kept apart until it passes (6.4). A
  `put()` of the value a key holds writes nothing.
- **CLI:** eight commands, a name of at most 15 characters, a reply within 10 s (5.7).
- **BLE:** the calls wait in the VM task (2 s at most) for the coprocessor's answer and raise `OSError`
  when none comes (7.3).
- **Everything an application constructs or asks for is released at a VM restart** (5.8 item 5);
  feature sets and their values are not.
- **Native code** comes only in `.mpy` files made on the host (a bundle's, or one copied to
  `/apps/dev`): the VM has no native emitter and no inline assembler, and `@asm_thumb` is refused
  (8.2). A secure build loads none: native loading is compiled out, and the core refuses a bundle
  whose `mpy` declares native code ("native code, which a secure build does not load").

The `machine` classes, as the core implements them (`firmware/node/mp/machine_*.c`):

| Class | On | Notes |
|---|---|---|
| `Pin` | any of the twelve, by name (`board.MB1_INT` is `"PC06"`); every other pin raises `ValueError` | `irq()` is soft only (no `hard=True`). Four interrupts at most among PB00 to PB03, PC00 and PC01, and four among PC05 to PC10 (the GPIO's interrupt groups) |
| `I2C(0)` | I2C0, SCL PC09, SDA PC10 (Qwiic and mikroBUS) | transfers in the VM task with a 100 ms timeout; fast mode tops out at 392 kHz on this part. The controller ends every transaction with a STOP, so a write without one is honoured only when a read follows in the same call (`readfrom_mem()`). A transfer that finds SCL or SDA held low before it starts fails with `EIO` (the controller would read a held SDA as ACKs and zeros). After that, a timeout or a bus error, and once at construction, the bus clears itself (nine SCL clocks with the route off, a STOP, the controller reset) so a device left holding SDA lets go; the error still reaches the caller, and a driver re-initialises its device when `stats()["clears"]` moves. `recover()` clears on demand |
| `SoftI2C` | any two pins | open drain with the pin's own weak pull-up. Not on SCL/SDA once `I2C(0)` has them |
| `SPI(0)` | EUSART3: SCK PB02, MOSI PB01, MISO PB00 | controller, 8 bits; chip select is a `Pin` (`board.MB1_CS`); from about 153 kHz (an 8-bit divider of 39 MHz) up |
| `UART(0)` | EUSART2: TX PC08, RX PC07 | 7 or 8 bits, no flow control; a 1 KB receive ring filled from its interrupt, which wakes the VM, so `select` and `asyncio` streams wait on it; overflow is counted and dropped. A 256-byte transmit ring emptied by its interrupt, so a write leaves the wire without a gap. RS-485: `de=Pin` raises the driver enable before a write's first byte and drops it from the transmit-complete interrupt, microseconds after the last stop bit; what arrives while it is up (the echo) is discarded |
| `ADC` | any of the twelve; the socket's analog pin is `board.MB1_AN` | IADC0, 12 bits against the main SoC's AVDD (3.6 V on the reference board), which the IADC measures at start against its bandgap, with VDDIO (the pins' 3.3 V). A source above about 1 kΩ reads low (the sampling capacitor loads it) |
| `PWM` | any of the twelve; the socket's PWM pin is `board.MB1_PWM` | TIMER1, three channels sharing one frequency, 1 Hz to a few MHz; changes are buffered to the next period |
| `Counter(0)` | any of the twelve | PCNT0, fed from the pin's GPIO interrupt line (taken with no edge enabled, so `Pin.irq()` cannot also have it) through a PRS channel; oversampled on the 32,768 Hz LFXO, so exact up to 16 kHz for a square wave and undercounting above, with an optional filter of 153 µs to 7.9 ms; 16 bits in hardware, extended to 64 by its overflow interrupt |
| `time_pulse_us` | any of the twelve | on the 1 MHz timer (8.4 rule 4) |
| `_onewire` | any pin, set `OPEN_DRAIN, PULL_UP` | the C half of micropython-lib's `onewire.py` and `ds18x20.py`, which an application carries in its bundle. Its bit slots mask interrupts for up to 70 µs |

`machine` has no `mem*`, `reset`, `bootloader` or sleep functions: the core owns the chip.

### 5.11 Memory budget

The main SoC has 512 KB of RAM. The SDK's linker script gives the general-purpose heap
(`sl_malloc`, which the RTOS's task stacks and the Wi-SUN stack draw on) every byte between the end of static RAM and the
top of RAM, so static RAM and heap trade one for one.

| Item | Budget |
|---|---|
| **MicroPython GC heap** | **96 KB**, a static array (`MICROPY_GC_HEAP_SIZE`) |
| VM task stack | 16 KB, a static array |
| AppMain stack | 8 KB |
| Data-model pool (application sets) | 8 KB |
| Static RAM, all of the above included | 211,372 bytes in the release build |
| SDK heap, what static RAM leaves | 312,912 bytes; the Wi-SUN stack initializes at every boot, and joined with one neighbour about 60 KB of it is in use at peak |

The GC heap is a **static array**, not an `sl_malloc` at VM start: the linker then enforces the
budget, and `mem` keeps reporting the SDK heap alone. It stays at 96 KB rather than growing into
the spare: a larger heap lets long-lived objects spread before the first collection and strands
them mid-heap, so a large contiguous allocation that fits in the smaller heap can fail in the
larger one (8.4). Grow it only on evidence from a soak.

### 5.12 Safe outputs and the core's timing

The core gives any application C timing and a C safe state: `firmware/node/safe_out.c` with
`mp/modnodescale_safe.c` (`nodescale.safe`). The
application's view is `AppGuide.md` 1.9; the API is the stubs'.

**The tick.** TIMER2 at 1 kHz, run only while something needs it (an energised output, a frame
waiting, a keepalive kicking), its interrupt at the interrupt manager's default priority, below
the radio's. It ends leases and pulses, steps ramps every 10 ms (`SAFE_RAMP_STEP_MS`), sends
waiting frames and kicks keepalives. Times are the 1 MHz TIMER0's (`ticks_us`, 8.4 rule 4). Task
code changes the shared state inside `CORE_ATOMIC` sections, which mask the tick and the
kernel's switches but leave the radio's interrupts running. Safe PWM is TIMER3 (three channels,
one frequency); `machine.PWM` keeps TIMER1.

**A safe output** (`safe_out_declare()`) is an application pin, a safe level, an optional PWM
frequency, and up to two frames of up to 8 bytes, SPI (a chip select, a clock, a mode) or I2C (an
address), that complete the safe state behind an expander. Four at most, three of them PWM. The
declarations and the settle time are one NV record (`NV_KEY_SAFE_OUT`), written only when they
change. The safe state is applied:

| When | By | What |
|---|---|---|
| Boot | `safe_out_boot()`, first in `app_init()`, before any task | the pins, and the frames from the tick, retried like any (a device still in its own power-on reset refuses the first) |
| A soft restart | `vm.c`, after `atexit`'s handler, before `machine` is released | pins, frames through the tick; keepalives stopped |
| The heartbeat interrupt | `supervisor.c`, as it raises `KeyboardInterrupt` | the same |
| A lease that runs out, a pulse's end, a ramp's arrival at 0 | the tick | the same, a lease counted and logged |
| A reset made on purpose | `reset_prepare()` (`runtime/reset.c`, weak; strong in `safe_out.c`), from `reset_reboot()` and before the bootloader's install of an OTA commit | the same, then up to 200 ms for the frames to go, then `settle_ms` (at most 5 s); from the first moment, a latch (`s_parked`) refuses every energising call and keepalive renewal, since the VM is still running and a healthy control loop would otherwise drive again within one loop |
| A processor fault | `fault.c`, before its reset | the pins alone, by register |

The reset paths call one hook, and the application declares what a safe state means. A declared pin is the core's: every
`machine` class refuses it (`pin_find()` in `mp/machine_pin.c`), a `Pin` made before the
declaration refuses to write it, a bus whose fixed pins include it refuses to start
(`machine_pin_check_bus()`), and `machine_pin_deinit_all()` leaves it driven. The reverse holds
too: a pin a live `machine` object drives cannot be declared
(`machine_port_pin_user()`), nor a pin of the bus its own frames use, nor a chip select that is
another output's pin. Forgetting an output (`forget()`, `safe clear`) sends its frames first.
Safe PWM sets up all three of TIMER3's channels when the timer starts, uninverted (a safe-high
output's duty is inverted instead), since `TIMER_InitCC` stops the counter and would glitch an
energised sibling. Between reset and `app_init()` the pin is the chip's, disabled: a board whose
output would float energised needs a pull (or an expander that keeps the load disabled across a
reset).

**A lease** is a deadline, not a heartbeat: `drive(value, lease_ms)` energises until then, and
each call moves it. A VM that stalls, loops in a callback or never returns from a native stops
the output within the lease, where the supervisor's heartbeat takes 30 s (5.8 item 3).
`pulse(ms)` and `ramp(to, over_ms, lease_ms)` are timed by the tick, so a pulse's length
is right to a millisecond however busy the VM is.
Energising cancels a safe-state frame still waiting, since the application is driving again and
has set the expander up for it.

**The buses are shared** with `machine.SPI` and `machine.I2C`. A transfer from the VM sets
`s_vm_busy` before it touches the controller, and the core's frame waits for it to clear and for
every chip select it knows of to be high: its frames' own, its keepalives', and the
application's others (`safe.chip_selects()`). So a core frame never clocks into a device the
application has selected, and never needs a lock the VM could hold for ever. A safe-state frame
that has waited 10 ms (`SAFE_FORCE_MS`) for a chip select drives it high, ending the
application's transaction, and goes; a VM transfer is never cut, since it is bounded. An SPI
frame is sent in its own mode and the application's configuration is put back at once, while
every chip select is still high: set again inside the application's own select, a different
clock polarity would be an edge on the selected device. An I2C frame is one write, bounded at
3 ms, retried at the next tick and given up after three refusals (counted, logged).

**A keepalive** (two at most) toggles a pin, or sends one or two SPI frames alternately (a
watchdog bit in a device's register, the frame also carrying the device's other settings,
`ka.frames()` to change them),
every `period_ms` from 2 ms, keeping the reply. It kicks only while the application renews it
within `lease_ms`, so the external watchdog still does its job when the application is gone. A
kick that finds the bus busy goes at the next tick (`late`); a whole period without one is
`missed`. The kick is the tick's, so a busy AppMain never delays it.

**RS-485 and counting** are `machine`'s (5.10): `UART(0, de=)` and `Counter`.

## 6. Flash, OTA and persistence

### 6.1 The main SoC's flash map (1920 KB)

The order is bootloader, core, LittleFS, slot, NV store (**layout 2**,
`wp2_fg25_app/flash_layout.h`):

| Region | Address | Size | Notes |
|---|---|---|---|
| Bootloader | `0x08000000` | 24 KB | |
| Core application | `0x08006000` | 872 KB | `memory_flash_size` in the `.slcp` and the autogen linker file; the build fails if the image exceeds it. The NV store is not in it: `NVM3_BASE` (the hand `CMakeLists.txt`) moves it out, so the linker reserves nothing at the region's end |
| LittleFS | `0x080E0000` | 344 KB | blocks numbered down from the slot (below); 43 blocks of 8 KB; `/data`, `/apps/dev`, the markers `/apps/active` and `/apps/next`, and the files other than code of the application and its rollback copy (`/apps/app.files`, `/apps/prev.files`) |
| Image storage slot | `0x08136000` | 640 KB | 80 pages of 8 KB. At its top, the application's image and its rollback copy, as ROMFS images the VM mounts at `/apps/app` and `/apps/prev` and imports from in place (below, 6.3). From its start up, one download at a time: either chip's image, or an application bundle; compressed image files; the build fails if either chip's image file exceeds the slot |
| NV store | `0x081D6000` | 40 KB | to the top of flash (`0x081E0000`) |

**The core's size** (core 1.4, `./build.sh firmware wp2_fg25_app`): release
777,352 bytes, about 105 KB under the region's end, its compressed image file 509 KB (131 KB under the slot);
debug 866,624 bytes, 26 KB under (after 0.7.1). A debug image is the first to stop fitting, so it
gives up what it can spare: it compiles its sources at `-Os`, as a release does (MicroPython's
`vm.c` at `-O3` in both, its `gc.c` in a release only), and leaves out MicroPython's own `assert`s
(`NDEBUG`, 24 KB). It keeps its symbols and the `assert`s of the core, the port and the SDK, and does
without LTO. To step through a file, drop it locally from the `-Os` lists in
`firmware/cmake/nodescale_core.cmake` or the project's `CMakeLists.txt`; to chase a fault inside the
interpreter, drop the line there that sets `NDEBUG`.

**Why this order.** Only a bootloader update moves the slot, and nothing moves the NV store at the top,
so the network, the feature mask, the goals and the application's NV values survive every
layout change. The application lives in the slot, so a core update never moves it. The edge
that moves is the one between the core and LittleFS, and a core update controls it.

**LittleFS's blocks count down from the slot** (`fs_layout.h`): block 0 and the superblock sit
just below the slot, and the last block faces the core. LittleFS grows only at its far end, so a
core that leaves room hands it over in place. The NV store keeps a record of the region the file system
was made for (`NV_KEY_FS_LAYOUT`), which the core reads at start, before the VM:

- *The region grew* (a smaller core): the core mounts the file system at its old size from C and
  calls `lfs2_fs_grow` (LittleFS 2.11), keeping `/apps` and `/data`. A grow that fails on a flash
  fault leaves the file system at its old size, tried again at the next start.
- *The region shrank* (a core that grew into it), or *its top moved* (the slot's base): the file system no longer fits, and `_boot.py` formats it
  before mounting (`_flashbdev.format_reason()`), so the node comes
  up with no application, reports the loss and fetches `app.set` again (`FirmwareUpdate.md`
  §4.5). The record is written before the format: a reset in between leaves a superblock whose block
  count is not the region's, which does not mount and is formatted all the same.
- *No record* (a fresh node): the region is recorded as it is.

`app` and `fs` print the outcome (`fs: 344 KB at 0x080e0000; grew from 336 KB; formatted 0
times`), and the log names it.

**The application's image in the slot** (`app_area.h`) holds the installed bundle's code as a
ROMFS image (MicroPython's read-only, memory-mapped file system, `extmod/vfs_rom.c`) at the
slot's top, sized to each install in whole pages. Below it can sit the rollback copy: a copy of
the image that ran before the last install. Where the two lie is one small record in the NV
store (`NV_KEY_APP_AREA`: the image's pages, the copy's pages and how far below the top the copy ends,
counted in pages from the top); only what it names is mounted. `_boot.py` mounts the image at
`/apps/app` and the copy at `/apps/prev`, inside LittleFS's tree. A module imported from the
image leaves its bytecode, its qstr text and its str and bytes constants in flash: only the
structures that point at them take heap. For a large application (27 modules, 69 KB of `.mpy`)
that is about 35 KB of heap at import instead of about 94 KB from LittleFS. The core writes the image
through `vfs.rom_ioctl` (`mp/flashbdev.c`; segment 0 the image, segment 1 the copy, read only),
whole pages erased and then words programmed, and never while the application runs from it.

Downloads (a core image, a coprocessor image, a bundle) are written from the slot's start up, and
`slot_plan.h` is the rule for who may write which pages:

- A download that fits below the image and the copy runs beside the application.
- One that needs the copy's pages drops the copy at its start.
- Only a core image may take the application's pages. It is written up to two pages before
  the image; then the application is given up (the record drops it, `app.err` reports
  `APP_ERR_SLOT_TAKEN`), the VM restarts without it, and only then are those pages written. The
  application comes back by `app.set` once the core is installed. Any other download that needs
  them is refused.
- While an install or a rollback writes the area, a download that needs any page it spans (the
  image's, the copy's, and the new image's) is refused.
- During a bundle's trial, one that would drop the copy or take the image is refused: the trial
  may return to the copy.
- Once an application is given up, no other download starts until the VM has started again
  without it.
- No download at all while a core image is armed or committing (`FirmwareUpdate.md`
  §2): the bootloader installs from it, and installs from it again after a power cut mid-install
  when its boot check rejects the half-written application.

A release core image file is 65 pages and a debug one 69, so a release core fits beside an
application image of up to 15 pages (a large application's 100 KB image is 13), and a debug core
beside one of up to 11, or takes its place. A coprocessor image file (about 21 pages) always fits. `app` prints the area (`app area: image N, copy M of
the slot's 80 pages`). `AppPartitions.md` has the design (section 10).

**An image for another layout is refused.** The core's product ID (`SL_APPLICATION_PRODUCT_ID`,
`FirmwareUpdate.md` §2.1) ends with the layout's number (On the reference implementation). The
slot's check compares an image file's product ID with the running image's, so neither layout's core arms the
other's image over the air: it fails its check as "built for another board". A change that moves the
slot or the NV store takes a new number. Moving the core's end does not: that is the case the record
handles.

**Layout 1** (core, NV store, slot, LittleFS to the top) cannot take a layout 2 image over the
air: its bootloader's slot and its NV store are elsewhere, so a board moves to layout 2 over
SWD. The NV store holds no absolute addresses, so copying its 40 KB from `0x080DE000` to
`0x081D6000` across the reflash keeps the node's NV.

LittleFS uses the 8 KB erase page as its block. A file over about 1 KB (an eighth of a block, the
most LittleFS inlines in its metadata) takes whole blocks of its own, so the file system holds a
few dozen such files, not hundreds. An application's code is not among them: its `.mpy` files
are in its image in the slot (above), and LittleFS holds only its other files, `/data` and
`/apps/dev`. If those stop fitting, the remedy is fewer, larger files, not a smaller block (the
flash cannot erase less).
If the core outgrows 864 KB, LittleFS gives way, and the node formats its file system and takes
its application again.

**Why images do not go in LittleFS.** The vendor bootloader installs a core image from a raw,
contiguous storage slot through its own storage driver; it cannot read a file system. Doing so would
mean a custom bootloader, and the bootloader is the one image whose failure needs SWD to recover.
The coprocessor's image is different: the core pushes it to the coprocessor's serial bootloader itself
(`FirmwareUpdate.md` §3), so it could be staged as a file; it stays in the slot since updates
never overlap. A bootloader that installs from LittleFS is a research question, not a plan.

### 6.2 The main SoC's and the coprocessor's images

In [`FirmwareUpdate.md`](FirmwareUpdate.md): the main SoC's image §2, the coprocessor's §3,
the slot between them §5.

### 6.3 Application bundles and application directories

In [`FirmwareUpdate.md`](FirmwareUpdate.md) §4, its parts under the same names:
"From the gateway" §4.4, "Faults and core updates" §4.5, "By multicast" §4.6.

### 6.4 NV

- The core uses the **extended NV layout** (`--nv-layout extended` in `feature_encoder.py`):
  feature keys up to `0xEF` persist at `NV_KEY(f, p)`; user records start at `0xF000`.
- The core's own records in the user region (`firmware/node/nv_keys.h`, beside the feature mask):
  the network kind, the Wi-SUN and Thread names and the Thread dataset, the 2.4 GHz antenna, the
  slot's staged-image record, both chips' versions last seen running, the file system's
  region, where the application's image and rollback copy lie in the slot, the latched
  application failure, the format count, the processor faults and the pack that owns the
  application sets' records.
- `RW_NV` properties of an application set are restored when the set registers and committed by
  the core. They belong to one pack (`NV_KEY_APP_PACK`), since a key may mean another set in
  another pack: an application of another pack on trial neither reads nor writes them, and once
  it is installed `nv_purge_app_sets()` deletes the old pack's and the new values are committed
  (`FirmwareUpdate.md` §4.3).
- Keys `0xF800` to `0xF8FF` (`NV_KEY_APP_MIN`, `NV_KEY_APP_COUNT`) are the application's own,
  `nodescale.nv`'s keys 0 to 255 (`mp/modnodescale_nv.c`), each up to 254 bytes
  (`NVM3_DEFAULT_MAX_OBJECT_SIZE`). The NV store survives core updates, file system formats and bundle
  installs alike, so they hold what must outlive all three: a calibration, a counter. Large or
  file-shaped data goes in LittleFS. They belong to the same pack as the application sets'
  records: while another pack's application is on trial (`nv_app_sets_kept()` false) it reads
  and writes the same keys in `NV_KEY_APP_STAGE_MIN`'s range, `0xF900` to `0xF9FF`, emptied at
  its trial's first start and kept when a power loss starts the trial again (`nv_stage.c`).
  `NV_KEY_APP_STAGE` names the pack whose records the range holds, from the trial's start, and is
  marked passed just before the rename (made then if its write at the start was refused); the
  trial of the records' own pack stages nothing and marks nothing. For another pack's trial, a
  first mark the NV store refuses means no rename: the trial fails and rolls back, and the old
  application keeps its records. With no rollback copy (a node's first bundle, or an install over
  an application that was not a clean `/apps/active`; a copy given up for room is replaced by the
  application that ran), where a failure would leave no application, the trial renames unmarked
  instead, with an `ERROR`. The adopt that moves it in marks it renamed, whatever came
  before, before it deletes the old pack's records. A store too full for that mark gets the room
  of the old pack's records, dead once the pass is known, and the mark again, so the mark is in
  NV before any reset; refused even then, the pass waits in that boot, until anything clears the
  staging (an install, the owner started installed), and a refused move leaves it marked renamed
  and waiting. A trial that fails after its first mark unmarks it, never a mark of renamed,
  which took effect whatever the trial's record says; the move, a
  clear and a give-up delete it. A pass a reset cut short and the VM never reported keeps the
  first mark only, since the reset may have come after the rename or before it: the next
  application to start installed settles it (the pass's pack, renamed, moves the records in;
  the old pack, rolled back, drops them), and an install before that drops them and keeps the
  old pack's (an `ERROR` log). Whether a start is installed is the answer `_boot.py`'s
  `trial()` first gave in it (`bundle_mgr_start_trial()`), so a VM that ran `/apps/next` on
  trial and reached `running()` after the pass was lost moves nothing in. Which pack is the trial's,
  or the pass's it left, has one answer, read from NV by every reader (the mark, the pass, a
  failed trial's unmark, the install guard and `nodescale.nv`'s view, `bundle_mgr.c`'s
  `trial_pack()`): the trial's record, which holds the pack from the trial's start; else a
  committed move's; else the stage record's; else the records' owner. A trial of the records'
  own pack drops what a failed trial of another left, so no stale stage record answers for it. A trial of the records' own pack stages nothing: it reads and
  writes the records as they are. An adopt moves in only staged records its own pack's stage
  record names; another pack's are dropped. The
  pack is adopted in the VM task once the trial passes (`/apps/next` renamed): the old pack's
  records are deleted, then `NV_KEY_APP_MOVE` is written with the pack's name, which commits the
  move, and the staged records are moved in and the pack named. A boot that finds the move
  record finishes it before anything reads a record; a reset before it leaves the trial's
  records staged and the next start of the application adopts again. The trial keeps the move's
  room: a staged `put()` that would leave the NV store less than the pass's own writes need
  (`NV_STAGE_RESERVE`, 1080 bytes: the move record, the pack's name, the stage record marked passed and then renamed, the trial
  record, one record moved beside its staged copy, and 512 bytes for the core's writes
  meanwhile) gets `EIO`, as a full store does, so a trial cannot fill the store past the point
  where its pass commits (`core/tests/test_nv_reserve.c` proves it against the SDK's NV store, on a
  RAM flash with the image's configuration; the same trials with no reserve do not all commit).
  A staged `put()` is weighed against the room the NV store has once it repacks, not the room unused
  that moment: the NV store frees an update's old copy, or a deleted record, only when a repack erases its
  page, so weighed on its unused room alone a store full to the reserve would refuse a rewrite
  that grew nothing, and a record written back just after its delete, until a repack came round
  (keys lost to delete and write-back, and nearly every rewrite refused). `room_for()` counts the live records instead, each its data in words and a
  large header, against the valid pages' room (a page the NV store marked bad holds nothing) less the two
  pages the NV store keeps for its repack and each page's waste: a write that leaves the reserve goes, and the NV store repacks as its own write needs, as
  at any store near full; one that would grow the records past the reserve gets `EIO` at once,
  with no repack, since none could make room. One reckoning serves every write, so a record
  deleted and written back, or rewritten no larger, is taken whenever the records were before
  it, unless others grew meanwhile. Unused room past what the count could reach settles it
  without counting. A day of a 16-byte rewrite every 10 s at a store full to the reserve takes
  every rewrite and erases what the NV store alone erases for the same writes (`test_nv_reserve.c`). The image build stops on an NV store other than the one this was checked against
  (`firmware/node/nvm3_check.cmake`: the SDK's name and the hashes of `nvm3_generic.h` and
  `nvm3.c`, since `room_for()` reads the handle's `unusedNvmSize`, `validNvmPageCnt` and page size), in every
  image that compiles `nv_stage.c`, so in CI too, which builds the dev kit's image (`dk_fg25_app`). The repack headroom is 1280 bytes (`NVM3_DEFAULT_REPACK_HEADROOM`, in the `.slcp`),
  at least the reserve, so the core's own repack after a commit (`nv_mgr.c`) keeps the reserve
  unused most of the time and a pass's move rarely waits on a repack. Should the NV store refuse the move
  anyway, nothing changes: the records stay staged and the passed pack's, its application on
  them, and the next start adopts again. Until a committed
  move finishes, `nodescale.nv` reads a key the application has not written since from its staged
  copy, a write goes to the application's own key and wins, and a delete removes both. The
  move's pack owns the records from its commit on (`bundle_mgr.c` reads the owner from the move
  record while one is pending), no install starts until the move has finished (a new trial
  would start on its staged records) nor while the staging holds a pass's records not yet moved
  in (`nv_stage_unsettled()`, checked as the install starts and again in the VM task as
  `_boot.py` takes it up, before anything is written; the install fails with `APP_ERR_SLOT` and
  is retried after the holdoff; while the records stay unsettled after the VM task's try, the
  retries fail on the event loop, with no restart of the application but one an hour, whose
  VM start tries the move again). That holds for an install of the same pack too: its trial would
  write into them, and a failure would then keep what it wrote, where a failed trial must leave
  the records as they were. So the VM task first finishes a committed move and moves a waiting
  pass's records in, whichever application ran since (its own, its hold, or another pack's hold
  with its image lost): the pass took effect, so its pack owns them. An install waits only while
  the NV store refuses that move, a fault. Adopting another pack, a rollback past it, gives the
  move up with its records: its staged ones deleted, its pack named, then its move record
  deleted, so a reset there leaves the other pack the owner and the application adopts again.
  The last pack's data-model sets are purged before the move begins. Which records `nodescale.nv`
  shows is `nv_stage_view()`'s: the pack's own to the records' pack (its application or its safe
  hold); the staging range to the pack the stage record names (a trial, or a pass not moved
  in), or, with no stage record, to an application on trial; and none to any other, such as a
  safe hold of another pack, which may write none. A trial that fails leaves the staged records, which the next start of the installed pack's
  application drops, and the old pack's as they were. A record moves by a write and then the
  delete of its staged copy; one the NV store has no room for beside its copy is moved the other way
  (written back if the move's write still fails), with an `ERROR` naming it first, and a reset in
  that one step would lose it. The NV store's 40 KB in five 8 KB pages keeps two for its repack, so about 24 KB of
  live records: a 254-byte record takes 262, so the old pack's records, the trial's and the
  core's share about 90 of them. A trial that fills it gets `EIO`, as any full store does. A
  `put()` reads the record first and writes only a change. The VM task calls the NV store
  directly (On the reference implementation).
- **`bundle_mgr.c`'s lock.** AppMain and the VM task both write the install's state: the
  install's start and outcome, the trial's flags, the records' owner and the staging's marks and
  moves. One mutex of `bundle_mgr.c`'s own guards it. The VM task's calls wait for it. AppMain
  never does: its tick skips a second, a handler runs again 10 ms later, and `app`, `app install`
  and `app rollback` answer `busy: an application is starting; try again` while the VM task
  holds it, which is for an NV move at most. Where a call needs the data model too (the adopt's
  purge and commit, an application's sets), it takes the data model's lock inside this one.
- **`nodescale.nv`'s write budget** (`firmware/node/nv_budget.h`, `core/tests/test_nv_budget.c`):
  `put()` and `delete()` spend from one bucket for the node, which every pack's application
  shares, of the flash bytes the NV store writes for them (the data in words and an 8-byte header;
  a `delete()` 8; nothing for an unchanged `put()` or the `delete()` of a key with no record),
  staged writes included. It refills at 900 B an hour up to 8 KB. An empty bucket raises `EIO`,
  as a full store does, with its own line (`over the write budget`, one and then one a minute
  with the count, shared with the NV store's refusals), and `app.nvBudgetRefused` counts the
  refusals since power-on. A refusal spends nothing, and a write the NV store refuses is given
  back. The bucket is in `.noinit` RAM, as the log ring, reckoned on the uptime clock: a reset
  keeps its level and count with no credit for the time across it, so a crash loop or a restart
  cannot refill it, and power-on (no valid bucket) starts it full. 50,000 page erases at a store
  held full last 20.9 years. The core's own writers are not counted; the gateway's `RW_NV`
  writes are the open item there.

## 7. The coprocessor (`wp2_mg24_app`)

This section describes the reference node's coprocessor; the peripheral and SDK names in it are
that part's.

### 7.1 Responsibilities

- OpenThread as a full Thread device (FTD), joined with the credentials the main SoC sends.
- BLE, non-connectable only: AltBeacon advertising and scanning, and service data by UUID (7.3).
  No connections.
- The link server, the coprocessor link's server end (7.2).
- LED (one green, PD03), watchdog, reset cause, from `runtime/`.
- Its serial bootloader entry on request.
- The 2.4 GHz antenna switch (PA00): the on-board antenna (port 0) before the radio starts, or
  the U.FL J6 (port 1) on `coproc antenna 1`. The main SoC stores the choice (`NV_KEY_ANTENNA`) and
  replays it each link session, so a coprocessor reset never changes antennas; `coproc` shows the port in
  use.
- Thread's transmit power: the image's default until the main SoC's `tx_power` request, which
  it sends each link session (`node.txPwrCoproc`, 5.6).

**RTOS.** FreeRTOS (the SDK's OpenThread layer requires only `cmsis_rtos2` and recommends
FreeRTOS); the runtime uses CMSIS-OS2, as on the main SoC. OpenThread FTD and BLE run
concurrently on the one 2.4 GHz radio.

**The image** (FreeRTOS, OpenThread FTD with its CLI and diagnostics, BLE legacy advertiser and
scanner, the runtime and the link server; the SDK's OpenThread app and serial tasks off) has
OpenThread's message pool at 256 buffers of 128 bytes, the border router's figure, since a router
holds an MPL copy of each multicast fragment beside the one it forwards and the one it reassembles,
and a child table of 32, sized for a large mesh, which OpenThread holds at 16 to 23 routers, with
every other node a child. Task stacks (OpenThread 6 KB, AppMain
6 KB, BLE 4 KB) and the BLE stack's buffers come from the FreeRTOS heap.

**Scan duty.** Scanning shares the one 2.4 GHz radio with a Thread router that must keep
listening. MAC retries hide a scan up to 50 % duty with no loss, at a price in latency; past it,
fragmented datagrams are lost first. So the
default is 25 % (`nodescale.ble.scan`'s `duty`, and `envsensor`'s), and 50 % is the ceiling for a
router. Fallbacks past that, in order: scanning only in windows the application chooses; Thread
MTD (non-router).

**LF clock.** `wp2_mg24_app` runs its LF branches (sleeptimer, SYSRTC, WDOG0) from the LFXO, the
board's 32.768 kHz crystal, since every OpenThread timer runs from the sleeptimer and the internal
RC oscillator runs minutes a day fast (On the reference implementation; 8.4).

### 7.2 Coprocessor link protocol

`core/uart_rpc` (COBS framing, CRC16) at 921600 baud (`COPROC_LINK_BAUD`), no flow control (the chips
have no RTS/CTS between them), with its buffers raised to carry a whole IPv6 datagram in one frame
(`COPROC_LINK_MAX_PAYLOAD`, 1400 bytes). The message names, argument order and limits are one
header both chips compile, `core/coproc_link/coproc_link.h`; the main SoC's client is
`core/coproc_link/coproc_link_client.c`, the coprocessor's server `wp2_mg24_app/link_server.c` with its
`svc_net.c` and `svc_ble.c`. Every request carries an ID and gets one reply, `re(id, status,
results...)`, or times out at the main SoC (1 s by default); `udp_send` gets none.

| Chip | Instance | Peripheral | TX | RX |
|---|---|---|---|---|
| main SoC | `XG_UART` (`iostream_eusart`) | EUSART1 | PA06 | PA07 |
| coprocessor | `FG_UART` (`iostream_usart`) | USART0 | PC06 | PC07 |

The coprocessor's instance takes two of its eight LDMA channels, and the header port (7.4) two more (`firmware/CLAUDE.md`, "LDMA
channels are a hard budget on the coprocessor").

**Reading.** With no flow control, each side must drain its UART while bytes arrive. An RX DMA
fills a 2 KB ring (22 ms of the line), but the SDK's iostream read pauses that DMA, with nothing
masked, and a reader preempted then leaves the UART to overrun: the coprocessor's USART0 holds two
bytes (22 µs at 921600), the main SoC's EUSART1 sixteen (174 µs), and USBD and the Wi-SUN tasks run
above the main SoC's AppMain. So both chips read the link only between frames
(`runtime/efr32/uart_hal.c`, `uart_hal_read`): once something has arrived and the RX DMA's write
pointer has stood still for 1 ms, or after 10 ms of waiting. An idle poll never calls the SDK.
Each reads from AppMain's loop poll (every pass, at least every 5 ms).

**Writing.** The coprocessor writes a frame by DMA (`runtime/efr32/uart_hal.c`, with the instance in
the iostream's async TX mode, `SL_IOSTREAM_USART_FG_UART_ASYNC_TX` in its CMakeLists.txt), and
AppMain waits on the DMA's completion, so the CPU goes to other tasks for the frame's 12 ms (a
datagram at 921600). AppMain is above OpenThread's stack task, which a polled write would hold off.
The DMA uses the TX channel the iostream already holds. The main SoC keeps the polled write, which returns only once the last byte is on the
wire; its link is not in async TX mode. Frames go one at a
time, from AppMain only, since `uart_sender`'s frame buffer is a single static.

| Service | Requests (main SoC to coprocessor) | Events (coprocessor to main SoC) |
|---|---|---|
| `ctl` | `hello`, `ping`, `reboot`, `bootloader` | `boot(version, eui64, reset_cause)` |
| `net` | `ot_start(name, dataset)`, `ot_stop`, `ot_cli(line)` returning the CLI's output, `state(gateway)`, `udp_open(handle, port, hop_limit)`, `udp_reopen(handle)`, `udp_close(handle)`, `udp_send(handle, dst, port, data)`, `tx_power(dbm)` | `link(state, rejoined)`, `udp_rx(handle, src, port, hop_limit, data)` |
| `ble` | `ble_scan(enable, window_ms, mfg_id, id_prefix, duty_pct)`, `ble_listen([uuid, ...], window_ms, duty_pct)`, `ble_adv(beacon_id, ref_rssi, mfg_rsvd, mfg_id, interval_ms, tx_dbm)`, `ble_adv_stop`, `ble_state` | `beacons(overflow, [...])`, `svcdata(overflow, [...])` (7.3) |
| `img` | used by the coprocessor's serial bootloader after `bootloader` | |

**Sessions.** The main SoC says `hello` at its boot, and the coprocessor answers with its version
(`node.fwCoprocCur`), EUI-64, uptime and reset cause, and closes every endpoint and stops BLE, so
a reboot of the main SoC costs no Thread rejoin. A `ping` every 2 s keeps watch; three unanswered, a
`boot` event, or an uptime in a ping reply that went backwards (a reset whose `boot` was lost)
ends the session (`Coprocessor link: session lost`), and the next `hello` starts another. A new session
replays `ot_start`, every open endpoint and the application's BLE scan and advertisement (not its
listen, which the application sends again: 7.3), and the link comes back up with `rejoined`, which
makes `node_proto` reopen what it holds. A healthy pair
logs one `Coprocessor link: ...` line naming the coprocessor on the main SoC at the session's start and nothing more from the
link.

**Endpoints.** The main SoC chooses the handle (0 to 5), so it sends on an endpoint as soon as it
opens it: `node_proto`'s registration opens, sends and closes in one go, and the coprocessor handles
requests in order. `ports/thread/node` is the thin translation `net_port.h` needs; `thrdnet`
comes from `state`, read every 5 s, with the gateway's address so the coprocessor can find the border
router.

**Joining (section 12, Thread credentials).** `ot_start` with a dataset joins exactly that one (`thread join <hex>`).
Without one, the coprocessor rejoins the network it holds in OpenThread's settings when that one has
the name asked for; otherwise it runs an MLE discovery scan for the name on channels 15, 20 and
25, then the rest of the band, every 30 s until it hears the network, and joins it with a
partial dataset (name, channel, PAN ID, extended PAN ID, the default key and the
gateway's mesh-local prefix) that the leader completes. Detached 3 minutes after joining by
name, it scans again: the gateway may have re-formed. A one-chip node does the same, and also
scans again when a join has had no scan running for 45 s, since AppMain's queue can refuse the
event that ends a scan. A secure build has none of the join by
name: it refuses an `ot_start` without a dataset (`COPROC_LINK_E_ARGS`), so its image never holds
the default key (5.6).

**The frame counter.** When the network key changes, `svc_net.c` raises the radio's MAC frame
counter to OpenThread's (`sync_radio_frame_counter`): a new key zeroes the radio's counter
(`sli_ot_radio_security_set_mac_key`) but not OpenThread's, which MLE reports, so a node that held
another network's dataset would otherwise send from 0 to a parent expecting thousands, and every
secured frame would be dropped as a replay.

**Blocking.** A frame is written to the UART synchronously, in AppMain's loop poll on both
chips (`app_set_loop_poll()`), where the runtime times it beside the event handlers and warns
past the same 50 ms. A poll reply and a received datagram each cost one. At 921600 a 1000-byte
datagram costs the coprocessor about 14 ms, so a transmit queue is not needed. The rate is set in each chip's iostream config
(`sl_iostream_usart_FG_UART_config.h`, `sl_iostream_eusart_XG_UART_config.h`); `COPROC_LINK_BAUD`
records it, since `uart_hal_init()` does not apply a rate.

**`ot_cli`** feeds one line to the SDK's OpenThread CLI component on the coprocessor through a
custom output callback (`otCliInit`, from the image's `sl_ot_cli_init()`) that collects the
reply until `Done` or `Error`, or 10 s, so the CLI needs no UART of its own: the SDK's UART
front end is kept out of the build. It is a development and support tool: the main SoC never parses its
output for anything the `net` requests already carry. A command that runs past the 10 s is
answered with what it wrote by then, and OpenThread's CLI ignores every later line until the
command ends. `ot_diags` is in the image, so `ot diag ...` runs
factory diagnostics against the gateway's radio. Diagnostics need Thread off (`ot thread stop`,
`ot ifconfig down`); the coprocessor turns it back on by itself once it has been off for 30 s outside
diagnostics mode while the main SoC still wants its network, so a node never stays off the mesh after
a support session.

### 7.3 BLE: AltBeacons and service data under Python control

Scope: transmit and receive AltBeacons, and receive service data; nothing connection-oriented
(section 11). A node can scan for tags and report them in the `tagctl` set, advertise its own
beacon, and hear sensors that advertise their readings. **None of it is baked into the core**:
what is heard reaches Python as events, and the application decides whether and how they
update `tagctl` or any other set (a generated set the application registers like any other).
`firmware/node/ble_core.c` holds the application's BLE on the main SoC, `nodescale.ble`
(`mp/modnodescale_ble.c`) is its Python API, and `svc_ble.c` runs it on the coprocessor, which
reads every AD structure of every advertisement it hears (`firmware/core/ble_ad.h`; a frame may carry
several).

- **Scan.** `nodescale.ble.scan(True, mfg=None, prefix=None, window_ms=1000, duty=25)`. The coprocessor
  scans passively, `duty` percent of each 100 ms (the share a Thread router gives up), matches
  AltBeacon frames against the filter (beacon code `0xBEAC`, optionally a manufacturer ID and an
  ID prefix), and coalesces them per beacon ID over each window: count, last and maximum RSSI,
  reference RSSI, the manufacturer bytes and the advertiser's address. It sends one `beacons`
  event per window with anything heard, so link traffic is bounded by the number of distinct
  beacons, not their advertising rate. A window holds 24 IDs; more are counted as overflow.
- **Receive in Python.** `nodescale.ble.on_beacon(callback)` delivers each window as a tuple of
  `(id, count, rssi_last, rssi_max, ref_rssi, mfg_rsvd, mfg, addr)` tuples. The core holds one
  window for the VM; one the application has not taken when the next arrives is dropped and
  counted (`nodescale.ble.stats()`).
- **Listen for service data.** `nodescale.ble.listen(uuids, window_ms=1000, duty=25)` hears
  service data (AD type `0x16`: a 16-bit service UUID, then the service's bytes) whose UUID is
  one of up to four; `listen(None)` stops. This is how many open sensor formats advertise
  (BTHome v2 uses UUID `0xFCD2`), and the platform reads none of them: the coprocessor matches
  the UUID and passes the bytes, and the application decodes them. It coalesces the reports
  per advertiser address and UUID over each window (count, last and maximum RSSI, and the bytes
  of the last report, up to 27) and sends one `svcdata` event per window with anything heard; a
  window holds 16 pairs, and more are counted as overflow. Listening is independent of the
  scan: the radio scans while either is on, at the larger of the two duties, and each keeps
  its own window. `nodescale.ble.on_service_data(callback)` delivers each window as a tuple of
  `(addr, uuid, count, rssi_last, rssi_max, data)` tuples, through a one-window mailbox of its
  own, with its own counters in `stats()` (`svc_windows`, `svc_dropped`, `svc_overflow`).
- **Advertise.** `nodescale.ble.advertise(beacon_id, ref_rssi=-59, mfg_rsvd=0, mfg=0x005A,
  interval_ms=1000, tx_dbm=0)`; non-connectable, undirected. `advertise_stop()` ends it.
- The core holds what the application asked for, replays the scan and the advertisement to a
  coprocessor that reset, and stops all of it when the VM restarts. The calls wait in the VM task
  (2 s at most) for the coprocessor's answer and raise `OSError` when it gives none, or when it
  refuses a request it does not know (a coprocessor older than `ble_listen`). A scan or an
  advertisement asked for while the link is down returns at once, without an error, and goes out
  with the next session's replay.
- **Whether the listen runs.** The core does not keep a listen across a coprocessor restart:
  `nodescale.ble.listening()` is what the coprocessor runs, as the core last saw it. While the
  link is up and a listen is wanted or runs, or a listen or a stop had an answer other than OK
  and no look has been answered since, the core asks the coprocessor (`ble_state`) every
  2 seconds, as often as the link's keepalive and longer than a request's timeout, so one look
  at most is waiting; its `listening` field is the answer, and a coprocessor too old to send it
  runs none. An OK to a listen or a stop counts too, until the next look. The coprocessor reports
  `listening` only while its scanner runs the listen: it answers a listen `E_STATE`, and drops
  the listen it ran, when the scanner does not start (its BLE stack has not booted, or refuses),
  and a scan whose scanner does not start again drops the listen too. A new session, or the link
  going down, makes `listening()` false, as the coprocessor's `hello` stops its listen; the looks
  stop while the link is down and start again with the next session while a listen is wanted.
  A look or a call that fails changes nothing until a look succeeds: a refusal, a timeout (the
  coprocessor may have applied the request and its answer been lost), and the link's own
  failures, a full request table or a link suspended for the coprocessor's bootloader. A listen
  or a stop that fails keeps the looks going, wanted or not, until one is answered, so a listen
  applied with its answer lost and a stop lost after it still end with the look seeing the
  listen run and stopping it. A listen while the link is down raises `OSError` (`EIO`) and is
  not held; a stop then returns without an error. An application that wants a listen keeps it
  by comparing `listening()` with what it wants and sending the listen, or the stop, again while
  they differ, and once whenever what it wants changes, even while they agree: `listening()` may
  still show a listen whose stop never landed, which a look stops unless a listen is wanted, and
  a refused listen stays wanted, and looked for, until a stop. A duplicate is harmless, and
  `blesens.py` is the example. When the VM restarts, the core sends the stop if a listen may
  run, and while a look sees a listen run that no application wants, it sends the stop again.
- `envsensor` (the `envsensor` role: `envsns`, `tagctl` and `blesns`) reports the strongest tags in range
  in `tagctl` while the gateway has `scan_en` set (`tags.py`, `tagsel.py`), and advertises its
  own beacon throughout: prefix `FWP2`, then its main SoC's EUI-64, where asset tags carry
  the project's tag org ID, `NSAT` ([`EnvSensor.md`](../python/docs/EnvSensor.md)). Its role
  also carries `blesns`, where it reports the BTHome sensors it hears through `listen()`
  (`blesens.py`, `blesensel.py`, `bthome.py`; EnvSensor.md 2.6).
- The core has no tag logic and no sensor format; the report formats are the ones above.
- **On the bench** (a board run, not a host test): with a BTHome v2 sensor in range, an
  application that calls `listen([0xFCD2])` gets windows whose `uuid` is `0xFCD2` and whose
  `data` starts with the sensor's BTHome device information byte; `ble` shows `Listen:` with
  the UUID and the coprocessor's `listening` with a growing matched count; `listen(None)` stops
  the windows and, with no scan on, the radio's scanning; a scan and a listen together each
  deliver their own windows; a coprocessor reset makes `listening()` false until the application
  sends the listen again, which `blesens.py` does within a few seconds of the link's return; a
  listen sent before the coprocessor's BLE stack has booted (right after its reset) is answered
  `E_STATE`, with `listening()` false, rather than OK with no scanner running; and `app restart`
  stops it.

### 7.4 The header port: a board on the 40-pin header

A board that carries the node talks to it on the header's coprocessor UART: EUSART0, TX PA05,
RX PA06, CTS PA07, RTS PA08, the pins the Pi's UART meets on a gateway with the board on its HAT
(`ports/wp2/WP2Hardware.md` section 4). The coprocessor relays and never reads: the coprocessor link's
`port_open [id, baud]`, `port_close`, `port_send [data]` and the `port_rx [data]` event carry
each frame's payload (`core/coproc_link/coproc_link.h`, port), and `svc_port.c` frames it as a
`core/uart_rpc` frame (COBS, CRC16) on the header and checks the CRC of each frame back. So a
board's command set grows with no coprocessor release, and the coprocessor knows no product. The instance
takes two more LDMA channels (four of eight in use) and transmits by DMA; the runtime's
`uart_hal` keeps each UART's transmit and receive state apart, so a header UART that CTS holds
off fails its own frames (counted as `tx_failed`) and never stalls the coprocessor link. Closed, the port
reads and sends nothing; `hello` closes it.

On the main SoC, `port_core.c` speaks the coprocessor link's conventions to the board: it matches each
reply `["re", [id, status, ...]]` to its request `["name", [id, ...]]` by id (four waiting at
most), times requests out (1 s by default, 10 s at most) on one RTOS timer aimed at the earliest
pending deadline, never on the runtime's shared pool of delayed events, which a busy application
would otherwise drain, reopens the port at each new link
session, so a coprocessor reset costs a request or two and not the port, and keeps up to four events
for the application. It encodes and decodes none of the board's requests. Two clients use it:
`nodescale.port` (`open`, `close`, `call(name, args, timeout_ms)`, `on_event`; API 12), whose calls
wait in the VM task as `nodescale.ble`'s do, and the `port` command: `port open [baud]`, `port
close`, `port call <request as hex> [timeout ms]`, which prints the reply as hex, and `port`
alone, the state on both chips. A test rig can drive a header board through
`port call` on a node of its own; a product's Python library uses `nodescale.port`.

A `call` holds the VM for the whole round trip, 26 to 40 ms to a header board, so an application with other tasks to run (a control loop
beside its telemetry) uses `call_async` (API 14): the VM
copies the request into one of two slots and goes on; AppMain sends it as it sends a `call`, and
on the reply or the failure copies the outcome into the slot and wakes the VM (`vm_wake()`). The
returned `Request` is an asyncio I/O wait, as a stream's read is: `await` polls it ready once the
slot is done, and takes the result, which gives the slot back. Each slot carries a generation
that the handle names, so a reply for a request the VM dropped, or forgot at a restart, finds the
generation moved on and is discarded even when the slot holds a new request. A request dropped
unawaited (a cancelled task) keeps its slot until the collector finalises it; `call_async`
collects once before it gives up with `ENOBUFS`. The two slots and the send buffer cost about
5 KB of RAM; the host test `firmware/core/tests/test_port_core.c` holds the slots to these rules.
A mikroBUS socket on a header board can belong to that board's own microcontroller, not the
node, and a board in it (an output driver, say) is then reached the same way: that
microcontroller's firmware runs
batches of I2C and SPI transactions (and, say, a PWM output on a lease) as requests for the
application, and the chip drivers in `firmware/python/lib/` take their bus as `busops.py`'s ops,
so one round trip carries a register sequence. A header board's own firmware can be updated
through the port too: its bootloader answers in the same frames, and the application sends the
image (`FirmwareUpdate.md` §9).

## 8. Python source tree and tooling

### 8.1 Layout

```
firmware/python/
  apps/<app>/            main.py, app.json, the application's modules and shipped data
  lib/                   shared libraries: sensor drivers (sht4x.py) and their simulations (sht4x_sim.py)
  gen/nodescale_features/    generated from shared/features_desc.py (5.4); committed, drift-checked
  tools/bundle.py        builds and shows bundles (FirmwareUpdate.md §4.2)
  bench/install_app.py  copies an application's source to /apps/dev over USB
  tests/                 host tests: pytest under CPython (9.1)
  docs/                  the application developer's guide and API reference, EnvSensor.md
```

`app.json` is read by `bundle.py`: `name` (the directory's), `version`, `api` (the bundle
header's), `lib` (files from `python/lib/` carried in the bundle's `lib/`), `trial` (seconds),
`pack` (the application's pack: it imports only the core's sets and its own pack's) and `core`
(the core sets it needs enabled); the last two go into the header (5.3). The core reads `pack`
and `core` from `/apps/dev/app.json` for a development application. `networks` (the meshes the
application supports, `wisun` and `thread`) the core reads at every start from the bundle's copy
of `app.json`, which the bundle carries, or `/apps/dev`'s (5.8 item 1). How to write, test and
install an application is [`AppGuide.md`](../python/docs/AppGuide.md).

### 8.2 On the device: bytecode, with source allowed

A bundle can carry `.py` source or `.mpy` bytecode (made by `mpy-cross`). The core runs either;
the choice is the bundle builder's.

| | `.py` source | `.mpy` bytecode |
|---|---|---|
| Import cost | compiled on the device at every import: parser and compiler RAM peaks (often tens of KB for a large module) on the GC heap, which also fragments it; slower start | loaded directly; small, predictable RAM; fast start |
| Size | larger (comments, whitespace, long names) | typically smaller |
| Tracebacks | file and line numbers | the same: `mpy-cross` keeps file names and line numbers unless told not to |
| Reading or editing on the node | yes, with the REPL | no; the source is in git, found by the bundle's version and hash |
| Coupling to the core | none | the `.mpy` format version must match the core's MicroPython; a MicroPython upgrade in the core means rebuilding bundles |

**Native code.** The VM has no native emitter and no inline assembler compiled in
(`firmware/node/mp/mpconfigport.h` sets no `MICROPY_EMIT_*`), but it has the loader for native
code in a `.mpy` (`MICROPY_PERSISTENT_CODE_LOAD_NATIVE`), which places it in the GC heap and runs
it from there. So native code is made on the host and arrives in a bundle (or, for development, a
`.mpy` copied to `/apps/dev`):

- **`@micropython.native` and `@micropython.viper`** functions are compiled to Thumb-2 by
  `mpy-cross -march=armv7emsp`, which `bundle.py` runs on every module of a bytecode bundle. In
  `.py` source on the node (a `--source` bundle, `/apps/dev`, the REPL) the decorators are a
  `SyntaxError` ("invalid micropython decorator").
- **MicroPython native modules**, C the developer builds with MicroPython's natmod tooling
  (`py/dynruntime.mk`, `ARCH=armv7emsp`), are `.mpy` files carried in the application's directory
  as shipped data and loaded at import. `bundle.py` does not read their header, so their
  architecture is not in the bundle's `mpy` and a mismatch shows at import, not at install.
- **`@micropython.asm_thumb`** is refused: it needs the inline assembler's runtime support, which
  the core leaves out, so a `.mpy` carrying it fails at import (`ValueError: incompatible .mpy
  file`; 8.3).

Native code has the run of the chip, as no Python does, so it is for code that needs the speed
(bit protocols, checksums, signal processing), and it ties the bundle to the core's MicroPython
more tightly than bytecode does: the bundle's `mpy` then names the native architecture and
sub-version too (`FirmwareUpdate.md` §4.3).

Decision: **bundles ship `.mpy`**, because RAM is the scarce resource and import-time compilation
spends it unpredictably on a node that runs for months. **`.py` is supported** for development and
field experiments: a bundle built `--source` carries source (`FirmwareUpdate.md` §4.1), and a
`.py` file put in `/apps/dev/` over USB is found before the bundle's modules on `sys.path` (5.8).
`app` at the console says when `/apps/dev/` is present, so a node not running a pure bundle can be
told; remove it with `mpremote` (`AppGuide.md`).

### 8.3 MicroPython and build

- MicroPython is vendored under `firmware/micropython/` at a pinned release tag (MIT;
  `THIRD-PARTY.md`), **v1.29.0** (section 11; `firmware/micropython/VERSION`). A change to it is carried
  as a patch in `firmware/patches/micropython-<version>/` and applied to the vendored tree, so
  that an upgrade re-applies it (`patch -p1` in `firmware/micropython/`), as SDK overrides are.
  The patches:
  - `persistentcode-refuse-asm-without-inline-asm.patch`. Without the inline assembler there is
    no function type for `@asm_thumb` code, and upstream's loader takes it anyway and runs it as
    bytecode, a bus fault that resets the chip; the patch refuses it.
  - `mpy-cross-long-output-path.patch`. Upstream `mpy-cross` passes the output file's path as a
    qstr, which holds at most 255 bytes, so freezing the modules fails ("name too long") in a
    deep enough build folder; the patch writes the file by its plain path. It changes
    only the host tool, not a `.mpy` byte.
  - `qstr-pool-growth-cap.patch`. Upstream makes each new qstr pool twice the last, so an
    application's last pool is mostly empty and a late import can need one large contiguous
    block. The patch bounds the step at `MICROPY_ALLOC_QSTR_ENTRIES_MAX`, 128 entries (928 B of
    heap) in `mpconfigport.h`, so a large application's qstrs take less heap in smaller blocks,
    and an application under 150 qstrs is unchanged (`core/tests/test_qstr_pool.c`).
  - `vfs-lfs2-statvfs-fs-size.patch`. Upstream's `os.statvfs()` counts LittleFS's used blocks
    with `lfs2_fs_traverse()`, which visits every directory's pair twice, so free space reads
    short by two blocks a directory and a full file system goes negative; the installer counts
    its room against it. The patch uses `lfs2_fs_size()`.
- The port lives in `firmware/node/mp/`: `mpconfigport.h`, `mphalport.c` (ticks, delay, console
  I/O), `vm.c` (the VM task, its soft-restart loop and event hook, GC root scanning of its stack),
  `flashbdev.c` (the LittleFS block device on internal flash), `modnodescale*.c` (the natives),
  `machine_*.c`, and the frozen modules in `mp/modules/`. It is embedded in a larger C
  application, as `ports/embed` is, but builds with MicroPython's own CMake rules (`py/py.cmake`,
  `extmod/extmod.cmake`, `py/mkrules.cmake`) included from `wp2_fg25_app_cmake/CMakeLists.txt`:
  they generate the qstrs, module and root-pointer tables and the frozen modules.
- The vendored subset is `py/`, `extmod/`, `shared/`, `mpy-cross/`, `tools/` (with `mpremote`),
  `lib/littlefs/`, `lib/oofatfs/` (only its header is used: `extmod/modvfs.c` includes it
  even with FAT off), `lib/re1.5/` (`re`), `lib/uzlib/` (`deflate`, `binascii.crc32`) and
  `drivers/bus/spi.h` (`extmod/modmachine.h` includes it with SPI on).
- Frozen in the image (`mp/manifest.py`): `_boot.py`, `_install.py`, `board` and `asyncio`.
  Applications and `nodescale_features` (5.4) are never frozen.
- **The configuration is chosen once, for applications not yet written**: a core update is
  expensive once fielded, and the platform carries industrial applications on custom expansion boards
  and off-the-shelf mikroBUS click boards alike. What a bundle can carry as Python (drivers,
  protocol framing, micropython-lib's pure-Python modules) is left to bundles; what only the core
  can provide (interpreter features, C modules, `machine`, natives) is decided here. It is
  MicroPython's **extra-features level**, single-precision floats in the object word, `VfsLfs2`, raw REPL, the
  compiler (for the REPL and `.py`), source line numbers in tracebacks, ROM text compression and
  the VM abort (`app restart`), a 96 KB GC heap and a 16 KB VM stack, with, against the release
  image:

  | | Flash | |
  |---|---|---|
  | The level, less what is left out below | 27.5 KB | f-strings at the REPL (0.6 KB; `mpy-cross` compiles them for bundles regardless), `memoryview` (0.6), `collections.deque` (0.8) and `OrderedDict`, `random` (0.8, seeded from the hardware TRNG), `re` (2.9), `deflate` (2.8, decompression) with `binascii.crc32`, `heapq`, `platform`, `bytes.hex`, `str.partition` and friends, `math.isclose` and its constants, `sys.maxsize`, the special methods and descriptors |
  | `machine` (5.10), and `time.time()`, `gmtime()`, `mktime()` | 13.6 KB together | `Pin` with interrupts, `I2C`, `SoftI2C`, `SPI`, `UART`, `ADC`, `PWM`, `time_pulse_us`, `_onewire`; the clock is the gateway's (`nodescale.sys.utc()`), and until advertisements have synced it `time.time()` counts from boot |
  | Native code in `.mpy` (8.2) | 1.7 KB | the loader only. The Thumb emitter would be 15.5 KB more and the inline assembler 5.8 KB more, for decorators in `.py` source at the REPL; bundles get native code from `mpy-cross` without them |
  | Left out: `framebuf` | 5.5 KB | displays, which a node does not drive |
  | Left out: `uctypes` | 3.0 KB | reads and writes any address, which the core keeps from Python as it does `machine.mem32`; `struct` and `memoryview` cover binary layouts |
  | Left out: `cmath`, `hashlib` | 0.9 KB, - | `hashlib`'s SHA-256 would duplicate the core's own (`core/ota/sha256.c`, whose symbols it collides with); a `nodescale` native over the core's is the way, when an application needs one |
  | Left out from API 16: `math.erf`, `erfc`, `gamma`, `lgamma` | 4.5 KB of the compressed image file | statistics, which a node does not do; the release image needs the room |

  **Floats are in the object word** (`MICROPY_OBJ_REPR_C`): a float keeps
  30 of its 32 bits, 21 of mantissa (relative precision 2.4e-7 instead of 6e-8), and float
  arithmetic never allocates, so an application's steady state can allocate nothing (5.8). Small
  ints stay 31 bits; `.mpy` files do not depend on the representation (a native module reaches
  floats through the VM's function table). Against boxed floats, an application holds less live
  heap and leaves less to the collector, for about the same flash and the same static RAM. Code that holds a value
  growing without bound in a float loses bits a float32 keeps: an application that computes
  a phase from a day count reduces it to one period in integer arithmetic before a float holds
  it, and runs its parity tests on the heap twin, which has this representation
  (`tools/unix_port.sh --twin`, whose configuration is held to the node's).

  **The core's ints are small ints while they fit.** Long ints are MPZ, and MicroPython's
  `mp_obj_new_int_from_ll` and `_from_ull` build one on the heap whatever the value, 32 B even
  for a 0. The core's 64-bit values (`nodescale.port`'s decoded replies, `nodescale.dm`'s 64-bit
  properties, `nodescale.sys.uptime_ms()` and `utc()`, `gateway_status()`, `machine.Counter`) go
  through `mp/nodescale_int.h` instead, which returns a small int when the value fits in 31 bits and
  allocates nothing.

  **An application's clocks are small ints for the node's life.** `uptime_ms()` passes 2**30 ms
  12.4 days after a reset and `utc()` is past it already, so each read after that is a long int.
  An application that runs for months reads `time.ticks_ms()` instead, which wraps at 2**30 ms
  and is always a small int, and compares or subtracts ticks only with `ticks_diff()` and
  `ticks_add()`, whose reach is 2**29 ms (6.2 days); a span that can be longer is added up from
  each update's step and held at a cap. For the calendar it reads `nodescale.sys.utc_s()`, whole
  seconds since 2026-01-01 UTC, a small int until 2060-01-10 13:37:03 UTC and the right value
  as a long int after, never a wrap; None until the node syncs (`firmware/node/utc_s.h`,
  `core/tests/test_utc_s.c` at both ends). `AppGuide.md` rule 11 asks both of every application,
  and the heap twin starts its uptime 2**31 ms in, less half a run, so every run crosses a ticks
  wrap and an application's heap test can check each loop keeps its rate across it.

  The standard modules an application gets are `time` (with `time()`, `gmtime()` and `mktime()`
  on the gateway's clock), `asyncio`, `struct`, `json`, `re`, `deflate`, `random`, `heapq`,
  `collections`, `binascii`, `math`, `gc`, `micropython` and `select`.
- `./build.sh wp2_fg25_app` builds the core including MicroPython and its `mpy-cross`.
- `python3 firmware/python/tools/bundle.py build <app>` compiles the application and the
  libraries it names with that `mpy-cross` (`-march=armv7emsp`) and writes
  `<app>-<version>.fpk`; `firmware/python/bench/install_app.py <app> --port PORT` copies an
  application's source to `/apps/dev` over USB for development. The `nodescale` SDK tool
  (`firmware/python/sdk/`) wraps the build as `nodescale app build`.
- CI: the generator drift check (5.4), the host tests (9.1) and the boundary check (3.3).

### 8.4 What the parts ask of MicroPython

What the microcontroller and its SDK require of a MicroPython port, and how the core meets it.
The peripheral and SDK names that follow are the reference node's:

1. **The USB console reads with no timeout, in a task of its own.** A bounded timeout on
   `sl_usbd_cdc_acm_read()` does not just drop bytes, as `runtime/usb_drv.c` notes: the
   SDK's timeout path leaves the endpoint armed on the caller's buffer, so the next 64-byte packet
   overwrites one being copied out. Its signature is one 64-byte window of a pasted script replaced
   by the following packet, with nothing lost and no counter moving. The core's console has a USB
   receive task that blocks in
   `sl_usbd_cdc_acm_read()` with timeout 0 and feeds a ring that the CLI and the REPL read (5.7).
2. **The ring applies backpressure; it never drops.** The raw REPL sends a whole script with no
   flow control (raw-paste mode paces the host to a 32-byte window, plain raw mode does not), so a
   full ring blocks the receive task rather than discarding input.
3. **No Python in interrupt context.** Upstream's `hard=True` callbacks run Python in an ISR;
   console output from one deadlocks the board, and the exception it raises cannot be built
   without an emergency buffer. 5.10 exposes no
   `hard=True`; callbacks reach the VM through its event hook (5.2). Set
   `MICROPY_EMERGENCY_EXCEPTION_BUF_SIZE` anyway, so an out-of-memory in a native reports
   honestly.
4. **`ticks_us` comes from a free-running 32-bit TIMER at 1 MHz, not the sleeptimer**, whose
   30.5 µs step makes `time_pulse_us` useless. The core uses TIMER0, and the Wi-SUN stack
   leaves it free: `ticks_us` keeps time with `ticks_ms` while the stack runs, and
   `time_pulse_us` measures PWM and UART bit times to the microsecond with Wi-SUN joined: neither
   the stack's library nor the SDK's radio library has a TIMER0 interrupt handler.
   `mp_hal_delay_us_fast()` (onewire) busy-waits on the same timer. That timer stops in deep
   sleep, so an image with a power manager must fold the sleeptimer's measure of each deep-sleep
   interval back in.
5. **The LF clock runs from the LFXO.** Both standalone images do (7.1).
6. **The RTOS tick under the power manager.** On FreeRTOS, the SDK's `tick_power_manager.c`
   reschedules a sleeptimer on every tick, a real share of the coprocessor's CPU at 1 kHz, so a
   port filters the file out of the build. On the main SoC the question does not arise: the
   Wi-SUN FFN brings no power manager.
7. **Build flags.** `py/gc.c` and `py/vm.c` at `-O3` (the rest `-Os`): the interpreter's hot
   paths, as `py/py.mk`'s `CSUPEROPT` does for Make ports. A debug build keeps `vm.c` at `-O3`
   and builds `gc.c` at `-Os`, for the flash: its collections run slower than a release
   build's. `-fmacro-prefix-map` (not `-ffile-prefix-map`, which breaks gdb's source lookup)
   keeps build paths out of `assert` strings: MicroPython's, and the repository's for the SDK
   and the core, so an image's size does not depend on where the repository is checked out. GCC
   takes the last map that matches, so MicroPython's comes after the repository's. With a CMake
   build, `MICROPY_MODULE_FROZEN_STR` is not defined, so `freeze_as_str()` produces nothing
   without an error; freeze `.mpy` only.
8. **Read headroom from `__HeapBase`, not from `size`.** The SDK's linker script puts the general
   heap in a NOLOAD section that `arm-none-eabi-size` counts as `.bss`, so a build that looks
   500 bytes from full can have 77 KB spare. `./build.sh` prints the split.

## 9. Testing

### 9.1 Host tests

An application's plain-Python logic is tested under CPython with pytest
(`python3 -m pytest firmware/python/tests`; `envsensor`'s alarm rules and tag selection, for one).
The engine's C is tested on the host by `make -C firmware/core/tests`, against the generated core
model and the `nodescale_features` modules' schema blobs. An application's own tests run on a
laptop with the `nodescale` SDK tool (`nodescale app test`, `firmware/python/sdk/`), on host fakes
of `nodescale`, `machine` and the core's other services. The API stubs in
`firmware/python/stubs/` are written by hand and held to the core's name tables by
`test_stubs_match_natives.py`.

### 9.2 Gateway tiers and a simulated node

The gateway's pytest tiers are `unit`, `integration`, `e2e`, `golden` and `perf` (the last runs
only with `-m perf`); `gateway/gateway-server/pytest.ini` registers them, and a product that
adds a tier registers its marker there. Not built: the core built for the host, with
`net/host/` and the MicroPython unix port, as a simulated node the gateway's tests could drive.

## 11. Design principles

- **The heap stays healthy for months.** Bundles ship `.mpy`, so nothing compiles on the node;
  libraries preallocate their buffers; the GC heap stays at 96 KB (5.11); and the supervisor's
  heap-low restart is the backstop for a leak or fragmentation (5.8 item 4).
- **The core and the bytecode bundles move together.** MicroPython is a pinned upstream release,
  **v1.29.0** (8.3), whose upgrade re-applies the core's patches. Bundles carry `mpy` and the core
  refuses a mismatch at install and at every VM start (`FirmwareUpdate.md` §4.5), so a MicroPython
  upgrade ships only with a core release, as a pair with the bundles rebuilt for it.
- **One core image, one network at a time.** One `wp2_fg25_app` carries both Wi-SUN and Thread
  (5.6): OpenThread is on the coprocessor, so Thread costs the main SoC only its link client
  (`ports/thread/node`). The network is chosen at boot, and nothing beyond that choice assumes one
  network per node: each radio link has its own MAC (section 12).
- **A set is absent until it registers.** The gateway decides a node's sets by `featSets`, which
  the core always sends; a set enabled in `featureMask` but not yet registered raises no alarm,
  its pending writes are re-sent and skipped without error, and registration's full report merges
  cleanly. The core never reports init values in its place, which a gateway would take as the
  node's settings.
- **Bundles are signed, and checked by a secure build.** The signature follows the hash, checked
  against the build's site key (`FirmwareUpdate.md` §4.2); the header's `sig` names the scheme, so
  the hash covers it. A dev build checks none.
- **A port is written by hand.** A board brings hand-maintained toolchain configuration and a
  frozen `board` module; no board description generates them.
- **BLE is advertisements.** AltBeacon advertise and scan, and service data heard by UUID,
  nothing connection-oriented (7.3).
- **The gateway's Thread stack is ot-daemon.** The CoAP/CBOR data path is the Wi-SUN one and
  gateway-server is the nodes' only peer; otbr-agent serves the same control socket.

## 12. Node identity and Thread credentials

**Node identity: a device id for the unit, a link MAC per radio** (5.6). The device id is the
main SoC's EUI-64 (on a one-chip node, its one radio's) and keys the gateway's record, so a unit
moved between meshes keeps its name, history and commissioning. Each radio keeps its own MAC on
its mesh, the coprocessor's EUI-64 on Thread, which the topology sweep learns. A registration from
a new link moves the unit; routing-graph seeding never moves it.

**Thread credentials work as on Wi-SUN.** Nodes carry well-known default credentials and join the
network whose name matches their configured `thread name`, found by MLE discovery scan (name,
channel, PAN). The gateway forms that network with its configured network key and its own PAN ID
and extended PAN ID; a rename re-forms it (new PAN IDs), and every gateway keeps the same
mesh-local prefix and gateway address.

- **The default key** is `OT_DEV_NETWORK_KEY` in `deploy/openthread/entrypoint.sh`, which a gateway
  with no key configured forms with, logging a warning; node firmware carries the same value
  (`COPROC_LINK_THREAD_DEFAULT_KEY` in `core/coproc_link/coproc_link.h`). It is not OpenThread's example key,
  so nodes and dev kits left at OpenThread defaults never meet. It is an insecure development
  default: it is public, so anyone can join a network formed with it. An owner sets a key of their
  own with `OT_NETWORK_KEY`, and the nodes must then carry it. A product whose nodes carry a
  default of their own names it at the firmware's configure (`NODESCALE_THREAD_DEFAULT_KEY`, read
  by `cmake/thread_key.cmake`), and its gateways form with that key.
- **Channels.** A gateway forms on the quietest of channels 15, 20 and 25 (between and above Wi-Fi
  1, 6 and 11) by an energy scan; a node's discovery scan tries those 3 first, then the rest of the
  band, which finds a gateway an operator moved with `OT_CHANNEL`.
- **Rotation** is not built: a node takes a new key only by being re-provisioned with it. Built,
  it would use OpenThread's pending dataset: the gateway schedules the new key with a delay, the
  nodes on the air switch to it when the delay runs out, and a node off the air during the change
  must still be re-provisioned, as with a Wi-SUN rename.
- **A secure build** has no default credentials and no join by name: it joins only with the
  dataset typed at its USB (5.6).
