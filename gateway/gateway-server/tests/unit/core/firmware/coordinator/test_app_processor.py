# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The rollout's ``app`` processor: an application bundle on a node.

The node is told the goal (``app.set``) and reports the rest (``cur``, ``sta``,
``err``). These tests drive the coordinator through one tick at a time with the
node's ``app`` set written straight into the registry, the way poll ingest
would leave it.
"""

from __future__ import annotations

from datetime import timedelta
from typing import TYPE_CHECKING, Any

import pytest

from src.core.firmware.constants import AppError, AppState
from src.core.firmware.error_codes import FirmwareErrorCode
from src.core.firmware.firmware_state import ProcessorStatus
from src.core.firmware.use_cases.firmware_provider import InMemoryFirmwareProvider
from src.core.firmware.use_cases.rollout_constants import APP_CLEAR_RESEND_SEC
from src.core.firmware.use_cases.rollout_orchestration import count_devices_downloading
from src.core.firmware.use_cases.rollout_state_builder import create_device_state
from src.mesh.features_desc import NODE_SET

if TYPE_CHECKING:
    from src.core.devices.node_domain import NodeRegistry

TARGET = "envsensor@0.3.0"
OLD = "envsensor@0.2.0"


def _node(registry: NodeRegistry, node_id: str) -> Any:
    node = registry.get(node_id)
    assert node is not None
    return node


def _app(registry: NodeRegistry, node_id: str, **props: Any) -> None:
    _node(registry, node_id).merge_feature_data("app", props)


def _app_writes(mock_mesh_service: Any) -> list[tuple[str, Any]]:
    """(device_id, value) of every app.set write, in order."""
    return [
        (c[0][0], c[0][3])
        for c in mock_mesh_service.set_desired_property.call_args_list
        if c[0][1] == "app" and c[0][2] == "set"
    ]


async def _rollout(coordinator: Any, targets: dict[str, str], node_ids: list[str] | None = None) -> Any:
    result = await coordinator.create_rollout(
        node_ids=node_ids or ["wp1"],
        firmware_targets=targets,
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    assert result["status"] == "success", result
    return coordinator._active_rollouts[result["rollout_id"]]


@pytest.fixture
def wp2(firmware_node_registry: NodeRegistry) -> NodeRegistry:
    """wp1 is a node running OLD and idle."""
    _app(firmware_node_registry, "wp1", cur=OLD, set=OLD, sta=int(AppState.ACTIVE), err=0, hash="")
    return firmware_node_registry


# --------------------------------------------------------------------------- create


@pytest.mark.asyncio
async def test_app_target_creates_an_app_processor(coordinator: Any, wp2: NodeRegistry) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    assert proc.status is ProcessorStatus.PENDING
    assert proc.target_version == TARGET
    assert proc.from_version == OLD


@pytest.mark.asyncio
async def test_untargeted_app_is_left_out(coordinator: Any) -> None:
    rollout = await _rollout(coordinator, {"main": "1.5"})
    assert "app" not in rollout.devices["wp1"].processors


@pytest.mark.asyncio
async def test_create_refuses_a_target_that_is_not_app_at_version(coordinator: Any, wp2: NodeRegistry) -> None:
    result = await coordinator.create_rollout(
        node_ids=["wp1"],
        firmware_targets={"app": "envsensor-0.3.0"},
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    assert result["status"] == "error"
    assert "<app>@<version>" in result["message"]


@pytest.mark.asyncio
async def test_create_refuses_a_bundle_not_in_the_library(coordinator: Any, wp2: NodeRegistry) -> None:
    library = InMemoryFirmwareProvider()
    library.add_version("app", "envsensor@0.2.0")
    coordinator._firmware_provider = library
    result = await coordinator.create_rollout(
        node_ids=["wp1"],
        firmware_targets={"app": TARGET},
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    assert result["status"] == "error"
    assert "not in the firmware library" in result["message"]

    library.add_version("app", TARGET)
    await _rollout(coordinator, {"app": TARGET})


@pytest.mark.asyncio
async def test_create_refuses_when_no_selected_device_runs_the_app_set(coordinator: Any) -> None:
    result = await coordinator.create_rollout(
        node_ids=["wp1", "wp2"],
        firmware_targets={"app": TARGET},
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    assert result["status"] == "error"
    assert "none reports the app feature set" in result["message"]


@pytest.mark.asyncio
async def test_create_accepts_a_mixed_selection(coordinator: Any, wp2: NodeRegistry) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET}, ["wp1", "wp2"])
    assert set(rollout.devices) == {"wp1", "wp2"}


# --------------------------------------------------------------------------- trigger, ack, complete


@pytest.mark.asyncio
async def test_lifecycle_trigger_ack_complete(coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]

    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]
    assert proc.status is ProcessorStatus.IN_PROGRESS
    assert proc.target_acked is False

    # The node takes the goal.
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.DOWNLOADING))
    await coordinator._process_rollouts()
    assert proc.target_acked is True
    assert proc.progress_percent == 20
    assert proc.last_progress_at is not None

    _app(wp2, "wp1", sta=int(AppState.TRIAL))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.IN_PROGRESS
    assert proc.progress_percent == 80

    # Passed the trial.
    _app(wp2, "wp1", cur=TARGET, sta=int(AppState.ACTIVE))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.COMPLETED
    assert proc.progress_percent == 100
    assert proc.current_version == TARGET
    # One write: the goal.
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]


@pytest.mark.asyncio
async def test_a_device_already_running_the_target_completes_without_a_write(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    _app(wp2, "wp1", cur=TARGET, set=TARGET, sta=int(AppState.ACTIVE))
    rollout = await _rollout(coordinator, {"app": TARGET})
    await coordinator._process_rollouts()
    assert rollout.devices["wp1"].processors["app"].status is ProcessorStatus.COMPLETED
    assert _app_writes(mock_mesh_service) == []


@pytest.mark.asyncio
async def test_app_waits_for_the_core_it_runs_on(coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any) -> None:
    rollout = await _rollout(coordinator, {"main": "1.5", "app": TARGET})
    device = rollout.devices["wp1"]
    await coordinator._process_rollouts()
    assert device.processors["main"].status is ProcessorStatus.IN_PROGRESS
    assert device.processors["app"].status is ProcessorStatus.PENDING
    assert _app_writes(mock_mesh_service) == []

    # The core update lands; the formatted file system leaves the node
    # reinstalling its old goal by itself, with cur empty.
    _node(wp2, "wp1").merge_feature_data(NODE_SET, {"fwMainCur": 1.5})
    _app(wp2, "wp1", cur="", set=OLD, sta=int(AppState.DOWNLOADING))
    await coordinator._process_rollouts()
    assert device.processors["main"].status is ProcessorStatus.COMPLETED
    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]
    app = device.processors["app"]
    assert app.status is ProcessorStatus.IN_PROGRESS

    # Reports about the old goal neither ack nor fail ours — not even a FAILED.
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(AppError.NET))
    await coordinator._process_rollouts()
    assert app.status is ProcessorStatus.IN_PROGRESS
    assert app.target_acked is False

    _app(wp2, "wp1", set=TARGET, sta=int(AppState.INSTALLING), err=0)
    await coordinator._process_rollouts()
    assert app.target_acked is True
    _app(wp2, "wp1", cur=TARGET, sta=int(AppState.ACTIVE))
    await coordinator._process_rollouts()
    assert app.status is ProcessorStatus.COMPLETED


# --------------------------------------------------------------------------- failure and retry


@pytest.mark.asyncio
async def test_a_bundle_the_node_rejects_fails_without_retry(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.VERIFYING))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(AppError.INCOMPATIBLE))
    await coordinator._process_rollouts()

    assert proc.status is ProcessorStatus.FAILED
    assert proc.error_code == FirmwareErrorCode.BUNDLE_REJECTED.value
    assert "incompatible" in (proc.error_message or "")
    assert proc.failure_type == "non_retryable"
    # Terminal: the rollout finalizes rather than retrying.
    assert rollout.rollout_id not in coordinator._active_rollouts
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]


@pytest.mark.asyncio
async def test_a_failed_trial_names_the_reason(coordinator: Any, wp2: NodeRegistry) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.TRIAL))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(AppError.TRIAL_CRASH))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.FAILED
    assert proc.error_code == FirmwareErrorCode.APP_TRIAL_FAILED.value
    assert "trial_crash" in (proc.error_message or "")


@pytest.mark.asyncio
@pytest.mark.parametrize("err", [AppError.UNSIGNED, AppError.BAD_SIGNATURE, AppError.NO_SITE_KEY])
async def test_a_refused_signature_is_named_and_not_retried(coordinator: Any, wp2: NodeRegistry, err: AppError) -> None:
    """A secure node's refusal of a bundle's signature fails the target as signature_refused, for good:
    the same bundle is refused again until it is signed by the node's site key."""
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.DOWNLOADING))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(err))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.FAILED
    assert proc.error_code == FirmwareErrorCode.SIGNATURE_REFUSED.value
    assert proc.failure_type == "non_retryable"
    assert err.name.lower() in (proc.error_message or "")


