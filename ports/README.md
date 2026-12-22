<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Ports

A **port** is what NodeScale needs to run on one kind of hardware over one kind of network. The
core (`firmware/core/`) names no chip, no board and no mesh: it is single-threaded C that talks
to the hardware and the network only through a few small headers, the **seams**. A port fills
those seams in for its hardware, describes its board, and builds the images that run on it.
The gateway does the same for a mesh with one class.

NodeScale has room for any number of ports: boards from any vendor, on any chip family a port
writes the seams for, over any mesh that carries IPv6 UDP. The ports in this folder are one
set of them. This guide is the part every port shares: what a port is made of, what the core expects from it, how the folder is laid out,
and the checklist for adding one.

## What a port is made of

A port sits on three separate axes. A board names the chips it carries and the meshes it runs;
it does not contain them, so two boards with the same chip share that chip's code, and one board
can run several meshes.

| Axis | What it covers | Shared by |
|---|---|---|
| **Chip family and vendor SDK** | The code that needs the vendor's SDK: the application task and its clock, random numbers, non-volatile storage, UART and USB drivers, the crypto engine, the bootloader, the SDK's version pin and how it is fetched | Every board built on chips of that family |
| **Board** | Which pins and peripheral instances do what, the antenna switch, power, the connectors and expansion sockets, what an application may drive, the product ID and flash layout, the images the board runs | One board |
| **Mesh (transport)** | The node's network adapter, the gateway's border-router adapter for the same mesh, and the container that runs the border router | Every board whose radio runs that mesh |

Code that two boards share moves up to the chip family. Code that two meshes share moves down
into the core or the gateway. A board doc states facts about one board, never as a comparison
with another.

What a node does for an application (its feature sets, its gateway code, its console pages)
is not a port's: it comes from a pack (`packs/<id>/`, with `packs/demo/` as the reference
application's). A port runs whichever application its images carry.

## How the folder is laid out

```
ports/
  README.md               this guide
  <board>/                one board
    <Board>Hardware.md    the board's document
    <project>/            one image for the board: an application, a bootloader, a radio coprocessor
  <mesh>/
    node/                 the node's adapter for that mesh (net_port.h)
```

Outside `ports/`, the rest of a port sits beside the code it plugs into:

- **Chip family:** the vendor-SDK code every board on the family shares, the SDK's version pin
  and its fetch and generate tools. For the one family in the tree, that is `firmware/runtime/`
  (the event loop and drivers its images share, and in `firmware/runtime/<family>/` the files
  named after the seam header each implements: `runtime/efr32/core_port.c`,
  `runtime/efr32/uart_hal.c`), `firmware/pkg.slt` and `firmware/pkg.lock`, and
  `firmware/tools/sdk_fetch.sh` and `slc_generate.sh`.
- **The node core** that every board's application image builds (console, CLI, supervisor,
  updates, the MicroPython port) is `firmware/node/`, beside `firmware/core/`.
- **Gateway side of a mesh:** its border-router adapter in
  `gateway/gateway-server/src/mesh/border_router/`, and its border-router container under
  `deploy/` (`deploy/wsbrd/`, `deploy/openthread/`).
- **Build:** each image is a target of `firmware/build.sh`. A build may add its own projects
  through an optional extension registry (`product-projects.sh` beside `build.sh`, or the file
  `FIRMWARE_PRODUCT_PROJECTS` names), which `build.sh` sources when it is there. The registry
  sets two arrays and defines the functions it needs; `build.sh` asks it first and falls back to
  its own:

  | Name | What it gives for a project |
  |---|---|
  | `PRODUCT_PROJECT_NAMES` | every project the registry adds |
  | `PRODUCT_BUILD_ORDER` | the same, bootloaders first |
  | `product_project_dir` | its CMake folder, relative to the registry's folder |
  | `product_bootloader_dir` | its bootloader's project, for an application |
  | `product_device_part` | the part it flashes to |
  | `product_gbl` | for an application updated over the air: the image file's prefix (the target's id, below), its version macro and its `device_config.h` |
  | `product_onboard_target` | success for a project whose target is the debug adapter's own board |

  Each function returns non-zero for a project it does not know.

## What the core expects from a port

### On the node

