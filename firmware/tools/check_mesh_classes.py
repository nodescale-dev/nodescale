#!/usr/bin/env python3
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Fail on a console command the firmware registers but shared/mesh_commands.py does not class,
or on more commands than the console's table holds.

A secure build answers over the mesh only the lines mesh_commands.py classes
mesh-read, so a new command is refused there until it is classed. This check
makes that a decision rather than an accident: every literal
`cli_register("<name>", ...)` in the firmware's C sources, and in the boards'
and meshes' beside it in ports/, must name a command that appears in the
table, as mesh-read or usb-only. Headers count as sources, and a call in a
comment does not count. Commands an application
registers at run time (nodescale.cli.register) are not in the C sources; a secure
build refuses them over the mesh as unlisted.

The console's table (MAX_COMMANDS in node/cli.c) must hold every registration
the tree makes, so no build refuses one: the boards and meshes each build only
some of them, so the whole tree's count of call sites is the bound. A name that
is not a string literal fails the check, which could not see what it registers.
The bound is the value cli.c defines, so a tree that outgrows it raises it
there: a -DMAX_COMMANDS is for a product whose own commands live in its own
sources, outside this tree and this check.

    check_mesh_classes.py [--firmware-dir DIR]   check the tree
    check_mesh_classes.py --self-test            prove it fails on an unclassed command
"""

from __future__ import annotations

import argparse
import importlib.util
import re
import shutil
import sys
import tempfile
from pathlib import Path

FIRMWARE = Path(__file__).resolve().parent.parent
SHARED = FIRMWARE.parent / "shared"
SKIP = {"micropython", "build", "tests", "autogen"}
# A project's SDK folder carries its version (simplicity_sdk_<version>/).
SKIP_PREFIXES = ("simplicity_sdk_",)
# A comment (a // one runs on past a line that ends in a backslash), or a
# string or character literal kept as it is so a "//" or "/*" inside one
# starts nothing.
COMMENT = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//(?:\\\n|[^\n])*', re.S)
REGISTER = re.compile(r'\bcli_register\s*\(\s*"([^"]*)"')
# A call whose name is anything but a literal; cli.c's definition and cli.h's
# declaration aside.
UNNAMED = re.compile(r'^(?!\s*void\s+cli_register\b).*\bcli_register\s*\(\s*[^")\s]', re.M)
CAPACITY = re.compile(r"^#define\s+MAX_COMMANDS\s+(\d+)\b", re.M)


def table_names() -> set[str]:
    spec = importlib.util.spec_from_file_location("mesh_commands", SHARED / "mesh_commands.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.names()


def sources(firmware: Path) -> list[Path]:
    """The C sources and headers under the firmware folder and ports/ beside it."""
    found = []
    for root in (firmware, firmware.parent / "ports"):
        for path in sorted([*root.rglob("*.c"), *root.rglob("*.h")]):
            parts = path.relative_to(root).parts
            if not (SKIP & set(parts) or any(p.startswith(SKIP_PREFIXES) for p in parts)):
                found.append(path)
    return found


def code(path: Path) -> str:
    """The file's text with its comments blanked, line breaks kept."""
    def blank(m: re.Match[str]) -> str:
        t = m.group(0)
        return t if t[0] in "\"'" else re.sub(r"[^\n]", " ", t)
    return COMMENT.sub(blank, path.read_text(errors="replace"))


def registered(firmware: Path) -> list[tuple[str, Path]]:
    """Every literal registration, one entry per call site."""
    return [(name, path) for path in sources(firmware) for name in REGISTER.findall(code(path))]


def unnamed(firmware: Path) -> list[Path]:
    """Every call site whose name is not a string literal."""
    return [path for path in sources(firmware) for _ in UNNAMED.findall(code(path))]


def capacity(firmware: Path) -> int:
    """MAX_COMMANDS in node/cli.c."""
    m = CAPACITY.search((firmware / "node" / "cli.c").read_text())
    if m is None:
        raise SystemExit("check_mesh_classes: node/cli.c defines no MAX_COMMANDS")
    return int(m.group(1))


