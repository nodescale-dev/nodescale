# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The main SoC's (main) commit phase across the reboot and a slow Wi-SUN rejoin.

The gateway commands the commit, the node applies it and leaves the mesh, and on
a large mesh it may be gone for a long time. Everything here is about what the
gateway may conclude while it cannot hear the node — and what it must conclude
once it can.
"""

from datetime import timedelta
from typing import Any
from unittest.mock import Mock

import pytest

from src.core.firmware.constants import COMMIT_REARM_DELAY_SEC, COMMIT_REJOIN_TIMEOUT_SEC, FwOtaState
from src.core.firmware.error_codes import CONNECTIVITY_CAUSED_CODES, FirmwareErrorCode
from src.core.firmware.firmware_state import MainPhase, ProcessorStatus
from src.core.firmware.use_cases.node_adapter import NodeSnapshot
from src.core.firmware.use_cases.rollout_state_sync import sync_device_state
from src.core.shared.clock import TestClock, epoch, now, reset_clock, set_clock
from src.mesh.features_desc import NODE_SET
from tests.unit.core.firmware.coordinator.conftest import _seed_firmware_registry


@pytest.fixture
def frozen_clock():
    clock = TestClock()
    set_clock(clock)
    yield clock
    reset_clock()


def _online(node_id: str = "wp1") -> NodeSnapshot:
    return NodeSnapshot(node_id=node_id, device_id=node_id, online=True)


def _offline(node_id: str = "wp1") -> NodeSnapshot:
    return NodeSnapshot(node_id=node_id, device_id=node_id, online=False)


ARMED_ON_OLD_VERSION = {
    "fwMainCur": 1.0,
    "fwMainSet": 1.5,
    "fwMainPct": 100,
    "fwMainSta": int(FwOtaState.ARMED),
    "fwMainArm": 1.5,
    "fwMainErr": 0,
}


async def _rollout_with_committing_main(
    coordinator: Any,
    mock_node_service: Any,
    *,
    node_data: dict[str, Any] | None = None,
) -> tuple[Any, Any, Any, Any]:
    """A single-device rollout whose main has just been sent its commit."""
    result = await coordinator.create_rollout(
        node_ids=["wp1"],
        firmware_targets={"main": "1.5"},
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    rollout = coordinator._active_rollouts[result["rollout_id"]]
    device = rollout.devices["wp1"]
    proc = device.processors["main"]
    proc.status = ProcessorStatus.IN_PROGRESS
    proc.target_acked = True
    proc.progress_percent = 100
    proc.main_phase = MainPhase.COMMITTING
    proc.commit_sent_at = now()
    proc.is_rebooting = True
    proc.reboot_grace_entered_at = now()

    registry = _seed_firmware_registry("wp1", node_data=node_data or dict(ARMED_ON_OLD_VERSION))
    coordinator._node_registry = registry
    mock_node_service.get_node_by_id = Mock(return_value=_online("wp1"))
    return rollout, device, proc, registry


@pytest.mark.asyncio
async def test_expected_down_node_does_not_flap_or_re_commit(
    coordinator: Any,
    mock_node_service: Any,
    mock_mesh_service: Any,
    mock_event_log: Any,
) -> None:
    """A node applying its image neither flaps nor is re-committed.

    A node applying its image is deliberately still reported ONLINE
    while its polls are skipped, so its accumulated properties are frozen
    at "armed on the old version". Forty ticks of that must produce no phase
    change, no audit events and no further commit writes.
    """
    rollout, _device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    registry.get("wp1").mark_expected_down(epoch() + 240, "ota_install", skip_from_epoch=epoch())

    events_before = len(mock_event_log.get_events(rollout.rollout_id))
    writes_before = len(mock_mesh_service.set_desired_property.call_args_list)

    for _ in range(40):
        await coordinator._process_rollouts()

    assert proc.main_phase == MainPhase.COMMITTING
    assert proc.is_rebooting is True
    assert proc.status == ProcessorStatus.IN_PROGRESS
    assert len(mock_event_log.get_events(rollout.rollout_id)) == events_before
    assert len(mock_mesh_service.set_desired_property.call_args_list) == writes_before


@pytest.mark.asyncio
async def test_report_predating_the_commit_does_not_end_the_wait(
    coordinator: Any,
    mock_node_service: Any,
) -> None:
    """Online with data older than the commit is not evidence the commit failed."""
    rollout, device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    node = registry.get("wp1")
    node.connectivity.last_seen = proc.commit_sent_at.timestamp() - 30

    await sync_device_state(rollout, device, mock_node_service, registry)

    assert proc.is_rebooting is True
    assert proc.main_phase == MainPhase.COMMITTING


@pytest.mark.asyncio
async def test_fresh_armed_report_re_arms_once_then_holds(
    coordinator: Any,
    mock_node_service: Any,
    frozen_clock: TestClock,
) -> None:
    """A node genuinely back on the old version needs another commit — but the
    re-arm is rate-limited, so a firmware-side refusal cannot become a write loop.
    """
    rollout, device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    node = registry.get("wp1")

    # Still inside the re-arm delay: hold COMMITTING even though the node is
    # back and reporting ARMED.
    frozen_clock.advance(COMMIT_REARM_DELAY_SEC - 5)
    node.connectivity.last_seen = epoch()
    await sync_device_state(rollout, device, mock_node_service, registry)
    assert proc.main_phase == MainPhase.COMMITTING
    assert proc.is_rebooting is False  # the node HAS reported, so the wait is over

    # Past the delay: re-arm so the commit phase fires again.
    frozen_clock.advance(10)
    node.connectivity.last_seen = epoch()
    await sync_device_state(rollout, device, mock_node_service, registry)
    assert proc.main_phase == MainPhase.ARMED
    assert proc.commit_sent_at is None


@pytest.mark.asyncio
async def test_a_core_delta_commit_that_falls_back_downloads_and_commits_again(
    coordinator: Any,
    mock_node_service: Any,
    frozen_clock: TestClock,
) -> None:
    """A core rebuilt from its delta that fails its checks installs nothing: the
    node reports DOWNLOADING, fetches the GBL, and arms it. The rollout follows
    it back to DOWNLOADING without failing it, and arms it again for another
    commit.
    """
    rollout, device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    node = registry.get("wp1")

    frozen_clock.advance(30)
    node.merge_feature_data(NODE_SET, {"fwMainSta": int(FwOtaState.DOWNLOADING), "fwMainPct": 5, "fwMainArm": 0.0})
    node.connectivity.last_seen = epoch()
    await sync_device_state(rollout, device, mock_node_service, registry)
    assert proc.main_phase == MainPhase.DOWNLOADING
    assert proc.status == ProcessorStatus.IN_PROGRESS
    assert proc.is_rebooting is False

    frozen_clock.advance(600)
    node.merge_feature_data(NODE_SET, dict(ARMED_ON_OLD_VERSION))
    node.connectivity.last_seen = epoch()
    await sync_device_state(rollout, device, mock_node_service, registry)
    assert proc.main_phase == MainPhase.ARMED
    assert proc.status == ProcessorStatus.IN_PROGRESS


@pytest.mark.asyncio
async def test_idle_while_holding_target_image_is_armed(
    coordinator: Any,
    mock_node_service: Any,
) -> None:
    """fwMainArm outranks an IDLE state report.

    The firmware refuses to re-download while it holds the target image, so
    reading IDLE as "nothing in flight" would strand the node: the download it
    would be re-triggered into never happens, and nothing releases the hold.
    """
    held_but_idle = dict(ARMED_ON_OLD_VERSION, fwMainSta=int(FwOtaState.IDLE))
    rollout, device, proc, registry = await _rollout_with_committing_main(
        coordinator, mock_node_service, node_data=held_but_idle
    )
    proc.main_phase = MainPhase.DOWNLOADING
    proc.is_rebooting = False
    proc.commit_sent_at = None

    await sync_device_state(rollout, device, mock_node_service, registry)

    assert proc.main_phase == MainPhase.ARMED


@pytest.mark.asyncio
async def test_slow_rejoin_stays_in_progress_inside_the_window(
    coordinator: Any,
    mock_node_service: Any,
    frozen_clock: TestClock,
) -> None:
    """25 minutes of silence after a commit is a slow rejoin, not a failure."""
    rollout, _device, proc, _registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    mock_node_service.get_node_by_id = Mock(return_value=_offline("wp1"))

    frozen_clock.advance(COMMIT_REJOIN_TIMEOUT_SEC - 300)
    await coordinator._process_rollouts()

    assert proc.status == ProcessorStatus.IN_PROGRESS
    assert proc.is_rebooting is True
    assert rollout.devices_awaiting_rejoin == 1


@pytest.mark.asyncio
async def test_window_expiry_is_connectivity_caused_and_withholds_retries(
    coordinator: Any,
    mock_node_service: Any,
    frozen_clock: TestClock,
) -> None:
    """Expiry stops the active wait without burning a retry or re-triggering."""
    _rollout, device, proc, _registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    mock_node_service.get_node_by_id = Mock(return_value=_offline("wp1"))

    frozen_clock.advance(COMMIT_REJOIN_TIMEOUT_SEC + 5)
    await coordinator._process_rollouts()

    assert proc.status == ProcessorStatus.TIMED_OUT
    assert proc.error_code == FirmwareErrorCode.COMMIT_REJOIN_TIMEOUT.value
    assert proc.error_code in CONNECTIVITY_CAUSED_CODES
    assert proc.failure_type == "retryable"
    assert proc.next_retry_at is None  # recovery is the rejoin, not a timer
    assert proc.retry_count == 0
    # Still not terminal for the rollout: a retryable failure with budget left
    # keeps the device in progress, so the rollout stays open for the rejoin.
    assert device.overall_status == ProcessorStatus.IN_PROGRESS


@pytest.mark.asyncio
async def test_rejoin_after_expiry_completes_without_re_triggering(
    coordinator: Any,
    mock_node_service: Any,
    mock_mesh_service: Any,
    frozen_clock: TestClock,
) -> None:
    """The node that took too long still finishes: it comes back already updated,
    the recovery observer re-queues it, and the next tick completes it instead of
    writing fwMainSet again."""
    _rollout, _device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    mock_node_service.get_node_by_id = Mock(return_value=_offline("wp1"))
    frozen_clock.advance(COMMIT_REJOIN_TIMEOUT_SEC + 5)
    await coordinator._process_rollouts()
    assert proc.status == ProcessorStatus.TIMED_OUT

    # The node rejoins, much later, already running the target image.
    frozen_clock.advance(3600)
    node = registry.get("wp1")
    node.merge_feature_data(
        NODE_SET,
        {"fwMainCur": 1.5, "fwMainSet": 1.5, "fwMainPct": 0, "fwMainSta": int(FwOtaState.IDLE), "fwMainArm": 0.0},
    )
    node.connectivity.last_seen = epoch()
    node.clear_expected_down()
    mock_node_service.get_node_by_id = Mock(return_value=_online("wp1"))

    writes_before = len(mock_mesh_service.set_desired_property.call_args_list)
    coordinator.on_node_recovered("wp1")
    await coordinator._process_rollouts()

    assert proc.status == ProcessorStatus.COMPLETED
    assert proc.is_rebooting is False
    assert proc.commit_sent_at is None
    assert len(mock_mesh_service.set_desired_property.call_args_list) == writes_before


@pytest.mark.asyncio
async def test_commit_is_not_re_sent_while_rebooting(
    coordinator: Any,
    mock_node_service: Any,
    mock_mesh_service: Any,
) -> None:
    """commit_processor refuses a device already applying a commit we sent."""
    from src.core.firmware.use_cases.rollout_orchestration import commit_processor

    rollout, device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    proc.main_phase = MainPhase.ARMED  # phase says armed, but a commit is in flight

    writes_before = len(mock_mesh_service.set_desired_property.call_args_list)
    await commit_processor(
        rollout,
        device,
        proc,
        mock_node_service,
        coordinator._store,
        mock_mesh_service,
        node_registry=registry,
    )

    assert len(mock_mesh_service.set_desired_property.call_args_list) == writes_before


@pytest.mark.asyncio
async def test_commit_deferred_while_node_is_expected_down(
    coordinator: Any,
    mock_node_service: Any,
    mock_mesh_service: Any,
) -> None:
    """A node reported ONLINE but not actually polled gets no commit write."""
    from src.core.firmware.use_cases.rollout_orchestration import commit_processor

    rollout, device, proc, registry = await _rollout_with_committing_main(coordinator, mock_node_service)
    proc.main_phase = MainPhase.ARMED
    proc.is_rebooting = False
    registry.get("wp1").mark_expected_down(epoch() + 240, "ota_install", skip_from_epoch=epoch())

    writes_before = len(mock_mesh_service.set_desired_property.call_args_list)
    await commit_processor(
        rollout,
        device,
        proc,
        mock_node_service,
        coordinator._store,
        mock_mesh_service,
        node_registry=registry,
    )

    assert len(mock_mesh_service.set_desired_property.call_args_list) == writes_before


@pytest.mark.asyncio
async def test_coproc_reboot_grace_unchanged(
    coordinator: Any,
    mock_node_service: Any,
    frozen_clock: TestClock,
) -> None:
    """The coproc keeps its own (shorter) grace: its reboot is observed directly,
    and it has no commit to anchor a window on."""
    from src.core.firmware.use_cases.rollout_constants import REBOOT_GRACE_SEC
    from src.core.firmware.use_cases.rollout_orchestration import _check_processor_timeouts

    result = await coordinator.create_rollout(
        node_ids=["wp1"],
        firmware_targets={"coproc": "3.0"},
        stage_percentages=[100],
        auto_advance_stages=False,
        auto_pause_threshold=None,
        created_by="admin",
    )
    rollout = coordinator._active_rollouts[result["rollout_id"]]
    device = rollout.devices["wp1"]
    proc = device.processors["coproc"]
    proc.status = ProcessorStatus.IN_PROGRESS
    proc.is_rebooting = True
    proc.reboot_grace_entered_at = now()

    frozen_clock.advance(REBOOT_GRACE_SEC + 1)
    _check_processor_timeouts(rollout, device, auto_retry_enabled=True, auto_retry_delay_sec=300)

    assert proc.status == ProcessorStatus.TIMED_OUT
    assert proc.error_code == FirmwareErrorCode.TIMEOUT_STALL.value
    assert proc.next_retry_at == proc.completed_at + timedelta(seconds=300)
