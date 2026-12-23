# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Alarm domain: entities, constants, and pure business rules.

No I/O, no external dependencies beyond standard library.
All functions are pure and trivially testable without mocks.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass, field
from datetime import UTC, datetime
from typing import TYPE_CHECKING, Any, NamedTuple, Optional

from src.core.alarms.catalog import DEFAULT_ALARM_CATALOG
from src.core.alarms.critical_types import CRITICAL_ALARM_TYPES, is_critical_alarm_type
from src.core.alarms.entities.alarm_events import AlarmEvent
from src.core.alarms.entities.alarm_state import AlarmState
from src.core.alarms.learned_alarms import APP_ALARM_TYPE, LEARNED_ALARMS
from src.core.devices.rules.status_rules import (
    compute_node_status as _compute_status_from_counts,
)
from src.mesh.features_desc import NODE_ALARM_ENUM, NODE_SET

if TYPE_CHECKING:
    from collections.abc import Callable, Iterable, Mapping

log = logging.getLogger(__name__)

__all__ = [
    "ALARM_HISTORY_DURATION_HOURS",
    "ALARM_HISTORY_MAX_SIZE",
    "CRITICAL_ALARM_TYPES",
    "DEFAULT_ALARM_CATALOG",
    "NODE_ALARM_COUNT",
    "NODE_ALARM_MESSAGES",
    "NODE_ALARM_TYPE_MAP",
    "OFFLINE_ALARM_ID",
    "AlarmBitmasks",
    "AlarmEvent",
    "AlarmMessageFormatter",
    "AlarmState",
    "EnrichedAlarmData",
    "calculate_alarm_duration_seconds",
    "calculate_duration_seconds",
    "channel_display_name",
    "classify_alarm_severity",
    "classify_alarm_severity_from_state",
    "classify_alarm_type",
    "compute_alarm_status",
    "compute_alarm_status_from_dict",
    "compute_node_status",
    "compute_severity_key",
    "count_annunciated",
    "enrich_alarm_event",
    "format_alarm_duration",
    "format_node_alarm_message",
    "get_alarm_bitmasks",
    "get_merged_alarm_history",
    "is_alarm_stale",
    "is_annunciated",
    "is_annunciated_alarm",
    "merged_alarm_records",
    "should_alarm_clear",
    "should_alarm_trigger",
    "should_clear_offline_alarm",
    "should_include_in_unack_count",
    "should_trigger_offline_alarm",
]

# =============================================================================
# Constants
# =============================================================================

# Alarm History
ALARM_HISTORY_DURATION_HOURS = 72  # Default: 3 days
ALARM_HISTORY_MAX_SIZE = 200  # Max records per node

# Synthetic Alarm ID (reserved node slot for the gateway-generated alarm).
# Every other node bit is firmware's (NODE_ALARM_ENUM).
OFFLINE_ALARM_ID = 63

# The node id of the gateway's site alarms: alarms about the whole site
# rather than one device, such as a pack holding every device at once. No
# node and no NodeConfig has it. Each site alarm counts toward the site,
# reaches the cloud as an alarm_event like any other, and is in the gateway's
# alarm list and counts at fleet scope (never under a device kind or role).
SITE_NODE_ID = "site"

# Node alarm ID → AlarmType mapping (from NODE_ALARM_ENUM in features_desc.py).
#
# The node set is core vocabulary — every product's node carries it — so its catalog
# lives here beside the synthetic offline id rather than in a board catalog.
#
# NODE_ALM_LOWBATT is firmware's battery-low judgement: a resting vBat below
# lowbatt_enter_v, or the gauge at or below its SoC threshold, whichever comes
# first; it clears only when both agree the pack has recovered. The gateway
# reports that bit and does not re-derive the alarm from batSoc: the gauge can
# sit at 100 % on a pack resting below the lockout floor, and a SoC-only copy
# stays silent through exactly the case the voltage leg exists to catch.
#
# Bits 1-3 are the battery-visibility alarms of a unit whose own controller
# does not raise them; a pack's board that does gives them the same types.
NODE_ALARM_TYPE_MAP: dict[int, str] = {
    0: "low_battery",  # NODE_ALM_LOWBATT
    1: "sensor_failure",  # NODE_ALM_COPROC_LINK
    2: "low_battery",  # NODE_ALM_NO_CHARGE
    3: "bus_fault",  # NODE_ALM_PACK_DEAD
}
NODE_ALARM_MESSAGES: dict[int, str] = {
    0: "Battery low",
    1: "The coprocessor is not answering: no battery telemetry, battery protections cannot see the pack",
    2: "No charge accepted in a full charge window while the pack was not full",
    3: "Fitted pack reads below the battery-absent threshold: pack destroyed, protections held",
}
NODE_ALARM_COUNT = len(NODE_ALARM_ENUM.values)