def check(firmware: Path) -> list[str]:
    names = table_names()
    found = registered(firmware)
    errors = [f"{path.relative_to(firmware.parent)}: '{name}' has no mesh class in shared/mesh_commands.py"
              for name, path in found if name not in names]
    errors += [f"{path.relative_to(firmware.parent)}: a command registered under a name that is not "
               f"a string literal, which this check cannot class or count" for path in unnamed(firmware)]
    held = capacity(firmware)
    if len(found) > held:
        errors.append(f"{(firmware / 'node' / 'cli.c').relative_to(firmware.parent)}: MAX_COMMANDS is {held}, "
                      f"but the tree registers {len(found)} commands; a node past it refuses the rest: "
                      f"raise MAX_COMMANDS")
    return errors


def self_test() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        fw = Path(tmp) / "firmware"
        (fw / "node").mkdir(parents=True)
        shutil.copy(FIRMWARE / "node" / "sys_core.c", fw / "node" / "sys_core.c")
        cli = (FIRMWARE / "node" / "cli.c").read_text()
        (fw / "node" / "cli.c").write_text(cli)
        clean = check(fw)
        board = Path(tmp) / "ports" / "wp2" / "wp2_fg25_app"
        board.mkdir(parents=True)
        (board / "planted.c").write_text(
            'void planted_init(void) { cli_register("wipe", cmd_wipe, "erase everything"); }\n')
        planted = check(fw)
        (board / "planted.c").unlink()
        (board / "planted.c").write_text('void planted_init(void) { cli_register(NAME, cmd_x, "x"); }\n')
        unliteral = check(fw)
        (board / "planted.c").unlink()
        # A header is a source; a comment is not, but a "//" in a string is no comment.
        (board / "planted.h").write_text(
            'static inline void planted_init(void) { cli_register("wipe", cmd_wipe, "x"); }\n')
        header = check(fw)
        (board / "planted.h").unlink()
        (board / "planted.c").write_text(
            '// cli_register("wipe", cmd_wipe, "x");\n'
            '/* cli_register("erase", cmd_erase, "x");\n   cli_register(NAME, cmd_x, "x"); */\n'
            'void planted_init(void) { /* cli_register("format", cmd_x, "x"); */ }\n'
            'void planted_key(char c) { if (c == \'"\') return; } // cli_register("old", cmd_x, "x");\n'
            '// a note that runs on \\\n cli_register("older", cmd_x, "x");\n')
        commented = check(fw)
        (board / "planted.c").write_text(
            'static const char *u = "http://x/*"; void planted_init(void) { cli_register("wipe", cmd_wipe, u); }\n')
        in_string = check(fw)
        (board / "planted.c").unlink()
        # A table one short of what the tree registers.
        count = len(registered(fw))
        (fw / "node" / "cli.c").write_text(CAPACITY.sub(f"#define MAX_COMMANDS {count - 1}", cli))
        short = check(fw)
        (fw / "node" / "cli.c").write_text(CAPACITY.sub(f"#define MAX_COMMANDS {count}", cli))
        exact = check(fw)
        # A commented-out registration takes no slot.
        (board / "planted.c").write_text('// cli_register("sys", cmd_x, "x");\n')
        exact_commented = check(fw)
        # The same name registered twice takes two slots.
        (board / "planted.c").write_text('void planted_init(void) { cli_register("sys", cmd_x, "x"); }\n')
        twice = check(fw)
    ok = (not clean and len(planted) == 1 and "'wipe'" in planted[0]
          and len(unliteral) == 1 and "not a string literal" in unliteral[0]
          and len(header) == 1 and "planted.h" in header[0] and "'wipe'" in header[0]
          and not commented and len(in_string) == 1 and "'wipe'" in in_string[0]
          and len(short) == 1 and "MAX_COMMANDS" in short[0] and not exact and not exact_commented
          and len(twice) == 1 and "MAX_COMMANDS" in twice[0])
    print("check_mesh_classes self-test: " + ("ok" if ok else
          f"FAIL {clean} {planted} {unliteral} {header} {commented} {in_string} {short} {exact} "
          f"{exact_commented} {twice}"))
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Every registered console command has a mesh class.")
    ap.add_argument("--firmware-dir", type=Path, default=FIRMWARE)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    errors = check(args.firmware_dir)
    for e in errors:
        print(f"check_mesh_classes: {e}", file=sys.stderr)
    if errors:
        return 1
    print(f"check_mesh_classes: ok ({len(registered(args.firmware_dir))} registered commands, all classed, "
          f"{capacity(args.firmware_dir)} held)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