@pytest.mark.asyncio
async def test_a_bundle_that_crash_loops_into_the_safe_hold_fails(coordinator: Any, wp2: NodeRegistry) -> None:
    """The bundle installs and then fails 5 times in a row: the node runs its
    safe hold in its place with app.cur still naming the bundle. The goal is
    installed, but nothing runs it, so the update has failed, not completed."""
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.INSTALLING))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", cur=TARGET, sta=int(AppState.HOLD), err=int(AppError.CRASH_LOOP), holdTry=0)
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.FAILED
    assert proc.error_code == FirmwareErrorCode.APP_CRASH_LOOP.value
    assert "crash_loop" in (proc.error_message or "")
    assert "safe hold" in (proc.error_message or "")
    assert proc.failure_type == "non_retryable"


@pytest.mark.asyncio
async def test_retry_clears_the_failed_goal_then_sets_it_again(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    """A node does not retry a failed goal until app.set changes: "" first, then the goal."""
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.DOWNLOADING))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(AppError.NET))
    await coordinator._process_rollouts()

    assert proc.status is ProcessorStatus.FAILED
    assert proc.failure_type == "retryable"
    assert proc.error_code == FirmwareErrorCode.TIMEOUT_STALL.value

    # Past the auto-retry delay, the retry pass resets it and the trigger runs.
    assert proc.completed_at is not None
    proc.completed_at -= timedelta(hours=1)
    mock_mesh_service.set_desired_property.reset_mock()
    await coordinator._process_rollouts()
    assert proc.retry_count == 1

    # The re-trigger clears the goal rather than re-writing it.
    assert _app_writes(mock_mesh_service) == [("wp1", "")]
    assert proc.status is ProcessorStatus.PENDING
    assert proc.app_goal_cleared_at is not None

    # Until the node echoes the empty goal, nothing more is written.
    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", "")]

    _app(wp2, "wp1", set="", sta=int(AppState.FAILED))
    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", ""), ("wp1", TARGET)]
    assert proc.status is ProcessorStatus.IN_PROGRESS
    assert proc.app_goal_cleared_at is None

    # The stale FAILED beside set "" says nothing; a fresh attempt is judged anew.
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.DOWNLOADING), err=0)
    await coordinator._process_rollouts()
    assert proc.target_acked is True
    _app(wp2, "wp1", cur=TARGET, sta=int(AppState.ACTIVE))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.COMPLETED


