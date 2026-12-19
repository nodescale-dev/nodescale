# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# bthome: a decoder of BTHome v2 service data (bthome.io), the open format in
# which many BLE sensors broadcast their readings under the 16-bit service
# UUID 0xFCD2. Plain Python with no imports, so it runs as is on the node and
# under the host tests.
#
# The payload is what follows the UUID: a device information byte, then
# objects, each an object id and a little-endian value whose size the id
# fixes. decode() returns the readings this module knows by name and skips
# every other object it can size; it refuses an encrypted payload and any
# version but 2.

UUID = 0xFCD2

PACKET_ID = "packet_id"
BATTERY = "battery"          # %
TEMPERATURE = "temperature"  # C
HUMIDITY = "humidity"        # %RH
VOLTAGE = "voltage"          # V

_ENCRYPTED = 0x01
_VERSION_SHIFT = 5
_VERSION_2 = 2

# The size of each object id's value, for ids 0x00 to 0x67: one digit an id,
# 0 where the format defines no fixed size (an unassigned id, and text 0x53,
# raw 0x54 and command 0x3B, which carry their length; _size() reads them).
_SIZES = (b"1122332221332221"    # 0x00
          b"1122211111111111"    # 0x10
          b"1111111111111111"    # 0x20
          b"0000000000102242"    # 0x30
          b"2232221222234444"    # 0x40
          b"4220042111244222"    # 0x50
          b"12441121")           # 0x60
_DEVICE_SIZES = {0xF0: 2, 0xF1: 4, 0xF2: 3}

# id -> (name, signed, divisor) for the objects decode() reports: the value
# is the raw integer over the divisor, a float, or the integer itself where
# the divisor is 0. The first object of each name wins; a sensor that sends a
# second temperature sends it after the first.
_KNOWN = {
    0x00: (PACKET_ID, False, 0),
    0x01: (BATTERY, False, 0),
    0x02: (TEMPERATURE, True, 100),
    0x03: (HUMIDITY, False, 100),
    0x0C: (VOLTAGE, False, 1000),
    0x2E: (HUMIDITY, False, 1),
    0x45: (TEMPERATURE, True, 10),
    0x4A: (VOLTAGE, False, 10),
}


def _size(data, i, oid):
    """The bytes object @p oid's value takes at data[i:], or None if unknown."""
    if oid < len(_SIZES):
        n = _SIZES[oid] - 0x30
        if n:
            return n
        if oid in (0x53, 0x54):         # text, raw: a length byte, then the bytes
            return 1 + data[i] if i < len(data) else None
        if oid == 0x3B:                 # command: argument length (low 5 bits), opcode, arguments
            return 2 + (data[i] & 0x1F) if i < len(data) else None
        return None
    return _DEVICE_SIZES.get(oid)


def _value(data, i, size, signed):
    v = 0
    for k in range(size - 1, -1, -1):
        v = (v << 8) | data[i + k]
    if signed and v >= 1 << (8 * size - 1):
        v -= 1 << (8 * size)
    return v


def decode(data):
    """Decode one BTHome v2 service data payload (the bytes after the UUID).

    Returns (info, readings): the device information byte, and a dict of the
    readings named above that the payload carries, scaled to the units shown
    (packet id and battery as ints, the rest as floats). Returns None for an
    empty, encrypted or non-v2 payload. At an object id it cannot size, or a
    value cut short, it stops and returns what it has decoded so far.
    """
    if not data:
        return None
    info = data[0]
    if info & _ENCRYPTED or info >> _VERSION_SHIFT != _VERSION_2:
        return None
    readings = {}
    i = 1
    n = len(data)
    while i < n:
        oid = data[i]
        i += 1
        size = _size(data, i, oid)
        if size is None or i + size > n:
            break
        known = _KNOWN.get(oid)
        if known is not None and known[0] not in readings:
            name, signed, divisor = known
            v = _value(data, i, size, signed)
            readings[name] = v / divisor if divisor else v
        i += size
    return info, readings
