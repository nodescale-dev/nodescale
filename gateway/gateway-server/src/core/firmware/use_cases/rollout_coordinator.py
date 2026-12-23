# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""RolloutCoordinator - main orchestration service."""

import asyncio
import contextlib
import logging
import uuid
from datetime import datetime, timedelta
from pathlib import Path
from typing import TYPE_CHECKING, Any

from sqlalchemy.orm import Session

from src.core.firmware.constants import (
    DEFAULT_ROLLOUT_ARM_TIMEOUT_SEC,
    DEFAULT_ROLLOUT_MAX_CONCURRENT,
    DEFAULT_ROLLOUT_STALL_TIMEOUT_SEC,
    ORCHESTRATION_INTERVAL,
)
from src.core.firmware.error_codes import CONNECTIVITY_CAUSED_CODES, FirmwareErrorCode
from src.core.firmware.firmware_state import (
    FINISHED_ROLLOUT_STATUSES,
    OPEN_ROLLOUT_STATUSES,
    ProcessorState,
    ProcessorStatus,
    RolloutState,
    RolloutStatus,
    StageState,
)
from src.core.firmware.ports import RolloutExclusionPort
from src.core.firmware.use_cases import rollout_api_methods as api_methods
from src.core.firmware.use_cases.rollout_history_ring import RolloutHistoryRing
from src.core.firmware.use_cases.rollout_orchestration import process_stage
from src.core.firmware.use_cases.rollout_state_builder import (
    assign_devices_to_stages,
    create_device_state,
    rebuild_rollout_state,
    serialize_stage_timestamps,
    strip_empty_stages_from_rollout,
)
from src.core.firmware.use_cases.schemas.firmware_responses import AuditEventResponse
from src.core.firmware.use_cases.settings_loader import load_firmware_settings
from src.core.shared.bulk_jobs import EventLog
from src.core.shared.clock import now, sleep
from src.infrastructure.persistence.models.firmware_models import FirmwareRollout

if TYPE_CHECKING:
    from src.core.shared.ports import TaskSpawnerPort

log = logging.getLogger(__name__)


