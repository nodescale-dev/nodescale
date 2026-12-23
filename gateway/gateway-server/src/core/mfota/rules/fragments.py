# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Multicast FOTA wire format, fragmenter and XOR parity encoder.

This is the reference the firmware decoder (``firmware/core/ota/mfota_asm.c``)
is host-tested against; the two must agree byte for byte. Pure functions, no I/O.

Wire format v1, one datagram per fragment, header in network byte order::

    'F' | proto:4 kind:4 | target | version f32 | image_id u32 | image_size u32
        | frag_size u16 | index u16 | stride u16                     (21 bytes)

``kind`` 0 is a data fragment ``index`` (the last one trimmed to the image's real
length). ``kind`` 1 is XOR parity over the fragments ``{i : i mod stride == index}``
with the last fragment zero-padded; its payload is always ``frag_size`` bytes.

``image_id`` is the CRC-32 of the whole .gbl, so a restarted campaign resumes on
every node and two builds of the same version number are told apart.

``target`` 3 is an application bundle (.fpk). Its version is a string, so its
four version bytes carry the CRC-32 of ``"<app>@<version>"`` instead, which the
node matches against its enrollment (``app.set = "-<app>@<version>"``).
``target`` 5 is the same bundle in transit (.fpz), with the same tag.
"""

from __future__ import annotations

import struct
import zlib
from dataclasses import dataclass
from typing import TYPE_CHECKING

from src.core.firmware.constants import APP_PROCESSOR
from src.core.firmware.rules.image_targets import APP_MULTICAST_TARGET, IMAGE_TARGETS
from src.core.firmware.rules.multicast_pacing import MAX_FRAG_SIZE as MAX_FRAG_SIZE

if TYPE_CHECKING:
    from collections.abc import Iterator

MAGIC = 0x46  # 'F'
PROTO = 1
HDR = struct.Struct(">BBBIIIHHH")
HDR_LEN = HDR.size  # 21

KIND_DATA = 0
KIND_XOR = 1

# The header's target byte for an application bundle, the core's own kind. Each
# image target's byte is its ``multicast_target`` in the product's table
# (src/core/firmware/rules/image_targets.py).
TARGET_APP = APP_MULTICAST_TARGET
# The same bundle in transit (.fpz, core.firmware.rules.bundle_transit): enrolled
# by the same tag, expanded by the node into the bundle. A core before it drops
# it unseen, so a campaign sends it only when every node's core takes it
# (eligibility.takes_transit).
TARGET_APP_TRANSIT = 5
BUNDLE_TARGETS = (TARGET_APP, TARGET_APP_TRANSIT)

def target_bytes() -> dict[str, int]:
    """The header's target byte for each processor a campaign can carry: each image
    target the board's receiver takes, then the application bundle. A fed target's
    image is a coprocessor's: the main SoC stages it in its own slot and feeds
    the coprocessor's DFU from it. A bundle is staged there too, and installed by the
    node's bundle manager."""
    images = {t.id: t.multicast_target for t in IMAGE_TARGETS.all() if t.multicast_target is not None}
    return {**images, APP_PROCESSOR: TARGET_APP}


def float_bits(value: float) -> int:
    """A version's four header bytes: the float32's bits."""
    return int.from_bytes(struct.pack(">f", value), "big")


def app_tag(app_id: str) -> int:
    """A bundle's four header bytes: the CRC-32 of ``"<app>@<version>"``."""
    return zlib.crc32(app_id.encode()) & 0xFFFFFFFF


# The receiver's ceiling (MAX_FRAG_SIZE) is in core.firmware.rules.multicast_pacing,
# beside each mesh's pacing and fragment size.

# The receiver's bitmap: an image of more fragments than this never completes
# (MFOTA_MAX_FRAGS, firmware/core/ota/mfota_asm.h).
MAX_FRAGS = 1024

# The parity tail after each data pass, coarse to fine. Prime strides give a
# different grouping each time, so a group with two holes on one stride
# usually has one on another; stride 1 is the XOR of the whole image.
PARITY_STRIDES = (37, 31, 23, 17, 13, 11, 7, 5, 3, 2, 1)

assert HDR_LEN == 21


