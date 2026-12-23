# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Alarm manager: lifecycle management, registry, and config cache.

Manages runtime alarm state. No HTTP concerns.
"""

from __future__ import annotations

import logging
from datetime import datetime, timedelta
from functools import partial
from typing import TYPE_CHECKING, Any, Optional, cast

from src.core.alarms.boards import board_for, uses_threshold_rules
from src.core.alarms.gateway_derived import is_gateway_derived_alarm
from src.core.alarms.use_cases.alarm_domain import (
    OFFLINE_ALARM_ID,
    AlarmBitmasks,
    AlarmEvent,
    AlarmMessageFormatter,
    AlarmState,
    EnrichedAlarmData,
    calculate_alarm_duration_seconds,
    calculate_duration_seconds,
    classify_alarm_severity,
    classify_alarm_severity_from_state,
    classify_alarm_type,
    compute_alarm_status,
    compute_alarm_status_from_dict,
    compute_severity_key,
    count_annunciated,
    enrich_alarm_event,
    format_alarm_duration,
    format_node_alarm_message,
    get_alarm_bitmasks,
    get_merged_alarm_history,
    is_alarm_stale,
    should_alarm_clear,
    should_alarm_trigger,
    should_clear_offline_alarm,
    should_include_in_unack_count,
    should_trigger_offline_alarm,
)
from src.core.shared.clock import now
from src.core.shared.ring_buffer import RingBuffer
from src.mesh.features_desc import NODE_SET

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping, Sequence

    from src.core.alarms.threshold_source import AlarmThresholdSource

__all__ = [
    "AlarmBitmasks",
    "AlarmConfigCache",
    "AlarmEvent",
    "AlarmManager",
    "AlarmMessageFormatter",
    "AlarmRegistry",
    "AlarmState",
    "EnrichedAlarmData",
    "calculate_alarm_duration_seconds",
    "calculate_duration_seconds",
    "classify_alarm_severity",
    "classify_alarm_severity_from_state",
    "classify_alarm_type",
    "compute_alarm_status",
    "compute_alarm_status_from_dict",
    "compute_severity_key",
    "enrich_alarm_event",
    "format_alarm_duration",
    "get_alarm_bitmasks",
    "get_merged_alarm_history",
    "is_alarm_stale",
    "should_alarm_clear",
    "should_alarm_trigger",
    "should_clear_offline_alarm",
    "should_include_in_unack_count",
    "should_trigger_offline_alarm",
]

log = logging.getLogger(__name__)


# =============================================================================
# AlarmConfigCache
# =============================================================================


class AlarmConfigCache:
    """In-memory cache of each device's compiled alarm thresholds.

    Internal state:
        _thresholds: (node_id, alarm_id) → threshold_config

    The thresholds are written by the threshold source a pack builds
    (``src.core.alarms.threshold_source``), which also names each device's
    channels and may say how its thresholds are evaluated and shown
    (``AlarmThresholdRules``); without one the cache holds none, and each
    rule is the generic one.
    """

    def __init__(self) -> None:
        self._thresholds: dict[tuple[str, int], dict[str, Any]] = {}
        self._source: AlarmThresholdSource | None = None

    # --- Source ---

    @property
    def source(self) -> AlarmThresholdSource | None:
        """The threshold source a pack built, or None when no composed pack builds one."""
        return self._source

    def attach_source(self, source: AlarmThresholdSource | None) -> None:
        """Ask ``source`` for channel names and device descriptions from now on."""
        self._source = source

    def channel_name(self, node_id: str, channel: int) -> str | None:
        """The name the device gives a channel, or None (its generic name) without a source."""
        return None if self._source is None else self._source.channel_name(node_id, channel)

    def describe(self, node_id: str) -> dict[str, Any]:
        """What the source knows of the device, for the alarm diagnostics; empty without a source."""
        return {} if self._source is None else dict(self._source.describe(node_id))

    # --- Rules (the source's when it has them, else the generic ones) ---

    def _rule(self, name: str) -> Any:
        return None if self._source is None else getattr(self._source, name, None)

    def message_formatter(self) -> Callable[..., str] | None:
        """The source's alarm wording (``alarm_message``), or None for the generic one."""
        return cast("Callable[..., str] | None", self._rule("alarm_message"))

    def alarm_value(self, threshold: Mapping[str, Any], readings: Sequence[Any]) -> Any:
        """The value an active alarm on ``threshold`` takes from the live readings; None leaves it.

        Generic: the reading on the threshold's channel, unless it is None.
        """
        rule = self._rule("alarm_value")
        if rule is not None:
            return rule(threshold, readings)
        return readings[threshold["channel"]]

    def alarm_record(self, node_id: str, threshold: Mapping[str, Any] | None) -> dict[str, Any]:
        """The fields the source records on an alarm when it is raised; none without the rule."""
        rule = self._rule("alarm_record")
        return {} if rule is None else dict(rule(node_id, threshold))

    def alarm_detail(
        self,
        threshold: Mapping[str, Any] | None,
        record: Mapping[str, Any],
        readings: Sequence[Any] | None,
    ) -> dict[str, Any]:
        """The fields the source adds to an alarm's detail; none without the rule."""
        rule = self._rule("alarm_detail")
        return {} if rule is None else dict(rule(threshold, record, readings))

    # --- Threshold operations ---

    def set_threshold(self, node_id: str, alarm_id: int, config: dict[str, Any]) -> None:
        """StorePort a threshold config."""
        self._thresholds[(node_id, alarm_id)] = config

    def get_threshold(self, node_id: str, alarm_id: int) -> dict[str, Any] | None:
        """Retrieve a threshold config."""
        return self._thresholds.get((node_id, alarm_id))

    def set_thresholds_for_node(self, node_id: str, configs: list[dict[str, Any]]) -> None:
        """Replace all threshold configs for a node."""
        keys_to_remove = [k for k in self._thresholds if k[0] == node_id]
        for key in keys_to_remove:
            del self._thresholds[key]

        for config in configs:
            alarm_id = config["alarm_id"]
            self._thresholds[(node_id, alarm_id)] = config

    def get_thresholds_for_node(self, node_id: str) -> list[dict[str, Any]]:
        """Return all threshold configs for a node."""
        return [v for k, v in self._thresholds.items() if k[0] == node_id]

    # --- Clear operations ---

    def clear_node(self, node_id: str) -> None:
        """Clear a node's thresholds."""
        keys_to_remove = [k for k in self._thresholds if k[0] == node_id]
        for key in keys_to_remove:
            del self._thresholds[key]

    def clear_all(self) -> None:
        """Clear every node's thresholds."""
        self._thresholds.clear()


