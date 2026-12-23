# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""app_only properties: an application on the node carries them, no compiled image does.

A property marked ``PropDescriptor.app_only`` is registered by an application
from the schema its bundle carries. ``build_image_registry`` leaves it out of
every compiled image, so no C firmware reports, accepts or stores a setting it
does not act on. The gateway's model (``get_registry()``) keeps it, and so does
the schema blob a bundle carries, which the gateway reads as the same set.
"""

from __future__ import annotations

import pytest

from src.core.firmware.rules.bundle_schemas import parse_schema_v1
from src.mesh import features_core, features_demo, features_desc
from src.mesh.feature_codegen import FeatureCodegen
from src.mesh.feature_encoder import FeatureSet, Fragment, PropAccess, PropDescriptor, PropType
from src.mesh.features_desc import NODE_SET, build_image_registry

pytestmark = pytest.mark.unit

GAUGE = FeatureSet(
    name="gauge",
    key=200,
    description="test set gauge",
    properties=[
        PropDescriptor("level", 1, PropType.UINT32, PropAccess.READ, description="level"),
        PropDescriptor("trim", 2, PropType.FLOAT, PropAccess.RW, description="trim", init_value=0.0, app_only=True),
    ],
)
# A position, so an image can compile the set in (a compiled set takes an enable-mask bit).
PROBE = Fragment(pack="probe", feature_sets=[GAUGE], positions={"gauge": min(features_desc.RESERVED_PACK_POSITIONS)})
FRAGMENTS = [features_core.CORE_FRAGMENT, features_demo.DEMO_FRAGMENT, PROBE]


@pytest.fixture
def model(monkeypatch: pytest.MonkeyPatch):
    """The data model with the probe pack's fragment in it, as a registered pack's would be."""
    registry = features_desc._assemble(FRAGMENTS)
    monkeypatch.setattr(features_desc, "_registry", registry)
    monkeypatch.setattr(features_desc, "FRAGMENTS", FRAGMENTS, raising=False)
    return registry


def _props(registry, set_name: str) -> set[str]:
    return {p.name for p in registry.features[set_name].properties}


def test_the_model_carries_them(model) -> None:
    assert features_desc.get_registry() is model
    assert _props(model, "gauge") == {"level", "trim"}
    assert {(fs.name, p.name) for fs in model.feature_sets for p in fs.properties if p.app_only} == {("gauge", "trim")}


@pytest.mark.parametrize(
    "build",
    [
        pytest.param(lambda: build_image_registry(), id="whole-model image"),
        pytest.param(lambda: build_image_registry(sets=[NODE_SET, "pwr", "gauge"]), id="named sets"),
        pytest.param(
            lambda: build_image_registry(sets=[NODE_SET, "pwr", "gauge"], nv_layout="extended", runtime_sets=True),
            id="runtime sets",
        ),
    ],
)
def test_no_compiled_image_carries_them(model, build) -> None:
    image = build()
    assert _props(image, "gauge") == {"level"}
    header = FeatureCodegen(image).generate_header()
    assert "gauge_properties_t" in header
    assert " trim;" not in header
    assert _props(model, "gauge") == {"level", "trim"}, "building an image changed the shared definition"


def test_the_bundle_schema_carries_them(model) -> None:
    """The module an application registers the set from holds them, and the gateway reads it as the compiled set."""
    fs = model.features["gauge"]
    module = FeatureCodegen(model).generate_mpy_module(fs)
    blob = model.schema_blob(fs)
    assert f"SCHEMA = {blob!r}" in module
    assert {p.name for p in parse_schema_v1(blob).props} == {"level", "trim"}


def test_an_image_property_may_not_count_its_elements_in_one() -> None:
    counted = FeatureSet(
        name="gauge",
        key=200,
        properties=[
            PropDescriptor("n", 1, PropType.UINT8, PropAccess.READ, app_only=True),
            PropDescriptor("samples", 2, PropType.FLOAT_ARRAY, PropAccess.READ, array_max_count=4, count_field="n"),
        ],
    )
    fragments = [
        features_core.CORE_FRAGMENT,
        features_demo.DEMO_FRAGMENT,
        Fragment(pack="probe", feature_sets=[counted]),
    ]
    assert _props(features_desc._assemble(fragments), "gauge") == {"n", "samples"}
    with pytest.raises(ValueError, match=r"gauge\.samples counts its elements in n, which is app_only"):
        features_desc._assemble(fragments, image=True)