class RolloutCoordinator:
    """Manages multi-processor firmware rollouts across nodes."""

    def __init__(
        self,
        db: Session,
        node_adapter: Any,
        event_log: EventLog,
        history_ring: RolloutHistoryRing,
        *,
        settings_path: Path,
        spawner: "TaskSpawnerPort",
        store: Any = None,
        mesh_service: Any = None,
        node_registry: Any = None,
        status_port: Any = None,
        firmware_provider: Any = None,
    ) -> None:
        self._db = db
        self._node_adapter = node_adapter
        self._event_log = event_log
        self._history_ring = history_ring
        self._store = store
        self._mesh_service = mesh_service
        self._node_registry = node_registry
        self._status = status_port
        # The firmware settings file, read on every orchestration tick.
        self._settings_path = settings_path
        self._spawner = spawner
        # The firmware library, so a rollout can refuse a target it does not
        # hold. None (tests, a gateway whose library failed to start) skips
        # that check.
        self._firmware_provider = firmware_provider
        self._exclusion: RolloutExclusionPort | None = None
        self._task: asyncio.Task[Any] | None = None

        # In-memory state tracking
        self._active_rollouts: dict[str, RolloutState] = {}

        # Last stage-clock payload written per rollout, so the 5s tick only
        # touches the database when a stage actually starts, finishes, is
        # approved, or enters a soak window.
        self._persisted_stage_timestamps: dict[str, list[dict[str, str | None]]] = {}

    def set_exclusion(self, exclusion: RolloutExclusionPort) -> None:
        """Install the engine whose held nodes a new rollout must refuse.

        A setter rather than a constructor argument because that engine is built
        after the coordinator and depends on it.
        """
        self._exclusion = exclusion

    def held_elsewhere(self, node_ids: list[str]) -> list[str]:
        """The given nodes another engine holds, sorted."""
        if self._exclusion is None:
            return []
        return sorted(set(node_ids) & self._exclusion.held_node_ids())

    async def start(self) -> None:
        """Start the coordinator and load active rollouts."""
        self._load_active_rollouts()
        self._task = self._spawner.spawn(self._orchestration_loop(), name="rollout-coordinator")
        log.info("RolloutCoordinator started")

    async def stop(self) -> None:
        """Stop the coordinator gracefully."""
        if self._task:
            self._task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self._task
        log.info("RolloutCoordinator stopped")

    def _load_active_rollouts(self) -> None:
        """Load incomplete rollouts from database and rebuild state."""
        incomplete_rollouts = (
            self._db.query(FirmwareRollout)
            .filter(FirmwareRollout.status.in_([status.value for status in OPEN_ROLLOUT_STATUSES]))
            .all()
        )

        if not incomplete_rollouts:
            log.info("No active firmware rollouts to resume")
            return

        log.info("Loading %d active firmware rollouts", len(incomplete_rollouts))

        for db_rollout in incomplete_rollouts:
            rollout_state = rebuild_rollout_state(
                db_rollout=db_rollout,
                node_adapter=self._node_adapter,
                node_registry=self._node_registry,
            )
            self._active_rollouts[db_rollout.rollout_id] = rollout_state
            # The rebuilt clock came from this row, so it is already persisted.
            self._persisted_stage_timestamps[db_rollout.rollout_id] = serialize_stage_timestamps(rollout_state.stages)
            log.info(
                "Resumed rollout %s: %d devices, stage %d/%d",
                db_rollout.rollout_id,
                rollout_state.total_devices,
                rollout_state.current_stage,
                len(rollout_state.stages) - 1,
            )

    async def _orchestration_loop(self) -> None:
        """Background loop managing firmware rollouts."""
        while True:
            try:
                await self._process_rollouts()
            except Exception as e:
                log.error("Error in rollout orchestration loop: %s", e, exc_info=True)

            await sleep(ORCHESTRATION_INTERVAL)

    async def _process_rollouts(self) -> None:  # noqa: C901
        """Process all active rollouts - trigger batches, sync state, check completion."""
        current_time = now()

        # Load firmware settings once per tick — rolled-up values are passed to
        # process_stage for every active rollout so a single file read covers
        # the entire tick instead of one read per rollout.
        fw_settings = load_firmware_settings(self._settings_path)

        for rollout in list(self._active_rollouts.values()):
            # Check if pending rollout should be activated
            if rollout.status == RolloutStatus.PENDING:
                if rollout.scheduled_for and rollout.scheduled_for <= current_time:
                    rollout.status = RolloutStatus.ACTIVE
                    log.info("Activated scheduled rollout %s", rollout.rollout_id)
                else:
                    # Still waiting for scheduled time
                    continue

            # Skip paused and finished rollouts
            if rollout.status == RolloutStatus.PAUSED or rollout.status in FINISHED_ROLLOUT_STATUSES:
                continue

            # Check auto-pause threshold
            if rollout.should_auto_pause():
                # Durable for the same reason an operator's pause is: the
                # failure rate that triggered this is rebuilt from the fleet on
                # restart, but the decision to stop is not, so an unrecorded
                # auto-pause resumes itself on the next deploy.
                api_methods.persist_rollout_status(self._db, rollout.rollout_id, RolloutStatus.PAUSED.value)
                rollout.status = RolloutStatus.PAUSED
                log.warning(
                    f"Rollout {rollout.rollout_id} auto-paused: "
                    f"failure rate {rollout.failure_rate:.1%} exceeds threshold "
                    f"{rollout.auto_pause_threshold}%"
                )
                self._audit(
                    rollout.rollout_id,
                    "auto_paused",
                    actor="system",
                    details={
                        "failure_rate": f"{rollout.failure_rate:.1%}",
                        "threshold": f"{rollout.auto_pause_threshold}%",
                    },
                )
                continue

            # Process devices in current stage
            await process_stage(
                rollout=rollout,
                stage_number=rollout.current_stage,
                node_adapter=self._node_adapter,
                store=self._store,
                mesh_service=self._mesh_service,
                node_registry=self._node_registry,
                event_log=self._event_log,
                auto_retry_enabled=fw_settings.auto_retry_enabled,
                auto_retry_delay_sec=fw_settings.auto_retry_delay_sec,
                commit_rejoin_timeout_sec=fw_settings.commit_rejoin_timeout_sec,
                firmware_provider=self._firmware_provider,
            )

            # Stamp stage completion the moment every device in the stage is
            # terminal, whether or not the rollout advances on its own. For a
            # manual-gate rollout this instant IS the start of the approval
            # hold, which the status response reports as holdingSince — it used
            # to be recorded only on the auto-advance path, so manually-gated
            # stages carried no completion time at all.
            current_stage_obj = rollout.stages[rollout.current_stage]
            stage_is_complete = current_stage_obj.is_complete(rollout.devices)
            if stage_is_complete and not current_stage_obj.completed_at:
                current_stage_obj.completed_at = current_time
                if rollout.soak_time_minutes > 0:
                    current_stage_obj.soak_until = current_time + timedelta(minutes=rollout.soak_time_minutes)

            # Persist the clock here, before the auto-advance gate below can
            # `continue` past it — a soaking rollout takes that branch on every
            # tick, so a write placed after it would never run for the stage
            # whose soak window it is waiting on.
            self._sync_stage_timestamps(rollout)

            if rollout.auto_advance_stages and stage_is_complete and rollout.current_stage < len(rollout.stages) - 1:
                # Check soak period
                if current_stage_obj.soak_until and current_time < current_stage_obj.soak_until:
                    continue  # Still soaking

                # Check minimum success rate gate
                if rollout.min_success_rate is not None:
                    stage_devices = [
                        rollout.devices[did] for did in current_stage_obj.device_ids if did in rollout.devices
                    ]
                    from src.core.firmware.rules.firmware_rules import (
                        compute_success_rate,
                    )

                    completed = sum(1 for d in stage_devices if d.overall_status == ProcessorStatus.COMPLETED)
                    rate = compute_success_rate(completed, len(stage_devices))
                    if rate < rollout.min_success_rate:
                        continue  # Below success threshold

                # Auto-advance to next stage. Recorded like an operator
                # approval: the rebuild after a restart cannot tell the two
                # apart, and should not have to. A failed write leaves the
                # rollout on its current stage and the next tick retries.
                if not api_methods.persist_approved_stage(self._db, rollout.rollout_id, rollout.current_stage + 1):
                    continue

                rollout.current_stage += 1
                rollout.stages[rollout.current_stage].approved_at = now()
                self._sync_stage_timestamps(rollout)
                log.info("Rollout %s auto-advanced to stage %d", rollout.rollout_id, rollout.current_stage)
                self._audit(
                    rollout.rollout_id,
                    "stage_auto_advanced",
                    actor="system",
                    details={"new_stage": rollout.current_stage},
                )

            # Check if rollout is complete
            if self._is_rollout_complete(rollout):
                self._finalize_rollout(rollout)

    def _sync_stage_timestamps(self, rollout: RolloutState) -> None:
        """Persist the rollout's stage clock if it has moved since the last write.

        Called after every transition that can stamp a stage — the tick (which
        covers stage start, completion and soak) and both approval paths.
        """
        serialized = serialize_stage_timestamps(rollout.stages)
        if self._persisted_stage_timestamps.get(rollout.rollout_id) == serialized:
            return
        if api_methods.persist_stage_timestamps(self._db, rollout.rollout_id, serialized):
            self._persisted_stage_timestamps[rollout.rollout_id] = serialized

    def _is_rollout_complete(self, rollout: RolloutState) -> bool:
        """Check if rollout is complete (all devices in terminal state).

        Args:
            rollout: Rollout state

        Returns:
            True if all devices are completed/failed
        """
        for device in rollout.devices.values():
            if device.overall_status not in (
                ProcessorStatus.COMPLETED,
                ProcessorStatus.FAILED,
                ProcessorStatus.TIMED_OUT,
                ProcessorStatus.CANCELLED,
            ):
                return False
        return True

    def _finalize_rollout(self, rollout: RolloutState) -> None:
        """Finalize rollout - write final status to database (last intent write).

        Args:
            rollout: Rollout state
        """
        # A rollout that updated some of its devices, not all, is completed.
        if rollout.status == RolloutStatus.CANCELLED:
            final_status = RolloutStatus.CANCELLED.value
        elif rollout.devices_failed == rollout.total_devices:
            final_status = RolloutStatus.FAILED.value
        else:
            final_status = RolloutStatus.COMPLETED.value

        finalized_at_value = now()
        device_results = api_methods.final_device_results(rollout, self._store)

        self._history_ring.record(
            rollout_id=rollout.rollout_id,
            status=final_status,
            firmware_targets=rollout.firmware_targets,
            total_devices=rollout.total_devices,
            devices_completed=rollout.devices_completed,
            devices_failed=rollout.devices_failed,
            created_at=rollout.created_at,
            finalized_at=finalized_at_value,
            node_ids=rollout.node_ids,
        )

        # Keep the row, stamped terminal, so the record of what ran survives a
        # restart; the in-memory ring of summaries is bounded by the process.
        # The startup reload already excludes a terminal row (it filters on
        # pending/active/paused), so retaining it costs one write per rollout
        # and nothing else.
        try:
            db_rollout = self._db.query(FirmwareRollout).filter_by(rollout_id=rollout.rollout_id).first()
            if db_rollout is None:
                # Ordinary for a rollout that never reached the database; the
                # in-memory summary above is still recorded.
                log.debug("No database row for rollout %s; finalization not recorded", rollout.rollout_id)
            else:
                db_rollout.status = final_status
                db_rollout.finalized_at = finalized_at_value
                db_rollout.devices_completed = rollout.devices_completed
                db_rollout.devices_failed = rollout.devices_failed
                db_rollout.device_results = device_results
                self._db.commit()
        except Exception:
            log.exception("Failed to record finalization for rollout %s", rollout.rollout_id)
            self._db.rollback()

        # pop, not del: a cancel landing mid-tick finalizes the rollout while
        # _process_rollouts is iterating a snapshot of the dict, so the tick can
        # reach its completion check on a rollout that is already gone.
        self._active_rollouts.pop(rollout.rollout_id, None)
        self._persisted_stage_timestamps.pop(rollout.rollout_id, None)

        log.info(
            f"Rollout {rollout.rollout_id} finalized: {final_status} "
            f"(C:{rollout.devices_completed} F:{rollout.devices_failed} "
            f"of {rollout.total_devices})"
        )

    def on_node_recovered(self, device_mac: str) -> None:
        """Called when a device transitions OFFLINE→ONLINE.

        Resets any processors that failed due to the device being offline back
        to PENDING so the orchestration loop picks them up on the next tick.
        Does NOT increment retry_count — the prior failure was a transport
        issue, not a processor problem. Bounding observer-driven resets against
        max_retries would re-create the original bug in a different shape
        (a flaky device would burn its retry budget across N short outages).

        No-op if the device is not in any active rollout, or if all of its
        offline-caused failures have already been operator-recovered. Rollouts
        that are not ACTIVE (paused, cancelled, completed) are skipped.

        Raised exceptions stop at the status-change observer's per-observer
        try/except barrier — they do not break other observers or crash the
        gateway.
        """
        node_id = self._node_id_for_mac(device_mac)
        if node_id is None:
            return

        reset_count = 0
        for rollout in list(self._active_rollouts.values()):
            if rollout.status != RolloutStatus.ACTIVE:
                continue
            device = rollout.devices.get(node_id)
            if device is None:
                continue
            for proc in device.processors.values():
                if self._is_offline_caused_failure(proc):
                    self._reset_processor_to_pending(proc)
                    reset_count += 1
                    self._event_log.record(
                        job_id=rollout.rollout_id,
                        event_type="device_recovered_and_requeued",
                        details={
                            "node_id": device.node_id,
                            "processor": proc.processor,
                            "target_version": proc.target_version,
                        },
                    )
        if reset_count > 0:
            log.info(
                "Rollout: reset %d offline-failed processors for %s on recovery",
                reset_count,
                device_mac,
            )

    def _is_offline_caused_failure(self, proc: ProcessorState) -> bool:
        """True iff the processor is FAILED/TIMED_OUT because the device was away.

        Used by on_node_recovered to decide which processors to reset when a
        device transitions OFFLINE→ONLINE. Covers both "was offline when we tried
        to reach it" and "was committing and never came back inside the rejoin
        window" — in the second case the node may well have finished the update
        while it was gone, which the re-queued trigger discovers on the next tick.
        """
        return (
            proc.status in (ProcessorStatus.FAILED, ProcessorStatus.TIMED_OUT)
            and proc.error_code in CONNECTIVITY_CAUSED_CODES
        )

    def _reset_processor_to_pending(self, proc: ProcessorState) -> None:
        """Reset offline-caused failure fields without incrementing retry_count.

        Mirrors the field-reset pattern in _retry_failed_processors (orchestration)
        and retry_failed_devices (api_methods) but INTENTIONALLY does not touch
        retry_count: the prior failure was a transport issue, not a processor
        problem. Bounding observer-driven resets against max_retries would
        re-create the original bug in a different shape (a flaky device would
        burn its retry budget across N short outages).
        """
        proc.status = ProcessorStatus.PENDING
        proc.error_code = None
        proc.error_message = None
        proc.failure_type = None
        proc.started_at = None
        proc.completed_at = None
        proc.last_progress_at = None
        proc.progress_percent = 0
        proc.target_acked = False
        proc.batch_id = None
        proc.is_rebooting = False
        proc.reboot_grace_entered_at = None
        proc.commit_sent_at = None
        proc.next_retry_at = None
        proc.progress_samples.clear()
        # Note: retry_count is intentionally NOT modified.

    def _node_id_for_mac(self, device_mac: str) -> str | None:
        """Resolve a device MAC to the node_id that addresses it.

        The coordinator's _active_rollouts dict keys devices by node_id,
        but the node-status observer delivers MAC. Prefer the O(1) NodeRegistry
        lookup (shared with the alarm observer via NodeIndex) and fall back
        to walking the store when the registry has no NodeIndex attached
        (tests) or when the lookup returns None / raises.
        """
        if self._node_registry is not None:
            try:
                node_id = self._node_registry.node_for_mac(device_mac)
                if node_id is not None:
                    return node_id
            except Exception:
                log.exception("Error resolving node_id for MAC %s via node_registry", device_mac)
        if self._store is None:
            return None
        try:
            from src.core.devices.records import NodeConfig

            for config in self._store.get_all(NodeConfig):
                if config.device_id == device_mac:
                    return config.node_id
        except Exception:
            log.exception("Error resolving node_id for MAC %s", device_mac)
        return None

    def get_active_firmware_targets(self) -> list[dict[str, str]]:
        """Return firmware_targets dicts from all non-terminal rollouts.

        Used by the delete endpoint to check if firmware is in use.
        """
        return [
            dict(rollout.firmware_targets)
            for rollout in self._active_rollouts.values()
            if rollout.status not in FINISHED_ROLLOUT_STATUSES
        ]

    def get_active_replaced_versions(self) -> list[tuple[str, str]]:
        """(processor, version) each non-terminal rollout's nodes ran when it began.

        Used by the delete endpoint: a node that rejects the new core fetches the
        one it replaced back from the gateway, so that image stays while the
        rollout is open.
        """
        replaced: set[tuple[str, str]] = set()
        for rollout in self._active_rollouts.values():
            if rollout.status in FINISHED_ROLLOUT_STATUSES:
                continue
            for device in rollout.devices.values():
                for proc in device.processors.values():
                    if proc.processor != "app" and proc.from_version:
                        replaced.add((proc.processor, proc.from_version))
        return sorted(replaced)

    def get_active_node_ids(self) -> set[str]:
        """Node IDs managed by any non-terminal rollout (active/paused/pending).

        Mirrors get_active_firmware_targets. Used by the external-firmware-activity
        query to exclude rollout-managed devices so they are not double-listed.
        """
        ids: set[str] = set()
        for rollout in self._active_rollouts.values():
            if rollout.status not in FINISHED_ROLLOUT_STATUSES:
                ids.update(rollout.devices.keys())  # keys are node_ids
        return ids

    # ============================================================================
    # Commands and queries
    # ============================================================================

    def _audit(
        self,
        rollout_id: str,
        event_type: str,
        actor: str = "api",
        details: dict[str, Any] | None = None,
    ) -> None:
        """Record an audit event in the in-memory event log (no flash writes)."""
        self._event_log.record(job_id=rollout_id, event_type=event_type, actor=actor, details=details)

    async def create_rollout(
        self,
        node_ids: list[str],
        firmware_targets: dict[str, str],
        stage_percentages: list[int],
        auto_advance_stages: bool,  # noqa: FBT001
        auto_pause_threshold: int | None,
        created_by: str,
        scheduled_for: datetime | None = None,
        trigger_timeout_sec: int = 30,
        stall_timeout_sec: int = DEFAULT_ROLLOUT_STALL_TIMEOUT_SEC,
        max_retries: int = 3,
        max_concurrent: int = DEFAULT_ROLLOUT_MAX_CONCURRENT,
        soak_time_minutes: int = 0,
        min_success_rate: int | None = None,
        arm_timeout_sec: int = DEFAULT_ROLLOUT_ARM_TIMEOUT_SEC,
    ) -> dict[str, Any]:
        """Create a new firmware rollout."""
        return self._create_rollout(
            node_ids,
            firmware_targets,
            stage_percentages,
            auto_advance_stages,
            auto_pause_threshold,
            created_by,
            scheduled_for,
            trigger_timeout_sec,
            stall_timeout_sec,
            max_retries,
            max_concurrent,
            soak_time_minutes,
            min_success_rate,
            arm_timeout_sec=arm_timeout_sec,
        )

    def start_rollout(
        self,
        rollout_id: str,
        node_ids: list[str],
        firmware_targets: dict[str, str],
        stage_percentages: list[int],
        auto_advance_stages: bool,  # noqa: FBT001
        auto_pause_threshold: int | None,
        created_by: str,
        scheduled_for: datetime | None = None,
        trigger_timeout_sec: int = 30,
        stall_timeout_sec: int = DEFAULT_ROLLOUT_STALL_TIMEOUT_SEC,
        max_retries: int = 3,
        max_concurrent: int = DEFAULT_ROLLOUT_MAX_CONCURRENT,
        soak_time_minutes: int = 0,
        min_success_rate: int | None = None,
        arm_timeout_sec: int = DEFAULT_ROLLOUT_ARM_TIMEOUT_SEC,
    ) -> None:
        """Synchronous entry point for RolloutHandler. Creates rollout in-memory and DB."""
        result = self._create_rollout(
            node_ids,
            firmware_targets,
            stage_percentages,
            auto_advance_stages,
            auto_pause_threshold,
            created_by,
            scheduled_for,
            trigger_timeout_sec,
            stall_timeout_sec,
            max_retries,
            max_concurrent,
            soak_time_minutes,
            min_success_rate,
            arm_timeout_sec=arm_timeout_sec,
            rollout_id=rollout_id,
        )
        if result.get("status") == "error":
            raise ValueError(result["message"])

    def _create_rollout(
        self,
        node_ids: list[str],
        firmware_targets: dict[str, str],
        stage_percentages: list[int],
        auto_advance_stages: bool,  # noqa: FBT001
        auto_pause_threshold: int | None,
        created_by: str,
        scheduled_for: datetime | None = None,
        trigger_timeout_sec: int = 30,
        stall_timeout_sec: int = DEFAULT_ROLLOUT_STALL_TIMEOUT_SEC,
        max_retries: int = 3,
        max_concurrent: int = DEFAULT_ROLLOUT_MAX_CONCURRENT,
        soak_time_minutes: int = 0,
        min_success_rate: int | None = None,
        arm_timeout_sec: int = DEFAULT_ROLLOUT_ARM_TIMEOUT_SEC,
        rollout_id: str | None = None,
    ) -> dict[str, Any]:
        """Create a new firmware rollout.

        Args:
            node_ids: List of node IDs to include
            firmware_targets: Dict of processor -> target version
            stage_percentages: List of cumulative percentages (e.g., [10, 50, 100])
            auto_advance_stages: Whether to auto-advance stages on completion
            auto_pause_threshold: Failure rate percentage to auto-pause (0-100)
            created_by: Username creating the rollout
            scheduled_for: Optional datetime to start rollout (None = immediate)
            trigger_timeout_sec: Timeout for first progress after trigger (seconds)
            stall_timeout_sec: Timeout for stalled progress (seconds)
            max_retries: Maximum retry attempts for failed/timed-out processors
            max_concurrent: Maximum concurrent device updates
            soak_time_minutes: Minutes to soak between stages (0 = disabled)
            min_success_rate: Minimum success rate percentage to advance (None = disabled)
            arm_timeout_sec: Max seconds to wait for all nodes' main SoCs to arm before commit
            rollout_id: The id to give it; None makes one

        Returns:
            Dict with status and rollout_id or error message
        """
        # Validate inputs
        if not node_ids:
            return {"status": "error", "message": "Must specify at least one node"}

        if not firmware_targets:
            return {
                "status": "error",
                "message": "Must specify at least one firmware target",
            }

        try:
            firmware_targets = api_methods.normalize_firmware_targets(firmware_targets)
        except ValueError as exc:
            return {"status": "error", "message": str(exc)}

        if "app" in firmware_targets:
            refusal = api_methods.check_app_target(
                node_ids,
                firmware_targets["app"],
                firmware_provider=self._firmware_provider,
                node_adapter=self._node_adapter,
                node_registry=self._node_registry,
            )
            if refusal is not None:
                return {"status": "error", "message": refusal}

        held = self.held_elsewhere(node_ids)
        if held:
            return {
                "status": "error",
                "message": f"Enrolled in a running or paused multicast campaign (stop it first): {', '.join(held)}",
            }

        if not stage_percentages or stage_percentages[-1] != 100:
            return {
                "status": "error",
                "message": "Stage percentages must end with 100",
            }

        # Generate rollout ID (or use caller-provided ID for CommandService integration)
        rollout_id = rollout_id or f"rollout-{uuid.uuid4().hex[:12]}"

        # Create stages
        stages = [
            StageState(stage_number=i, target_percentage=percentage) for i, percentage in enumerate(stage_percentages)
        ]

        # Create device states
        devices = {}
        for node_id in node_ids:
            device_state = create_device_state(
                node_id=node_id,
                firmware_targets=firmware_targets,
                stage_number=0,
                node_adapter=self._node_adapter,
                node_registry=self._node_registry,
            )
            devices[node_id] = device_state

        # Assign devices to stages
        assign_devices_to_stages(
            devices=devices,
            stages=stages,
            stage_percentages=stage_percentages,
        )

        # Strip empty stages (e.g. 1 device with [5, 25, 100] → single stage)
        stages, stage_percentages = strip_empty_stages_from_rollout(
            stages,
            devices,
            stage_percentages,
        )

        # Create rollout state
        current_time = now()
        initial_status = RolloutStatus.PENDING if scheduled_for else RolloutStatus.ACTIVE
        rollout_state = RolloutState(
            rollout_id=rollout_id,
            node_ids=node_ids,
            firmware_targets=firmware_targets,
            stage_percentages=stage_percentages,
            auto_advance_stages=auto_advance_stages,
            auto_pause_threshold=auto_pause_threshold,
            scheduled_for=scheduled_for,
            trigger_timeout_sec=trigger_timeout_sec,
            stall_timeout_sec=stall_timeout_sec,
            max_retries=max_retries,
            max_concurrent=max_concurrent,
            soak_time_minutes=soak_time_minutes,
            min_success_rate=min_success_rate,
            arm_timeout_sec=arm_timeout_sec,
            status=initial_status,
            devices=devices,
            stages=stages,
            created_at=current_time,
            last_update_at=current_time,
            current_stage=0,
            created_by=created_by,
        )

        # Create database record (intent write #1: creation)
        db_rollout = FirmwareRollout(
            rollout_id=rollout_id,
            created_at=current_time,
            created_by=created_by,
            node_ids=node_ids,
            firmware_targets=firmware_targets,
            stage_percentages=stage_percentages,
            auto_advance_stages=auto_advance_stages,
            auto_pause_threshold=auto_pause_threshold,
            scheduled_for=scheduled_for,
            trigger_timeout_sec=trigger_timeout_sec,
            stall_timeout_sec=stall_timeout_sec,
            max_retries=max_retries,
            max_concurrent=max_concurrent,
            soak_time_minutes=soak_time_minutes,
            min_success_rate=min_success_rate,
            arm_timeout_sec=arm_timeout_sec,
            status=initial_status.value,
        )
        self._db.add(db_rollout)

        try:
            self._db.commit()
            self._active_rollouts[rollout_id] = rollout_state
            log.info("Created rollout %s with %d devices, %d stages", rollout_id, len(node_ids), len(stages))
            self._audit(
                rollout_id,
                "rollout_created",
                actor="api",
                details={
                    "node_count": len(node_ids),
                    "firmware_targets": firmware_targets,
                },
            )
        except Exception as e:
            self._db.rollback()
            log.exception("Failed to create rollout")
            return {"status": "error", "message": str(e)}
        return {"status": "success", "rollout_id": rollout_id}

    async def pause_rollout(self, rollout_id: str) -> dict[str, Any]:
        """Pause an active rollout."""
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return {"status": "error", "message": "Rollout not found"}

        if rollout.status != RolloutStatus.ACTIVE:
            return {
                "status": "error",
                "message": f"Cannot pause rollout with status {rollout.status.value}",
            }

        if not api_methods.persist_rollout_status(self._db, rollout_id, RolloutStatus.PAUSED.value):
            return {
                "status": "error",
                "message": "Could not record the pause; the rollout is still active",
            }

        rollout.status = RolloutStatus.PAUSED
        log.info("Paused rollout %s", rollout_id)
        self._audit(rollout_id, "rollout_paused")
        return {"status": "success", "message": "Rollout paused"}

    async def resume_rollout(self, rollout_id: str) -> dict[str, Any]:
        """Resume a paused rollout."""
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return {"status": "error", "message": "Rollout not found"}

        if rollout.status != RolloutStatus.PAUSED:
            return {
                "status": "error",
                "message": f"Cannot resume rollout with status {rollout.status.value}",
            }

        if not api_methods.persist_rollout_status(self._db, rollout_id, RolloutStatus.ACTIVE.value):
            return {
                "status": "error",
                "message": "Could not record the resume; the rollout is still paused",
            }

        rollout.status = RolloutStatus.ACTIVE
        log.info("Resumed rollout %s", rollout_id)
        self._audit(rollout_id, "rollout_resumed")
        return {"status": "success", "message": "Rollout resumed"}

    def cancel_rollout_sync(self, rollout_id: str) -> bool:
        """Cancel a rollout in place: True if cancelled, False if not found or already finished.

        Pending devices are cancelled; devices already updating finish.
        """
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return False
        if rollout.status in FINISHED_ROLLOUT_STATUSES:
            return False

        for device in rollout.devices.values():
            for proc in device.processors.values():
                if proc.status == ProcessorStatus.PENDING:
                    proc.status = ProcessorStatus.CANCELLED
                    proc.error_code = FirmwareErrorCode.CANCELLED.value
                    proc.error_message = "Rollout cancelled by operator"

        rollout.status = RolloutStatus.CANCELLED
        log.info("Cancelled rollout %s", rollout_id)
        self._audit(rollout_id, "rollout_cancelled")
        self._finalize_rollout(rollout)
        return True

    async def cancel_rollout(self, rollout_id: str) -> dict[str, Any]:
        """Cancel a rollout. In-progress devices finish; pending devices are cancelled."""
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return {"status": "error", "message": "Rollout not found"}
        if rollout.status in FINISHED_ROLLOUT_STATUSES:
            return {
                "status": "error",
                "message": f"Cannot cancel rollout with status {rollout.status.value}",
            }
        self.cancel_rollout_sync(rollout_id)
        return {"status": "success", "message": "Rollout cancelled"}

    async def approve_next_stage(self, rollout_id: str) -> dict[str, Any]:
        """Approve the next stage in a rollout."""
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return {"status": "error", "message": "Rollout not found"}

        # Check if current stage is complete
        current_stage_obj = rollout.stages[rollout.current_stage]
        if not current_stage_obj.is_complete(rollout.devices):
            return {"status": "error", "message": "Current stage is not complete"}

        # Check if already at last stage
        if rollout.current_stage >= len(rollout.stages) - 1:
            return {"status": "error", "message": "Already at last stage"}

        # Record the release before acting on it, so a restart cannot resume past a
        # gate whose approval was never written down.
        if not api_methods.persist_approved_stage(self._db, rollout_id, rollout.current_stage + 1):
            return {"status": "error", "message": "Failed to record stage approval"}

        # Advance to next stage
        rollout.current_stage += 1
        next_stage = rollout.stages[rollout.current_stage]
        next_stage.approved_at = now()
        self._sync_stage_timestamps(rollout)

        log.info("Approved stage %d for rollout %s", rollout.current_stage, rollout_id)
        self._audit(
            rollout_id,
            "stage_approved",
            details={"stage_number": rollout.current_stage},
        )

        return {
            "status": "success",
            "message": f"Advanced to stage {rollout.current_stage}",
        }

    async def retry_failed_devices(self, rollout_id: str) -> dict[str, Any]:
        """Reset all failed/timed-out devices to PENDING for retry."""
        rollout = self._active_rollouts.get(rollout_id)
        if not rollout:
            return {"status": "error", "message": "Rollout not found"}

        retried = 0
        for device in rollout.devices.values():
            for proc in device.processors.values():
                if proc.status in (ProcessorStatus.FAILED, ProcessorStatus.TIMED_OUT):
                    proc.retry_count = 0  # an operator retry is a fresh start
                    proc.status = ProcessorStatus.PENDING
                    proc.error_code = None
                    proc.error_message = None
                    proc.failure_type = None
                    proc.progress_percent = 0
                    proc.batch_id = None
                    proc.started_at = None
                    proc.completed_at = None
                    proc.last_progress_at = None
                    proc.target_acked = False
                    proc.is_rebooting = False
                    proc.reboot_grace_entered_at = None
                    proc.next_retry_at = None
                    proc.progress_samples.clear()
                    retried += 1

        # If rollout was paused or completed due to failures, reactivate it
        if rollout.status in (RolloutStatus.PAUSED, RolloutStatus.FAILED):
            rollout.status = RolloutStatus.ACTIVE

        log.info("Retried %d failed processors in rollout %s", retried, rollout_id)
        self._audit(
            rollout_id,
            "retry_initiated",
            details={"retried_count": retried},
        )
        return {
            "status": "success",
            "message": f"Retried {retried} processors",
            "retried_count": retried,
        }

    async def get_rollout_status(self, rollout_id: str) -> dict[str, Any] | None:
        """Get detailed status of a rollout."""
        rollout = self._active_rollouts.get(rollout_id)
        if rollout is not None:
            return api_methods.live_status(rollout, self._store)
        entry = self._history_ring.get_by_id(rollout_id)
        if entry:
            return api_methods.history_entry_status(entry, api_methods.finalized_row(self._db, rollout_id))
        # Not in this process's ring: look for the retained row. This is the
        # path every finished rollout takes after a restart.
        row = next((r for r in api_methods.finalized_rows(self._db) if r.rollout_id == rollout_id), None)
        if row is None:
            return None
        return api_methods.finalized_row_status(row)

    async def list_rollouts(self) -> list[dict[str, Any]]:
        """List active rollouts (in-memory) plus finalized rollouts (history ring, then retained rows)."""
        summaries = [api_methods.live_summary(rollout) for rollout in self._active_rollouts.values()]
        summaries.extend(api_methods.history_summary(entry) for entry in self._history_ring.get_all())

        # Retained terminal rows, minus anything the ring already reported. The
        # ring is this process's memory; the table is the record that survives a
        # restart, so after a deploy it is the only tier with anything in it.
        seen = {summary["rollout_id"] for summary in summaries}
        summaries.extend(
            api_methods.finalized_summary(status)
            for status in (api_methods.finalized_row_status(row) for row in api_methods.finalized_rows(self._db))
            if status["rollout_id"] not in seen
        )
        return summaries

    async def create_rollback(self, rollout_id: str) -> dict[str, Any]:
        """Return info needed to create a rollback rollout for completed devices.

        Live path (rollout still in memory): see ``rollout_api_methods.rollback_from_live``.

        Pruned path: the history entry records how many devices completed but
        not their pre-update versions, so the answer is the device list with no
        firmware targets and ``from_version_available=False``, and the wizard
        asks the operator to choose the versions.
        """
        rollout = self._active_rollouts.get(rollout_id)
        if rollout is not None:
            result = api_methods.rollback_from_live(rollout)
        else:
            entry = self._history_ring.get_by_id(rollout_id)
            if not entry:
                return {"status": "error", "message": "Rollout not found"}
            result = api_methods.rollback_from_history(entry)
        if result["status"] == "success":
            self._audit(
                rollout_id,
                "rollback_initiated",
                details={
                    "device_count": len(result["rollback_node_ids"]),
                    "from_version_available": result["from_version_available"],
                },
            )
        return result

    async def get_rollout_events(self, rollout_id: str) -> list[AuditEventResponse]:
        """Get audit events for a rollout, ordered chronologically."""
        return [
            AuditEventResponse(
                id=event.id,
                rollout_id=event.job_id,
                event_type=event.event_type,
                actor=event.actor,
                timestamp=event.timestamp,
                details=event.details,
            )
            for event in self._event_log.get_events(rollout_id)
        ]
