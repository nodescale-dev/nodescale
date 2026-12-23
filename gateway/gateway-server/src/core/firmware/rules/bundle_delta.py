# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-FileCopyrightText: 2003-2005 Colin Percival
# SPDX-License-Identifier: Apache-2.0 AND BSD-2-Clause

"""A bundle as a delta (.fpd): the new bundle as a patch from the one a node runs.

A node keeps the code of the bundle it runs as a ROMFS image in flash
(``firmware/node/mp/modules/_install.py``). A delta rebuilds the new
bundle, byte for byte, from that image's files: the node checks the result's
CRC-32 and then its SHA-256 as for any bundle, so the install, trial and
rollback are the bundle's own and nothing runs a mixture of versions.

The format is the node's (``firmware/core/ota/bundle.h``, "A bundle as a
delta"): a transit file (``bundle_transit.py``) of method 2, whose header
also names the base, and whose LZMA stream expands to a sequential patch::

    0   "FPZ1"
    4   method: 2, a delta
    5   the LZMA properties byte
    6   0, 0
    8   the dictionary's size, 4 KB to 64 KB
    12  the bundle's size N
    16  the bundle's CRC-32
    20  the base: the first 8 bytes of its bundle's hash
    28  the base's length
    32  the stream

The patch, once expanded, is records until the bundle is whole, each:

    varint d, then d bytes added (mod 256) to the base's from the base offset on
    varint e, then e bytes of the bundle as they are
    zigzag varint, the base offset's move after the d bytes

A node refuses a patch longer than 16 bytes for each byte of the bundle, plus
16. ``make_patch`` ends a record only where its scan has moved on by at least a
byte of the bundle, so it makes at most one record for each byte, plus one, and
a record's three varints take at most 15 bytes: a patch it makes is never that
long. ``make_delta`` checks the bound all the same, and writes no delta for a
patch over it, so no change to ``make_patch`` can send a delta a node refuses.

The base is the image's files in the image's order (each directory's entries
by name, as ``_romfs.py`` lays them out), their bytes concatenated, without
the installer's ``bundle.json``: everything in it the gateway can know from the
base's ``.fpk`` alone.

A delta rebuilds the form of the bundle the gateway serves: the signed form
(``.sfpk``) when it signs bundles, else the bundle as uploaded (``.fpk``). The
base view is the same for either form of the base, since both hold the same
files; the base is named by the hash its bundle carries (``base_hash``), which
a node reports whichever form it installed.

The matching is bsdiff's, and ``make_patch`` follows bsdiff.c's main loop
(BSD-2-Clause, THIRD-PARTY.md): an exact match found from an index
of the base's 8-byte strings, extended forwards and backwards while most bytes
still agree, so code whose offsets shifted costs few bytes after LZMA.

Pure: no I/O.
"""

from __future__ import annotations

import lzma
import struct
import zlib

from src.core.firmware.rules.bundle_rules import parse_bundle

__all__ = [
    "DELTA_EXTENSION",
    "apply_patch",
    "base_hash",
    "base_view",
    "delta_filename",
    "delta_names",
    "expand_delta",
    "make_delta",
    "make_patch",
]

DELTA_EXTENSION = ".fpd"

_MAGIC = b"FPZ1"
_METHOD_DELTA = 2
_HEADER = struct.Struct("<4sBBHIII8sI")
_DICT_MIN = 4096
_DICT_MAX = 64 * 1024
_LC, _LP, _PB = 0, 0, 0
_BASE_ID_LEN = 8


def _patch_max(size: int) -> int:
    """The longest patch a node takes for a bundle of ``size`` bytes (bundle.h's BUNDLE_Z_PATCH_MAX)."""
    return 16 * size + 16


# A delta larger than this share of the bundle in transit (or of the bundle,
# when it has none) is not written: the node gets the bundle instead.
_WORTH = 0.5

_SEED = 8  # the index's string length
_SEED_CANDIDATES = 32  # base positions tried per string, the last ones seen
_BOUNDARY_SLACK = 8  # bsdiff's: a match must beat the old offset by this much


def delta_filename(app: str, version: str, base: str) -> str:
    """``<app>-<version>.<base>.fpd``: the delta to that bundle from the one whose hash begins ``base``.

    ``base`` is the 16 hex digits a node reports in ``app.hash``.
    """
    return f"{app}-{version}.{base}{DELTA_EXTENSION}"


def base_hash(bundle: bytes) -> str:
    """The 16 hex digits a node running this bundle reports (``app.hash``): the
    start of the hash it carries after its files, signed or not, never its signature.

    Raises BundleError when the bytes are not a bundle.
    """
    return parse_bundle(bundle).sha256[: 2 * _BASE_ID_LEN]


def _in_image(path: str) -> bool:
    # _romfs.in_image(): code and app.json go in the image; data and the
    # safe hold go to LittleFS.
    return not path.startswith("hold/") and (path.endswith((".py", ".mpy")) or path == "app.json")


