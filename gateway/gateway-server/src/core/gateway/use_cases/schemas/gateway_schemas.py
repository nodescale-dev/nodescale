# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Gateway feature Pydantic schemas."""

from datetime import datetime
from enum import Enum
from typing import Any, Literal, Optional

from pydantic import Field, SecretStr, field_validator

from src.core.gateway.rules.thread_joining import (
    JOINER_TIMEOUT_DEFAULT_S,
    JOINER_TIMEOUT_MAX_S,
    JOINER_TIMEOUT_MIN_S,
    normalize_eui64,
    normalize_pskd,
)
from src.core.gateway.rules.wsbrd_conf import is_valid_network_name
from src.core.shared.schemas.camel_model import CamelModel


class ServiceStatus(str, Enum):
    """Network service status values."""

    OFFLINE = "offline"
    ONLINE = "online"
    ACTIVE = "active"
    INACTIVE = "inactive"
    UNAVAILABLE = "unavailable"
    STARTING = "starting"


class CoreNetworkStatus(CamelModel):
    """Network connectivity status for gateway services: the core's, the mesh.

    A pack that adds status rows (``PackRegistration.status_rows``) gives a
    wider model, naming each row's key, on the model it gives the
    ``gateway_status`` response-model slot.
    """

    mesh: Optional[ServiceStatus] = Field(None, description="Mesh network status")


class RcpLastFatalInfo(CamelModel):
    """Details of the most recent RCP FATAL event.

    Carries only the wsbrd-emitted enum name (e.g. ``ECRC``, ``EBUG``,
    ``ENOMEM``). wsbrd v2.7 emits no hex code on the wire — its
    ``FATAL("rcp error %s", hif_fatal_str(err))`` writes just the
    short string from ``hif_fatal_names`` — so there is no numeric
    code field to surface here.
    """

    at_epoch: float = Field(description="Unix epoch timestamp when the FATAL was observed")
    name: str = Field(description="wsbrd enum name (e.g. ECRC, EBUG, ENOMEM, EINVAL_HOSTAPI)")


class RcpHealthStatus(CamelModel):
    """RCP (Radio Co-Processor) health summary from the RCPHealthMonitor.

    Populated only when the monitor has been started (wsbrd container is running).
    Null fields mean the monitor has not yet observed any FATAL events.
    """

    fatal_count_24h: int = Field(0, description="Number of RCP FATAL events in the rolling 24h window")
    last_fatal: Optional[RcpLastFatalInfo] = Field(
        None, description="Details of the most recent RCP FATAL event, or null if none observed"
    )


class FgetPayloadNodeEntry(CamelModel):
    """Maximum observed fget payload for a single mesh node."""

    device_id: str = Field(description="Node MAC address string")
    bytes: int = Field(description="Maximum payload size observed in bytes")
    observed_at: float = Field(description="Unix epoch timestamp of the observation")


class FgetPayloadMonitorStatus(CamelModel):
    """Fget payload monitor status — tracks per-node CBOR payload sizes against
    the firmware's 1024-byte encoder buffer ceiling.

    Populated only when at least one node has been polled successfully since boot.
    """

    firmware_buffer_bytes: int = Field(description="Firmware CBOR encoder buffer ceiling in bytes")
    warn_threshold_bytes: int = Field(description="80% threshold — first alert level")
    alert_threshold_bytes: int = Field(description="95% threshold — second alert level")
    max_observed_payload_per_node: list[FgetPayloadNodeEntry] = Field(
        default_factory=list,
        description="Per-node maximum observed payload over the 24h sliding window",
    )


class StuckNodeStatus(CamelModel):
    """One node whose CoAP transport is wedged, with the errno that wedged it.

    ``MeshGateway`` tracks a per-node stuck state keyed on the four errnos in
    ``STUCK_TRANSPORT_ERRNOS``. A node in this list is not merely offline: the
    socket send path is failing for it specifically, which is a different fault
    and a different fix from a node that simply stopped answering.
    """

    device_id: str = Field(description="MAC of the node whose transport is stuck")
    stuck_duration_sec: float = Field(description="Seconds the node has been stuck, to 0.1s")
    errno: int = Field(description="Numeric errno the send path last returned for this node")
    errno_name: str = Field(description="Symbolic errno name, e.g. EHOSTUNREACH")


