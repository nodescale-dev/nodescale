# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Unit tests for EnvSensorNode — the demo envsns temp/humidity mock node.

Covers the three things the node has to do:

* the node polls to *decodable* envsns properties — every schema key round-trips
  through the real codec (the verify_hint check);
* the envsns alarm quartet sets and clears across the hysteresis band;
* the ``envsensor`` template resolves under the demo composition
  (``NodeFactory.compose(packs=[])``).

The autouse ``_mock_template_registry`` fixture (tests/unit/simulation/conftest.py)
resets the process-global template registry around each test.
"""

from __future__ import annotations

import asyncio

import pytest

from src.mesh.features_desc import NODE_SET, decode_message, get_registry
from src.simulation.mock.nodes.envsensor import (
    ENVSNS_ALM_HUM_HIGH,
    ENVSNS_ALM_HUM_LOW,
    ENVSNS_ALM_TEMP_HIGH,
    ENVSNS_ALM_TEMP_LOW,
    EnvSensorNode,
)

# The 14 envsns property names, straight from the composed registry so this test
# tracks the schema rather than a hand-copied list.
_ENVSNS_PROPS = {p.name for p in get_registry().features["envsns"].properties}


def _envsns(node: EnvSensorNode) -> dict:
    """Return the envsns data dict from a single generate call."""
    return node._generate_envsns_data()


@pytest.mark.unit
class TestEnvsnsRoundTrip:
    """The node emits schema-true, codec-decodable envsns CBOR."""

    def test_poll_decodes_every_envsns_key(self) -> None:
        """A full poll round-trips every envsns property through the real codec.

        handle_fget invalidates the diff snapshot, generates the full feature
        data, and encodes it to integer keys via the symlinked features_desc
        codec. Decoding that response must recover the envsns set with every one
        of its 14 property keys — no schema fork.
        """
        node = EnvSensorNode("env-rt-1", air_temp=22.0, humidity=45.0, drift=False)

        response = asyncio.run(node.handle_fget(None, []))
        decoded = decode_message(response)

        # envsns rides feature key 64.
        assert 64 in response
        assert "envsns" in decoded
        assert set(decoded["envsns"].keys()) == _ENVSNS_PROPS
        # Readings survive the float32 wire quantization.
        assert decoded["envsns"]["air_temp"] == pytest.approx(22.0)
        assert decoded["envsns"]["humidity"] == pytest.approx(45.0)
        assert decoded["envsns"]["sensor_ok"] is True

    def test_poll_emits_full_envsensor_role(self) -> None:
        """The role composes envsns + tagctl + blesns on top of the always-on node/pwr."""
        node = EnvSensorNode("env-role-1", drift=False)

        decoded = decode_message(asyncio.run(node.handle_fget(None, [])))

        assert {NODE_SET, "pwr", "envsns", "tagctl", "blesns"} <= set(decoded.keys())


@pytest.mark.unit
class TestEnvsnsAlarmHysteresis:
    """The fixed-threshold alarms latch and clear across the hysteresis band."""

    def test_high_temp_alarm_sets_clears_and_returns_to_normal(self) -> None:
        """TEMP_HIGH trips above temp_high, holds through the band, clears below it.

        Defaults: temp_high=60, alarm_hyst=2 → the return band is [58, 60].
        """
        node = EnvSensorNode("env-alm-1", air_temp=22.0, drift=False)
        bit = 1 << ENVSNS_ALM_TEMP_HIGH

        # Nominal: no alarm.
        d = _envsns(node)
        assert d["alarms_active"] == 0
        assert d["alarm"] == 0  # ALARM_STATE_NO_ALARM

        # Above threshold → active.
        node.set_reading(air_temp=65.0)
        d = _envsns(node)
        assert d["alarms_active"] & bit
        assert d["alarm"] == 1  # ALARM_STATE_ALARM

        # Inside the hysteresis band (58 < 59 < 60) → still latched active.
        node.set_reading(air_temp=59.0)
        d = _envsns(node)
        assert d["alarms_active"] & bit, "hysteresis must hold the alarm inside the band"

        # Below the band → clears to RTN.
        node.set_reading(air_temp=57.0)
        d = _envsns(node)
        assert not (d["alarms_active"] & bit)
        assert d["alarms_rtn"] & bit
        assert d["alarm"] == 3  # ALARM_STATE_RETURNED_TO_NORMAL

    def test_low_temp_alarm_bit(self) -> None:
        """TEMP_LOW trips below temp_low."""
        node = EnvSensorNode("env-alm-lo", air_temp=22.0, temp_low=0.0, drift=False)
        node.set_reading(air_temp=-5.0)
        assert _envsns(node)["alarms_active"] & (1 << ENVSNS_ALM_TEMP_LOW)

    def test_humidity_alarm_bits(self) -> None:
        """HUM_HIGH / HUM_LOW trip on the humidity channel independently of temp."""
        high = EnvSensorNode("env-hum-hi", humidity=45.0, drift=False)
        high.set_reading(humidity=90.0)
        assert _envsns(high)["alarms_active"] & (1 << ENVSNS_ALM_HUM_HIGH)

        low = EnvSensorNode("env-hum-lo", humidity=45.0, drift=False)
        low.set_reading(humidity=10.0)
        assert _envsns(low)["alarms_active"] & (1 << ENVSNS_ALM_HUM_LOW)

    def test_board_absent_alarm_follows_sensor_ok(self) -> None:
        """A missing board raises BRD_ABSENT (bit 4) with no hysteresis."""
        node = EnvSensorNode("env-absent", sensor_ok=False, drift=False)
        d = _envsns(node)
        assert d["alarms_active"] & (1 << 4)
        assert d["sensor_ok"] is False

    def test_alarms_ack_clears_rtn(self) -> None:
        """Writing envsns.alarms_ack clears the acknowledged RTN bits."""
        node = EnvSensorNode("env-ack", air_temp=22.0, drift=False)
        bit = 1 << ENVSNS_ALM_TEMP_HIGH

        node.set_reading(air_temp=65.0)
        _envsns(node)  # latch active
        node.set_reading(air_temp=50.0)
        assert _envsns(node)["alarms_rtn"] & bit  # cleared to RTN

        asyncio.run(node._process_desired_properties({"envsns": {"alarms_ack": bit}}))
        d = _envsns(node)
        assert not (d["alarms_rtn"] & bit)
        assert d["alarm"] == 0  # back to NO_ALARM


@pytest.mark.unit
class TestEnvsensorTemplate:
    """The envsensor template resolves under the demo composition."""

    def test_envsensor_registered_under_demo_composition(self) -> None:
        """compose(packs=[]) — the demo composition — registers envsensor.

        A demo-range set's pack-free mock template must be reachable from the
        empty-pack compose, so demo_default.yaml can name it.
        """
        from src.simulation.mock.scenarios.factory import NodeFactory

        NodeFactory.compose(packs=[])
        assert "envsensor" in NodeFactory.get_available_templates()

        node = NodeFactory.create_node(
            device_id="env-tmpl-1",
            template="envsensor",
            config={"air_temp": 30.0, "humidity": 50.0},
        )
        assert node.node_type == "envsensor"
        assert isinstance(node, EnvSensorNode)
