# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The wire table lists the numbers a model puts on the wire, so two trees can be compared.

    uv run --no-project --with pytest==8.4.2 python -m pytest -q firmware/python/tests/test_wire_table.py

``python3 shared/features_desc.py --wire-table`` prints each set's pack, key,
name and enable-mask position, and each property's key, name, type and access.
A set's name is a field of its own, so a tree that renames a set gives the
same table once the name is mapped, and any changed number shows as a line.
"""

import dataclasses
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SHARED = os.path.normpath(os.path.join(HERE, "..", "..", "..", "shared"))
FEATURES_DESC = os.path.join(SHARED, "features_desc.py")
if SHARED not in sys.path:
    sys.path.insert(0, SHARED)

import features_desc  # noqa: E402
from feature_encoder import FeatureRegistry, PropType  # noqa: E402


def _table():
    r = subprocess.run([sys.executable, FEATURES_DESC, "--wire-table"], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return r.stdout.splitlines()


def test_the_table_lists_every_set_and_property():
    lines = _table()
    assert lines[0] == "set core 1 node position 0"
    assert "prop core 1 node 27 featureMask UINT32 READ" in lines
    assert "set demo 64 envsns position 10" in lines
    assert "set core 12 thrdnet position 11" in lines
    sets = [line.split()[3] for line in lines if line.startswith("set ")]
    assert sets == ["node", "pwr", "tagctl", "thrdnet", "app", "envsns", "blesns"]
    registry = features_desc.get_registry()
    for fs in registry.feature_sets:
        if fs.name in sets:
            assert sum(1 for line in lines if line.startswith("prop %s %d %s " % (
                registry.pack_of(fs.name), fs.key, fs.name))) == len(fs.properties)


def _renamed(registry, old, new, edit=None):
    """@p registry with set @p old named @p new, and @p edit applied to that set."""
    def rename(name):
        return new if name == old else name
    sets = []
    for fs in registry.feature_sets:
        if fs.name == old:
            fs = dataclasses.replace(fs, name=new, c_struct_name="")
            if edit:
                fs = edit(fs)
        sets.append(fs)
    return FeatureRegistry(
        sets,
        positions={rename(n): b for n, b in registry.positions.items() if n in registry.features},
        packs={rename(n): p for n, p in registry.packs.items()},
    )


def _mapped(lines, old, new):
    """The table with set @p old's name field given as @p new."""
    out = []
    for line in lines:
        fields = line.split(" ")
        if fields[3] == old:
            fields[3] = new
        out.append(" ".join(fields))
    return out


def test_a_renamed_set_gives_the_same_table_once_the_name_is_mapped():
    registry = features_desc.get_registry()
    before, after = registry.wire_table(), _renamed(registry, "node", "basis").wire_table()
    assert before != after
    assert _mapped(before, "node", "basis") == after


def test_a_changed_number_shows_after_the_mapping():
    registry = features_desc.get_registry()

    def retype_uptime(fs):
        props = [dataclasses.replace(p, prop_type=PropType.UINT64) if p.name == "uptime" else p
                 for p in fs.properties]
        return dataclasses.replace(fs, properties=props)

    before = _mapped(registry.wire_table(), "node", "basis")
    after = _renamed(registry, "node", "basis", retype_uptime).wire_table()
    changed = [(b, a) for b, a in zip(before, after) if b != a]
    assert changed == [("prop core 1 basis 4 uptime UINT32 READ", "prop core 1 basis 4 uptime UINT64 READ")]
