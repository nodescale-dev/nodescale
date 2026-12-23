# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The alarms the gateway raises itself, with no alarm bit on the node.

A gateway-derived alarm is the gateway's alone: acknowledging it writes
nothing to the node (``commands/_helpers.py``), and the node's alarm masks
never clear it (``AlarmManager`` reconciliation), so it stays until the
handler that raised it returns it to normal.

The core derives every alarm of the ``app`` set. A pack names single alarms
it derives inside a set whose other bits are the firmware's, by feature set
and alarm id (``PackRegistration.gateway_derived_alarms``), which
``create_app`` registers here. The set is the core's ``node`` set or a set an
alarm catalog describes. A pair that names one of the firmware's own alarm
bits (a node alarm bit, one its set's alarm catalog maps, or a slot below the
catalog's count) is refused: the node reports that bit, and acking or clearing
it must reach the node. So is the gateway's own offline alarm, and any set
with no catalog: a set learned from an application takes its alarms only from
its spec's alarm block.
"""

from __future__ import annotations

from typing import TYPE_CHECKING

from src.core.alarms.catalog import DEFAULT_ALARM_CATALOG
from src.core.alarms.use_cases.alarm_domain import NODE_ALARM_TYPE_MAP, OFFLINE_ALARM_ID
from src.mesh.features_desc import NODE_ALARM_ENUM, NODE_SET

if TYPE_CHECKING:
    from collections.abc import Iterable

__all__ = [
    "GATEWAY_DERIVED_ALARM_SETS",
    "gateway_derived_alarms",
    "is_gateway_derived_alarm",
    "register_gateway_derived_alarms",
    "reset_gateway_derived_alarms",
]

GATEWAY_DERIVED_ALARM_SETS: frozenset[str] = frozenset({"app"})
"""Feature sets whose every alarm the gateway derives: ``app`` carries no alarm bits and no ack."""

_registered: frozenset[tuple[str, int]] = frozenset()


def register_gateway_derived_alarms(alarms: Iterable[tuple[str, int]]) -> None:
    """Set the single alarms the composed packs derive, replacing any registered before.

    Raises ``ValueError`` on an alarm id outside the 64 slots an alarm mask has,
    the gateway's offline alarm, a set that is neither ``node`` nor described by
    an alarm catalog, or a firmware alarm bit of its set (``_firmware_bit``).
    The alarm catalogs register first (``composition/pack_registries.py``).
    """
    global _registered
    pairs = frozenset((str(feature_set), int(alarm_id)) for feature_set, alarm_id in alarms)
    for feature_set, alarm_id in sorted(pairs):
        if not 0 <= alarm_id <= 63:
            raise ValueError(f"gateway-derived alarm {feature_set}/{alarm_id}: an alarm id is 0 to 63")
        if feature_set == NODE_SET and alarm_id == OFFLINE_ALARM_ID:
            raise ValueError(
                f"gateway-derived alarm {feature_set}/{alarm_id}: that is the gateway's own offline alarm"
            )
        if feature_set != NODE_SET and DEFAULT_ALARM_CATALOG.entry_for(feature_set) is None:
            raise ValueError(
                f"gateway-derived alarm {feature_set}/{alarm_id}: no alarm catalog describes the "
                f"{feature_set!r} set; a set learned from an application takes its alarms from its spec"
            )
        if _firmware_bit(feature_set, alarm_id):
            raise ValueError(
                f"gateway-derived alarm {feature_set}/{alarm_id}: the firmware reports that alarm bit "
                f"(the {feature_set!r} set's alarms), so the gateway cannot derive it"
            )
    _registered = pairs


def _firmware_bit(feature_set: str, alarm_id: int) -> bool:
    """Whether the firmware reports this id in its set: a node alarm bit, or one the set's
    alarm catalog maps to a type or a message, or a slot below the catalog's count."""
    if feature_set == NODE_SET:
        return alarm_id in NODE_ALARM_TYPE_MAP or alarm_id in {ev.value for ev in NODE_ALARM_ENUM.values}
    entry = DEFAULT_ALARM_CATALOG.entry_for(feature_set)
    if entry is None:
        return False
    in_slots = entry.count is not None and alarm_id < entry.count
    return in_slots or alarm_id in entry.type_map or alarm_id in entry.messages


def reset_gateway_derived_alarms() -> None:
    """Return to the core's derived sets alone, as a fresh process has."""
    global _registered
    _registered = frozenset()


def gateway_derived_alarms() -> frozenset[tuple[str, int]]:
    """The single alarms the composed packs derive, by feature set and alarm id."""
    return _registered


def is_gateway_derived_alarm(feature_set: str, alarm_id: int) -> bool:
    """Whether the gateway raises this alarm itself, with no bit on the node to ack or clear it."""
    return feature_set in GATEWAY_DERIVED_ALARM_SETS or (feature_set, alarm_id) in _registered