# =============================================================================
# AlarmManager
# =============================================================================


class AlarmManager:
    """Manages alarm lifecycle for a single node.

    Each Node instance has one AlarmManager that tracks:
    - Active alarms (composite key: node_id, alarm_id)
    - Alarm history (archived alarms with RTN + ACK)
    - Peak value tracking during alarm lifecycle
    """

    def __init__(
        self,
        history_duration_hours: int,
        config_cache: Any = None,
    ) -> None:
        # Keyed by (node_id, feature_set, alarm_id) — the feature_set
        # discriminator is required because alarm_ids collide across boards on
        # one node (bit 0 of one board and slot 0 of another). alarm_id stays
        # the raw firmware bit so the ack-mask math (1 << alarm_id) stays truthful.
        self.active_alarms: dict[tuple[str, str, int], AlarmState] = {}
        self.alarms_by_id: dict[str, AlarmState] = {}
        self.max_history_size = 200
        self.alarm_history: RingBuffer[dict[str, Any]] = RingBuffer(self.max_history_size)
        self.history_duration = timedelta(hours=history_duration_hours)
        self.config_cache = config_cache

        self._recently_acked: dict[tuple[str, str, int], datetime] = {}
        self._ack_suppression_seconds = 30

        # Notified on every alarm transition — see set_change_listener.
        self._on_change: Any = None
        # Server-side subscribers to every transition — see
        # add_transition_listener.
        self._transition_listeners: list[Callable[[str, AlarmState], None]] = []

    def add_transition_listener(self, listener: Callable[[str, AlarmState], None]) -> None:
        """Subscribe to every alarm transition this manager makes.

        Called synchronously with ``(event_type, alarm)``: the event type is
        ``alarm_triggered``, ``alarm_cleared`` or ``alarm_acknowledged``, and
        ``alarm`` is the live ``AlarmState``, still present in ``alarms_by_id``
        (a cleared alarm is archived only after its listeners have run).

        This is how the server's own consumers -- cloud alarm telemetry among
        them -- learn of a transition. A listener that raises is logged at ERROR with its
        traceback; it never stops the transition or the listeners after it.
        Listeners run in the order they were added, and adding one twice has
        no effect.
        """
        if listener not in self._transition_listeners:
            self._transition_listeners.append(listener)

    def set_change_listener(self, listener: Any) -> None:
        """Register a callback fired on every alarm transition.

        Called with ``(node_id, device_id)``; ``device_id`` may be None.

        This exists so a maintained read model can invalidate the affected
        device's row. Binding it to the one transition chokepoint rather than to
        each transition site gives a property worth keeping: **no transition
        can change an alarm without invalidating what the next read returns.**
        A transition that skipped it is exactly how a client comes to poll and
        be handed back the state from before the change.

        Set after construction because the registry is built before the read
        models are — it is deliberately optional, and a registry without one
        behaves exactly as it did before.
        """
        self._on_change = listener

    def _publish_alarm_event(self, event_type: str, alarm: AlarmState) -> None:
        """Announce an alarm transition: the change listener, then the transition listeners."""
        if self._on_change is not None:
            try:
                self._on_change(alarm.node_id, alarm.device_id)
            except Exception:
                # A listener that raises must not take out the alarm write path.
                log.exception("Alarm change listener failed for %s", alarm.node_id)

        self._notify_transition_listeners(event_type, alarm)

    def _notify_transition_listeners(self, event_type: str, alarm: AlarmState) -> None:
        # Each listener on its own: one that raises costs neither the alarm nor
        # the listeners after it, and is logged with its traceback rather than
        # dropped, because a consumer that stops hearing transitions stops
        # telling the cloud about alarms.
        for listener in self._transition_listeners:
            try:
                listener(event_type, alarm)
            except Exception:
                log.exception(
                    "Alarm transition listener %r failed on %s for %s", listener, event_type, alarm.node_id
                )

    def record_ack(self, node_id: str, feature_set: str, alarm_id: int) -> None:
        """Record that an alarm was just acknowledged (optimistic update).

        Keyed per subsystem so an ack on one subsystem's alarm never
        suppresses a colliding alarm_id on another subsystem of the same node.
        """
        key = (node_id, feature_set, alarm_id)
        self._recently_acked[key] = now()

    def _is_recently_acked(self, key: tuple[str, str, int]) -> bool:
        """Check if an alarm key was recently acknowledged (within suppression window)."""
        acked_at = self._recently_acked.get(key)
        if acked_at is None:
            return False
        elapsed = (now() - acked_at).total_seconds()
        if elapsed > self._ack_suppression_seconds:
            del self._recently_acked[key]
            return False
        return True

    def is_alarm_active(self, node_id: str, feature_set: str, alarm_id: int) -> bool:
        """Return True if an active alarm exists for (node_id, feature_set, alarm_id)."""
        return (node_id, feature_set, alarm_id) in self.active_alarms

    def _add_active_alarm(self, alarm: AlarmState) -> None:
        """Add alarm to both active_alarms and alarms_by_id dictionaries."""
        key = (alarm.node_id, alarm.feature_set, alarm.alarm_id)
        self.active_alarms[key] = alarm
        self.alarms_by_id[alarm.id] = alarm

    def _remove_active_alarm(self, alarm: AlarmState) -> None:
        """Remove alarm from both active_alarms and alarms_by_id dictionaries."""
        key = (alarm.node_id, alarm.feature_set, alarm.alarm_id)
        if key in self.active_alarms:
            del self.active_alarms[key]
        if alarm.id in self.alarms_by_id:
            del self.alarms_by_id[alarm.id]

    def _archive_alarm_to_history(self, alarm: AlarmState) -> None:
        """Archive alarm to history before deletion."""
        record = alarm.to_dict()
        if alarm.rtn_at and alarm.started_at:
            record["duration_seconds"] = (alarm.rtn_at - alarm.started_at).total_seconds()
        else:
            record["duration_seconds"] = None
        self.alarm_history.append(record)

    def process_alarm_events(self, events: list[Any]) -> None:
        """Process firmware AlarmEvent domain objects.

        Uses composite key (node_id, alarm_id) for tracking.
        """
        for event in events:
            if not isinstance(event, AlarmEvent):
                continue

            if event.is_active:
                # Threshold enrichment is meaningful only for the board whose
                # alarm ids are the threshold rules. The threshold cache is keyed
                # by (node_id, alarm_id) without feature_set, so without this
                # guard another board's alarm 0 would inherit threshold rule 0
                # just because they share the integer. Every other board's
                # message and alarm_type come from the event, with no
                # threshold or sensor fields.
                if self.config_cache and uses_threshold_rules(event.feature_set):
                    threshold_config = self.config_cache.get_threshold(event.node_id, event.alarm_id)
                    channel_names = partial(self.config_cache.channel_name, event.node_id)
                else:
                    threshold_config = None
                    channel_names = None

                enrichment = enrich_alarm_event(
                    event,
                    threshold_config,
                    channel_names,
                    format_message=self.config_cache.message_formatter() if self.config_cache else None,
                    record=self._record(event.node_id, threshold_config),
                )
                self._handle_active_alarm(event, enrichment, threshold_config)

            elif event.event_type == "alarm_rtn":
                self._handle_rtn_alarm(event)

    def _record(self, node_id: str, threshold_config: Mapping[str, Any] | None) -> dict[str, Any]:
        """The fields the pack's threshold source records on an alarm raised now."""
        return self.config_cache.alarm_record(node_id, threshold_config) if self.config_cache else {}

    def _handle_active_alarm(
        self,
        event: AlarmEvent,
        enrichment: EnrichedAlarmData,
        threshold_config: dict[str, Any] | None,
    ) -> None:
        """Handle an active alarm event (new alarm or re-trigger)."""
        key = (event.node_id, event.feature_set, event.alarm_id)

        alarm_is_retrigger = False
        if key in self.active_alarms:
            existing_alarm = self.active_alarms[key]

            if existing_alarm.returned_to_normal:
                log.info(
                    "Alarm %s re-triggered after RTN. Occurrence count: %d",
                    key,
                    existing_alarm.occurrence_count + 1,
                )
                alarm_is_retrigger = True

                if existing_alarm.rtn_at:
                    existing_alarm.previous_rtn_at = existing_alarm.rtn_at

                existing_alarm.returned_to_normal = False
                existing_alarm.rtn_at = None
                existing_alarm.acknowledged = False
                existing_alarm.acknowledged_at = None
                existing_alarm.acknowledged_by = None
                existing_alarm.occurrence_count += 1
                # NB: the re-trigger's alarm_triggered publish is deferred to the
                # end of the `alarm_is_retrigger` block below — it must fire AFTER
                # current_value / message / trip_value are refreshed, mirroring the
                # new-alarm path which publishes only after construction. Publishing
                # here would broadcast the *previous* occurrence's magnitude, so any
                # synchronous subscriber (the alarm-event telemetry emitter's
                # severity derivation) would classify the re-trip against stale
                # state and never see a genuine warning→critical escalation.
            else:
                log.debug(
                    "Alarm %s triggered but already active. Ignoring duplicate trigger (peaks updated separately).",
                    key,
                )
                return

        # Extract current_value from temperatures using enrichment's sensor_channel
        current_value = None
        if event.temperatures is not None and enrichment.sensor_channel is not None:
            if not isinstance(event.temperatures, list):
                log.error("BUG: temperatures has wrong type for %s", event.node_id)
            else:
                try:
                    current_value = event.temperatures[enrichment.sensor_channel]
                except IndexError:
                    log.warning("Sensor channel %s out of range for %s", enrichment.sensor_channel, event.node_id)

        # Detect sensor errors
        sensor_errors = []
        if event.temperatures is not None and isinstance(event.temperatures, list):
            for idx, temp in enumerate(event.temperatures):
                if temp is None:
                    sensor_errors.append(idx)
                    log.debug(
                        "Sensor error detected: %s channel %d returning NaN (alarm_id=%d)",
                        event.node_id,
                        idx,
                        event.alarm_id,
                    )

        if not event.message and not threshold_config and self.config_cache:
            log.error(
                "CRITICAL: Alarm %d fired for %s but config_cache has no config",
                event.alarm_id,
                event.node_id,
            )

        if alarm_is_retrigger:
            existing_alarm = self.active_alarms[key]
            existing_alarm.message = enrichment.message
            existing_alarm.current_value = current_value
            existing_alarm.trip_value = current_value
            existing_alarm.trip_at = event.timestamp or existing_alarm.trip_at
            existing_alarm.has_sensor_error = enrichment.has_sensor_error
            existing_alarm.sensor_errors = sensor_errors
            # Announce now that the re-trip's live state is in place, so listeners
            # (the alarm-event telemetry emitter among them) see the current
            # magnitude/message and can derive a risen severity as `escalation`.
            self._publish_alarm_event("alarm_triggered", existing_alarm)
        else:
            new_alarm = AlarmState(
                node_id=event.node_id,
                device_id=event.device_id,
                alarm_id=event.alarm_id,
                causality=event.causality,
                feature_set=event.feature_set,
                alarm_type=enrichment.alarm_type,
                message=enrichment.message,
                started_at=event.timestamp,
                sensor_channel=enrichment.sensor_channel,
                sensor_name=enrichment.sensor_name,
                threshold_trip=enrichment.threshold_trip,
                threshold_rtn=enrichment.threshold_rtn,
                threshold_unit=enrichment.threshold_unit,
                current_value=current_value,
                detail=enrichment.detail,
                has_sensor_error=enrichment.has_sensor_error,
                sensor_errors=sensor_errors,
            )
            self._add_active_alarm(new_alarm)
            self._publish_alarm_event("alarm_triggered", new_alarm)

    def _handle_rtn_alarm(self, event: AlarmEvent) -> None:
        """Handle a return-to-normal alarm event."""
        key = (event.node_id, event.feature_set, event.alarm_id)

        if key in self.active_alarms:
            alarm = self.active_alarms[key]

            if alarm.returned_to_normal:
                # Firmware re-reports its rtn bitmask on every poll (~5s), so
                # alarm_rtn events repeat for as long as the bit stays set. Only
                # the ACTIVE→RTN *edge* is a transition: re-publishing
                # alarm_cleared here spammed every synchronous subscriber (the
                # alarm_event emitter put one rtn envelope per poll on
                # the cloud rail), and each repeat also refreshed
                # rtn_at, inflating history's duration_seconds. Keep the
                # acked-alarm janitor as a defensive path (ack normally
                # archives immediately and is only allowed post-RTN).
                if alarm.acknowledged:
                    log.debug("Alarm %s already acknowledged - archiving", key)
                    self._archive_alarm_to_history(alarm)
                    self._remove_active_alarm(alarm)
                return

            alarm.returned_to_normal = True
            alarm.rtn_at = event.timestamp or now()
            self._publish_alarm_event("alarm_cleared", alarm)

            log.debug("Alarm %s RTN - keeping in active_alarms (ACK=%s)", key, alarm.acknowledged)

            if alarm.acknowledged:
                log.debug("Alarm %s already acknowledged - archiving", key)
                self._archive_alarm_to_history(alarm)
                self._remove_active_alarm(alarm)
        else:
            if self._is_recently_acked(key):
                log.debug("RTN event for %s suppressed — recently acknowledged", key)
                return

            log.info("RTN event for %s without prior ACTIVE - creating recovered alarm", key)

            recovered_causality = event.causality or "unknown"
            recovered_alarm_type = classify_alarm_type(
                feature_set=event.feature_set,
                causality=recovered_causality,
                alarm_id=event.alarm_id,
            )

            board = board_for(event.feature_set)
            if event.message:
                recovered_message = event.message
            elif event.feature_set == NODE_SET:
                recovered_message = format_node_alarm_message(event.alarm_id)
            elif board is not None and (message := board.recovered_message(event.alarm_id)) is not None:
                recovered_message = message
            else:
                recovered_message = f"Alarm {event.alarm_id} ({event.feature_set})"

            recovered_alarm = AlarmState(
                node_id=event.node_id,
                device_id=event.device_id,
                alarm_id=event.alarm_id,
                causality=recovered_causality,
                feature_set=event.feature_set,
                alarm_type=recovered_alarm_type,
                message=recovered_message,
                started_at=event.timestamp,
                detail=self._record(event.node_id, None),
            )
            recovered_alarm.returned_to_normal = True
            recovered_alarm.rtn_at = event.timestamp or now()

            self._add_active_alarm(recovered_alarm)

            # A recovered alarm is a transition its listeners have to hear about:
            # the fault came and went inside one poll gap (or across a gateway
            # restart), so no alarm_triggered ever went out. Announce it as
            # alarm_cleared — that is the state the alarm is in — so the device
            # summaries and the cloud rail both learn about it now.
            # Firmware re-reports the RTN bit every poll, but the early return
            # above (existing key already RTN) keeps this to exactly one event.
            self._publish_alarm_event("alarm_cleared", recovered_alarm)

    def reconcile_with_firmware(self, node_id: str, reported: Mapping[str, int]) -> int:
        """Reconcile active alarms against firmware bitmask state.

        ``reported`` holds, for each board whose masks are the whole truth
        about its alarms, the bits it reports on either mask (active | RTN).

        Returns number of alarms auto-archived.
        """
        return self._archive_stale(node_id, lambda alarm: self._firmware_reports_alarm(alarm, reported))

    def reconcile_node_alarms_with_firmware(self, node_id: str, node_alarms_active: int, node_alarms_rtn: int) -> int:
        """Reconcile node alarms against the reported node bitmasks.

        Firmware owns every node bit but the gateway's offline alarm and any
        node alarm a pack derives, so any other node alarm it reports on
        neither mask is stale, including one restored from before the gateway
        stopped synthesizing its own battery alarm, which has nothing left to
        clear it. Kept apart from
        reconcile_with_firmware so a poll that carries only node judges only
        node.

        Returns number of alarms auto-archived.
        """
        node_alarms_known = node_alarms_active | node_alarms_rtn
        return self._archive_stale(
            node_id,
            lambda alarm: (
                alarm.feature_set != NODE_SET
                or alarm.alarm_id == OFFLINE_ALARM_ID
                or is_gateway_derived_alarm(alarm.feature_set, alarm.alarm_id)
                or bool(node_alarms_known & (1 << alarm.alarm_id))
            ),
        )

    def _archive_stale(self, node_id: str, still_reported: Callable[[Any], bool]) -> int:
        """Auto-archive this node's alarms that firmware no longer reports."""
        stale = [
            (key, alarm)
            for key, alarm in self.active_alarms.items()
            if key[0] == node_id and not still_reported(alarm)
        ]

        for key, alarm in stale:
            log.warning("Reconciliation: auto-archiving stale alarm %s — firmware reports cleared", key)
            alarm.returned_to_normal = True
            alarm.rtn_at = now()
            alarm.acknowledge("system:reconciliation")
            self._publish_alarm_event("alarm_cleared", alarm)
            self._archive_alarm_to_history(alarm)
            self._remove_active_alarm(alarm)

        return len(stale)

    def auto_clear_alarm(self, node_id: str, feature_set: str, alarm_id: int, reason: str) -> bool:
        """Auto-clear a synthetic alarm: RTN + acknowledge + archive in one step."""
        key = (node_id, feature_set, alarm_id)
        alarm = self.active_alarms.get(key)
        if alarm is None:
            return False

        alarm.returned_to_normal = True
        alarm.rtn_at = now()
        alarm.acknowledge(reason)
        self._publish_alarm_event("alarm_cleared", alarm)
        self._archive_alarm_to_history(alarm)
        self._remove_active_alarm(alarm)
        return True

    @staticmethod
    def _firmware_reports_alarm(alarm: Any, reported: Mapping[str, int]) -> bool:
        """Check if firmware still reports this alarm on its board's masks.

        An alarm of a board not in ``reported`` is never reconciled away here:
        such a board re-derives its RTN from the per-poll bit-scan, and node
        has reconcile_node_alarms_with_firmware. Each board's alarm is matched
        against its own masks, since one board's bit may share an integer with
        another's. A gateway-derived alarm has no bit on the node, so its
        board's masks never say it cleared.
        """
        if is_gateway_derived_alarm(alarm.feature_set, alarm.alarm_id):
            return True
        mask = reported.get(alarm.feature_set)
        return True if mask is None else bool(mask & (1 << alarm.alarm_id))

    def acknowledge_alarm_by_id(self, node_id: str, alarm_id: str, user_id: Optional[str] = None) -> bool:
        """Acknowledge an alarm by its UUID."""
        alarm = self.alarms_by_id.get(alarm_id)

        if not alarm:
            log.info("Alarm %s not found in active alarms - already acknowledged or archived", alarm_id)
            return False

        if alarm.node_id != node_id:
            log.warning(
                f"Alarm {alarm_id} belongs to node {alarm.node_id}, "
                f"not {node_id}. Rejecting acknowledgment."
            )
            return False

        if not alarm.returned_to_normal:
            log.warning(
                f"Cannot acknowledge alarm {alarm_id} - temperature still elevated. "
                f"Alarms can only be acknowledged after RTN."
            )
            return False

        alarm.acknowledge(user_id)
        self._publish_alarm_event("alarm_acknowledged", alarm)
        self._archive_alarm_to_history(alarm)
        self._remove_active_alarm(alarm)
        self.record_ack(alarm.node_id, alarm.feature_set, alarm.alarm_id)

        return True

    def acknowledge_all_alarms(self, user_id: Optional[str] = None) -> int:
        """Acknowledge all RTN alarms and archive them."""
        to_acknowledge = [
            alarm for alarm in self.active_alarms.values() if alarm.returned_to_normal and not alarm.acknowledged
        ]

        for alarm in to_acknowledge:
            alarm.acknowledge(user_id)
            self._publish_alarm_event("alarm_acknowledged", alarm)
            self._archive_alarm_to_history(alarm)
            self._remove_active_alarm(alarm)
            self.record_ack(alarm.node_id, alarm.feature_set, alarm.alarm_id)

        return len(to_acknowledge)

    def update_active_alarm_peaks(
        self,
        node_id: str,
        temperatures: list[Optional[float]],
        timestamp: Optional[datetime] = None,
    ) -> None:
        """Update peak values for all active alarms on this node."""
        if not temperatures:
            return

        timestamp = timestamp or now()

        for (wp_id, _feature_set, alarm_id), alarm in self.active_alarms.items():
            if wp_id != node_id:
                continue

            # Skip RTN alarms and other boards' alarms in one check. Peak
            # tracking from the readings is only meaningful for the threshold
            # rules' alarms; without the gate a device reporting another board
            # too could overwrite that board's alarm's current_value with a
            # reading from a coincidental threshold rule.
            if alarm.returned_to_normal or not uses_threshold_rules(alarm.feature_set):
                continue

            if not self.config_cache:
                continue

            threshold_config = self.config_cache.get_threshold(node_id, alarm_id)
            if not threshold_config:
                continue

            sensor_channel = threshold_config.get("channel")
            if sensor_channel is None or sensor_channel >= len(temperatures):
                continue

            value = self.config_cache.alarm_value(threshold_config, temperatures)
            if value is not None:
                alarm.current_value = value

    def get_alarm_counts(self, node_id: str) -> dict[str, Any]:
        """Get alarm counts for a specific node."""
        active_unack = 0
        active_ack = 0
        rtn_count = 0

        mine = [alarm for (wp_id, _feature_set, _alarm_id), alarm in self.active_alarms.items() if wp_id == node_id]
        for alarm in mine:
            if alarm.returned_to_normal:
                rtn_count += 1
            elif alarm.acknowledged:
                active_ack += 1
            else:
                active_unack += 1

        # Two numbers, two questions. `annunciated` asks the shared rule how
        # many of these demand attention right now. `total` is the size of the
        # registry slice the buckets partition -- rtn wins its bucket, so the
        # three always sum to it. Serving the annunciated count under the name
        # `total` briefly made one word answer two questions across the API
        # (a node read back rtn=2, total=0); the fleet counts endpoint's
        # `total` already meant everything-on-record, and now this one does too.
        return {
            "active_unacknowledged": active_unack,
            "active_acknowledged": active_ack,
            "rtn": rtn_count,
            "total": active_unack + active_ack + rtn_count,
            "annunciated": count_annunciated(mine),
        }


