# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Write a delta (.fpd) to a bundle, and the image of its base, as the gateway and the node make them.

    python3 host/delta_vector.py <bundle.fpk> <out.fpd> <out.romfs> <out.bad>
                                 [<out.sfpk> <out-signed.fpz> <out-signed.fpd> <out-signed.romfs>]

The base is the same application with one module changed and one dropped,
built by bundle.py into a scratch copy of its directory; <out.romfs> is the
image the installer would lay out for it (_romfs.py, with a bundle.json as
_install.py writes one), which the node's patcher (firmware/node/bundle_z.c)
reads in place. <out.bad> holds hand-made deltas whose patches run past the
base or the bundle, or run longer than any patch of their bundle, each a
4-byte length and the delta. The delta is the
gateway's own (bundle_delta.py), loaded with a CBOR reader and writer from
bundle.py when the gateway's cbor2 is not installed.

The four more files are the same as a gateway that signs serves them: the
bundle signed (bundle_rules.sign_bundle), its transit file and its delta from
the base signed, both made from the signed form, and the image a node running
the signed base holds. The signature is 64 bytes derived from the hash, not a
key's: the node's expander and patcher read it as bytes and check none.
"""

import importlib.util
import json
import lzma
import pathlib
import shutil
import sys
import tempfile
import types
import zlib

HERE = pathlib.Path(__file__).resolve()
FIRMWARE = HERE.parents[3]
GATEWAY = FIRMWARE.parent / "gateway" / "gateway-server"
sys.path.insert(0, str(FIRMWARE / "python" / "tools"))
sys.path.insert(0, str(FIRMWARE / "node" / "mp" / "modules"))
import _romfs  # noqa: E402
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

    sys.modules["cbor2"] = types.SimpleNamespace(CBORDecoder=_Decoder, dumps=bundle.cbor)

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


bundle_rules = _load("bundle_rules")
bundle_delta = _load("bundle_delta")

target = pathlib.Path(sys.argv[1]).read_bytes()
app = "bulk"  # host/test_app.py writes it beside the bundle
with tempfile.TemporaryDirectory() as tmp:
    apps = pathlib.Path(tmp) / "apps"
    shutil.copytree(pathlib.Path(sys.argv[1]).parent / "apps" / app, apps / app)
    mod = apps / app / "mod_03.py"
    mod.write_text(mod.read_text().replace("\n\n", "\n\n_DELTA_BASE = 3\n\n", 1))
    (apps / app / "mod_07.py").unlink()
    main = apps / app / "main.py"
    main.write_text(main.read_text().replace("import mod_07\n", ""))
    _, _, base = bundle.build(app, version="0.0.0-base", out_dir=tmp, apps=str(apps), check_slot=False)

header, files = bundle.read(base)
entries, crcs = [], {}
for path, data in files.items():
    if not path.startswith("hold/"):
        crcs[path] = zlib.crc32(data)
    if _romfs.in_image(path):
        entries.append((path, len(data), data))


def image_of(base_bundle):
    """The image a node running ``base_bundle`` holds: its code, and the installer's bundle.json naming its hash."""
    digest = bundle_rules.parse_bundle(base_bundle).sha256
    meta = json.dumps({"app": app, "version": header["version"], "hash": digest, "crc": crcs}).encode()
    size, pieces = _romfs.plan(entries + [("bundle.json", len(meta), meta)])
    out = b"".join(p if isinstance(p, bytes) else p[0] for p in pieces)
    assert len(out) == size
    return out


image = image_of(base)

delta = bundle_delta.make_delta(base, target)
if delta is None or bundle_delta.expand_delta(delta, base) != target:
    sys.exit(f"{sys.argv[1]}: no delta")
pathlib.Path(sys.argv[2]).write_bytes(delta)
pathlib.Path(sys.argv[3]).write_bytes(image)


def hand_made(patch):
    """A delta to the bundle from the base, with @p patch as its patch: the node's header, LZMA as the gateway's."""
    stream = lzma.compress(patch, format=lzma.FORMAT_RAW, filters=bundle_delta._filters(64 * 1024))
    header = bundle_delta._HEADER.pack(b"FPZ1", 2, 0, 0, 64 * 1024, len(target), zlib.crc32(target),
                                       base[-32:][:8], base_len)
    return header + stream


v, z = bundle_delta._varint, bundle_delta._zigzag
base_len = len(bundle_delta.base_view(base))
bad = [
    v(base_len + 1),                                          # a difference one byte past the base
    v(0) + v(0) + z(-1) + v(1) + b"\0",                       # a move below the base's start
    v(0) + v(len(target) + 1),                                # an extra past the bundle
    v(0) + v(len(target) - 5) + bytes(len(target) - 5) + z(0) + v(6),   # a difference past the bundle
    bytes([0x80] * 5 + [0x01]),                               # a number longer than 32 bits
    (v(0) + v(0) + z(0)) * ((16 * len(target) + 16) // 3 + 1),   # empty records, longer than its bundle allows
]
with open(sys.argv[4], "wb") as f:
    for d in (hand_made(p) for p in bad):
        f.write(len(d).to_bytes(4, "little") + d)
if len(sys.argv) > 5:
    sha512 = __import__("hashlib").sha512
    signed, signed_base = (bundle_rules.sign_bundle(b, lambda d: sha512(d).digest()) for b in (target, base))
    _load("bundle_transit")
    bundle_transit = sys.modules["src.core.firmware.rules.bundle_transit"]
    transit = bundle_transit.compress_bundle(signed)
    signed_delta = bundle_delta.make_delta(signed_base, signed)
    if transit is None or bundle_transit.expand_transit(transit) != signed:
        sys.exit(f"{sys.argv[1]}: no signed transit file")
    if signed_delta is None or bundle_delta.expand_delta(signed_delta, signed_base) != signed:
        sys.exit(f"{sys.argv[1]}: no signed delta")
    for path, data in zip(sys.argv[5:9], (signed, transit, signed_delta, image_of(signed_base))):
        pathlib.Path(path).write_bytes(data)
print(f"delta {len(delta)} B to {len(target)} B, from a base of {len(bundle_delta.base_view(base))} B")
