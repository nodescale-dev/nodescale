# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Commands feature — domain types, constants, and pure functions.

No I/O, no external dependencies beyond mesh schema lookups.
Contains the sync state enum, property sync state dataclass, classification
constants, value comparison, and NV config helpers.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from enum import Enum
from typing import TYPE_CHECKING, Any

from src.mesh.feature_data import FEATURES
from src.mesh.feature_encoder import PropAccess
from src.mesh.features_desc import NODE_SET

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping

    from src.core.observability.use_cases.source_taxonomy import (
        SourceKind,
        SourceSubsystem,
    )

log = logging.getLogger(__name__)


# =============================================================================
#                              SYNC STATUS ENUM
# =============================================================================


class SyncStatus(Enum):
    """Sync status for a property between desired and reported.

    Two facts, not a state machine. For a persistent (RW_NV) property the
    gateway knows only whether the device has echoed the value back and whether
    the device is reachable, so those are the only states it keeps: ``PENDING``
    until the echo arrives, ``SYNCED`` once it does, ``OFFLINE`` while there is
    nobody to send to. A desired value rides *every* poll until it is echoed —
    there is no verify window, no backoff, and no attempt count, because none of
    them changed what the gateway did next.

    ``SENT`` and ``ERROR`` belong to the one-shot (RW, non-persistent) path,
    which keeps its fail-fast lifecycle: a one-shot is a statement about *now*,
    so it is never parked and never retried.
    """

    SYNCED = "synced"
    PENDING = "pending"
    SENT = "sent"
    ERROR = "error"
    OFFLINE = "offline"


# =============================================================================
#                           PROPERTY SYNC STATE
# =============================================================================


