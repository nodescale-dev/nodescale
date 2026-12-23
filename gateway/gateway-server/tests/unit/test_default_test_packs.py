# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The default test packs: the reference application's, or the ones a product sets."""

from __future__ import annotations

from typing import TYPE_CHECKING

import pytest

from src.composition.contract import PackRegistration
from src.simulation.mock.nodes.envsensor import EnvSensorNode
from src.simulation.mock.scenarios.factory import NodeFactory
from tests._products import default_test_packs, set_default_test_packs

if TYPE_CHECKING:
    from collections.abc import Iterator

pytestmark = pytest.mark.unit

#: A template no pack of the reference application provides.
PROBE_TEMPLATE = "default_packs_probe"


def _probe_packs() -> list[PackRegistration]:
    return [PackRegistration(id="probe", mock_templates={PROBE_TEMPLATE: EnvSensorNode})]


class TestTheDefault:
    def test_is_the_reference_applications_packs(self) -> None:
        from src.composition.demo import packs

        assert [pack.id for pack in default_test_packs()] == [pack.id for pack in packs()]

    def test_is_what_each_test_starts_composed_with(self) -> None:
        assert PROBE_TEMPLATE not in NodeFactory.get_available_templates()


class TestAProductsPacks:
    # Class scope, so the packs are set before the function-scoped per-test
    # reset in the root conftest composes them, as a product's conftest sets
    # them before any test runs.
    @pytest.fixture(autouse=True, scope="class")
    def product_packs(self) -> Iterator[None]:
        set_default_test_packs(_probe_packs)
        try:
            yield
        finally:
            set_default_test_packs(None)

    def test_are_what_default_test_packs_returns(self) -> None:
        # Imported by name at the top of this module, as the framework's tests
        # import it: the override reaches it all the same.
        assert [pack.id for pack in default_test_packs()] == ["probe"]

    def test_are_what_each_test_starts_composed_with(self) -> None:
        assert PROBE_TEMPLATE in NodeFactory.get_available_templates()

    def test_are_built_once(self) -> None:
        assert default_test_packs() is default_test_packs()


def test_clearing_the_override_restores_the_reference_applications_packs() -> None:
    from src.composition.demo import packs

    set_default_test_packs(_probe_packs)
    try:
        assert [pack.id for pack in default_test_packs()] == ["probe"]
    finally:
        set_default_test_packs(None)
    assert [pack.id for pack in default_test_packs()] == [pack.id for pack in packs()]
