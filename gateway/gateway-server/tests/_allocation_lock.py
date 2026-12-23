# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The allocation-lock check: the locks against the data model's fragments.

``shared/feature_allocation.lock.yaml`` (the core's sets) and each pack's
``packs/<pack>/feature_allocation.lock.yaml`` are, merged
(``src/mesh/allocation_lock.py``), the reviewed record of every integer key
handed out on the CBOR wire contract. :class:`AllocationLockChecks` compares
them with the model ``features_desc.py`` assembles from the fragments this
process registered, and fails on:

- a key that changed owner (a *move*), or a set whose name differs from
  the lock's (a *rename*, which every section of the lock that names the
  set follows in the same commit);
- a retired or reserved key reappearing (a *reuse*), for feature sets and for
  properties (tombstones are recorded twice, ``retired_keys`` on each
  descriptor and ``retired_properties`` in the lock, and must agree);
- a property key that vanished from, or changed name in, a lock's inventory
  without a tombstone (a *move*, which ``UPDATE_ALLOCATION_LOCK=1`` also
  refuses);
- a set's enable-mask ``position`` drifting (a position is as permanent as a
  key);
- a new key outside its pack's reserved range (an entry flagged
  ``grandfathered`` keeps its historical key; ranges bind new allocations
  only);
- a key used twice within the core and one pack: a key is unique there, and
  two application packs may share one (TheoryOfOps.md 5.3), but none may
  take the core's range.

Every check finds a locked set in the model by its pack and key, never by its
name, so a renamed set is still checked property by property, and reads as
renamed rather than gone.

NodeScale's own test, ``tests/unit/architecture/test_allocation_lock.py``,
runs these checks over the core's lock and the lock of each pack under
``packs/``. A product that carries packs of its own subclasses
:class:`AllocationLockChecks` with its tree's root in ``LockTree.roots``, in a
process that registered its packs' fragments, so the same checks cover its
locks too.

Legitimate additions are appended to a lock in a reviewed commit. The
derivable sections (each lock's property inventory, and a ``planned`` row whose
set or property now exists) regenerate when the test runs with
``UPDATE_ALLOCATION_LOCK=1``, the way ``UPDATE_SNAPSHOTS=1`` regenerates a
snapshot: from ``gateway/gateway-server``,

    UPDATE_ALLOCATION_LOCK=1 uv run pytest tests/unit/architecture/test_allocation_lock.py

then review the diff and commit it. Hand-curated sections (each set's row and
owning pack, the tracked properties) are never
rewritten: drift there prints the lines to add.
"""

from __future__ import annotations

import difflib
import os
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, ClassVar

import pytest
import yaml

from src.mesh import features_desc
from src.mesh.allocation_lock import CORE_LOCK, load_merged, pack_lock_paths

#: The environment variable that makes the check rewrite the derivable sections.
UPDATE_ENV = "UPDATE_ALLOCATION_LOCK"

#: The command NodeScale's own check regenerates with, from gateway/gateway-server.
FRAMEWORK_REGEN_COMMAND = f"{UPDATE_ENV}=1 uv run pytest tests/unit/architecture/test_allocation_lock.py"

# An application pack's keys: above the core's range, and NV-capable in the
# core's extended layout (TheoryOfOps.md 6.4).
APP_KEY_MIN, APP_KEY_MAX = 32, 0xEF

GENERATED_BEGIN = "# --- BEGIN GENERATED: property_inventory (regen: UPDATE_ALLOCATION_LOCK=1) ---"
GENERATED_END = "# --- END GENERATED: property_inventory ---"

_PLANNED_ROW_RE = re.compile(r"^\s*- \{ key: (?P<key>\d+),\s+name: (?P<name>\w+),.*status: planned", re.MULTILINE)


@dataclass(frozen=True)
class LockTree:
    """The locks one check reads: the framework's, and each pack's under the framework and ``roots``."""

    framework_root: Path
    roots: tuple[Path, ...] = ()

    @property
    def core(self) -> Path:
        """The core's lock."""
        return self.framework_root / CORE_LOCK

    @property
    def paths(self) -> list[Path]:
        """The core's lock, then each pack's lock, each once."""
        return [self.core, *pack_lock_paths([self.framework_root, *self.roots])]

    def merged(self) -> dict[str, Any]:
        """Every lock merged into one table, as the checks compare it."""
        assert self.core.exists(), f"Allocation lock missing: {self.core}"
        return load_merged(self.framework_root, self.roots)

    def core_lock(self) -> dict[str, Any]:
        """The core's lock alone."""
        return yaml.safe_load(self.core.read_text(encoding="utf-8"))


