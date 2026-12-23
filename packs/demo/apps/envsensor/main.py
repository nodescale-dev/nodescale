# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# envsensor: the demo's temperature and humidity node (firmware/python/docs/
# EnvSensor.md). Reads the SHT40 on the MIKROE-4496 click in the
# mikroBUS socket and reports it in the envsns set, with its threshold alarms;
# and reports BLE tags in the tagctl set and advertises its own beacon
# (tags.py), and the BTHome sensors it hears in the blesns set (blesens.py).
# It runs unchanged on any network: the network is the core's.
import asyncio
import board
import machine
from nodescale import cli, dm, net, sys
from nodescale_features import envsns
from sht4x import SHT4x
import blesens
import envalarms
import tags

NAN = float("nan")

dm.register(envsns)
sensor = SHT4x(machine.I2C(board.MB1_I2C, freq=400_000))
# The set outlives a VM restart, and so do its alarms.
active = dm.get(envsns, envsns.ALARMS_ACTIVE)
# Set by a gateway write. A ThreadSafeFlag, not an Event: the write's callback
# runs while asyncio is blocked waiting, and only a flag wakes that wait; an
# Event set there takes effect when the wait times out.
wake = asyncio.ThreadSafeFlag()
# The sensor's last read failed (its warning is logged once an episode).
missing = False


def limits():
    return (dm.get(envsns, envsns.TEMP_HIGH), dm.get(envsns, envsns.TEMP_LOW),
            dm.get(envsns, envsns.HUM_HIGH), dm.get(envsns, envsns.HUM_LOW),
            dm.get(envsns, envsns.ALARM_HYST))


def written(s):
    # The gateway re-sends a value until the node reports it back, so this
    # runs again for values it already has: all it does is sample now.
    wake.set()


def network(state, rejoined):
    # Once the gateway has the node's registration it polls again: give it a
    # fresh reading rather than the one from before the outage.
    sys.log(sys.INFO, "envsensor: %s %s%s%s", net.kind(), state,
            " (rejoined)" if rejoined else "", ", registered" if net.registered() else "")
    if net.registered():
        wake.set()


async def sample():
    global active, missing
    try:
        t, rh = await sensor.read()
        ok = True
    except OSError as e:
        t, rh = NAN, NAN
        ok = False
        # Once an episode, not every sample: a WARNING is also a record in the
        # node's log, which the gateway reads. A literal format, the value apart.
        if not missing:
            sys.log(sys.WARNING, "envsensor: the SHT40 did not answer (errno %d)", e.errno)
    missing = not ok
    now = envalarms.evaluate(active, ok, t, rh, limits())
    with dm.batch():
        dm.set(envsns, envsns.AIR_TEMP, t)
        dm.set(envsns, envsns.HUMIDITY, rh)
        dm.set(envsns, envsns.SENSOR_OK, ok)
        changed = now ^ active
        for bit in range(envalarms.BRD_ABSENT + 1):
            if changed & (1 << bit):
                dm.alarm_set(envsns, bit, bool(now & (1 << bit)))
    active = now
    if ok and dm.get(envsns, envsns.HEATER_EN):
        try:
            await sensor.heat()
        except OSError:
            pass   # the next sample reports the sensor


async def run():
    while True:
        await sample()
        try:
            await asyncio.wait_for(wake.wait(), max(1, dm.get(envsns, envsns.SAMPLE_INTERVAL)))
        except asyncio.TimeoutError:
            pass


def env(line):
    t, rh = sensor.last
    return "T=%.2f C RH=%.2f %% ok=%s alarms=%#x net=%s %s%s" % (
        t, rh, dm.get(envsns, envsns.SENSOR_OK), dm.get(envsns, envsns.ALARMS_ACTIVE),
        net.kind(), net.state(), " registered" if net.registered() else "")


async def main():
    asyncio.create_task(tags.run())
    asyncio.create_task(blesens.run())
    await run()


dm.on_written(envsns, written)
net.on_change(network)
cli.register("env", env, "envsensor: last reading and alarms")
cli.register("tags", tags.show, "envsensor: BLE tags in range")
cli.register("blesens", blesens.show, "envsensor: BLE sensors heard")
sys.ready()
asyncio.run(main())
