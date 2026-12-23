# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Pure query helpers for NodeConfig records.

These functions wrap StorePort reads for NodeConfig. They live in the
domain layer because they only depend on domain types (StorePort,
NodeConfig) — no I/O or infrastructure imports.
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Any

from src.core.devices.constants.commissioned_property import (
    COMMISSIONED_FEATURE_SET,
    COMMISSIONED_PROPERTY,
)
from src.core.devices.enums import SyncStatusEnum
from src.core.devices.records import NodeConfig, PropertySyncEntry, PropertySyncSnapshot
from src.mesh.features_desc import NODE_SET

if TYPE_CHECKING:
    from src.core.devices.ports import StorePort


def get_config(store: StorePort, node_id: str) -> NodeConfig | None:
    """Get NodeConfig for a specific node, or None if not found."""
    return store.get(NodeConfig, node_id)


def get_all_configs(store: StorePort) -> list[NodeConfig]:
    """Get all NodeConfig records."""
    return store.get_all(NodeConfig)


def get_config_by_device_id(store: StorePort, device_id: str) -> NodeConfig | None:
    """Find NodeConfig by device MAC address."""
    results = store.query(NodeConfig, lambda c: c.device_id == device_id)
    return results[0] if results else None


def configs_by_device_id(store: StorePort) -> dict[str, NodeConfig]:
    """Every config keyed by device MAC, built in one pass.

    For a caller resolving many devices at once: ``get_config_by_device_id``
    scans every config, so resolving a fleet with it costs configs x devices.
    Answers exactly as that scan does, including its tie-break: when two
    configs claim one MAC (a device moved to a new node id before the old
    record went), the first in store order wins. The index is a snapshot; a
    caller holding it across a config write must not trust it.
    """
    index: dict[str, NodeConfig] = {}
    for config in get_all_configs(store):
        index.setdefault(config.device_id, config)
    return index


def resolve_device_identity(store: StorePort | None, device_id: str | None) -> tuple[str | None, str | None]:
    """``(node_id, name)`` for an id that may be a node id or a MAC.

    Device events are keyed inconsistently: a Command's per-target events carry
    the node id its target set was built from, while property-level events
    carry the device MAC. Both are tried, node id first — it is the store's
    own key, so that lookup is a get, not a scan.

    ``(None, None)`` when nothing matches: a fleet-scoped event (``"fleet"``), or
    a device that is polling but not commissioned yet. A caller that needs a
    route id then falls back to the id it already holds, which is exactly what
    the device pages accept for an uncommissioned device.
    """
    if store is None or not device_id:
        return None, None
    config = get_config(store, device_id) or get_config_by_device_id(store, device_id)
    if config is None:
        return None, None
    return getattr(config, "node_id", None), getattr(config, "name", None) or None


def get_nv_view(store: StorePort, node_id: str) -> dict[str, dict[str, Any]]:
    """The effective NV property view for a node.

    It keeps the device's truth and the operator's target apart, rather than
    answering "the last value anything wrote or read", and then picks
    deliberately:

    * While a target is outstanding (a desired the device has not confirmed),
      the **target** wins. This is the anti-snap-back rule: an
      operator who drags a marker and sees it jump back to where it was cannot
      tell a rejected write from a slow one. It matters most for a device that
      is dark — the write queues, and the older reported value would otherwise
      hold the display for as long as the device stays away.
    * Otherwise the device's **reported** value wins, falling back to desired
      where the device has never reported the property at all. That fallback
      keeps a freshly commissioned device on the map: its position is written
      before it has ever echoed the value back.

    Note that "outstanding" has to be judged from ``sync_status``, not from
    desired != reported. A position written as decimicrodegrees and echoed
    through float coercion can differ in the last bit while being, as far as
    anyone cares, the same place.
    """
    # A store without the sync table registered has nothing to say about this
    # node, which is a legitimate answer rather than an error — the same
    # answer it gives for a device that has never polled.
    if not getattr(store, "is_registered", lambda _t: True)(PropertySyncSnapshot):
        return {}

    snapshot = store.get(PropertySyncSnapshot, node_id)
    if snapshot is None:
        return {}

    view: dict[str, dict[str, Any]] = {}
    for feature_set, props in snapshot.entries.items():
        values = {
            prop: _effective_value(entry)
            for prop, entry in props.items()
            if entry.reported is not None or entry.has_desired()
        }
        if values:
            view[feature_set] = values
    return view


def has_reported(store: StorePort, node_id: str, feature_set: str, prop: str) -> bool:
    """Whether the sync table holds a value the node itself reported for the property.

    The sync table outlives a gateway restart, which the live twin does not: a
    node dark since the restart still counts as carrying a property it reported
    before it.
    """
    if not getattr(store, "is_registered", lambda _t: True)(PropertySyncSnapshot):
        return False
    snapshot = store.get(PropertySyncSnapshot, node_id)
    if snapshot is None:
        return False
    entry = snapshot.get(feature_set, prop)
    return entry is not None and entry.reported is not None


