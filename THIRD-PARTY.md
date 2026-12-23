<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Third-party code in NodeScale

NodeScale is licensed under the [Apache License 2.0](LICENSE). The third-party code below is
included in this repository and keeps its own licence. [`REUSE.toml`](REUSE.toml) maps every file
to its licence and copyright holders, and [`LICENSES/`](LICENSES) holds each licence's full text.
Packages that the package managers install (pnpm, uv) are not listed here; each carries its own
licence.

| Component | Where | Copyright | Licence |
|---|---|---|---|
| MicroPython | `firmware/micropython/` | 2013-2026 Damien P. George and the MicroPython contributors | MIT |
| littlefs (in MicroPython) | `firmware/micropython/` | 2017 Arm Limited and the littlefs authors | BSD-3-Clause |
| oofatfs (in MicroPython) | `firmware/micropython/` | 2018 ChaN | BSD-1-Clause |
| re1.5 (in MicroPython) | `firmware/micropython/` | 2007-2009 Russ Cox, 2014 Paul Sokolovsky | BSD-3-Clause |
| uzlib (in MicroPython) | `firmware/micropython/` | 2003 Joergen Ibsen, 2014-2018 Paul Sokolovsky | Zlib |
| mpremote (in MicroPython) | `firmware/micropython/` | the MicroPython contributors | MIT |
| QCBOR | `firmware/core/cbor/` | 2016-2018 The Linux Foundation, 2018-2025 Laurence Lundblade, 2020 Patrick Uiterwijk | BSD-3-Clause |
| COBS encoder | `firmware/core/uart_rpc/cobs.*` | 2011 Jacques Fortier | MIT |
| bsdiff's matching loop (the bundle delta's `make_patch`) | `gateway/gateway-server/src/core/firmware/rules/bundle_delta.py` | 2003-2005 Colin Percival | BSD-2-Clause (with the file's own code, Apache-2.0) |
| LZMA SDK decoder (for the firmware host tests) | `firmware/core/tests/host/lzma/` | Igor Pavlov | Public domain (`LicenseRef-LZMA-SDK-PublicDomain`) |
| Silicon Labs example code | six files from Silicon Labs' SDK samples, kept with their own headers: `ports/dk_fg25/dk_fg25_app/sl_wisun_regdb.c`, `ports/wp2/wp2_fg25_app/sl_wisun_regdb.c`, `ports/wp2/wp2_fg25_rcp_wisun/main.c` and `ports/wp2/wp2_mg24_rcp_ot/{app.c,app.h,main.c}` (`app.c` altered for the wp2 board) | 2023-2025 Silicon Laboratories Inc. | Zlib |
| Sphinx HTML assets | the generated API docs | 2007-2025 the Sphinx team | BSD-2-Clause |
| Pygments stylesheet | the generated API docs | the Pygments team | BSD-2-Clause |
| Snowball stemmers | the generated API docs | 2001 Dr Martin Porter and others | BSD-3-Clause |
| Furo theme | the generated API docs | 2020 Pradyun Gedam | MIT |
| normalize.css and gumshoe (in Furo) | the generated API docs | their authors | MIT |
| Chakra Petch font | `gateway/shared/public/fonts/` | 2018 The Chakra Petch Project Authors | OFL-1.1 |
| IBM Plex Sans font | `gateway/shared/public/fonts/` | 2017 IBM Corp., Reserved Font Name "Plex" | OFL-1.1 |
| Rajdhani font | `gateway/shared/public/fonts/` | 2014 Indian Type Foundry | OFL-1.1 |

The firmware projects also keep the files they are built from: each project's `.slcp`, its
`slc_inputs.toml`, the GATT database it writes (`*.btconf`), the `CMakeLists.txt` and
`CMakePresets.json` of its `*_cmake/` folder, and `firmware/pkg.lock`. Firia wrote these with
the vendor toolchain. The vendor SDK, and the files the toolchain generates from it, are not in
this repository: the firmware build fetches and generates them, and
`scripts/release/check_silabs_files.py` fails if one is committed.

The Zigbee overlay (`deploy/zigbee/compose.zigbee.yml`) runs two programs that are not in this
repository and not built into NodeScale's images: each runs as its project's own container image,
pulled from Docker Hub and pinned by digest, and NodeScale talks to it only over MQTT on the
gateway's loopback. Nothing of either is vendored, linked or copied here.

| Component | Image | Source | Licence |
|---|---|---|---|
| Zigbee2MQTT | `koenkk/zigbee2mqtt` | [github.com/Koenkk/zigbee2mqtt](https://github.com/Koenkk/zigbee2mqtt) | GPL-3.0 |
| Eclipse Mosquitto | `eclipse-mosquitto` | [github.com/eclipse-mosquitto/mosquitto](https://github.com/eclipse-mosquitto/mosquitto) | EPL-2.0 or EDL-1.0 (BSD-3-Clause) |
