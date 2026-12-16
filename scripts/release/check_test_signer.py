#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""check_test_signer.py: the test signer's key is the one this tree names, and both refused lists hold it.

    check_test_signer.py <fingerprint> [--root DIR]

Passes only when <fingerprint>, the live key's (test-image.yml reads it from TEST_KEY_FINGERPRINT),
is the fingerprint of firmware/python/tests/vectors/test-signer.pub.pem and is on both
firmware/python/tools/signing-denylist.txt, so the production profile refuses it, and
deploy/keys/refused.txt, so a gateway installed from this tree never trusts it. A key replaced
without updating those three files fails the run. A fingerprint is the SHA-256 of the key's DER
SubjectPublicKeyInfo, in lowercase hex; a list's lines that start with "#" are comments.

--root is the tree to read (default: the one this script is in). Standard library only, so a job
runs it with `python3 -I` and nothing installed. Exits 0 when all three agree, 1 when they do not
(the reasons on stderr), 2 on a usage error.
"""

from __future__ import annotations

import argparse
import base64
import binascii
import hashlib
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUBLIC = "firmware/python/tests/vectors/test-signer.pub.pem"
LISTS = ("firmware/python/tools/signing-denylist.txt", "deploy/keys/refused.txt")


class CheckError(Exception):
    pass


def pem_fingerprint(path: Path) -> str:
    """The fingerprint of the one PUBLIC KEY block in `path`."""
    blocks = re.findall(r"-----BEGIN PUBLIC KEY-----(.*?)-----END PUBLIC KEY-----", path.read_text(), re.S)
    if len(blocks) != 1:
        raise CheckError(f"{path} holds {len(blocks)} public keys, not one")
    try:
        der = base64.b64decode("".join(blocks[0].split()), validate=True)
    except binascii.Error:
        raise CheckError(f"{path}'s public key is not base64") from None
    return hashlib.sha256(der).hexdigest()


def listed(path: Path) -> set[str]:
    """The fingerprints a refused list names, read as strictly as its strictest reader.

    sign.py splits a line at its first space and the gateway's awk at any blank, and neither
    drops a carriage return, so a line either reads the same to both, `<fingerprint>` or
    `<fingerprint> <reason>` with a lowercase fingerprint, or it is refused here: a line one
    reader would miss must not pass this check.
    """
    data = path.read_bytes()
    if b"\r" in data:
        raise CheckError(f"{path} has carriage returns, which its readers would take as part of a fingerprint")
    out = set()
    for n, line in enumerate(data.decode("ascii", errors="replace").split("\n"), 1):
        if not line.strip(" \t") or line.startswith("#"):
            continue
        if not re.fullmatch(r"[0-9a-f]{64}( [^\t]*)?", line):
            raise CheckError(f"{path} line {n} is not '<fingerprint>' or '<fingerprint> <reason>'")
        out.add(line[:64])
    return out


def check(fingerprint: str, root: Path) -> list[str]:
    """What is wrong, or nothing."""
    problems = []
    committed = pem_fingerprint(root / PUBLIC)
    if committed != fingerprint:
        problems.append(f"{PUBLIC} is the key {committed}, not {fingerprint}")
    for rel in LISTS:
        if fingerprint not in listed(root / rel):
            problems.append(f"{rel} does not hold {fingerprint}")
    return problems


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Check the test signer's key against this tree's key and refused lists.")
    ap.add_argument("fingerprint", help="the live key's SHA-256 fingerprint, 64 lowercase hex digits")
    ap.add_argument("--root", type=Path, default=ROOT, help="the tree to read (default: this one)")
    args = ap.parse_args(argv)
    if not re.fullmatch(r"[0-9a-f]{64}", args.fingerprint):
        ap.error("the fingerprint is not 64 lowercase hex digits")
    try:
        problems = check(args.fingerprint, args.root)
    except (CheckError, OSError) as e:
        problems = [str(e)]
    if problems:
        for p in problems:
            print(f"check_test_signer: {p}", file=sys.stderr)
        print("check_test_signer: a new test key goes in all three (docs/release-signing.md)", file=sys.stderr)
        return 1
    print(f"check_test_signer: {args.fingerprint} is {PUBLIC}, and both refused lists hold it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
