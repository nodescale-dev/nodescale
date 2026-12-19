# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The BLE sensors an environmental-sensor mock node hears, reported in ``blesns``.

Mirrors the envsensor application's ``blesens.py`` (firmware/python/lib/): the
node listens for BTHome v2 sensors and reports the strongest in range,
ordered by address, with each one's readings. The mock's sensors are three
made-up ones near the node: a coin-cell temperature tag, a temperature and
humidity sensor, and a second temperature tag farther off. Their readings
drift gently, their batteries fall slowly, and the signal jitters a few dB.

It draws from a named stream of its own (``sim_stream``), so adding it to a
node never shifts the readings any other mock value draws.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

from src.mesh.feature_data import create_feature_data
from src.simulation.sim_random import sim_stream

#: blesns.BLESNS_BATT_NONE: a sensor that sends no battery level.
BATT_NONE = 255
#: blesns.BLESNS_MAX_SENSORS.
MAX_SENSORS = 6
#: blesns.BLESNS_AGE_STEP_S, and the seconds the mock counts a poll as.
AGE_STEP_S = 10
#: A sensor sends a reading every this many polls (a minute at AGE_STEP_S a poll).
READING_POLLS = 6
#: blesns alarm bits (BLESNS_ALARM_ENUM).
ALM_LISTEN_FAULT = 0
ALM_OVERFLOW = 1

_ALARM_STATE_NO_ALARM = 0
_ALARM_STATE_ALARM = 1
_ALARM_STATE_RETURNED_TO_NORMAL = 3

#: The settings a write may change, with the type each is held as.
WRITABLE_SETTINGS: dict[str, type] = {"listen_en": bool, "sens_timeout": int, "rssi_thresh": int}


@dataclass
class SimBleSensor:
    """One simulated BTHome sensor: a drifting reading and a falling battery."""

    mac: int
    temp_base: float
    rssi_base: float
    hum_base: float | None = None
    battery_pct: float = 90.0
    volts: float | None = 2.95
    temp: float = 0.0
    hum: float | None = None
    rssi: float = 0.0
    #: Polls since its last reading; it sends a new one every READING_POLLS.
    since: int = 0


def default_sensors(device_id: str) -> list[SimBleSensor]:
    """Three sensors near a node, their addresses made from its id so two nodes hear different ones.

    The addresses are random static ones (top two bits set), as a battery
    sensor often uses, so none names a real vendor.
    """
    tail = sum(device_id.encode()) & 0xFF
    base = 0xC24E5A000000 | tail << 8
    return [
        SimBleSensor(mac=base | 0x11, temp_base=23.1, rssi_base=-58.0, battery_pct=90.0, volts=2.95),
        SimBleSensor(mac=base | 0x22, temp_base=21.4, rssi_base=-67.0, hum_base=48.0, battery_pct=76.0, volts=None),
        SimBleSensor(mac=base | 0x33, temp_base=4.2, rssi_base=-79.0, battery_pct=54.0, volts=2.81),
    ]


class BleSensorListener:
    """A node's BLE sensor listener: its settings, its sensors and its ``blesns`` report."""

    def __init__(self, device_id: str, sensors: list[SimBleSensor] | None = None) -> None:
        self.listen_en = True
        self.sens_timeout = 180
        self.rssi_thresh = -90
        self.sensors = default_sensors(device_id) if sensors is None else sensors
        self._rng = sim_stream(f"ble_sensors:{device_id}")
        self._alarms_rtn = 0
        self._previous_active = 0
        self.listen_fault = False
        for i, s in enumerate(self.sensors):
            s.temp, s.hum, s.rssi = s.temp_base, s.hum_base, s.rssi_base
            s.since = i * 2   # staggered, so the sensors do not all send at once

    def step(self) -> None:
        """One poll: each sensor whose turn it is sends a new reading near its base, its battery a little lower."""
        for s in self.sensors:
            s.since += 1
            if s.since < READING_POLLS:
                continue
            s.since = 0
            s.temp = round(s.temp_base + self._rng.uniform(-0.3, 0.3), 2)
            if s.hum_base is not None:
                s.hum = round(min(100.0, max(0.0, s.hum_base + self._rng.uniform(-1.5, 1.5))), 2)
            s.rssi = round(s.rssi_base + self._rng.uniform(-3.0, 3.0))
            s.battery_pct = max(0.0, s.battery_pct - 0.02)
            if s.volts is not None:
                s.volts = round(max(2.0, s.volts - 0.0005), 4)

    def in_range(self) -> list[SimBleSensor]:
        """The sensors reported: at or above the threshold, the strongest MAX_SENSORS, by address."""
        if not self.listen_en or self.listen_fault:
            return []
        heard = sorted((s for s in self.sensors if s.rssi >= self.rssi_thresh), key=lambda s: -s.rssi)
        return sorted(heard[:MAX_SENSORS], key=lambda s: s.mac)

    def to_blesns_dict(self) -> dict[str, Any]:
        """The ``blesns`` feature set as the node reports it."""
        self.step()
        chosen = self.in_range()
        heard = [s for s in self.sensors if s.rssi >= self.rssi_thresh] if self.listen_en else []
        active = (1 << ALM_LISTEN_FAULT if self.listen_fault else 0) | (
            1 << ALM_OVERFLOW if len(heard) > MAX_SENSORS else 0
        )
        self._alarms_rtn |= self._previous_active & ~active
        self._alarms_rtn &= ~active
        self._previous_active = active

        data = create_feature_data("blesns")
        data["listen_en"] = self.listen_en
        data["sens_timeout"] = self.sens_timeout
        data["rssi_thresh"] = self.rssi_thresh
        data["sens_count"] = len(chosen)
        data["sens_addr"] = [s.mac for s in chosen]
        data["sens_temp"] = [s.temp for s in chosen]
        data["sens_hum"] = [s.hum if s.hum is not None else float("nan") for s in chosen]
        data["sens_batt"] = [round(s.battery_pct) for s in chosen]
        data["sens_volt"] = [s.volts if s.volts is not None else float("nan") for s in chosen]
        data["sens_rssi"] = [float(s.rssi) for s in chosen]
        data["sens_age"] = [min(250, s.since * AGE_STEP_S) for s in chosen]
        if active:
            data["alarm"] = _ALARM_STATE_ALARM
        elif self._alarms_rtn:
            data["alarm"] = _ALARM_STATE_RETURNED_TO_NORMAL
        else:
            data["alarm"] = _ALARM_STATE_NO_ALARM
        data["alarms_active"] = active
        data["alarms_rtn"] = self._alarms_rtn
        data["alarms_ack"] = 0
        return data

    def process_desired(self, props: dict[str, Any]) -> None:
        """Apply the gateway's writes to the set: its settings, and the ack of returned-to-normal bits."""
        for name, cast in WRITABLE_SETTINGS.items():
            value = props.get(name)
            if isinstance(value, int | float):
                setattr(self, name, cast(value))
        if "alarms_ack" in props:
            self._alarms_rtn &= ~int(props["alarms_ack"])
