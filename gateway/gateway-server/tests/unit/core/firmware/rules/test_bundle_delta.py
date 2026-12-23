# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A bundle as a delta (.fpd): the gateway's writer and its checks."""

from __future__ import annotations

import hashlib
import random
import struct

import cbor2
import pytest

from src.core.firmware.rules import bundle_delta
from src.core.firmware.rules.bundle_delta import (
    apply_patch,
    base_hash,
    base_view,
    delta_filename,
    delta_names,
    expand_delta,
    make_delta,
    make_patch,
)
from src.core.firmware.rules.bundle_rules import BundleError, parse_bundle, sign_bundle

pytestmark = pytest.mark.unit


def _walk(patch: bytes, size: int) -> list[tuple[int, int]]:
    """Each record of ``patch`` as a node reads it, until ``size`` is made: the
    base offset it starts from and its difference's length."""

    def varint(at: int) -> tuple[int, int]:
        n = shift = 0
        while True:
            b = patch[at]
            n |= (b & 0x7F) << shift
            shift += 7
            at += 1
            if b < 0x80:
                return n, at

    at = made = start = 0
    records = []
    while made < size:
        d, at = varint(at)
        records.append((start, d))
        e, at = varint(at + d)
        z, at = varint(at + e)
        made += d + e
        start += d + (-(z >> 1) - 1 if z & 1 else z >> 1)
    return records


def _records(patch: bytes, size: int) -> int:
    """How many records ``patch`` has: its varints (d, e, z) and their bytes, until ``size`` is made."""
    return len(_walk(patch, size))


