# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Enable-mask positions are part of a feature set's wire identity.

``node.featureMask`` bit N means the set at position N. An image that carries
only some sets (a product without some packs, a per-device subset) must keep each set's
bit, or the same mask would name different sets on different images. These
tests pin that the registry and the generated C both use the explicit position,
and that a dense registry emits the same C as a positional layout.
"""

from __future__ import annotations

import pytest

from src.mesh.feature_codegen import FeatureCodegen
from src.mesh.feature_encoder import (
    FeatureRegistry,
    FeatureSet,
    PropAccess,
    PropDescriptor,
    PropType,
    Role,
)
from src.mesh.features_desc import NODE_SET


def _set(name: str, key: int, *, always_on: bool = False) -> FeatureSet:
    props = [PropDescriptor("val", 1, PropType.UINT8, PropAccess.READ, description="a value")]
    if name == NODE_SET:
        props.append(
            PropDescriptor(
                "featSets",
                36,
                PropType.UINT8_ARRAY,
                PropAccess.READ,
                description="enabled keys",
                array_max_count="NODE_MAX_FEATURE_SETS",
                init_value=0,
            )
        )
    return FeatureSet(name=name, key=key, properties=props, always_on=always_on)


def _sparse() -> FeatureRegistry:
    """node at bit 0, pwr at bit 5, envsns at bit 10 — the envnode shape."""
    from src.mesh.feature_encoder import Constant

    node_set = _set(NODE_SET, 1, always_on=True)
    node_set.constants.append(Constant("NODE_MAX_FEATURE_SETS", 16, "bound"))
    return FeatureRegistry(
        [node_set, _set("pwr", 6, always_on=True), _set("envsns", 64)],
        roles=[Role(name="envnode", features=["envsns"])],
        positions={NODE_SET: 0, "pwr": 5, "envsns": 10},
    )


class TestRegistryUsesPositions:
    def test_feature_bit_is_the_position_not_the_index(self) -> None:
        reg = _sparse()
        assert reg.feature_bit("envsns") == 1 << 10
        assert reg.feature_bit("pwr") == 1 << 5

    def test_masks_decode_through_positions(self) -> None:
        reg = _sparse()
        assert reg.always_on_mask() == (1 << 0) | (1 << 5)
        assert reg.role_mask("envnode") == (1 << 0) | (1 << 5) | (1 << 10)
        assert reg.feature_names_from_mask((1 << 10) | (1 << 2)) == {"envsns"}

    def test_sparse_registry_rejects_bits_it_does_not_carry(self) -> None:
        reg = _sparse()
        ok, reason = reg.validate_mask(reg.role_mask("envnode") | (1 << 2))
        assert not ok
        assert "0x4" in reason

    def test_default_positions_are_dense(self) -> None:
        reg = FeatureRegistry([_set(NODE_SET, 1, always_on=True), _set("pwr", 6)])
        assert reg.is_dense
        assert reg.feature_bit("pwr") == 1 << 1
        assert not _sparse().is_dense


class TestPositionValidation:
    @pytest.mark.parametrize(
        ("positions", "needle"),
        [
            ({NODE_SET: 0, "pwr": 0}, "Duplicate enable-mask position 0"),
            ({NODE_SET: 0, "pwr": 32}, "outside the uint32 enable mask"),
            ({NODE_SET: 3, "pwr": 1}, "out of order"),
            ({NODE_SET: 0}, "has no enable-mask position"),
            ({NODE_SET: 0, "pwr": 1, "ghost": 2}, "unknown feature set 'ghost'"),
        ],
    )
    def test_bad_positions_fail_validation(self, positions: dict[str, int], needle: str) -> None:
        reg = FeatureRegistry([_set(NODE_SET, 1, always_on=True), _set("pwr", 6)], positions=positions)
        errors, _ = reg.validate()
        assert any(needle in e for e in errors), errors


class TestGeneratedC:
    def test_sparse_image_emits_global_bits_and_dense_ids(self) -> None:
        reg = _sparse()
        header = FeatureCodegen(reg).generate_header()
        assert "FEATURE_SET_ENVSNS = 2," in header
        assert "#define FEATURE_ENVSNS_ENABLED   (1UL << 10)" in header
        assert "#define FEATURE_PWR_ENABLED   (1UL << 5)" in header

    def test_sparse_image_gives_a_set_with_no_position_no_bit(self) -> None:
        """An application pack's set has no position: it gets no enable bit."""
        base = _sparse()
        reg = FeatureRegistry(
            [*base.feature_sets, _set("appset", 65)],
            roles=base.roles,
            positions=dict(base.positions),
        )
        header = FeatureCodegen(reg).generate_header()
        assert "FEATURE_APPSET_ENABLED" not in header
        assert "#define FEATURE_KEY_APPSET 65" in header
        assert "#define FEATURE_ENVSNS_ENABLED   (1UL << 10)" in header

    def test_sparse_image_fills_feat_sets_by_bit_and_rejects_absent_bits(self) -> None:
        source = FeatureCodegen(_sparse()).generate_source()
        assert "static const uint32_t k_feature_set_bits[FEATURE_SET_COUNT]" in source
        assert "if (mask & k_feature_set_bits[id])" in source
        assert "static const uint32_t k_present_mask = " in source
        assert "no such feature set in this image" in source

    def test_dense_image_keeps_the_positional_c(self) -> None:
        reg = FeatureRegistry(
            [_set(NODE_SET, 1, always_on=True), _set("pwr", 6)],
            positions={NODE_SET: 0, "pwr": 1},
        )
        codegen = FeatureCodegen(reg)
        header, source = codegen.generate_header(), codegen.generate_source()
        assert "#define FEATURE_PWR_ENABLED   (1 << FEATURE_SET_PWR)" in header
        assert "k_feature_set_bits" not in source
        assert "k_present_mask" not in source
