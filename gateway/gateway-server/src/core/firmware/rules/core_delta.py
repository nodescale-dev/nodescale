# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A core image as a delta (.gbd): the new core as a patch from the one a node runs.

A node keeps the core it runs in flash at its address. A core delta rebuilds
the new core's program bytes from it; the node compresses them again and
writes an ordinary LZMA GBL into its slot, which its bootloader installs as
any GBL (``firmware/core/ota/core_delta.h``, firmware/docs/FirmwareUpdate.md §2.5). The
node checks the image's SHA-256 twice: on a dry run before it arms the delta,
and on the GBL read back from flash before it writes the GBL's end tag.

The format is the node's (``core_delta.h``)::

    0   "GBD1"
    4   the patch stream's LZMA properties byte
    5   the head's length H, a multiple of 4, at most 64
    6   0, 0
    8   the patch stream's dictionary, 4 KB to 16 KB
    12  the image's length N: its program bytes from its address, any gap 0xFF
    16  the image's CRC-32
    20  the image's address, the running core's start
    24  the base's length
    28  the first 8 bytes of the base's SHA-256
    36  the image's SHA-256
    68  the head: the target GBL's header and application tags, verbatim
    68+H  a raw LZMA stream that expands to the patch (``bundle_delta.py``'s
        records), from the base, until the image is whole

The base is the program bytes of the GBL the node runs, from the same
address: the gateway keeps each GBL of the self-applied target it sends, by version, so the core a
node reports names its base.

Pure: no I/O.
"""

from __future__ import annotations

import hashlib
import lzma
import struct
import zlib

from src.core.firmware.rules.bundle_delta import apply_patch, make_patch

__all__ = [
    "CORE_DELTA_EXTENSION",
    "core_delta_filename",
    "core_delta_names",
    "expand_core_delta",
    "gbl_image",
    "make_core_delta",
]

CORE_DELTA_EXTENSION = ".gbd"

_MAGIC = b"GBD1"
_HEADER = struct.Struct("<4sBBH5I8s32s")
_HEAD_MAX = 64
_DICT = 16 * 1024  # the node's bound
_LC, _LP, _PB = 0, 0, 0

_TAG_HEADER = 0x03A617EB
_TAG_APPLICATION = 0xF40A0AF4
_TAG_PROG = 0xFE0101FE
_TAG_PROG_LZMA = 0xFD0707FD
_TAG_END = 0xFC0404FC
_TAG = struct.Struct("<II")

_PAGE = 8192
_SLOT_PAGES = 80  # the slot's 640 KB
# The GBL the node rebuilds is its own LZMA (an 8 KB dictionary, greedy
# matching): about 3% over the vendor tool's on a core; the fit uses this margin.
_REBUILT_MARGIN = 1.05
_WORTH = 0.5


def core_delta_filename(target: str, goal: float, current: float) -> str:
    """The delta's name, as the node asks for it: <target>-v<goal>.v<current>.gbd (tenths, as the GBL's)."""

    def tenths(v: float) -> str:
        t = round(v * 10)
        return f"{t // 10}_{t % 10}"

    return f"{target}-v{tenths(goal)}.v{tenths(current)}{CORE_DELTA_EXTENSION}"


def _tags(gbl: bytes) -> list[tuple[int, bytes, int]]:
    """The GBL's tags (id, value, offset), through its end tag, whose CRC-32 is checked."""
    out = []
    at = 0
    while True:
        if at + _TAG.size > len(gbl):
            raise ValueError("no end tag")
        tag, length = _TAG.unpack_from(gbl, at)
        value = gbl[at + _TAG.size : at + _TAG.size + length]
        if len(value) != length:
            raise ValueError("a tag runs past the file")
        out.append((tag, value, at))
        if tag == _TAG_END:
            if length != 4 or zlib.crc32(gbl[: at + _TAG.size]) & 0xFFFFFFFF != struct.unpack("<I", value)[0]:
                raise ValueError("its CRC-32 does not match")
            return out
        at += _TAG.size + length


