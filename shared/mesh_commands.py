#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Which node console commands answer over the mesh in a secure build.

The gateway runs console commands on a node through the node protocol's `cmd`
request. A dev build answers every command that way, as it does on USB. A
secure build (the firmware's NODESCALE_SECURE_BUILD) answers only the commands
classed mesh-read here, and refuses everything else with one reply,
REFUSAL. USB is never filtered.

Each entry is a whole command line as words: a word must match exactly, `*`
matches any one word, and the line must have exactly as many words as the
pattern. So `dm * *` lets the gateway read one property, while
`dm <set> <prop> <value>`, which writes it, matches no mesh-read entry. A line
that matches no mesh-read entry is refused, whatever it is: a command added
later, a command an application registers, a typo. That is the point: a new
command is closed over the mesh until someone classes it here.

The usb-only entries change nothing at run time (anything not mesh-read is
refused); they record that each such command was looked at and kept off the
mesh, and they let tools/check_mesh_classes.py fail on a registered command
that appears nowhere in this table.

    mesh_commands.py --generate <out.h>   write the C header the firmware compiles
    mesh_commands.py --check <out.h>      fail when the header is not what --generate writes
    mesh_commands.py --vectors            print the host tests' vectors: every entry, and lines
                                          that must be refused, with the answer expected
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

MESH_READ = "mesh-read"
USB_ONLY = "usb-only"

REFUSAL = "refused: USB only in a secure build"

# (pattern, class, why). Read-only status reads are mesh-read; anything that
# runs code, erases, renames, rejoins, reboots or writes is usb-only.
COMMANDS: list[tuple[str, str, str]] = [
    ("help", MESH_READ, "the command list"),
    ("?", MESH_READ, "the command list"),
    ("mem", MESH_READ, "heap and stack use"),
    ("os", MESH_READ, "tasks and their stacks"),
    ("nv", MESH_READ, "NVM3's state"),
    ("nv user", MESH_READ, "NVM3's objects"),
    ("nv sys", MESH_READ, "NVM3's objects"),
    ("nv reset", USB_ONLY, "erases every setting, the network included"),
    ("utc", MESH_READ, "the node's clock"),
    ("version", MESH_READ, "firmware versions"),
    ("sys", MESH_READ, "status"),
    ("sys reboot", USB_ONLY, "reboots the node"),
    ("events", MESH_READ, "event loop statistics"),
    ("events clear", USB_ONLY, "clears the statistics"),
    ("app", MESH_READ, "the application's state"),
    ("app restart", USB_ONLY, "restarts the application"),
    ("app stop", USB_ONLY, "stops the application"),
    ("app install", USB_ONLY, "installs a bundle outside the gateway's rollout"),
    ("app install * *", USB_ONLY, "installs a bundle outside the gateway's rollout"),
    ("app rollback", USB_ONLY, "changes the code that runs"),
    ("py *", USB_ONLY, "runs Python: any code at all"),
    ("repl", USB_ONLY, "the Python prompt (refused over the mesh in every build)"),
    ("fault", MESH_READ, "the last fault"),
    ("log", MESH_READ, "the log ring's state"),
    ("fs", MESH_READ, "the file system's state"),
    ("fs format", USB_ONLY, "remakes the file system: the application's files and /data go"),
    ("dm", MESH_READ, "the data model's sets"),
    ("dm fget", MESH_READ, "every property"),
    ("dm *", MESH_READ, "one set's properties"),
    ("dm * *", MESH_READ, "one property"),
    ("dm * * *", USB_ONLY, "writes a property"),
    ("features", MESH_READ, "the compiled sets"),
    ("net", MESH_READ, "network status"),
    ("net use *", USB_ONLY, "switches the network"),
    ("net deny *", USB_ONLY, "refuses a neighbour"),
    ("wisun", MESH_READ, "Wi-SUN status"),
    ("wisun name", MESH_READ, "the network name, which Wi-SUN broadcasts anyway; a rename reads it to find a node renamed over USB"),
    ("wisun name *", USB_ONLY, "renames the network the node joins"),
    ("thread", MESH_READ, "Thread status"),
    ("thread name *", USB_ONLY, "renames the network the node joins"),
    ("thread join *", USB_ONLY, "sets the network credentials"),
    ("thread clear", USB_ONLY, "forgets the network"),
    ("ot *", USB_ONLY, "the radio's own console, which can rewrite the network"),
    ("nb", MESH_READ, "the neighbour table"),
    ("coproc", MESH_READ, "the coprocessor's status"),
    ("coproc reboot", USB_ONLY, "resets the coprocessor"),
    ("coproc bootloader", USB_ONLY, "puts the coprocessor in its bootloader"),
    ("coproc antenna *", USB_ONLY, "changes the antenna"),
    ("radio", MESH_READ, "a one-chip node's Thread radio: power and antenna"),
    ("radio antenna", MESH_READ, "the antenna port stored and in use"),
    ("radio antenna *", USB_ONLY, "changes the antenna"),
    ("ble", MESH_READ, "Bluetooth status"),
    ("ble scan", USB_ONLY, "starts a scan"),
    ("mfota", MESH_READ, "firmware update status"),
    ("safe", MESH_READ, "safe outputs and keepalives"),
    ("safe clear", USB_ONLY, "forgets every safe output"),
    ("dfu", USB_ONLY, "starts an update over USB"),
    ("dfu status", MESH_READ, "the USB update's state"),
    ("env", USB_ONLY, "a dev kit's sensor command, like any application's"),
    ("otp", USB_ONLY, "a dev kit's radio probe"),
    ("site", MESH_READ, "the stored site key's first and last bytes (a public key)"),
    ("site key", MESH_READ, "the stored site key's first and last bytes (a public key)"),
    ("site key *", USB_ONLY, "replaces the key every bundle must be signed with"),
    ("cred", MESH_READ, "the Wi-SUN credential's state: enrolled or not, its subject, the EUI-64 (nothing secret)"),
    ("cred csr", USB_ONLY, "makes the node's key when it has none, and prints a signing request"),
    ("cred put * * *", USB_ONLY, "stages a certificate or site CA for cred apply"),
    ("cred apply", USB_ONLY, "replaces the node's Wi-SUN credential and rejoins"),
    ("cred wipe", USB_ONLY, "destroys the node's key and credential, taking it off the mesh"),
    ("rf *", USB_ONLY, "a sub-GHz RF test, which takes the node off the mesh until a reboot"),
    ("port", MESH_READ, "the header port's state on both chips"),
    ("port *", USB_ONLY, "opens or closes the header board's link, or sends the board a request"),
]


def mesh_read() -> list[str]:
    return [p for p, c, _ in COMMANDS if c == MESH_READ]


def names() -> set[str]:
    """Every command name the table classes (the first word of an entry)."""
    return {p.split()[0] for p, _, _ in COMMANDS}


def allowed(line: str) -> bool:
    """Whether a secure build answers `line` over the mesh (the C filter's rule)."""
    words = line.split()
    for pattern in mesh_read():
        want = pattern.split()
        if len(want) == len(words) and all(w == "*" or w == g for w, g in zip(want, words)):
            return True
    return False


def _c_string(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def header() -> str:
    lines = [
        "/* Generated by shared/mesh_commands.py --generate: do not edit. */",
        "/* The command lines a secure build answers over the mesh; see that file. */",
        "#ifndef MESH_COMMANDS_H",
        "#define MESH_COMMANDS_H",
        "",
        f"#define MESH_COMMANDS_REFUSAL {_c_string(REFUSAL)}",
        f"#define MESH_COMMANDS_MAX_WORDS {max(len(p.split()) for p, _, _ in COMMANDS)}",
        "",
        "/* Whole lines as words; \"*\" matches any one word. NULL ends the list. */",
        "static const char *const MESH_READ_PATTERNS[] = {",
    ]
    lines += [f"  {_c_string(p)}," for p in mesh_read()]
    lines += ["  0,", "};", "", "#endif /* MESH_COMMANDS_H */", ""]
    return "\n".join(lines)


def vectors() -> str:
    """Every entry with `*` filled in, plus lines no entry allows, as a C table."""
    cases = [(" ".join("node" if w == "*" else w for w in p.split()), c == MESH_READ)
             for p, c, _ in COMMANDS]
    cases += [
        ("py 1+1", False),             # the statement form
        ("fs format", False),
        ("sys", True),
        ("env", False),                # an application's command
        ("frobnicate", False),         # no such command
        ("SYS", False),                # another case: matches nothing
        ("dm node name new-name", False),  # a write
        ("  sys  ", True),             # spacing as the console reads it
        ("sys reboot now", False),     # more words than any entry
    ]
    for line, want in cases:
        assert allowed(line) == want, line
    rows = "\n".join(f"  {{ {_c_string(line)}, {'true' if want else 'false'} }}," for line, want in cases)
    return ("/* Generated by shared/mesh_commands.py --vectors: do not edit. */\n"
            "static const struct { const char *line; bool answered; } MESH_VECTORS[] = {\n"
            f"{rows}\n}};\n")


def main() -> int:
    ap = argparse.ArgumentParser(description="The mesh classes of the node console's commands.")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--generate", type=Path, metavar="OUT_H")
    g.add_argument("--check", type=Path, metavar="OUT_H")
    g.add_argument("--vectors", action="store_true")
    args = ap.parse_args()
    if args.vectors:
        sys.stdout.write(vectors())
        return 0
    if args.generate:
        args.generate.write_text(header())
        return 0
    if not args.check.is_file() or args.check.read_text() != header():
        print(f"mesh_commands: {args.check} is stale: run mesh_commands.py --generate {args.check}",
              file=sys.stderr)
        return 1
    print(f"mesh_commands: {args.check.name} is current ({len(mesh_read())} mesh-read lines)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
