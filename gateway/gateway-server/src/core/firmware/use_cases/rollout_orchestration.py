# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Orchestration logic for rollout processing."""

import asyncio
import logging
from collections.abc import Callable
from datetime import timedelta
from typing import Any

from src.core.firmware.constants import COMMIT_REJOIN_TIMEOUT_SEC, AppState
from src.core.firmware.error_codes import CONNECTIVITY_CAUSED_CODES, FirmwareErrorCode
from src.core.firmware.firmware_state import (
    DeviceRolloutState,
    MainPhase,
    ProcessorState,
    ProcessorStatus,
    RolloutState,
    RolloutStatus,
    StageState,
)
from src.core.firmware.rules import version_matches
from src.core.firmware.rules.firmware_properties import get_firmware_properties
from src.core.firmware.rules.image_targets import IMAGE_TARGETS, processor_sequence
from src.core.firmware.rules.mesh_depth import (
    compute_node_depths,
    extract_ip_from_uri,
)
from src.core.firmware.use_cases.device_readability import (
    HOLD_REASONS,
    DeviceReading,
    read_device_node_data,
)
from src.core.firmware.use_cases.node_adapter import NodeSnapshot
from src.core.firmware.use_cases.rollout_app import (
    app_goal_write,
    app_reports_target,
    clear_is_due,
    is_app,
    mark_app_unsupported,
    needs_goal_cleared,
    read_app_data,
    rebuild_app_status,
)
from src.core.firmware.use_cases.rollout_constants import (
    REBOOT_GRACE_SEC,
    REBOOT_HIGH_PROGRESS_THRESHOLD,
)
from src.core.firmware.use_cases.rollout_self_recovery import is_awaiting_previous
from src.core.firmware.use_cases.rollout_state_builder import rebuild_processor_state
from src.core.firmware.use_cases.rollout_state_sync import sync_device_state
from src.core.shared.clock import now
from src.mesh.features_desc import NODE_SET

log = logging.getLogger(__name__)


def _set_next_retry_at(
    proc: ProcessorState,
    rollout: RolloutState,
    auto_retry_enabled: bool,  # noqa: FBT001
    auto_retry_delay_sec: int,
) -> None:
    """Set proc.next_retry_at iff an auto-retry is actually coming.

    A retry is coming only when auto-retry is globally enabled, the failure is
    retryable, and the budget is not yet exhausted. Otherwise leave it None so
    the FE renders no countdown.
    """
    if auto_retry_enabled and proc.failure_type == "retryable" and proc.retry_count < rollout.max_retries:
        proc.next_retry_at = now() + timedelta(seconds=auto_retry_delay_sec)
    else:
        proc.next_retry_at = None


def _maybe_enter_reboot_grace(
    rollout: RolloutState,
    device: DeviceRolloutState,
    snapshot: "NodeSnapshot | None",
    *,
    event_log: Any = None,
) -> None:
    """Flag an IN_PROGRESS processor as rebooting when its device drops offline.

    A device that goes offline while acked or at high progress is rebooting
    into the new firmware; the is_rebooting flag suppresses the stall timeout
    for the grace window (status stays IN_PROGRESS). No-op when the device is
    online or no snapshot is available.
    """
    if snapshot is None or snapshot.online:
        return
    for proc in device.processors.values():
        # The main SoC only reboots during the commit phase. A self-applied
        # target that is merely DOWNLOADING or ARMED and flaps offline is NOT
        # rebooting — entering grace would wrongly suppress its stall timeout. A
        # fed target reboots eagerly, so it keeps the ack/high-progress condition.
        if IMAGE_TARGETS.applies_self(proc.processor) and proc.main_phase != MainPhase.COMMITTING:
            continue
        # An application install restarts the VM, not the node.
        if is_app(proc.processor):
            continue
        if (
            proc.status == ProcessorStatus.IN_PROGRESS
            and not proc.is_rebooting
            and (proc.target_acked or proc.progress_percent >= REBOOT_HIGH_PROGRESS_THRESHOLD)
        ):
            proc.is_rebooting = True
            proc.reboot_grace_entered_at = now()
            if event_log:
                event_log.record(
                    job_id=rollout.rollout_id,
                    event_type="device_rebooting",
                    details={
                        "device_id": device.node_id,
                        "processor": proc.processor,
                        "progress_percent": proc.progress_percent,
                    },
                )


def _holds_by_design(proc_state: ProcessorState) -> bool:
    """True for a processor whose hold is never a stall.

    An armed self-applied target awaits the commit barrier, whose own timeout releases it; a
    node fetching its previous core back awaits the gateway's image.
    """
    return proc_state.main_phase == MainPhase.ARMED or is_awaiting_previous(proc_state)


