# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""spec.cbor v1 (shared/spec/spec_v1.py, linked as src/mesh/spec_v1.py) against its golden vectors.

The vectors in shared/spec/vectors/ are the format's record for every consumer:
bundle.py encodes envsns.spec.json to exactly envsns.spec.cbor, the gateway
decodes it back and refuses every document in invalid.json.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import cbor2
import pytest

from src.mesh import features_desc, spec_v1

VECTORS = Path(__file__).resolve().parents[5] / "shared" / "spec" / "vectors"
INVALID = json.loads((VECTORS / "invalid.json").read_text())


def _envsns_facts() -> dict[str, dict[int, bool]]:
    """The writability of each property of the sets the vector's application carries (envsns and blesns)."""
    sets = features_desc.get_registry().features
    return {name: {p.key: bool(p.access & 2) for p in sets[name].properties} for name in ("envsns", "blesns")}


def test_the_link_is_the_shared_codec() -> None:
    assert Path(spec_v1.__file__).resolve() == (VECTORS.parent / "spec_v1.py").resolve()


def test_the_envsns_vector_encodes_to_its_bytes() -> None:
    doc = spec_v1.from_json((VECTORS / "envsns.spec.json").read_text())
    assert spec_v1.encode(doc) == (VECTORS / "envsns.spec.cbor").read_bytes()


def test_the_envsns_vector_decodes_and_checks_against_the_compiled_set() -> None:
    raw = (VECTORS / "envsns.spec.cbor").read_bytes()
    doc = spec_v1.check(spec_v1.decode(raw), _envsns_facts())
    assert doc == json.loads((VECTORS / "envsns.spec.json").read_text())
    assert doc["sets"]["envsns"]["props"]["1"]["unit"] == "°C"


@pytest.mark.parametrize("canonical", [False, True])
def test_another_encoders_cbor_decodes_the_same(canonical: bool) -> None:
    doc = json.loads((VECTORS / "envsns.spec.json").read_text())
    assert spec_v1.decode(cbor2.dumps(doc, canonical=canonical)) == doc


def test_encoding_is_deterministic_whatever_the_key_order() -> None:
    a = {"v": 1, "sets": {"x": {"label": "A", "help": "B"}}}
    b = {"sets": {"x": {"help": "B", "label": "A"}}, "v": 1}
    assert spec_v1.encode(a) == spec_v1.encode(b)


@pytest.mark.parametrize("case", INVALID["cases"], ids=[c["name"] for c in INVALID["cases"]])
def test_an_invalid_document_is_refused(case: dict[str, Any]) -> None:
    sets = {name: {int(k): v for k, v in props.items()} for name, props in INVALID["sets"].items()}

    def read_and_check() -> None:
        doc = spec_v1.decode(bytes.fromhex(case["cbor_hex"])) if "cbor_hex" in case else case["doc"]
        spec_v1.check(doc, sets)

    with pytest.raises(spec_v1.SpecError) as exc:
        read_and_check()
    assert case["error"] in str(exc.value)


def test_an_oversize_document_is_refused() -> None:
    big = {"v": 1, "sets": {"x": {"help": "a" * spec_v1.MAX_BYTES}}}
    with pytest.raises(spec_v1.SpecError, match="exceeds"):
        spec_v1.encode(big)
    with pytest.raises(spec_v1.SpecError, match="exceeds"):
        spec_v1.decode(cbor2.dumps(big))


def test_a_set_whose_properties_are_unknown_is_checked_by_name_only() -> None:
    doc = {"v": 1, "sets": {"x": {"props": {"7": {"label": "Seven", "writable": True}}}}}
    assert spec_v1.check(doc, {"x": None}) == doc
    with pytest.raises(spec_v1.SpecError, match="no such set"):
        spec_v1.check(doc, {"y": None})
