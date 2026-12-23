# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A core image as a delta (.gbd): the gateway's writer, its checks and the provider that serves it."""

from __future__ import annotations

import hashlib
import lzma
import os
import random
import struct
import zlib
from typing import TYPE_CHECKING

import pytest

from src.core.firmware.rules.core_delta import (
    core_delta_filename,
    expand_core_delta,
    gbl_image,
    make_core_delta,
)
from src.infrastructure.providers.firmware.firmware_provider import FilesystemFirmwareProvider

if TYPE_CHECKING:
    from pathlib import Path

pytestmark = pytest.mark.unit

CORE = 0x08006000
PRODUCT = b"A board's core\x00\x01"


def _code(seed: int, size: int) -> bytes:
    """Bytes like a Thumb core's: a vocabulary of instructions with literals among them."""
    rng = random.Random(seed)
    words = [rng.randrange(1 << 32).to_bytes(4, "little") for _ in range(400)]
    out = bytearray()
    while len(out) < size:
        out += rng.choice(words) if rng.random() < 0.9 else rng.randbytes(4)
    return bytes(out[:size])


def _tag(tag: int, value: bytes) -> bytes:
    return struct.pack("<II", tag, len(value)) + value


def build_gbl(image: bytes, address: int = CORE, extra: bytes = b"", lzma_prog: bool = True) -> bytes:
    """A GBL as the vendor tool writes one: header, application, program (LZMA by default), end."""
    head = _tag(0x03A617EB, struct.pack("<II", 0x03000000, 0)) + _tag(
        0xF40A0AF4, struct.pack("<III", 1, 0x00010007, 0) + PRODUCT
    )
    if lzma_prog:
        stream = lzma.compress(
            image,
            format=lzma.FORMAT_ALONE,
            filters=[{"id": lzma.FILTER_LZMA1, "dict_size": 8192, "lc": 1, "lp": 1, "pb": 2}],
        )
        prog = _tag(0xFD0707FD, struct.pack("<I", address) + stream)
    else:
        prog = _tag(0xFE0101FE, struct.pack("<I", address) + image)
    body = head + extra + prog + struct.pack("<II", 0xFC0404FC, 4)
    gbl = body + struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF)
    return gbl + b"\xff" * (-len(gbl) % 4)


@pytest.fixture(scope="module")
def pair() -> tuple[bytes, bytes, bytes]:
    """A base core, the next one (a few functions changed, code shifted), and the next one's GBL."""
    base = _code(1, 300_000)
    new = bytearray(base)
    new[1000:1000] = _code(2, 3000)  # code inserted: everything after it shifts
    new[150_000:152_000] = _code(3, 2000)
    return base, bytes(new), build_gbl(bytes(new))


def test_the_name_is_the_nodes() -> None:
    assert core_delta_filename("main", 1.7, 1.5) == "main-v1_7.v1_5.gbd"
    assert core_delta_filename("main", 2.0, 1.9) == "main-v2_0.v1_9.gbd"


def test_the_image_is_the_programs_bytes(pair: tuple[bytes, bytes, bytes]) -> None:
    _, new, gbl = pair
    address, image, head = gbl_image(gbl)
    assert (address, image) == (CORE, new)
    assert len(head) == 52
    assert head[:4] == struct.pack("<I", 0x03A617EB)
    assert gbl_image(build_gbl(new, lzma_prog=False))[1] == new


def test_a_delta_rebuilds_the_image_and_head(pair: tuple[bytes, bytes, bytes]) -> None:
    base, new, gbl = pair
    delta = make_core_delta(build_gbl(base), gbl)
    assert delta is not None
    assert len(delta) < len(gbl) // 10
    assert delta[:4] == b"GBD1"
    assert delta[5] == 52
    assert struct.unpack_from("<5I", delta, 8)[1:] == (len(new), zlib.crc32(new), CORE, len(base))
    assert delta[28:36] == hashlib.sha256(base).digest()[:8]
    assert delta[36:68] == hashlib.sha256(new).digest()
    head, image = expand_core_delta(delta, build_gbl(base))
    assert image == new
    assert head == gbl_image(gbl)[2]


