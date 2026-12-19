# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The BTHome v2 decoder (lib/bthome.py), on the host:

    python3 -m pytest firmware/python/tests
"""

import math
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "lib"))

import bthome  # noqa: E402

# A coin-cell temperature tag's whole advertisement: flags, the service data
# (length 0x0E, type 0x16, UUID D2 FC, then the payload) and its name.
TAG_ADV = bytes.fromhex("02 01 06 0E 16 D2 FC 40 00 07 01 5A 02 0A 09 0C 86 0B"
                        " 0B 09 46 69 72 69 61 20 54 65 6D 70")
TAG = bytes.fromhex("40 00 07 01 5A 02 0A 09 0C 86 0B")


def service_data(adv):
    """The payload after UUID 0xFCD2 in an advertisement's service data field."""
    i = 0
    while i < len(adv):
        n, kind = adv[i], adv[i + 1]
        if kind == 0x16 and adv[i + 2] | adv[i + 3] << 8 == bthome.UUID:
            return adv[i + 4:i + 1 + n]
        i += 1 + n
    return None


def test_the_tags_frame_carries_its_payload():
    assert service_data(TAG_ADV) == TAG


def test_the_tag_reading():
    info, r = bthome.decode(TAG)
    assert info == 0x40
    assert r == {"packet_id": 7, "battery": 90, "temperature": 23.14, "voltage": 2.95}


def test_a_reading_without_temperature():
    """The tag leaves the temperature object out when its reading is invalid."""
    _, r = bthome.decode(bytes.fromhex("400007015A0C860B"))
    assert r == {"packet_id": 7, "battery": 90, "voltage": 2.95}


def test_a_negative_temperature():
    _, r = bthome.decode(bytes([0x40, 0x02, 0x2C, 0xFC]))      # -980 hundredths
    assert r == {"temperature": -9.8}
    _, r = bthome.decode(bytes([0x40, 0x45, 0x9C, 0xFF]))      # -100 tenths
    assert r == {"temperature": -10.0}


def test_the_formats_own_example():
    """bthome.io's example of a DIY sensor: 25.00 C and 50.55 %RH."""
    adv = bytes.fromhex("0201060B094449592D73656E736F720A16D2FC4002C40903BF13")
    info, r = bthome.decode(service_data(adv))
    assert info == 0x40
    assert r == {"temperature": 25.0, "humidity": 50.55}


def test_one_byte_humidity_and_tenth_volts():
    _, r = bthome.decode(bytes([0x40, 0x2E, 0x37, 0x4A, 0x1E, 0x00]))
    assert r == {"humidity": 55.0, "voltage": 3.0}
    assert isinstance(r["humidity"], float)


def test_objects_it_does_not_name_are_skipped():
    """Pressure (3 bytes), a door (1), text (a length byte), device type (2):
    each skipped by its size, and the battery after them still read."""
    payload = bytes([0x40, 0x04, 0x13, 0x8A, 0x01, 0x1A, 0x01, 0x53, 0x03, 0x61, 0x62, 0x63,
                     0x01, 0x40])
    assert bthome.decode(payload)[1] == {"battery": 64}
    assert bthome.decode(bytes([0x40, 0xF0, 0x01, 0x00, 0x01, 0x40]))[1] == {"battery": 64}


def test_the_first_of_two_temperatures_is_kept():
    _, r = bthome.decode(bytes([0x40, 0x02, 0xC4, 0x09, 0x02, 0x00, 0x00]))
    assert r == {"temperature": 25.0}


def test_an_object_it_cannot_size_ends_the_payload():
    """0x30 is unassigned: what came before it is kept, nothing after it read."""
    _, r = bthome.decode(bytes([0x40, 0x01, 0x50, 0x30, 0x01, 0x02, 0xC4, 0x09]))
    assert r == {"battery": 80}


def test_a_truncated_payload_keeps_what_is_whole():
    _, r = bthome.decode(TAG[:-1])               # the voltage cut short
    assert r == {"packet_id": 7, "battery": 90, "temperature": 23.14}
    _, r = bthome.decode(TAG[:1])
    assert r == {}


def test_encrypted_and_other_versions_are_refused():
    assert bthome.decode(bytes([0x41]) + TAG[1:]) is None      # encrypted
    assert bthome.decode(bytes([0x20]) + TAG[1:]) is None      # version 1
    assert bthome.decode(bytes([0x60]) + TAG[1:]) is None      # version 3
    assert bthome.decode(b"") is None


def test_a_trigger_based_payload_is_read():
    _, r = bthome.decode(bytes([0x44]) + TAG[1:])
    assert r["battery"] == 90


def test_values_are_not_nan():
    _, r = bthome.decode(TAG)
    assert not any(isinstance(v, float) and math.isnan(v) for v in r.values())