# The handler scans every node bit, so every bit needs a type and a message,
# and none may claim the gateway's synthetic offline id. Checked at import, the
# way a pack checks its own boards' catalogs.
_missing_node_alarms = {ev.value for ev in NODE_ALARM_ENUM.values} - (
    NODE_ALARM_TYPE_MAP.keys() & NODE_ALARM_MESSAGES.keys()
)
if _missing_node_alarms:
    raise RuntimeError(
        f"NODE_ALARM_TYPE_MAP/NODE_ALARM_MESSAGES are missing alarm ids {sorted(_missing_node_alarms)} "
        "present in NODE_ALARM_ENUM — add them when extending the enum."
    )
if OFFLINE_ALARM_ID in {ev.value for ev in NODE_ALARM_ENUM.values}:
    raise RuntimeError(f"NODE_ALARM_ENUM claims bit {OFFLINE_ALARM_ID}, reserved for the gateway's offline alarm.")

# The application's failure alarm (TheoryOfOps.md 5.8): the gateway's own,
# raised when a node's app.crashCnt rises (app_failure_alarm_handler.py). The
# app set carries no alarm bits and no alarms_ack, so the id is the gateway's
# and acknowledging it writes nothing to the node. Framework vocabulary: every
# current-firmware node carries app.
APP_FAILURE_ALARM_ID = 0
# The safe hold (app.sta HOLD): the gateway's too, a condition rather than an
# event, active while the node runs its hold in place of the application
# (app_hold_alarm_handler.py). Its type is app_failure, as the set's.
APP_HOLD_ALARM_ID = 1


# =============================================================================
# Domain Entities  (AlarmState, AlarmEvent imported above)
# =============================================================================


class AlarmBitmasks(NamedTuple):
    """Firmware alarm bitmasks for 64 alarm slots (0-63).

    Each bitmask is a uint64 where bit N corresponds to alarm_id N.
    """

    active: int
    trip: int
    rate: int
    rtn: int


@dataclass(frozen=True, slots=True)
class EnrichedAlarmData:
    """Computed enrichment for an alarm event.

    All fields are derived from the alarm event, its threshold config and
    the device's channel names — no I/O performed during construction.
    ``detail`` holds the fields a pack's source records (``alarm_record``).
    """

    alarm_type: str
    message: str
    sensor_channel: int | None
    sensor_name: str | None
    threshold_trip: float | None
    threshold_rtn: float | None
    has_sensor_error: bool
    detail: Mapping[str, Any] = field(default_factory=dict)
    threshold_unit: str | None = None


# =============================================================================
# Bitmask Helpers
# =============================================================================


def get_alarm_bitmasks(data: Mapping[str, Any]) -> AlarmBitmasks:
    """Get firmware alarm bitmasks for all 64 alarm slots.

    Args:
        data: Raw feature set data dictionary of one board
    """
    return AlarmBitmasks(
        active=data.get("alarms_active", 0),
        trip=data.get("alarms_trip", 0),
        rate=data.get("alarms_rate", 0),
        rtn=data.get("alarms_rtn", 0),
    )


# =============================================================================
# Alarm Classification and Status
# =============================================================================