def test_no_delta_when_it_would_not_save(pair: tuple[bytes, bytes, bytes]) -> None:
    _, _, gbl = pair
    unrelated = build_gbl(_code(9, 300_000))
    # The unrelated base patches no better than the image itself: under half the
    # GBL only when the delta's LZMA beats the vendor tool's by that much, which it does not.
    assert make_core_delta(unrelated, gbl) is None or len(make_core_delta(unrelated, gbl)) <= len(gbl) // 2


def test_no_delta_that_does_not_fit_the_slot_beside_its_gbl() -> None:
    base = random.Random(5).randbytes(630_000)  # incompressible: the GBL alone is 77 pages
    new = base[:-100] + b"\x00" * 100
    assert make_core_delta(build_gbl(base), build_gbl(new)) is None


@pytest.mark.parametrize(
    "gbl",
    [
        pytest.param(lambda img: build_gbl(img, extra=_tag(0xF60808F6, b"\x00" * 8)), id="a signature or metadata tag"),
        pytest.param(lambda img: build_gbl(img)[:-8], id="no end tag"),
        pytest.param(lambda img: build_gbl(img)[:-12] + b"\x00" * 12, id="a broken end CRC"),
    ],
)
def test_a_gbl_the_node_cannot_write_is_refused(pair: tuple[bytes, bytes, bytes], gbl) -> None:
    base, new, _ = pair
    with pytest.raises(ValueError, match=r"tag|CRC"):
        make_core_delta(build_gbl(base), gbl(new))


def test_another_address_is_refused(pair: tuple[bytes, bytes, bytes]) -> None:
    base, _, gbl = pair
    with pytest.raises(ValueError, match="different addresses"):
        make_core_delta(build_gbl(base, address=CORE + 0x2000), gbl)


def test_expand_refuses_another_base_and_a_corrupt_stream(pair: tuple[bytes, bytes, bytes]) -> None:
    base, _, gbl = pair
    delta = make_core_delta(build_gbl(base), gbl)
    assert delta is not None
    other = bytearray(base)
    other[10] ^= 1
    with pytest.raises(ValueError, match="another base"):
        expand_core_delta(delta, build_gbl(bytes(other)))
    bad = bytearray(delta)
    bad[-200] ^= 0xFF
    with pytest.raises(ValueError, match=r"corrupt|does not make"):
        expand_core_delta(bytes(bad), build_gbl(base))


def _version_gbl(root: Path, version: str, image: bytes, mtime: float | None = None) -> Path:
    path = root / f"main-v{version.replace('.', '_')}.gbl"
    path.write_bytes(build_gbl(image))
    if mtime is not None:
        os.utime(path, (mtime, mtime))
    return path


def test_the_provider_keeps_bases_and_writes_the_delta(tmp_path: Path, pair: tuple[bytes, bytes, bytes]) -> None:
    base, new, _ = pair
    _version_gbl(tmp_path, "1.5", base, mtime=1_000_000)
    provider = FilesystemFirmwareProvider(tmp_path)
    provider.sync_transit()
    assert (tmp_path / "bases" / "main-v1_5.gbl").exists()
    (tmp_path / "main-v1_5.gbl").unlink()  # deleted from the library: the base stays
    _version_gbl(tmp_path, "1.7", new, mtime=1_000_100)

    name = provider.prepare_core_delta("main", "1.7", "1.5")
    assert name == "main-v1_7.v1_5.gbd"
    assert expand_core_delta((tmp_path / name).read_bytes(), build_gbl(base))[1] == new
    assert provider.prepare_core_delta("main", "1.7", "1.5") == name  # kept, not made again
    assert provider.prepare_core_delta("main", "1.7", "1.7") is None
    assert provider.prepare_core_delta("main", "1.7", "1.4") is None  # no copy of that core
    assert provider.prepare_core_delta("main", "1.8", "1.5") is None  # no such GBL


