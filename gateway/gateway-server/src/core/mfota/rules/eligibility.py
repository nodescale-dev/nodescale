# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Which nodes a campaign enrolls by default, and which it cannot enroll at all.

Enrolling a node that cannot use the image costs nothing on the node: firmware
without the receiver treats a negative goal as none. So two conditions refuse a
node outright: an active Rollout owns its ``fw*set`` (§10.4), and the node is on
another mesh than the campaign's, where none of its datagrams reach. A bundle
adds a third: a node that reports no ``app`` set runs no applications, and has
no goal to enroll. Every other reason drops the node from the default selection
and leaves it selectable, which is also how an operator enrolls a node for the version it runs.

A bundle sent in its signed form adds a fourth: a node whose core is older than
the first release that reads a bundle's signature, which refuses a signed
bundle outright. The pack declares that release beside its receivers, under
``SIGNED_BUNDLES``; a device type that declares none is not refused for it.

A bundle sent unsigned crosses in transit (compressed) only when every node's
core expands it: the pack declares that release under ``TRANSIT_ROLE``
(``takes_transit``). Otherwise the campaign sends the bundle whole.

A bundle's campaign selects by application: by default the nodes that run that
application at another version. One running another application, or none, is
offered but not ticked. Pure.
"""

from __future__ import annotations

from collections.abc import Mapping
from typing import TYPE_CHECKING

from src.core.firmware.constants import APP_PROCESSOR
from src.core.firmware.rules import compare_versions, version_matches
from src.core.firmware.rules.image_targets import IMAGE_TARGETS, ImageApply
from src.core.mfota.schemas import MulticastCandidate

if TYPE_CHECKING:
    from src.core.mfota.entities import NodeFacts

# The key, beside the processors, under which a device type names the first main SoC release
# of its board whose core reads a bundle's signature. An older core refuses a signed bundle.
SIGNED_BUNDLES = "app-signed"

# The key, likewise, under which a device type names the first main SoC release of its board whose
# core expands a bundle in transit (.fpz, core.firmware.rules.bundle_transit), a
# target-5 campaign. An older core drops that target unseen.
TRANSIT_ROLE = "app-transit"

# What a product's packs declare: each device type whose firmware carries the
# receiver, with the first main SoC release of its board that does, per processor,
# and the first that reads a signed bundle (SIGNED_BUNDLES).
ReceiverRoles = Mapping[str, Mapping[str, str]]


def _tag(processor: str) -> str:
    """The short name a reason gives a target's version by ("Main")."""
    target = IMAGE_TARGETS.get(processor)
    return (target.tag or target.label) if target is not None else processor


def _receiver(processor: str) -> str:
    """The receiver a node needs for ``processor``'s image, in a reason."""
    if processor == APP_PROCESSOR:
        return "bundle receiver"
    target = IMAGE_TARGETS.get(processor)
    if target is None or target.apply is ImageApply.SELF:
        return "multicast receiver"
    return f"{target.label} multicast receiver"


def _app_name(app_id: str) -> str:
    return app_id.split("@", 1)[0]


def assess(
    node: NodeFacts,
    *,
    processor: str,
    version: str,
    in_rollout: bool,
    receiver_roles: ReceiverRoles,
    mesh_id: str | None = None,
    signed: bool = False,
) -> MulticastCandidate:
    """Classify one node for a campaign.

    ``receiver_roles`` are the device types whose firmware carries the receiver,
    each with its board's first receiving main SoC release per processor. The
    product's packs declare them: which boards run it, and from which release,
    is a pack's fact, and a product that declares none enrolls nothing by default. ``mesh_id`` is the campaign's mesh; a
    node last polled on another cannot be enrolled. A node not yet polled has
    no mesh and is let through, as a node with no version reported is.
    ``signed`` is whether the campaign sends a bundle's signed form; a node whose
    core is older than its device type's ``SIGNED_BUNDLES`` release cannot be enrolled.
    """
    declared = receiver_roles.get(node.device_type or "", {})
    first = declared.get(processor)
    first_signed = declared.get(SIGNED_BUNDLES) if signed and processor == APP_PROCESSOR else None
    core = IMAGE_TARGETS.self_target()
    core_cur = node.core_cur
    core_tag = _tag(core.id) if core is not None else "core"
    reason: str | None = None
    selectable = True
    if in_rollout:
        reason, selectable = "in an active rollout", False
    elif mesh_id is not None and node.mesh_id is not None and node.mesh_id != mesh_id:
        reason, selectable = f"on the {node.mesh_id} mesh", False
    elif processor == "app" and node.runs_apps is False:
        reason, selectable = "runs no applications", False
    elif first_signed is not None and core_cur is not None and compare_versions(f"{core_cur:g}", first_signed) < 0:
        reason, selectable = f"{core_tag} {core_cur:g} cannot read a signed bundle (needs {first_signed}+)", False
    elif first is None:
        reason = f"{node.device_type} has no multicast receiver" if node.device_type else "device type not reported yet"
    elif core_cur is None:
        reason = "firmware version not reported yet"
    elif compare_versions(f"{core_cur:g}", first) < 0:
        reason = f"{core_tag} {core_cur:g} has no {_receiver(processor)} (needs {first}+)"
    elif processor == "app":
        reason = _app_reason(node.app_cur, version)
    elif node.cur is None:
        reason = f"{_tag(processor)} version not reported yet"
    elif isinstance(node.cur, int | float) and version_matches(node.cur, float(version)):
        reason = f"already runs {version}"
    return MulticastCandidate(
        node_id=node.node_id,
        name=node.name,
        device_type=node.device_type,
        main_cur=core_cur,
        coproc_cur=_first_fed_version(node),
        versions=dict(node.versions),
        app_cur=node.app_cur,
        online=node.online,
        mesh_id=node.mesh_id,
        eligible=reason is None,
        selectable=selectable,
        reason=reason,
    )


def _first_fed_version(node: NodeFacts) -> float | None:
    fed = next((t for t in IMAGE_TARGETS.all() if t.apply is ImageApply.FED), None)
    return node.versions.get(fed.id) if fed is not None else None


def takes_transit(node: NodeFacts, receiver_roles: ReceiverRoles) -> bool:
    """Whether the node's core expands a bundle in transit (a target-5 campaign).

    A core before it drops the campaign unseen, so one node that does not, or
    whose version is not yet reported, means the campaign sends the bundle whole.
    """
    first = receiver_roles.get(node.device_type or "", {}).get(TRANSIT_ROLE)
    return first is not None and node.core_cur is not None and compare_versions(f"{node.core_cur:g}", first) >= 0


def _app_reason(app_cur: str | None, app_id: str) -> str | None:
    """Why a node is not ticked for the bundle ``app_id`` by default, or None if it is."""
    if app_cur is None:
        return "runs no application"
    if app_cur == app_id:
        return f"already runs {app_id}"
    if _app_name(app_cur) != _app_name(app_id):
        return f"runs {app_cur}"
    return None
