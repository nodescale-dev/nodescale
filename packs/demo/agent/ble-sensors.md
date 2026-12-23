---
name: ble-sensors
summary: What an environment sensor node reports in its blesns set about the BLE sensors it hears nearby, its three settings, and its two alarms.
kind: guide
---
<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# The BLE sensors an environment sensor hears

A node running the reference application's `envsensor` also listens for small battery sensors
nearby that broadcast their readings over BLE in the open BTHome v2 format, and reports up to
six of them, the strongest in range, in the feature set `blesns`. The device view model
lists them under `envSensor.bleSensors`.

## What it reports

Each per-sensor property is an array with one element per sensor, all in the same order (by
address), `sens_count` long.

| Property | Meaning |
|---|---|
| `sens_count` | How many sensors are reported |
| `sens_addr` | Each sensor's BLE address |
| `sens_temp` | Temperature, °C; empty when the sensor sent none (a tag leaves it out when its reading is invalid) |
| `sens_hum` | Relative humidity, %RH; empty for a sensor that measures none |
| `sens_batt` | Battery level, %; 255 when the sensor sends none |
| `sens_volt` | Battery voltage, V; empty when the sensor sends none |
| `sens_rssi` | Signal strength the node hears it at, dBm |
| `sens_age` | Seconds since the node last heard it, in ten-second steps, at most `sens_timeout` |

A sensor typically sends a reading once a minute. A sensor whose battery level falls toward
zero needs a new cell; one whose signal is near `rssi_thresh` may come and go.

## Its settings

All are persistent: a write rides every poll until the node reports it back.

| Property | Meaning | Range |
|---|---|---|
| `listen_en` | Listen for BLE sensors; Off stops listening and empties the arrays | Off or On |
| `sens_timeout` | Seconds without hearing a sensor before it is dropped | 10 to 250 |
| `rssi_thresh` | The weakest signal, dBm, at which a sensor counts as in range | -120 to 0 |

## Its alarms

| Bit | Alarm | Severity | Means |
|---|---|---|---|
| 0 | BLE listener not answering | warning | listening is on, and the node's radio for BLE has not been listening for 10 seconds (it refuses the request, is not answering, or the node cannot reach it); the node checks the radio every 2 seconds and sends the request again every 2 seconds while it is not listening, and the alarm clears once the radio listens; turning listening on or off sends the request at once |
| 1 | More BLE sensors than reported | info | more than six sensors are in range; only the strongest six are reported |