def min_frag_size(image_size: int) -> int:
    """The smallest fragment, a word multiple, that keeps an image within the receiver's MAX_FRAGS."""
    per = -(-image_size // MAX_FRAGS)
    return max(4, -(-per // 4) * 4)


@dataclass(frozen=True)
class Image:
    """A firmware image or application bundle prepared for a campaign.

    ``version`` is an image's; a bundle's is ``app_id`` (``"<app>@<version>"``),
    and its ``version`` is unused.
    """

    target: int
    version: float
    data: bytes
    frag_size: int
    app_id: str | None = None

    def __post_init__(self) -> None:
        if (self.target in BUNDLE_TARGETS) != (self.app_id is not None):
            raise ValueError("a bundle, and only a bundle, carries an app_id")
        if not self.data:
            raise ValueError("empty image")
        if self.frag_size < 4 or self.frag_size > MAX_FRAG_SIZE or self.frag_size % 4:
            raise ValueError(f"frag_size {self.frag_size} must be a multiple of 4 in 4..{MAX_FRAG_SIZE}")
        if self.frag_count > MAX_FRAGS:
            raise ValueError(
                f"frag_size {self.frag_size} makes {self.frag_count} fragments, over the receiver's {MAX_FRAGS}; "
                f"use at least {min_frag_size(self.size)}"
            )

    @property
    def version_word(self) -> int:
        """The header's four version bytes: the float's bits, or a bundle's tag."""
        return app_tag(self.app_id) if self.app_id is not None else float_bits(self.version)

    @property
    def image_id(self) -> int:
        return zlib.crc32(self.data) & 0xFFFFFFFF

    @property
    def size(self) -> int:
        return len(self.data)

    @property
    def frag_count(self) -> int:
        return (self.size + self.frag_size - 1) // self.frag_size

    def fragment(self, index: int) -> bytes:
        """Data fragment ``index``, the last one trimmed to the image's real length."""
        if not 0 <= index < self.frag_count:
            raise IndexError(index)
        start = index * self.frag_size
        return self.data[start : start + self.frag_size]

    def padded_fragment(self, index: int) -> bytes:
        """Fragment ``index`` zero-padded to ``frag_size`` (the parity operand)."""
        frag = self.fragment(index)
        return frag + bytes(self.frag_size - len(frag))

    def parity(self, stride: int, offset: int) -> bytes:
        """XOR of every padded fragment ``i`` with ``i % stride == offset``."""
        if stride < 1 or stride > self.frag_count or not 0 <= offset < stride:
            raise ValueError(f"bad parity group ({stride}, {offset}) for K={self.frag_count}")
        acc = 0
        for i in range(offset, self.frag_count, stride):
            acc ^= int.from_bytes(self.padded_fragment(i), "big")
        return acc.to_bytes(self.frag_size, "big")

    def _header(self, kind: int, index: int, stride: int) -> bytes:
        return HDR.pack(
            MAGIC,
            (PROTO << 4) | kind,
            self.target,
            self.version_word,
            self.image_id,
            self.size,
            self.frag_size,
            index,
            stride,
        )

    def data_datagram(self, index: int) -> bytes:
        return self._header(KIND_DATA, index, 0) + self.fragment(index)

    def parity_datagram(self, stride: int, offset: int) -> bytes:
        return self._header(KIND_XOR, offset, stride) + self.parity(stride, offset)

    def data_pass(self) -> Iterator[bytes]:
        """Every data fragment, in order."""
        for i in range(self.frag_count):
            yield self.data_datagram(i)

    def parity_groups(self, strides: tuple[int, ...] = PARITY_STRIDES) -> list[tuple[int, int]]:
        """The ``(stride, offset)`` groups of the parity tail, in send order.

        Strides larger than the fragment count are skipped (a group of one is
        the fragment itself, which the data pass already sent).
        """
        return [(s, o) for s in strides if s <= self.frag_count for o in range(s)]

    def parity_tail(self, strides: tuple[int, ...] = PARITY_STRIDES) -> Iterator[bytes]:
        """The parity packets that follow a data pass: each stride, every offset."""
        for stride, offset in self.parity_groups(strides):
            yield self.parity_datagram(stride, offset)

    def pass_length(self, *, parity: bool = True) -> int:
        """Packets in one pass."""
        return self.frag_count + (len(self.parity_groups()) if parity else 0)

    def pass_datagram(self, n: int, *, parity: bool = True) -> bytes:
        """Packet ``n`` of a pass, so a sender can resume mid-pass."""
        if n < self.frag_count:
            return self.data_datagram(n)
        groups = self.parity_groups() if parity else []
        if not 0 <= n - self.frag_count < len(groups):
            raise IndexError(n)
        return self.parity_datagram(*groups[n - self.frag_count])

    def campaign_pass(self, *, parity: bool = True) -> Iterator[bytes]:
        """One pass: the data fragments, then (by default) the parity tail."""
        yield from self.data_pass()
        if parity:
            yield from self.parity_tail()


@dataclass(frozen=True)
class Header:
    kind: int
    target: int
    version: float
    """An image's version; meaningless for a bundle, whose ``version_word`` is its tag."""
    version_word: int
    image_id: int
    image_size: int
    frag_size: int
    index: int
    stride: int


def parse_header(datagram: bytes) -> Header:
    """Decode a datagram header; raises ValueError if it is not one of ours."""
    if len(datagram) < HDR_LEN:
        raise ValueError("short datagram")
    magic, proto_kind, target, word, image_id, image_size, frag_size, index, stride = HDR.unpack_from(datagram)
    if magic != MAGIC or (proto_kind >> 4) != PROTO:
        raise ValueError("not a multicast FOTA datagram")
    (version,) = struct.unpack(">f", word.to_bytes(4, "big"))
    return Header(proto_kind & 0x0F, target, version, word, image_id, image_size, frag_size, index, stride)
