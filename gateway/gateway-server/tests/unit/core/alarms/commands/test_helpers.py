# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Unit tests for alarm command helpers.

Patching strategy: _helpers imports get_config at module level (not deferred),
so patches for that name must target _helpers_mod.get_config directly.
set_single_property is imported inside the function body (deferred), so it is
patched at the source module (_sdp_mod) per the standard deferred-import pattern.
"""

# isort: skip_file
# ruff: noqa: I001

from unittest.mock import MagicMock

# Pre-load set_device_properties to avoid the circular import that occurs
# when monkeypatch tries to import it directly.
import src.core.devices.use_cases.commands.set_device_properties  # noqa: F401  # pyright: ignore[reportUnusedImport]

import src.core.alarms.use_cases.commands._helpers as _helpers_mod
import src.core.devices.use_cases.commands.set_device_properties as _sdp_mod

from src.core.alarms.use_cases.commands._helpers import _send_firmware_ack


def test_send_firmware_ack_uses_canonical_write(monkeypatch):
    """_send_firmware_ack must call set_single_property, not mesh_service directly."""
    from src.core.observability.use_cases.source_taxonomy import (
        SourceKind,
        SourceSubsystem,
    )

    mesh_service = MagicMock()
    store = MagicMock()
    config = MagicMock()
    config.device_id = "AABBCCDDEEFF"

    called = {}

    def fake_set_single(*, store, mesh_service, node_id, feature_set, prop_name, value, **kwargs):
        called["args"] = (node_id, feature_set, prop_name, value)
        called["kwargs"] = kwargs
        del store, mesh_service
        response = MagicMock()
        response.status = "queued"
        return response

    monkeypatch.setattr(_helpers_mod, "get_config", lambda _s, _w: config)
    monkeypatch.setattr(_sdp_mod, "set_single_property", fake_set_single)

    _send_firmware_ack(mesh_service, store, "node-1", "envsns", 3)

    assert called["args"] == ("node-1", "envsns", "alarms_ack", 1 << 3)
    # The firmware ack is tagged OPERATOR/ALARM_ACK (operator-initiated).
    assert called["kwargs"].get("source") == (
        SourceKind.OPERATOR,
        SourceSubsystem.ALARM_ACK,
    )
    mesh_service.set_desired_property.assert_not_called()


def test_send_firmware_ack_noop_when_mesh_or_store_missing():
    # Both branches: missing mesh_service, missing store.
    _send_firmware_ack(None, MagicMock(), "node-1", "envsns", 1)
    _send_firmware_ack(MagicMock(), None, "node-1", "envsns", 1)


def test_send_firmware_ack_noop_when_node_missing(monkeypatch):
    mesh_service = MagicMock()
    store = MagicMock()
    # _helpers binds get_config at module level; patch the bound name directly.
    monkeypatch.setattr(_helpers_mod, "get_config", lambda _s, _w: None)
    _send_firmware_ack(mesh_service, store, "node-1", "envsns", 1)
    mesh_service.set_desired_property.assert_not_called()


def test_send_firmware_ack_swallows_api_error(monkeypatch):
    """ApiError from set_single_property is logged but not re-raised (best-effort)."""
    from src.infrastructure.errors import ApiError

    mesh_service = MagicMock()
    store = MagicMock()
    config = MagicMock()
    config.device_id = "AABBCCDDEEFF"

    def raise_api_error(**_kwargs):
        raise ApiError(status=404, title="Not Found", detail="node missing")

    monkeypatch.setattr(_helpers_mod, "get_config", lambda _s, _w: config)
    monkeypatch.setattr(_sdp_mod, "set_single_property", raise_api_error)

    # Must not raise.
    _send_firmware_ack(mesh_service, store, "node-1", "envsns", 3)


def test_send_firmware_ack_swallows_unexpected_errors(monkeypatch):
    """_send_firmware_ack is fire-and-forget — any exception from set_single_property is swallowed."""
    mesh_service = MagicMock()
    store = MagicMock()
    config = MagicMock()
    config.device_id = "AABBCCDDEEFF"

    def raise_runtime_error(**_kwargs):
        # Simulates e.g. MeshNodeNotFoundError (Exception subclass, not ApiError)
        # that can arise from a node deregistering mid-operation.
        raise RuntimeError("node vanished")

    monkeypatch.setattr(_helpers_mod, "get_config", lambda _s, _w: config)
    monkeypatch.setattr(_sdp_mod, "set_single_property", raise_runtime_error)

    # Must not raise.
    _send_firmware_ack(mesh_service, store, "node-1", "envsns", 3)


def _capture_writes(monkeypatch, device_id: str = "AABBCCDDEEFF") -> list[tuple[str, str, int]]:
    config = MagicMock()
    config.device_id = device_id
    writes: list[tuple[str, str, int]] = []

    def fake_set_single(*, feature_set, prop_name, value, **_kwargs):
        writes.append((feature_set, prop_name, value))
        return MagicMock()

    monkeypatch.setattr(_helpers_mod, "get_config", lambda _s, _w: config)
    monkeypatch.setattr(_sdp_mod, "set_single_property", fake_set_single)
    return writes


def test_a_learned_set_takes_its_ack_on_the_property_its_spec_names(monkeypatch):
    from src.core.alarms.learned_alarms import LEARNED_ALARMS, LearnedAlarmView

    writes = _capture_writes(monkeypatch)
    LEARNED_ALARMS.record(
        "AABBCCDDEEFF",
        [LearnedAlarmView(set_name="climate", label="Climate", active="faults", rtn="cleared", ack="seen", state=None)],
    )
    try:
        _send_firmware_ack(MagicMock(), MagicMock(), "node-1", "climate", 2)
        _send_firmware_ack(MagicMock(), MagicMock(), "node-1", "envsns", 2)
    finally:
        LEARNED_ALARMS.reset()
    assert writes == [("climate", "seen", 1 << 2), ("envsns", "alarms_ack", 1 << 2)]


def test_a_learned_set_with_no_ack_role_is_not_written(monkeypatch):
    from src.core.alarms.learned_alarms import LEARNED_ALARMS, LearnedAlarmView

    writes = _capture_writes(monkeypatch)
    LEARNED_ALARMS.record(
        "AABBCCDDEEFF",
        [LearnedAlarmView(set_name="climate", label="Climate", active="faults", rtn=None, ack=None, state=None)],
    )
    try:
        _send_firmware_ack(MagicMock(), MagicMock(), "node-1", "climate", 0)
    finally:
        LEARNED_ALARMS.reset()
    assert writes == []


def test_a_pack_derived_alarm_writes_no_ack_to_the_node(monkeypatch):
    """An alarm a pack names in gateway_derived_alarms is the gateway's own: no bit on the node to ack."""
    from src.core.alarms.catalog import AlarmCatalogEntry, register_alarm_catalogs, reset_alarm_catalogs
    from src.core.alarms.gateway_derived import register_gateway_derived_alarms, reset_gateway_derived_alarms

    writes = _capture_writes(monkeypatch)
    # A board whose firmware reports slots 0 to 7, as its alarm catalog says.
    register_alarm_catalogs([AlarmCatalogEntry(feature_set="probeset", count=8)])
    register_gateway_derived_alarms([("probeset", 40)])
    try:
        _send_firmware_ack(MagicMock(), MagicMock(), "node-1", "probeset", 40)
        assert writes == []

        # The set's other alarms are the firmware's and still take their ack.
        _send_firmware_ack(MagicMock(), MagicMock(), "node-1", "probeset", 3)
        assert writes == [("probeset", "alarms_ack", 1 << 3)]
    finally:
        reset_gateway_derived_alarms()
        reset_alarm_catalogs()