class CoapContextStatus(CamelModel):
    """CoAP context reset state surfaced on the gateway status response.

    Reflects the in-memory bookkeeping the MeshGateway maintains around the
    CoAP context reset, which every mesh shares: the gateway has one CoAP
    socket for all of them. ``resetCount`` is the lifetime
    counter; ``resetCount24h`` filters the in-memory history deque to the
    rolling 24h window so the UI can show a "recent activity" badge without
    requiring a separate query.

    Trigger values are constrained to the set MeshGateway can produce today:
    ``recvq_stall`` for the receive-queue watchdog (dead socket reader),
    ``recvq_growth`` for the fast reader check a stuck-transport errno arms,
    and ``unknown`` as the conservative fallback when no trigger has been set.
    A value MeshGateway records that is missing here fails every status read
    until the next reset, so the two lists move together (a unit test reads
    the gateway's assignments and checks each one against this field).
    """

    reset_count: int = Field(description="Lifetime count of completed context resets")
    reset_count24h: int = Field(description="Completed resets in the rolling 24h window")
    last_reset_at: Optional[datetime] = Field(None, description="UTC timestamp of the last completed context reset")
    last_reset_trigger: Optional[
        Literal[
            "recvq_stall",
            "recvq_growth",
            "unknown",
        ]
    ] = Field(None, description="Trigger string recorded for the last reset")
    reset_in_progress: bool = Field(description="True while a context reset is mid-flight")
    # --- fget payload monitor (null = monitor not started) ---
    fget_payload_monitor: Optional[FgetPayloadMonitorStatus] = Field(
        None, description="Per-node fget payload sizes against the firmware buffer ceiling"
    )
    reset_downtime_ms24h: int = Field(
        0,
        description=(
            "Summed measured duration of completed context resets in the rolling 24h window. "
            "Measured from the reset log's own durationMs, not estimated."
        ),
    )
    # --- The per-node half of "the transport is unhealthy" ---
    #
    # resetCount says the transport is in trouble; these say
    # WHICH nodes, and with what errno. That question was answerable only from
    # the diag socket, so the card that reports the instability could not name
    # its subjects. Defaults keep every existing constructor call valid.
    stuck_nodes: list[StuckNodeStatus] = Field(
        default_factory=list,
        description="Nodes whose CoAP transport is currently wedged (empty when healthy)",
    )
    stuck_nodes_count: int = Field(0, description="Number of nodes with a wedged transport")


class MeshHealthSummary(CamelModel):
    """Operator-facing verdict on mesh health, with the reasoning attached.

    The gateway owns this presentation: the frontend renders
    ``headline`` / ``detail`` / ``action`` verbatim and never re-derives them
    from raw counters. ``verdict`` drives colour and icon only — those remain
    a render-time concern per ISA-101.

    Ordered by severity: ``ok`` < ``fair`` < ``degraded`` < ``unstable`` <
    ``down``. ``ok`` / ``fair`` / ``degraded`` grade the share of active rows
    answering (above 90% / above 60% / the rest); ``unstable`` and ``down``
    are transport states that outrank it. ``unknown`` means the mesh service
    has not reported yet.
    """

    verdict: Literal["ok", "fair", "degraded", "unstable", "down", "unknown"] = Field(
        description="Severity verdict; drives the state word and the card's colour"
    )
    headline: str = Field(description="One-sentence operator-readable statement of what is happening")
    detail: Optional[str] = Field(None, description="Consequence — what this costs the fleet, in plain terms")
    action: Optional[str] = Field(None, description="The next thing an operator should do, or null when none is needed")
    issues: list[str] = Field(
        default_factory=list,
        description="Itemised findings behind the verdict; empty when healthy",
    )


class MeshStatus(CamelModel):
    """One radio's mesh: what it runs, its state, and its health, graded by itself.

    A gateway reports one per radio, a radio that is off included. Nothing is
    summed or graded across radios: each mesh has its own nodes, poll cycles
    and border router, and one mesh's outage is not hidden behind another's
    health.

    ``state`` is, most severe first: ``disabled`` (the radio runs no protocol),
    ``faulted`` (its border router's radio service is not running, or its
    transmitter is wedged), ``no_route`` (every node polled failed with no
    route to host), ``stalled`` (a poll cycle in which none of its nodes
    answered), else ``up``.
    """

    radio: str = Field(description="The radio's id: subghz or 2p4ghz")
    protocol: Optional[Literal["wisun", "thread"]] = Field(
        None, description="The protocol the radio runs; null when it is off"
    )
    state: Literal["disabled", "faulted", "no_route", "stalled", "up"] = Field(
        description="The mesh's state, most severe first"
    )
    registered_node_count: int = Field(0, description="Nodes registered on this mesh")
    online_node_count: int = Field(0, description="Of those, the nodes currently answering")
    expected_down_count: int = Field(
        0, description="Of those, the nodes inside a gateway-initiated reboot or firmware-install window"
    )
    last_poll: Optional[datetime] = Field(None, description="When this mesh's last poll cycle ended")
    polling_interval: Optional[float] = Field(None, description="Seconds this mesh pauses between poll cycles")
    cycle_period: Optional[float] = Field(
        None,
        description=(
            "Mean seconds from one poll cycle's end to the next's (the pause plus the sweep), "
            "over the last 3 cycles; null until 3 have finished"
        ),
    )
    stall_cycles: int = Field(
        0,
        description=(
            "Consecutive poll cycles in which none of this mesh's nodes answered (0 when healthy). "
            "Health only: the gateway does not reset anything on it."
        ),
    )
    stall_seconds: Optional[float] = Field(
        None, description="While stalled, seconds since a node on this mesh last answered; null when not"
    )
    no_route_since: Optional[datetime] = Field(
        None,
        description=(
            "When the gateway lost its route to this mesh: in a poll cycle every node polled failed "
            "with ENETUNREACH or EHOSTUNREACH. Null while it has a route. A CoAP context reset cannot fix it."
        ),
    )
    poll_success_rate_pct: Optional[float] = Field(
        None, description="The share of this mesh's polls answered, 0-100; null before any poll"
    )
    last_any_response: Optional[datetime] = Field(None, description="When a node on this mesh last answered")
    poller_health: Literal["ok", "down", "unknown"] = Field(
        "unknown",
        description=(
            "ok while a node on this mesh answered within two minutes; down when polls go out and none "
            "come back; unknown before any poll"
        ),
    )
    tx_wedge_active: Optional[bool] = Field(
        None,
        description=(
            "True while this mesh's border router has stopped transmitting. A context reset does not "
            "clear it; restarting the border router does. Null when no detector watches this mesh."
        ),
    )
    rcp_health: Optional[RcpHealthStatus] = Field(
        None, description="This radio's RCP FATAL event counts; null when nothing watches its RCP log"
    )
    mesh_health: Optional[MeshHealthSummary] = Field(
        None, description="The operator-facing verdict on this mesh; null for a radio that is off"
    )


