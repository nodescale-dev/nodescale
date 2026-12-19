# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A node's feature sets: compiled first, then those learned from its bundle (src/mesh/learned_sets.py).

The decoder, the featSets prune and the encoder resolve a node through the same
``NodeSchema``. A node with no application, or one whose sets are compiled in,
reads exactly as before; a node running a bundle the gateway learned reads that
bundle's sets.
"""

from __future__ import annotations

import math
from typing import Any

import pytest

from src.core.firmware.constants import AppState
from src.core.firmware.learned.service import LearnedSchemaService
from src.core.firmware.rules.bundle_rules import parse_bundle
from src.core.firmware.rules.bundle_schemas import parse_schema_v1
from src.mesh import codec, features_desc
from src.mesh.codec import decode_inbound_partial, encode_outbound, node_schema
from src.mesh.feature_encoder import PropType
from src.mesh.features_desc import NODE_SET
from src.mesh.learned_sets import NodeSchema, as_feature_set, node_app_state
from tests.fixtures.app_schemas import (
    ENVSNS_SPEC,
    MYSET_KEY,
    build_app_bundle,
    core_registry,
    envsns_blob,
    myapp_bundle,
    myset_blob,
    renamed,
)
from tests.fixtures.learned_schema_repo import InMemoryLearnedSchemaRepo

pytestmark = pytest.mark.unit

FULL = features_desc.get_registry()
APP = FULL.features["app"]
NODE_FEATURE_SET = FULL.features[NODE_SET]


def _key(fs: Any, name: str) -> int:
    prop = fs.get_prop_by_name(name)
    assert prop is not None
    return int(prop.key)


def _service() -> tuple[LearnedSchemaService, dict[str, str]]:
    """The gateway's service with myapp 1.0.0 and 2.0.0 (2.0.0 adds dew_point) kept; version -> hash."""
    repo = InMemoryLearnedSchemaRepo()
    svc = LearnedSchemaService(repo, FULL)
    assert svc.add_bundle(myapp_bundle("1.0.0"), "myapp-1.0.0.fpk") == 1
    assert svc.add_bundle(myapp_bundle("2.0.0", extra=True), "myapp-2.0.0.fpk") == 1
    return svc, {b.version: sha[:16] for sha, b in repo.bundles.items()}


def _app_wire(h: str, sta: int = int(AppState.ACTIVE), pack: str = "myapp") -> dict[int, Any]:
    return {_key(APP, "hash"): h, _key(APP, "sta"): sta, _key(APP, "pack"): pack}


def _myset_names() -> dict[str, int]:
    return {p.name: p.key for p in parse_schema_v1(myset_blob()).props}


# ------------------------------------------------------------------ the node's schema


class TestNodeSchema:
    def test_without_learned_sets_it_is_the_compiled_registry(self) -> None:
        node = NodeSchema("demo")
        assert node.set_for_key(64) is FULL.features["envsns"]
        assert node.set_for_key(MYSET_KEY) is None
        assert node.set_by_name(NODE_SET) is FULL.features[NODE_SET]

    def test_a_learned_set_resolves_by_key_and_name(self) -> None:
        learned = parse_schema_v1(myset_blob())
        node = NodeSchema("myapp", {MYSET_KEY: learned})
        fs = node.set_for_key(MYSET_KEY)
        assert fs is not None
        assert fs.name == "myset"
        assert node.set_by_name("myset") is fs
        assert node.set_for_key(1) is FULL.features[NODE_SET]

    def test_a_compiled_set_wins_its_key(self) -> None:
        shadowed = parse_schema_v1(renamed(envsns_blob(), "other", key=64))
        node = NodeSchema("demo", {64: shadowed})
        assert node.set_for_key(64) is FULL.features["envsns"]
        assert node.set_by_name("other") is None
        assert node.learned == {}

    def test_sizes_and_initial_values_come_from_the_blob(self) -> None:
        # tagctl, the framework's set whose float array is sized by a constant and starts NaN.
        tagctl = FULL.features["tagctl"]
        learned = parse_schema_v1(renamed(bytes(FULL.schema_blob(tagctl)), "mytags", key=71))
        fs = as_feature_set(learned)
        for compiled in tagctl.properties:
            prop = fs.get_prop_by_name(compiled.name)
            assert prop is not None
            assert (prop.key, prop.prop_type, prop.access) == (compiled.key, compiled.prop_type, compiled.access)
            assert prop.array_max_count == codec._resolve_array_size(compiled, tagctl)
            assert codec._resolve_array_size(prop, fs) == prop.array_max_count

    def test_a_built_set_is_kept_by_its_blob(self) -> None:
        built: dict[bytes, Any] = {}
        learned = parse_schema_v1(myset_blob())
        assert as_feature_set(learned, built) is as_feature_set(learned, built)
        assert list(built) == [learned.blob]

    def test_the_app_state_is_the_twins_updated_by_the_report(self) -> None:
        prior = {"app": {"cur": "myapp@1.0.0", "hash": "a" * 16, "sta": 5}}
        state = node_app_state({APP.key: {_key(APP, "hash"): "b" * 16}}, prior)
        assert state == {"cur": "myapp@1.0.0", "hash": "b" * 16, "sta": 5}


