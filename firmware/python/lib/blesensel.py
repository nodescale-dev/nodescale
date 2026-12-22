# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Which BLE sensors the blesns set reports, and their readings
# (firmware/python/docs/EnvSensor.md 2.6). Plain Python, so the host tests run
# it as is; blesens.py feeds it from nodescale.ble's service data reports and
# writes what it chooses into the set. Times are time.ticks_ms(), compared
# with ticks_diff: a sensor older than its timeout is dropped each second,
# long before ticks' 2**29 ms of reach.
from time import ticks_diff
import bthome

NAN = float("nan")
BATT_NONE = 255     # blesns.BLESNS_BATT_NONE: the sensor sends no battery level
# The most sens_age (a uint8) holds, in seconds, and so the longest timeout
# select() keeps a sensor for: sens_timeout's spec stops a write above it, and a
# larger one is taken as this.
AGE_MAX = 250

# The most sensors seen holds: twice the six blesns reports, so overflow still
# shows, and the table stays small on the node.
SEEN_MAX = 12

# A sensor's entry in seen, a list updated in place.
RSSI = 0        # the strongest report of the last window it was heard in (dBm)
HEARD = 1       # ticks_ms it was last heard
PACKET = 2      # the packet id of its last reading, or None if it sends none
TEMP = 3        # its last reading, NaN or BATT_NONE where the reading had none
HUM = 4
BATT = 5
VOLT = 6
READINGS = 7    # readings counted, once per packet id


def mac_of(addr):
    """The advertiser's address as blesns carries it: the low 48 bits of a
    uint64, the address's last byte on top (as tagctl carries a tag's)."""
    mac = 0
    for byte in reversed(addr):
        mac = (mac << 8) | byte
    return mac


def _weakest(seen):
    weakest = None
    for m, e in seen.items():
        if weakest is None or e[RSSI] < seen[weakest][RSSI]:
            weakest = m
    return weakest


def heard(seen, reports, now_ms, thresh_dbm, cap=SEEN_MAX):
    """Fold one listen window into seen: {mac: entry}, at most cap sensors.

    reports   nodescale.ble's tuple of (addr, uuid, count, rssi_last,
              rssi_max, data) tuples, one per address and UUID heard
    A report whose strongest RSSI is below thresh_dbm is out of range, and
    one that is not BTHome v2 in the clear (bthome.decode()) is ignored. A
    sensor sends each reading more than once under one packet id: the
    reading is counted once, and every report keeps the sensor heard. With
    the table full, a new sensor stronger than the weakest replaces it, and a
    weaker one is left out (the strongest are what select() reports).
    """
    for addr, uuid, _, _, rssi_max, data in reports:
        if uuid != bthome.UUID or rssi_max < thresh_dbm:
            continue
        decoded = bthome.decode(data)
        if decoded is None:
            continue
        r = decoded[1]
        mac = mac_of(addr)
        e = seen.get(mac)
        if e is None:
            if len(seen) >= cap:
                weakest = _weakest(seen)
                if seen[weakest][RSSI] >= rssi_max:
                    continue
                del seen[weakest]
            e = seen[mac] = [rssi_max, now_ms, None, NAN, NAN, BATT_NONE, NAN, 0]
        e[RSSI] = rssi_max
        e[HEARD] = now_ms
        packet = r.get(bthome.PACKET_ID)
        if packet is not None and packet == e[PACKET] and e[READINGS]:
            continue        # the same reading again
        e[PACKET] = packet
        e[TEMP] = r.get(bthome.TEMPERATURE, NAN)
        e[HUM] = r.get(bthome.HUMIDITY, NAN)
        e[BATT] = r.get(bthome.BATTERY, BATT_NONE)
        e[VOLT] = r.get(bthome.VOLTAGE, NAN)
        e[READINGS] += 1


def age_s(now_ms, heard_ms, step_s):
    """Seconds since heard_ms, down to a multiple of step_s."""
    s = ticks_diff(now_ms, heard_ms) // 1000
    return s - s % step_s


def select(seen, now_ms, timeout_s, max_sensors, step_s):
    """Drop sensors not heard for timeout_s (at most AGE_MAX), and choose what
    to report.

    Returns (columns, overflow): the strongest max_sensors sensors, ordered
    by address so each keeps its place in the set's arrays while the same
    ones stay in range, as the tuple (addrs, temps, hums, batts, volts,
    rssis, ages) of lists; and whether more were in range than the set holds.
    """
    limit = min(timeout_s, AGE_MAX) * 1000
    for mac in [m for m, e in seen.items() if ticks_diff(now_ms, e[HEARD]) > limit]:
        del seen[mac]
    ranked = sorted(seen.items(), key=lambda kv: -kv[1][RSSI])
    chosen = sorted(ranked[:max_sensors], key=lambda kv: kv[0])
    entries = [e for _, e in chosen]
    columns = ([m for m, _ in chosen],
               [e[TEMP] for e in entries],
               [e[HUM] for e in entries],
               [e[BATT] for e in entries],
               [e[VOLT] for e in entries],
               [float(e[RSSI]) for e in entries],
               [age_s(now_ms, e[HEARD], step_s) for e in entries])
    return columns, len(ranked) > max_sensors
