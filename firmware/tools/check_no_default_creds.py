#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Fail on a secure image that carries a default network credential.

    python3 tools/check_no_default_creds.py <image.bin> [--thread-key-header FILE]
    python3 tools/check_no_default_creds.py --self-test

A secure image takes its network credentials from the owner, so it must hold
none of the ones this repository ships, all of them public:

  - the default Thread network key (COPROC_LINK_THREAD_DEFAULT_KEY), which the
    join by name builds its dataset with: anyone can join a network
    formed with it. That is the framework's key in core/coproc_link/coproc_link.h and,
    with --thread-key-header, a product's own, from the header
    cmake/thread_key.cmake writes into the build folder (secure_build.sh passes
    it when the build has one);
  - any certificate or key of the SDK's Wi-SUN demonstration chain
    (demo_blocks(), below), as DER or as any line of its PEM text. A secure
    Wi-SUN node carries no credential at all: it is enrolled over USB.

It must also hold none of the join by name (NAME_JOIN): the scan for a network
by its name, on the coprocessor or a one-chip node, and the main SoC's `thread
name`, each found by text only it logs or prints. A secure node joins Thread only with the dataset
typed at its USB. The release images are stripped and built with LTO, so their
symbols say nothing; the text is in the image that ships. A dev image holds all
of these, which is how the check shows it can see them. tools/secure_build.sh
runs it on every secure application image.

Exits 0 when the image is clean, 1 when it carries one (each is named), 2 on
a usage error.

The demonstration chain comes from the SDK: the build writes each Wi-SUN
project's configuration (config/wisun/wisun_settings.wisunconf) from an SDK
template (the project's slc_inputs.toml names it, tools/slc_inputs.py), and
the chain is read from those configurations once a build has written them, and
from the templates in the SDK that SISDK_DIR or a project's simplicity_sdk link
names. With neither, the scan of an image fails: a secure build always
generates its project first, so it always finds the chain.

NODESCALE_WISUN_DEMO_CHAIN may name one more file, of PEM blocks, whose blocks
are refused as well: a test with no SDK (tools/secure_build.test.sh) gives a
stand-in chain there. It only adds to the chain, never takes the place of what
the build and the SDK hold.
"""

from __future__ import annotations

import argparse
import base64
import glob
import json
import os
import re
import sys
import tempfile
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
FIRMWARE = os.path.normpath(os.path.join(HERE, ".."))

# The Wi-SUN projects, whose configurations carry the demonstration chain: JSON,
# whose PEM strings the generator copies into the generated sl_wisun_config.c.
WISUN_PROJECTS = ("../ports/wp2/wp2_fg25_app", "../ports/dk_fg25/dk_fg25_app")
WISUN_CONFIG = "config/wisun/wisun_settings.wisunconf"

_BLOCK = re.compile(r"-----BEGIN ([A-Z ]+)-----(.*?)-----END \1-----", re.S)


class CredentialError(Exception):
    pass


def pem_blocks(text: str) -> list[tuple[str, bytes]]:
    """Every PEM block in text, as (label, DER bytes)."""
    out = []
    for m in _BLOCK.finditer(text):
        body = re.sub(r"\s+", "", m.group(2))
        try:
            out.append((m.group(1), base64.b64decode(body, validate=True)))
        except ValueError as e:
            raise CredentialError(f"a {m.group(1)} block is not base64: {e}") from e
    return out


def demo_configs(firmware: str = FIRMWARE, sdk: str | None = None) -> list[str]:
    """Where the demonstration chain may be read: each Wi-SUN project's configuration, and the
    SDK template it is written from, in the SDK `sdk`, SISDK_DIR or the project's link names."""
    paths = []
    stand_in = os.environ.get("NODESCALE_WISUN_DEMO_CHAIN")
    if stand_in:
        paths.append(stand_in)
    for rel in WISUN_PROJECTS:
        project = os.path.join(firmware, rel)
        paths.append(os.path.join(project, WISUN_CONFIG))
        try:
            with open(os.path.join(project, "slc_inputs.toml"), "rb") as f:
                entries = tomllib.load(f).get("file", [])
        except OSError:
            entries = []
        sdks = [d for d in (sdk, os.environ.get("SISDK_DIR")) if d]
        sdks += sorted(glob.glob(os.path.join(project, "simplicity_sdk_*")))
        for entry in entries:
            if entry.get("out") == WISUN_CONFIG:
                paths += [os.path.join(d, entry["sdk"]) for d in sdks]
    return paths


def demo_blocks(firmware: str = FIRMWARE, sdk: str | None = None) -> list[tuple[str, bytes]]:
    """The demonstration chain's blocks, from every configuration demo_configs() finds, without repeats."""
    seen: list[tuple[str, bytes]] = []
    for path in demo_configs(firmware, sdk):
        if not os.path.isfile(path):
            continue
        with open(path, encoding="utf-8") as f:
            text = f.read()
        if path.endswith(".wisunconf"):
            text = "\n".join(v for v in json.loads(text).values() if isinstance(v, str))
        for block in pem_blocks(text):
            if block not in seen:
                seen.append(block)
    if not seen:
        raise CredentialError(
            "no Wi-SUN demonstration chain to check against: build a Wi-SUN project first "
            "(its configuration is written from the SDK), or set SISDK_DIR to the SDK "
            "(a test with no SDK names a stand-in chain in NODESCALE_WISUN_DEMO_CHAIN)")
    return seen


COPROC_LINK_H = os.path.join(FIRMWARE, "core", "coproc_link", "coproc_link.h")

# The join by name, by text only it has: the scan for the network's name
# (begin_discovery, discover_done), which builds its dataset with the default
# key, in wp2_mg24_app/svc_net.c and, on one chip, ports/thread/node/
# net_thread_ot.c, which log the same lines; and
# ports/thread/node/net_thread_mesh.c's `thread name`.
NAME_JOIN = (
    ("the join by name", b'Thread: scanning %s for "%s"'),
    ("the join by name", b'" not heard; scanning again in'),
    ("the main SoC's thread name", b"Thread network name set to"),
)

# Where each NAME_JOIN text is logged or printed, relative to the repository.
# The self-test reads each C string in these files, so a line reworded in one
# of them, and no longer what the scan looks for, fails the self-test.
NAME_JOIN_SOURCES = (
    ("ports/wp2/wp2_mg24_app/svc_net.c", "ports/thread/node/net_thread_ot.c"),
    ("ports/wp2/wp2_mg24_app/svc_net.c", "ports/thread/node/net_thread_ot.c"),
    ("ports/thread/node/net_thread_mesh.c",),
)


# A string literal (its body the group), a character literal or a comment: the
# last two are matched so that a quote inside one starts no string.
C_TOKEN = re.compile(r'"((?:\\.|[^"\\\n])*)"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//(?:\\\n|[^\n])*', re.S)


def without_if_0(text: str) -> str:
    """`text` without what its `#if 0` blocks leave out; an #else or #elif of one is kept."""
    out: list[str] = []
    depth = 0  # of the conditionals open since an `#if 0`, itself the first
    for line in text.split("\n"):
        word = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*)", line)
        if depth == 0:
            if word and word[1] == "if" and word[2].strip(" \t()") == "0":
                depth = 1
            else:
                out.append(line)
        elif word and word[1].startswith("if"):
            depth += 1
        elif word and (word[1] == "endif" or depth == 1):
            depth -= 1
    return "\n".join(out)