def update_hint(command: str) -> str:
    """The rules, and the command that regenerates the derivable sections."""
    return (
        "Keys are never moved or reused; additions are append-only within the owning "
        "pack's range and land as a reviewed commit to the lock file. Regenerate the "
        f"derivable sections with:\n  {command}"
    )


# ---------------------------------------------------------------------------
# Views of the model and of one lock file
# ---------------------------------------------------------------------------


def _registry() -> Any:
    return features_desc.get_registry()


def _live_by_key() -> dict[tuple[str, int], Any]:
    """Every set of the model by its pack and key: a set's identity, which a rename keeps."""
    registry = _registry()
    return {(registry.pack_of(fs.name), int(fs.key)): fs for fs in registry.feature_sets}


def _rows(lock: dict[str, Any]) -> dict[str, dict[str, Any]]:
    """A lock's named feature_sets rows, by name."""
    return {str(e["name"]): e for e in lock.get("feature_sets") or [] if e.get("name")}


def _live_set(lock: dict[str, Any], name: str) -> Any:
    """The live set a lock's name means: the one at its row's pack and key.

    A renamed set is found under its old name until the lock follows. A name
    no row records is looked up by name.
    """
    row = _rows(lock).get(name)
    if row is None:
        return _registry().features.get(name)
    return _live_by_key().get((str(row["pack"]), int(row["key"])))


def _lock_name(lock: dict[str, Any], fs: Any) -> str:
    """The name the lock gives the live set ``fs``: its row's at the set's pack and key, else the set's own."""
    at = (_registry().pack_of(fs.name), int(fs.key))
    return next((name for name, row in _rows(lock).items() if (str(row["pack"]), int(row["key"])) == at), fs.name)


def _recorded_set_names(text: str) -> set[str]:
    """The feature sets one lock file records (its feature_sets rows)."""
    return set(_rows(yaml.safe_load(text) or {}))


def _locked_set_names(lock: dict[str, Any]) -> set[str]:
    return set(_rows(lock))


def _render_inventory(text: str) -> str:
    """The derivable per-property inventory of the sets one lock file records, from the model.

    Each set is the live one at its row's pack and key, under the row's name,
    so a set renamed in the model alone keeps its inventory.
    """
    live = _live_by_key()
    found = []
    for name, row in _rows(yaml.safe_load(text) or {}).items():
        fs = live.get((str(row["pack"]), int(row["key"])))
        if fs is not None and (row.get("status") == "active" or fs.name == name):
            found.append((name, fs))
    lines = ["property_inventory:"]
    for name, fs in sorted(found, key=lambda item: int(item[1].key)):
        lines.append(f"  {name}:")
        lines.extend(f"    {prop.name}: {prop.key}" for prop in sorted(fs.properties, key=lambda p: int(p.key)))
    return "\n".join(lines) + "\n"


def _split_generated(text: str) -> tuple[str, str, str]:
    """Split a lock's text into (head incl. the BEGIN line, generated body, tail from the END line)."""
    begin = text.index(GENERATED_BEGIN) + len(GENERATED_BEGIN) + 1  # past the newline
    end = text.index(GENERATED_END)
    return text[:begin], text[begin:end], text[end:]


def _committed_inventory(text: str) -> dict[str, dict[str, int]]:
    """The property inventory as last committed (the record of keys handed out)."""
    _, body, _ = _split_generated(text)
    inventory = (yaml.safe_load(body) or {}).get("property_inventory") or {}
    return {str(fs): {str(name): int(key) for name, key in (props or {}).items()} for fs, props in inventory.items()}