class CoreGatewayStatus(CamelModel):
    """The core's gateway status response: what ``GET /api/v1/gateway/status`` serves.

    A pack that adds status rows gives a subclass in the ``gateway_status``
    response-model slot whose ``network_status`` names them.
    """

    uptime: float = Field(description="Uptime in seconds")
    time_zone: str
    network_status: CoreNetworkStatus = Field(
        description="Network connectivity status: the mesh, and each status row the packs add"
    )
    lat: Optional[float] = Field(None, description="Site latitude; null when the site location is not set")
    lng: Optional[float] = Field(None, description="Site longitude; null when the site location is not set")
    location_set: bool = Field(
        False, description="Whether someone has set the site location. False means lat/lng are null, not defaulted"
    )
    site_name: str
    gateway_id: str = Field(description="Hardware-based gateway identifier")
    online_node_count: int = Field(0, description="Nodes currently answering, on every mesh")
    registered_node_count: int = Field(0, description="Nodes registered, on every mesh")
    coap_context: Optional[CoapContextStatus] = Field(
        None, description="CoAP context reset state (null when mesh service is unavailable)"
    )
    meshes: list[MeshStatus] = Field(
        default_factory=list, description="Each radio's mesh, in radio order, a radio that is off included"
    )


class CoreGatewaySettingsResponse(CamelModel):
    """The core's gateway-settings response: what ``GET /api/v1/gateway/settings`` serves.

    A pack that adds settings of its own gives a wider model in the
    ``gateway_settings`` response-model slot; the route validates this
    response into that model, so a field the pack adds and the core does not
    fill takes the pack model's default. A pack model that declares its own
    fields beside these, rather than subclassing, must mirror any field
    change here.
    """

    gateway_lat: Optional[float] = Field(None, description="Site latitude; null when the site location is not set")
    gateway_lng: Optional[float] = Field(None, description="Site longitude; null when the site location is not set")
    location_set: bool = Field(
        False,
        description="Whether someone has set the site location. False means the coordinates are null, not defaulted",
    )
    gateway_timezone: Optional[str] = None
    site_name: Optional[str] = None
    site_notes: Optional[str] = None
    temperature_unit: str = "C"
    length_unit: str = "m"
    view_model_cache_enabled: bool = True


#: Longest site note the API accepts. One shared paragraph of contacts, gate
#: codes and access warnings — generous enough that nobody has to abbreviate,
#: bounded so a stuck client cannot write a novel into a column that every
#: settings read returns.
MAX_SITE_NOTES_LENGTH = 4000


class GatewaySettingsUpdateRequest(CamelModel):
    """Request schema for updating gateway settings."""

    gateway_lat: Optional[float] = None
    gateway_lng: Optional[float] = None
    gateway_timezone: Optional[str] = None
    site_name: Optional[str] = None
    temperature_unit: Optional[str] = None


class GatewaySettingsUpdateResponse(CamelModel):
    """Response schema for gateway settings update."""

    status: str


class ViewModelCacheUpdateRequest(CamelModel):
    """Request schema for updating view-model cache toggle."""

    view_model_cache_enabled: bool


class ViewModelCacheUpdateResponse(CamelModel):
    """Response schema for view-model cache toggle update."""

    status: str
    view_model_cache_enabled: bool


class GatewaySiteNameUpdateRequest(CamelModel):
    """Request schema for updating site name."""

    site_name: str = Field(..., min_length=1, max_length=100, description="New site name")


class GatewaySiteNameUpdateResponse(CamelModel):
    """Response schema for site name update."""

    status: str
    old_site_name: str
    new_site_name: str
    message: str


class GatewaySiteNotesUpdateRequest(CamelModel):
    """Request schema for updating the site note.

    Optional and nullable: clearing the note is a real thing to want to do, so
    it has to be expressible. The service stores blank as NULL.
    """

    site_notes: Optional[str] = Field(
        default=None,
        max_length=MAX_SITE_NOTES_LENGTH,
        description="Free text for the whole site — contacts, gate codes, access warnings.",
    )


