# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A bundle in transit (.fpz): the application bundle compressed for the mesh.

The format is the node's (``firmware/core/ota/bundle.h``, "A bundle in
transit")::

    0   "FPZ1"
    4   method: 1, LZMA (a raw LZMA stream)
    5   the LZMA properties byte, (pb * 5 + lp) * 9 + lc; lc + lp at most 3
    6   0, 0
    8   the dictionary's size, 32-bit little-endian, 4 KB to 64 KB
    12  the bundle's size N
    16  the bundle's CRC-32 (zlib's)
    20  the stream, which expands to exactly N bytes

The gateway keeps ``<app>-<version>.fpz`` beside each ``<app>-<version>.fpk``
in the TFTP root, made from the form it serves: the signed form (``.sfpk``)
when it signs bundles, else the ``.fpk``. A node whose core expands it (core
1.7 on) asks for it after any delta and before the ``.sfpk`` and the ``.fpk``;
an older core never asks for it. The node expands it into the bundle itself,
so the bundle's hash, signature, install, trial and rollback do not change:
the node checks what it expanded exactly as a bundle fetched whole.

The node allocates the dictionary while it expands, so it is no larger than
the bundle, and at most 64 KB. ``lc = lp = pb = 0`` keeps the decoder's own
tables at 6 KB, at a small cost in ratio.

Pure: no I/O. The firmware's host tests build their vectors with it
(``firmware/core/tests/host/transit_vector.py``).
"""

from __future__ import annotations

import lzma
import struct
import zlib

from src.core.firmware.constants import BUNDLE_FILE_EXTENSION

__all__ = [
    "TRANSIT_EXTENSION",
    "compress_bundle",
    "expand_transit",
    "transit_filename",
    "transit_names",
]

TRANSIT_EXTENSION = ".fpz"

_MAGIC = b"FPZ1"
_METHOD_LZMA = 1
_HEADER = struct.Struct("<4sBBHIII")
_DICT_MIN = 4096
_DICT_MAX = 64 * 1024
_LC, _LP, _PB = 0, 0, 0

# A transit file larger than this share of its bundle is not written: the node
# would fetch the .fpk for about the same airtime, with no expansion to run.
_WORTH = 0.9


def transit_filename(bundle_filename: str) -> str:
    """``<app>-<version>.fpz`` for ``<app>-<version>.fpk``."""
    if not bundle_filename.endswith(BUNDLE_FILE_EXTENSION):
        raise ValueError(f"{bundle_filename!r} is not a bundle's file name")
    return bundle_filename[: -len(BUNDLE_FILE_EXTENSION)] + TRANSIT_EXTENSION


def _filters(dict_size: int) -> list[dict[str, int]]:
    return [{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": _LC, "lp": _LP, "pb": _PB,
             "preset": 9 | lzma.PRESET_EXTREME}]  # fmt: skip


def compress_bundle(bundle: bytes) -> bytes | None:
    """The bundle in transit, or None when it would save too little to be worth sending."""
    dict_size = min(_DICT_MAX, max(_DICT_MIN, len(bundle)))
    stream = lzma.compress(bundle, format=lzma.FORMAT_RAW, filters=_filters(dict_size))
    props = (_PB * 5 + _LP) * 9 + _LC
    header = _HEADER.pack(_MAGIC, _METHOD_LZMA, props, 0, dict_size, len(bundle), zlib.crc32(bundle) & 0xFFFFFFFF)
    transit = header + stream
    return transit if len(transit) <= _WORTH * len(bundle) else None


def transit_names(transit: bytes, bundle: bytes) -> bool:
    """Whether a transit file's header names this bundle (its size and CRC-32), without expanding it."""
    if len(transit) < _HEADER.size:
        return False
    magic, method, _props, _zero, _dict, size, crc = _HEADER.unpack_from(transit)
    return bool(
        magic == _MAGIC
        and method == _METHOD_LZMA
        and size == len(bundle)
        and crc == zlib.crc32(bundle) & 0xFFFFFFFF
    )


def expand_transit(transit: bytes) -> bytes:
    """The bundle a transit file holds, checked against its header's size and CRC-32.

    Raises ValueError, saying why, for bytes that are not one.
    """
    if len(transit) < _HEADER.size:
        raise ValueError("too short to be a bundle in transit")
    magic, method, props, zero, dict_size, size, crc = _HEADER.unpack_from(transit)
    if magic != _MAGIC or method != _METHOD_LZMA or zero != 0:
        raise ValueError("not a bundle in transit (no FPZ1 and LZMA)")
    lc, lp, pb = props % 9, (props // 9) % 5, props // 45
    lzma1 = {"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": lc, "lp": lp, "pb": pb}
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=[lzma1])
    try:
        bundle = decoder.decompress(transit[_HEADER.size :], max_length=size)
    except lzma.LZMAError as exc:
        raise ValueError(f"its stream is corrupt: {exc}") from exc
    if len(bundle) != size or zlib.crc32(bundle) & 0xFFFFFFFF != crc:
        raise ValueError("it does not expand to the bundle its header names")
    return bundle
