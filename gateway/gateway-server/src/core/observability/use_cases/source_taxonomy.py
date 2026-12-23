# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Source attribution taxonomy for the unified commands system.

SourceKind is the top-level category — operator / system / sync / external.
SourceSubsystem identifies the specific origin within a kind. Neither takes a
free-form string. SourceKind is fixed; SourceSubsystem is an open vocabulary
(``src.core.shared.vocabularies``): its members are the core's subsystems, and a
pack registers its own by name in ``PackRegistration.vocabularies``.
"""

from __future__ import annotations

from enum import Enum

from src.core.shared.vocabularies import OpenVocabulary


class SourceKind(str, Enum):
    """Top-level source attribution categories."""

    OPERATOR = "operator"
    """Human-initiated action (button click, wizard, CLI)."""

    SYSTEM = "system"
    """Gateway logic decided (state machines, alarm rules, schedules)."""

    SYNC = "sync"
    """Reactive reconciliation (Twin Wins drift, NV replay, offline requeue)."""

    EXTERNAL = "external"
    """A caller outside the gateway, such as a cloud or an API client."""


class SourceSubsystem(OpenVocabulary):
    """Specific origin within a SourceKind. Format: <kind>.<subsystem>."""

    # OPERATOR
    PROPERTIES_PAGE = "operator.properties_page"
    DEVICE_CONTROL_TAB = "operator.device_control"
    FLEET_WIZARD = "operator.fleet_wizard"
    OTA_WIZARD = "operator.ota_wizard"
    MULTICAST_TAB = "operator.multicast_tab"
    """Operator started a multicast FOTA campaign from the Firmware section's Multicast tab."""
    WISUN_CARD = "operator.wisun_card"
    """Operator renamed the Wi-SUN network from the Wi-SUN card in Settings."""
    COMMISSIONING_WIZARD = "operator.commissioning_wizard"
    ALARM_ACK = "operator.alarm_ack"
    CLI_PASSTHROUGH = "operator.cli_passthrough"
    ADVANCED_PROPERTY_PAGE = "operator.advanced_property_page"
    IDENTIFY = "operator.identify"
    SITE_MAP = "operator.site_map"
    """Operator dragged a node to a new position on the site map."""

    SITE_OPS = "operator.site_ops"
    """A person drove this write from a site-operations command-line tool.

    Separate from COMMISSIONING_WIZARD: a person running a tool on site and a
    person clicking through the web wizard are different actors
    with different context, and an audit trail must not read them as the same
    one. It is also not
    CLI_PASSTHROUGH — that names a *node* CLI command relayed through the
    gateway, not a property write from an external operator tool."""

    AGENT = "operator.agent"
    """An AI assistant's agent wrote this, signed in with a person's agent key
    or a trusted cloud's agent token, and acting for that person.

    Its own subsystem because what an agent changed has to be told apart from
    what a person clicked: a reviewer asks "did the agent do this?" first. The
    session's auth_source says which token lane it came through; this says it
    was an agent's tool, whichever host ran it."""

    DEV_FIXTURE = "operator.dev_fixture"
    """A dev-only endpoint staged this write to produce a state on demand.

    Distinct from every other operator subsystem because it is the one write
    nobody meant as a change to the field: it exists so a divergent sync shape
    can be looked at. On a dev box the event stream carries both kinds at once,
    and a reader who cannot tell them apart is left wondering who set a
    property to a value nobody would choose. Never reachable in production —
    the routers that emit it are mounted only when DEV_ENABLE_DEV_ENDPOINTS."""

    # SYSTEM (gateway-decided discrete intents)
    ASSET_TAG_RULE = "system.asset_tag_rule"
    """Asset-tag rule engine applied a computed property change."""

    AUTOMATION = "system.automation"
    """A gateway rule set a node's property from other nodes' reports.

    A pack's automation (one node's report closing another node's output, for
    example) writes under this subsystem, so the audit trail tells a rule's
    write from a person's."""

    ALARM_RULE = "system.alarm_rule"
    """Alarm rule engine wrote an alarm-related property (ack, threshold clear)."""

    SCHEDULED_ACTION = "system.scheduled_action"
    """A time-triggered gateway action."""

    FIRMWARE_ROLLOUT = "system.firmware_rollout"
    """RolloutCoordinator dispatched a firmware chunk or final-verify write."""

    MFOTA = "system.mfota"
    """The multicast FOTA campaign service enrolled or released a node (``fwMainSet``)."""

    BULK_JOB_ORCHESTRATOR = "system.bulk_job_orchestrator"
    """BulkJobOrchestrator's tick loop wrote a per-device mode property."""

    BULK_COMMISSIONING = "system.bulk_commissioning"
    """BulkCommissioningService applied commissioning properties to a device."""

    # SYNC (reactive reconciliation)
    TWIN_WINS = "sync.twin_wins"
    NV_REPLAY_RECONNECT = "sync.nv_replay_reconnect"
    NV_AUTO_CAPTURE = "sync.nv_auto_capture"
    OFFLINE_REQUEUE = "sync.offline_requeue"
    POLL_OBSERVED = "sync.poll_observed"
