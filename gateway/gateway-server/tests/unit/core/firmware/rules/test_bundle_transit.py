# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A bundle in transit (.fpz): the gateway's writer and its checks."""

from __future__ import annotations

import os
import struct
import zlib

import pytest

from src.core.firmware.rules.bundle_transit import (
    compress_bundle,
    expand_transit,
    transit_filename,
    transit_names,
)

pytestmark = pytest.mark.unit


def _bundle(size: int = 40_000) -> bytes:
    """Bytes that compress the way a bundle's .mpy files do: repeated, not uniform."""
    words = [b"sensor", b"value", b"report", b"mesh", b"node", b"angle", b"\x00\x01", b"\xff"]
    out = bytearray(b"FPK1")
    i = 0
    while len(out) < size:
        out += words[(i * 7 + i // 3) % len(words)]
        i += 1
    return bytes(out[:size])


class TestNames:
    def test_the_fpk_becomes_the_fpz(self) -> None:
        assert transit_filename("envsensor-0.3.0.fpk") == "envsensor-0.3.0.fpz"

    def test_a_name_not_a_bundles_is_refused(self) -> None:
        with pytest.raises(ValueError):
            transit_filename("main-v1_0.gbl")


class TestCompress:
    def test_it_expands_to_the_bundle(self) -> None:
        bundle = _bundle()
        transit = compress_bundle(bundle)
        assert transit is not None and len(transit) < len(bundle) // 2
        assert expand_transit(transit) == bundle

    def test_its_header_is_the_nodes(self) -> None:
        bundle = _bundle(3000)
        transit = compress_bundle(bundle)
        assert transit is not None
        magic, method, props, zero, dict_size, size, crc = struct.unpack_from("<4sBBHIII", transit)
        assert (magic, method, props, zero) == (b"FPZ1", 1, 0, 0)
        assert dict_size == 4096  # no smaller than 4 KB
        assert (size, crc) == (len(bundle), zlib.crc32(bundle))

    def test_its_dictionary_is_no_larger_than_the_bundle_nor_64_kb(self) -> None:
        for size, want in ((20_000, 20_000), (200_000, 65_536)):
            transit = compress_bundle(_bundle(size))
            assert transit is not None
            assert struct.unpack_from("<I", transit, 8)[0] == want

    def test_one_that_saves_too_little_is_not_written(self) -> None:
        assert compress_bundle(os.urandom(20_000)) is None


class TestNamesTheBundle:
    def test_its_own_bundle(self) -> None:
        bundle = _bundle()
        transit = compress_bundle(bundle)
        assert transit is not None and transit_names(transit, bundle)

    def test_another_bundle_or_none(self) -> None:
        bundle = _bundle()
        transit = compress_bundle(bundle)
        assert transit is not None
        assert not transit_names(transit, bundle[:-1] + b"\x00")
        assert not transit_names(transit, bundle + b"\x00")
        assert not transit_names(b"FPZ1", bundle)


class TestExpand:
    def test_too_short(self) -> None:
        with pytest.raises(ValueError):
            expand_transit(b"FPZ1")

    def test_not_a_transit_file(self) -> None:
        transit = bytearray(compress_bundle(_bundle()) or b"")
        transit[0:4] = b"FPK1"
        with pytest.raises(ValueError):
            expand_transit(bytes(transit))

    def test_a_crc_that_is_not_the_bundles(self) -> None:
        transit = bytearray(compress_bundle(_bundle()) or b"")
        transit[16] ^= 1
        with pytest.raises(ValueError):
            expand_transit(bytes(transit))

    def test_a_stream_cut_short(self) -> None:
        transit = compress_bundle(_bundle()) or b""
        with pytest.raises(ValueError):
            expand_transit(transit[: len(transit) // 2])

    def test_a_corrupt_stream(self) -> None:
        transit = bytearray(compress_bundle(_bundle()) or b"")
        for i in range(24, len(transit), 7):
            transit[i] ^= 0x5A
        with pytest.raises(ValueError):
            expand_transit(bytes(transit))
