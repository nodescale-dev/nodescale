# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""An optional core set says what a node can do, never what kind of node it is.

tagctl and thrdnet may be carried by any kind of node, so neither marks a
role: a node that reports only the always-on sets and tagctl is no
environmental sensor, though that role lists tagctl.
"""

from __future__ import annotations

import pytest

from src.core.devices.rules.device_classification import role_discriminators, roles_from_features
from src.mesh.features_desc import NODE_SET, OPTIONAL_SETS, get_registry

pytestmark = pytest.mark.unit


def test_no_role_is_discriminated_by_an_optional_set() -> None:
    for role in get_registry().capability_roles:
        assert role_discriminators(role.name).isdisjoint(OPTIONAL_SETS), role.name


def test_the_env_sensor_is_known_by_its_own_set() -> None:
    assert role_discriminators("envsensor") == frozenset({"envsns", "blesns"})


def test_a_node_with_tags_alone_has_no_role() -> None:
    assert not any(roles_from_features([NODE_SET, "pwr", "tagctl"]).values())
    assert roles_from_features([NODE_SET, "pwr", "envsns"])["envsensor"]