def base_view(bundle: bytes) -> bytes:
    """What a node running ``bundle`` holds for a delta to patch from.

    Raises BundleError when the bytes are not a bundle.
    """
    header = parse_bundle(bundle)
    (header_len,) = struct.unpack_from("<I", bundle, 4)
    offset = 8 + header_len
    tree: dict[str, object] = {}
    for path, length in header.files:
        if _in_image(path):
            at = tree
            parts = path.split("/")
            for d in parts[:-1]:
                at = at.setdefault(d, {})  # type: ignore[assignment]
            at[parts[-1]] = bundle[offset : offset + length]
        offset += length
    out = bytearray()

    def walk(node: dict[str, object]) -> None:
        for name in sorted(node):
            child = node[name]
            if isinstance(child, dict):
                walk(child)
            else:
                out.extend(child)  # type: ignore[arg-type]

    walk(tree)
    return bytes(out)


def _varint(n: int) -> bytes:
    out = bytearray()
    while n >= 0x80:
        out.append((n & 0x7F) | 0x80)
        n >>= 7
    out.append(n)
    return bytes(out)


def _zigzag(n: int) -> bytes:
    return _varint(n << 1 if n >= 0 else ((-n) << 1) - 1)


class _Index:
    """The base's positions by the 8-byte string that starts there."""

    def __init__(self, base: bytes) -> None:
        self.base = base
        self.at: dict[bytes, list[int]] = {}
        for i in range(len(base) - _SEED + 1):
            seen = self.at.setdefault(base[i : i + _SEED], [])
            if len(seen) == _SEED_CANDIDATES:
                del seen[0]
            seen.append(i)

    def longest(self, new: bytes, scan: int) -> tuple[int, int]:
        """The longest exact match of new[scan:] in the base, as (length, position)."""
        best_len, best_pos = 0, 0
        for pos in self.at.get(new[scan : scan + _SEED], ()):
            n = _common(self.base, pos, new, scan)
            if n > best_len:
                best_len, best_pos = n, pos
        return best_len, best_pos