def _materialized(key: int, name: str, tracked: list[Any]) -> bool:
    """True when a planned key and name now exist in the model: a set, or a property of a ``tracked`` set."""
    if any(fs.key == key and fs.name == name for fs in _registry().feature_sets):
        return True
    return any((prop := fs.get_prop_by_key(key)) is not None and prop.name == name for fs in tracked)


# ---------------------------------------------------------------------------
# The checks: each returns the problems it found, empty when the lock holds
# ---------------------------------------------------------------------------


def meaning_changes(text: str, lock: dict[str, Any]) -> list[str]:
    """Inventory keys of one lock file that no longer mean what they meant.

    A key a committed inventory records must still be the same property in
    the model, or be tombstoned under the name it had. The set is the one at
    the pack and key the lock records for the inventory's name, so a renamed
    set is still checked. A set that is not loaded (its pack's fragment is not
    registered) is skipped: absence is not a move. A name that neither the
    lock nor the model knows is refused: a renamed set's inventory heading
    takes the name its row gives it.
    """
    problems: list[str] = []
    retired = lock.get("retired_properties") or {}
    rows = _rows(lock)
    for fs_name, props in _committed_inventory(text).items():
        fs = _live_set(lock, fs_name)
        if fs is None and fs_name not in rows:
            problems.append(
                f"the property_inventory names {fs_name!r}, which no feature_sets row records and "
                "features_desc.py does not define. A renamed set's inventory heading takes the name its row gives it"
            )
            continue
        if fs is None:
            continue
        tombstones = {int(k): v for k, v in (retired.get(fs_name) or {}).items()}
        for name, key in props.items():
            live = fs.get_prop_by_key(key)
            if live is not None and live.name == name:
                continue
            if live is None and tombstones.get(key) == name:
                continue
            if live is not None:
                problems.append(
                    f"{fs_name} property key {key} MOVED: it was {name!r}, features_desc.py now says "
                    f"{live.name!r}. A key means the same property forever; give the new property a fresh key"
                )
            else:
                problems.append(
                    f"{fs_name} property {name!r} (key {key}) is gone without a tombstone. Add "
                    f"{key}: {name} to {fs_name}'s retired_keys and to retired_properties in the lock"
                )
    return problems


def _set_entry_problems(key: int, entry: dict[str, Any], fs: Any) -> list[str]:
    """Drift of one locked feature_sets row against the live set at its key."""
    name, status = entry.get("name"), entry.get("status")
    if status == "active":
        if fs is None:
            return [
                f"locked ACTIVE set {name!r} (key {key}) is gone from features_desc.py. "
                "Keys are never deleted or renumbered; retire it in the lock instead"
            ]
        if fs.name != name:
            return [
                f"set key {key} is RENAMED: the lock says {name!r}, features_desc.py says {fs.name!r}. "
                "A rename keeps the set's key, position and property keys; give the set its new name in "
                "every section of the lock that names it (its feature_sets row, properties, "
                "retired_properties, its property_inventory heading), "
                "or keep the old name"
            ]
        if bool(fs.always_on) != bool(entry.get("always_on", False)):
            return [
                f"set {name!r} (key {key}): always_on flag drifted "
                f"(lock={bool(entry.get('always_on', False))}, descriptor={bool(fs.always_on)})"
            ]
        return []
    if status == "retired":
        if fs is not None:
            return [
                f"RETIRED key {key} reappeared in features_desc.py as {fs.name!r}. Retired keys are never reallocated"
            ]
        return []
    if status == "planned":
        if fs is not None and fs.name != name:
            return [f"key {key} is reserved for planned set {name!r} but features_desc.py defines it as {fs.name!r}"]
        if fs is not None:
            return [f"planned set {name!r} (key {key}) exists in features_desc.py; flip its lock status to active"]
        return []
    return [f"key {key}: unknown status {status!r} (expected active, planned or retired)"]