# ------------------------------------------------------------------ decoding


class TestDecode:
    def test_a_node_with_no_application_decodes_as_before(self) -> None:
        svc, _ = _service()
        wire = {1: {_key(NODE_FEATURE_SET, "uptime"): 7}, MYSET_KEY: {1: 21.5}}
        plain = decode_inbound_partial(wire)
        resolved = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
        assert resolved == plain
        assert str(MYSET_KEY) in plain.unknown_keys

    def test_a_node_running_a_learned_bundle_decodes_its_set(self) -> None:
        svc, hashes = _service()
        names = _myset_names()
        temp, hum = next(iter(names)), list(names)[1]
        wire = {APP.key: _app_wire(hashes["1.0.0"]), MYSET_KEY: {names[temp]: 21.5, names[hum]: 40.0, 99: 1}}
        got = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
        assert got.decoded["myset"] == {temp: 21.5, hum: 40.0}
        assert "99" in got.unknown_keys[str(MYSET_KEY)]
        assert got.coercion_failures == {}

    def test_floats_are_canonicalized_like_a_compiled_sets(self) -> None:
        svc, hashes = _service()
        names = _myset_names()
        temp = next(p.name for p in parse_schema_v1(myset_blob()).props if p.type == PropType.FLOAT)
        noisy = 2.0999999046325684
        wire = {APP.key: _app_wire(hashes["1.0.0"]), MYSET_KEY: {names[temp]: noisy}}
        got = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
        assert got.decoded["myset"][temp] == 2.1

    def test_the_twin_names_the_bundle_when_the_report_does_not(self) -> None:
        svc, hashes = _service()
        names = _myset_names()
        prior = {"app": {"hash": hashes["2.0.0"], "sta": int(AppState.ACTIVE), "pack": "myapp"}}
        wire = {MYSET_KEY: {11: 9.25, names[next(iter(names))]: 20.0}}
        got = decode_inbound_partial(wire, prior_state=prior, schema=node_schema(wire, prior, svc))
        assert got.decoded["myset"]["dew_point"] == 9.25

    def test_an_older_bundle_does_not_know_the_newer_property(self) -> None:
        svc, hashes = _service()
        wire = {APP.key: _app_wire(hashes["1.0.0"]), MYSET_KEY: {11: 9.25}}
        got = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
        assert got.decoded["myset"] == {}
        assert "11" in got.unknown_keys[str(MYSET_KEY)]

    def test_a_node_on_trial_reads_its_goals_sets(self) -> None:
        svc, _ = _service()
        wire = {
            APP.key: {_key(APP, "sta"): int(AppState.TRIAL), _key(APP, "set"): "myapp@2.0.0"},
            MYSET_KEY: {11: 9.25},
        }
        got = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
        assert got.decoded["myset"] == {"dew_point": 9.25}


def test_a_learned_envsns_decodes_as_the_compiled_one(
    monkeypatch: pytest.MonkeyPatch, tmp_path_factory: pytest.TempPathFactory
) -> None:
    """On a gateway without the demo pack, the reference app's real bundle teaches envsns, which
    decodes the reference node's report exactly as a gateway with the pack compiled in does."""
    envsns = FULL.features["envsns"]
    wire = {
        APP.key: {_key(APP, "pack"): "demo"},
        64: {
            p.key: (19.25 if p.prop_type == PropType.FLOAT else 1) for p in envsns.properties if p.array_max_count == 0
        },
    }
    compiled = decode_inbound_partial(wire)

    core = core_registry()
    blob = build_app_bundle(tmp_path_factory.mktemp("envsensor"), spec=ENVSNS_SPEC)
    svc = LearnedSchemaService(InMemoryLearnedSchemaRepo(), core)
    assert svc.add_bundle(blob, "envsensor-0.1.0.fpk") == 2  # envsns and blesns
    monkeypatch.setattr(codec, "get_registry", lambda: core)
    sha = parse_bundle(blob).sha256
    wire[APP.key][_key(APP, "hash")] = sha[:16]
    wire[APP.key][_key(APP, "sta")] = int(AppState.ACTIVE)
    learned = decode_inbound_partial(wire, schema=node_schema(wire, None, svc))
    assert learned.decoded["envsns"] == compiled.decoded["envsns"]
    assert learned.unknown_keys == compiled.unknown_keys == {}


