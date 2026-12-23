# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A setting only an application carries goes only to a node that has reported it.

A property marked ``app_only`` in the data model is carried by an application
on the node and by no compiled image. A node whose firmware does not carry it
skips a write of it without a word, and the gateway would wait for an echo that
never comes. So every write door refuses it, by name, to a node that has not
reported it, in its live twin or in the sync table (which outlives a gateway
restart), and sends the rest of the batch. The data model says which
properties these are; the tests mark two of the reference application's
settings app_only to stand in for an application's.
"""

from __future__ import annotations

from typing import Any
from unittest.mock import MagicMock

import pytest

from src.core.devices.records import NodeConfig, PropertySyncEntry, PropertySyncSnapshot
from src.core.devices.use_cases.bulk_job_orchestrator import BulkJobOrchestrator
from src.core.devices.use_cases.commands.set_device_properties import set_device_properties, set_single_property
from src.core.shared.bulk_jobs import JobStatus, TaskStatus
from src.infrastructure.store.store import Store
from src.mesh import ConnectionStatus
from src.mesh.features_desc import get_registry

pytestmark = pytest.mark.unit

NOT_REPORTED = "Not sent: this node has not reported this setting; its firmware may not carry it"
APP_ONLY = (("envsns", "temp_high"), ("envsns", "hum_high"))


@pytest.fixture(autouse=True)
def _app_only(monkeypatch: pytest.MonkeyPatch) -> None:
    """Two demo settings stand in for settings only an application carries."""
    for feature_set, prop_name in APP_ONLY:
        prop = get_registry().features[feature_set].get_prop_by_name(prop_name)
        monkeypatch.setattr(prop, "app_only", True)


def _store(*node_ids: str, reported: dict[str, dict[str, Any]] | None = None) -> Store:
    """Nodes ``node_ids`` (device ids ``dev-<node>``); ``reported`` seeds the sync table of the first."""
    store = Store()
    store.register(NodeConfig, persistent=False)
    store.register(PropertySyncSnapshot, persistent=False)
    for node_id in node_ids or ("node-1",):
        store.put(NodeConfig, node_id, NodeConfig(node_id=node_id, device_id=f"dev-{node_id}", name=node_id))
    if reported:
        entries = {
            fs: {prop: PropertySyncEntry(reported=value, sync_status="synced") for prop, value in props.items()}
            for fs, props in reported.items()
        }
        first = (node_ids or ("node-1",))[0]
        store.put(PropertySyncSnapshot, first, PropertySyncSnapshot(node_id=first, entries=entries))
    return store


def _mesh(reported: dict[tuple[str, str], Any], *, status: ConnectionStatus | None = ConnectionStatus.ONLINE) -> Any:
    """A node whose live twin holds exactly ``reported``; ``status=None`` is a node with no registry entry."""
    mesh = MagicMock()
    if status is None:
        mesh.get_node.return_value = None
    else:
        mesh.get_node.return_value = MagicMock(status=status)
    mesh.node_learned_sets.return_value = {}
    mesh.node_learned_hints.return_value = {}
    mesh.get_reported_property.side_effect = lambda _device, fs, prop: reported.get((fs, prop))
    mesh.set_desired_property.return_value = {"desired": 1, "syncStatus": "pending"}
    return mesh


def _written(mesh: Any) -> dict[tuple[str, str], Any]:
    return {(c.args[1], c.args[2]): c.args[3] for c in mesh.set_desired_property.call_args_list}


def test_a_node_that_has_not_reported_one_is_refused_it_and_the_rest_goes() -> None:
    store = _store()
    mesh = _mesh({("envsns", "temp_low"): 0.0})

    result = set_device_properties(store, mesh, "node-1", {"envsns": {"temp_high": 30.0, "temp_low": -5.0}})

    assert result.status == "partial"
    assert result.failed_properties == {"envsns": [f"temp_high: {NOT_REPORTED}"]}
    assert result.invalid_properties == {}
    assert _written(mesh) == {("envsns", "temp_low"): -5.0}
    stored = store.get(NodeConfig, "node-1")
    assert stored is not None
    assert "temp_high" not in stored.nv_config.get("envsns", {})


def test_a_node_given_only_such_settings_gets_nothing() -> None:
    mesh = _mesh({})

    result = set_device_properties(_store(), mesh, "node-1", {"envsns": {"temp_high": 30.0, "hum_high": 80.0}})

    assert result.status == "failed"
    assert result.failed_properties == {"envsns": [f"temp_high: {NOT_REPORTED}", f"hum_high: {NOT_REPORTED}"]}
    mesh.set_desired_property.assert_not_called()


def test_a_node_that_reports_them_takes_them() -> None:
    mesh = _mesh({("envsns", "temp_high"): 40.0, ("envsns", "hum_high"): 85.0})

    result = set_device_properties(_store(), mesh, "node-1", {"envsns": {"temp_high": 30.0, "hum_high": 80.0}})

    assert result.status == "queued"
    assert _written(mesh) == {("envsns", "temp_high"): 30.0, ("envsns", "hum_high"): 80.0}


def test_a_report_the_sync_table_remembers_counts_while_the_node_is_dark() -> None:
    store = _store(reported={"envsns": {"temp_high": 40.0}})
    mesh = _mesh({}, status=ConnectionStatus.OFFLINE)

    result = set_device_properties(store, mesh, "node-1", {"envsns": {"temp_high": 30.0}})

    assert result.status == "queued"
    assert _written(mesh) == {("envsns", "temp_high"): 30.0}


def test_a_node_with_no_registry_entry_is_held_to_the_same_rule() -> None:
    store = _store(reported={"envsns": {"temp_high": 40.0}})
    mesh = _mesh({}, status=None)

    result = set_device_properties(store, mesh, "node-1", {"envsns": {"temp_high": 30.0, "hum_high": 80.0}})

    assert result.status == "partial"
    assert result.applied_properties == {"envsns": {"temp_high": 30.0}}
    assert result.failed_properties == {"envsns": [f"hum_high: {NOT_REPORTED}"]}


def test_the_single_property_door_refuses_one_not_reported() -> None:
    mesh = _mesh({})

    result = set_single_property(_store(), mesh, "node-1", "envsns", "temp_high", 30.0)

    assert result.status == "failed"
    assert result.failed_properties == {"_node": [f"envsns.temp_high: {NOT_REPORTED}"]}
    mesh.set_desired_property.assert_not_called()


def test_the_single_property_door_sends_one_reported() -> None:
    mesh = _mesh({("envsns", "temp_high"): 40.0})

    result = set_single_property(_store(), mesh, "node-1", "envsns", "temp_high", 30.0)

    assert result.status == "queued"
    assert _written(mesh) == {("envsns", "temp_high"): 30.0}


def test_the_single_property_door_refuses_a_rider_not_reported(monkeypatch: pytest.MonkeyPatch) -> None:
    """A write that carries an application's setting as its rider is refused, naming the rider."""
    from src.core.devices.rules.write_policies import WritePolicies, WritePolicy
    from src.core.devices.use_cases.commands import set_device_properties as door

    policies = WritePolicies()
    policies.install([("envsns", WritePolicy(riders={"temp_low": {"hum_high": 70.0}}))])
    monkeypatch.setattr(door, "WRITE_POLICIES", policies)
    mesh = _mesh({})
    result = set_single_property(_store(), mesh, "node-1", "envsns", "temp_low", -5.0)

    assert result.status == "failed"
    assert result.failed_properties == {"_node": [f"envsns.hum_high: {NOT_REPORTED}"]}
    mesh.set_desired_property.assert_not_called()


def test_other_settings_do_not_wait_for_a_report() -> None:
    mesh = _mesh({})

    result = set_device_properties(_store(), mesh, "node-1", {"envsns": {"temp_low": -5.0}})

    assert result.status == "queued"
    assert _written(mesh) == {("envsns", "temp_low"): -5.0}


async def test_a_fleet_job_fails_the_task_of_a_node_that_has_not_reported_it() -> None:
    store = _store("node-1", "node-2", reported={"envsns": {"temp_high": 40.0}})
    mesh = _mesh({})
    orchestrator = BulkJobOrchestrator(store, mesh)

    job = orchestrator.create_property_job(target_ids=["node-1", "node-2"], properties={"envsns": {"temp_high": 30.0}})
    await orchestrator._process_bulk_jobs()

    assert job.status == JobStatus.PARTIAL
    assert job.tasks["node-1"].status == TaskStatus.COMPLETED
    assert job.tasks["node-2"].status == TaskStatus.FAILED
    assert job.tasks["node-2"].error_message == f"temp_high: {NOT_REPORTED}"
    assert _written(mesh) == {("envsns", "temp_high"): 30.0}
    assert {c.args[0] for c in mesh.set_desired_property.call_args_list} == {"dev-node-1"}