@dataclass
class PropertySyncState:
    """Track sync state for a single controllable property.

    This enables the Digital Twin UI pattern where users see both
    what they requested (desired) and what the device reports (reported),
    along with the synchronization status between them.

    Mutable (not frozen) because sync state transitions happen in-place.
    """

    desired: Any
    sync_status: SyncStatus
    access: PropAccess
    auto_captured: bool = False
    queued_at: float | None = None
    sent_at: float | None = None
    error_message: str | None = None
    # Source attribution — cached at create time so later transitions can re-emit.
    # Mutable so the drift re-queue / sync flows can re-stamp on resync.
    source_kind: SourceKind | None = None
    source_subsystem: SourceSubsystem | None = None
    request_id: str | None = None

    undo_value: Any = None
    """What the device last reported before this target was accepted.

    The seed for the operator's Undo: pressing it writes this value back. Held
    on the state rather than recomputed because by the time an operator reaches
    for Undo the device may have already converged, and "what it was before I
    touched it" is no longer derivable from anything live.

    ``None`` both when there is nothing to undo to and when the device has never
    reported the property; the two are not distinguished, because an Undo to a
    value the device never held is not an undo.

    Deliberately not ``previous_value``: that name is already an argument on the
    sync event port with different semantics (per-emit, not persisted), and both
    would be in scope together in the manager.
    """

    refused_code: int | None = None
    """CoAP code from the last poll that carried this property and was refused.

    A device answering 4.xx has *responded* — it received the write and
    declined it. That is a different fact from a poll that timed out, and
    without recording it the two are indistinguishable: under ride-every-poll
    both leave the property pending and re-sent, forever.

    Deliberately not a status. The property stays PENDING and keeps riding the
    poll, because a refusal is not proof the target is unreachable — firmware
    can decline a write it is momentarily not ready for and take it later. This
    is the evidence, not the verdict; the read surface turns it into one.

    Cleared whenever a later poll carrying the property succeeds, so it always
    describes the most recent send rather than accumulating history.
    """

    stuck_since: float | None = None
    """When this episode was first judged STUCK, or None if it has not been.

    A latch, and only a latch: the read surfaces compute ``stuck`` fresh from
    ``queued_at`` every time they are asked, so nothing reads this to decide
    whether a property *is* stuck. It exists so the event fires once per episode
    instead of once per poll — under ride-every-poll the condition stays true on
    every subsequent cycle, and an event per cycle would bury the log it exists
    to draw attention to.

    Cleared by ``mark_synced`` alongside the rest of the episode, so a property
    that gets stuck, recovers, and gets stuck again reports both.
    """

    refused_code_name: str | None = None
    """Printable form of ``refused_code`` (e.g. ``"4.00 Bad Request"``).

    Carried alongside the int because the wire code is ``(class << 5) | detail``
    and reconstructing the dotted name from it at the read surface would put a
    second decoder in the codebase.
    """

    app_refused_code: int | None = None
    """The code the node's application gave when it refused this write.

    A different fact from ``refused_code``. The CoAP exchange succeeded; the
    node's application then judged the group the write belongs to and declined
    it (``nodescale.dm.validate``), reporting the set, the code and a sequence in
    ``app.wrRefused``. So this survives the successful poll that clears
    ``refused_code``: it describes the value, not the last send.

    Cleared when the device reports the value back (``mark_synced``) and when
    the operator asks for a different value (``set_desired_property`` builds a
    fresh state). Asking again for the very value refused keeps it, because the
    node refuses that value again without saying so.
    """

    app_refused_value: Any = None
    """The desired value the application refused, when ``app_refused_code`` is set."""

    app_refusal_held: bool = False
    """The node remembers this refusal, so the value is not re-sent.

    A remembered refusal (a code from 1 to 253) is answered again on every
    send of the same value, without a new sequence, so re-sending it changes
    nothing and only costs airtime. A refusal the node does not remember (254,
    the application did not answer; 255, no application) may go the other way
    next time, so those keep riding the poll like any pending write.
    """

    def holds_app_refusal(self) -> bool:
        """True when this state's desired value is one the node will refuse again."""
        return self.app_refusal_held and values_equal(self.desired, self.app_refused_value)

    def clear_app_refusal(self) -> None:
        """Forget an application refusal (the node converged, or forgot it)."""
        self.app_refused_code = None
        self.app_refused_value = None
        self.app_refusal_held = False

    def mark_synced(self) -> None:
        """Transition to synced when reported == desired."""
        self.sync_status = SyncStatus.SYNCED
        self.error_message = None
        self.undo_value = None
        self.refused_code = None
        self.refused_code_name = None
        self.clear_app_refusal()
        self.stuck_since = None

    def mark_error(self, message: str) -> None:
        """Transition to error state with a descriptive message."""
        self.sync_status = SyncStatus.ERROR
        self.error_message = message

    def mark_offline(self) -> None:
        """Transition to offline when device goes offline.

        Only transitions properties whose delivery is still being driven —
        PENDING or SENT. Properties already SYNCED or in ERROR state remain
        unchanged.

        ``queued_at`` deliberately survives. It is the age an operator reads,
        and a write that has been waiting twenty minutes for a device to come
        back has been waiting twenty minutes; restarting the clock at the
        offline transition would report the outage as the write's age.
        """
        if self.sync_status in (SyncStatus.PENDING, SyncStatus.SENT):
            self.sync_status = SyncStatus.OFFLINE

    def to_dict(self) -> dict[str, Any]:
        """Serialize for API response (camelCase for frontend compatibility)."""
        return {
            "desired": self.desired,
            "syncStatus": self.sync_status.value,
            "access": self.access.name,
            "autoCaptured": self.auto_captured,
            "queuedAt": self.queued_at,
            "sentAt": self.sent_at,
            "errorMessage": self.error_message,
            "undoValue": self.undo_value,
        }


# =============================================================================
#                          CLASSIFICATION CONSTANTS
# =============================================================================

# Properties whose full lifecycle is owned by an external coordinator —
# the firmware rollout coordinator for fw*set/fwMainCmt, the identify-action
# handler for do_id. The sync manager dispatches writes for these but never
# polices their steady-state: it must skip Twin Wins drift re-enforcement
# (do not re-drive a target mid-rollout) AND skip NV auto-capture (their
# values are coordinator state, not persistent goals for nv_config).
#
# Note: state-reporting firmware never writes fw*set — it reports
# through the READ props fw*sta/fw*err/fwMainArm instead — so this carve-out
# is about WHO owns the write lifecycle, not protection against firmware
# writes.
#
# Distinct from PropAccess-driven fire-and-forget (see is_fire_and_forget):
# fire-and-forget describes WHAT the property is (RW, non-NV, self-clearing);
# orchestration-owned describes WHO governs it (a service outside this
# manager). Some orchestration-owned properties are RW_NV (fw*set, app.set),
# others are RW (do_id, fwMainCmt).
#
# Keyed by (feature set, property), not by name: a name is unique only inside
# its feature set, and the application goal is called plain ``set`` (in the
# ``app`` set, written by the rollout coordinator's app processor). Ask
# ``is_orchestration_owned`` rather than testing membership by hand.
ORCHESTRATION_OWNED: frozenset[tuple[str, str]] = frozenset(
    {
        (NODE_SET, "fwMainSet"),
        (NODE_SET, "fwCoprocSet"),
        (NODE_SET, "fwMainCmt"),
        (NODE_SET, "do_id"),
        ("app", "set"),
    }
)