def classify_alarm_type(
    feature_set: str,
    causality: str,
    alarm_id: int,
) -> str:
    """Classify alarm into AlarmType based on source, causality, and alarm_id.

    Classification rules (evaluated in order):
    1. sensor_error causality -> sensor_failure
    2. app feature_set -> app_failure (the gateway's, from app.crashCnt);
       node feature_set -> offline for the synthetic id, else NODE_ALARM_TYPE_MAP
    3. any registered board catalog -> per-ID type via the alarm catalog, which
       applies that board's default (a board with no default lets an unmapped
       id fall through)
    4. Everything else (unregistered board, or an unmapped id with no board
       default) -> high_temperature

    The per-board vocab is contributed by ``AlarmCatalogEntry`` registrations
    (``catalog.py``); an unregistered feature set degrades to the terminal
    ``high_temperature`` default rather than raising.
    """
    if causality == "sensor_error":
        return "sensor_failure"

    if feature_set == "app":
        return "app_failure"

    if feature_set == NODE_SET:
        if alarm_id == OFFLINE_ALARM_ID:
            return "offline"
        if alarm_id in NODE_ALARM_TYPE_MAP:
            return NODE_ALARM_TYPE_MAP[alarm_id]
    else:
        catalog_type = DEFAULT_ALARM_CATALOG.type_for(feature_set, alarm_id)
        if catalog_type is not None:
            return catalog_type
        if LEARNED_ALARMS.is_learned(feature_set):
            return APP_ALARM_TYPE

    return "high_temperature"


def compute_alarm_status(*, is_rtn: bool, is_ack: bool) -> str:
    """Compute alarm status string from RTN and ACK flags.

    Returns: "active", "acknowledged", or "rtn"
    """
    if not is_rtn and not is_ack:
        return "active"
    if not is_rtn and is_ack:
        return "acknowledged"
    if is_rtn and not is_ack:
        return "rtn"
    return "acknowledged"


def compute_alarm_status_from_dict(alarm_dict: dict[str, Any]) -> str:
    """Compute alarm status from an alarm dictionary."""
    return compute_alarm_status(
        is_rtn=alarm_dict.get("returned_to_normal", False),
        is_ack=alarm_dict.get("acknowledged", False),
    )


def compute_node_status(
    alarm_counts: dict[str, Any],
    *,
    sensors_all_offline: bool = False,
    setup_incomplete: bool = False,
) -> str:
    """Compute a node status string from alarm counts.

    Thin delegate to ``src.core.devices.rules.status_rules`` — the two were
    byte-identical copies until the all-sensors-failed status extended one of them, at which
    point having two was a latent mirror bug rather than a convenience. This
    name is kept because three call sites import it from here.

    Priority chain (highest to lowest):
        sensors_all_offline > active_unacknowledged > active_acknowledged
        > setup_incomplete > normal

    There is no rung for recovered alarms -- see ``status_rules`` for why.
    """
    return _compute_status_from_counts(
        alarm_counts, sensors_all_offline=sensors_all_offline, setup_incomplete=setup_incomplete
    )


def is_annunciated(*, is_rtn: bool, is_ack: bool) -> bool:
    """Should this alarm be presented as demanding attention right now?

    The one place that question is answered. An alarm that has returned to
    normal is a record of something that happened, not a condition that is
    happening: it stays in the registry, stays acknowledgeable, and stays in
    history and on its device's own pages — it just stops being counted as a
    live alarm and stops colouring the surfaces that summarise the fleet.

    Acknowledgement is deliberately not part of the answer. Acking a live alarm
    says an operator has seen it, not that the condition ended, so an
    acknowledged-and-still-active alarm still annunciates. `is_ack` is taken
    anyway so callers pass the whole state of the alarm and the rule owns which
    parts of it matter — the alternative is each caller deciding that a flag is
    irrelevant, which is how the formulas diverged in the first place.

    When firmware starts reporting severity, a high-severity alarm that has
    returned to normal is expected to annunciate again (the ISA-18.2 RTN-unack
    state) while a low-severity one stays quiet. That is a change to this
    function and nowhere else, which is the reason it exists as a function.
    """
    del is_ack  # See above: read, and deliberately not consulted.
    return not is_rtn