def feature_set_problems(lock: dict[str, Any]) -> list[str]:
    """Every locked key means the same set forever, and every live set is locked."""
    registry = _registry()
    entries: dict[tuple[str, int], dict[str, Any]] = {}
    problems: list[str] = []
    for entry in lock["feature_sets"]:
        at = (str(entry["pack"]), int(entry["key"]))
        if at in entries:
            problems.append(f"duplicate key {at[1]} in the {at[0]} pack's feature_sets")
        entries[at] = entry

    # A key is unique within the core and one pack.
    live = {(registry.pack_of(fs.name), fs.key): fs for fs in registry.feature_sets}
    for (pack, key), entry in entries.items():
        problems.extend(_set_entry_problems(key, entry, live.get((pack, key))))

    packs = "|".join(sorted(lock["ranges"]))
    for (pack, key), fs in sorted(live.items()):
        if (pack, key) not in entries:
            problems.append(
                f"feature set {fs.name!r} (key {key}, pack {pack}) is NOT in the allocation lock. "
                "Append a row to its pack's feature_sets (a new key must sit in the pack's range):\n"
                f"  - {{ key: {key}, name: {fs.name}, pack: <{packs}>, status: active }}"
            )
    return problems


def _pack_range(lock: dict[str, Any], pack: str) -> tuple[int, int]:
    bounds = lock["ranges"][pack]["feature_keys"]
    return int(bounds[0]), int(bounds[1])


def range_problems(lock: dict[str, Any]) -> list[str]:
    """Ranges bind new allocations; an entry flagged grandfathered keeps its historical key."""
    problems: list[str] = []
    ranges = {pack: _pack_range(lock, pack) for pack in lock["ranges"]}
    # The core's range is its own; an application pack's sits in the NV-capable
    # keys above it, [32, 0xEF], and may overlap another pack's.
    core_lo, core_hi = ranges["core"]
    for pack, (low, high) in sorted(ranges.items()):
        if pack == "core":
            continue
        if low <= core_hi and core_lo <= high:
            problems.append(f"the {pack} range [{low}, {high}] overlaps the core's [{core_lo}, {core_hi}]")
        if low < APP_KEY_MIN or high > APP_KEY_MAX:
            problems.append(f"the {pack} range [{low}, {high}] is outside [{APP_KEY_MIN}, {APP_KEY_MAX}]")

    for entry in lock["feature_sets"]:
        if entry.get("status") not in ("active", "planned"):
            continue  # a retired key keeps its historical number by definition
        key, name, pack = int(entry["key"]), entry["name"], entry["pack"]
        if pack not in ranges:
            problems.append(f"set {name!r} (key {key}) names pack {pack!r}, which no lock gives a range")
            continue
        low, high = ranges[pack]
        in_range = low <= key <= high
        if entry.get("grandfathered", False):
            if in_range:
                problems.append(
                    f"set {name!r} (key {key}) is flagged grandfathered but sits inside "
                    f"the {pack} range [{low}, {high}]: drop the stale flag"
                )
        elif not in_range:
            problems.append(
                f"set {name!r} (key {key}, pack {pack}) is outside its pack's range [{low}, {high}]. "
                "A new allocation sits in its range; only a grandfathered historical key may sit outside"
            )
    return problems


def _tracked_problem(set_name: str, entry: dict[str, Any], fs: Any) -> str | None:
    key, name, status = int(entry["key"]), entry["name"], entry.get("status", "active")
    prop = fs.get_prop_by_key(key)
    if status in ("active", "legacy"):
        # legacy: deprecated but still on the wire; removing it is a reviewed
        # lock edit, never silent descriptor drift.
        if prop is None:
            return (
                f"tracked {set_name} property {name!r} (key {key}, status {status}) is gone "
                "from features_desc.py: removing it takes a reviewed lock edit"
            )
        if prop.name != name:
            return f"{set_name} property key {key} MOVED: lock says {name!r}, features_desc.py says {prop.name!r}"
        return None
    if status == "planned":
        if prop is not None and prop.name != name:
            return (
                f"{set_name} property key {key} is held for planned {name!r} but features_desc.py defines {prop.name!r}"
            )
        if prop is not None:
            return f"planned {set_name} property {name!r} (key {key}) exists; flip its lock status to active"
        return None
    return f"{set_name} tracked key {key}: unknown status {status!r}"