@pytest.mark.asyncio
async def test_an_unechoed_clear_is_sent_again(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any, monkeypatch: Any
) -> None:
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.FAILED), err=int(AppError.NET))
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", "")]

    assert proc.app_goal_cleared_at is not None
    proc.app_goal_cleared_at -= timedelta(seconds=APP_CLEAR_RESEND_SEC + 1)
    await coordinator._process_rollouts()
    assert _app_writes(mock_mesh_service) == [("wp1", ""), ("wp1", "")]


@pytest.mark.asyncio
async def test_operator_retry_goes_through_the_clear(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET}, ["wp1", "wp2"])
    _app(wp2, "wp2", cur="", set="", sta=int(AppState.IDLE))  # keep the rollout open
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.INSTALLING))
    await coordinator._process_rollouts()
    _app(wp2, "wp1", sta=int(AppState.FAILED), err=int(AppError.BAD_BUNDLE))
    await coordinator._process_rollouts()
    assert proc.status is ProcessorStatus.FAILED
    assert proc.failure_type == "non_retryable"

    await coordinator.retry_failed_devices(rollout.rollout_id)
    assert proc.status is ProcessorStatus.PENDING
    await coordinator._process_rollouts()
    assert ("wp1", "") in _app_writes(mock_mesh_service)