# ------------------------------------------------------------------ encoding


def test_a_compiled_set_whose_key_names_a_learned_one_is_held_back() -> None:
    """envsns (64, pack demo) is not written to a myapp node, whatever it runs at 64."""
    svc, hashes = _service()
    prior = {"app": {"hash": hashes["1.0.0"], "sta": int(AppState.ACTIVE), "pack": "myapp"}}
    data = {"envsns": {"sampleSec": 30}, NODE_SET: {"do_id": 1}}
    out = encode_outbound(data, prior_state=prior, schema=node_schema({}, prior, svc))
    assert out == encode_outbound({NODE_SET: {"do_id": 1}})


def _myapp_node() -> tuple[dict[str, Any], NodeSchema]:
    svc, hashes = _service()
    prior = {"app": {"hash": hashes["1.0.0"], "sta": int(AppState.ACTIVE), "pack": "myapp"}}
    return prior, node_schema({}, prior, svc)


def test_a_learned_set_is_written_by_the_bundles_keys() -> None:
    """A write to a learned set goes out at its key, each value coerced by its type (float32 at the wire)."""
    prior, schema = _myapp_node()
    names = _myset_names()
    out = encode_outbound(
        {"myset": {"sample_interval": 30.0, "temp_high": 2.1}, NODE_SET: {"do_id": 1}},
        prior_state=prior,
        schema=schema,
    )
    assert out[MYSET_KEY] == {names["sample_interval"]: 30, names["temp_high"]: pytest.approx(2.1, abs=1e-6)}
    assert isinstance(out[MYSET_KEY][names["sample_interval"]], int)
    assert out[NODE_FEATURE_SET.key] == {_key(NODE_FEATURE_SET, "do_id"): 1}


def test_a_set_neither_compiled_nor_learned_is_left_out() -> None:
    prior, schema = _myapp_node()
    assert encode_outbound({"nosuchset": {"x": 1}}, prior_state=prior, schema=schema) == {}


def test_an_unknown_property_of_a_learned_set_is_refused() -> None:
    prior, schema = _myapp_node()
    with pytest.raises(KeyError, match="nosuch"):
        encode_outbound({"myset": {"nosuch": 1}}, prior_state=prior, schema=schema)


def test_domain_coercion_and_text_capacity_read_a_learned_set() -> None:
    _, schema = _myapp_node()
    learned = {fs.name: fs for fs in schema.learned.values()}
    assert codec.coerce_domain_properties({"myset": {"sample_interval": 30.0}}, learned) == {
        "myset": {"sample_interval": 30}
    }
    assert codec.coerce_domain_properties({"myset": {"sample_interval": 30.0}}) == {"myset": {"sample_interval": 30.0}}
    assert codec.text_capacity("myset", "sample_interval", learned) is None
    assert codec.text_capacity("app", "cur") == codec.text_capacity("app", "cur", learned)


def test_nan_init_reads_as_none_in_a_learned_array() -> None:
    """A sparse delta in a learned FLOAT_ARRAY pads from the blob's initial value, as a compiled one does."""
    tagctl = FULL.features["tagctl"]
    arr = next(p for p in tagctl.properties if p.prop_type == PropType.FLOAT_ARRAY)
    learned = parse_schema_v1(renamed(bytes(FULL.schema_blob(tagctl)), "mytags", key=71))
    node = NodeSchema("myapp", {71: learned})
    fs = node.set_for_key(71)
    assert fs is not None
    prop = fs.get_prop_by_name(arr.name)
    assert prop is not None
    assert math.isnan(prop.init_value)
    got = decode_inbound_partial({71: {arr.key: [0b10, [3.5]]}}, schema=node)
    assert got.decoded["mytags"][arr.name][:2] == [None, 3.5]
    assert len(got.decoded["mytags"][arr.name]) == prop.array_max_count