def _effective_value(entry: PropertySyncEntry) -> Any:
    """Pick the value a reader should see for one property."""
    if entry.has_desired() and entry.sync_status != SyncStatusEnum.SYNCED.value:
        return entry.desired
    return entry.reported if entry.reported is not None else entry.desired


# ``node.lat`` / ``node.lon`` — the only two properties resolved target-first.
POSITION_FEATURE_SET = NODE_SET
POSITION_PROPERTIES = ("lat", "lon")


def get_position_nv_view(store: StorePort, node_id: str) -> dict[str, dict[str, Any]]:
    """Where the operator put this device, for the map.

    Position is the one place the general rule is wrong. ``get_nv_view`` hands
    back the device's ``reported`` value once a write has settled, which is
    right for a mode or a threshold — there the interesting fact is what the
    device is actually doing. A map marker is not a reading. ``node.lat`` and
    ``node.lon`` are a placement someone made deliberately, and the device's
    own GPS is a measurement of where the hardware happens to be sitting:
    metres off at best, missing entirely on some units, and free to wander
    while the gateway is not enforcing anything.

    Those two numbers agree today, but by accident rather than by rule — drift
    detection re-queues a changed position inside the same poll pass, so the
    settled-value branch never gets to return the device's number. Detached
    mode suspends that, and the accident stops holding.

    ``_effective_value`` is deliberately not touched: reversing it would change
    every other reader of every other property at the same time.

    Returns the same nested shape ``resolve_node_latlng`` takes, carrying
    **only** ``lat`` and ``lon`` — a caller handed the whole feature set would
    be one keystroke away from reading a non-position property through this
    rule. Values are decimicrodegrees (degrees times 1e7), as stored; a writer
    that put degrees here would land every marker within a metre of Null
    Island.
    """
    # A store without the sync table registered has nothing to say about this
    # node, which is a legitimate answer rather than an error — the same
    # answer it gives for a device that has never polled.
    if not getattr(store, "is_registered", lambda _t: True)(PropertySyncSnapshot):
        return {}

    snapshot = store.get(PropertySyncSnapshot, node_id)
    if snapshot is None:
        return {}

    position: dict[str, Any] = {}
    for prop in POSITION_PROPERTIES:
        entry = snapshot.get(POSITION_FEATURE_SET, prop)
        if entry is None:
            continue
        value = entry.desired if entry.has_desired() else entry.reported
        if value is not None:
            position[prop] = value

    return {POSITION_FEATURE_SET: position} if position else {}


def get_detached_sync_records(store: StorePort, node_id: str) -> PropertySyncSnapshot | None:
    """The stored sync records of a detached node; None while it is attached.

    Detaching clears the node's live sync records, so nothing queued is
    delivered, but leaves the stored targets standing. A reader that asks what
    a detached node has been set to reads these, the records the node takes
    back when it is attached again.
    """
    config = get_config(store, node_id)
    if config is None or not config.is_detached:
        return None
    return store.get(PropertySyncSnapshot, node_id)


def get_commissioned(store: StorePort, node_id: str) -> bool | None:
    """Whether the device says it is commissioned. The one determination.

    Reads the node's own ``node.commissioned`` and reads it ``reported``,
    never ``desired``. The gateway record cannot answer this: it moves the
    instant a request is accepted, so a node commissioned while offline would
    read in service at once while the firmware gate that acts on the flag
    knows nothing about it.

    The optimistic overlay is deliberately not applied here for the same
    reason. Showing a queued write as though it had landed is the same untruth
    one poll earlier, and this value gates what the device does on its own. An in-flight write
    belongs on the screen as an in-flight write — every write surface wears a
    sync marker for exactly that — not folded into the determination.

    ``None`` means the firmware carries no such flag, which is not the same as
    "not commissioned" and must not be coerced to ``False``: every device on an
    image older than the flag reports ``None``, and calling those devices
    out-of-service would be a fleet-wide false alarm.
    """
    if not getattr(store, "is_registered", lambda _t: True)(PropertySyncSnapshot):
        return None

    snapshot = store.get(PropertySyncSnapshot, node_id)
    if snapshot is None:
        return None

    entry = snapshot.entries.get(COMMISSIONED_FEATURE_SET, {}).get(COMMISSIONED_PROPERTY)
    if entry is None or entry.reported is None:
        return None
    return bool(entry.reported)


def get_commissioned_device_ids(store: StorePort) -> set[str]:
    """Device IDs (MACs) of devices that report themselves commissioned.

    Auto-commission creates a NodeConfig for every node on its first full
    poll, so config presence has never meant commissioned. Nor does the record
    — see ``get_commissioned``, which this asks once per config.
    """
    return {cfg.device_id for cfg in get_all_configs(store) if get_commissioned(store, cfg.node_id)}