# The firmware-target properties whose every write the canonical write
# function logs, so a target written by an unexpected actor can be attributed.
# ``fwMainCmt`` and ``do_id`` are orchestration-owned too and are not logged: the
# question is who writes a target.
FIRMWARE_TARGET_PROPS: frozenset[tuple[str, str]] = frozenset(
    {(NODE_SET, "fwMainSet"), (NODE_SET, "fwCoprocSet"), ("app", "set")}
)


def is_orchestration_owned(feature_set: str, prop_name: str) -> bool:
    """Whether an external coordinator owns *feature_set.prop_name*'s lifecycle."""
    return (feature_set, prop_name) in ORCHESTRATION_OWNED


# The verdict an operator reads when a one-shot did not reach the device.
#
# Cause-neutral by design: the gateway cannot tell a lost write from a
# lost response from a device that dropped off between the two, so it does not
# guess. It says what happened and what to do — and for a one-shot the recovery
# really is pressing the control again, because nothing is queued on the
# operator's behalf and nothing will retry for them.
ONE_SHOT_UNDELIVERED_MESSAGE = "Not delivered — try again"

# The two verdicts for a write the gateway refuses at the door, because the
# device is not there to take it and the value is not one firmware would keep.
#
# These are stated with the cause, unlike ONE_SHOT_UNDELIVERED_MESSAGE: at write
# time the gateway does know why, and an operator who is told the device is
# offline knows to stop pressing and go look at the radio. The two cases stay
# separate because they call for different things — a device that is offline was
# here and left, while a device that has never registered with this gateway may
# be one nobody has powered on yet.
WRITE_REFUSED_OFFLINE_MESSAGE = "Not delivered — device is offline"
WRITE_REFUSED_UNREGISTERED_MESSAGE = "Not delivered — device has not connected to this gateway"
# A write to a feature set the device's image leaves out (an optional set such
# as tagctl or thrdnet): the device would drop it, so it is never sent.
NOT_CARRIED_MESSAGE = "Not delivered — the device does not carry the {feature_set} feature set"
# A write of a setting only an application carries (PropDescriptor.app_only)
# to a node that has never reported it: a node whose firmware does not carry
# it skips the key without a word, and the write would wait for an echo that
# never comes, so it is never sent.
WRITE_REFUSED_NOT_REPORTED_MESSAGE = "Not sent: this node has not reported this setting; its firmware may not carry it"


def write_requires_reported(feature_set: str, prop_name: str) -> bool:
    """Whether a write of the property goes only to a node that has reported it.

    Every app_only property of the data model does: only an application on the
    node carries it, never a compiled image, so a node carries it only when it
    runs an application that registers it. The data model says which, so no
    pack names its properties here.
    """
    fs = FEATURES.get(feature_set)
    prop = fs.get_prop_by_name(prop_name) if fs is not None else None
    return prop is not None and prop.app_only


def split_not_reported(
    properties: dict[str, dict[str, Any]],
    has_reported: Callable[[str, str], bool],
) -> tuple[dict[str, dict[str, Any]], dict[str, dict[str, str]]]:
    """Take out the writes of settings the node must report first and has not.

    ``has_reported(feature_set, prop)`` answers for the node. Returns the rest
    of the batch and the refusals, ``{feature_set: {prop: reason}}``.
    """
    refused: dict[str, dict[str, str]] = {}
    for feature_set, props in properties.items():
        for prop_name in props:
            if write_requires_reported(feature_set, prop_name) and not has_reported(feature_set, prop_name):
                refused.setdefault(feature_set, {})[prop_name] = WRITE_REFUSED_NOT_REPORTED_MESSAGE
    if not refused:
        return properties, {}
    rest = {
        feature_set: {prop: value for prop, value in props.items() if prop not in refused.get(feature_set, {})}
        for feature_set, props in properties.items()
    }
    return {feature_set: props for feature_set, props in rest.items() if props}, refused


def reports_app_set(reported_app_cur: Any) -> bool:
    """Whether a node runs applications: it reports the ``app`` feature set,
    read here through ``app.cur`` (every node core reports it, ``""`` when no
    application runs), the same test the application rollout uses."""
    return reported_app_cur is not None