def test_the_provider_judges_a_kept_delta_by_content(tmp_path: Path, pair: tuple[bytes, bytes, bytes]) -> None:
    """A GBL uploaded again as another build of its version, even with the old file times kept, gets a new delta."""
    base, new, _ = pair
    _version_gbl(tmp_path, "1.5", base, mtime=1_000_000)
    _version_gbl(tmp_path, "1.7", new, mtime=1_000_100)
    provider = FilesystemFirmwareProvider(tmp_path)
    provider.sync_transit()
    name = provider.prepare_core_delta("main", "1.7", "1.5")
    assert name is not None
    gbd = tmp_path / name

    rebuilt = bytearray(new)
    rebuilt[50_000:50_004] = b"\x00\x11\x22\x33"
    _version_gbl(tmp_path, "1.7", bytes(rebuilt), mtime=1_000_100)  # times restored, as `cp -p` would
    os.utime(gbd, (4_000_000_000, 4_000_000_000))  # newer than both GBLs by its time
    provider.sync_transit()
    assert not gbd.exists()
    assert provider.prepare_core_delta("main", "1.7", "1.5") == name
    assert expand_core_delta(gbd.read_bytes(), build_gbl(base))[1] == bytes(rebuilt)

    (tmp_path / "main-v1_7.gbl").unlink()
    provider.sync_transit()
    assert not gbd.exists()
    assert provider.prepare_core_delta("main", "1.7", "1.5") is None


def test_a_checked_delta_is_not_expanded_again(
    tmp_path: Path, pair: tuple[bytes, bytes, bytes], monkeypatch: pytest.MonkeyPatch
) -> None:
    from src.infrastructure.providers.firmware import firmware_provider as fp

    base, new, _ = pair
    _version_gbl(tmp_path, "1.5", base, mtime=1_000_000)
    _version_gbl(tmp_path, "1.7", new, mtime=1_000_100)
    FilesystemFirmwareProvider(tmp_path).sync_transit()
    name = FilesystemFirmwareProvider(tmp_path).prepare_core_delta("main", "1.7", "1.5")
    assert name is not None

    checks: list[str] = []
    real = fp.core_delta_names

    def counted(*args: bytes) -> bool:
        checks.append(name)
        return real(*args)

    monkeypatch.setattr(fp, "core_delta_names", counted)
    provider = FilesystemFirmwareProvider(tmp_path)
    assert provider.prepare_core_delta("main", "1.7", "1.5") == name
    assert provider.prepare_core_delta("main", "1.7", "1.5") == name
    assert len(checks) == 1  # checked once, then known by the files' identity


def test_the_core_bases_are_capped_but_keep_the_librarys(tmp_path: Path, pair: tuple[bytes, bytes, bytes]) -> None:
    from src.infrastructure.providers.firmware.firmware_provider import BASES_KEPT_BEYOND_LIBRARY

    base, _, _ = pair
    _version_gbl(tmp_path, "1.5", base, mtime=1_000_000)
    bases = tmp_path / "bases"
    bases.mkdir()
    for i in range(BASES_KEPT_BEYOND_LIBRARY + 2):
        gone = bases / f"main-v0_{i + 10}.gbl"
        gone.write_bytes(b"a core no longer in the library")
        os.utime(gone, (2_000_000 + i, 2_000_000 + i))
    FilesystemFirmwareProvider(tmp_path).sync_transit()
    kept = {p.name for p in bases.glob("main-v*.gbl")}
    assert "main-v1_5.gbl" in kept
    assert len(kept) == 1 + BASES_KEPT_BEYOND_LIBRARY
    assert "main-v0_10.gbl" not in kept