Each seam is one C header. The core calls it and never includes a vendor header itself, so the
host tests (`make -C firmware/core/tests`) build the same core against host implementations of
every seam.

| Seam | Header | What the port provides | Implementations in the tree |
|---|---|---|---|
| Device | [`core/core_port.h`](../firmware/core/core_port.h) | One application task that runs posted handlers, at once (`core_post`) or after a delay (`core_post_delayed`); a 32-bit random number; milliseconds since boot; the data model's recursive lock with a timeout; a short critical section safe from any task; `core_log_vprint`, which prints one log line at a level from `CORE_LOG_CRITICAL` (0) to `CORE_LOG_DEBUG` (4), the core's `core_log()` (the port maps each to its own logger's level). All core code runs in that one task | `runtime/efr32/core_port.c` and `runtime/core_port_lock.c`; `core/tests/host/core_port_host.c` |
| Network | [`core/net_port.h`](../firmware/core/net_port.h) | IPv6 UDP and nothing else: start and stay attached, report the link state (down, joining, routing, up) and whether the node is routable, the node's EUI-64, open, reopen and close a UDP endpoint, send a datagram. Every callback runs in the application task | `ports/wisun/node/` (Wi-SUN on the node's own radio), `ports/thread/node/` (Thread on a coprocessor, over a UART link) |
| More than one network | [`net/net_port_select.h`](../firmware/net/net_port_select.h) | An image that links several adapters exports each as a `net_port_ops_t`; `net_port_select.c` implements `net_port.h` by forwarding to the one chosen at boot from NV. Until one is chosen the network is down | `net_wisun_port`, `net_thread_link_port` |
| Crypto | [`core/crypto_port.h`](../firmware/core/crypto_port.h) | One operation: check an ECDSA P-256 signature over a SHA-256 digest (the core hashes with its own SHA-256). Keys and signatures are the curve point's X then Y, and r then s, 32 bytes each, big-endian | `ports/wp2/wp2_fg25_app/crypto_psa.c` (PSA Crypto), which a secure radio SoC application image compiles (`firmware/cmake/secure_profile.cmake`); `core/tests/host/crypto_host.c` (OpenSSL) |
| Image targets | [`core/ota/fw_target.h`](../firmware/core/ota/fw_target.h) | The table `fw_targets[]`: one entry per chip whose firmware the gateway updates. Each gives the image's byte on the wire, whether the node installs it on itself (`FW_APPLY_SELF`) or feeds it to another chip (`FW_APPLY_FED`), its id (`.file_prefix`, which names its file `<id>-vM_m.<ext>` and must equal the gateway's processor id), the name and tag its log lines use, the base set's properties that carry its goal and state, and `file_ext`, the image file's extension (`NULL` for `gbl`). The ids are roles: `main` for the main SoC, `coproc` for the coprocessor | `ports/wp2/wp2_fg25_app/fw_targets.c`, which the dev kits' images take too |
| Image storage | [`core/ota/fw_slot.h`](../firmware/core/ota/fw_slot.h) | The one slot every update is written to and checked in, whether it arrives by multicast or by download, and the apply that installs from it. Nothing in the core includes a bootloader header. The board's side is its `fw_slot_owner.h`: each target's wire byte (`FW_IMAGE_MAIN`, `FW_IMAGE_COPROC`) and the 16-byte product ID its images carry (`FW_PRODUCT_ID_MAIN`, `FW_PRODUCT_ID_COPROC`) | the node core's `firmware/node/fw_slot.c`, written for the bootloader storage of the chip family in the tree; `ports/wp2/wp2_fg25_app/fw_slot_owner.h` |
| Self-recovery | [`core/ota/fw_trial.h`](../firmware/core/ota/fw_trial.h) | The trial record in NV, the uptime, the fetch and the install, each when `fw_trial_next()` asks. The policy itself is pure core code | the node core's `firmware/node/fw_trial_port.c`, written for the chip family in the tree |
| Coprocessor link (only on a board with two chips) | [`core/uart_rpc/uart_hal.h`](../firmware/core/uart_rpc/uart_hal.h) | A UART that the coprocessor link (`core/coproc_link/`, the core's framed RPC in `core/uart_rpc/`) runs over: init, a non-blocking read, a blocking write | `runtime/efr32/uart_hal.c` |

A node that runs Python applications also needs the MicroPython port: `mphalport`,
`mpconfigport.h` and the `machine` classes (`firmware/node/mp/`), which drive the pins and buses
the board's `machine_board.h` gives applications, plus the board's frozen `board.py` that names
them. Every pin it does not name is the core's, and `machine` refuses it.

What every node reports, whatever its hardware, is the data model's always-on feature sets
(`always_on` in [`shared/features_core.py`](../shared/features_core.py)). A port reports the
properties its board can measure and the documented "not measured" value for the rest.

### On the gateway

The gateway reaches nodes over plain IPv6, UDP and CoAP ([`GatewayProtocol.md`](../firmware/docs/GatewayProtocol.md)),
so its data path has no mesh in it. A mesh must carry unicast UDP both ways and deliver the
realm-local all-nodes multicast `ff03::1` (the advertisement on port 2112) to every node.

What differs per mesh is the control plane, and that is one class:
`BorderRouterAdapter` in
[`gateway/gateway-server/src/mesh/border_router/contract.py`](../gateway/gateway-server/src/mesh/border_router/contract.py).
An adapter declares its `capabilities` (for example whether the whole topology is readable
without querying the mesh, or whether every node has a ranked parent) and implements
`topology_client`, `get_topology(mode)` (nodes plus an edge list, so a tree and a router mesh
use one shape), `create_rcp_manager` (restart the radio) and `create_rcp_log_source` (its log).
`network_refresh`, `interface`, `advertise_source`, `join_dataset` and `close` are optional.
`border_router/factory.py` is the only module that names a concrete adapter.

## Adding a board

1. **Choose the chip family.** If it has a port already, reuse it. If not, write the node seams
   above for it, with the vendor SDK pinned by version and fetched at build time rather than
   copied into the tree. Run the core's host tests: they prove the core, not your port, so add
   your port's own tests beside it.
2. **Describe the board in its image projects.** Each image's project configuration holds the
   board's pins and peripheral instances, its antenna switch and its radio tuning. Check every
   instance against the chip's peripheral routing limits: on many parts a given UART, timer or
   I²C instance reaches only some ports. Keep board facts in the board's own project files: the
   node core (`firmware/node/`) finds `device_config.h`, `flash_layout.h` and `fw_slot_owner.h` on
   the image's include path, so each image names its own board's, while a source compiled from
   another image's folder reads that folder's headers first, so a board fact placed in a shared
   header silently becomes another board's fact.
3. **Decide what applications may drive.** List the application's pins and give each bus a
   fixed peripheral instance in the board's `machine_board.h`, on the image's include path, and
   name them in its `board.py`, which `nodescale_core`'s `BOARD` freezes
   (`ports/wp2/wp2_fg25_app/` has the WP2's). Everything else stays the core's. The header
   defines:
   - the pins: `MACHINE_PIN_COUNT` (at most 32) and `MACHINE_PINS`, one `PIN(index, name, port,
     pin)` for each index from 0, once;
   - the one I2C bus: `MACHINE_I2C_NO` (the controller, as 1 for I2C1), its `_SCL_` and `_SDA_`
     `PORT` and `PIN`, and `MACHINE_I2C_PINS` and `MACHINE_I2C_USES(i)`, the same pins by index;
   - the one SPI bus: `MACHINE_SPI_EUSART_NO`, its `_SCK_`, `_MOSI_` and `_MISO_`
     `PORT` and `PIN`, `MACHINE_SPI_PINS`, `MACHINE_SPI_USES(i)` and `MACHINE_SPI_ONE_BUS`;
   - the one UART: `MACHINE_UART_EUSART_NO`, its `_TX_` and `_RX_` `PORT` and
     `PIN`, `MACHINE_UART_PINS`, `MACHINE_UART_USES(i)` and `MACHINE_UART_ONE_PORT`;
   - `MACHINE_PIN_ID_HINT`, `MACHINE_COUNTER_SRC_HINT` and `MACHINE_HELP_LINE`, the texts that
     name its pins.

   The build checks that each `_PINS` mask and `_USES` agree, that no index is missing,
   repeated or past the count, that no pin is listed twice, and that each bus's `PORT` and `PIN`
   are those of its indices in `MACHINE_PINS`. It cannot see two signals of a
   bus exchanged, a name in `MACHINE_PINS` that is not its port and pin, or a pin two buses
   share. The peripherals, clocks and interrupt handlers come from the numbers.
4. **Pick its networks.** Link the mesh adapters the board's radios support. With more than one,
   go through `net_port_select` and let NV choose at boot.
5. **Give it a product ID and a flash layout.** The core arms only an update whose product ID is
   the running image's, so one board's image is refused on another. The ID names the board, the
   chip and the flash layout's number, and goes in the board's `fw_slot_owner.h`
   (`FW_PRODUCT_ID_MAIN`, and `FW_PRODUCT_ID_COPROC` on a board with a coprocessor) and in each
   image file's own header (`.gbl` on the reference port, the Gecko Bootloader's format). List
   the images the gateway updates in `fw_targets[]`. A board with a different flash map gets its own layout
   file, bootloader slot and layout number.
6. **Register its images.** Put each image's project in `ports/<board>/<project>/` and add a
   target to `firmware/build.sh` (or to an extension registry, `product-projects.sh`). If it has a
   bootloader, add it to the secure-profile table that `tools/check_secure_profile.py` checks
   ([`firmware/AGENTS.md`](../firmware/AGENTS.md), "Secure builds").
7. **Write its document** in its own folder: `ports/<board>/<Board>Hardware.md`, with the sections
   below. Write down any board-only claim (a bootloader refusing an image, the radio's timing)
   as a hardware test the board run executes.
8. **Add a row** to the table at the end of this guide.

A board document covers, in this order:

- **Overview:** the chips, the roles the board runs (a standalone node, a gateway's radio), and
  what the document's pin facts are taken from.
- **Chips:** part numbers, flash and RAM, crystals, supplies.
- **Pins:** one table per chip: every pin used, its function, pulls and series parts.
- **Peripheral allocation:** which instance serves which function in which image, and the
  routing limits behind each choice.
- **Power, connectors and expansion:** inputs, what firmware can and cannot measure, sockets and
  buses, and who owns each when two chips share it.
- **Reset and bootloader entry:** every path into each chip's bootloader.
- **Images and flash:** each image, where it is linked, and the pins it must leave alone.
- **Bring-up caveats:** what will go wrong if firmware gets the board wrong.

## Adding a mesh

1. A node adapter that implements `net_port.h` (exported as a `net_port_ops_t` if images will
   carry it beside another), under `ports/<mesh>/node/`.
2. A `BorderRouterAdapter` for the gateway, built by `border_router/factory.py`, with honest
   `capabilities`.
3. A container for the border-router daemon under `deploy/`, and the radio firmware it drives.
4. The mesh's own data model, if it has any, as an optional feature set: listed in
   `OPTIONAL_SETS` in [`shared/features_core.py`](../shared/features_core.py), filled only under
   `#if defined(FEATURE_<SET>_ENABLED)`, and compiled by the images that name it in
   `NODESCALE_OPTIONAL_SETS` ([`firmware/cmake/optional_sets.cmake`](../firmware/cmake/optional_sets.cmake)).
   A node that does not run the mesh reports none of it.

## Ports in this tree

How to build and flash these is [`FirmwareDevGuide.md`](../firmware/docs/FirmwareDevGuide.md).

| Folder | What it is | Chips | Meshes | Document |
|---|---|---|---|---|
| `ports/wp2/` | The Firia WP2 board: a standalone node, or a gateway's radio HAT | EFR32FG25 + EFR32MG24 | Wi-SUN (FG25), Thread (MG24) | [`wp2/WP2Hardware.md`](wp2/WP2Hardware.md) |
| `ports/dk_fg25/` | For evaluation without a Firia board: a Wi-SUN node on the Silicon Labs xG25 radio board BRD4270B | EFR32FG25B222 | Wi-SUN | |
| `ports/dk_mg24/` | For evaluation without a Firia board: a one-chip Thread node on the Silicon Labs xG24 dev kit BRD2606A | EFR32MG24B210 | Thread | |
| `ports/wisun/node/` | The node's Wi-SUN adapter, on the node's own radio | | Wi-SUN | |
| `ports/thread/node/` | The node's Thread adapter, on a coprocessor over a UART link | | Thread | |