def is_fire_and_forget(access: PropAccess) -> bool:
    """Classify a property as fire-and-forget by access mode.

    A property is fire-and-forget when it is writable but does not
    persist to non-volatile storage. The firmware applies the value and
    typically resets the property to a sentinel; the gateway must mark
    the write SYNCED on the first successful send and exempt it from
    Twin Wins drift re-enforcement, because the device's reported value
    will diverge from the desired value by design.

    Args:
        access: PropAccess bitmask of the property descriptor.

    Returns:
        True iff the access bitmask equals exactly PropAccess.RW
        (PropAccess.READ | PropAccess.WRITE without PropAccess.NV).
    """
    return access == PropAccess.RW


# =============================================================================
#                          PURE COMPARISON FUNCTION
# =============================================================================


def values_equal(a: Any, b: Any) -> bool:
    """Compare two property values for sync verification.

    Strict equality is correct because both sides land on bit-identical
    clean decimals by the time they reach PropertySyncManager:

    - `desired` is stored at full float64 precision (e.g. 2.1 stays 2.1
      at the HTTP ingress boundary via `coerce_domain_properties`).
    - `reported` comes back from firmware as float32 widened to float64
      (e.g. 2.0999999...), then `decode_inbound` canonicalizes it via
      `:.7g` to 2.1 before it reaches the domain layer.

    Both sides therefore compare as bit-equal. A tolerance-based compare
    would mask real drift and mishandle NaN, so strict equality is used.
    """
    if a is None and b is None:
        return True
    if a is None or b is None:
        return False
    return bool(a == b)


# =============================================================================
#                          NV CONFIG HELPERS
# =============================================================================


def filter_nv_properties(
    properties: dict[str, dict[str, Any]],
    learned: Mapping[str, Any] | None = None,
) -> dict[str, dict[str, Any]]:
    """Filter a properties dict to only include NV-persistable properties.

    Takes the same nested structure used by set_properties() and returns
    only properties whose access level is RW_NV in features_desc.py,
    excluding ORCHESTRATION_OWNED names: those are not persistent goals —
    their lifecycle belongs to an external coordinator, so they must never
    be captured into ``config.nv_config`` (neither from a poll merge nor
    from the canonical write path) nor re-pushed to the device. The
    on-restart NV replay that was the other route for that is gone; the
    surviving exclusion is in ``desired_persistence``.

    Args:
        properties: {feature_set: {property_name: value}} dict
        learned: the sets learned from the node's bundle, by name. A set the
            compiled model lacks is read from here; None (the default, and
            what every ``nv_config`` caller passes) keeps compiled sets only.

    Returns:
        Same structure filtered to only RW_NV, non-orchestration-owned
        properties. Empty feature sets are omitted.
    """
    result: dict[str, dict[str, Any]] = {}

    for fs_name, props in properties.items():
        fs = FEATURES.get(fs_name) or (learned or {}).get(fs_name)
        if fs is None:
            continue

        nv_props: dict[str, Any] = {}
        for prop_name, value in props.items():
            if is_orchestration_owned(fs_name, prop_name):
                continue
            prop_desc = fs.get_prop_by_name(prop_name)
            if prop_desc is not None and prop_desc.access == PropAccess.RW_NV:
                nv_props[prop_name] = value

        if nv_props:
            result[fs_name] = nv_props

    return result


def merge_nv_config(
    existing: dict[str, dict[str, Any]] | None,
    new_props: dict[str, dict[str, Any]],
) -> dict[str, dict[str, Any]]:
    """Deep-merge new NV properties into an existing config dict.

    Per-feature-set merge: new properties overwrite existing ones at the
    property level, but don't remove unrelated properties in the same
    feature set.

    Args:
        existing: Current stored config (may be None for first write)
        new_props: New RW_NV properties to merge in

    Returns:
        Merged config dict
    """
    merged = dict(existing) if existing else {}

    for fs_name, props in new_props.items():
        if fs_name not in merged:
            merged[fs_name] = {}
        else:
            # Shallow copy so we don't mutate the DB object
            merged[fs_name] = dict(merged[fs_name])
        merged[fs_name].update(props)

    return merged


def get_nv_property_names() -> dict[str, set[Any]]:
    """Return {feature_set: {prop_names}} for all RW_NV properties.

    Queries the feature registry to identify which properties are
    non-volatile and read-write, suitable for auto-capture.
    """
    from src.mesh.features_desc import get_registry

    registry = get_registry()
    result: dict[str, set[Any]] = {}
    for fs in registry.feature_sets:
        nv_props = set()
        for prop in fs.properties:
            if prop.access & PropAccess.RW and prop.access & PropAccess.NV:
                nv_props.add(prop.name)
        if nv_props:
            result[fs.name] = nv_props
    return result
