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
import time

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


def test_the_age_steps_and_the_timeout_stops_where_it_can_show():
    """sens_age is a uint8: a timeout longer than AGE_MAX is taken as AGE_MAX,
    so no sensor's age is ever capped below the real one."""
    seen = {}
    blesensel.heard(seen, (report(),), 0, -90)
    assert select(seen, 9999)[0][6] == [0]
    assert select(seen, 25000)[0][6] == [20]
    assert select(seen, blesensel.AGE_MAX * 1000, timeout_s=3600)[0][6] == [blesensel.AGE_MAX]
    assert select(seen, blesensel.AGE_MAX * 1000 + 1, timeout_s=3600)[0][0] == []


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

EIO = OSError(5)          # the coprocessor refused it, or the link client's E_STATE or E_NO_SPACE
E_STATE = OSError(5)      # the coprocessor's E_STATE: its scanner did not start
ETIMEDOUT = OSError(110)


class FakeBle:
    """The core's listen as the application sees it, with the core's rules.

    ``coproc`` is whether the coprocessor runs a listen, and ``core`` what
    ``listening()`` reports: a call the coprocessor answers OK sets both, and
    ``look()`` (the core's ble_state, every 2 s on a node) sets ``core`` to
    ``coproc``. ``wanted`` is the listen the core holds, the last call's, and
    ``unsure`` is set by a call that fails and cleared by a look: ``look()``
    runs only under the core's rule (``wanted``, ``core`` or ``unsure``) and
    says whether it ran, and one that sees a listen run with none wanted sends
    the stop. A call that fails raises ``fail`` and leaves ``core`` as it
    was; it sets ``coproc`` only when ``applies`` (a request the coprocessor
    applied whose answer was lost). ``fail`` set to ``E_STATE`` is the
    coprocessor's E_STATE to a listen, whose scanner did not start: it drops
    the listen it ran. ``scanner_stops()`` is a scan whose scanner did not
    start again, which drops the listen too. ``restart()`` is a coprocessor
    restart: a new session, in which neither runs. ``lost`` set is a call
    that never reaches the core (its event queue full): it raises ``lost``
    and changes nothing.
    """

    def __init__(self):
        self.listens = []
        self.callback = None
        self.fail = None
        self.applies = False
        self.coproc = False
        self.core = False
        self.wanted = False
        self.unsure = False
        self.lost = None

    def listen(self, uuids, window_ms=1000, duty=25):
        self.listens.append(uuids)
        if self.lost is not None:
            raise self.lost
        self.wanted = bool(uuids)
        if self.fail is E_STATE:
            self.coproc = False
        if self.fail is not None:
            self.unsure = True
            if self.applies:
                self.coproc = bool(uuids)
            raise self.fail
        self.coproc = self.core = bool(uuids)

    def listening(self):
        return self.core

    def look(self):
        if not (self.wanted or self.core or self.unsure):
            return False
        self.core = self.coproc
        self.unsure = False
        if self.core and not self.wanted:   # the core's stop
            if self.fail is None or self.applies:
                self.coproc = False
            if self.fail is None:
                self.core = False
            else:
                self.unsure = True
        return True

    def scanner_stops(self):
        self.coproc = False

    def restart(self):
        self.coproc = self.core = self.unsure = False

    def on_service_data(self, callback):
        self.callback = callback


class Clock:
    def __init__(self):
        self.now = 1000

    def __call__(self):
        return self.now


@pytest.fixture
def clock(monkeypatch):
    clock = Clock()
    monkeypatch.setattr(time, "ticks_ms", clock)
    return clock


def load_blesens():
    sys.modules.pop("blesens", None)
    import blesens as mod  # noqa: E402
    return mod


@pytest.fixture
def blesens(clock):
    nodescale = fakes.install()
    nodescale.ble = FakeBle()
    sys.modules["nodescale.ble"] = nodescale.ble
    fakes.feature("blesns")
    yield load_blesens()
    sys.modules.pop("blesens", None)


def alarms():
    blesns = fakes.feature("blesns")
    return sys.modules["nodescale"].dm.get(blesns, blesns.ALARMS_ACTIVE)


def fault():
    return 1 << fakes.feature("blesns").BLESNS_ALM_LISTEN_FAULT


def overflow():
    return 1 << fakes.feature("blesns").BLESNS_ALM_OVERFLOW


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