class GatewaySiteNotesUpdateResponse(CamelModel):
    """Response schema for a site-note update."""

    status: str
    site_notes: Optional[str] = None


class GatewayLocationUpdateRequest(CamelModel):
    """Request schema for updating gateway location."""

    gateway_lat: float = Field(..., ge=-90, le=90, description="Latitude")
    gateway_lng: float = Field(..., ge=-180, le=180, description="Longitude")


class GatewayLocationUpdateResponse(CamelModel):
    """Response schema for location update."""

    status: str
    old_lat: Optional[float]
    old_lng: Optional[float]
    new_lat: float
    new_lng: float
    message: str


class GatewayTimezoneUpdateRequest(CamelModel):
    """Request schema for updating timezone."""

    gateway_timezone: str = Field(..., min_length=1, description="IANA timezone name")


class GatewayTimezoneUpdateResponse(CamelModel):
    """Response schema for timezone update."""

    status: str
    old_timezone: str
    new_timezone: str
    message: str


class CoreGatewayDisplayUnitsUpdateRequest(CamelModel):
    """The core's display-units write: what ``PUT /api/v1/gateway/display-units`` takes.

    A pack that adds a display unit (``PackRegistration.display_units``)
    gives a wider model, with the unit's field, in the
    ``display_units_request`` response-model slot.
    """

    temperature_unit: str = Field(..., pattern="^[CF]$", description="C or F")
    length_unit: str = Field(..., pattern="^(m|ft)$", description="m or ft")


class CoreGatewayDisplayUnitsUpdateResponse(CamelModel):
    """The core's answer to a display-units write.

    A pack that adds a display unit gives a wider model, with the unit's
    field, in the ``display_units_response`` response-model slot.
    """

    status: str
    temperature_unit: str
    length_unit: str
    message: str


class RCPResetRequest(CamelModel):
    """Request schema for RCP reset operation."""

    confirm: bool = Field(..., description="Must be true to proceed")
    mesh: Literal["subghz", "2p4ghz"] | None = Field(
        None,
        description="The radio to restart; the path names it, and this field, if given, must match (deprecated)",
    )


class RCPResetResponse(CamelModel):
    """Response schema for RCP reset operation."""

    step: str = Field(..., description="Current/completed step")
    status: str = Field(..., description="success or failed")
    error: Optional[str] = None
    error_type: Optional[str] = None
    service_status: str
    duration: Optional[str] = None


class MeshJoinString(CamelModel):
    """A Thread mesh's join string, for its owner to type into each node.

    It holds the network key: anyone with it can join the network.
    """

    mesh: str = Field(..., description="The radio whose mesh this is")
    join_string: str = Field(..., description="The active dataset, as hex. Holds the network key.")
    commands: list[str] = Field(..., description="What to type on each node's console, in order")


class ThreadJoinerAdd(CamelModel):
    """A new node for the Thread mesh's commissioner to admit, by its EUI-64 and joining code.

    The joining code is a secret: it goes to the radio and nowhere else, and
    no response, log line or record carries it.
    """

    eui64: str = Field(..., description="The node's Thread factory EUI-64: 16 hex digits")
    pskd: SecretStr = Field(
        ...,
        description=(
            "The node's joining code (Thread PSKd): 6 to 32 characters, A to Z and 0 to 9 without I, O, Q "
            "or Z; lower case is taken as upper case"
        ),
    )
    timeout_s: int = Field(
        JOINER_TIMEOUT_DEFAULT_S,
        ge=JOINER_TIMEOUT_MIN_S,
        le=JOINER_TIMEOUT_MAX_S,
        description="How many seconds the node is admitted for",
    )

    @field_validator("eui64")
    @classmethod
    def _eui64(cls, value: str) -> str:
        return normalize_eui64(value)

    @field_validator("pskd")
    @classmethod
    def _pskd(cls, value: SecretStr) -> SecretStr:
        return SecretStr(normalize_pskd(value.get_secret_value()))


ThreadJoinerState = Literal["pending", "joined", "expired"]


class ThreadJoiner(CamelModel):
    """A node this gateway's commissioner was told to admit. Never its joining code."""

    eui64: str = Field(..., description="The node's Thread factory EUI-64: 16 lowercase hex digits")
    added_at: datetime = Field(..., description="When it was added")
    expires_at: datetime = Field(..., description="When the commissioner stops admitting it")
    state: ThreadJoinerState = Field(
        ...,
        description=(
            "joined: a node with this EUI-64 has registered with the gateway on this mesh since it was added; "
            "expired: its window ended first; pending: neither yet"
        ),
    )
    device_id: Optional[str] = Field(None, description="The joined node's device id, once it has joined")