def _check_processor_timeouts(
    rollout: RolloutState,
    device: DeviceRolloutState,
    event_log: Any = None,
    *,
    auto_retry_enabled: bool = True,
    auto_retry_delay_sec: int = 0,
    commit_rejoin_timeout_sec: int = COMMIT_REJOIN_TIMEOUT_SEC,
) -> None:
    """Check for timed-out processors and mark them TIMED_OUT.

    Reboot grace: an IN_PROGRESS processor flagged is_rebooting has its stall
    timeout suppressed while it applies the image and rejoins the mesh. The
    window differs by how the target applies, because the two reboots are observed
    differently:

    * self-applied — anchored at the commit write and bounded by
      ``commit_rejoin_timeout_sec`` (generous: on a large mesh the Wi-SUN rejoin
      is the longest step of the rollout). Expiry is NOT a verdict on the update.
      It is recorded as a connectivity-caused failure, which withholds retries
      while the node is away and hands recovery to the OFFLINE→ONLINE observer,
      so a node that takes far longer than the window still completes when it
      finally rejoins.
    * fed — anchored at the offline transition and bounded by REBOOT_GRACE_SEC:
      it applies eagerly and its absence is observed directly.
    """
    from src.core.firmware.rules.firmware_rules import is_processor_timed_out

    for proc_state in device.processors.values():
        if proc_state.status != ProcessorStatus.IN_PROGRESS:
            continue

        if proc_state.is_rebooting:
            is_commit_wait = IMAGE_TARGETS.applies_self(proc_state.processor) and proc_state.commit_sent_at is not None
            if is_commit_wait:
                entered = proc_state.commit_sent_at
                window_sec = commit_rejoin_timeout_sec
            else:
                entered = proc_state.reboot_grace_entered_at
                window_sec = REBOOT_GRACE_SEC
            if entered is not None and (now() - entered).total_seconds() > window_sec:
                proc_state.status = ProcessorStatus.TIMED_OUT
                proc_state.failure_type = "retryable"
                proc_state.completed_at = now()
                proc_state.is_rebooting = False
                if is_commit_wait:
                    proc_state.error_code = FirmwareErrorCode.COMMIT_REJOIN_TIMEOUT.value
                    proc_state.error_message = (
                        f"Device has not rejoined the mesh in {window_sec}s since the commit was sent"
                    )
                    # No retry countdown: the node is unreachable, so a timed
                    # re-trigger would fail on arrival. Recovery is the
                    # rejoin observer (see CONNECTIVITY_CAUSED_CODES).
                    proc_state.next_retry_at = None
                else:
                    proc_state.error_code = FirmwareErrorCode.TIMEOUT_STALL.value
                    proc_state.error_message = "Device did not return within reboot grace window"
                    _set_next_retry_at(proc_state, rollout, auto_retry_enabled, auto_retry_delay_sec)
                log.warning(
                    "Reboot wait exceeded for %s on %s (%ds, %s) — awaiting rejoin",
                    proc_state.processor,
                    device.node_id,
                    window_sec,
                    proc_state.error_code,
                )
                if event_log:
                    event_log.record(
                        job_id=rollout.rollout_id,
                        event_type="device_timeout",
                        details={
                            "device_id": device.node_id,
                            "processor": proc_state.processor,
                            "timeout_type": "commit_rejoin" if is_commit_wait else "reboot_grace",
                            "waited_sec": window_sec,
                            "since": str(entered),
                        },
                    )
            # Inside the grace window (or no entered timestamp): suppress the
            # stall timeout entirely this tick.
            continue

        if _holds_by_design(proc_state):
            continue

        if is_processor_timed_out(
            status=proc_state.status.value,
            started_at=proc_state.started_at,
            last_progress_at=proc_state.last_progress_at,
            trigger_timeout_sec=rollout.trigger_timeout_sec,
            stall_timeout_sec=rollout.stall_timeout_sec,
        ):
            proc_state.status = ProcessorStatus.TIMED_OUT
            if proc_state.last_progress_at is None:
                proc_state.error_code = FirmwareErrorCode.TIMEOUT_TRIGGER.value
                proc_state.error_message = "No progress after trigger within timeout period"
            else:
                proc_state.error_code = FirmwareErrorCode.TIMEOUT_STALL.value
                proc_state.error_message = "No progress detected within timeout period"
            proc_state.failure_type = "retryable"
            proc_state.completed_at = now()
            _set_next_retry_at(proc_state, rollout, auto_retry_enabled, auto_retry_delay_sec)
            log.warning("Processor %s timed out for device %s", proc_state.processor, device.node_id)
            if event_log:
                event_log.record(
                    job_id=rollout.rollout_id,
                    event_type="device_timeout",
                    details={
                        "device_id": device.node_id,
                        "processor": proc_state.processor,
                        "timeout_type": "trigger" if proc_state.last_progress_at is None else "stall",
                        "started_at": str(proc_state.started_at),
                        "last_progress_at": str(proc_state.last_progress_at),
                    },
                )


def _check_unreadable_holds(
    rollout: RolloutState,
    device: DeviceRolloutState,
    event_log: Any = None,
) -> None:
    """Terminalize a device the gateway has been unable to read for too long.

    The readability guard makes the orchestrator patient with a device it
    cannot see, which is right for the seconds after a restart and for a node
    mid-reboot. Patience without a deadline is how a rollout with one dead node
    stays ``active`` forever — and an ``active`` row is exactly what startup
    reloads, so the rollout is rebuilt on every deploy and never finishes.

    The deadline is the rollout's own ``stall_timeout_sec`` (default 30 min,
    settable per rollout at create). No new knob: a processor that has produced
    nothing for the stall window is already the condition this rollout is
    configured to give up on — the only reason it did not apply here is that
    ``is_processor_timed_out`` opens on ``status == in_progress`` and a held
    device is PENDING.

    The failure is non-retryable: another attempt would meet the same silence.
    Its code is connectivity-caused, so a node that does come back is still
    recovered by the rejoin observer rather than being stuck at the verdict.
    """
    for proc_state in device.processors.values():
        if proc_state.status is not ProcessorStatus.PENDING:
            continue
        held_since = proc_state.awaiting_read_since
        if held_since is None:
            continue

        waited = (now() - held_since).total_seconds()
        if waited <= rollout.stall_timeout_sec:
            continue

        proc_state.status = ProcessorStatus.TIMED_OUT
        proc_state.error_code = FirmwareErrorCode.DEVICE_UNREACHABLE.value
        proc_state.error_message = (
            f"Gateway could not read this device for {int(waited)}s "
            f"(limit {rollout.stall_timeout_sec}s) — never triggered"
        )
        proc_state.failure_type = "non_retryable"
        proc_state.completed_at = now()
        proc_state.next_retry_at = None
        proc_state.awaiting_read_since = None
        log.warning(
            "Giving up on %s for %s: unreadable for %ds (limit %ds)",
            proc_state.processor,
            device.node_id,
            int(waited),
            rollout.stall_timeout_sec,
        )
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_timeout",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "timeout_type": "awaiting_read",
                    "waited_sec": int(waited),
                    "limit_sec": rollout.stall_timeout_sec,
                    "since": str(held_since),
                },
            )