def gbl_image(gbl: bytes) -> tuple[int, bytes, bytes]:
    """(address, program bytes, head) of a GBL: its header and application tags then programs only.

    The program bytes run from the lowest address to the highest, any gap
    0xFF; the head is the header and application tags as the GBL carries them.
    Raises ValueError for anything else (a signature, encryption, metadata, a
    bootloader or SE upgrade): the node writes none of those.
    """
    tags = _tags(gbl)
    if len(tags) < 4 or tags[0][0] != _TAG_HEADER or tags[1][0] != _TAG_APPLICATION:
        raise ValueError("not a header and an application tag first")
    head = gbl[: tags[2][2]]
    if len(head) > _HEAD_MAX or len(head) % 4:
        raise ValueError("its head is not one the node carries")
    chunks: list[tuple[int, bytes]] = []
    for tag, value, _ in tags[2:-1]:
        if tag == _TAG_PROG:
            chunks.append((struct.unpack_from("<I", value)[0], value[4:]))
        elif tag == _TAG_PROG_LZMA:
            address = struct.unpack_from("<I", value)[0]
            try:
                data = lzma.decompress(value[4:], format=lzma.FORMAT_ALONE)
            except lzma.LZMAError as exc:
                raise ValueError(f"a program's stream is corrupt: {exc}") from exc
            chunks.append((address, data))
        else:
            raise ValueError(f"a tag the node does not write (0x{tag:08X})")
    if not chunks:
        raise ValueError("no program")
    start = min(a for a, _ in chunks)
    end = max(a + len(d) for a, d in chunks)
    image = bytearray(b"\xff" * (end - start))
    for address, data in chunks:
        image[address - start : address - start + len(data)] = data
    return start, bytes(image), head


def _pages(n: int) -> int:
    return -(-n // _PAGE)


def make_core_delta(base_gbl: bytes, gbl: bytes) -> bytes | None:
    """The delta to ``gbl`` from a node running ``base_gbl``, or None when the GBL itself is to be sent.

    None when it comes to more than half the GBL, or when it and the GBL the
    node rebuilds from it would not fit the slot together. Raises ValueError
    when either is not a GBL a delta can be made to or from, or the two are
    for different addresses.
    """
    address, image, head = gbl_image(gbl)
    base_address, base, _ = gbl_image(base_gbl)
    if base_address != address:
        raise ValueError("the two GBLs program different addresses")
    patch = make_patch(base, image)
    filters = [{"id": lzma.FILTER_LZMA1, "dict_size": _DICT, "lc": _LC, "lp": _LP, "pb": _PB,
                "preset": 9 | lzma.PRESET_EXTREME}]  # fmt: skip
    stream = lzma.compress(patch, format=lzma.FORMAT_RAW, filters=filters)
    header = _HEADER.pack(
        _MAGIC, (_PB * 5 + _LP) * 9 + _LC, len(head), 0, _DICT, len(image), zlib.crc32(image) & 0xFFFFFFFF,
        address, len(base), hashlib.sha256(base).digest()[:8], hashlib.sha256(image).digest(),
    )  # fmt: skip
    delta = header + head + stream
    if len(delta) > _WORTH * len(gbl):
        return None
    if _pages(len(delta)) + _pages(int(len(gbl) * _REBUILT_MARGIN)) > _SLOT_PAGES:
        return None
    return delta


def core_delta_names(delta: bytes, base_gbl: bytes, gbl: bytes) -> bool:
    """Whether a delta's header names this base and this GBL's image (by their SHA-256); it is not applied."""
    if len(delta) < _HEADER.size or delta[:4] != _MAGIC:
        return False
    _, _, _, _, _, size, _, address, base_len, base_id, sha = _HEADER.unpack_from(delta)
    try:
        goal_address, image, _ = gbl_image(gbl)
        base_address, base, _ = gbl_image(base_gbl)
    except ValueError:
        return False
    return (
        (goal_address, base_address, len(image), len(base)) == (address, address, size, base_len)
        and hashlib.sha256(image).digest() == sha
        and hashlib.sha256(base).digest()[:8] == base_id
    )


def expand_core_delta(delta: bytes, base_gbl: bytes) -> tuple[bytes, bytes]:
    """(head, image) a delta makes of ``base_gbl``, checked as the node checks it.

    Raises ValueError, saying why, for a delta that is not one, is for another
    base, or does not make the image it names.
    """
    if len(delta) < _HEADER.size:
        raise ValueError("too short to be a core delta")
    magic, props, head_len, zero, dict_size, size, crc, address, base_len, base_id, sha = _HEADER.unpack_from(delta)
    if magic != _MAGIC or zero != 0 or head_len > _HEAD_MAX or head_len % 4:
        raise ValueError("not a core delta")
    base_address, base, _ = gbl_image(base_gbl)
    if base_address != address or len(base) < base_len or hashlib.sha256(base[:base_len]).digest()[:8] != base_id:
        raise ValueError("it is for another base")
    head = delta[_HEADER.size : _HEADER.size + head_len]
    lc, lp, pb = props % 9, (props // 9) % 5, props // 45
    filters = [{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": lc, "lp": lp, "pb": pb}]
    try:
        patch = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=filters).decompress(
            delta[_HEADER.size + head_len :]
        )
    except lzma.LZMAError as exc:
        raise ValueError(f"its stream is corrupt: {exc}") from exc
    image = apply_patch(base[:base_len], patch, size)
    if zlib.crc32(image) & 0xFFFFFFFF != crc or hashlib.sha256(image).digest() != sha:
        raise ValueError("it does not make the image its header names")
    return head, image
