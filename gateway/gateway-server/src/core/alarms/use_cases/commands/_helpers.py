# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Shared helpers for alarm commands."""

from __future__ import annotations

import logging
from typing import TYPE_CHECKING

from src.core.alarms.gateway_derived import is_gateway_derived_alarm
from src.core.alarms.learned_alarms import LEARNED_ALARMS
from src.core.devices.exceptions.node_not_found import NodeNotFoundError
from src.core.devices.node_queries import get_config
from src.core.observability.use_cases.source_taxonomy import (
    SourceKind,
    SourceSubsystem,
)

if TYPE_CHECKING:
    from src.core.alarms.use_cases.alarm_manager import AlarmManager, AlarmRegistry
    from src.core.devices.ports import MeshServicePort, StorePort

log = logging.getLogger(__name__)


def _get_manager_or_404(alarm_registry: AlarmRegistry, node_id: str) -> AlarmManager:
    """Look up an AlarmManager by node ID, raising NodeNotFoundError if not found."""
    mgr = alarm_registry.get(node_id)
    if not mgr:
        raise NodeNotFoundError(node_id)
    return mgr


def _send_firmware_ack(
    mesh_service: MeshServicePort | None,
    store: StorePort | None,
    node_id: str,
    feature_set: str,
    alarm_id: int,
) -> None:
    """Best-effort firmware ack: route the set's ack property through the canonical write function.

    A compiled board takes its ack on ``alarms_ack``; a learned set on the
    property its application's spec names for the ack role, and none at all
    when the spec names none. A gateway-derived alarm has no bit on the node,
    so its acknowledgement writes nothing.
    """
    if not mesh_service or not store or is_gateway_derived_alarm(feature_set, alarm_id):
        return
    # set_single_property is imported at call time: a module-level import of
    # set_device_properties here would create an import cycle at startup.
    from src.core.devices.use_cases.commands.set_device_properties import set_single_property

    config = get_config(store, node_id)
    if not config:
        return
    ack_prop = LEARNED_ALARMS.ack_prop(config.device_id, feature_set, default="alarms_ack")
    if ack_prop is None:
        return
    ack_mask = 1 << alarm_id
    try:
        # Attribution: the firmware-side alarm ack is the follow-up write
        # triggered by an operator-initiated alarm acknowledgement, so the
        # provenance is OPERATOR/ALARM_ACK (matches the taxonomy's
        # ``"operator.alarm_ack"`` value).
        set_single_property(
            store=store,
            mesh_service=mesh_service,
            node_id=node_id,
            feature_set=feature_set,
            prop_name=ack_prop,
            value=ack_mask,
            source=(SourceKind.OPERATOR, SourceSubsystem.ALARM_ACK),
        )
    except Exception:  # noqa: BLE001  # best-effort fire-and-forget; swallow all failures
        log.warning(
            "Failed to send firmware ack for %s alarm_id=%d",
            node_id,
            alarm_id,
            exc_info=True,
        )