def _tracked_sets(lock: dict[str, Any]) -> list[Any]:
    """The live sets whose contract properties the lock tracks (its ``properties`` section)."""
    return [fs for name in lock.get("properties") or {} if (fs := _live_set(lock, name)) is not None]


def property_key_problems(lock: dict[str, Any]) -> list[str]:
    """Tombstoned property keys stay dead; tracked contract keys stay theirs."""
    problems: list[str] = []
    for fs_name, tombstones in (lock.get("retired_properties") or {}).items():
        fs = _live_set(lock, fs_name)
        if fs is None:
            continue  # its pack is not loaded
        for key, former in (tombstones or {}).items():
            prop = fs.get_prop_by_key(int(key))
            if prop is not None:
                problems.append(
                    f"{fs_name} property key {key} is RETIRED (formerly {former!r}) but features_desc.py "
                    f"now defines it as {prop.name!r}. Retired keys are never reused"
                )

    for set_name, section in (lock.get("properties") or {}).items():
        fs = _live_set(lock, set_name)
        if fs is None:
            problems.append(f"the lock tracks properties of {set_name!r}, which features_desc.py does not define")
            continue
        for entry in (section or {}).get("tracked") or []:
            problem = _tracked_problem(set_name, entry, fs)
            if problem is not None:
                problems.append(problem)
    return problems


def inventory_problems(path: Path, command: str) -> list[str]:
    """One lock's generated property inventory against its sets in the model."""
    text = path.read_text(encoding="utf-8")
    missing = [marker for marker in (GENERATED_BEGIN, GENERATED_END) if marker not in text]
    if missing:
        return [f"{path}: the generated property_inventory marker {marker!r} is gone" for marker in missing]
    _, body, _ = _split_generated(text)
    expected = _render_inventory(text)
    if body == expected:
        return []
    diff = "\n".join(
        difflib.unified_diff(body.splitlines(), expected.splitlines(), "lock", "features_desc.py", lineterm="")
    )
    return [f"the property_inventory of {path} differs from features_desc.py. Run\n  {command}\nto apply:\n{diff}"]


def inventory_owner_problems(paths: list[Path]) -> list[str]:
    """A set's inventory sits in the lock that records the set, and in no other."""
    problems: list[str] = []
    owners: dict[str, list[str]] = {}
    for path in paths:
        text = path.read_text(encoding="utf-8")
        recorded = _recorded_set_names(text)
        for name in _committed_inventory(text):
            owners.setdefault(name, []).append(str(path))
            if name not in recorded:
                problems.append(f"{path} inventories {name!r} but records no such set")
    problems.extend(
        f"{name!r} is inventoried in more than one lock: {where}" for name, where in owners.items() if len(where) > 1
    )
    return problems


def property_tombstone_problems(lock: dict[str, Any]) -> list[str]:
    """Each set's retired_keys and the lock's retired_properties agree exactly."""
    locked = {
        fs_name: {int(k): str(v) for k, v in (tombstones or {}).items()}
        for fs_name, tombstones in (lock.get("retired_properties") or {}).items()
    }
    problems: list[str] = []
    for fs in _registry().feature_sets:
        declared = {int(k): str(v) for k, v in fs.retired_keys.items()}
        recorded = locked.get(_lock_name(lock, fs), {})
        if declared != recorded:
            problems.append(f"{fs.name}: descriptor retired_keys={declared} but lock retired_properties={recorded}")
    problems.extend(
        f"retired_properties names {fs_name!r}, which is no feature set in the lock"
        for fs_name in locked
        if fs_name not in _locked_set_names(lock)
    )
    return problems