def is_annunciated_alarm(alarm: Any) -> bool:
    """`is_annunciated` for a whole alarm — an ``AlarmState`` or a history dict.

    Both shapes are in circulation: the registry holds ``AlarmState`` objects
    and the merged history hands out dicts. Callers should not have to know
    which they are holding to ask the question.

    A missing flag is read as "this has not happened yet", so an alarm with no
    RTN field annunciates. Defaulting the other way would silence an alarm
    because a field was absent.
    """
    if isinstance(alarm, dict):
        is_rtn = bool(alarm.get("returned_to_normal", False))
        is_ack = bool(alarm.get("acknowledged", False))
    else:
        is_rtn = bool(getattr(alarm, "returned_to_normal", False))
        is_ack = bool(getattr(alarm, "acknowledged", False))
    return is_annunciated(is_rtn=is_rtn, is_ack=is_ack)


def count_annunciated(alarms: Iterable[Any]) -> int:
    """How many of these alarms are demanding attention.

    Exists so the call sites that need the number do not each write the same
    generator expression — the shape that let four of them drift apart.
    """
    return sum(1 for alarm in alarms if is_annunciated_alarm(alarm))


def should_include_in_unack_count(alarm_dict: dict[str, Any]) -> bool:
    """Determine if alarm should be counted in unacknowledged count."""
    is_rtn = alarm_dict.get("returned_to_normal", False)
    is_ack = alarm_dict.get("acknowledged", False)
    return not is_ack and not is_rtn


def compute_severity_key(alarm: Any) -> int:
    """Compute numeric severity key for sorting alarms.

    3 = Active + Unacknowledged, 2 = Active + Acknowledged, 1 = RTN
    """
    if alarm.active and not alarm.acknowledged:
        return 3
    if alarm.active and alarm.acknowledged:
        return 2
    return 1


# =============================================================================
# Threshold and Trigger Logic
# =============================================================================


def should_alarm_trigger(
    current_value: float,
    threshold: float,
    comparison: str,
    hysteresis: float = 0.0,
) -> bool:
    """Determine if an alarm should trigger based on threshold."""
    if comparison == "above":
        return current_value > (threshold + hysteresis)
    if comparison == "below":
        return current_value < (threshold - hysteresis)
    if comparison == "equal":
        return abs(current_value - threshold) <= hysteresis
    return False


def should_alarm_clear(
    current_value: float,
    threshold: float,
    comparison: str,
    hysteresis: float = 0.0,
) -> bool:
    """Determine if an alarm should clear based on threshold."""
    if comparison == "above":
        return current_value < (threshold - hysteresis)
    if comparison == "below":
        return current_value > (threshold + hysteresis)
    if comparison == "equal":
        return abs(current_value - threshold) > hysteresis
    return True


def classify_alarm_severity(
    threshold_exceeded_by: float,
    critical_threshold: float = 10.0,
    warning_threshold: float = 5.0,
) -> str:
    """Classify alarm severity based on how much threshold is exceeded."""
    exceeded = abs(threshold_exceeded_by)
    if exceeded >= critical_threshold:
        return "critical"
    if exceeded >= warning_threshold:
        return "warning"
    return "info"