def _retry_failed_processors(
    rollout: RolloutState,
    device: DeviceRolloutState,
    event_log: Any = None,
    *,
    snapshot_by_node_id: Callable[[str], NodeSnapshot | None] | None = None,
    auto_retry_enabled: bool = True,
    auto_retry_delay_sec: int = 0,
) -> None:
    """Reset retryable failed processors to PENDING for re-trigger.

    Connectivity guard: if the failure was caused by the device being unreachable
    (see CONNECTIVITY_CAUSED_CODES) and the device is still offline, skip the
    retry without burning a retry slot. The observer-driven on_node_recovered
    hook will reset the processor when the device comes back online.
    """
    from src.core.firmware.rules.firmware_rules import should_retry_processor

    for proc_state in device.processors.values():
        if proc_state.status not in (ProcessorStatus.FAILED, ProcessorStatus.TIMED_OUT):
            continue

        # Connectivity guard: hold back unreachable-caused failures while the
        # device is still offline.
        if snapshot_by_node_id is not None and proc_state.error_code in CONNECTIVITY_CAUSED_CODES:
            snapshot = snapshot_by_node_id(device.node_id)
            if snapshot is None or not snapshot.online:
                log.debug(
                    "Skipping retry for offline-caused failure on %s (device still offline)",
                    device.node_id,
                )
                continue

        # Auto-retry-disabled guard: when retries are globally turned off, a
        # 'retryable' failure would otherwise hold the rollout open forever
        # (DeviceRolloutState.overall_status reports IN_PROGRESS while retries
        # are pending). Promote it to non_retryable so overall_status
        # terminalizes and the rollout finalizes cleanly.
        if not auto_retry_enabled and proc_state.failure_type == "retryable":
            proc_state.failure_type = "non_retryable"
            log.debug(
                "auto_retry_enabled=False — promoting %s on %s to non_retryable",
                proc_state.processor,
                device.node_id,
            )
            continue

        if should_retry_processor(
            status=proc_state.status.value,
            failure_type=proc_state.failure_type,
            retry_count=proc_state.retry_count,
            max_retries=rollout.max_retries,
            auto_retry_enabled=auto_retry_enabled,
            auto_retry_delay_sec=auto_retry_delay_sec,
            completed_at=proc_state.completed_at,
            now=now(),
        ):
            proc_state.retry_count += 1
            if event_log:
                event_log.record(
                    job_id=rollout.rollout_id,
                    event_type="device_retry",
                    details={
                        "device_id": device.node_id,
                        "processor": proc_state.processor,
                        "attempt": proc_state.retry_count,
                        "max_retries": rollout.max_retries,
                        "previous_status": proc_state.status.value,
                    },
                )
            proc_state.status = ProcessorStatus.PENDING
            proc_state.error_code = None
            proc_state.error_message = None
            proc_state.failure_type = None
            proc_state.progress_percent = 0
            proc_state.batch_id = None
            proc_state.started_at = None
            proc_state.completed_at = None
            proc_state.last_progress_at = None
            proc_state.target_acked = False
            proc_state.is_rebooting = False
            proc_state.reboot_grace_entered_at = None
            proc_state.next_retry_at = None
            proc_state.progress_samples.clear()
            log.info(
                "Retrying processor %s for device %s (attempt %d/%d)",
                proc_state.processor,
                device.node_id,
                proc_state.retry_count,
                rollout.max_retries,
            )


async def process_stage(
    rollout: RolloutState,
    stage_number: int,
    node_adapter: Any,
    store: Any,
    mesh_service: Any,
    node_registry: Any = None,
    event_log: Any = None,
    *,
    auto_retry_enabled: bool = True,
    auto_retry_delay_sec: int = 0,
    commit_rejoin_timeout_sec: int = COMMIT_REJOIN_TIMEOUT_SEC,
    firmware_provider: Any = None,
) -> None:
    """Process devices in a specific stage.

    Args:
        rollout: Rollout state
        stage_number: Stage number to process
        node_adapter: FirmwareNodeAdapter for snapshot lookups
        store: StorePort for canonical writes
        mesh_service: MeshServicePort for canonical writes and feature data fallback
        node_registry: Optional NodeRegistry for accumulated feature data reads
        event_log: Optional event log
        commit_rejoin_timeout_sec: How long a self-applied target may take to rejoin after the
            commit before the wait is recorded as a connectivity failure
    """
    stage = rollout.stages[stage_number]

    # Build a connectivity snapshot closure from the node adapter so that
    # _retry_failed_processors can check whether a device is still offline
    # without coupling the function to a specific adapter type.
    snapshot_by_node_id: Callable[[str], NodeSnapshot | None] | None = (
        node_adapter.get_node_by_id if node_adapter is not None else None
    )

    # Anchor the stage start once — the reference for the arm-barrier timeout.
    if stage.started_at is None:
        stage.started_at = now()

    # Process every device in the stage each tick. Depth-wave ordering is
    # unnecessary because main SoC downloads hold the image instead of rebooting:
    # the topology is stable during the download window, so all nodes download
    # in parallel (bounded by the download-concurrency gate). The disruptive
    # reboots are deferred to the throttled commit phase below.
    for device_id in stage.device_ids:
        device = rollout.devices[device_id]

        # Sync device state from node properties
        await sync_device_state(
            rollout,
            device,
            node_adapter,
            node_registry,
            event_log=event_log,
        )

        # Reboot-grace entry: an acked/high-progress IN_PROGRESS processor whose
        # device just went offline is rebooting into the new firmware. sync above
        # only mutates online devices; this only fires for offline devices —
        # mutually exclusive per tick.
        if snapshot_by_node_id is not None:
            snapshot = snapshot_by_node_id(device_id)
            _maybe_enter_reboot_grace(rollout, device, snapshot, event_log=event_log)

        # Check for timed-out processors
        _check_processor_timeouts(
            rollout,
            device,
            event_log=event_log,
            auto_retry_enabled=auto_retry_enabled,
            auto_retry_delay_sec=auto_retry_delay_sec,
            commit_rejoin_timeout_sec=commit_rejoin_timeout_sec,
        )

        # Give up on a device the gateway has been unable to read for longer
        # than the rollout's patience. Runs before the retry and cascade checks
        # so the verdict it writes is seen by both in this same tick.
        _check_unreadable_holds(rollout, device, event_log=event_log)

        # Retry eligible failed processors BEFORE cascade check —
        # retryable failures get another chance, cascade only sees non-retryable.
        # snapshot_by_node_id guards against retrying offline-caused failures
        # while the device is still unreachable.
        _retry_failed_processors(
            rollout,
            device,
            event_log=event_log,
            snapshot_by_node_id=snapshot_by_node_id,
            auto_retry_enabled=auto_retry_enabled,
            auto_retry_delay_sec=auto_retry_delay_sec,
        )

        # Cascade failures if any processor failed (non-retryable only)
        handle_processor_failures(rollout, device)

        # Trigger next processor in sequence if previous completed
        await trigger_next_processor(
            rollout,
            device,
            node_adapter,
            store,
            mesh_service,
            event_log=event_log,
            node_registry=node_registry,
            firmware_provider=firmware_provider,
        )

    # Stage-level arm barrier: once every armable self-applied target has armed (or the
    # arm_timeout elapses), release the throttled commit so nodes apply and
    # reboot in a paced manner. Latches True, so stragglers that arm on a later
    # tick are committed on catch-up.
    if _arm_barrier_satisfied(rollout, stage):
        await _commit_armed_devices(
            rollout,
            stage,
            node_adapter,
            store,
            mesh_service,
            event_log=event_log,
            node_registry=node_registry,
        )


def _self_processor(device: DeviceRolloutState) -> ProcessorState | None:
    """The device's state for the self-applied target, or None (no such target, or not in the rollout)."""
    target = IMAGE_TARGETS.self_target()
    return device.processors.get(target.id) if target is not None else None


def _is_self_armable(proc: ProcessorState, max_retries: int) -> bool:
    """Whether a self-applied target counts toward the arm-barrier denominator.

    Excludes SKIPPED and terminally-FAILED nodes so a single dead or skipped
    node cannot hold the stage open forever at a 100%-armed quorum. A retryable
    failure with budget left is still armable — a retry (and eventual arm) is
    coming.
    """
    if proc.status == ProcessorStatus.SKIPPED:
        return False
    if proc.status in (ProcessorStatus.FAILED, ProcessorStatus.TIMED_OUT):
        return proc.failure_type == "retryable" and proc.retry_count < max_retries
    return True