@pytest.mark.parametrize("fail", [EIO, ETIMEDOUT, ValueError("the coprocessor refused the parameters")])
def test_a_listen_that_fails_is_sent_again_and_is_the_fault_only_once_off_too_long(blesens, clock, fail):
    """Suspended for the coprocessor's bootloader, its request table full, no
    answer, or refused: the call raises, and listening() stays false."""
    ble = sys.modules["nodescale"].ble
    ble.fail = fail
    blesens.apply_listen()            # the error does not end the task
    assert ble.listens == [(UUID,)] and not ble.core and alarms() == 0
    clock.now += blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert len(ble.listens) == 1 and alarms() == 0   # not again before the resend time
    clock.now += 1
    blesens.apply_listen()
    assert ble.listens == [(UUID,), (UUID,)] and alarms() == 0
    clock.now += blesens._FAULT_MS - blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert alarms() == 0
    clock.now += 1
    blesens.apply_listen()
    assert alarms() == fault()        # off for the fault time
    ble.fail = None
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert ble.core and alarms() == 0   # cleared on the pass it is on


def test_a_listen_that_lands_on_the_resend_is_no_fault(blesens, clock):
    ble = sys.modules["nodescale"].ble
    ble.fail = ETIMEDOUT
    blesens.apply_listen()
    ble.fail = None
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert ble.core and alarms() == 0


def test_a_listen_applied_with_its_answer_lost_is_seen_by_the_look(blesens, clock):
    ble = sys.modules["nodescale"].ble
    ble.fail, ble.applies = ETIMEDOUT, True
    blesens.apply_listen()
    assert ble.coproc and not ble.listening()   # it runs; the answer was lost
    ble.fail = None
    assert ble.look()
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()            # the call raised, so it goes again: harmless
    assert ble.listens == [(UUID,), (UUID,)] and ble.listening() and alarms() == 0


def test_listen_en_off_after_a_listen_whose_answer_was_lost(blesens, clock):
    """listen_en goes off before the look: listening() already agrees, but the
    stop goes at once, as listen_en changed."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail, ble.applies = ETIMEDOUT, True
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail, ble.applies = None, False
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None] and not ble.coproc and not ble.listening()
    assert ble.look() and not ble.look()   # the lost answer's one look, then none
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert len(ble.listens) == 2 and alarms() == 0


def test_listen_en_on_again_after_a_stop_whose_answer_was_lost(blesens, clock):
    """listen_en goes on again while listening() still shows the listen the
    lost stop ended: the listen goes at once, as listen_en changed. Refused,
    the look shows none, and off for the fault time is the fault."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail, ble.applies = ETIMEDOUT, True
    blesens.apply_listen()
    ble.fail, ble.applies = EIO, False   # and the coprocessor refuses what comes next
    nodescale.dm.write(blesns, blesns.LISTEN_EN, True)
    blesens.apply_listen()            # sent at once, though listening() is on
    assert ble.listens == [(UUID,), None, (UUID,)] and ble.listening() and not ble.coproc
    assert ble.look() and not ble.listening()
    blesens.apply_listen()            # the refused listen goes again after the resend time
    assert len(ble.listens) == 3
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert len(ble.listens) == 4
    clock.now += blesens._FAULT_MS - blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert alarms() == 0
    clock.now += 1
    blesens.apply_listen()
    assert alarms() == fault()
    ble.fail = None
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert ble.listening() and alarms() == 0


def test_e_state_to_a_listen_while_one_runs_is_listened_again(blesens, clock):
    """A listen applied with its answer lost is sent again before the look sees
    it run; the coprocessor's scanner does not start again for it, and its
    E_STATE drops the listen. The look shows none, and it is sent again."""
    ble = sys.modules["nodescale"].ble
    ble.fail, ble.applies = ETIMEDOUT, True
    blesens.apply_listen()
    assert ble.coproc and not ble.listening()
    ble.fail, ble.applies = E_STATE, False
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert len(ble.listens) == 2 and not ble.coproc and not ble.listening()
    ble.fail = None
    assert ble.look()
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert len(ble.listens) == 3 and ble.listening() and alarms() == 0


def test_a_scanner_that_does_not_restart_is_listened_again(blesens, clock):
    ble = sys.modules["nodescale"].ble
    blesens.apply_listen()
    ble.scanner_stops()
    assert ble.look()
    clock.now += 250
    blesens.apply_listen()
    assert ble.listens == [(UUID,), (UUID,)] and ble.listening() and alarms() == 0