def classify_alarm_severity_from_state(
    *,
    alarm_type: str,
    threshold_trip: float | None,
    current_value: float | None,
    alarm: Any = None,
) -> str:
    """Classify an alarm into the gateway's 3 tiers (``critical|warning|info``).

    The single source of truth for the three-tier severity model, shared by the record every
    outward wire reports an alarm with (``alarm_record``) and MonitoringService's dashboard
    rollup:

    - **profile threshold alarms** (both ``threshold_trip`` and ``current_value``
      present) use the magnitude path (``classify_alarm_severity``) — the only
      path that can emit ``info``.
    - **a learned set's alarm** (``app_alarm``) takes the tier its application's
      spec gave the bit, when *alarm* (the ``AlarmState``) is passed.
    - **a board's alarm** takes the tier its board's catalog gives the bit
      (``AlarmCatalogEntry.severities``, from the set's spec), when *alarm* is
      passed.
    - **every other alarm** (binary board / battery / offline) has no
      threshold magnitude, so it classifies by type: a hardware/safety fault
      (``is_critical_alarm_type``: the core's and the packs') is ``critical``; any other active alarm is
      ``warning`` (it IS an active alarm).
    """
    if threshold_trip is not None and current_value is not None:
        return classify_alarm_severity(current_value - threshold_trip)
    if alarm is not None:
        if alarm_type == APP_ALARM_TYPE:
            tier = LEARNED_ALARMS.bit_severity(alarm.device_id, alarm.feature_set, alarm.alarm_id)
            if tier is not None:
                return tier
        tier = DEFAULT_ALARM_CATALOG.severity_for(alarm.feature_set, alarm.alarm_id)
        if tier is not None:
            return tier
    if is_critical_alarm_type(alarm_type):
        return "critical"
    return "warning"


def is_alarm_stale(
    last_update: datetime,
    max_age_seconds: float = 300.0,
) -> bool:
    """Check if an alarm's data is stale (not recently updated)."""
    age = (datetime.now(UTC) - last_update).total_seconds()
    return age > max_age_seconds


# =============================================================================
# Duration and Formatting
# =============================================================================


def calculate_alarm_duration_seconds(
    triggered_at: datetime,
    cleared_at: Optional[datetime] = None,
) -> float:
    """Calculate alarm duration in seconds."""
    end_time = cleared_at if cleared_at else datetime.now(UTC)
    duration = (end_time - triggered_at).total_seconds()
    return max(0.0, duration)


def calculate_duration_seconds(
    started_at: Optional[datetime],
    *,
    is_rtn: bool,
) -> Optional[int]:
    """Calculate alarm duration in seconds for active alarms.

    Returns None for RTN or missing data.
    """
    if is_rtn or not started_at:
        return None

    if not started_at.tzinfo:
        started_at = started_at.replace(tzinfo=UTC)

    duration = (datetime.now(UTC) - started_at).total_seconds()
    return int(duration)


