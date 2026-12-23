# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# blesens: the blesns set's BLE half (firmware/python/docs/EnvSensor.md 2.6).
# While the gateway has blesns.listen_en set, listens for BTHome v2 service
# data (UUID 0xFCD2) and reports the strongest sensors in range with their
# readings. The core does not run it: it stops with the application. An
# application lists "blesens.py", "blesensel.py" and "bthome.py" in app.json's
# "lib", imports blesens (which registers blesns) and runs blesens.run() as an
# asyncio task.
from micropython import const
import asyncio
from time import ticks_add, ticks_diff, ticks_ms
from nodescale import ble, dm
from nodescale_features import blesns
import blesensel
import bthome

_WINDOW_MS = const(1000)
_DUTY = const(25)               # percent of the radio's time; the rest stays the mesh's
_POLL_MS = const(250)           # how soon a window or a write is acted on
_PERIOD_MS = const(1000)        # and the pass without one
# How long listening may stay off while listen_en is on before it is the fault.
_FAULT_MS = const(10000)
# How long after a listen or a stop it is sent again while listening() still
# differs from listen_en, or after a call that raised OSError. The core looks
# at the coprocessor every 2 s while a listen is wanted or runs, or a call was
# not answered OK, and a call waits 2 s at most, so by then listening() has
# caught up with what the last call did; a coprocessor that refuses the listen
# (one too old to know it) is asked every 2 s, not on every pass.
_RESEND_MS = const(2000)
# The calls in a row that raise OSError before one is no longer sent again
# while the two agree: a coprocessor that refuses every call would otherwise be
# asked, and looked at, for good.
_TRIES = const(5)

dm.register(blesns)
seen = {}
wished = False          # listen_en on the last pass; the VM starts with no listen (the core stopped it)
tries = 0               # the calls in a row that raised OSError, so may not have reached the core
sent_for = None         # what the last listen or stop sent asked for; None: none since they agreed
sent_at = 0             # when it was sent
off_since = None        # since when listening has been off with listen_en on
# The set outlives a VM restart, and so do its alarms: start from them, so a
# condition that has gone clears its alarm.
_active = dm.get(blesns, blesns.ALARMS_ACTIVE)
fault = bool(_active & (1 << blesns.BLESNS_ALM_LISTEN_FAULT))
overflow = bool(_active & (1 << blesns.BLESNS_ALM_OVERFLOW))
published_empty = False   # the last publish reported no sensors
# Set by a listen window or a gateway write; run() polls it, as tags.py does.
pending = True


def on_service_data(reports):
    global pending
    blesensel.heard(seen, reports, ticks_ms(), dm.get(blesns, blesns.RSSI_THRESH))
    pending = True


def written(s):
    global pending
    pending = True   # listen_en, the timeout or the threshold may have changed


def set_fault(on):
    global fault
    if on != fault:
        fault = on
        dm.alarm_set(blesns, blesns.BLESNS_ALM_LISTEN_FAULT, on)


def apply_listen():
    # Make the coprocessor's listen, ble.listening(), what listen_en asks.
    # listening() is what the core last saw the coprocessor run: it does not
    # keep a listen across a coprocessor restart, a call that fails may or may
    # not have been applied, and the coprocessor drops a listen its scanner
    # stops running, so each pass reads the state rather than trusting a call.
    # While the two differ, the listen or the stop is sent: at once the first
    # time, and again every _RESEND_MS. When listen_en changes, it is sent once
    # even if the two agree, so the core holds what is wanted: listening() may
    # be a stop that never landed, which the core's look would otherwise end
    # as unwanted, or a refused listen the core would otherwise keep looking
    # for. A call that raises OSError may not have reached the core (its event
    # queue full), which may then hold the old listen and never look again, so
    # that send is made again every _RESEND_MS until a call returns, _TRIES in a
    # row at most once the two agree. ValueError is an answer: the call did
    # reach the core, and the pass reads what happened. The fault alarm is
    # listen_en on and listening off for _FAULT_MS; it clears on the pass the
    # two agree, and listen_en off is never a fault.
    global wished, tries, sent_for, sent_at, off_since
    now = ticks_ms()
    want = bool(dm.get(blesns, blesns.LISTEN_EN))
    if not want:
        seen.clear()
    changed = want != wished
    wished = want
    if changed:
        tries = 0
    again = 0 < tries < _TRIES or ble.listening() != want
    if changed or (again and (want != sent_for or ticks_diff(now, sent_at) >= _RESEND_MS)):
        sent_for = want
        sent_at = now
        try:
            ble.listen((bthome.UUID,) if want else None, window_ms=_WINDOW_MS, duty=_DUTY)
            tries = 0
        except ValueError:
            tries = 0
        except OSError:
            tries += 1
    if not 0 < tries < _TRIES and ble.listening() == want:
        sent_for = None
        tries = 0
    if want and not ble.listening():
        if off_since is None:
            off_since = now
        if ticks_diff(now, off_since) >= _FAULT_MS:
            set_fault(True)
    else:
        off_since = None
        set_fault(False)


def publish():
    global overflow, published_empty
    if not seen and published_empty:
        return       # nothing in range, and that is what the gateway has
    cols, over = blesensel.select(seen, ticks_ms(), dm.get(blesns, blesns.SENS_TIMEOUT),
                                  blesns.BLESNS_MAX_SENSORS, blesns.BLESNS_AGE_STEP_S)
    published_empty = not cols[0]
    with dm.batch():
        for key, values in zip((blesns.SENS_ADDR, blesns.SENS_TEMP, blesns.SENS_HUM,
                                blesns.SENS_BATT, blesns.SENS_VOLT, blesns.SENS_RSSI,
                                blesns.SENS_AGE), cols):
            dm.set(blesns, key, values)
        if over != overflow:
            dm.alarm_set(blesns, blesns.BLESNS_ALM_OVERFLOW, over)
    overflow = over


async def run():
    global pending
    ble.on_service_data(on_service_data)
    dm.on_written(blesns, written)
    while True:
        pending = False
        apply_listen()
        publish()
        # A second, or sooner once a window or a write sets pending.
        waited = 0
        while not pending and waited < _PERIOD_MS:
            await asyncio.sleep_ms(_POLL_MS)
            waited += _POLL_MS


def show(line):
    out = ["sensors=%d listening=%s" % (dm.get(blesns, blesns.SENS_COUNT), ble.listening())]
    for mac, e in seen.items():
        out.append("%012x T=%.2f RH=%.1f batt=%d V=%.3f rssi=%d n=%d" % (
            mac, e[blesensel.TEMP], e[blesensel.HUM], e[blesensel.BATT], e[blesensel.VOLT],
            e[blesensel.RSSI], e[blesensel.READINGS]))
    return "\n".join(out)
