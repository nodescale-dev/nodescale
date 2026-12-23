# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The reference application's main.py, unchanged, on the laptop fakes: one sample-and-alarm cycle.

The SHT40 is a model on the I2C bus that answers the driver's measure command with the
temperature and humidity the test sets, CRCs and all, so the real driver (``lib/sht4x.py``) runs.
"""

import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "src"))

from nodescale_sdk.testing import Node  # noqa: E402

ENVSENSOR = os.path.join(os.path.dirname(os.path.dirname(HERE)), "..", "..", "packs", "demo", "apps", "envsensor")
TEMP_HIGH, BRD_ABSENT = 0, 4   # envsns's alarm ids (envalarms.py)


def crc8(data):
    crc = 0xFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x31) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


class SHT40:
    """The sensor's answer to a measurement: two words, each with its CRC."""

    def __init__(self, temp=22.0, humidity=45.0):
        self.temp, self.humidity = temp, humidity

    def write(self, data):
        pass

    def read(self, n):
        t = round((self.temp + 45) * 65535 / 175).to_bytes(2, "big")
        h = round((self.humidity + 6) * 65535 / 125).to_bytes(2, "big")
        return (t + bytes([crc8(t)]) + h + bytes([crc8(h)]))[:n]


@pytest.fixture
def node():
    n = Node(ENVSENSOR)
    yield n
    n.close()


def test_a_sample_then_an_alarm_raised_cleared_and_acknowledged(node):
    sensor = SHT40()
    node.attach_i2c(0, 0x44, sensor)
    node.start()
    node.run_for(15)
    assert node.read("envsns", "air_temp") == pytest.approx(22.0, abs=0.01)
    assert node.read("envsns", "humidity") == pytest.approx(45.0, abs=0.01)
    assert node.read("envsns", "sensor_ok") is True
    assert node.alarms("envsns") == (set(), set(), 0)

    sensor.temp = 80.0
    node.run_for(15)
    assert node.alarms("envsns") == ({TEMP_HIGH}, set(), 1)

    sensor.temp = 20.0
    node.run_for(15)
    assert node.alarms("envsns") == (set(), {TEMP_HIGH}, 3)

    node.ack("envsns", TEMP_HIGH)
    node.run_for(1)
    assert node.alarms("envsns") == (set(), set(), 0)
    assert node.errors == []


def test_a_gateway_write_wakes_it_to_sample_at_once(node):
    sensor = SHT40()
    node.attach_i2c(0, 0x44, sensor)
    node.start()
    node.run_for(1)
    sensor.temp = 25.0
    node.write("envsns", "temp_high", 30.0)
    node.run_for(0.5)
    assert node.read("envsns", "air_temp") == pytest.approx(25.0, abs=0.01)


def test_no_sensor_raises_board_absent(node):
    node.start()
    node.run_for(15)
    active, _, state = node.alarms("envsns")
    assert BRD_ABSENT in active and state == 1
    assert node.read("envsns", "sensor_ok") is False


def test_it_reports_the_bthome_sensors_it_hears(node):
    """A coin-cell tag's reading, sent twice under one packet id, lands in blesns once."""
    node.attach_i2c(0, 0x44, SHT40())
    node.start()
    node.run_for(1)
    assert node.ble_listen["uuids"] == (0xFCD2,)
    tag = (bytes([1, 2, 3, 4, 5, 6]), 0xFCD2, 1, -62, -60, bytes.fromhex("40 00 07 01 5A 02 0A 09 0C 86 0B"))
    other = (bytes([9, 9, 9, 9, 9, 9]), 0x181A, 1, -50, -50, b"")
    node.service_data((tag, other))
    node.service_data((tag,))
    node.run_for(2)
    assert node.read("blesns", "sens_addr") == [0x060504030201]
    assert node.read("blesns", "sens_temp") == [pytest.approx(23.14, abs=0.001)]
    assert node.read("blesns", "sens_batt") == [90]
    assert node.read("blesns", "sens_volt") == [pytest.approx(2.95, abs=0.001)]
    assert node.read("blesns", "sens_rssi") == [-60.0]
    assert "n=1" in node.cli("blesens")
    node.write("blesns", "listen_en", False)
    node.run_for(2)
    assert node.ble_listen is None
    assert node.read("blesns", "sens_addr") == []
    assert node.errors == []


def test_a_listen_the_coprocessor_never_accepts_raises_the_fault(node):
    node.attach_i2c(0, 0x44, SHT40())
    node.ble_accepts = False
    node.start()
    node.run_for(5)
    assert 0 not in node.alarms("blesns")[0]   # within the fault time
    node.run_for(10)
    assert 0 in node.alarms("blesns")[0]       # BLESNS_ALM_LISTEN_FAULT
    node.ble_accepts = True
    node.run_for(3)                            # the next resend, accepted
    assert 0 not in node.alarms("blesns")[0]
    assert "listening=True" in node.cli("blesens")
    assert node.errors == []


def test_a_coprocessor_restart_is_listened_again(node):
    node.attach_i2c(0, 0x44, SHT40())
    node.start()
    node.run_for(2)
    listen = node.ble_listen
    assert listen is not None
    node.ble_listen = None                     # the coprocessor restarted and forgot it
    node.run_for(2)
    assert node.ble_listen == listen
    assert 0 not in node.alarms("blesns")[0]
    assert node.errors == []


def test_a_listen_the_scanner_drops_is_listened_again(node):
    """A scan whose scanner does not start again drops the listen; once it starts, the
    application listens again, well within the fault time."""
    node.attach_i2c(0, 0x44, SHT40())
    node.start()
    node.run_for(2)
    listen = node.ble_listen
    node.ble_scanner = False
    node.load("blesens").ble.scan(False)       # the scanner does not start again
    assert node.ble_listen is None
    node.run_for(3)
    assert node.ble_listen is None             # refused: E_STATE
    node.ble_scanner = True
    node.run_for(3)                            # the next resend
    assert node.ble_listen == listen
    assert 0 not in node.alarms("blesns")[0]
    assert node.errors == []


def test_its_console_command_and_the_network(node):
    node.attach_i2c(0, 0x44, SHT40())
    node.start()
    node.run_for(15)
    assert node.cli("env").startswith("T=22.00 C RH=45.00 %")
    node.net_down()
    node.run_for(1)
    node.net_up()
    node.run_for(1)
    assert [text for _, text in node.logs[-2:]] == [
        "py: envsensor: wisun down", "py: envsensor: wisun up (rejoined), registered"]