def _arm_barrier_satisfied(rollout: RolloutState, stage: StageState) -> bool:
    """True when the stage's commit of the self-applied target may be released.

    Released when every armable one has reached ARMED/COMMITTING/COMPLETED, OR
    arm_timeout_sec has elapsed since the stage started (release with whatever
    is armed). Returns False for a stage with none armable (e.g. fed targets only),
    which skips the commit phase and lets the existing completion path run.
    """
    armable = 0
    past_download = 0
    for device_id in stage.device_ids:
        device = rollout.devices.get(device_id)
        if device is None:
            continue
        proc = _self_processor(device)
        if proc is None or not _is_self_armable(proc, rollout.max_retries):
            continue
        armable += 1
        if proc.status == ProcessorStatus.COMPLETED or proc.main_phase in (
            MainPhase.ARMED,
            MainPhase.COMMITTING,
        ):
            past_download += 1

    if armable == 0:
        return False
    if past_download >= armable:
        return True
    if stage.started_at is not None:
        elapsed = (now() - stage.started_at).total_seconds()
        if elapsed >= rollout.arm_timeout_sec:
            log.info(
                "Arm barrier released by timeout for stage %d (%d/%d armed)",
                stage.stage_number,
                past_download,
                armable,
            )
            return True
    return False


def count_devices_committing(rollout: RolloutState) -> int:
    """Count self-applied targets currently in the commit/reboot storm (the throttle
    denominator for the paced commit).

    A node counts while it is IN_PROGRESS and either COMMITTING or rebooting:
    both mean it is inside the reboot/rejoin storm this throttle exists to bound.
    Phase alone is not enough, because a rebooting node's phase can move on or be
    rebuilt while the node is still away.
    """
    return sum(
        1
        for device in rollout.devices.values()
        if (proc := _self_processor(device)) is not None
        and proc.status == ProcessorStatus.IN_PROGRESS
        and (proc.main_phase == MainPhase.COMMITTING or proc.is_rebooting)
    )


async def _build_device_depth_map(
    device_ids: set[str],
    node_adapter: Any,
    mesh_service: Any,
) -> dict[str, int]:
    """Compute mesh depth for each device in the stage.

    Returns {node_id: depth} where depth 0 = direct child of the border
    router. Devices whose depth cannot be resolved are omitted; an empty dict
    means topology was unavailable (commit then degrades to a flat wave).
    """
    try:
        topology_entries = await mesh_service.get_topology()
        if not topology_entries:
            return {}

        node_ipv6_map: dict[str, str] = {}
        for wp_id in device_ids:
            snapshot = node_adapter.get_node_by_id(wp_id) if node_adapter else None
            if not snapshot:
                continue
            node = mesh_service.get_node(snapshot.device_id)
            if not node:
                continue
            ipv6 = extract_ip_from_uri(getattr(node, "uri", None))
            if ipv6:
                node_ipv6_map[wp_id] = ipv6

        return compute_node_depths(topology_entries, node_ipv6_map)
    except Exception:  # noqa: BLE001 -- no topology means a flat commit wave, not a failed rollout
        log.warning("Topology unavailable for commit ordering, using flat wave", exc_info=True)
        return {}


async def _commit_armed_devices(
    rollout: RolloutState,
    stage: StageState,
    node_adapter: Any,
    store: Any,
    mesh_service: Any,
    event_log: Any = None,
    node_registry: Any = None,
) -> None:
    """Send the commit signal to devices whose self-applied target is ARMED, deepest mesh level first.

    Only the deepest depth-level with reachable armed nodes is released per tick;
    shallower parents wait for a later tick, so the 5s orchestration interval acts
    as the inter-wave stagger that lets each child's commit packet transit its
    parent before the parent reboots. Throttled by max_concurrent so the
    reboot/rejoin storm stays bounded.
    """
    # Snapshot the mesh depths once when the commit phase first opens — the
    # topology is stable through the hold/commit window (only the paced reboots
    # perturb it). depths.get(..., 0) flattens to one wave if topology was down.
    if stage.commit_device_depths is None:
        stage.commit_device_depths = await _build_device_depth_map(stage.device_ids, node_adapter, mesh_service)
    depths = stage.commit_device_depths

    # Reachable armed nodes only. An armed node whose device is offline is held
    # (commit_processor re-checks and defers it), so it must not anchor the
    # frontier — otherwise a dead leaf would stall every shallower node behind it.
    armed: list[tuple[int, DeviceRolloutState, ProcessorState]] = []
    for device_id in stage.device_ids:
        device = rollout.devices.get(device_id)
        if device is None:
            continue
        proc = _self_processor(device)
        if proc is None or proc.main_phase != MainPhase.ARMED:
            continue
        snapshot = node_adapter.get_node_by_id(device_id)
        if snapshot is None or not snapshot.online:
            continue
        armed.append((depths.get(device_id, 0), device, proc))

    if not armed:
        return

    # Release only the deepest level this tick; sorted descending, so the break
    # at the first shallower node leaves parents for a subsequent tick.
    frontier = max(depth for depth, _, _ in armed)
    for depth, device, proc in sorted(armed, key=lambda a: a[0], reverse=True):
        if depth < frontier:
            break
        if count_devices_committing(rollout) >= rollout.max_concurrent:
            break
        await commit_processor(
            rollout,
            device,
            proc,
            node_adapter,
            store,
            mesh_service,
            event_log=event_log,
            node_registry=node_registry,
        )


