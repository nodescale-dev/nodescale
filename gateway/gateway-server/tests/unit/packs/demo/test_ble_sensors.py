# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The BLE sensors an environmental sensor hears (``blesns``): its view model, its alarm
catalog, and the mock node's simulated sensors.

The node reports up to six BTHome sensors, one per element of the set's arrays;
the view model turns each element into one sensor, the set's sentinels into
``None``. The mock node hears three made-up sensors and reports them through the
real codec, so the console shows them with no hardware.
"""

from __future__ import annotations

import asyncio
import math

import pytest

from src.mesh.features_desc import BLESNS_ALARM_ENUM, decode_message, get_registry
from src.packs.demo.alarms import blesns_alarm_catalog
from src.packs.demo.build_env_sensor_view_model import build_ble_sensors, build_env_sensor_view_model
from src.simulation.mock.nodes.ble_sensors import MAX_SENSORS, READING_POLLS, BleSensorListener, SimBleSensor
from src.simulation.mock.nodes.envsensor import EnvSensorNode

pytestmark = pytest.mark.unit

NAN = float("nan")


def test_each_element_is_one_sensor_and_the_sentinels_are_none() -> None:
    blesns = {
        "sens_count": 2,
        "sens_addr": ["c2:4e:5a:00:01:11", 0xC24E5A000122],
        "sens_temp": [23.14, 21.5],
        "sens_hum": [None, 48.0],
        "sens_batt": [90, 255],
        "sens_volt": [2.95, NAN],
        "sens_rssi": [-60.0, -71.0],
        "sens_age": [0, 20],
    }
    first, second = build_ble_sensors(blesns)
    assert first.address == "c2:4e:5a:00:01:11"
    assert (first.temperature, first.humidity, first.battery_pct, first.battery_volts) == (23.14, None, 90, 2.95)
    assert (first.rssi_dbm, first.age_s) == (-60, 0)
    assert second.address == "c2:4e:5a:00:01:22"
    assert (second.humidity, second.battery_pct, second.battery_volts, second.age_s) == (48.0, None, None, 20)


def test_a_short_array_leaves_the_reading_out() -> None:
    (sensor,) = build_ble_sensors({"sens_addr": [1], "sens_temp": []})
    assert sensor.address == "00:00:00:00:00:01"
    assert sensor.temperature is None


def test_a_node_without_the_set_has_no_sensors() -> None:
    assert build_env_sensor_view_model({}, None, None).ble_sensors == []
    assert build_ble_sensors({"sens_addr": None}) == []


def test_the_catalog_maps_every_bit_with_its_spec_severity() -> None:
    entry = blesns_alarm_catalog()
    assert set(entry.type_map) == {ev.value for ev in BLESNS_ALARM_ENUM.values}
    assert entry.severities == {0: "warning", 1: "info"}
    assert entry.count == 2


def test_only_the_listener_fault_is_a_failed_sensor() -> None:
    """Overflow needs no service and clears by itself: the application's own alarm, not a fault."""
    entry = blesns_alarm_catalog()
    assert entry.type_map == {0: "sensor_failure", 1: "app_alarm"}


def test_the_mock_node_reports_its_sensors_through_the_codec() -> None:
    node = EnvSensorNode("env-ble-1", drift=False)
    decoded = decode_message(asyncio.run(node.handle_fget(None, [])))
    blesns = decoded["blesns"]
    assert set(blesns) == {p.name for p in get_registry().features["blesns"].properties}
    assert blesns["sens_count"] == 3
    assert blesns["sens_addr"] == sorted(blesns["sens_addr"])
    sensors = build_ble_sensors(blesns)
    assert [s.humidity is not None for s in sensors] == [False, True, False]
    assert all(s.temperature is not None and s.battery_pct is not None and s.rssi_dbm for s in sensors)


def test_a_mock_node_without_ble_sensors_reports_no_set() -> None:
    node = EnvSensorNode("env-ble-2", ble_sensors=False)
    assert "blesns" not in node._generate_feature_data()


def test_the_mock_battery_falls_and_readings_come_once_a_minute() -> None:
    listener = BleSensorListener("env-ble-3")
    first = listener.to_blesns_dict()
    for _ in range(READING_POLLS * 10):
        last = listener.to_blesns_dict()
    assert last["sens_volt"][0] < first["sens_volt"][0]
    assert all(0 <= age <= 50 for age in last["sens_age"])
    assert math.isnan(last["sens_hum"][0])


def test_the_mock_honors_its_settings_and_overflow() -> None:
    # Ten dB apart, so a few dB of jitter never reorders them.
    sensors = [SimBleSensor(mac=i, temp_base=20.0, rssi_base=-40.0 - 10 * i) for i in range(MAX_SENSORS + 2)]
    listener = BleSensorListener("env-ble-4", sensors=sensors)
    listener.process_desired({"rssi_thresh": -120})
    data = listener.to_blesns_dict()
    assert data["sens_addr"] == list(range(MAX_SENSORS)) and data["alarms_active"] == 1 << 1
    listener.process_desired({"rssi_thresh": -65})
    data = listener.to_blesns_dict()
    assert data["sens_addr"] == [0, 1, 2] and data["alarms_active"] == 0 and data["alarms_rtn"] == 1 << 1
    listener.process_desired({"alarms_ack": 1 << 1, "listen_en": False})
    data = listener.to_blesns_dict()
    assert data["sens_count"] == 0 and data["alarms_rtn"] == 0 and data["listen_en"] is False