class ThreadJoinerList(CamelModel):
    """The nodes this gateway added to a Thread mesh's commissioner since it started, and the commissioner's state."""

    mesh: str = Field(..., description="The radio whose mesh this is")
    commissioner: Literal["disabled", "petitioning", "active", "unsupported", "unavailable"] = Field(
        ...,
        description=(
            "The commissioner's state. A pending node is admitted only while it is active: after a restart of the "
            "radio it is disabled, and the node must be added again"
        ),
    )
    joiners: list[ThreadJoiner] = Field(..., description="Most recently added first")


class ThreadJoinerRemoved(CamelModel):
    """A node the commissioner no longer admits."""

    mesh: str = Field(..., description="The radio whose mesh this is")
    eui64: str = Field(..., description="The node's Thread factory EUI-64: 16 lowercase hex digits")
    was_listed: bool = Field(..., description="Whether it was on this gateway's list")


class BorderRouterActionResponse(CamelModel):
    """Response schema for wsbrd border-router network-refresh actions."""

    status: str = Field(..., description="success or failed")
    message: str = Field(..., description="Human-readable result detail")


class BorderRouterCapabilities(CamelModel):
    """What this gateway's mesh border router can tell the gateway.

    Read by the web to decide what a mesh view may claim — whether a node's
    depth is exact, whether per-link quality exists beyond the gateway's own
    links, which refresh actions to offer — instead of branching on ``kind``.
    """

    technology: Literal["wisun", "thread"] = Field(..., description="Mesh technology the border router speaks")
    passive_full_topology: bool = Field(
        ..., description="The whole routing graph is readable without querying the mesh"
    )
    has_parent_hierarchy: bool = Field(
        ..., description="Every node has a ranked parent, so mesh depth is exact rather than derived"
    )
    mesh_wide_link_metrics: bool = Field(
        ..., description="Per-link quality is reported for links the gateway is not itself on"
    )
    refresh_operations: list[Literal["pan_version_increment", "rpl_dodag_version_increment"]] = Field(
        ..., description="Stack-specific network-refresh actions this border router offers"
    )
    max_routing_nodes: Optional[int] = Field(
        ..., description="Hard cap on routing-capable nodes, or null when the stack has none"
    )


class BorderRouterInfo(CamelModel):
    """One mesh the gateway runs: its radio, its border router, and what it can do."""

    mesh: Literal["subghz", "2p4ghz"] = Field(..., description="The radio the mesh runs on, which is its id")
    kind: Literal["wsbrd", "openthread", "mock"] = Field(
        ..., description="The mesh's border router: wsbrd, openthread or mock (the in-memory fleet)"
    )
    capabilities: BorderRouterCapabilities


class GatewayResetAllMeshStatsResponse(CamelModel):
    """Response schema for mesh stats reset operation."""

    status: str
    total_nodes: int
    reset_count: int
    skipped_count: int
    message: str


class CoapResetEvent(CamelModel):
    """One entry from the in-memory CoAP context-reset ring buffer.

    Field presence depends on the event type: ``started`` carries
    ``trigger``/``reset_number``/``stall_cycles``/``forensics``,
    ``completed`` carries ``trigger``/``duration_ms``, ``failed`` carries
    ``error``.
    """

    ts: float = Field(description="Unix epoch seconds when the event was recorded")
    type: Literal["started", "completed", "failed"] = Field(description="Reset lifecycle event type")
    trigger: Optional[str] = Field(None, description="What fired the reset (recvq_stall, recvq_growth)")
    reset_number: Optional[int] = Field(None, description="Lifetime reset ordinal (started events)")
    stall_cycles: Optional[dict[str, int]] = Field(
        None, description="Each mesh's consecutive all-timeout poll cycles at reset time, by mesh (started events)"
    )
    duration_ms: Optional[int] = Field(None, description="Reset duration (completed events)")
    error: Optional[str] = Field(None, description="Failure detail (failed events)")
    forensics: Optional[dict[str, Any]] = Field(
        None, description="Pre-reset symptom snapshot: recvq depth, failure histogram, stall age, wedge state"
    )


class CoapResetHistoryResponse(CamelModel):
    """Recent CoAP context-reset history (bounded ring, oldest first)."""

    resets: list[CoapResetEvent]
    count: int = Field(description="Number of entries returned")


# ---------------------------------------------------------------------------
# Wi-SUN network settings
# ---------------------------------------------------------------------------

WisunSize = Literal["CERT", "SMALL", "MEDIUM", "LARGE", "XLARGE", "AUTO"]

WisunRadioState = Literal["running", "starting", "restarting", "stopped", "unknown"]

WisunUnavailableReason = Literal["config_not_mounted", "config_missing", "config_unreadable"]

WisunVerdict = Literal[
    "none",
    "settings_unavailable",
    "config_invalid",
    "name_unconfigured",
    "name_changed_outside",
    "restart_needed_size",
    "cannot_start_name_mismatch",
    "radio_restarting",
    "radio_starting",
    "radio_stopped",
    "radio_state_unknown",
]

WisunNoticeTone = Literal["none", "info", "warning", "error"]

WisunActionId = Literal[
    "start_radio",
    "restart_radio",
    "rename_network",
    "use_saved_name_and_start",
    "restore_stored_name_and_start",
]