async def commit_processor(
    rollout: RolloutState,
    device: DeviceRolloutState,
    proc_state: ProcessorState,
    node_adapter: Any,
    store: Any,
    mesh_service: Any,
    event_log: Any = None,
    node_registry: Any = None,
) -> None:
    """Write the commit signal to release an armed self-applied target's held image.

    Mirrors trigger_processor_batch's offline/not-found guards. The node applies
    the image and reboots; sync detects COMPLETED on version match. An offline
    device is NOT failed here — the image is safely held, so it stays ARMED and
    is retried on a later tick.
    """
    fw_props = get_firmware_properties(proc_state.processor)
    if fw_props.commit is None:
        return

    if proc_state.is_rebooting:
        # Already applying a commit we sent. A second write cannot arrive any
        # sooner and would only be re-queued behind the node's absence.
        log.debug("Skipping commit for %s: already rebooting into the image", device.node_id)
        return

    snapshot = node_adapter.get_node_by_id(device.node_id)
    if snapshot is None or not snapshot.online:
        log.debug("Deferring commit for %s: offline/not found (held armed)", device.node_id)
        return

    if node_registry is not None:
        node = node_registry.get(snapshot.device_id)
        if node is not None and node.is_poll_suppressed():
            # Reported ONLINE but not actually being polled —
            # the write would sit unsent until the node rejoins anyway.
            log.debug("Deferring commit for %s: expected-down (not polled)", device.node_id)
            return

    from src.core.devices.use_cases.commands.set_device_properties import set_device_properties
    from src.core.observability.use_cases.source_taxonomy import (
        SourceKind,
        SourceSubsystem,
    )

    target_version_float = float(proc_state.target_version)
    result = set_device_properties(
        store=store,
        mesh_service=mesh_service,
        node_id=snapshot.node_id,
        properties={NODE_SET: {fw_props.commit: target_version_float}},
        source=(SourceKind.SYSTEM, SourceSubsystem.FIRMWARE_ROLLOUT),
        request_id=f"commit:{rollout.rollout_id}",
    )

    if result.status == "queued":
        proc_state.main_phase = MainPhase.COMMITTING
        proc_state.last_progress_at = now()  # restart the stall clock for the reboot/rejoin
        # The node will apply the image and drop off the mesh. Enter the reboot
        # wait here, at the moment we caused it, rather than waiting for an
        # offline transition — a committing node is deliberately kept
        # reported ONLINE, so that transition may never come.
        proc_state.commit_sent_at = now()
        proc_state.is_rebooting = True
        proc_state.reboot_grace_entered_at = now()
        log.info("Commit sent for %s v%s on %s", proc_state.processor, proc_state.target_version, device.node_id)
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_commit_sent",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "target_version": proc_state.target_version,
                    # The wait that follows is the long one; naming it here keeps
                    # a slow rejoin legible from one event instead of needing a
                    # per-tick heartbeat.
                    "awaiting_rejoin": True,
                },
            )
    else:
        # Transient write failure — leave ARMED, retried next tick. Not a node
        # failure (the image is held and intact).
        log.warning(
            "Commit write failed for %s on %s (%s) — staying armed for retry",
            proc_state.processor,
            device.node_id,
            result.status,
        )


def _reported_version(processor_name: str, node_data: dict[str, Any]) -> Any:
    """The version *processor_name* currently reports, or None if unresolvable."""
    try:
        return node_data.get(get_firmware_properties(processor_name).current)
    except (ValueError, KeyError):
        return None


def reconcile_from_report(  # noqa: C901
    rollout: RolloutState,
    device: DeviceRolloutState,
    reading: DeviceReading,
    event_log: Any = None,
) -> None:
    """Fold a device's reported firmware into its rebuilt processor states, once.

    It cannot run inside ``create_device_state`` at rebuild time:
    ``NodeRegistry`` is filled only by poll ingest and has no database
    hydration, so at ``_load_active_rollouts`` every device has
    ``node_data is None``, and the rebuild produces PENDING for every
    processor of every device — a rollout rewound to stage 0 at 0% for a
    fleet that is mostly done.

    So this runs on the first tick the device is actually readable, which is
    where the data exists. It is not a
    correctness fix: the trigger path already completes an on-target device the
    moment it can read it. It is what stops the restored rollout *displaying*
    rewound in the window before that happens, and what stops a stage being
    re-entered because its finished devices briefly looked PENDING.

    Only processors still in their as-rebuilt state are touched. Anything this
    process has triggered, retried or already judged is live state and
    authoritative over a report.
    """
    if device.report_reconciled or not reading.readable:
        return

    assert reading.node_data is not None  # readable implies present
    device.report_reconciled = True

    for processor_name, proc_state in device.processors.items():
        if processor_name not in rollout.firmware_targets:
            continue
        # Untouched by this process: never triggered, never retried, still
        # PENDING. Anything else is live state and outranks a report.
        if proc_state.status is not ProcessorStatus.PENDING:
            continue
        if proc_state.started_at is not None or proc_state.retry_count:
            continue

        status: ProcessorStatus
        main_phase: MainPhase | None
        if is_app(processor_name):
            app_data = read_app_data(reading.node)
            status, main_phase = rebuild_app_status(app_data, rollout.firmware_targets[processor_name]), None
        else:
            try:
                target = float(rollout.firmware_targets[processor_name])
            except (TypeError, ValueError):
                continue
            status, main_phase = rebuild_processor_state(processor_name, reading.node_data, target)
        if status is ProcessorStatus.PENDING:
            continue

        proc_state.status = status
        proc_state.main_phase = main_phase
        if status is ProcessorStatus.COMPLETED:
            proc_state.progress_percent = 100
            proc_state.completed_at = now()
        else:
            # Give a reconstructed in-progress processor a timeout reference,
            # so a device that never finishes is still judged by the stall
            # clock rather than waiting forever on a phase we inferred.
            proc_state.started_at = now()
            proc_state.last_progress_at = now()
            if main_phase is MainPhase.COMMITTING:
                proc_state.commit_sent_at = now()

        log.info(
            "Reconstructed %s on %s as %s from its own report",
            processor_name,
            device.node_id,
            status.value,
        )
        if not event_log:
            continue
        if status is ProcessorStatus.COMPLETED:
            # Use the established completion event rather than a reconstruction-
            # specific one: anything counting finished devices off the feed must
            # not miss a device just because a restart is what noticed.
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_completed",
                details={
                    "device_id": device.node_id,
                    "processor": processor_name,
                    "final_version": (
                        proc_state.target_version
                        if is_app(processor_name)
                        else str(_reported_version(processor_name, reading.node_data))
                    ),
                    "reconstructed": True,
                },
            )
        else:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_state_reconstructed",
                details={
                    "device_id": device.node_id,
                    "processor": processor_name,
                    "status": status.value,
                    "main_phase": main_phase.value if main_phase else None,
                },
            )


def _hold_for_unreadable(device: DeviceRolloutState, reading: DeviceReading) -> None:
    """Record that the trigger path declined to act on an unread device.

    Stamps the first tick of the wait on every processor still waiting to be
    triggered, and leaves everything else alone — status, retry budget and the
    event log are untouched, which is the whole point of the guard. Processors
    that are already running or terminal are not waiting on a read and keep
    their own timeout machinery.
    """
    for proc_state in device.processors.values():
        if proc_state.status is not ProcessorStatus.PENDING:
            continue
        if proc_state.awaiting_read_since is None:
            proc_state.awaiting_read_since = now()
            log.debug(
                "Holding %s on %s: device not readable (%s)",
                proc_state.processor,
                device.node_id,
                reading.unreadable_because.value if reading.unreadable_because else "unknown",
            )


def _clear_unreadable_hold(device: DeviceRolloutState) -> None:
    """Drop the hold anchor once the device can be read again."""
    for proc_state in device.processors.values():
        proc_state.awaiting_read_since = None