def test_a_coprocessor_restart_is_listened_again_at_once(blesens, clock):
    ble = sys.modules["nodescale"].ble
    blesens.apply_listen()
    clock.now += 1000
    blesens.apply_listen()
    assert len(ble.listens) == 1      # on: nothing to send
    ble.restart()
    clock.now += 1000
    blesens.apply_listen()
    assert ble.listens == [(UUID,), (UUID,)] and ble.listening() and alarms() == 0


def test_a_coprocessor_restart_is_listened_again_once_the_link_is_up(blesens, clock):
    ble = sys.modules["nodescale"].ble
    blesens.apply_listen()
    ble.restart()
    ble.fail = EIO                    # the link is not up yet: the listen is refused
    blesens.apply_listen()
    assert ble.listens == [(UUID,), (UUID,)]
    ble.fail = None                   # the link is up
    clock.now += blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert len(ble.listens) == 2
    clock.now += 1
    blesens.apply_listen()            # within 2 s of the last try
    assert len(ble.listens) == 3 and ble.listening() and alarms() == 0


def test_a_coprocessor_restart_is_the_fault_only_if_listening_stays_off(blesens, clock):
    ble = sys.modules["nodescale"].ble
    blesens.apply_listen()
    ble.restart()
    ble.fail = EIO                    # the link is not back yet
    blesens.apply_listen()
    clock.now += blesens._FAULT_MS - 1
    blesens.apply_listen()
    assert alarms() == 0
    clock.now += 1
    blesens.apply_listen()
    assert alarms() == fault()
    ble.core = True                   # on, whatever made it so
    blesens.apply_listen()
    assert alarms() == 0


def test_a_stop_that_fails_is_sent_again(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail = ETIMEDOUT
    blesens.apply_listen()            # sent at once: listen_en changed
    assert ble.listens == [(UUID,), None] and ble.listening()
    clock.now += blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert len(ble.listens) == 2
    ble.fail = None
    clock.now += 1
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None, None] and not ble.listening() and not ble.coproc
    assert alarms() == 0


def test_a_stop_applied_with_its_answer_lost_is_seen_by_the_look(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail, ble.applies = ETIMEDOUT, True
    blesens.apply_listen()
    assert not ble.coproc and ble.listening()   # stopped; the answer was lost
    ble.fail = None
    assert ble.look()
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()            # the call raised, so it goes again: harmless
    assert ble.listens == [(UUID,), None, None] and not ble.listening()
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert len(ble.listens) == 3


def test_listen_off_is_never_the_fault(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail = EIO                    # the stop never lands
    for _ in range(5):
        blesens.apply_listen()
        clock.now += blesens._FAULT_MS
    assert ble.listening() and alarms() == 0


def test_listen_off_on_a_listener_that_refuses_sends_nothing(blesens):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.ble.fail = EIO
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    blesens.apply_listen()
    blesens.apply_listen()
    assert nodescale.ble.listens == []   # not listening, as asked
    assert alarms() == 0


def test_turning_listen_off_clears_the_fault(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.ble.fail = EIO
    blesens.apply_listen()
    clock.now += blesens._FAULT_MS
    blesens.apply_listen()
    assert alarms() == fault()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    blesens.apply_listen()
    assert alarms() == 0


def test_turning_listen_back_on_sends_at_once(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail = EIO
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, True)
    ble.fail = None
    clock.now += 1
    blesens.apply_listen()            # not held back by the resend time
    assert ble.listens == [(UUID,), None, (UUID,)] and ble.listening()


def test_listen_en_off_while_a_listen_is_refused_sends_the_stop(blesens, clock):
    """listening() already agrees, but the core still holds the refused listen
    as wanted, and would look at the coprocessor every 2 s for good: the stop
    ends that. Refused too, it raises, so it goes again every resend time
    until one returns, then no more."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail = EIO                    # a coprocessor too old to know the listen
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None] and not ble.wanted
    assert ble.look() and not ble.look()   # the refused stop's one look, then none
    clock.now += blesens._RESEND_MS
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None, None]
    ble.fail = None
    for _ in range(3):
        clock.now += blesens._RESEND_MS
        blesens.apply_listen()
    assert len(ble.listens) == 4 and alarms() == 0


def test_a_stop_the_coprocessor_always_refuses_is_not_sent_for_good(blesens, clock):
    """A coprocessor too old to know the request refuses the stop as well. Each
    refusal makes the core look once more, so the calls end after _TRIES, and
    the looks with them; turning listen_en on starts the count again."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail = EIO
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    looks = 0
    for _ in range(600):
        blesens.apply_listen()
        looks += ble.look()
        clock.now += 1000
    assert ble.listens == [(UUID,)] + [None] * blesens._TRIES
    assert looks == blesens._TRIES and not ble.look()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, True)
    blesens.apply_listen()
    assert ble.listens[-1] == (UUID,)
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    del ble.listens[:]
    for _ in range(60):
        blesens.apply_listen()
        clock.now += 1000
    assert ble.listens == [None] * blesens._TRIES


def test_a_stop_answered_with_valueerror_is_not_sent_again(blesens, clock):
    """ValueError is the coprocessor's answer, so the call reached the core."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail = EIO
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail = ValueError("refused")
    for _ in range(10):
        blesens.apply_listen()
        clock.now += blesens._RESEND_MS
    assert ble.listens == [(UUID,), None]


def test_a_stop_that_never_reaches_the_core_is_sent_again(blesens, clock):
    """listening() already agrees, and the core holds the refused listen as
    wanted. The stop listen_en asks for raises without reaching the core, which
    would then look for that listen for good: it goes again after the resend
    time, and once one returns the core wants none and stops looking."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    ble.fail = EIO                    # a coprocessor too old to know the listen
    blesens.apply_listen()
    assert ble.wanted and not ble.listening()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail, ble.lost = None, EIO    # the core's event queue is full
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None] and ble.wanted
    ble.lost = None
    clock.now += blesens._RESEND_MS - 1
    blesens.apply_listen()
    assert len(ble.listens) == 2      # not again before the resend time
    clock.now += 1
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None, None] and not ble.wanted
    assert ble.look() and not ble.look()   # the refused listen's one look, then none
    for _ in range(3):
        clock.now += blesens._RESEND_MS
        blesens.apply_listen()
    assert len(ble.listens) == 3 and alarms() == 0