WisunOperationKind = Literal[
    "size_change", "radio_start", "radio_restart", "rename_switch", "use_saved_name", "restore_stored_name"
]

WisunOperationStepState = Literal["pending", "active", "done", "failed"]

WisunOperationResult = Literal["applied", "rolled_back", "rollback_failed", "restore_failed", "failed"]

WisunOperationTone = Literal["success", "warning", "error"]


class WisunOperationStep(CamelModel):
    """One step of a running or finished operation, as the progress dialog lists it."""

    id: str = Field(description="Stable step id, e.g. 'save', 'restart', 'check', 'undo_save'")
    label: str = Field(description="Server-written text for the step in its current state; render verbatim")
    state: WisunOperationStepState


class WisunOperationView(CamelModel):
    """A change to the mesh radio running on the gateway, or the last one to finish.

    A size change, a radio start or restart, a rename's switch to its new
    name (``rename_switch``, which the rename itself also reports), or a
    recovery of a radio that cannot start because its saved name and its
    stored network data disagree (``use_saved_name``, ``restore_stored_name``).

    Held in memory only: it is how the page follows a change it started, not
    a record. After a gateway-server restart there is none, and the card's
    live facts show where things stand.
    """

    id: str = Field(description="Unique per operation, so the client can tell a new one from the last")
    kind: WisunOperationKind
    name: Optional[str] = Field(
        None,
        description="The network name it moves the radio to, for a rename_switch or a recovery (use_saved_name, "
        "restore_stored_name); null for the others",
    )
    step: Optional[str] = Field(None, description="Id of the step running now; null once finished")
    steps: list[WisunOperationStep] = Field(description="Every step so far and to come, in order")
    progress: int = Field(description="Share of the steps done, 0-100, for the progress bar")
    started_at: datetime = Field(description="When the operation began")
    finished_at: Optional[datetime] = Field(None, description="When it finished; null while running")
    result: Optional[WisunOperationResult] = Field(
        None,
        description=(
            "Null while running. applied: done. rolled_back: it failed and the old settings are back in use. "
            "rollback_failed: the old settings are back but the radio is not running. restore_failed: the "
            "old settings could not be put back. failed: it did not work and there was nothing to undo."
        ),
    )
    tone: Optional[WisunOperationTone] = Field(None, description="Severity of the result; null while running")
    headline: Optional[str] = Field(None, description="Server-written result headline; null while running")
    detail: Optional[str] = Field(None, description="Server-written result text; null while running")
    error: Optional[str] = Field(
        None, description="The technical cause when it did not work, for support; null otherwise"
    )


class WisunOperationStarted(CamelModel):
    """The answer to a request that starts an operation.

    202 with ``operation`` when the gateway started it; 200 with ``message``
    and no operation when there was nothing to do.
    """

    operation: Optional[WisunOperationView] = None
    message: Optional[str] = Field(None, description="Server-written text when nothing was started")


class WisunNetworkName(CamelModel):
    """The Wi-SUN network name: saved, running, and the one wsbrd stored."""

    configured: Optional[str] = Field(
        None,
        description=(
            "The name in wsbrd.conf, decoded. When the file holds a name the radio cannot read, the text as "
            "written. Null when the file has no name or cannot be read."
        ),
    )
    running: Optional[str] = Field(None, description="The name the running radio uses; null when it is not running")
    stored: Optional[str] = Field(
        None,
        description=(
            "The name wsbrd's saved network data belongs to (br-info). The radio refuses to start under any "
            "other name. Null when unknown."
        ),
    )
    note: Optional[str] = Field(None, description="Server-written line shown under the name; render verbatim")


WisunOfferedSize = Literal["SMALL", "MEDIUM", "LARGE"]


class WisunSizeOption(CamelModel):
    """A size the card offers, with the text to show for it."""

    value: WisunOfferedSize
    word: str = Field(description='The size in a sentence, e.g. "Large"')
    label: str = Field(description='The option text, e.g. "Large · over 1,000 devices"')
    devices: str = Field(description='The device range it suits, e.g. "over 1,000 devices"')


class WisunNetworkSize(CamelModel):
    """The Wi-SUN network size: saved and running."""

    configured: Optional[WisunSize] = Field(
        None, description="The size in wsbrd.conf (AUTO when the file sets none); null when the radio refuses it"
    )
    running: Optional[WisunSize] = Field(None, description="The size the running radio uses; null when not running")
    label: Optional[str] = Field(None, description='The saved size for display, e.g. "Medium · 100 to 1,000 devices"')
    note: Optional[str] = Field(None, description="Server-written line shown under the size; render verbatim")
    word: Optional[str] = Field(None, description='The saved size in a sentence, e.g. "Medium"; null when unknown')
    running_word: Optional[str] = Field(
        None, description='The running size in a sentence, e.g. "Medium"; null when not running'
    )
    options: list[WisunSizeOption] = Field(
        default_factory=list,
        description=(
            "The sizes an admin may pick, in order. A saved size not listed here (AUTO, XLARGE, CERT) stays "
            "until one of these is picked"
        ),
    )