async def trigger_next_processor(
    rollout: RolloutState,
    device: DeviceRolloutState,
    node_adapter: Any,
    store: Any,
    mesh_service: Any,
    event_log: Any = None,
    node_registry: Any = None,
    firmware_provider: Any = None,
) -> None:
    """Trigger the next processor in sequence for a device.

    Follows ``processor_sequence()`` (fed targets, the self-applied one, then app). Only triggers
    next if previous completed.

    Args:
        rollout: Rollout state
        device: Device state
        node_adapter: FirmwareNodeAdapter for snapshot lookups
        store: StorePort for canonical writes
        mesh_service: MeshServicePort for canonical writes
        event_log: Optional event log
        node_registry: Optional NodeRegistry, used to recognise a device that
            already reports the target version so it is not re-triggered
    """
    # Readability guard. state-sync, ten lines earlier in this same tick, has
    # already refused to act on a device it cannot read; acting here would mean
    # the two halves of one tick hold opposite policies on the same absent data.
    #
    # Only *absence* is waited out (HOLD_REASONS): a device the gateway has
    # never read, or one inside an expected-down window mid-reboot. For those,
    # say nothing — no trigger, no failure, no event, no retry — and let the
    # next tick ask again, with the wait anchored so it cannot run forever.
    #
    # A device the gateway HAS read and which has since gone offline still falls
    # through to the failure below. That failure is the operator's signal that a
    # node is missing, and the rejoin observer recovers it; suppressing it would
    # trade one silent-wrong-answer bug for a quieter one.
    reading = read_device_node_data(device.node_id, node_adapter, node_registry)
    if reading.unreadable_because in HOLD_REASONS:
        _hold_for_unreadable(device, reading)
        return

    _clear_unreadable_hold(device)

    # First readable tick after a rebuild: fold what the device reports into the
    # states the restart could not derive, before deciding what to trigger.
    reconcile_from_report(rollout, device, reading, event_log=event_log)

    # Find the next processor that needs to be triggered
    for processor_name in processor_sequence():
        proc_state = device.processors.get(processor_name)
        if not proc_state:
            continue

        # Skip if not needed or cancelled
        if proc_state.status in (ProcessorStatus.SKIPPED, ProcessorStatus.CANCELLED):
            continue

        # Already in progress or done
        if proc_state.status in (
            ProcessorStatus.IN_PROGRESS,
            ProcessorStatus.COMPLETED,
            ProcessorStatus.FAILED,
            ProcessorStatus.TIMED_OUT,
        ):
            continue

        # Check if previous processors are complete
        if not previous_processors_complete(device, processor_name):
            # Can't start this processor yet
            break

        # Already on target: complete it instead of re-triggering. This is the
        # normal ending for a node that applied its image and then took a long
        # time to rejoin — by the time it is heard from again the update is
        # simply done, and re-writing fw*set would burn a download slot and
        # report a "Trigger Sent" for work the node has already finished.
        if reading.readable and _device_reports_target(proc_state, reading):
            proc_state.status = ProcessorStatus.COMPLETED
            proc_state.main_phase = None
            proc_state.progress_percent = 100
            proc_state.completed_at = now()
            proc_state.is_rebooting = False
            proc_state.commit_sent_at = None
            proc_state.next_retry_at = None
            log.info(
                "Processor %s already on v%s for %s — completing without re-trigger",
                processor_name,
                proc_state.target_version,
                device.node_id,
            )
            if event_log:
                event_log.record(
                    job_id=rollout.rollout_id,
                    event_type="device_completed",
                    details={
                        "device_id": device.node_id,
                        "processor": processor_name,
                        "final_version": proc_state.target_version,
                        "reason": "already_on_target",
                    },
                )
            continue

        # Download-concurrency limit. Count only devices actively transferring —
        # ARMED/COMMITTING self-applied targets are excluded so a held image does not consume a
        # download slot. Otherwise, once max_concurrent nodes arm, no new
        # downloads start while the arm barrier waits for ALL armable nodes →
        # deadlock when the stage is larger than max_concurrent.
        if count_devices_downloading(rollout) >= rollout.max_concurrent:
            log.debug(
                "Download concurrency limit reached (%d), deferring processor %s for device %s",
                rollout.max_concurrent,
                processor_name,
                device.node_id,
            )
            break

        # Trigger batch for this processor
        await trigger_processor_batch(
            rollout,
            device,
            proc_state,
            node_adapter,
            store,
            mesh_service,
            event_log=event_log,
            node=reading.node,
            firmware_provider=firmware_provider,
        )
        break  # Only trigger one processor at a time per device


def _device_reports_target(proc_state: ProcessorState, reading: DeviceReading) -> bool:
    """True when the device's own report already matches the processor's target.

    Takes a *readable* reading — the caller has already established that the
    gateway can see this device, so "no" here means "reported something else",
    never "could not tell". Collapsing those two into False is what let the
    trigger path treat an unread device as one needing an update.
    """
    if not reading.readable:
        raise ValueError("_device_reports_target requires a readable device reading")
    if is_app(proc_state.processor):
        return app_reports_target(read_app_data(reading.node), proc_state.target_version)
    try:
        fw_props = get_firmware_properties(proc_state.processor)
    except (ValueError, KeyError):
        return False
    assert reading.node_data is not None  # readable implies present
    return version_matches(reading.node_data.get(fw_props.current), float(proc_state.target_version))


def previous_processors_complete(device: DeviceRolloutState, processor_name: str) -> bool:
    """Check if all processors before this one are complete or skipped.

    Args:
        device: Device state
        processor_name: Processor to check

    Returns:
        True if all previous processors are complete/skipped
    """
    sequence = processor_sequence()
    processor_index = sequence.index(processor_name)

    for i in range(processor_index):
        prev_processor = sequence[i]
        prev_state = device.processors.get(prev_processor)

        if not prev_state:
            continue

        # Must be completed or skipped
        if prev_state.status not in (
            ProcessorStatus.COMPLETED,
            ProcessorStatus.SKIPPED,
        ):
            return False

    return True