# =============================================================================
# AlarmRegistry
# =============================================================================


class AlarmRegistry:
    """Per-node AlarmManager registry.

    Holds one AlarmManager per node_id. Flat registry replaces
    reaching through NodeManager -> Node -> alarm_manager.
    """

    def __init__(
        self,
        history_duration_hours: int = 24,
        config_cache: Any = None,
    ) -> None:
        self._managers: dict[str, AlarmManager] = {}
        self._history_duration_hours = history_duration_hours
        self._config_cache = config_cache
        self._on_change: Any = None
        self._transition_listeners: list[Callable[[str, AlarmState], None]] = []

    def add_transition_listener(self, listener: Callable[[str, AlarmState], None]) -> None:
        """Subscribe to every alarm transition on every node.

        Remembered as well as applied, for the same reason as the change
        listener: managers are created on first use, so a listener given only
        to the managers that exist now would miss every node that raises its first
        alarm after startup. See ``AlarmManager.add_transition_listener``.
        """
        if listener not in self._transition_listeners:
            self._transition_listeners.append(listener)
        for manager in self._managers.values():
            manager.add_transition_listener(listener)

    def transition_listeners(self) -> tuple[Callable[[str, AlarmState], None], ...]:
        """The listeners every manager, present and future, is given."""
        return tuple(self._transition_listeners)

    def set_change_listener(self, listener: Any) -> None:
        """Register one alarm-transition listener across the whole registry.

        Managers are per-node and created lazily, so the listener has to be
        remembered as well as applied: it reaches the managers that exist now,
        and every one created or registered later. Without the second half a
        node that raised its first alarm after startup would silently have
        no listener — which is every node, since managers are created on
        first use.

        See ``AlarmManager.set_change_listener`` for what it is for.
        """
        self._on_change = listener
        for manager in self._managers.values():
            manager.set_change_listener(listener)

    def get(self, node_id: str) -> AlarmManager | None:
        """Return the AlarmManager for a node, or None if not registered."""
        return self._managers.get(node_id)

    def get_or_create(self, node_id: str) -> AlarmManager:
        """Return existing AlarmManager or create a new one for the node."""
        if node_id not in self._managers:
            manager = AlarmManager(
                history_duration_hours=self._history_duration_hours,
                config_cache=self._config_cache,
            )
            if self._on_change is not None:
                manager.set_change_listener(self._on_change)
            for listener in self._transition_listeners:
                manager.add_transition_listener(listener)
            self._managers[node_id] = manager
        return self._managers[node_id]

    def register(self, node_id: str, alarm_manager: AlarmManager) -> None:
        """Register an existing AlarmManager (used during transitional hydration)."""
        if self._on_change is not None:
            alarm_manager.set_change_listener(self._on_change)
        for listener in self._transition_listeners:
            alarm_manager.add_transition_listener(listener)
        self._managers[node_id] = alarm_manager

    def remove(self, node_id: str) -> bool:
        """Remove the AlarmManager for a node. Returns True if it existed."""
        return self._managers.pop(node_id, None) is not None

    def all_managers(self) -> dict[str, AlarmManager]:
        """Return the full dict of node_id -> AlarmManager."""
        return self._managers

    def count_active_alarms(self) -> int:
        """Return total active alarm count across all nodes."""
        return sum(len(m.active_alarms) for m in self._managers.values())

    def get_alarm_counts(self, node_id: str) -> dict[str, Any]:
        """Return alarm counts for a specific node."""
        mgr = self._managers.get(node_id)
        if not mgr:
            return {
                "active_unacknowledged": 0,
                "active_acknowledged": 0,
                "rtn": 0,
                "total": 0,
                "annunciated": 0,
            }
        return mgr.get_alarm_counts(node_id)