class WisunNoticeAction(CamelModel):
    """A button the notice offers. Listed only when its route exists."""

    id: WisunActionId = Field(description="What the button does; the client maps it to a dialog and a route")
    label: str = Field(description="Button text; render verbatim")


class WisunNotice(CamelModel):
    """The one notice the Wi-SUN card shows, worked out from the live facts.

    The gateway owns this text: the frontend renders ``headline`` and
    ``detail`` verbatim and maps ``tone`` to colour and icon only. Nothing is
    stored, so the notice disappears on the next read once the facts agree.
    """

    verdict: WisunVerdict = Field(description="Which situation the facts describe; 'none' when they agree")
    tone: WisunNoticeTone = Field(description="Severity for colour and icon; 'none' when there is no notice")
    headline: Optional[str] = Field(None, description="One-line statement of the situation; null with no notice")
    detail: Optional[str] = Field(None, description="What it means and what to do; null with no notice")
    actions: list[WisunNoticeAction] = Field(default_factory=list, description="Buttons, in display order")


class WisunNetworkView(CamelModel):
    """GET /api/v1/gateway/meshes/{radio}/network — the gateway's Wi-SUN network name and size.

    Read fresh from wsbrd.conf, wsbrd's br-info, wsbrd's D-Bus properties and
    the wsbrd container on every request, so a hand edit shows on the next
    load.
    """

    available: bool = Field(description="False only when wsbrd.conf cannot be read")
    unavailable_reason: Optional[WisunUnavailableReason] = Field(
        None, description="Why wsbrd.conf cannot be read; null when available"
    )
    name: WisunNetworkName
    size: WisunNetworkSize
    config_problem: Optional[str] = Field(
        None, description="Server-written text when wsbrd.conf holds a value the radio refuses; null otherwise"
    )
    radio: WisunRadioState = Field(description="The mesh radio (wsbrd) right now")
    notice: WisunNotice
    can_edit: bool = Field(
        description="Whether the caller may change the size and start or restart the radio (operator or owner)"
    )
    can_rename: bool = Field(
        False, description="Whether the caller may rename the network (the operator role or higher)"
    )
    operation: Optional[WisunOperationView] = Field(
        None,
        description=(
            "The change to the mesh radio running on the gateway (a size change, start, restart, rename switch or "
            "recovery), or the last one to finish since gateway-server started; null before the first. While one "
            "runs the notice offers no buttons"
        ),
    )


class WisunSizeChangeRequest(CamelModel):
    """PUT /api/v1/gateway/meshes/{radio}/network/size."""

    size: WisunOfferedSize = Field(description="The size to change to")
    confirm: bool = Field(description="Must be true: the change restarts the mesh radio")


class WisunConfirmRequest(CamelModel):
    """POST /api/v1/gateway/meshes/{radio}/network/start and .../network/restart."""

    confirm: bool = Field(description="Must be true: this starts or restarts the mesh radio")


# ---------------------------------------------------------------------------
# Network rename
# ---------------------------------------------------------------------------

WisunRenameState = Literal[
    "pushing",
    "ready_to_switch",
    "cancelling",
    "cancelled",
    "switching",
    "done",
    "rolled_back",
    "rollback_failed",
]

WisunRenameDeviceResult = Literal[
    "waiting",
    "sending",
    "confirmed",
    "no_reply",
    "went_offline",
    "unexpected_reply",
    "offline",
    "not_sent",
    "usb_only",
]

WisunRenameSendBackResult = Literal["waiting", "reached", "no_reply", "went_offline", "unexpected_reply", "usb_only"]

WisunRenameTone = Literal["success", "warning", "error"]

#: What a rejected network name is told; the page shows its own text per mistake.
NETWORK_NAME_RULE_TEXT = (
    "A network name is 1 to 32 characters: letters, numbers, dots (.), dashes (-) or underscores (_). "
    "UNCONFIGURED is not a name."
)


class WisunRenameRequest(CamelModel):
    """POST /api/v1/gateway/meshes/{radio}/network/rename."""

    new_name: str = Field(
        description=(
            "The new network name: 1 to 32 letters, digits, '.', '_' or '-'. Case matters. UNCONFIGURED is refused"
        ),
    )
    confirm: bool = Field(description="Must be true: this tells every connected device the new name")
    while_stopped: bool = Field(
        False,
        description=(
            "True when the admin confirmed a rename of a stopped mesh radio: no device can be sent the name, so "
            "the gateway switches to it at once. 409 when the radio is in the other state"
        ),
    )

    @field_validator("new_name")
    @classmethod
    def _name_rule(cls, value: str) -> str:
        if not is_valid_network_name(value):
            raise ValueError(NETWORK_NAME_RULE_TEXT)
        return value


