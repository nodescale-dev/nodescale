# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A Thread joiner's EUI-64 and joining code: Thread's rules, and no message that quotes the code."""

from __future__ import annotations

import pytest

from src.core.gateway.rules.thread_joining import normalize_eui64, normalize_pskd

pytestmark = pytest.mark.unit


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("18b4300000000002", "18b4300000000002"),
        ("18B4300000000002", "18b4300000000002"),
        ("18:B4:30:00:00:00:00:02", "18b4300000000002"),
        ("18-b4-30-00-00-00-00-02", "18b4300000000002"),
        (" 18b4300000000002 ", "18b4300000000002"),
    ],
)
def test_an_eui64_is_16_lowercase_hex_digits(text: str, expected: str) -> None:
    assert normalize_eui64(text) == expected


@pytest.mark.parametrize(
    "text", ["", "*", "18b430000000000", "18b43000000000021", "18b430000000000g", "１８b4300000000002"]
)
def test_anything_else_is_not_an_eui64(text: str) -> None:
    with pytest.raises(ValueError, match="16 hex digits"):
        normalize_eui64(text)


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("J01NME", "J01NME"),
        ("j01nme", "J01NME"),
        ("ABCDEFGHJKLMNPRSTUVWXY0123456789", "ABCDEFGHJKLMNPRSTUVWXY0123456789"),
    ],
)
def test_a_joining_code_is_upper_case(text: str, expected: str) -> None:
    assert normalize_pskd(text) == expected


@pytest.mark.parametrize(
    ("text", "rule"),
    [
        ("J01NM", "6 to 32"),
        ("A" * 33, "6 to 32"),
        ("J01NMI", "never I, O, Q or Z"),
        ("J01NMO", "never I, O, Q or Z"),
        ("J01NMQ", "never I, O, Q or Z"),
        ("J01NMZ", "never I, O, Q or Z"),
        ("J01-NME", "never I, O, Q or Z"),
        ("J01 NME", "never I, O, Q or Z"),
        # The long s upper-cases to a valid S, and the dotless i to I: only ASCII is read.
        ("J01NMſ", "letters A to Z"),
        ("J01NMı", "letters A to Z"),
        ("J01NMＡ", "letters A to Z"),
    ],
)
def test_a_code_that_breaks_a_rule_is_refused_without_being_quoted(text: str, rule: str) -> None:
    with pytest.raises(ValueError, match=rule) as raised:
        normalize_pskd(text)
    assert text not in str(raised.value)
    assert text.upper() not in str(raised.value)