def feature_set_tombstone_problems(lock: dict[str, Any]) -> list[str]:
    """Retired feature-set keys are recorded in the fragments and the lock alike."""
    locked = {int(e["key"]): str(e.get("former")) for e in lock["feature_sets"] if e.get("status") == "retired"}
    declared = dict(_registry().retired_feature_sets)
    if declared == locked:
        return []
    return [
        "the fragments' retired_feature_sets and the lock's retired feature_sets rows disagree:\n"
        f"  fragments: {declared}\n  lock:      {locked}"
    ]


def position_problems(lock: dict[str, Any]) -> list[str]:
    """A set's featureMask bit is recorded in the lock and never moves or repeats."""
    registry = _registry()
    problems: list[str] = []
    seen: dict[int, str] = {}
    for entry in lock["feature_sets"]:
        if entry.get("status") != "active":
            continue
        name, position = entry["name"], entry.get("position")
        fs = _live_set(lock, name)
        if position is None:
            # An application pack set no role names takes no position: a node
            # reports a registered set with no mask bit (TheoryOfOps.md 5.3).
            if entry["pack"] == "core":
                problems.append(f"active core set {name!r} has no position in the lock")
            elif fs is not None and registry.has_position(fs.name):
                problems.append(f"set {name!r} has position {registry.position(fs.name)} but none in the lock")
            continue
        if int(position) in seen:
            problems.append(f"position {position} is held by both {seen[int(position)]!r} and {name!r}")
        seen[int(position)] = name
        if fs is not None and registry.position(fs.name) != int(position):
            problems.append(
                f"set {name!r}: lock position {position} but features_desc.py places it at "
                f"{registry.position(fs.name)}. A position means the same set on every image, forever"
            )
    return problems


def legacy_layout_by_key(section: dict[str, Any], lock: dict[str, Any]) -> dict[str, Any]:
    """A ``legacy_positional_layout`` section with each slot's set given by pack and key, not name.

    What a fielded mask's bit means is a set, and a set is its pack and key:
    a copy frozen in this form still holds when the set is renamed, and fails
    when a bit is given to another set. A slot with a set becomes
    ``{"pack": ..., "key": ...}`` and keeps its other fields; a name no row of
    ``lock`` records stays a name, so it shows in a comparison.
    """
    rows = _rows(lock)
    bits: dict[Any, Any] = {}
    for bit, value in (section.get("bits") or {}).items():
        slot = dict(value) if isinstance(value, dict) else {"name": value}
        row = rows.get(str(slot["name"])) if slot.get("name") is not None else None
        if row is not None:
            del slot["name"]
            slot = {"pack": str(row["pack"]), "key": int(row["key"]), **slot}
        bits[bit] = slot
    return {**section, "bits": bits}


# ---------------------------------------------------------------------------
# Regeneration
# ---------------------------------------------------------------------------


def regenerated_text(text: str) -> tuple[str, list[str]]:
    """One lock's text with its derivable sections rebuilt, and what changed."""
    changed: list[str] = []
    head, body, tail = _split_generated(text)
    inventory = _render_inventory(text)
    if body != inventory:
        changed.extend(f"+ {line}" for line in inventory.splitlines())
    new_text = head + inventory + tail

    tracked = _tracked_sets(yaml.safe_load(text) or {})
    for match in _PLANNED_ROW_RE.finditer(new_text):
        if _materialized(int(match.group("key")), match.group("name"), tracked):
            flipped = match.group(0).replace("status: planned", "status: active")
            new_text = new_text.replace(match.group(0), flipped)
            changed.append(f"~ {flipped.strip()}")
    return new_text, changed


def _write_whole(path: Path, text: str) -> None:
    """Replace ``path`` in one step: a test worker reading it never sees half a file."""
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent, suffix=".tmp", delete=False) as tmp:
        tmp.write(text)
    Path(tmp.name).replace(path)


