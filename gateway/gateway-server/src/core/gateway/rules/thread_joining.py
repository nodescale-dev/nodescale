# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""What a Thread joiner is given: the node's factory EUI-64, its joining code, and a window.

The joining code (Thread's PSKd, the Pre-Shared Key for the Device) is what a
new node proves it holds before the network admits it. Thread allows 6 to 32
characters, uppercase letters and digits, without I, O, Q and Z (so it cannot
be misread as 1, 0 or 2). It is a secret: no message here ever quotes it.
"""

from __future__ import annotations

import string

#: The characters a joining code may use.
PSKD_ALPHABET = frozenset(string.digits + string.ascii_uppercase) - frozenset("IOQZ")
PSKD_MIN_LENGTH = 6
PSKD_MAX_LENGTH = 32

#: How long a node is admitted for when the operator gives no window, and the bounds of one.
JOINER_TIMEOUT_DEFAULT_S = 600
JOINER_TIMEOUT_MIN_S = 30
JOINER_TIMEOUT_MAX_S = 3600

_HEX = frozenset(string.hexdigits)


def normalize_eui64(text: str) -> str:
    """A factory EUI-64 as 16 lowercase hex digits.

    Takes 16 hex digits, or the same with ``:`` or ``-`` between the bytes.

    Raises:
        ValueError: it is not an EUI-64.
    """
    digits = text.strip().replace(":", "").replace("-", "")
    if len(digits) != 16 or not digits.isascii() or not set(digits) <= _HEX:
        raise ValueError("An EUI-64 is 16 hex digits, such as 18b4300000000002.")
    return digits.lower()


def normalize_pskd(text: str) -> str:
    """A joining code in upper case, checked against Thread's rules.

    Lower-case letters are taken as their upper-case forms. The check is
    ASCII only, so no other script's letter becomes a valid one by changing case.

    Raises:
        ValueError: it breaks a rule. The message names the rule, never the code.
    """
    if not text.isascii():
        raise ValueError("A joining code uses only the letters A to Z and the digits 0 to 9.")
    code = text.upper()
    if not PSKD_MIN_LENGTH <= len(code) <= PSKD_MAX_LENGTH:
        raise ValueError(f"A joining code is {PSKD_MIN_LENGTH} to {PSKD_MAX_LENGTH} characters long.")
    if not set(code) <= PSKD_ALPHABET:
        raise ValueError("A joining code uses only the letters A to Z and the digits 0 to 9, and never I, O, Q or Z.")
    return code
