# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Learning an application's feature sets from its bundle (core/firmware/rules/bundle_schemas.py).

The reference application's real bundle, built by the firmware's own bundle.py,
is the main case: on today's gateway it teaches nothing (its sets are compiled
in), and on a gateway without its pack it teaches ``envsns``, byte for byte the
compiled set's schema.
"""

from __future__ import annotations

import shutil
import subprocess
from typing import TYPE_CHECKING, Any

import cbor2
import pytest

from src.core.firmware.rules.bundle_rules import parse_bundle
from src.core.firmware.rules.bundle_schemas import (
    APP_KEY_RANGE,
    MAX_BUNDLE_BYTES,
    LearnError,
    bundle_files,
    learn_bundle,
    parse_schema_v1,
    schema_from_module,
)
from src.mesh import features_desc
from src.mesh.feature_encoder import UnresolvedInit
from src.testing.bundles import make_bundle
from tests.fixtures.app_schemas import (
    ENVSNS_SPEC,
    GEN,
    build_app_bundle,
    core_registry,
    envsns_blob,
    renamed,
    source_module,
    with_property,
)

if TYPE_CHECKING:
    from pathlib import Path

FULL = features_desc.get_registry()


@pytest.fixture(scope="module")
def built(tmp_path_factory: pytest.TempPathFactory) -> dict[str, bytes]:
    root = tmp_path_factory.mktemp("bundles")
    return {
        "mpy": build_app_bundle(root / "mpy"),
        "source": build_app_bundle(root / "source", source=True),
        "spec": build_app_bundle(root / "spec", spec=ENVSNS_SPEC),
    }


def _files(blob: bytes) -> dict[str, bytes]:
    return bundle_files(blob, parse_bundle(blob))


def _app_bundle(
    modules: dict[str, bytes],
    *,
    pack: str = "demo",
    extra: dict[str, bytes] | None = None,
) -> bytes:
    files = {"main.py": b"import nodescale\n", **{f"lib/nodescale_features/{n}.py": b for n, b in modules.items()}}
    files.update(extra or {})
    return make_bundle(files=files, api=11, header_extra={"pack": pack})


# ------------------------------------------------------------------ extraction


class TestExtraction:
    def test_the_compiled_module_carries_the_compiled_schema(self, built: dict[str, bytes]) -> None:
        files = _files(built["mpy"])
        assert schema_from_module("lib/nodescale_features/envsns.mpy", files["lib/nodescale_features/envsns.mpy"]) == (
            envsns_blob()
        )

    def test_the_source_module_carries_the_same_schema(self, built: dict[str, bytes]) -> None:
        files = _files(built["source"])
        assert schema_from_module("lib/nodescale_features/envsns.py", files["lib/nodescale_features/envsns.py"]) == (
            envsns_blob()
        )

    @pytest.mark.parametrize("module", sorted(p.stem for p in GEN.glob("*.py") if p.stem != "__init__"))
    def test_every_committed_module_compiles_to_its_schema(self, module: str, tmp_path: Path) -> None:
        """Source and .mpy agree with schema_blob for every set a bundle can carry."""
        import mpy_cross  # type: ignore[import-untyped]  # ships no type information

        src = GEN / f"{module}.py"
        fs = FULL.features[module]
        want = None if "SCHEMA = None" in src.read_text() else bytes(FULL.schema_blob(fs))
        assert schema_from_module(src.name, src.read_bytes()) == want
        shutil.copy(src, tmp_path / src.name)
        out = tmp_path / f"{module}.mpy"
        subprocess.run(  # noqa: S603 -- the test dependency's compiler, test-owned arguments
            [mpy_cross.mpy_cross, "-march=armv7emsp", "-o", str(out), str(tmp_path / src.name)], check=True
        )
        assert schema_from_module(out.name, out.read_bytes()) == want

    def test_every_compiled_blob_parses(self) -> None:
        """Every set with a blob; one whose init is a build macro has none (its module says SCHEMA = None)."""
        for fs in FULL.feature_sets:
            try:
                blob = bytes(FULL.schema_blob(fs))
            except UnresolvedInit:
                continue
            s = parse_schema_v1(blob)
            assert (s.key, s.name) == (fs.key, fs.name)
            assert [p.name for p in s.props] == [p.name for p in fs.properties]


# ------------------------------------------------------------------ what a gateway learns


class TestLearning:
    def test_todays_gateway_learns_nothing_from_the_reference_app(self, built: dict[str, bytes]) -> None:
        learned = learn_bundle(built["mpy"], FULL)
        assert learned.sets == ()
        assert learned.header.pack == "demo"
        assert any(n.startswith("envsns: the compiled demo set") for n in learned.notes)

    def test_a_gateway_without_the_pack_learns_envsns(self, built: dict[str, bytes]) -> None:
        learned = learn_bundle(built["mpy"], core_registry())
        assert [s.name for s in learned.sets] == ["blesns", "envsns"]
        assert learned.sets[1].blob == envsns_blob()
        assert any(n.startswith("tagctl: the compiled core set") for n in learned.notes)

    def test_the_source_bundle_teaches_the_same(self, built: dict[str, bytes]) -> None:
        a = learn_bundle(built["mpy"], core_registry()).sets
        b = learn_bundle(built["source"], core_registry()).sets
        assert [s.blob for s in a] == [s.blob for s in b]

    def test_spec_hints_ride_in_the_bundle(self, built: dict[str, bytes]) -> None:
        learned = learn_bundle(built["spec"], core_registry())
        (s,) = [s for s in learned.sets if s.name == "envsns"]
        assert s.hints["alarms"]["bits"]["4"]["severity"] == "critical"
        assert learned.spec is not None
        assert cbor2.loads(learned.spec) == ENVSNS_SPEC

    def test_a_changed_compiled_set_is_refused_because_the_compiled_one_wins(self) -> None:
        newer = with_property(envsns_blob(), 11, "dew_point")
        with pytest.raises(LearnError, match="which wins"):
            learn_bundle(_app_bundle({"envsns": source_module(newer)}), FULL)

    def test_a_gateway_without_the_pack_learns_the_new_property(self) -> None:
        newer = with_property(envsns_blob(), 11, "dew_point")
        (s,) = learn_bundle(_app_bundle({"envsns": source_module(newer)}), core_registry()).sets
        p = s.prop_by_key(11)
        assert p is not None
        assert p.name == "dew_point"

    def test_a_compiled_name_at_another_key_is_refused(self) -> None:
        fake = renamed(envsns_blob(), "tagctl", key=200)
        assert parse_schema_v1(fake).name == "tagctl"
        with pytest.raises(LearnError, match="the name of the compiled core set"):
            learn_bundle(_app_bundle({"tagctl": source_module(fake)}), FULL)

    def test_a_core_key_is_refused(self) -> None:
        core_key = renamed(envsns_blob(), "mine", key=9)
        with pytest.raises(LearnError, match="differs from the compiled set at key 9"):
            learn_bundle(_app_bundle({"mine": source_module(core_key)}), core_registry())

    @pytest.mark.parametrize("key", [APP_KEY_RANGE[0] - 1, APP_KEY_RANGE[1] + 1])
    def test_a_key_outside_the_app_range_is_refused(self, key: int) -> None:
        blob = renamed(envsns_blob(), "mine", key=key)
        with pytest.raises(LearnError, match="outside an application's"):
            learn_bundle(_app_bundle({"mine": source_module(blob)}), core_registry())

    def test_a_module_named_for_another_set_is_refused(self) -> None:
        with pytest.raises(LearnError, match="carries the set 'envsns'"):
            learn_bundle(_app_bundle({"other": source_module(envsns_blob())}), core_registry())

    def test_two_sets_on_one_key_are_refused(self) -> None:
        a = renamed(envsns_blob(), "seta", key=70)
        b = renamed(envsns_blob(), "setb", key=70)
        with pytest.raises(LearnError, match="share a key"):
            learn_bundle(_app_bundle({"seta": source_module(a), "setb": source_module(b)}), core_registry())

    def test_more_sets_than_a_node_registers_are_refused(self) -> None:
        modules = {f"set{i}": source_module(renamed(envsns_blob(), f"set{i}", key=70 + i)) for i in range(9)}
        with pytest.raises(LearnError, match="a node registers 8"):
            learn_bundle(_app_bundle(modules), core_registry())

    def test_an_oversize_bundle_is_refused_before_it_is_read(self) -> None:
        with pytest.raises(LearnError, match="exceeds the node's"):
            learn_bundle(bytes(MAX_BUNDLE_BYTES + 1), core_registry())


# ------------------------------------------------------------------ the node's checks


def _dup_key(blob: bytes) -> bytes:
    """envsns with its second property's key set to the first's."""
    first = 5 + blob[4]
    second = first + 8 + blob[first + 7] + 8
    out = bytearray(blob)
    out[second] = out[first]
    return bytes(out)


@pytest.mark.parametrize(
    ("blob", "match"),
    [
        (envsns_blob() + b"\x00", "does not match its count"),
        (b"\x02" + envsns_blob()[1:], "not a version 1 schema"),
        (envsns_blob()[:3] + bytes([15]) + envsns_blob()[4:], "does not match its count"),
        (envsns_blob()[:-3], "does not match its count"),
        (_dup_key(envsns_blob()), "share key"),
        (envsns_blob()[:3] + b"\x00" + envsns_blob()[4:], "1 to 64 properties"),
        (envsns_blob()[:2] + b"\x40" + envsns_blob()[3:], "outside the mask"),
        (renamed(envsns_blob(), "\xe9t\xe9".encode("latin-1").decode("latin-1")), "not ASCII"),
        (b"\x01" * 5000, "exceeds"),
    ],
    ids=["trailing", "version 2", "count 15", "truncated", "dup key", "no props", "mask", "ascii", "size"],
)
def test_a_malformed_schema_is_refused(blob: bytes, match: str) -> None:
    with pytest.raises(LearnError, match=match):
        parse_schema_v1(blob)


# ------------------------------------------------------------------ spec.cbor
# The format's own cases are tests/unit/mesh/test_spec_v1.py, on the shared vectors. These are
# what the learner adds: which sets a spec may describe, and that a bad one refuses the bundle.


def _spec(props: dict[str, Any] | None = None, **set_fields: Any) -> bytes:
    hints: dict[str, Any] = {"props": props or {}, **set_fields}
    return cbor2.dumps({"v": 1, "sets": {"envsns": hints}})


@pytest.mark.parametrize(
    ("spec", "match"),
    [
        (b"\xa1", "spec.cbor: truncated"),
        (cbor2.dumps({"v": 1, "sets": {"other": {"label": "x"}}}), "the bundle carries no such set"),
        (_spec({"99": {"label": "x"}}), "no property key 99"),
        (_spec({"1": {"writable": True}}), "the set's schema says read-only"),
        (b"\xa0" + bytes(16 * 1024), "exceeds"),
    ],
)
def test_a_bad_spec_refuses_the_bundle(spec: bytes, match: str) -> None:
    bundle = _app_bundle({"envsns": source_module(envsns_blob())}, extra={"spec.cbor": spec})
    with pytest.raises(LearnError, match=match):
        learn_bundle(bundle, core_registry())


def test_a_spec_may_describe_a_compiled_set(built: dict[str, bytes]) -> None:
    """The reference app's own spec on a gateway that compiles envsns: nothing learned, nothing refused."""
    learned = learn_bundle(built["spec"], FULL)
    assert learned.sets == ()
    assert learned.spec is not None


def test_a_spec_may_not_widen_a_compiled_set() -> None:
    bundle = _app_bundle(
        {"envsns": source_module(envsns_blob())}, extra={"spec.cbor": _spec({"1": {"writable": True}})}
    )
    with pytest.raises(LearnError, match="read-only"):
        learn_bundle(bundle, FULL)
