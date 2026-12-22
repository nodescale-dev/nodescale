<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Environmental Sensor (`envsensor`)

The reference application's node (product id `demo`): a node with a temperature and humidity sensor on its I2C bus (7),
reporting through the `envsns` *feature set*, reporting BLE asset tags through
`tagctl`, and reporting the BTHome sensors it hears nearby through `blesns`. It runs unchanged
on Wi-SUN and Thread: the network is the core's.

This is the specification of what the application does, and the worked example for
[AppGuide.md](AppGuide.md), whose quick start builds it step by step: each part below shows one
thing the guide describes in general. The calls it makes are in
[the API reference](html/api/index.html).

## 1. The pieces

| Piece | Where | What it is |
|---|---|---|
| Data model | `packs/demo/features_demo.py` | `ENVSNS_FEATURE` (key 64, mask position 10), `BLESNS_FEATURE` (key 65, mask position 13) and three roles: `envsensor` (`envsns` + `tagctl` + `blesns`), `envnode` (`envsns`) and `thread_envnode` (`envsns` + `thrdnet`, the core's report of the node's Thread uplink, which the core fills and the application does nothing for: [AppGuide.md 3.9](AppGuide.md#39-the-cores-own-feature-sets)). `node` and `pwr` are always on. `tagctl` (key 9) is a framework *feature set*, in `shared/features_core.py` |
| Application | `packs/demo/apps/envsensor/` | `main.py` (sampling, the data model, the CLI), `envalarms.py` (which alarms are active), `app.json`, `spec.json` (how the gateway shows `envsns`) |
| Drivers | `firmware/python/lib/sht4x.py`, `sht4x_sim.py` | The Sensirion SHT4x driver, and a simulated one with the same interface |
| BLE tags | `firmware/python/lib/tags.py`, `tagsel.py` | The `tagctl` set's BLE half (scanning, the report, the node's own beacon) and which tags to report; shared with any application whose role carries `tagctl` |
| BLE sensors | `firmware/python/lib/blesens.py`, `blesensel.py`, `bthome.py` | The `blesns` set's BLE half (listening for BTHome service data, the report), which sensors to report with their readings, and the BTHome v2 decoder |
| Host tests | `firmware/python/tests/test_envalarms.py`, `test_tagsel.py`, `test_bthome.py`, `test_blesensel.py` | The alarm rules, the tag selection, the BTHome decoder and the BLE sensor table, under pytest |
| Development install | `firmware/python/bench/install_app.py` | Copies the application to a board over USB, as source, for development |
| Mock node | `gateway/gateway-server/src/simulation/mock/nodes/envsensor.py`, `ble_sensors.py` | The gateway side's reference: readings, thresholds, alarms and the acknowledgement, and three simulated BTHome sensors with drifting readings and falling batteries, for the demo's mock fleet. It measures no battery of its own, as the hardware node does not |
| Gateway and web | `gateway/gateway-server/src/composition/demo.py`, `packs/demo/web` | The `env_sensor` device kind (`/devices/:id`): live readings, alarm conditions, thresholds, a temperature and humidity trend, the BLE sensors it hears and, on Thread, the uplink. Humidity crossings raise their own `humidity` alarm type |

## 2. What the application does

### 2.1 Readings

- At start it registers `envsns` (and, from `tags.py`, `tagctl`, and from `blesens.py`,
  `blesns`), constructs the sensor on
  `machine.I2C(board.MB1_I2C, freq=400_000)`, and reads back `alarms_active`: after a soft
  restart the *feature set* and its alarms are still there (AppGuide 2.6), so an active alarm stays active
  without passing through returned-to-normal.
- Every `sample_interval` seconds (0 counts as 1), and at once after any gateway write to
  `envsns`, it reads the sensor and writes `air_temp` (degrees C), `humidity` (%RH) and
  `sensor_ok` in one `dm.batch()`, with any alarm changes. The gateway's next poll reports
  whatever moved past the deadband (`DEADBAND_1_0`: 1.0 C or 1.0 %RH).
- **Sensor absent.** A read that fails (no answer, a CRC error: `OSError`) writes `sensor_ok =
  False` and NaN for both readings, so no plausible stale value is left behind. NaN is also their
  init value, and `sensor_ok` starts `False`, so a node whose first read fails already reports
  correctly.
- **The warning.** The first failed read of an episode logs `envsensor: the SHT40 did not answer
  (errno %d)` at WARNING with `nodescale.sys.log` (a literal format and the errno as its argument, so
  API 11), and a read that succeeds ends the episode. A WARNING is also a record in the node's
  tokenized log, which the gateway reads and decodes from the bundle's strings: the line shows on
  the gateway's device log without the USB console.
- The configuration (`sample_interval`, `heater_en`, the thresholds, `alarm_hyst`) is whatever the
  gateway last wrote, restored from NV at registration after a reboot. The application never
  writes it.

### 2.2 Alarms and thresholds

The application decides which alarms are active (`envalarms.evaluate()`, plain Python, tested on
the host) and tells the core with `dm.alarm_set()`; the core keeps the rest of the quartet.

1. **Bits** (`envsns_alarm_id_t`): `ENVSNS_ALM_TEMP_HIGH` 0, `ENVSNS_ALM_TEMP_LOW` 1,
   `ENVSNS_ALM_HUM_HIGH` 2, `ENVSNS_ALM_HUM_LOW` 3, `ENVSNS_ALM_BRD_ABSENT` 4.
2. **Thresholds with hysteresis.** A high alarm rises when the value goes above its threshold,
   and clears only when the value drops below `threshold - alarm_hyst`. A low alarm rises below
   its threshold and clears above `threshold + alarm_hyst`. One `alarm_hyst` covers all four
   thresholds.
3. **Board absent** follows `not sensor_ok` directly, with no hysteresis. While the sensor does not
   answer, the four threshold alarms keep their state: nothing new is known about them.
4. **Each sample**, every bit that changed is passed to `dm.alarm_set(envsns, bit, active)` inside
   the readings' batch.
5. **The core keeps the quartet** (`firmware/core/data_model.c`, `data_model_alarm_set()`): a bit
   that clears moves from `alarms_active` to `alarms_rtn`, a bit that rises again leaves
   `alarms_rtn`, and `alarm` is `ALARM` if any bit is active, else `RETURNED_TO_NORMAL` if any is
   in `alarms_rtn`, else `NO_ALARM`. When the gateway writes `alarms_ack`, the core clears those
   bits from `alarms_rtn` and reports `alarms_ack` as 0. The application handles neither.

The gateway keys an alarm by node, *feature set* and bit, so `envsns` bit 0 and `tagctl` bit 0 on the same
node do not collide.

### 2.3 Gateway writes and the heater

- **Wake on a write.** `on_written(envsns, ...)` sets an `asyncio.ThreadSafeFlag` that the
  sampling loop waits on with `sample_interval` as its timeout, so a new threshold or interval
  takes effect at once, not at the end of the current interval. The callback does nothing else,
  which makes it idempotent: the gateway re-sends an unconverged value on every poll, and a
  repeated write only causes one more sample.
- **The heater.** While `heater_en` is set, after each good sample the application pulses the
  SHT40's on-chip heater at its lowest setting (20 mW for 0.1 s, `SHT4x.heat()`), for
  condensation clearing. At the default 10 s interval that is a 1 % duty, and the next reading has
  cooled. The SHT40 has no continuous heater. A failed pulse is ignored; the next sample reports
  the sensor.

### 2.4 The network

The network is the core's; the application only reads it (`nodescale.net`). `net.on_change` logs
each change (`envsensor: thread up, registered`), and once `net.registered()` is true it sets
the same flag a gateway write does: when the gateway polls the node again after an outage, its
first poll finds a fresh reading, not one from before the outage.

### 2.5 BLE tags (`tagctl`)

`tags.py` (in `firmware/python/lib/`, shared with any application whose role carries `tagctl`) is the `envsensor` role's BLE half, run as a second `asyncio` task.

- **Its own beacon, always.** It advertises a non-connectable AltBeacon every second whose
  20-byte ID is `FWP2`, the node's EUI-64 (`nodescale.sys.unique_id()`) and eight zero bytes, so a
  phone or another node can find it and no tag scanner takes it for a tag.
- **Scanning, while the gateway asks.** While `tagctl.scan_en` is set, it scans for AltBeacons
  whose ID starts with `NSAT` (the project's tag org ID, `TAG_ORG`; another application names its own in `tags.run(tag_org=...)`), reporting every `scan_interval` ms (at least
  100), at a 25 % radio duty so Thread keeps the rest. `on_beacon` folds each window into a table
  of tags seen (`tagsel.heard()`): a tag whose strongest report in the window is below
  `rssi_thresh` is out of range and ignored. The MAC is the advertiser's address as `tagctl`
  carries it (the low 48 bits of a `uint64`, the address's last byte on top).
- **Reporting, once a second and on a change.** Tags not heard for `tag_timeout` seconds are
  dropped; the strongest `TAG_MAX_TAGS` (8) are written, strongest first, to `tag_mac` and
  `tag_rssi` (`tagsel.select()`), whose length sets `tag_count`.
- **Alarms.** `TAG_ALM_OVERFLOW` (1) is active while more tags are in range than the *feature set* holds.
  `TAG_ALM_SCAN_FAULT` (0) is active while the coprocessor that serves BLE does not answer a
  scan request; the application retries every second, and the core replays the scan and the
  advertisement once it is back.
- Clearing `scan_en` stops the scan and forgets the tags.

### 2.6 BLE sensors (`blesns`)

`blesens.py` (in `firmware/python/lib/`, with `blesensel.py` and `bthome.py`) reports the BLE
sensors near the node that broadcast their readings in the open BTHome v2 format (bthome.io):
service data under the 16-bit UUID 0xFCD2, unencrypted. It runs as a third `asyncio` task.

- **Listening, while the gateway asks.** While `blesns.listen_en` is set (the default), it asks
  the core for service data under 0xFCD2 (`nodescale.ble.listen()`), in one-second windows at a
  25 % radio duty, independent of the tag scan. Clearing it stops the listen and forgets the
  sensors. It is on by default, unlike the tag scan, so a node shows a sensor placed beside it
  with no setup. The duty is the 2.4 GHz radio's: a node on a sub-GHz mesh gives up nothing for
  it, and a Thread node gives up a quarter of its radio's time; clear `listen_en` on a Thread
  router that has no sensors to hear.
- **Decoding.** `bthome.decode()` reads a payload's device information byte (version 2, not
  encrypted; anything else is ignored) and its objects: packet id, battery %, temperature (0.01
  C or 0.1 C), humidity (0.01 % or whole %) and voltage (mV or 0.1 V). It skips every other
  object by the format's size table and stops at an object it cannot size, keeping what came
  before. A coin-cell tag's payload `40 00 07 01 5A 02 0A 09 0C 86 0B` reads as packet 7,
  battery 90 %, 23.14 C and 2.950 V.
- **The table.** `on_service_data` folds each window into a table of sensors by address
  (`blesensel.heard()`), at most twelve: a report whose strongest RSSI is below `rssi_thresh` is
  out of range. A sensor sends each reading more than once under one packet id; the reading is
  counted once, and every report keeps the sensor heard. A reading without a temperature (a tag
  leaves it out when its own reading is invalid) leaves NaN, not the last value.
- **Reporting, once a second and on a change.** Sensors not heard for `sens_timeout` seconds are
  dropped; the strongest `BLESNS_MAX_SENSORS` (6) are written to the per-sensor arrays, ordered
  by address so each keeps its place while the same ones stay in range (`blesensel.select()`).
  A value a sensor does not send is NaN, or `BLESNS_BATT_NONE` (255) for the battery level.
  `sens_age` moves in ten-second steps, so the set does not change on every poll. It is a uint8,
  so `sens_timeout` goes to 250 seconds at most (its spec's range; the node takes a larger value
  as 250), and no reported sensor's age reaches a cap: each is the real one, rounded down to ten seconds.
- **Keeping the listen.** Each pass compares `listen_en` with `nodescale.ble.listening()`, what
  the coprocessor runs as the core last saw it (the core asks every 2 seconds while a listen is
  wanted or runs, or a listen or a stop failed and no look has succeeded since). While they
  differ it sends the listen, or the stop: at once the first time, then every 2 seconds. When
  `listen_en` changes it sends once even while they agree, so the core holds what is wanted: a
  listen whose stop never landed still reads as listening, and the core would stop it, and a
  refused listen reads as not listening, and the core would go on looking for it. A call that
  raises `OSError` may not have reached the core (its event queue was full), which may then hold
  the old listen and never look again; so the same call is sent again every 2 seconds until one
  returns, five in a row at most once the two agree, as a coprocessor that refuses every call
  would otherwise be asked for good. A call's error is otherwise not acted on, since the
  next pass reads what happened; so a coprocessor that restarted, a request whose answer was
  lost, a listen the coprocessor dropped when its scanner stopped and a link that was down for a
  while all end with the listen running again, or stopped, as `listen_en` asks.
- **Alarms.** `BLESNS_ALM_LISTEN_FAULT` (0) is active while `listen_en` is on and listening has
  been off for 10 seconds (the coprocessor refuses the listen, as one too old to know the request
  does, or does not answer, or the link to it is down). It clears on the pass listening is on,
  and clearing `listen_en` clears it; listening off is never a fault. `BLESNS_ALM_OVERFLOW` (1)
  is active while more sensors are in range than the set reports. Both outlive a restart of the
  application, which starts from them, so one whose condition has gone clears.
- **Why six.** The `envsensor` role carries `envsns`, `tagctl` and `blesns` in one poll reply,
  whose worst case must fit 1024 bytes; six sensors keep it under 90 % of that.

| Key | Property | Type | Access | Default | Meaning |
|---|---|---|---|---|---|
| 1 | `listen_en` | bool | RW_NV | `True` | listen for BLE sensors |
| 2 | `sens_timeout` | uint16 | RW_NV | 180 | seconds not heard before a sensor is dropped, 10 to 250 |
| 3 | `rssi_thresh` | int32 | RW_NV | -90 | the weakest signal in range, dBm |
| 8 | `sens_count` | uint8 | RO | 0 | sensors reported; every array's length |
| 12-15 | `alarm`, `alarms_active`, `alarms_rtn`, `alarms_ack` | | | | the alarm quartet, as `envsns`'s |
| 16 | `sens_addr` | uint64[6] | RO | | each sensor's address, as `tagctl` carries a tag's |
| 17 | `sens_temp` | float[6] | RO, deadband 0.1 | | temperature, C |
| 18 | `sens_hum` | float[6] | RO, deadband 1.0 | | relative humidity, % |
| 19 | `sens_batt` | uint8[6] | RO | | battery level, %; 255 when not sent |
| 20 | `sens_volt` | float[6] | RO, deadband 0.1 | | battery voltage, V |
| 21 | `sens_rssi` | float[6] | RO, deadband 1.0 | | the strongest report of the last window it was heard in, dBm |
| 22 | `sens_age` | uint8[6] | RO | | seconds since heard, in ten-second steps, at most `sens_timeout` |

The three settings persist at `0x4101` to `0x4103`.

### 2.7 Its console commands

| Command | Reply |
|---|---|
| `env` | the last reading, `sensor_ok`, `alarms_active` and the network: `T=22.41 C RH=45.10 % ok=True alarms=0x0 net=thread up registered` |
| `tags` | `tag_count`, the scan setting applied, and the BLE window counts from `nodescale.ble.stats()` |
| `blesens` | `sens_count`, the listen setting applied, and a line for each sensor in the table: its address, last reading, RSSI and readings counted |

They answer on the USB console and over the mesh's `cmd`.

### 2.8 What must not change

- The property keys, the alarm bit numbers and the feature key 64 (section 3.2 says how a
  *feature set* may change).
- `sensor_ok` means "the sensor answered on this sample". The gateway raises the board-absent
  alarm from bit 4, and the UI labels `sensor_ok` "Temp/humidity sensor responding".
- The application writes no `RW` or `RW_NV` property, and never `alarms_rtn` or `alarm` directly.

## 3. The `envsns` *feature set*

| Key | Property | Type | Access | Default | Meaning |
|---|---|---|---|---|---|
| 1 | `air_temp` | float | RO, deadband 1.0 | NaN | air temperature, degrees C; NaN when not read |
| 2 | `humidity` | float | RO, deadband 1.0 | NaN | relative humidity, %; NaN when not read |
| 3 | `sensor_ok` | bool | RO | `False` | the sensor answered on this sample |
| 4 | `sample_interval` | uint16 | RW_NV | 10 | seconds between samples (0 counts as 1) |
| 5 | `heater_en` | bool | RW_NV | `False` | pulse the on-chip heater after each sample |
| 6 | `temp_high` | float | RW_NV | 60.0 | high-temperature threshold, C |
| 7 | `temp_low` | float | RW_NV | -20.0 | low-temperature threshold, C |
| 8 | `hum_high` | float | RW_NV | 85.0 | high-humidity threshold, % |
| 9 | `hum_low` | float | RW_NV | 15.0 | low-humidity threshold, % |
| 10 | `alarm_hyst` | float | RW_NV | 2.0 | the return-to-normal band for all four thresholds |
| 20 | `alarm` | uint8 | RO | `NO_ALARM` | overall alarm state (`alarm_state_t`) |
| 21 | `alarms_active` | uint64 | RO | 0 | bits of the alarms active |
| 22 | `alarms_rtn` | uint64 | RO | 0 | bits returned to normal, awaiting acknowledgement |
| 23 | `alarms_ack` | uint64 | RW | 0 | the gateway's acknowledgement; the core applies it |

`alarm_hyst` is the on-device return-to-normal band, a separate thing from the report deadband.

### 3.1 What is open

The **threshold defaults** (`temp_high`, `temp_low`, `hum_high`, `hum_low`, `alarm_hyst`) are
placeholders suited to a warehouse demo, set in `packs/demo/features_demo.py`; a deployment with a
different environment changes them. Changing one is an `init_value` edit (keys are unaffected), plus
the same default in the mock node so the mock fleet matches. A node keeps whatever the gateway
has written; a default applies only where the gateway has written nothing.

Settled: the board is the MIKROE-4496 (Temp&Hum 15), an SHT40 with temperature and humidity and
no pressure; the heater is kept (2.3); the deadband is `DEADBAND_1_0` for both readings.

### 3.2 How the *feature set* may change

The general rules are [AppGuide.md 3.7](AppGuide.md#37-rules-for-changing-a-feature-set). For
`envsns`:

- **Pressure**, should the demo move to a BME280-class board: append `pressure` at key 11
  (`PropType.FLOAT`, `READ`, `DEADBAND_1_0`, init NaN), the next free key. Pressure alarms, only if
  wanted: `press_high`/`press_low` `RW_NV` thresholds at keys 12 and 13, and bits 5 and 6
  appended to `ENVSNS_ALARM_ENUM`. Never renumber the alarm block (20 to 23) or existing bits.
- **Dropping `heater_en`** means tombstoning key 5, not deleting it.
- **Another deadband** is one of the existing modes; a new width is a core change.
- **The gateway's follow-ups** for an `envsns` change: `ENVSNS_ALARM_TYPE_MAP` in the demo
  pack's `gateway/gateway-server/src/packs/demo/alarms.py` (a type per bit; the tier comes from
  the spec; see also `tests/unit/packs/demo/test_envsns_alarm_classification.py`); the labels and
  severities in `packs/demo/demo.spec.json` (the fragment beside it reads it, and the app's
  `packs/demo/apps/envsensor/spec.json` is a link to it), for any property or bit change;
  the demo web app's alarm wording,
  `packs/demo/web/src/env-sensor/env-sensor-alarm-wording.ts`, for a new threshold
  bit; and `git grep` the name under `gateway/` for the mock node, the demo scenario,
  the demo web app's trend card and the golden corpus.

## 4. NV

The seven `RW_NV` properties persist in the core's extended NV layout at `(64 << 8) | key`:
`0x4004` (`sample_interval`) to `0x400A` (`alarm_hyst`), clear of the core's own records at
`0xF000` and, on Thread, of OpenThread's settings at `0x20000`
([AppGuide.md 4.2](AppGuide.md#42-the-nv-layout)). They are restored when the application
registers the *feature set*, so a rebooted node samples with the gateway's configuration from its first
sample.

The application keeps nothing in `/data`.

## 5. The Thread uplink (`thrdnet`)

The core's, not the application's: [AppGuide.md 3.9](AppGuide.md#39-the-cores-own-feature-sets).

## 6. Testing

| What | How | Covers |
|---|---|---|
| The alarm rules, the tag selection, the BLE sensors | `python3 -m pytest firmware/python/tests` | thresholds, hysteresis, board-absent, tag range, timeout, ranking and overflow; BTHome decoding (the coin-cell tag's frame, a reading without temperature, a negative temperature, the format's own example, encrypted, truncated) and the sensor table (one count per packet id, range, timeout, address order, overflow) |
| The application on the SDK's fakes | `firmware/python/sdk/tests/test_envsensor_on_fakes.py` | `main.py` unchanged: a sample and an alarm cycle, a gateway write, the BTHome tag's reading landing in `blesns` once |
| The application on a board | `cd firmware/python/bench && python3 install_app.py envsensor --apps ../../../packs/demo/apps --port PORT`, then `env`, `dm envsns` and `dm envsns <prop> <value>` at the node's console | thresholds moved around the room's reading through gateway-style writes: an alarm raised within seconds, returned to normal, acknowledged; an alarm kept across `app restart`; the heater warming the next reading |
| Without the sensor | `install_app.py envsensor --apps ../../../packs/demo/apps --port PORT --substitute sht4x.py=sht4x_sim.py` | the application unchanged, on drifting simulated readings (a 20-minute cycle around 22 C and 45 %RH) |
| The gateway side | the mock node, run by the demo's mock fleet (`demo_default.yaml`, `demo.yaml`); `gateway/gateway-server/tests/unit/simulation/mock/nodes/test_envsensor_node.py` | the gateway, scenarios and web app, with no node |

None of these covers the radio or antenna; the I2C timing, CRC and heater are covered only on the
board.

## 7. Hardware

- The sensor is a Sensirion SHT40 at I2C address 0x44: temperature and humidity, no pressure. The
  application reaches it on the I2C bus the `board` module names for the sensor socket.
- A node that measures no battery reports `batSoc` in its `pwr` *feature set* as
  `PWR_BATSOC_NOT_MEASURED` (0xFF), so the gateway shows no battery and raises no low-battery
  alarm.

### On the reference implementation

- The node is a WP2: an FG25 that runs the core and the application, and an MG24 coprocessor that
  serves Thread and BLE.
- The sensor is a MIKROE-4496 click (Temp&Hum 15) in the mikroBUS socket.
- The sensor bus is I2C0 on the FG25 (SCL PC09, SDA PC10), shared by the mikroBUS socket and the
  Qwiic connector, with the board's 10 kOhm pull-ups. The SHT40 runs at 392 kHz when asked for
  400 kHz. The MG24 leaves all twelve mikroBUS pins disabled.
- A standalone WP2 is USB-C powered and measures no battery.
- The MG24's antenna switch: PA00 high selects the on-board F-antenna, low the J6 U.FL
  (`wp2_mg24_app/board/antenna_config.h`).

Board facts in full are [ports/wp2/WP2Hardware.md](../../../ports/wp2/WP2Hardware.md).