# --------------------------------------------------------------------------- eligibility


@pytest.mark.asyncio
async def test_a_wp1_device_fails_with_a_clear_reason(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET}, ["wp1", "wp2"])
    await coordinator._process_rollouts()
    proc = rollout.devices["wp2"].processors["app"]
    assert proc.status is ProcessorStatus.FAILED
    assert proc.error_code == FirmwareErrorCode.APP_UNSUPPORTED.value
    assert proc.failure_type == "non_retryable"
    assert "no app feature set" in (proc.error_message or "")
    assert all(device != "wp2" for device, _ in _app_writes(mock_mesh_service))


# --------------------------------------------------------------------------- restart rebuild


def test_rebuild_reads_the_node(mock_node_service: Any, firmware_node_registry: NodeRegistry) -> None:
    def build(**app: Any) -> ProcessorStatus:
        _app(firmware_node_registry, "wp1", **app)
        device = create_device_state(
            node_id="wp1",
            firmware_targets={"app": TARGET},
            stage_number=0,
            node_adapter=mock_node_service,
            node_registry=firmware_node_registry,
            reconstruct_phase=True,
        )
        return device.processors["app"].status

    assert build(cur=TARGET, set=TARGET, sta=int(AppState.ACTIVE)) is ProcessorStatus.COMPLETED
    assert build(cur=OLD, set=TARGET, sta=int(AppState.TRIAL)) is ProcessorStatus.IN_PROGRESS
    # Installed, then held: not done; the next report judges it.
    assert build(cur=TARGET, set=TARGET, sta=int(AppState.HOLD), err=int(AppError.CRASH_LOOP)) is (
        ProcessorStatus.IN_PROGRESS
    )
    # A failed goal rebuilds PENDING: the trigger clears it and tries again.
    assert build(cur=OLD, set=TARGET, sta=int(AppState.FAILED)) is ProcessorStatus.PENDING
    # Working on some other goal is not working on ours.
    assert build(cur="", set=OLD, sta=int(AppState.DOWNLOADING)) is ProcessorStatus.PENDING


@pytest.mark.asyncio
async def test_reconcile_after_restart_completes_from_the_report(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET}, ["wp1", "wp2"])
    _app(wp2, "wp2", cur="", set="", sta=int(AppState.IDLE))
    for device in rollout.devices.values():
        device.report_reconciled = False
    _app(wp2, "wp1", cur=TARGET, set=TARGET, sta=int(AppState.ACTIVE))
    await coordinator._process_rollouts()
    assert rollout.devices["wp1"].processors["app"].status is ProcessorStatus.COMPLETED
    assert ("wp1", TARGET) not in _app_writes(mock_mesh_service)


# --------------------------------------------------------------------------- concurrency


@pytest.mark.asyncio
async def test_an_application_on_trial_frees_its_download_slot(coordinator: Any, wp2: NodeRegistry) -> None:
    rollout = await _rollout(coordinator, {"app": TARGET})
    await coordinator._process_rollouts()
    assert count_devices_downloading(rollout) == 1
    _app(wp2, "wp1", set=TARGET, sta=int(AppState.TRIAL))
    await coordinator._process_rollouts()
    assert count_devices_downloading(rollout) == 0


# --------------------------------------------------------------------------- delta


class _Library(InMemoryFirmwareProvider):
    """A library that records each delta asked of it, and what had been written to the node then."""

    def __init__(self, mesh: Any, answer: str | None = "delta.fpd", error: Exception | None = None) -> None:
        super().__init__()
        self.add_version("app", TARGET)
        self.mesh = mesh
        self.answer = answer
        self.error = error
        self.asked: list[tuple[str, str, list[tuple[str, Any]]]] = []

    def prepare_delta(self, target: str, base: str) -> str | None:
        self.asked.append((target, base, _app_writes(self.mesh)))
        if self.error is not None:
            raise self.error
        return self.answer