class WisunRenameSwitchRequest(CamelModel):
    """POST /api/v1/gateway/meshes/{radio}/network/rename/switch."""

    new_name: str = Field(
        description="The waiting rename's new name, typed again by the admin; it must match exactly, case included"
    )
    confirm: bool = Field(description="Must be true: this switches every device to the new name")

    @field_validator("new_name")
    @classmethod
    def _name_rule(cls, value: str) -> str:
        if not is_valid_network_name(value):
            raise ValueError(NETWORK_NAME_RULE_TEXT)
        return value


class WisunRecoveryRequest(CamelModel):
    """POST /api/v1/gateway/meshes/{radio}/network/start-with-saved-name and .../start-with-stored-name."""

    name: str = Field(
        max_length=200,
        description=(
            "The name the admin confirmed: the saved name, or the stored name as the card shows it. Refused (409) "
            "when the gateway's files now say otherwise"
        ),
    )
    confirm: bool = Field(description="Must be true: this changes the saved settings and starts the mesh radio")


class WisunRenameDevice(CamelModel):
    """One device in a rename, as the missed-devices table and the device list show it."""

    id: str = Field(description="The device's MAC address")
    label: str = Field(description="The device's name, or its MAC address when it has none")
    type_label: Optional[str] = Field(
        None, description="The kind of device, in the words its kind gives; null when unknown or unnamed"
    )
    result: WisunRenameDeviceResult = Field(
        description=(
            "waiting: not sent yet. sending: being sent. confirmed: it replied with the new name. no_reply, "
            "went_offline, unexpected_reply: it was not confirmed. offline: it was offline, so it was not sent. "
            "not_sent: the rename was cancelled before its turn. usb_only: a secure build, which takes a new "
            "name only over USB; after the switch it stays offline until it is given the new name over USB"
        ),
    )
    reason: Optional[str] = Field(None, description="Server-written reason it missed the name; null otherwise")
    sent: bool = Field(description="Whether the new name may have reached it, so a cancel sends the old name back")
    send_back: Optional[WisunRenameSendBackResult] = Field(
        None, description="Result of sending the old name back after a cancel; null when it is not being sent back"
    )


class WisunRenameCounts(CamelModel):
    """How many devices are where in the rename."""

    devices: int = Field(description="Every device the gateway knew when the rename started")
    confirmed: int = Field(description="Replied with the new name")
    missed: int = Field(description="Did not get the new name: offline, no reply, went offline or unexpected reply")
    to_send: int = Field(description="Still to be sent the new name")
    sent: int = Field(description="May have the new name, so a cancel sends the old name back to them")
    sent_unconfirmed: int = Field(description="Of those, how many did not confirm it")


class WisunRenameSendBack(CamelModel):
    """Sending the running name back to the devices that were sent the new one (a cancel)."""

    name: str = Field(description="The name being sent back")
    devices: int = Field(description="Devices it is sent to: every one that was sent the new name")
    reached: int = Field(description="Replied with that name")
    missed: int = Field(description="Did not reply with it")
    to_send: int = Field(description="Still to be sent it")
    progress: int = Field(description="Share done, 0-100")


class WisunRenameJobView(CamelModel):
    """A network rename: sending the new name to the devices, then waiting for the switch.

    Kept on the gateway in a small record, so it survives a gateway-server
    restart: a rename that was sending carries on, and a cancel still reaches
    every device that was sent the new name.
    """

    id: str = Field(description="The rename's id; also its command id")
    old_name: str = Field(description="The name the mesh was using when the rename started")
    new_name: str
    state: WisunRenameState = Field(
        description=(
            "pushing: sending the new name to each connected device. ready_to_switch: sent; waiting for the "
            "admin to switch the gateway or cancel. cancelling: sending the old name back. cancelled: done "
            "cancelling. switching, done, rolled_back, rollback_failed: the switch itself"
        ),
    )
    active: bool = Field(description="True until the rename ends; while true no other mesh radio change can start")
    started_at: datetime
    finished_at: Optional[datetime] = None
    counts: WisunRenameCounts
    progress: int = Field(description="Share of the connected devices done sending, 0-100")
    time_left: Optional[str] = Field(
        None, description='Server-written estimate while sending, e.g. "About 2 minutes left"'
    )
    note: Optional[str] = Field(None, description="Server-written line for under the network name while active")
    missed_devices: list[WisunRenameDevice] = Field(
        default_factory=list, description="Every device that did not get the new name, with why"
    )
    send_back: Optional[WisunRenameSendBack] = Field(None, description="The cancel's progress; null before one")
    tone: Optional[WisunRenameTone] = Field(None, description="Severity of the result; null until it ends")
    headline: Optional[str] = Field(None, description="Server-written result headline; null until it ends")
    detail: Optional[str] = Field(None, description="Server-written result text; null until it ends")


class WisunRenameStatus(CamelModel):
    """GET /api/v1/gateway/meshes/{radio}/network/rename — the rename running now, or the last one, and what one would take."""

    job: Optional[WisunRenameJobView] = Field(None, description="The current or last rename; null before the first")
    connected_devices: int = Field(description="Devices online now: the ones a new rename would send the name to")
    estimate: Optional[str] = Field(
        None, description='How long sending to them takes, e.g. "about 2 to 4 minutes"; null with none online'
    )