def c_strings(path: str) -> list[bytes]:
    """Every string literal the C file at `path` compiles, with \\" and \\\\ undone: none from a
    comment or an `#if 0` block, so an old log line quoted or left in one does not count as
    the line."""
    with open(path, encoding="utf-8") as f:
        text = f.read()
    text = without_if_0(C_TOKEN.sub(lambda m: m[0] if m[0][0] in "\"'" else " ", text))
    return [re.sub(r"\\([\\\"])", r"\1", m[1]).encode() for m in C_TOKEN.finditer(text) if m[1] is not None]


def thread_default_key(header: str = COPROC_LINK_H) -> bytes:
    """The 16 bytes of the COPROC_LINK_THREAD_DEFAULT_KEY that `header` defines."""
    with open(header, encoding="utf-8") as f:
        text = f.read()
    m = re.search(r"#define\s+COPROC_LINK_THREAD_DEFAULT_KEY\s*\\\s*\{([^}]*)\}", text)
    if not m:
        raise SystemExit(f"check_no_default_creds: no COPROC_LINK_THREAD_DEFAULT_KEY in {header}")
    key = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})", m.group(1)))
    if len(key) != 16:
        raise SystemExit(f"check_no_default_creds: COPROC_LINK_THREAD_DEFAULT_KEY is {len(key)} bytes, not 16")
    return key


Blocks = list[tuple[str, bytes]]


def forbidden(thread_key_headers: tuple[str, ...] = (), demo: Blocks | None = None) -> list[tuple[str, bytes]]:
    """(what, bytes) for every default credential a secure image must not hold; `demo` stands
    in for the Wi-SUN demonstration chain (demo_blocks()) in the self-test."""
    out = [("the framework's default Thread network key", thread_default_key())]
    out += [(f"the default Thread network key of {h}", thread_default_key(h)) for h in thread_key_headers]
    for label, der in demo_blocks() if demo is None else demo:
        what = f"the Wi-SUN demo chain's {label} ({len(der)} bytes)"
        out.append((what + " as DER", der))
        b64 = base64.b64encode(der).decode()
        for i in range(0, len(b64), 64):
            line = b64[i : i + 64]
            if len(line) >= 16:  # a short tail could match by chance
                out.append((f"{what}, PEM line {i // 64 + 1}", line.encode()))
    return out