@pytest.mark.asyncio
async def test_the_delta_from_the_nodes_bundle_is_made_before_the_goal(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    library = _Library(mock_mesh_service)
    coordinator._firmware_provider = library
    _app(wp2, "wp1", hash="0123456789abcdef")
    await _rollout(coordinator, {"app": TARGET})
    await coordinator._process_rollouts()
    # Asked for before the goal was written, so the node finds it at once.
    assert library.asked == [(TARGET, "0123456789abcdef", [])]
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]


class _CancellingLibrary(_Library):
    """A library whose delta takes long enough for the operator to cancel the rollout."""

    def __init__(self, mesh: Any, coordinator: Any) -> None:
        super().__init__(mesh)
        self.coordinator = coordinator

    def prepare_delta(self, target: str, base: str) -> str | None:
        for rollout_id in list(self.coordinator._active_rollouts):
            assert self.coordinator.cancel_rollout_sync(rollout_id)
        return super().prepare_delta(target, base)


@pytest.mark.asyncio
async def test_a_cancel_while_the_delta_is_made_writes_no_goal(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    library = _CancellingLibrary(mock_mesh_service, coordinator)
    coordinator._firmware_provider = library
    _app(wp2, "wp1", hash="0123456789abcdef")
    rollout = await _rollout(coordinator, {"app": TARGET})
    proc = rollout.devices["wp1"].processors["app"]
    await coordinator._process_rollouts()
    assert len(library.asked) == 1
    assert _app_writes(mock_mesh_service) == []
    assert proc.status is not ProcessorStatus.IN_PROGRESS


class _CancellingCoreLibrary(InMemoryFirmwareProvider):
    """A library whose core delta takes long enough for the operator to cancel the rollout."""

    def __init__(self, coordinator: Any) -> None:
        super().__init__()
        self.add_version("main", "1.5")
        self.coordinator = coordinator
        self.asked: list[tuple[str, str, str]] = []

    def prepare_core_delta(self, target: str, goal: str, current: str) -> str | None:
        self.asked.append((target, goal, current))
        for rollout_id in list(self.coordinator._active_rollouts):
            assert self.coordinator.cancel_rollout_sync(rollout_id)
        return "main-v1.5.v1.4.gbd"


def _main_writes(mock_mesh_service: Any) -> list[tuple[str, Any]]:
    """(device_id, value) of every fwMainSet write, in order."""
    return [
        (c[0][0], c[0][3])
        for c in mock_mesh_service.set_desired_property.call_args_list
        if c[0][1] == NODE_SET and c[0][2] == "fwMainSet"
    ]


@pytest.mark.asyncio
async def test_a_cancel_while_the_core_delta_is_made_writes_no_goal(
    coordinator: Any, wp2: NodeRegistry, mock_mesh_service: Any
) -> None:
    library = _CancellingCoreLibrary(coordinator)
    coordinator._firmware_provider = library
    _node(wp2, "wp1").merge_feature_data(NODE_SET, {"fwMainCur": 1.4})
    rollout = await _rollout(coordinator, {"main": "1.5"})
    proc = rollout.devices["wp1"].processors["main"]
    await coordinator._process_rollouts()
    assert [a[:2] for a in library.asked] == [("main", "1.5")]
    assert _main_writes(mock_mesh_service) == []
    assert proc.status is not ProcessorStatus.IN_PROGRESS


@pytest.mark.parametrize(
    ("node_hash", "answer", "error"),
    [("", "delta.fpd", None), ("0123456789abcdef", None, None), ("0123456789abcdef", None, OSError("disk full")),
     ("0123456789abcdef", None, ValueError("unexpected"))],
)
@pytest.mark.asyncio
async def test_no_delta_still_sets_the_goal(
    coordinator: Any,
    wp2: NodeRegistry,
    mock_mesh_service: Any,
    node_hash: str,
    answer: str | None,
    error: Exception | None,
) -> None:
    library = _Library(mock_mesh_service, answer=answer, error=error)
    coordinator._firmware_provider = library
    _app(wp2, "wp1", hash=node_hash)
    await _rollout(coordinator, {"app": TARGET})
    await coordinator._process_rollouts()
    # No bundle running (no hash): nothing to make it from. None made, or one
    # that failed: the node fetches the bundle in transit or whole by itself.
    assert len(library.asked) == (1 if node_hash else 0)
    assert _app_writes(mock_mesh_service) == [("wp1", TARGET)]