async def trigger_processor_batch(
    rollout: RolloutState,
    device: DeviceRolloutState,
    proc_state: ProcessorState,
    node_adapter: Any,
    store: Any,
    mesh_service: Any,
    event_log: Any = None,
    node: Any = None,
    firmware_provider: Any = None,
) -> None:
    """Trigger firmware update for a processor via the canonical write function.

    Routes the firmware target property write through set_device_properties()
    — the same write path used by manual edits, identify_device, and NV push.
    No separate NV persistence call is required; set_device_properties handles it.

    Args:
        rollout: Rollout state
        device: Device state
        proc_state: Processor state
        node_adapter: FirmwareNodeAdapter for snapshot lookups
        store: StorePort for canonical write
        mesh_service: MeshServicePort for canonical write
        event_log: Optional event log
        node: The device's registry entry, when the caller has read it; the app
            processor reads the node's ``app`` set from it
    """
    snapshot = node_adapter.get_node_by_id(device.node_id)

    if not snapshot:
        proc_state.status = ProcessorStatus.FAILED
        proc_state.error_code = FirmwareErrorCode.DEVICE_OFFLINE.value
        proc_state.error_message = "Node not found"
        proc_state.failure_type = "retryable"
        proc_state.completed_at = now()
        log.error("Cannot trigger %s for %s: not found", proc_state.processor, device.node_id)
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_trigger_failed",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "reason": "not_found",
                },
            )
        return

    if not snapshot.online:
        proc_state.status = ProcessorStatus.FAILED
        proc_state.error_code = FirmwareErrorCode.DEVICE_OFFLINE.value
        proc_state.error_message = "Device is offline"
        proc_state.failure_type = "retryable"
        log.warning("Cannot trigger %s for %s: offline", proc_state.processor, device.node_id)
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_trigger_failed",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "reason": "offline",
                },
            )
        return

    if is_app(proc_state.processor):
        await _trigger_app(
            rollout,
            device,
            proc_state,
            snapshot,
            store,
            mesh_service,
            event_log=event_log,
            node=node,
            firmware_provider=firmware_provider,
        )
        return

    try:
        fw_props = get_firmware_properties(proc_state.processor)
    except (ValueError, KeyError):
        proc_state.status = ProcessorStatus.SKIPPED
        log.debug("Skipping %s for %s: no firmware properties defined", proc_state.processor, device.node_id)
        return

    target_version_float = float(proc_state.target_version)

    await _prepare_core_delta(firmware_provider, proc_state, device.node_id)
    if not _still_to_trigger(rollout, proc_state):
        return

    # CANONICAL WRITE — same path as identify_device, NV push, manual edits.
    # set_device_properties handles validation, mesh write, expedited poll,
    # and NV persistence in one shot.
    # The write carries the typed (SYSTEM, FIRMWARE_ROLLOUT) source and a
    # request_id tying every triggered device back to the rollout ID.
    from src.core.devices.use_cases.commands.set_device_properties import set_device_properties
    from src.core.observability.use_cases.source_taxonomy import (
        SourceKind,
        SourceSubsystem,
    )

    result = set_device_properties(
        store=store,
        mesh_service=mesh_service,
        node_id=snapshot.node_id,
        properties={NODE_SET: {fw_props.target: target_version_float}},
        source=(SourceKind.SYSTEM, SourceSubsystem.FIRMWARE_ROLLOUT),
        request_id=f"cmd:{rollout.rollout_id}",
    )

    if result.status == "queued":
        proc_state.status = ProcessorStatus.IN_PROGRESS
        proc_state.started_at = now()
        if IMAGE_TARGETS.applies_self(proc_state.processor):
            proc_state.main_phase = MainPhase.DOWNLOADING
        log.info("Triggered %s v%s for device %s", proc_state.processor, proc_state.target_version, device.node_id)
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_trigger_sent",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "target_version": proc_state.target_version,
                },
            )
    else:
        proc_state.status = ProcessorStatus.FAILED
        proc_state.error_code = FirmwareErrorCode.TRIGGER_FAILED.value
        proc_state.error_message = result.message or "Failed to set firmware target property"
        proc_state.failure_type = "retryable"
        proc_state.completed_at = now()
        failed_props = result.failed_properties or None
        sync_states = result.sync_states or None
        if failed_props:
            current = proc_state.error_message or ""
            proc_state.error_message = f"{current} | failed_properties: {failed_props}"
        log.error("Failed to trigger %s for %s: %s", proc_state.processor, device.node_id, proc_state.error_message)
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_trigger_failed",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "target_version": proc_state.target_version,
                    "coap_status": result.status,
                    "coap_message": result.message,
                    "failed_properties": failed_props,
                    "sync_states": sync_states,
                },
            )


def _record_trigger_failure(
    rollout: RolloutState,
    device: DeviceRolloutState,
    proc_state: ProcessorState,
    result: Any,
    event_log: Any,
) -> None:
    """Fail a processor whose trigger write the canonical write path refused."""
    proc_state.status = ProcessorStatus.FAILED
    proc_state.error_code = FirmwareErrorCode.TRIGGER_FAILED.value
    proc_state.error_message = result.message or "Failed to set firmware target property"
    proc_state.failure_type = "retryable"
    proc_state.completed_at = now()
    failed_props = result.failed_properties or None
    if failed_props:
        proc_state.error_message = f"{proc_state.error_message} | failed_properties: {failed_props}"
    log.error("Failed to trigger %s for %s: %s", proc_state.processor, device.node_id, proc_state.error_message)
    if event_log:
        event_log.record(
            job_id=rollout.rollout_id,
            event_type="device_trigger_failed",
            details={
                "device_id": device.node_id,
                "processor": proc_state.processor,
                "target_version": proc_state.target_version,
                "coap_status": result.status,
                "coap_message": result.message,
                "failed_properties": failed_props,
                "sync_states": result.sync_states or None,
            },
        )


def _still_to_trigger(rollout: RolloutState, proc_state: ProcessorState) -> bool:
    """The trigger may still write: its rollout runs and its processor waits.

    A delta is prepared in a worker thread, and a cancel or a pause can land
    while it runs; the goal is written only if neither did.
    """
    return rollout.status is RolloutStatus.ACTIVE and proc_state.status is ProcessorStatus.PENDING


async def _prepare_app_delta(
    firmware_provider: Any, target: str, app_data: dict[str, Any] | None, node_id: str
) -> None:
    """Write the delta to ``target`` from the bundle the node runs, before its goal names it.

    The node fetches ``<app>-<version>.<hash>.fpd`` first (bundle_delta.py) and
    falls back by itself, so a delta that cannot be made (no copy of that base,
    or not worth sending) costs nothing but its file's absence.
    """
    prepare = getattr(firmware_provider, "prepare_delta", None)
    base = (app_data or {}).get("hash")
    if prepare is None or not isinstance(base, str) or not base:
        return
    try:
        name = await asyncio.to_thread(prepare, target, base)
    except Exception as exc:  # noqa: BLE001 - a delta is optional; the goal must still be written
        log.warning("Bundle delta to %s for %s not written: %s", target, node_id, exc)
        return
    if name:
        log.info("Bundle delta for %s: %s", node_id, name)