def format_alarm_duration(seconds: float) -> str:
    """Format alarm duration as human-readable string."""
    if seconds < 60:
        return f"{int(seconds)}s"
    if seconds < 3600:
        minutes = int(seconds // 60)
        secs = int(seconds % 60)
        return f"{minutes}m {secs}s" if secs else f"{minutes}m"
    hours = int(seconds // 3600)
    minutes = int((seconds % 3600) // 60)
    return f"{hours}h {minutes}m" if minutes else f"{hours}h"


def format_node_alarm_message(alarm_id: int) -> str:
    """Format a human-readable message for a node-level alarm."""
    return NODE_ALARM_MESSAGES.get(alarm_id, f"Node alarm {alarm_id}")


# =============================================================================
# Message Formatting
# =============================================================================


class AlarmMessageFormatter:
    """Format alarm messages based on causality and threshold config."""

    @staticmethod
    def format_message(
        causality: str,
        threshold_config: Mapping[str, Any],
        channel_names: Optional[Callable[[int], str | None]] = None,
    ) -> str:
        """Format human-readable alarm message; ``channel_names`` names the device's channels."""
        alarm_id = threshold_config.get("alarm_id", "?")
        sensor_name = channel_display_name(channel_names, threshold_config.get("channel"))

        if causality == "sensor_error":
            return f"Sensor error: {sensor_name}"

        base = sensor_name or f"Alarm {alarm_id}"
        if causality == "threshold":
            return f"{base} threshold alarm"
        if causality == "rate":
            return f"{base} rate-of-change alarm"
        if causality == "both":
            return f"{base} threshold and rate-of-change alarm"
        return f"{base} alarm"


# =============================================================================
# Enrichment
# =============================================================================


def channel_display_name(channel_names: Callable[[int], str | None] | None, channel: int | None) -> str | None:
    """The device's name for a channel, else (as when unreadable) its generic name; None for none."""
    if channel is None:
        return None

    if channel_names is not None:
        try:
            name = channel_names(channel)
        except (KeyError, TypeError):
            name = None

        if name:
            return name

    return f"Sensor {channel}"


def enrich_alarm_event(
    event: AlarmEvent,
    threshold_config: Mapping[str, Any] | None,
    channel_names: Callable[[int], str | None] | None,
    *,
    format_message: Callable[[str, Mapping[str, Any], Callable[[int], str | None] | None], str] | None = None,
    record: Mapping[str, Any] | None = None,
) -> EnrichedAlarmData:
    """Compute alarm enrichment from the device's threshold and the names of its channels.

    ``format_message`` words a threshold alarm whose event carries no message
    (the generic :class:`AlarmMessageFormatter` without one), and ``record``
    holds the fields the pack's source records on the alarm. Pure function —
    no I/O, no state mutation.
    """
    alarm_type = classify_alarm_type(
        feature_set=event.feature_set,
        causality=event.causality,
        alarm_id=event.alarm_id,
    )

    has_sensor_error = event.causality == "sensor_error"

    sensor_channel: int | None = None
    threshold_trip: float | None = None
    threshold_rtn: float | None = None
    threshold_unit: str | None = None

    if threshold_config is not None:
        sensor_channel = threshold_config.get("channel")
        threshold_trip = threshold_config.get("threshold_trip")
        threshold_rtn = threshold_config.get("threshold_rtn")
        threshold_unit = threshold_config.get("unit")

    sensor_name = channel_display_name(channel_names, sensor_channel)

    if event.message:
        message = event.message
    elif threshold_config is not None:
        formatter = format_message or AlarmMessageFormatter.format_message
        try:
            message = formatter(event.causality, threshold_config, channel_names)
        except (KeyError, TypeError):
            message = f"Sensor {event.alarm_id} alarm"
    else:
        message = f"Sensor {event.alarm_id} alarm"

    return EnrichedAlarmData(
        alarm_type=alarm_type,
        message=message,
        sensor_channel=sensor_channel,
        sensor_name=sensor_name,
        threshold_trip=threshold_trip,
        threshold_rtn=threshold_rtn,
        has_sensor_error=has_sensor_error,
        detail=dict(record or {}),
        threshold_unit=threshold_unit,
    )


# =============================================================================
# History
# =============================================================================


def merged_alarm_records(alarm_manager: Any) -> list[tuple[dict[str, Any], bool]]:
    """Active alarms and archived history, newest first, as ``(record, archived)``.

    The order of :func:`get_merged_alarm_history`, without its copy of every
    archived record. An archived record is the stored dict itself, and it
    counts as returned to normal whatever its own ``returned_to_normal`` says:
    a caller must not mutate it, and must apply that rule where it reads the
    flag. For a reader that walks the whole history (up to 200 entries per
    device) and needs a full dict for only a few, skipping the copy is most of
    the cost of the walk.
    """
    merged = [(alarm.to_dict(), False) for alarm in alarm_manager.active_alarms.values()]
    merged.extend((record, True) for record in alarm_manager.alarm_history.get_all())
    merged.sort(key=lambda x: x[0].get("started_at") or 0, reverse=True)
    return merged


def get_merged_alarm_history(alarm_manager: Any) -> list[dict[str, Any]]:
    """Get merged alarm history (active + archived).

    Combines active alarms with archived history for complete lifecycle view.
    Archived records are copies marked returned to normal.
    """
    return [
        {**record, "returned_to_normal": True} if archived else record
        for record, archived in merged_alarm_records(alarm_manager)
    ]


# =============================================================================
# Synthetic Alarm Rules (Offline)
# =============================================================================


def should_trigger_offline_alarm(*, was_online: bool, is_online: bool, alarm_active: bool) -> bool:
    """Determine if an offline alarm should trigger."""
    return was_online and not is_online and not alarm_active


def should_clear_offline_alarm(*, was_online: bool, is_online: bool, alarm_active: bool) -> bool:
    """Determine if an offline alarm should clear."""
    return not was_online and is_online and alarm_active