def _common(a: bytes, i: int, b: bytes, j: int) -> int:
    """The length of the common prefix of a[i:] and b[j:]."""
    most = min(len(a) - i, len(b) - j)
    step = 64
    n = 0
    while n < most:
        k = min(step, most - n)
        if a[i + n : i + n + k] == b[j + n : j + n + k]:
            n += k
            step *= 2
        elif k == 1:
            break
        else:
            step = max(1, k // 2)
    return n


def make_patch(base: bytes, new: bytes) -> bytes:
    """The sequential patch (the records above, uncompressed) from ``base`` to ``new``."""
    index = _Index(base)
    out = bytearray()
    old_size, new_size = len(base), len(new)
    scan = length = lastscan = lastpos = lastoffset = pos = 0
    while scan < new_size:
        oldscore = 0
        scan += length
        scsc = scan
        while scan < new_size:
            length, pos = index.longest(new, scan) if scan + _SEED <= new_size else (0, 0)
            while scsc < scan + length:
                if scsc + lastoffset < old_size and base[scsc + lastoffset] == new[scsc]:
                    oldscore += 1
                scsc += 1
            if (length == oldscore and length != 0) or length > oldscore + _BOUNDARY_SLACK:
                break
            if scan + lastoffset < old_size and base[scan + lastoffset] == new[scan]:
                oldscore -= 1
            scan += 1
        if length != oldscore or scan == new_size:
            # Forwards from the last match, while more bytes agree than not.
            s = best = lenf = 0
            i = 0
            while lastscan + i < scan and lastpos + i < old_size:
                if base[lastpos + i] == new[lastscan + i]:
                    s += 1
                i += 1
                if s * 2 - i > best * 2 - lenf:
                    best, lenf = s, i
            # Backwards from this match.
            lenb = 0
            if scan < new_size:
                s = best = 0
                i = 1
                while scan >= lastscan + i and pos >= i:
                    if base[pos - i] == new[scan - i]:
                        s += 1
                    if s * 2 - i > best * 2 - lenb:
                        best, lenb = s, i
                    i += 1
            # Where the two overlap, split them at the best point.
            if lastscan + lenf > scan - lenb:
                overlap = (lastscan + lenf) - (scan - lenb)
                s = best = lens = 0
                for i in range(overlap):
                    if new[lastscan + lenf - overlap + i] == base[lastpos + lenf - overlap + i]:
                        s += 1
                    if new[scan - lenb + i] == base[pos - lenb + i]:
                        s -= 1
                    if s > best:
                        best, lens = s, i + 1
                lenf += lens - overlap
                lenb -= lens
            diff = bytes((new[lastscan + i] - base[lastpos + i]) & 0xFF for i in range(lenf))
            extra = new[lastscan + lenf : scan - lenb]
            out += _varint(lenf) + diff + _varint(len(extra)) + extra
            out += _zigzag((pos - lenb) - (lastpos + lenf))
            lastscan, lastpos, lastoffset = scan - lenb, pos - lenb, pos - scan
    return bytes(out)


def _read_varint(patch: bytes, at: int) -> tuple[int, int]:
    n = shift = 0
    while True:
        if at >= len(patch) or shift > 28:
            raise ValueError("the patch ends inside a number")
        b = patch[at]
        at += 1
        n |= (b & 0x7F) << shift
        shift += 7
        if b < 0x80:
            return n, at


def apply_patch(base: bytes, patch: bytes, size: int) -> bytes:
    """The ``size`` bytes ``patch`` makes of ``base``; ValueError for a patch that does not."""
    out = bytearray()
    at = frm = 0
    while len(out) < size:
        d, at = _read_varint(patch, at)
        if frm < 0 or frm + d > len(base) or at + d > len(patch) or len(out) + d > size:
            raise ValueError("a difference runs outside the base, the patch or the bundle")
        out += bytes((base[frm + i] + patch[at + i]) & 0xFF for i in range(d))
        at += d
        frm += d
        e, at = _read_varint(patch, at)
        if at + e > len(patch) or len(out) + e > size:
            raise ValueError("an extra runs outside the patch or the bundle")
        out += patch[at : at + e]
        at += e
        z, at = _read_varint(patch, at)
        frm += (z >> 1) ^ -(z & 1)
    return bytes(out)


def _filters(dict_size: int) -> list[dict[str, int]]:
    return [{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": _LC, "lp": _LP, "pb": _PB,
             "preset": 9 | lzma.PRESET_EXTREME}]  # fmt: skip


def make_delta(base_bundle: bytes, bundle: bytes, worth: int | None = None) -> bytes | None:
    """The delta to ``bundle`` from a node running ``base_bundle``, or None when it is not worth sending.

    ``worth``: the bytes it must come under, half the bundle in transit's
    (default: half the bundle's). None too for a patch longer than a node
    takes. Raises BundleError when either is not a bundle.
    """
    parse_bundle(bundle)
    base = base_view(base_bundle)
    patch = make_patch(base, bundle)
    if len(patch) > _patch_max(len(bundle)):
        return None
    dict_size = min(_DICT_MAX, max(_DICT_MIN, len(patch)))
    stream = lzma.compress(patch, format=lzma.FORMAT_RAW, filters=_filters(dict_size))
    props = (_PB * 5 + _LP) * 9 + _LC
    header = _HEADER.pack(
        _MAGIC, _METHOD_DELTA, props, 0, dict_size, len(bundle), zlib.crc32(bundle) & 0xFFFFFFFF,
        bytes.fromhex(base_hash(base_bundle)), len(base),
    )  # fmt: skip
    delta = header + stream
    limit = _WORTH * (worth if worth is not None else len(bundle))
    return delta if len(delta) <= limit else None


def expand_delta(delta: bytes, base_bundle: bytes) -> bytes:
    """The bundle a delta makes of ``base_bundle``, checked against its header.

    Raises ValueError, saying why, for a delta that is not one, is for another
    base, or does not make the bundle it names.
    """
    if len(delta) < _HEADER.size:
        raise ValueError("too short to be a delta")
    magic, method, props, zero, dict_size, size, crc, base_id, base_len = _HEADER.unpack_from(delta)
    if magic != _MAGIC or method != _METHOD_DELTA or zero != 0:
        raise ValueError("not a delta (no FPZ1 and method 2)")
    base = base_view(base_bundle)
    if bytes.fromhex(base_hash(base_bundle)) != base_id or len(base) != base_len:
        raise ValueError("it is for another base")
    lc, lp, pb = props % 9, (props // 9) % 5, props // 45
    filters = [{"id": lzma.FILTER_LZMA1, "dict_size": dict_size, "lc": lc, "lp": lp, "pb": pb}]
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=filters)
    try:
        patch = decoder.decompress(delta[_HEADER.size :])
    except lzma.LZMAError as exc:
        raise ValueError(f"its stream is corrupt: {exc}") from exc
    bundle = apply_patch(base, patch, size)
    if zlib.crc32(bundle) & 0xFFFFFFFF != crc:
        raise ValueError("it does not make the bundle its header names")
    return bundle


def delta_names(delta: bytes, bundle: bytes, base: str | None = None) -> bool:
    """Whether a delta's header names this bundle (its size and CRC-32), and ``base`` when given; it is not applied."""
    if len(delta) < _HEADER.size:
        return False
    magic, method, _props, _zero, _dict, size, crc, base_id, _len = _HEADER.unpack_from(delta)
    ours = magic == _MAGIC and method == _METHOD_DELTA and (base is None or base_id.hex() == base)
    return bool(ours and size == len(bundle) and crc == zlib.crc32(bundle) & 0xFFFFFFFF)