def test_listen_en_on_again_after_a_stop_that_never_landed(blesens, clock):
    """listening() still shows the listen the stop did not end: the listen goes
    once all the same, so the core holds it as wanted and its look keeps it."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    ble = nodescale.ble
    blesens.apply_listen()
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    ble.fail = ETIMEDOUT              # never reaches the coprocessor
    blesens.apply_listen()
    assert ble.coproc and ble.listening()
    ble.fail = None
    nodescale.dm.write(blesns, blesns.LISTEN_EN, True)
    blesens.apply_listen()
    assert ble.listens == [(UUID,), None, (UUID,)] and ble.wanted
    assert ble.look() and ble.coproc and ble.listening() and alarms() == 0


def test_alarms_left_by_the_last_run_clear_once_their_condition_is_gone(blesens):
    """The set's alarms outlive a VM restart; the new run starts from them."""
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.dm.alarm_set(blesns, blesns.BLESNS_ALM_LISTEN_FAULT, True)
    nodescale.dm.alarm_set(blesns, blesns.BLESNS_ALM_OVERFLOW, True)
    restarted = load_blesens()
    assert restarted.fault and restarted.overflow
    restarted.apply_listen()
    assert nodescale.ble.listens == [(UUID,)]   # sent at once
    assert alarms() == overflow()     # on: the fault clears in the same pass
    restarted.publish()
    assert alarms() == 0              # in range: none


def test_a_fault_left_by_the_last_run_stays_while_listening_stays_off(blesens, clock):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.dm.alarm_set(blesns, blesns.BLESNS_ALM_LISTEN_FAULT, True)
    nodescale.ble.fail = EIO
    restarted = load_blesens()
    for _ in range(3):
        restarted.apply_listen()
        assert alarms() == fault()    # not cleared and raised again
        clock.now += blesens._FAULT_MS // 2


def test_a_fault_left_by_the_last_run_clears_when_listening_is_off(blesens):
    nodescale = sys.modules["nodescale"]
    blesns = fakes.feature("blesns")
    nodescale.dm.alarm_set(blesns, blesns.BLESNS_ALM_LISTEN_FAULT, True)
    nodescale.dm.write(blesns, blesns.LISTEN_EN, False)
    load_blesens().apply_listen()
    assert alarms() == 0


def test_run_registers_its_callback(blesens):
    async def go():
        task = asyncio.create_task(blesens.run())
        await asyncio.sleep(0.05)
        task.cancel()
    asyncio.run(go())
    assert sys.modules["nodescale"].ble.callback == blesens.on_service_data