def regenerate_on_request(tree: LockTree, command: str) -> None:
    """With UPDATE_ALLOCATION_LOCK=1, rewrite each lock's derivable sections in place.

    It refuses, before writing anything, when a committed inventory key no
    longer means what it meant: regenerating would erase the record of the
    move. Run it, review the diff, commit.
    """
    if os.environ.get(UPDATE_ENV) != "1":
        return
    merged = tree.merged()
    texts = {path: path.read_text(encoding="utf-8") for path in tree.paths}
    moved = [f"{path}: {problem}" for path, text in texts.items() for problem in meaning_changes(text, merged)]
    if moved:
        pytest.fail(
            f"{UPDATE_ENV}=1 refuses to regenerate over keys that changed meaning:\n- "
            + "\n- ".join(moved)
            + "\n"
            + update_hint(command)
        )
    for path, text in texts.items():
        new_text, changed = regenerated_text(text)
        if new_text != text:
            _write_whole(path, new_text)
            report = "\n".join(f"  {line}" for line in changed)
            sys.stderr.write(f"\nRegenerated the derivable sections of {path}:\n{report}\n")


# ---------------------------------------------------------------------------
# The checks as tests
# ---------------------------------------------------------------------------


class AllocationLockChecks:
    """The allocation-lock checks as tests, over ``tree``.

    Subclass it as ``Test...`` with ``tree`` and ``regen_command`` set, beside a
    module-scoped autouse fixture that calls :func:`regenerate_on_request`, so
    ``UPDATE_ALLOCATION_LOCK=1`` regenerates before the checks read the locks.
    """

    tree: ClassVar[LockTree]
    #: The command, shown in each failure, that regenerates the derivable sections.
    regen_command: ClassVar[str]

    def _assert_none(self, title: str, problems: list[str]) -> None:
        assert not problems, f"{title}:\n- " + "\n- ".join(problems) + "\n" + update_hint(self.regen_command)

    def test_feature_set_keys_match_lock(self) -> None:
        """Every locked key means the same set forever; every live set is locked."""
        self._assert_none("Allocation-lock drift", feature_set_problems(self.tree.merged()))

    def test_keys_sit_in_their_packs_range_unless_grandfathered(self) -> None:
        """Ranges bind new allocations; grandfathered historical keys are allowed outside them."""
        self._assert_none("Range violations", range_problems(self.tree.merged()))

    def test_retired_and_reserved_property_keys_never_reused(self) -> None:
        """Tombstoned property keys stay dead; tracked node contract keys stay theirs."""
        self._assert_none("Property-key drift", property_key_problems(self.tree.merged()))

    def test_property_inventory_matches_descriptor(self) -> None:
        """Each lock's generated per-property inventory tracks its sets in features_desc.py exactly."""
        problems = [p for path in self.tree.paths for p in inventory_problems(path, self.regen_command)]
        self._assert_none("Property inventory drift", problems)

    def test_every_locked_set_is_inventoried_once(self) -> None:
        """A set's inventory sits in the lock that records the set, and in no other."""
        self._assert_none("Inventory ownership", inventory_owner_problems(self.tree.paths))

    def test_property_tombstones_match_lock(self) -> None:
        """Each descriptor's retired_keys and the lock's retired_properties agree exactly."""
        self._assert_none("Tombstone drift", property_tombstone_problems(self.tree.merged()))

    def test_feature_set_tombstones_match_lock(self) -> None:
        """Retired feature-set keys are recorded in the fragments and the lock alike."""
        self._assert_none("Feature-set tombstone drift", feature_set_tombstone_problems(self.tree.merged()))

    def test_enable_mask_positions_match_lock(self) -> None:
        """A set's featureMask bit is recorded in the lock and never moves or repeats."""
        self._assert_none("Position drift", position_problems(self.tree.merged()))

    def test_inventory_keys_never_change_meaning(self) -> None:
        """Every key a committed inventory records is still that property, or tombstoned as it."""
        merged = self.tree.merged()
        problems = [
            f"{path}: {problem}"
            for path in self.tree.paths
            for problem in meaning_changes(path.read_text(encoding="utf-8"), merged)
        ]
        self._assert_none("Property keys changed meaning", problems)