def _hard_cases(seed: int) -> tuple[bytes, list[bytes]]:
    """A base, and bundles to patch to from it that stretch make_patch: zeroed,
    unrelated, cut, tiny, repeating, the base shuffled in pieces down to 3 bytes
    and interleaved with other bytes."""
    rng = random.Random(seed)
    base = rng.randbytes(rng.randrange(0, 4000)) + bytes(rng.randrange(0, 4000))
    news = [bytes(len(base)), rng.randbytes(3000), base[: len(base) // 3], b"x", b"ab" * 900]
    for width in (37, 9, 3):
        pieces = [base[i : i + width] for i in range(0, len(base), width)]
        rng.shuffle(pieces)
        news.append(b"".join(pieces))
    news.append(b"".join(base[i : i + 2] + b"ab" for i in range(0, len(base), 5)))
    return base, news


def _module(seed: int, size: int) -> bytes:
    """Bytes like a compiled module's: a few repeated tokens with numbers among them."""
    rng = random.Random(seed)
    tokens = [b"\x10\x23", b"LOAD_NAME", b"regulator", b"level", b"\x81\x00", b"set_period", b"report"]
    out = bytearray(b"M\x06")
    while len(out) < size:
        out += rng.choice(tokens) + bytes([rng.randrange(256)])
    return bytes(out[:size])


def build_bundle(files: dict[str, bytes], version: str = "1.0.0", app: str = "envsensor") -> bytes:
    """A bundle as firmware/python/tools/bundle.py writes one."""
    header = cbor2.dumps({"app": app, "version": version, "api": 17, "files": [[p, len(d)] for p, d in files.items()]})
    blob = b"FPK1" + struct.pack("<I", len(header)) + header + b"".join(files.values())
    return blob + hashlib.sha256(blob).digest()


def app_files(edit: int = 0) -> dict[str, bytes]:
    """An application: code, its libraries, data, and a safe hold. @p edit changes the regulator."""
    regulator = bytearray(_module(1, 12_000))
    for i in range(edit):
        regulator[3000 + 97 * i : 3000 + 97 * i] = b"\x42\x43"
    return {
        "main.py": b"import app_main\n",
        "app_main.mpy": _module(2, 6_000),
        "regulator.mpy": bytes(regulator),
        "supervisor.mpy": _module(3, 8_000),
        "app.json": b'{"name": "envsensor"}',
        "lib/busops.mpy": _module(4, 900),
        "lib/nodescale_features/envsns.mpy": _module(5, 1_100),
        "table.bin": _module(6, 2_000),
        "hold/main.py": b"import app_main\n",
        "hold/outhold.mpy": _module(7, 1_100),
    }


class TestBase:
    def test_the_base_is_the_images_files_in_its_order(self) -> None:
        files = app_files()
        bundle = build_bundle(files)
        # Each directory's entries by name, as _romfs.py lays the image out;
        # no data file, no safe hold, no bundle.json.
        order = ["app.json", "app_main.mpy", "lib/busops.mpy", "lib/nodescale_features/envsns.mpy", "main.py",
                 "regulator.mpy", "supervisor.mpy"]  # fmt: skip
        assert base_view(bundle) == b"".join(files[p] for p in order)

    def test_the_base_is_named_by_the_hash_the_node_reports(self) -> None:
        bundle = build_bundle(app_files())
        assert base_hash(bundle) == hashlib.sha256(bundle[:-32]).hexdigest()[:16]

    def test_its_file_name_carries_the_base(self) -> None:
        assert delta_filename("envsensor", "0.2.2", "0123456789abcdef") == "envsensor-0.2.2.0123456789abcdef.fpd"

    def test_bytes_that_are_not_a_bundle_are_refused(self) -> None:
        with pytest.raises(BundleError):
            base_view(b"FPK1" + b"\x00" * 100)


def signed(bundle: bytes) -> bytes:
    """The bundle signed as a gateway with a site key signs it; the 64 bytes are derived from the
    hash, not a key's, as nothing here checks them."""
    return sign_bundle(bundle, lambda digest: hashlib.sha512(digest).digest())


class TestSignedBase:
    """A node running a signed bundle reports the hash it carries, not the start of its signature."""

    def test_a_signed_bundle_is_named_by_the_hash_it_carries(self) -> None:
        bundle = signed(build_bundle(app_files()))
        assert base_hash(bundle) == parse_bundle(bundle).sha256[:16]
        assert base_hash(bundle) != bundle[-32:][:8].hex()  # signature bytes, which no node reports

    def test_a_delta_from_a_signed_base_names_it_and_rebuilds_the_signed_form(self) -> None:
        old, new = signed(build_bundle(app_files(), "1.0.0")), signed(build_bundle(app_files(edit=3), "1.0.1"))
        delta = make_delta(old, new)
        assert delta is not None
        assert delta[20:28].hex() == base_hash(old)
        assert expand_delta(delta, old) == new
        # Either form of a base holds the same files, so the same view.
        assert base_view(old) == base_view(build_bundle(app_files(), "1.0.0"))


class TestPatch:
    @pytest.mark.parametrize("seed", range(12))
    def test_any_change_patches_back(self, seed: int) -> None:
        rng = random.Random(seed)
        base = _module(seed, rng.randrange(1, 20_000))
        new = bytearray(base)
        for _ in range(rng.randrange(0, 30)):
            at = rng.randrange(len(new) + 1)
            kind = rng.randrange(3)
            if kind == 0:
                new[at:at] = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 50)))
            elif kind == 1:
                del new[at : at + rng.randrange(1, 50)]
            elif at < len(new):
                new[at] ^= 1 + rng.randrange(255)
        assert apply_patch(base, make_patch(base, bytes(new)), len(new)) == bytes(new)

    def test_unrelated_bytes_patch_back(self) -> None:
        base, new = random.Random(1).randbytes(5000), random.Random(2).randbytes(7000)
        assert apply_patch(base, make_patch(base, new), len(new)) == new

    @pytest.mark.parametrize("seed", range(12))
    def test_a_patch_is_never_longer_than_a_node_takes(self, seed: int) -> None:
        # A node refuses a patch longer than 16 bytes a bundle byte, plus 16:
        # make_patch keeps under it by making at most a record a byte, plus one.
        base, news = _hard_cases(seed)
        for new in news:
            patch = make_patch(base, new)
            assert len(patch) <= 16 * len(new) + 16
            assert _records(patch, len(new)) <= len(new) + 1

    @pytest.mark.parametrize("seed", range(12))
    def test_every_record_starts_inside_the_base(self, seed: int) -> None:
        # A node refuses a record whose base offset is past the base, even one
        # whose difference copies nothing (bundle_z.c's patch()): make_patch
        # starts each record at a match in the base, or at its start.
        base, news = _hard_cases(seed)
        news += [base + b"tail", b"head" + base, base[len(base) // 2 :] + base[: len(base) // 2]]
        for new in news:
            for start, d in _walk(make_patch(base, new), len(new)):
                assert 0 <= start <= len(base) and d <= len(base) - start

    def test_from_nothing_and_to_nothing(self) -> None:
        assert apply_patch(b"", make_patch(b"", b"abc" * 10), 30) == b"abc" * 10
        assert make_patch(b"abc", b"") == b""

    def test_a_patch_that_runs_past_the_base_is_refused(self) -> None:
        with pytest.raises(ValueError):
            apply_patch(b"abc", bytes([10]) + b"\x00" * 10 + bytes([0, 0]), 10)


class TestDelta:
    def test_a_small_change_sends_a_small_delta(self) -> None:
        base, bundle = build_bundle(app_files(), "1.0.0"), build_bundle(app_files(edit=3), "1.0.1")
        delta = make_delta(base, bundle)
        assert delta is not None and len(delta) < len(bundle) // 10
        assert expand_delta(delta, base) == bundle
        assert delta_names(delta, bundle) and not delta_names(delta, base)
        assert delta_names(delta, bundle, base_hash(base)) and not delta_names(delta, bundle, base_hash(bundle))

    def test_one_from_another_base_is_refused(self) -> None:
        base, bundle = build_bundle(app_files(), "1.0.0"), build_bundle(app_files(edit=3), "1.0.1")
        delta = make_delta(base, bundle)
        assert delta is not None
        with pytest.raises(ValueError, match="another base"):
            expand_delta(delta, build_bundle(app_files(edit=1), "1.0.2"))

    def test_one_not_worth_sending_is_none(self) -> None:
        base = build_bundle({"main.py": b"import app_main\n", "app_main.mpy": random.Random(3).randbytes(9000)})
        bundle = build_bundle({"main.py": b"import app_main\n", "app_main.mpy": random.Random(4).randbytes(9000)})
        assert make_delta(base, bundle) is None
        # Under a larger allowance it is made, and still makes the bundle.
        delta = make_delta(base, bundle, worth=10 * len(bundle))
        assert delta is not None and expand_delta(delta, base) == bundle

    def test_a_patch_longer_than_a_node_takes_writes_no_delta(self, monkeypatch: pytest.MonkeyPatch) -> None:
        # make_patch keeps under the node's bound, 16 bytes a bundle byte plus
        # 16; were it ever to go over, make_delta writes no delta at all rather
        # than one every node refuses. Zeros compress well, so worth is no bar.
        base, bundle = build_bundle(app_files(), "1.0.0"), build_bundle(app_files(edit=3), "1.0.1")
        limit = 16 * len(bundle) + 16
        monkeypatch.setattr(bundle_delta, "make_patch", lambda _base, _new: bytes(limit))
        assert make_delta(base, bundle, worth=len(bundle)) is not None
        monkeypatch.setattr(bundle_delta, "make_patch", lambda _base, _new: bytes(limit + 1))
        assert make_delta(base, bundle, worth=len(bundle)) is None

    def test_its_header_is_the_nodes(self) -> None:
        base, bundle = build_bundle(app_files(), "1.0.0"), build_bundle(app_files(edit=3), "1.0.1")
        delta = make_delta(base, bundle)
        assert delta is not None
        magic, method, props, zero, dict_size, size, crc, base_id, base_len = struct.unpack_from(
            "<4sBBHIII8sI", delta
        )
        assert (magic, method, props, zero) == (b"FPZ1", 2, 0, 0)
        assert 4096 <= dict_size <= 65536 and size == len(bundle)
        assert base_id.hex() == base_hash(base) and base_len == len(base_view(base))