def scan(image: bytes, thread_key_headers: tuple[str, ...] = (), demo: Blocks | None = None) -> list[str]:
    found = [what for what, needle in forbidden(thread_key_headers, demo) if needle in image]
    found += [f"{what} ({text.decode()!r})" for what, text in NAME_JOIN if text in image]
    return found


def self_test() -> int:
    key = thread_default_key()
    # The demo chain comes from the SDK (demo_configs() says where). Without one here,
    # a stand-in block shows the scan finds a chain's DER and PEM lines just the same.
    try:
        chain = demo_blocks()
    except CredentialError:
        print("  (no SDK here, nor a configuration a build wrote: the demo chain cases use a stand-in block)")
        chain = [("CERTIFICATE", bytes(range(256)) * 2)]
    demo = forbidden(demo=chain)[1:]
    clean = b"\x00image NODESCALE-SECURE-PROFILE:test-key\x00" * 64
    cases = [
        ("a clean image passes", clean, True),
        ("the default key fails", clean + key + clean, False),
        ("a demo certificate as DER fails", clean + demo[0][1] + clean, False),
        ("one demo PEM line fails", clean + demo[1][1] + clean, False),
    ]
    fails = 0
    for name, blob, ok in cases:
        got = not scan(blob, demo=chain)
        print(f"  {'ok' if got == ok else 'FAIL'}: {name}")
        fails += got != ok
    # A product's key, in the form cmake/thread_key.cmake writes; any 16 bytes but the framework's.
    product_key = bytes(range(0x30, 0x40))
    with tempfile.TemporaryDirectory() as tmp:
        header = os.path.join(tmp, "coproc_link_thread_key.h")
        with open(header, "w", encoding="utf-8") as f:
            f.write("#define COPROC_LINK_THREAD_DEFAULT_KEY \\\n  { %s }\n" % ", ".join(f"0x{b:02x}" for b in product_key))
        for name, blob, headers, ok in (
            ("a product's key fails with its header", clean + product_key + clean, (header,), False),
            ("a product's key passes without its header", clean + product_key + clean, (), True),
            ("the framework's key still fails with a product's header", clean + key + clean, (header,), False),
        ):
            got = not scan(blob, headers, chain)
            print(f"  {'ok' if got == ok else 'FAIL'}: {name}")
            fails += got != ok
    for what, text in NAME_JOIN:
        got = bool(scan(clean + text + clean, demo=chain))
        print(f"  {'ok' if got else 'FAIL'}: {what} fails")
        fails += not got
    # A text only a comment or an `#if 0` block holds is not logged; a quote as a
    # character starts no string.
    with tempfile.TemporaryDirectory() as tmp:
        probe = os.path.join(tmp, "probe.c")
        with open(probe, "w", encoding="utf-8") as f:
            f.write('// was: "a line comment"\n/* "a\nblock" */ char q = \'"\'; log("one \\"%s\\"");\n'
                    '#if 0 // "off"\n#ifdef X\nlog("in");\n#else\nlog("in too");\n#endif\nlog("out");\n'
                    '#else\nlog("two");\n#endif\n#if (0)\nlog("out too");\n#endif\nlog("three");\n')
        got = c_strings(probe) == [b'one "%s"', b"two", b"three"]
        print(f"  {'ok' if got else 'FAIL'}: a text in a comment or an #if 0 block is not read as a string")
        fails += not got
    # Each text is still what its sources log, so the scan would find it in their image.
    repo = os.path.dirname(FIRMWARE)
    for (what, text), sources in zip(NAME_JOIN, NAME_JOIN_SOURCES, strict=True):
        for src in sources:
            got = any(text in line for line in c_strings(os.path.join(repo, src)))
            print(f"  {'ok' if got else 'FAIL'}: {src} logs {what}'s text {text.decode()!r}")
            fails += not got
    print(f"check_no_default_creds --self-test: {'ok' if not fails else f'{fails} failed'}")
    return 1 if fails else 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=(__doc__ or "").split("\n", 1)[0])
    ap.add_argument("image", nargs="?")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--thread-key-header", action="append", default=[], metavar="FILE",
                    help="a build's coproc_link_thread_key.h: its key is refused too")
    args = ap.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.image:
        ap.print_usage(sys.stderr)
        return 2
    with open(args.image, "rb") as f:
        image = f.read()
    found = scan(image, tuple(args.thread_key_header))
    if found:
        for what in found:
            print(f"check_no_default_creds: {args.image} carries {what}", file=sys.stderr)
        return 1
    print(f"check_no_default_creds: {os.path.basename(args.image)} holds no default credential and no join by name")
    return 0


if __name__ == "__main__":
    sys.exit(main())
