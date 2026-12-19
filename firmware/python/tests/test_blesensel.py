# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The BLE sensor table and selection (lib/blesensel.py), and the blesns set's
BLE half (lib/blesens.py) on the fakes, on the host:

    python3 -m pytest firmware/python/tests
"""

import asyncio
import math
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))
sys.path.insert(0, os.path.dirname(__file__))

import fakes  # noqa: E402
import pytest  # noqa: E402

fakes._micropython()     # time's ticks functions, as the node has them
import blesensel  # noqa: E402

UUID = 0xFCD2
ADDR = bytes([0x01, 0x02, 0x03, 0x04, 0x05, 0x06])
MAC = 0x060504030201
# The coin-cell tag's payload: packet 7, battery 90 %, 23.14 C, 2.950 V.
TAG = bytes.fromhex("40 00 07 01 5A 02 0A 09 0C 86 0B")


def report(rssi_max=-60, addr=ADDR, data=TAG, uuid=UUID):
    return (addr, uuid, 1, rssi_max - 2, rssi_max, data)


def payload(packet, temp_c=None, hum=None):
    out = bytes([0x40, 0x00, packet])
    if temp_c is not None:
        out += bytes([0x02]) + int(round(temp_c * 100)).to_bytes(2, "little", signed=True)
    if hum is not None:
        out += bytes([0x03]) + int(round(hum * 100)).to_bytes(2, "little")
    return out


def select(seen, now_ms=0, timeout_s=180, max_sensors=6, step_s=10):
    return blesensel.select(seen, now_ms, timeout_s, max_sensors, step_s)


def test_the_tag_is_reported_with_its_reading():
    seen = {}
    blesensel.heard(seen, (report(),), 1000, -90)
    (addrs, temps, hums, batts, volts, rssis, ages), over = select(seen, 1000)
    assert addrs == [MAC]
    assert temps == [23.14] and batts == [90] and volts == [2.95] and rssis == [-60.0] and ages == [0]
    assert math.isnan(hums[0])
    assert not over


def test_the_address_is_the_tags_last_byte_on_top():
    assert blesensel.mac_of(ADDR) == MAC


def test_a_reading_is_counted_once_per_packet_id():
    """The tag sends each reading twice under one packet id."""
    seen = {}
    blesensel.heard(seen, (report(),), 0, -90)
    blesensel.heard(seen, (report(-55),), 500, -90)
    assert seen[MAC][blesensel.READINGS] == 1
    assert seen[MAC][blesensel.RSSI] == -55 and seen[MAC][blesensel.HEARD] == 500
    blesensel.heard(seen, (report(data=payload(8, 23.5)),), 60000, -90)
    assert seen[MAC][blesensel.READINGS] == 2
    assert seen[MAC][blesensel.TEMP] == 23.5


def test_a_reading_without_temperature_leaves_none_behind():
    seen = {}
    blesensel.heard(seen, (report(),), 0, -90)
    blesensel.heard(seen, (report(data=bytes.fromhex("400008015A0C860B")),), 60000, -90)
    (_, temps, _, batts, _, _, _), _ = select(seen, 60000)
    assert math.isnan(temps[0]) and batts == [90]


def test_a_sensor_without_battery_reports_none():
    seen = {}
    blesensel.heard(seen, (report(data=payload(1, 21.0, 40.5)),), 0, -90)
    (_, temps, hums, batts, volts, _, _), _ = select(seen)
    assert temps == [21.0] and hums == [40.5] and batts == [blesensel.BATT_NONE]
    assert math.isnan(volts[0])


def test_below_the_threshold_is_out_of_range():
    seen = {}
    blesensel.heard(seen, (report(-95),), 0, -90)
    assert seen == {}


def test_other_uuids_and_encrypted_payloads_are_ignored():
    seen = {}
    blesensel.heard(seen, (report(uuid=0xFE95), report(data=bytes([0x41]) + TAG[1:])), 0, -90)
    assert seen == {}


def test_a_sensor_not_heard_for_the_timeout_is_dropped():
    seen = {}
    blesensel.heard(seen, (report(),), 1000, -90)
    assert select(seen, 181000)[0][0] == [MAC]
    assert select(seen, 181001)[0][0] == []
    assert seen == {}


def test_the_age_steps_and_caps():
    seen = {}
    blesensel.heard(seen, (report(),), 0, -90)
    assert select(seen, 9999)[0][6] == [0]
    assert select(seen, 25000)[0][6] == [20]
    assert select(seen, 900000, timeout_s=1000)[0][6] == [blesensel.AGE_MAX]


def test_the_strongest_are_reported_in_address_order_and_more_is_overflow():
    seen = {}
    window = tuple(report(-40 - i, bytes([9 - i, 0, 0, 0, 0, 0])) for i in range(8))
    blesensel.heard(seen, window, 0, -90)
    (addrs, _, _, _, _, rssis, _), over = select(seen)
    assert addrs == [4, 5, 6, 7, 8, 9]                  # the six strongest: addresses 9 down to 4
    assert rssis == [-45.0, -44.0, -43.0, -42.0, -41.0, -40.0]
    assert over
    assert not select({MAC: seen[9]})[1]


def test_seen_holds_at_most_its_cap_keeping_the_strongest():
    seen = {}
    window = tuple(report(-90 + i, bytes([i, 0, 0, 0, 0, 1])) for i in range(20))
    blesensel.heard(seen, window, 0, -100)
    assert len(seen) == blesensel.SEEN_MAX
    assert min(e[blesensel.RSSI] for e in seen.values()) == -90 + 20 - blesensel.SEEN_MAX
    blesensel.heard(seen, (report(-95, bytes([99, 0, 0, 0, 0, 1])),), 0, -100)    # weaker than all
    assert len(seen) == blesensel.SEEN_MAX and all(e[blesensel.RSSI] > -95 for e in seen.values())


# blesens.py on the fakes, with a stand-in for the listener nodescale.ble gives.

class FakeBle:
    def __init__(self):
        self.listens = []
        self.callback = None
        self.fail = False

    def listen(self, uuids, window_ms=1000, duty=25):
        if self.fail:
            raise OSError(110)
        self.listens.append(uuids)

    def on_service_data(self, callback):
        self.callback = callback


@pytest.fixture
def blesens():
    nodescale = fakes.install()
    nodescale.ble = FakeBle()
    sys.modules["nodescale.ble"] = nodescale.ble
    fakes.feature("blesns")
    sys.modules.pop("blesens", None)
    import blesens as mod  # noqa: E402
    yield mod
    sys.modules.pop("blesens", None)


def test_it_listens_for_bthome_and_reports_what_it_hears(blesens):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    blesens.apply_listen()
    assert nodescale.ble.listens == [(UUID,)]
    blesens.on_service_data((report(),))
    blesens.publish()
    assert nodescale.dm.get(blesns, blesns.SENS_ADDR) == [MAC]
    assert nodescale.dm.get(blesns, blesns.SENS_BATT) == [90]
    assert nodescale.dm.get(blesns, blesns.SENS_TEMP) == [23.14]


def test_clearing_listen_en_stops_and_forgets(blesens):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    blesens.apply_listen()
    blesens.on_service_data((report(),))
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    blesens.apply_listen()
    assert nodescale.ble.listens[-1] is None
    assert blesens.seen == {}


def test_a_listener_that_does_not_answer_raises_the_fault(blesens):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.ble.fail = True
    blesens.apply_listen()
    assert nodescale.dm.get(blesns, blesns.ALARMS_ACTIVE) == 1 << blesns.BLESNS_ALM_LISTEN_FAULT
    nodescale.ble.fail = False
    blesens.apply_listen()
    assert nodescale.dm.get(blesns, blesns.ALARMS_ACTIVE) == 0


def test_run_registers_its_callback(blesens):
    async def go():
        task = asyncio.create_task(blesens.run())
        await asyncio.sleep(0.05)
        task.cancel()
    asyncio.run(go())
    assert sys.modules["nodescale"].ble.callback == blesens.on_service_data