async def _prepare_core_delta(firmware_provider: Any, proc_state: ProcessorState, node_id: str) -> None:
    """Write a self-applied target's core delta from the core the node runs, before the goal names it.

    The node fetches ``<target>-v<goal>.v<current>.gbd`` first (core_delta.py)
    and fetches the GBL when there is none, so a delta that cannot be made (no
    copy of that core, or not worth sending) costs nothing but its file's
    absence.
    """
    prepare = getattr(firmware_provider, "prepare_core_delta", None)
    target, current = proc_state.target_version, proc_state.current_version or proc_state.from_version
    if not IMAGE_TARGETS.applies_self(proc_state.processor) or prepare is None or not current:
        return
    try:
        name = await asyncio.to_thread(prepare, proc_state.processor, target, current)
    except Exception as exc:  # noqa: BLE001 - a delta is optional; the goal must still be written
        log.warning("Core delta to %s for %s not written: %s", target, node_id, exc)
        return
    if name:
        log.info("Core delta for %s: %s", node_id, name)


async def _trigger_app(
    rollout: RolloutState,
    device: DeviceRolloutState,
    proc_state: ProcessorState,
    snapshot: NodeSnapshot,
    store: Any,
    mesh_service: Any,
    event_log: Any = None,
    node: Any = None,
    firmware_provider: Any = None,
) -> None:
    """Set a node's application goal (``app.set``), clearing a failed one first.

    A node that reports no ``app`` set runs older firmware and fails here, for
    good. A node that reports having failed the target as its goal will not try
    it again until ``app.set`` changes, so the goal is cleared first and written
    on a later tick, once the node has echoed the empty goal (see rollout_app).
    """
    from src.core.devices.use_cases.commands.set_device_properties import set_device_properties
    from src.core.observability.use_cases.source_taxonomy import (
        SourceKind,
        SourceSubsystem,
    )

    app_data = read_app_data(node) if node is not None else None
    if node is not None and app_data is None:
        mark_app_unsupported(rollout, device, proc_state, event_log)
        return

    if needs_goal_cleared(proc_state, app_data):
        if not clear_is_due(proc_state):
            return  # cleared; waiting for the node to echo it
        result = set_device_properties(
            store=store,
            mesh_service=mesh_service,
            node_id=snapshot.node_id,
            properties=app_goal_write(""),
            source=(SourceKind.SYSTEM, SourceSubsystem.FIRMWARE_ROLLOUT),
            request_id=f"cmd:{rollout.rollout_id}",
        )
        if result.status != "queued":
            _record_trigger_failure(rollout, device, proc_state, result, event_log)
            return
        proc_state.app_goal_cleared_at = now()
        log.info(
            "Cleared the failed application goal %s on %s before setting it again",
            proc_state.target_version,
            device.node_id,
        )
        if event_log:
            event_log.record(
                job_id=rollout.rollout_id,
                event_type="device_app_goal_cleared",
                details={
                    "device_id": device.node_id,
                    "processor": proc_state.processor,
                    "target_version": proc_state.target_version,
                },
            )
        return

    await _prepare_app_delta(firmware_provider, proc_state.target_version, app_data, device.node_id)
    if not _still_to_trigger(rollout, proc_state):
        return
    result = set_device_properties(
        store=store,
        mesh_service=mesh_service,
        node_id=snapshot.node_id,
        properties=app_goal_write(proc_state.target_version),
        source=(SourceKind.SYSTEM, SourceSubsystem.FIRMWARE_ROLLOUT),
        request_id=f"cmd:{rollout.rollout_id}",
    )
    if result.status != "queued":
        _record_trigger_failure(rollout, device, proc_state, result, event_log)
        return

    proc_state.status = ProcessorStatus.IN_PROGRESS
    proc_state.started_at = now()
    proc_state.app_goal_cleared_at = None
    # Judge this goal from its own reports only: a FAILED seen before the write
    # belongs to an earlier attempt.
    proc_state.last_reported_state = None
    log.info("Triggered app %s for device %s", proc_state.target_version, device.node_id)
    if event_log:
        event_log.record(
            job_id=rollout.rollout_id,
            event_type="device_trigger_sent",
            details={
                "device_id": device.node_id,
                "processor": proc_state.processor,
                "target_version": proc_state.target_version,
            },
        )


def handle_processor_failures(rollout: RolloutState, device: DeviceRolloutState) -> None:
    """Cascade processor failures to remaining processors.

    If any processor fails non-retryably, mark all subsequent processors as FAILED.
    Retryable failures with remaining retries are skipped — they'll be retried
    by _retry_failed_processors which runs before this function.

    Args:
        rollout: Rollout state (for max_retries)
        device: Device state
    """
    failed_index = None
    sequence = processor_sequence()

    # Find first failed or timed-out processor that is NOT retryable
    for i, processor_name in enumerate(sequence):
        proc_state = device.processors.get(processor_name)
        if proc_state and proc_state.status in (
            ProcessorStatus.FAILED,
            ProcessorStatus.TIMED_OUT,
        ):
            # Don't cascade if this processor still has retries remaining
            if proc_state.failure_type == "retryable" and proc_state.retry_count < rollout.max_retries:
                continue
            failed_index = i
            break

    if failed_index is None:
        return

    # Cascade failure to remaining processors
    for i in range(failed_index + 1, len(sequence)):
        processor_name = sequence[i]
        proc_state = device.processors.get(processor_name)

        if proc_state and proc_state.status not in (
            ProcessorStatus.FAILED,
            ProcessorStatus.SKIPPED,
            ProcessorStatus.TIMED_OUT,
            ProcessorStatus.CANCELLED,
        ):
            proc_state.status = ProcessorStatus.FAILED
            proc_state.failure_type = "non_retryable"
            proc_state.error_code = FirmwareErrorCode.CASCADE_FAILURE.value
            proc_state.error_message = f"Cascaded failure from {sequence[failed_index]}"
            log.warning("Cascaded failure to %s for device %s", processor_name, device.node_id)


def count_devices_downloading(rollout: RolloutState) -> int:
    """Count devices occupying a download-concurrency slot in a rollout.

    A device counts if it has any IN_PROGRESS processor that is actively
    transferring: any fed target (it applies eagerly, no hold phase), or the
    self-applied one in DOWNLOADING (or pre-first-sync None). ARMED and COMMITTING do NOT
    count — a held or rebooting image is not using download bandwidth, and
    counting it would deadlock the arm barrier on large stages.
    """
    count = 0
    for device in rollout.devices.values():
        for proc in device.processors.values():
            if proc.status != ProcessorStatus.IN_PROGRESS:
                continue
            if IMAGE_TARGETS.applies_self(proc.processor) and proc.main_phase in (
                MainPhase.ARMED,
                MainPhase.COMMITTING,
            ):
                continue
            # A node fetching its previous core back is not downloading the target.
            if is_awaiting_previous(proc):
                continue
            # An application on trial has finished its transfer.
            if is_app(proc.processor) and proc.last_reported_state == AppState.TRIAL:
                continue
            count += 1
            break
    return count
