# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Use cases: set device properties via mesh.

Coordinates StorePort, MeshServicePort, validation, and NV persistence for
both bulk and single-property write paths.
"""

from __future__ import annotations

import logging
from dataclasses import replace
from typing import TYPE_CHECKING, Any

from src.core.devices.exceptions.calibration_exceptions import InvalidPropertyValueError
from src.core.devices.exceptions.mesh_exceptions import MeshNodeNotFoundError
from src.core.devices.exceptions.node_not_found import NodeNotFoundError
from src.core.devices.feature_dialects import declared_enabled_sets
from src.core.devices.node_queries import get_config, has_reported
from src.core.devices.records import NodeConfig, PropertySyncSnapshot
from src.core.devices.rules.validate_properties import validate_and_coerce_properties
from src.core.devices.rules.write_policies import WRITE_POLICIES
from src.core.devices.use_cases.commands.commands_domain import (
    FIRMWARE_TARGET_PROPS,
    NOT_CARRIED_MESSAGE,
    WRITE_REFUSED_OFFLINE_MESSAGE,
    WRITE_REFUSED_UNREGISTERED_MESSAGE,
    filter_nv_properties,
    merge_nv_config,
    reports_app_set,
    split_not_reported,
)
from src.core.devices.use_cases.desired_persistence import record_desired
from src.core.shared.clock import epoch
from src.mesh import ConnectionStatus
from src.mesh.compiled_specs import compiled_set_hints
from src.mesh.feature_encoder import PropAccess
from src.mesh.features_desc import NODE_SET, get_registry

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping

    from src.core.devices.ports import MeshServicePort, StorePort
    from src.core.devices.rules.validate_properties import PropertyValidationResult
    from src.core.devices.schemas.commands_responses import (
        SetDevicePropertiesResponse,
        SetSinglePropertyResponse,
    )
    from src.core.observability.use_cases.source_taxonomy import SourceKind, SourceSubsystem
    from src.mesh.feature_encoder import FeatureSet


log = logging.getLogger(__name__)


def _describe_source(source: tuple[SourceKind, SourceSubsystem] | None) -> str:
    if source is None:
        return "unattributed"
    kind, subsystem = source
    return f"{getattr(kind, 'value', kind)}/{getattr(subsystem, 'value', subsystem)}"


def _log_firmware_target_writes(
    node_id: str,
    device_id: str,
    properties: dict[str, dict[str, Any]],
    *,
    source: tuple[SourceKind, SourceSubsystem] | None,
    source_actor: str | None,
    request_id: str | None,
) -> None:
    """One log line per ``fw*set`` in a write, naming device, value and caller.

    Every write of a firmware target is
    recorded here, where every write passes, with the value as the caller sent
    it and the use case that sent it.

    It runs before validation, so a write the validator refuses is still on
    the record — the caller's intent is the evidence, not the outcome. A write
    of ``0`` is logged exactly like a write of ``7.0``: no special case.

    WARNING rather than INFO so the line outlives the gateway: the journal is
    a one-hour ring and the forwarder drops below an operator-set threshold,
    and INFO is the first tier to go. One line per node per rollout. An
    unattributed write carries its call stack — when the source cannot say
    who wrote, the stack is the witness.
    """
    for fs_name, props in properties.items():
        if not isinstance(props, dict):
            continue
        for prop_name, value in props.items():
            if (fs_name, prop_name) not in FIRMWARE_TARGET_PROPS:
                continue
            log.warning(
                "fw*set write: %s (%s) %s.%s=%r source=%s actor=%s request_id=%s",
                node_id,
                device_id,
                fs_name,
                prop_name,
                value,
                _describe_source(source),
                source_actor,
                request_id,
                stack_info=source is None,
            )


def _notify_desired_recorded(callback: Callable[[str], None] | None, device_id: str) -> None:
    """Tell the caller's cache that *device_id* just changed, and never fail.

    ``on_desired_recorded`` is a plain callable rather than a reference to the
    read model, because core must not import a cache; the read path already
    passes its summaries across the same seam. It is wired at the composition
    root and is ``None`` everywhere else, including on a gateway running
    without the read model.

    A cache that misses an invalidation serves a stale row until its own
    staleness sweep catches it. A cache that raises here would take the
    operator's write down with it, after the write has already been committed —
    so the exception is logged and swallowed, the same trade the view-model
    write observer makes.
    """
    if callback is None:
        return
    try:
        callback(device_id)
    except Exception:  # noqa: BLE001  # deliberate: a cache must never fail a committed write
        log.warning("summary invalidation failed for %s", device_id, exc_info=True)


def _split_by_queueability(
    validated_properties: dict[str, dict[str, Any]],
    learned: Mapping[str, FeatureSet] | None = None,
) -> tuple[dict[str, dict[str, Any]], dict[str, list[str]]]:
    """Separate the properties a missing device can hold from the ones it cannot.

    Returns ``(queueable, refused)``. ``queueable`` is the RW_NV subset in the
    same nested shape as the input; ``refused`` maps each feature set to the
    names of its remaining properties.

    RW_NV is the whole test: firmware keeps those across a reboot, so a value
    written while the device is away is still the value the operator asked for
    when it returns. Everything else is a statement about now, and now will have
    passed. Unknown properties are refused rather than queued -- an
    uninterpretable write held for later delivery is the worst of both.

    Splitting rather than rejecting the batch outright is deliberate: one
    write can carry a persistent setting next to a volatile command, and
    an operator who loses the setting too has lost work the gateway could have
    kept. A set learned from the node's bundle (`learned`) is read the same way.
    """
    registry = get_registry()
    queueable: dict[str, dict[str, Any]] = {}
    refused: dict[str, list[str]] = {}
    for feature_set, props in validated_properties.items():
        fs = registry.features.get(feature_set) or (learned or {}).get(feature_set)
        for prop_name, value in props.items():
            prop = fs.get_prop_by_name(prop_name) if fs else None
            if prop is not None and prop.access == PropAccess.RW_NV:
                queueable.setdefault(feature_set, {})[prop_name] = value
            else:
                refused.setdefault(feature_set, []).append(prop_name)
    return queueable, refused


def _split_by_carried_sets(
    properties: dict[str, dict[str, Any]],
    mesh_service: MeshServicePort,
    device_id: str,
    learned: Mapping[str, FeatureSet],
) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, str]]]:
    """Split a batch into the sets the node declares it carries and the rest.

    An image may leave out an optional set (tagctl on a node with no BLE
    scanner, thrdnet on one that does not run Thread), and a node skips a write
    to a set it does not have without saying so. Sent anyway, the write would
    wait for an echo that never comes. So a property of a set the node's own
    declaration (featSets) leaves out is refused by
    name, and the rest of the batch goes. A node that has declared nothing yet
    is given the whole batch, as before.
    """
    declared = declared_enabled_sets(
        {"featSets": mesh_service.get_reported_property(device_id, NODE_SET, "featSets")},
        mesh_service.get_reported_property(device_id, "app", "pack") or None,
        {fs.key: name for name, fs in learned.items()},
    )
    if declared is None:
        return properties, {}
    carried = {fs: props for fs, props in properties.items() if fs in declared}
    refused = {
        fs: {prop: NOT_CARRIED_MESSAGE.format(feature_set=fs) for prop in props}
        for fs, props in properties.items()
        if fs not in declared
    }
    return carried, refused


def _node_has_reported(
    store: StorePort, mesh_service: MeshServicePort, config: NodeConfig
) -> Callable[[str, str], bool]:
    """Whether this node has reported a property: in its live twin, or in the
    sync table, which remembers it across a gateway restart."""

    def reported(feature_set: str, prop: str) -> bool:
        if mesh_service.get_reported_property(config.device_id, feature_set, prop) is not None:
            return True
        return has_reported(store, config.node_id, feature_set, prop)

    return reported


def _node_refusal(
    store: StorePort,
    mesh_service: MeshServicePort,
    config: NodeConfig,
    properties: dict[str, dict[str, Any]],
    learned: Mapping[str, FeatureSet],
) -> str | None:
    """``<set>.<property>: <why>`` for the first property in ``properties`` this node must not get, or None.

    For the single-property door, where one refusal fails the write: the
    property and the riders it carries, in the batch door's order: a setting
    only an application carries that the node has not reported, a value a
    pack's policy sends only to a node that reports the app feature set, and a
    set the node does not carry.
    """
    _, policy_refused = WRITE_POLICIES.split_requires_app_set(
        properties,
        has_app_set=reports_app_set(mesh_service.get_reported_property(config.device_id, "app", "cur")),
    )
    _, not_carried = _split_by_carried_sets(properties, mesh_service, config.device_id, learned)
    _, not_reported = split_not_reported(properties, _node_has_reported(store, mesh_service, config))
    refusals = (not_reported, policy_refused, not_carried)
    return next(
        (
            f"{feature_set}.{prop}: {why}"
            for refused in refusals
            for feature_set, reasons in refused.items()
            for prop, why in reasons.items()
        ),
        None,
    )


def _with_reasons(
    validation_errors: dict[str, list[str]],
    refused: dict[str, dict[str, str]],
) -> dict[str, list[str]]:
    """Fold refusals that each carry their own reason into the validation errors."""
    merged = {feature_set: list(errors) for feature_set, errors in validation_errors.items()}
    for feature_set, reasons in refused.items():
        merged.setdefault(feature_set, []).extend(f"{prop}: {why}" for prop, why in reasons.items())
    return merged


def _with_refusals(
    validation_errors: dict[str, list[str]],
    refused: dict[str, list[str]],
    message: str,
) -> dict[str, list[str]]:
    """Fold device-state refusals into the validation errors.

    Both use the same ``{feature_set: ["prop: reason", ...]}`` shape, so a
    caller reading the response does not have to know which of the two rejected
    a given property. One feature set can carry entries from both -- a batch can
    hold a misspelled property next to a one-shot -- so the lists concatenate;
    replacing them would drop whichever came first.
    """
    merged = {feature_set: list(errors) for feature_set, errors in validation_errors.items()}
    for feature_set, props in refused.items():
        merged.setdefault(feature_set, []).extend(f"{prop}: {message}" for prop in props)
    return merged


def _synthesize_offline_sync_state(value: Any) -> dict[str, Any]:
    """Build a sync-state dict for a write queued while the device has no
    mesh-registry entry (never registered this gateway-server process).

    No PropertySyncManager exists for an unregistered device, so this mirrors
    the shape of :py:meth:`PropertySyncState.to_dict` by hand. The frontend's
    queued-for-reconnect detection reads only ``syncStatus``; the remaining
    keys keep the payload shape-compatible with real sync states.
    """
    return {
        "desired": value,
        "syncStatus": "offline",
        "access": "RW_NV",
        "autoCaptured": False,
        "queuedAt": epoch(),
        "sentAt": None,
        "errorMessage": None,
        # No device report to seed an Undo from: this path runs when the mesh
        # has no entry for the device at all, so nothing has ever been reported.
        "undoValue": None,
    }


def _is_undoable(feature_set: str, prop: str) -> bool:
    """Whether Undo means anything for this property.

    Delegates to ``filter_nv_properties`` rather than re-deriving "RW_NV and
    not orchestration-owned" — that rule already governs which properties are
    persistent goals, and a second copy of it would be free to drift.
    """
    return bool(filter_nv_properties({feature_set: {prop: None}}))


def _undo_seed(store: StorePort, node_id: str, feature_set: str, prop: str) -> Any:
    """What the device was last known to be running, before this write.

    Undo is an ordinary write of this value. It has to be captured now, at
    acceptance, because by the time an operator reaches for Undo the device may
    already have converged on the new target and "what it was before I touched
    it" is no longer derivable from anything live.

    The sync table is the source rather than the mesh twin: the write path holds
    a ``TransportNodeView``, whose sync state carries the desired side only. Two
    accepted consequences — the seed is only as fresh as the last poll, and it
    is ``None`` for a property the device has never reported. The second is
    deliberate: an Undo to a value the device never held is not an undo.

    Persistent properties only. A one-shot is a statement about *now* — there is
    no prior setting to restore, and its recovery grammar is Try again, not
    Undo. Orchestration-owned names are excluded for the same reason their
    lifecycle is excluded everywhere else: an external coordinator owns them,
    and handing an operator a button that writes an old value back underneath it
    would fight that coordinator.
    """
    if not _is_undoable(feature_set, prop):
        return None
    # StorePort.get raises on a record type the store never registered, so ask
    # first. A store without the sync table is not an error here — it just has
    # nothing to say about what the device was running.
    if not store.is_registered(PropertySyncSnapshot):
        return None
    snapshot = store.get(PropertySyncSnapshot, node_id)
    if snapshot is None:
        return None
    entry = snapshot.get(feature_set, prop)
    return None if entry is None else entry.reported


def _respond_unregistered_node(
    store: StorePort,
    node_id: str,
    config: NodeConfig,
    validation: PropertyValidationResult,
    on_desired_recorded: Callable[[str], None] | None,
    has_reported: Callable[[str, str], bool],
) -> SetDevicePropertiesResponse:
    """Handle a write to a device with no mesh-registry entry.

    The registry is in-memory and populated only by the registration RPC, so a
    device dark since the last gateway-server restart has no entry at all. Its
    RW_NV properties are treated like the offline case: persist and
    report "queued". There is no node twin, so no PSM sync state can be created
    (mesh_service.set_desired_property raises MeshNodeNotFoundError) and no
    expedited poll is requested. Delivery happens when the device registers: a
    PropertySyncManager is built for it, seeded from the sync table this
    function just wrote, and the target is queued from there.

    That seed is why the desired side must be recorded here and not left to the
    poll handler. An unregistered device produces no poll results at all, so
    nothing else would ever write the row.

    Anything not RW_NV is refused by name rather than taking the batch down
    with it, so a mixed write keeps the half that survives the wait. So is a
    setting the node must report before it is written (``has_reported``, see
    ``split_not_reported``) and has not.

    One accepted consequence: no DeviceEvent is recorded at write time (write
    observers live behind set_desired_property; the delivery-time events are
    attributed SYNC/NV_REPLAY_RECONNECT).
    """
    from src.core.devices.schemas.commands_responses import SetDevicePropertiesResponse

    # A set learned from the node's bundle is refused here: this path keeps a
    # write only in nv_config, which holds compiled sets alone.
    valid, not_reported = split_not_reported(validation.valid_properties, has_reported)
    queueable, refused = _split_by_queueability(valid)
    failed = _with_refusals(
        _with_reasons(validation.failed_properties, not_reported), refused, WRITE_REFUSED_UNREGISTERED_MESSAGE
    )

    if not queueable:
        return SetDevicePropertiesResponse(
            status="failed",
            applied_properties={},
            failed_properties=failed,
            invalid_properties=validation.failed_properties,
            sync_states=None,
        )

    merged = merge_nv_config(config.nv_config, queueable)
    updated = replace(config, nv_config=merged)
    store.put(NodeConfig, node_id, updated, source="set_device_properties")
    sync_states = {
        fs_name: {prop_name: _synthesize_offline_sync_state(value) for prop_name, value in props.items()}
        for fs_name, props in queueable.items()
    }
    record_desired(store, node_id, sync_states)
    _notify_desired_recorded(on_desired_recorded, config.device_id)
    return SetDevicePropertiesResponse(
        status="partial" if refused or not_reported else "queued",
        applied_properties=queueable,
        failed_properties=failed,
        invalid_properties=validation.failed_properties,
        sync_states=sync_states,
    )


def set_device_properties(
    store: StorePort,
    mesh_service: MeshServicePort,
    node_id: str,
    properties: dict[str, dict[str, Any]],
    *,
    source: tuple[SourceKind, SourceSubsystem] | None = None,
    request_id: str | None = None,
    source_actor: str | None = None,
    client_ip: str | None = None,
    auth_source: str | None = None,
    on_desired_recorded: Callable[[str], None] | None = None,
) -> SetDevicePropertiesResponse:
    """Set arbitrary properties on a device via mesh.

    1. Looks up NodeConfig (raises 404 if missing).
    2. Validates and coerces properties via validate_and_coerce_properties,
       and refuses by name a setting only an application carries
       (PropDescriptor.app_only) that the node has never reported.
    3. Finds the mesh node. When the device is offline or has no registry entry
       the batch is split by access: RW_NV properties queue to the sync
       table, everything else is refused by name. A device with no registry
       entry takes delivery when it registers and its sync manager is seeded
       from that table.
    4. Applies the surviving properties to the mesh node as desired properties.
    5. Requests an expedited poll so changes are pushed promptly.
    6. Persists any RW_NV properties to the StorePort for restart recovery.

    ``status`` is ``"queued"`` when every valid property was accepted,
    ``"partial"`` when some were queued and others refused, and ``"failed"``
    when none survived. A caller that treats anything other than ``"queued"``
    as a rejection stays correct; one that wants the detail reads
    ``applied_properties`` and the per-property ``failed_properties``.

    ``source`` is the typed ``(SourceKind, SourceSubsystem)`` attribution of
    the write. Its two members are forwarded as ``source_kind`` /
    ``source_subsystem`` keyword arguments to
    :py:meth:`MeshServicePort.set_desired_property` so the
    :py:class:`PropertySyncManager` can cache attribution on each
    :py:class:`PropertySyncState`. ``request_id`` and ``source_actor`` are
    propagated alongside.

    Returns a SetDevicePropertiesResponse with ``status``, ``applied_properties``,
    ``failed_properties``, and optionally ``sync_states``.
    """
    source_kind, source_subsystem = source if source is not None else (None, None)
    from src.core.devices.schemas.commands_responses import SetDevicePropertiesResponse

    # 1. Look up node config
    config = get_config(store, node_id)
    if not config:
        raise NodeNotFoundError(node_id)

    _log_firmware_target_writes(
        node_id, config.device_id, properties, source=source, source_actor=source_actor, request_id=request_id
    )

    # 2. Validate and coerce BEFORE node availability checks -- the resolved
    # property shape is needed to classify the batch by access level for both
    # the offline gate and the unregistered-node gate below.
    learned = dict(mesh_service.node_learned_sets(config.device_id).items())
    hints = {**mesh_service.node_learned_hints(config.device_id), **compiled_set_hints()}
    validation = validate_and_coerce_properties(properties, learned=learned, hints=hints)

    if not validation.valid_properties:
        return SetDevicePropertiesResponse(
            status="invalid",
            applied_properties={},
            failed_properties=validation.failed_properties,
            invalid_properties=validation.failed_properties,
            sync_states=None,
        )

    # 2b. The properties a pack's write policy says ride with these. Every
    # caller that writes a property passes through this door or the single
    # property one below, so a rule like "picking a mode also ends a timed
    # hold" lives in the pack's policy rather than in each caller.
    valid = WRITE_POLICIES.with_riders(validation.valid_properties)

    node_has_reported = _node_has_reported(store, mesh_service, config)

    # 3. Check mesh node availability. The registry is in-memory and populated
    # only by the registration RPC, so a device dark since the last
    # gateway-server restart has no entry at all -- handled like the
    # offline case for all-RW_NV batches (queue to nv_config), rejected
    # otherwise. See _respond_unregistered_node.
    node = mesh_service.get_node(config.device_id)
    if not node:
        return _respond_unregistered_node(store, node_id, config, validation, on_desired_recorded, node_has_reported)

    # 3a. A setting only an application carries goes only to a node that has
    # reported it (split_not_reported), and the rest of the batch goes. A node
    # with no registry entry is held to the same rule above.
    valid, not_reported = split_not_reported(valid, node_has_reported)

    # 3b. A value a pack's policy sends only to a node that reports the app feature
    # set is refused by name to any other node, and the rest of the batch goes.
    valid, policy_refused = WRITE_POLICIES.split_requires_app_set(
        valid, has_app_set=reports_app_set(mesh_service.get_reported_property(config.device_id, "app", "cur"))
    )
    # 3c. A set the node does not carry is refused by name, and the rest goes.
    valid, not_carried = _split_by_carried_sets(valid, mesh_service, config.device_id, learned)
    validation_failed = _with_reasons(
        _with_reasons(_with_reasons(validation.failed_properties, not_reported), policy_refused), not_carried
    )

    is_online = node.status == ConnectionStatus.ONLINE
    deliverable = valid
    refused: dict[str, list[str]] = {}
    if not is_online:
        # RW_NV properties queue while offline. The sync manager's
        # set_desired_property marks the state OFFLINE; the sync table makes the
        # write survive restarts; the OFFLINE->PENDING requeue observer delivers
        # it when the device comes back. The rest of the batch is refused by
        # name and the queueable half proceeds, rather than the whole write
        # failing on its most volatile member.
        deliverable, refused = _split_by_queueability(valid, learned)

    failed_properties = _with_refusals(validation_failed, refused, WRITE_REFUSED_OFFLINE_MESSAGE)
    if not deliverable:
        return SetDevicePropertiesResponse(
            status="failed",
            applied_properties={},
            failed_properties=failed_properties,
            invalid_properties=validation.failed_properties,
            sync_states=None,
        )

    # 4. Apply via mesh service (notifies write observers for event logging).
    # The typed source_kind/subsystem/actor and request_id reach the PSM.
    sync_states: dict[str, dict[str, dict[str, Any]]] = {}
    for fs_name, props in deliverable.items():
        sync_states[fs_name] = {}
        for prop_name, prop_value in props.items():
            sync_state_dict = mesh_service.set_desired_property(
                config.device_id,
                fs_name,
                prop_name,
                prop_value,
                source_kind=source_kind,
                source_subsystem=source_subsystem,
                source_actor=source_actor,
                client_ip=client_ip,
                auth_source=auth_source,
                request_id=request_id,
                undo_value=_undo_seed(store, node_id, fs_name, prop_name),
            )
            sync_states[fs_name][prop_name] = sync_state_dict

    # 5. Request expedited poll -- only meaningful when the node is online.
    # mesh_gateway.request_expedited_poll is safe to call on an unknown node
    # (returns False, logs a warning), but skipping avoids the noisy warning
    # and makes the intent explicit for offline-queued writes.
    if is_online:
        mesh_service.request_expedited_poll(config.device_id)

    # 6. Persist NV properties to StorePort
    nv_props = filter_nv_properties(deliverable)
    if nv_props:
        merged = merge_nv_config(config.nv_config, nv_props)
        updated = replace(config, nv_config=merged)
        store.put(NodeConfig, node_id, updated, source="set_device_properties")

    # 7. Record the desired side in the sync table now rather than waiting for
    # the next poll's snapshot, so a gateway that dies between the accepted
    # write and that poll still comes back knowing what was asked for.
    record_desired(
        store,
        node_id,
        sync_states,
        source_kind=getattr(source_kind, "value", source_kind),
        source_subsystem=getattr(source_subsystem, "value", source_subsystem),
        learned=learned,
    )
    _notify_desired_recorded(on_desired_recorded, config.device_id)

    return SetDevicePropertiesResponse(
        status="partial" if refused or policy_refused or not_carried or not_reported else "queued",
        applied_properties=deliverable,
        failed_properties=failed_properties,
        invalid_properties=validation.failed_properties,
        sync_states=sync_states,
    )


def set_single_property(
    store: StorePort,
    mesh_service: MeshServicePort,
    node_id: str,
    feature_set: str,
    prop_name: str,
    value: Any,
    *,
    source: tuple[SourceKind, SourceSubsystem] | None = None,
    request_id: str | None = None,
    source_actor: str | None = None,
    client_ip: str | None = None,
    auth_source: str | None = None,
    on_desired_recorded: Callable[[str], None] | None = None,
) -> SetSinglePropertyResponse:
    """Set a single property on a device via mesh.

    1. Looks up NodeConfig (raises 404 if missing).
    2. Finds mesh node (raises 404 if absent).
    3. Validates and coerces the value (raises 400 on failure).
    4. Classifies the property by access level for offline gating:
       - Node OFFLINE + property RW_NV -> queue (OFFLINE sync state + nv_config).
       - Node OFFLINE + property NOT RW_NV -> reject with status="failed".
       - Node ONLINE -> unchanged (set + expedited poll + NV persist).
    5. Sets the desired property on the mesh node.
    6. Requests expedited poll if the property is pending.
    7. Persists RW_NV properties to the StorePort.

    ``source`` is a typed ``(SourceKind, SourceSubsystem)`` tuple identifying the
    caller for the unified commands audit substrate. When provided,
    it is forwarded as ``source_kind`` / ``source_subsystem`` keyword arguments
    to :py:meth:`MeshServicePort.set_desired_property` so the
    :py:class:`PropertySyncManager` can cache attribution on the
    :py:class:`PropertySyncState` and emit DeviceEvents with the correct
    provenance at every later transition (Twin Wins re-queue, retries, etc.).
    ``request_id`` and ``source_actor`` are propagated alongside.

    Returns a SetSinglePropertyResponse with ``status``, ``sync_state``, and metadata.
    """
    from src.core.devices.schemas.commands_responses import SetSinglePropertyResponse

    config = get_config(store, node_id)
    if not config:
        raise NodeNotFoundError(node_id)

    _log_firmware_target_writes(
        node_id,
        config.device_id,
        {feature_set: {prop_name: value}},
        source=source,
        source_actor=source_actor,
        request_id=request_id,
    )

    node = mesh_service.get_node(config.device_id)
    if not node:
        raise MeshNodeNotFoundError(config.device_id)

    # Validate using the single-property validation path
    learned = dict(mesh_service.node_learned_sets(config.device_id).items())
    hints = {**mesh_service.node_learned_hints(config.device_id), **compiled_set_hints()}
    validation = validate_and_coerce_properties({feature_set: {prop_name: value}}, learned=learned, hints=hints)
    if validation.failed_properties:
        # Collect all error messages across feature sets
        errors: list[str] = []
        for fs_errors in validation.failed_properties.values():
            errors.extend(fs_errors)
        raise InvalidPropertyValueError("; ".join(errors))

    coerced_value = validation.valid_properties[feature_set][prop_name]

    refusal = _node_refusal(store, mesh_service, config, WRITE_POLICIES.with_riders(validation.valid_properties), learned)
    if refusal is not None:
        return SetSinglePropertyResponse(
            status="failed",
            sync_state=None,
            feature_set=feature_set,
            property=prop_name,
            value=coerced_value,
            failed_properties={"_node": [refusal]},
        )

    # Mirror set_device_properties's offline gating. If the node is
    # offline and the property is not RW_NV, reject with a named-property
    # error. If the node is offline and the property IS RW_NV, fall through:
    # mesh_service.set_desired_property creates an OFFLINE sync state, and the
    # sync-table record below makes it survive a restart.
    is_online = node.status == ConnectionStatus.ONLINE
    if not is_online:
        _, refused = _split_by_queueability(validation.valid_properties, learned)
        if refused:
            return SetSinglePropertyResponse(
                status="failed",
                sync_state=None,
                feature_set=feature_set,
                property=prop_name,
                value=coerced_value,
                failed_properties={"_node": [f"{feature_set}.{prop_name}: {WRITE_REFUSED_OFFLINE_MESSAGE}"]},
            )

    # Set via mesh service (notifies write observers for event logging).
    # When source attribution is provided, thread the four kwargs through so
    # PropertySyncManager can cache them on PropertySyncState.
    def _write(prop: str, value: Any) -> dict[str, Any]:
        undo_value = _undo_seed(store, node_id, feature_set, prop)
        if source is not None:
            return mesh_service.set_desired_property(
                config.device_id,
                feature_set,
                prop,
                value,
                source_kind=source[0],
                source_subsystem=source[1],
                source_actor=source_actor,
                client_ip=client_ip,
                auth_source=auth_source,
                request_id=request_id,
                undo_value=undo_value,
            )
        return mesh_service.set_desired_property(config.device_id, feature_set, prop, value, undo_value=undo_value)

    sync_state_dict = _write(prop_name, coerced_value)

    # The properties the pack's write policy says ride with this one, as the
    # batch door adds them. Each is a second write of the same batch, not a
    # second command, so it shares the attribution and lands in the sync
    # table beside the property.
    rider = WRITE_POLICIES.riders(feature_set, prop_name)
    rider_states = {name: _write(name, rider_value) for name, rider_value in rider.items()}

    # Expedited poll if pending -- only meaningful when the node is online.
    # Offline-queued writes create a sync state with syncStatus='offline' and
    # are delivered by the reconnect replay path, not by an expedited poll.
    # Key is camelCase because PropertySyncState.to_dict() serializes for the
    # FE; a snake_case typo here once made single-property writes silently
    # skip the expedited poll ("sync_status" instead of "syncStatus").
    if is_online and sync_state_dict.get("syncStatus") == "pending":
        mesh_service.request_expedited_poll(config.device_id)

    # NV persist (both online writes and offline-queued RW_NV writes persist here).
    nv_props = filter_nv_properties({feature_set: {prop_name: coerced_value, **rider}})
    if nv_props:
        merged = merge_nv_config(config.nv_config, nv_props)
        updated = replace(config, nv_config=merged)
        store.put(NodeConfig, node_id, updated, source="set_device_properties")

    record_desired(
        store,
        node_id,
        {feature_set: {prop_name: sync_state_dict, **rider_states}},
        source_kind=getattr(source[0], "value", None) if source else None,
        source_subsystem=getattr(source[1], "value", None) if source else None,
        learned=learned,
    )
    _notify_desired_recorded(on_desired_recorded, config.device_id)

    return SetSinglePropertyResponse(
        status="queued",
        sync_state=sync_state_dict,
        feature_set=feature_set,
        property=prop_name,
        value=coerced_value,
    )
