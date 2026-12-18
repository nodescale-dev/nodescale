#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""artifact_digests.py: what a workflow job hands the next, and the check the next job makes.

    artifact_digests.py list <folder>
    artifact_digests.py check <folder> [--digests JSON]   (else the DIGESTS environment variable)

`list` prints one line of JSON: each regular file under <folder>, by its path relative to it
(with "/" between parts), and its SHA-256. A job passes that line to the next as a job output.

`check` passes only when <folder> holds exactly the files the list names, each with the SHA-256
it gives: a changed, missing or extra file fails it, and so does an empty list (a job that
reported nothing), a list that is not this tool's, and anything in the folder that is neither a
regular file nor a folder (a link, say). Names are compared as they are, whatever they hold.

Standard library only, so a job runs it with `python3 -I` and nothing installed. Exits 0 when
the folder matches, 1 when it does not (the reason on stderr), 2 on a usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import stat
import sys
from pathlib import Path


class DigestError(Exception):
    pass


def digests(folder: Path) -> dict[str, str]:
    """Every regular file under `folder` and its SHA-256; anything else is an error."""
    if not folder.is_dir():
        raise DigestError(f"{folder} is not a folder")
    out: dict[str, str] = {}
    for dirpath, dirnames, filenames in os.walk(folder, followlinks=False):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            rel = path.relative_to(folder).as_posix()
            mode = os.lstat(path).st_mode
            if stat.S_ISDIR(mode):
                continue
            if not stat.S_ISREG(mode):
                raise DigestError(f"{rel} is neither a file nor a folder")
            h = hashlib.sha256()
            with open(path, "rb") as f:
                for block in iter(lambda: f.read(1 << 20), b""):
                    h.update(block)
            out[rel] = h.hexdigest()
    return out


def parse(text: str) -> dict[str, str]:
    try:
        listed = json.loads(text)
    except ValueError:
        raise DigestError("the digests are not JSON from artifact_digests.py list") from None
    if not isinstance(listed, dict) or not all(
        isinstance(k, str) and isinstance(v, str) and len(v) == 64 and all(c in "0123456789abcdef" for c in v)
        for k, v in listed.items()
    ):
        raise DigestError("the digests are not a map of path to SHA-256, as artifact_digests.py list writes")
    if not listed:
        raise DigestError("the digests name no file: the job before reported nothing")
    return listed


def check(folder: Path, text: str) -> int:
    """Raise DigestError unless `folder` holds exactly what `text` lists; return the count."""
    want = parse(text)
    have = digests(folder)
    missing = sorted(set(want) - set(have))
    extra = sorted(set(have) - set(want))
    changed = sorted(p for p in set(want) & set(have) if want[p] != have[p])
    problems = [f"missing {p!r}" for p in missing] + [f"not reported {p!r}" for p in extra]
    problems += [f"changed {p!r}" for p in changed]
    if problems:
        raise DigestError(f"{folder} is not what the job before reported: " + "; ".join(problems))
    return len(want)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="List a folder's SHA-256 digests, or check a folder against a list.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list").add_argument("folder", type=Path)
    c = sub.add_parser("check")
    c.add_argument("folder", type=Path)
    c.add_argument("--digests", help="the JSON `list` printed (default: the DIGESTS environment variable)")
    args = ap.parse_args(argv)
    try:
        if args.cmd == "list":
            print(json.dumps(digests(args.folder), sort_keys=True, separators=(",", ":")))
        else:
            text = args.digests if args.digests is not None else os.environ.get("DIGESTS", "")
            n = check(args.folder, text)
            print(f"artifact_digests: {n} file(s) in {args.folder} match the digests reported")
    except DigestError as e:
        print(f"artifact_digests: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
