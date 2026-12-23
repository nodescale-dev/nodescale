# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Write a core delta (.gbd) and the cores it runs between, as the gateway makes them.

    python3 host/core_vector.py <out.base> <out.image> <out.gbd> <out.bad> <out.big> <out.gap>

Synthetic GBLs: a header tag, an application tag carrying the reference
port's main product ID (fw_slot_owner.h), program tags at the core's address
(flash_layout.h's LAYOUT_CORE_BASE) holding code-like bytes, and an end tag
with its CRC-32. <out.base> is the base core's program bytes, the running core
the node reads in place; <out.image> the target's, which the GBL the node
rebuilds must expand to; <out.gbd> the delta from one to the other, made by
the gateway's own core_delta.py. <out.bad> holds the deltas the node must
refuse, each a 4-byte length and the bytes, in this order:

    0  a delta from another base (one word of the base changed)
    1  the good delta with a byte of its stream changed
    2  the good delta cut halfway through its stream
    3  the good delta with its image's SHA-256 changed
    4  a delta to a core at another address
    5  a delta to a core built for another product
    6  a delta whose rebuilt GBL and itself do not fit the slot together: a
       barely compressible target one word from its base
    7  that delta's base core's program bytes

<out.big> holds a larger pair in the same form: the base core's program
bytes, the target's, and the delta. The target is about 660 KB, half of it
barely compressible, so its rebuilt GBL is about 71 pages; its base differs in
14000 scattered words, so the delta spans about 9 pages. A commit of it beneath
a small application moves the delta into pages past the application's lead.
<out.gap> holds a third pair in that form, whose target has a 96 KB run of
0xFF between code: a few bytes of the stream the node encodes stand for the
whole run.
"""

import hashlib
import importlib.util
import lzma
import pathlib
import random
import re
import struct
import sys
import types
import zlib

HERE = pathlib.Path(__file__).resolve()
FIRMWARE = HERE.parents[3]
GATEWAY = FIRMWARE.parent / "gateway" / "gateway-server"
PORT = FIRMWARE.parent / "ports" / "wp2" / "wp2_fg25_app"
sys.path.insert(0, str(FIRMWARE / "python" / "tools"))
import bundle  # noqa: E402

try:
    import cbor2  # noqa: F401
except ImportError:
    class _Decoder:
        def __init__(self, stream):
            self.stream = stream

        def decode(self):
            raw = self.stream.read()
            value, end = bundle.uncbor(raw)
            self.stream.seek(end)
            return value

    sys.modules["cbor2"] = types.SimpleNamespace(CBORDecoder=_Decoder)

sys.path.insert(0, str(GATEWAY))
RULES = GATEWAY / "src" / "core" / "firmware" / "rules"
# The rules package without its __init__, which needs the whole gateway.
_package = types.ModuleType("src.core.firmware.rules")
_package.__path__ = [str(RULES)]
sys.modules["src.core.firmware.rules"] = _package


def _load(name):
    full = "src.core.firmware.rules." + name
    spec = importlib.util.spec_from_file_location(full, RULES / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    sys.modules[full] = module
    spec.loader.exec_module(module)
    return module


_load("bundle_rules")
_load("bundle_delta")
core_delta = _load("core_delta")

CORE_BASE = int(re.search(r"#define LAYOUT_CORE_BASE\s+\((0x[0-9A-Fa-f]+)u\)",
                          (PORT / "flash_layout.h").read_text()).group(1), 16)
_product = re.search(r"#define FW_PRODUCT_ID_MAIN\s+\{([^}]*)\}", (PORT / "fw_slot_owner.h").read_text()).group(1)
PRODUCT = bytes(ord(t.strip()[1]) if t.strip().startswith("'") else int(t, 0) for t in _product.split(","))
assert len(PRODUCT) == 16

TAG_HEADER, TAG_APPLICATION, TAG_PROG, TAG_PROG_LZMA, TAG_END = 0x03A617EB, 0xF40A0AF4, 0xFE0101FE, 0xFD0707FD, 0xFC0404FC


def gbl(image, address=CORE_BASE, product=PRODUCT, compressed=False):
    """A GBL of @p image at @p address: header, application, two program tags
    (or one LZMA program tag, as the vendor tool writes), end."""

    def tag(tag_id, value):
        return struct.pack("<II", tag_id, len(value)) + value

    out = tag(TAG_HEADER, struct.pack("<II", 0x03000000, 0x00000001))
    out += tag(TAG_APPLICATION, struct.pack("<III", 32, 0x00010700, 0) + product)
    if compressed:
        filters = [{"id": lzma.FILTER_LZMA1, "dict_size": 8192, "lc": 1, "lp": 1, "pb": 2}]
        out += tag(TAG_PROG_LZMA, struct.pack("<I", address) + lzma.compress(image, format=lzma.FORMAT_ALONE,
                                                                             filters=filters))
    else:
        half = (len(image) // 2) & ~3
        out += tag(TAG_PROG, struct.pack("<I", address) + image[:half])
        out += tag(TAG_PROG, struct.pack("<I", address + half) + image[half:])
    out += struct.pack("<II", TAG_END, 4)
    return out + struct.pack("<I", zlib.crc32(out))


def code_like(rng, size):
    """Bytes that compress as a core does: instruction words from a skewed
    vocabulary, literal pools of addresses, and string tables."""
    ops = [rng.getrandbits(16) for _ in range(400)]
    weights = [1.0 / (k + 1) for k in range(len(ops))]
    pool = [0x08000000 | (rng.getrandbits(20) & ~3) for _ in range(600)]
    words = ["slot", "image", "core", "delta", "the", "commit", "write", "erase", "page", "node", "gateway", "fetch"]
    out = bytearray()
    while len(out) < size:
        kind = rng.random()
        if kind < 0.8:
            for op in rng.choices(ops, weights, k=rng.randrange(8, 120)):
                out += struct.pack("<H", op)
        elif kind < 0.95:
            for _ in range(rng.randrange(1, 8)):
                out += struct.pack("<I", rng.choice(pool))
        else:
            text = " ".join(rng.choice(words) for _ in range(rng.randrange(3, 12))).encode() + b"\0"
            out += text + b"\0" * (-len(text) % 4)
    return bytes(out[:size])


def edited(rng, image, words, insert=0):
    """@p image with @p words words changed and @p insert bytes put in its middle."""
    out = bytearray(image)
    for _ in range(words):
        at = rng.randrange(0, len(out) - 4) & ~3
        out[at : at + 4] = struct.pack("<I", rng.getrandbits(32))
    if insert:
        at = (len(out) // 2) & ~3
        out[at:at] = code_like(rng, insert)
    return bytes(out)


def delta_or_die(base, target, what):
    d = core_delta.make_core_delta(base, target)
    if d is None:
        sys.exit(f"core_vector: no delta for {what}")
    return d


rng = random.Random(0xFD0707FD)
image = code_like(rng, 400 * 1024)
base = edited(rng, image, 150, insert=2048)
base_gbl, target_gbl = gbl(base), gbl(image)
good = delta_or_die(base_gbl, target_gbl, "the good case")
head, made = core_delta.expand_core_delta(good, base_gbl)
assert made == image and head == target_gbl[: len(head)]

_HEADER = core_delta._HEADER
stream_at = _HEADER.size + good[5]

other_base = delta_or_die(gbl(edited(random.Random(7), base, 1)), target_gbl, "another base")
corrupt = bytearray(good)
corrupt[stream_at + (len(good) - stream_at) // 2] ^= 0x5A
truncated = good[: stream_at + (len(good) - stream_at) // 2]
bad_sha = bytearray(good)
bad_sha[36 + 5] ^= 0x01
other_address = delta_or_die(gbl(base, address=CORE_BASE + 0x2000), gbl(image, address=CORE_BASE + 0x2000),
                             "another address")
other_product = delta_or_die(base_gbl, gbl(image, product=b"Another board\0\0\1"), "another product")

# No fit: 79 pages of random bytes rebuild into a GBL of 80 pages or more,
# beside a delta of one. The gateway does not make it (its own fit check), so
# it is put together from the module's parts as make_core_delta() would.
big_base = random.Random(11).randbytes(79 * 8192)
big = edited(random.Random(12), big_base, 1)
assert core_delta.make_core_delta(gbl(big_base), gbl(big)) is None
patch = core_delta.make_patch(big_base, big)
filters = [{"id": lzma.FILTER_LZMA1, "dict_size": core_delta._DICT, "lc": core_delta._LC, "lp": core_delta._LP,
            "pb": core_delta._PB, "preset": 9 | lzma.PRESET_EXTREME}]
big_head = gbl(big)[: len(head)]
no_fit = _HEADER.pack(
    b"GBD1", (core_delta._PB * 5 + core_delta._LP) * 9 + core_delta._LC, len(big_head), 0, core_delta._DICT, len(big),
    zlib.crc32(big), CORE_BASE, len(big_base), hashlib.sha256(big_base).digest()[:8], hashlib.sha256(big).digest(),
) + big_head + lzma.compress(patch, format=lzma.FORMAT_RAW, filters=filters)
assert core_delta.expand_core_delta(no_fit, gbl(big_base))[1] == big

# The larger pair.
big_rng = random.Random(5)
large = bytearray()
while len(large) < 660 * 1024:
    large += big_rng.randbytes(256) if big_rng.random() < 0.45 else code_like(big_rng, 1024)
large = bytes(large[: 660 * 1024])
large_base = edited(big_rng, large, 14000)
large_gbd = delta_or_die(gbl(large_base, compressed=True), gbl(large, compressed=True), "the larger pair")
assert core_delta.expand_core_delta(large_gbd, gbl(large_base))[1] == large

pathlib.Path(sys.argv[1]).write_bytes(base)
pathlib.Path(sys.argv[2]).write_bytes(image)
pathlib.Path(sys.argv[3]).write_bytes(good)
with open(sys.argv[4], "wb") as f:
    for d in (other_base, corrupt, truncated, bad_sha, other_address, other_product, no_fit, big_base):
        f.write(len(d).to_bytes(4, "little") + bytes(d))
with open(sys.argv[5], "wb") as f:
    for d in (large_base, large, large_gbd):
        f.write(len(d).to_bytes(4, "little") + d)
gap_rng = random.Random(0x6A9)
gap = code_like(gap_rng, 40 * 1024) + b"\xff" * (96 * 1024) + code_like(gap_rng, 40 * 1024)
gap_base = edited(gap_rng, gap, 50)
gap_gbd = delta_or_die(gbl(gap_base, compressed=True), gbl(gap, compressed=True), "the pair with a run of 0xFF")
assert core_delta.expand_core_delta(gap_gbd, gbl(gap_base))[1] == gap
with open(sys.argv[6], "wb") as f:
    for d in (gap_base, gap, gap_gbd):
        f.write(len(d).to_bytes(4, "little") + d)
print(f"larger core delta {len(large_gbd)} B to an image of {len(large)} B")
print(f"core delta {len(good)} B to an image of {len(image)} B (its GBL {len(target_gbl)} B), "
      f"from a base of {len(base)} B")
