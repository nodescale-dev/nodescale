# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The pack-registration contract — one object a product pack contributes.

A *pack* — a cohesive slice of product capability, such as one device domain —
contributes everything it adds to a running app as ONE registration object, so
a product's composition root assembles ``core baseline + packs``
deterministically and a product without a pack simply composes fewer packs.
Routers and their backing state travel together on the same object, which is
what makes a mounted-router-without-services state structurally
unrepresentable.

This module is the contract only: frozen, dependency-light dataclasses with no
runtime FastAPI import. ``src.app.create_app`` reads every ``PackRegistration``
field; each defaults empty, so a pack sets only what it has. A registration is
frozen and holds tuples and mappings, so nothing that reads it changes what a
pack contributed once the product has composed it.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable, Mapping
    from datetime import datetime
    from pathlib import Path

    from fastapi import APIRouter, FastAPI

    from src.core.alarms.catalog import AlarmCatalogEntry
    from src.core.alarms.threshold_source import AlarmThresholdContext, AlarmThresholdSource
    from src.core.asset_tags.tag_types import TagTypeAction
    from src.core.commissioning.use_cases.queries.commissioning_summary_read import CommissioningSummaryRead
    from src.core.devices.aggregate.fleet_aggregate_service import AggregateParts
    from src.core.devices.aggregate.kind_registration import DeviceTypeRegistration
    from src.core.devices.pack_records import PackStoreRecord
    from src.core.devices.rules.device_classification import DeviceKind
    from src.core.devices.rules.feature_set_fields import FeatureSetFields
    from src.core.devices.rules.power_status_fields import PowerStatusFields
    from src.core.devices.rules.vm_field_classes import ChangeClass
    from src.core.devices.rules.write_policies import WritePolicy
    from src.core.devices.use_cases.commands.command_handler import CommandHandler
    from src.core.devices.use_cases.queries.get_dashboard_stats import DashboardRead
    from src.core.devices.use_cases.services.gateway_context_service import ViewContextSource
    from src.core.firmware.rules.image_targets import ImageTarget
    from src.core.firmware.rules.library_kinds import LibraryKind
    from src.core.gateway.display_units import DisplayUnitSetting
    from src.core.gateway.status_rows import StatusRow
    from src.core.observability.ports import TelemetryEmitter
    from src.mesh.border_router.radios import RadioProtocol
    from src.mesh.broadcast_status import BroadcastStatusProvider
    from src.mesh.feature_encoder import Fragment
    from src.mesh.service import MeshService

PACK_API_VERSION = "nodescale/v1alpha2"
"""The pack contract this framework implements: the ``apiVersion`` a pack's manifest
(``pack.yaml``) declares. The SDK's pack checker accepts the same string, and the gateway
reports it on ``/api/v1/system/version`` so a client knows which contract its packs use."""


@dataclass(frozen=True)
class SiteRollupContribution:
    """A pack's contribution to the product-composed operator ``SiteViewModel``.

    ``/api/v1/site`` is a static *core* route serving a *shared* schema. The generic asset rollup — device
    counts, connectivity, firmware, system health — is the core baseline
    (``CoreSiteViewModel``); a pack's own rollup sections ride this
    contribution, mirroring the device VM-union / gateway-settings-response
    composition. A product whose packs contribute none serves the generic
    shape.

      * ``response_model``   — the ``GET /api/v1/site`` response model (OpenAPI
        shape). At most one pack contributes it; core falls back to
        ``CoreSiteViewModel``.
      * ``build_view_model`` — builds the HTTP-route VM object from the live
        services the shared route gathers, all passed by keyword:
        ``gateway_status``, ``node_view_models``, ``store``,
        ``alarm_registry``, ``node_registry`` and ``service_of``, which
        returns a service a pack handed the core by name
        (``PackServices.provided`` or ``start_late``), or None when none did
        or it failed to start. The pack derives its own rows from these (its
        device kinds' view models, its alarm-driven summaries) and reads its
        own services through ``service_of``.
    """

    response_model: type[Any]
    build_view_model: Callable[..., Any]


@dataclass(frozen=True)
class StateInit:
    """A named, ordered startup step a pack contributes to the lifespan.

    ``name`` is the ``ServiceRegistry``-facing label. ``init`` is called with
    the app in the lifespan's optional phase, in pack and list order, and
    returns the service's stop (an async callable the registry runs at
    shutdown, in reverse order) or None for a step with nothing to stop. A
    step that raises is recorded as failed and the gateway boots without it.
    """

    name: str
    init: Callable[[FastAPI], Callable[[], Awaitable[None]] | None]


@dataclass(frozen=True)
class LifespanContext:
    """The live objects the core hands a pack's lifespan builder.

    The core calls each ``PackRegistration.lifespan_services`` builder from its
    lifespan once its own services are up and before it wires the
    ingestion chain.

      * ``session_factory`` — opens a database session.
      * ``store``, ``node_registry``, ``mesh_service`` — the persistence store,
        the node registry and the mesh service.
      * ``settings`` — the gateway settings.
      * ``services`` — the ``ServiceRegistry``: a pack registers the stop of
        each service it starts, so shutdown stops it in reverse order.
      * ``state`` — the app's ``state``, where a pack's routes find its services.
      * ``closers`` — where a pack appends the close of each long-lived
        resource it opens (a database session, say) the moment it opens it.
        The core runs them after every service has stopped, and on a failed
        start, so a resource outlives every consumer and is never leaked.
      * ``command_status_port`` — the command ring's status port, through which
        a pack's command engines move a command through its lifecycle.
      * ``device_event_ring`` — the device event log, where a pack's command
        engines record what they did to the devices.
      * ``commands_manager`` — owner of each device's property sync manager,
        where a write still waiting for its device is kept. A pack's poll
        handler reads it to see what the gateway is still asking a device for.
      * ``asset_tag_registry`` — the asset tags the devices hear, filled by the
        core's ingestion; a pack that acts on the tags near a device reads it.
    """

    session_factory: Callable[[], Any]
    store: Any
    node_registry: Any
    mesh_service: Any
    settings: Any
    services: Any
    state: Any
    closers: list[Callable[[], None]]
    command_status_port: Any = None
    device_event_ring: Any = None
    commands_manager: Any = None
    asset_tag_registry: Any = None


@dataclass(frozen=True)
class LateLifespanContext:
    """The live objects the core hands a pack's late start (``PackServices.start_late``).

    The core awaits each late start once it has built the device-update
    callback and the view-model context, so a pack service that changes that
    context can be told to rebuild it.

      * ``db`` — the lifespan's long-lived database session; ``session_factory``
        opens a fresh one.
      * ``settings``, ``services``, ``state``, ``store``, ``node_registry``,
        ``mesh_service`` — as in ``LifespanContext``.
      * ``device_registry`` — the core's device registry; a pack reads the
        sub-aggregate registry of one of its kinds with ``sub_registry(kind)``.
      * ``broadcast_state_repo`` — the persisted mesh broadcast word.
      * ``boot_time`` — when this gateway process started.
      * ``error_reporter``, ``health_reporter`` — the core's error and
        component-health ports.
      * ``on_context_change`` — rebuilds every cached view model with a fresh
        gateway context.
      * ``site_location_listeners`` — where a pack subscribes to saved changes
        of the site location.
      * ``site_alarms`` — raises and returns to normal the gateway's site
        alarms (``src.core.alarms.use_cases.site_alarms.SiteAlarms``): alarms
        about the whole site rather than one device; None when the alarm
        registry failed to build.
    """

    db: Any
    session_factory: Callable[[], Any]
    settings: Any
    services: Any
    state: Any
    store: Any
    node_registry: Any
    mesh_service: Any
    device_registry: Any
    broadcast_state_repo: Any
    boot_time: Any
    error_reporter: Any
    health_reporter: Any
    on_context_change: Callable[[], None]
    site_location_listeners: Any
    site_alarms: Any = None


@dataclass(frozen=True)
class FleetReadContext:
    """The live objects the core hands each builder in ``PackServices.fleet_aggregates``.

    The core calls the builders once, when it builds its fleet read models,
    after every pack's lifespan builder has run and the view-model cache exists.

      * ``store``, ``node_registry``, ``alarm_registry`` — the persistence store,
        the node registry and the alarm registry.
      * ``view_model_cache`` — the cache of per-device view models, or None
        when it failed to build. An aggregate whose fleet part folds it keys on
        its ``version``.
      * ``device_registry`` — the core's device registry; a pack reads the
        sub-aggregate registry of one of its kinds with ``sub_registry(kind)``.
      * ``config_generation`` — a count that moves on every device
        configuration write, for a fleet part that depends on which devices
        are configured as what.
      * ``add_rows`` — hands the core a maintained per-device read model. The
        core marks it dirty (``mark_dirty(mac)``, ``mark_dirty_by_node(id)``)
        on each poll and alarm change and calls ``refresh(mac)`` after each
        poll, as it does its own device summaries.
    """

    store: Any
    node_registry: Any
    alarm_registry: Any
    view_model_cache: Any
    device_registry: Any
    config_generation: Callable[[], int]
    add_rows: Callable[[Any], None]


@dataclass(frozen=True)
class PollHandlerDeps:
    """What the core hands each of a pack's poll handler factories (``PackServices.poll_handlers``).

    The core calls each factory once, when it builds its poll ingest chain.

      * ``alarm_registry``: the ``AlarmRegistry``, on which a handler raises
        and returns to normal its alarms (``get_or_create(node_id)`` gives a
        node's ``AlarmManager``), or None when the alarm registry failed to
        build.
      * ``node_registry``: the ``NodeRegistry`` of the chain, with each node's
        accumulated feature data.
    """

    alarm_registry: Any
    node_registry: Any


@dataclass
class PackServices:
    """What a pack's lifespan builder hands back for the core to wire.

    * ``ingestion_handlers`` — post-ingest handler factories, called as
      ``make(node_registry=...)`` when the core builds its handler chain;
      each returns a ``(store, result)`` handler. They run after the core's
      sweep watcher and its asset-tag ingest, so they read the tags a device
      heard on this poll.
    * ``poll_handlers``: handler factories, each called once with a
      ``PollHandlerDeps`` when the core builds its handler chain and returning
      a ``(store, result)`` handler. They run on every poll after the core's
      alarm handlers (the alarm bits, the application failure and the safe
      hold), in pack order and in list order within a pack, so a handler that
      derives an alarm of its own sees the alarms this poll raised. An alarm a
      handler derives with no bit on the node is named in
      ``PackRegistration.gateway_derived_alarms``.
    * ``pre_view_model_handlers`` — handler factories, called as
      ``make(node_registry=...)``, whose handlers run just before the core
      refreshes a device's cached view model, so the view model built on a
      poll already reads what they recorded from it (a per-device accuracy
      figure the view model shows, say).
    * ``diag_views`` — diagnostic view objects by the ``app.state`` name the
      diagnostic routes read them from; the core publishes each there.
    * ``provided`` — services by name. The core publishes each on ``app.state``
      under its name, where the pack's own routes read it, and wires the ones
      it reads itself (a ``CorePort``) into its own services. A ``CorePort``
      no pack provides reads as ``None``, as a service that failed to start
      does; a core name on ``app.state`` is never replaced by a pack's.
    * ``start_late`` — a coroutine the core awaits with a
      ``LateLifespanContext`` once its view-model context exists; it returns
      more named services, merged into ``provided``.
    * ``command_handlers`` — the engine behind each command kind the pack runs,
      by the kind's value (a ``CommandKind``). The core joins them to its own
      ``CommandService`` handlers once every late start has run, so a late
      start may add to the dict. A kind the core or another pack already
      handles, or a key that is no command kind, stops startup. A handler sets
      ``fleet_scoped`` when its commands may name no targets.
    * ``on_command_service`` — what the pack hands the assembled command
      service to, for a service of its own (one started late, say) that issues
      commands. The core calls each with the ``CommandService`` once it has
      joined every pack's ``command_handlers``, after every late start; one
      that raises is logged and the rest still run.
    * ``on_device_removed`` — what the pack forgets when a device is deleted,
      each called with the device's node id and MAC. The core calls them
      before it removes the device's own record; one that raises is logged and
      the rest still run.
    * ``fleet_aggregates`` — fleet-wide answers the core memoizes, by name: each
      builder is called once with a ``FleetReadContext`` and returns the
      ``AggregateParts`` for its answer. The core serves it from
      ``FleetAggregateService.get(name)``, recomputing the fleet part only when
      its version moves, and reports its hit rate under that name. A name two
      packs give, or ``dashboard`` (the core's own), stops startup.
    * ``dashboard_contributions`` — what the pack adds to
      ``/api/v1/monitoring/dashboard``. Each is called on every read of it with
      a ``DashboardRead`` (the fleet part the read's filters select, and the
      ``FleetAggregateService`` or None) and returns response fields by name,
      which the core sets on the answer, in pack order. The fields are
      declared by the model the pack gives the ``dashboard`` slot of
      ``PackRegistration.response_models``;
      a product whose packs add none serves the core's dashboard.
    * ``on_device_commissioned`` — what the pack starts when a device finishes
      commissioning (the wizard's last step, or a task of a bulk commissioning
      job), each called with the device's node id and when it was
      commissioned. The core calls them once the device is in service; one that
      raises is logged and the rest still run.
    * ``commissioning_summary_contributions`` — what the pack adds to the
      commissioning summary (``GET /api/v1/commissioning/summary``): each is
      called with a ``CommissioningSummaryRead`` (the read's device kind and
      the node store) and returns the fields it fills, which the model the
      pack gives the ``commissioning_summary`` slot of
      ``PackRegistration.response_models`` declares.
    * ``view_context`` — what the pack adds to the gateway context every
      view-model build reads (a ``ViewContextSource``): a fleet-wide part,
      built once per rebuild, and the fields each device adds to it. The core
      fills only when a device was last heard and its property sync states. One
      pack at most may give it; two stop startup. A product whose packs give
      none builds no fleet-wide context.
    * ``advertise_gate`` — the pack holds the mesh's advertise gate: the
      gateway sends one advertisement at once, so nodes register, and holds
      the recurring ones until the gate opens. Once every late start has run,
      the core calls it with the mesh service, and the pack opens the gate
      (the gateway's ``signal_advertise_ready()``) when it has decided the
      word they carry, or at once if it cannot. A holder that raises gets the
      gate opened for it. One pack at most may hold it; with none, the core
      opens the gate itself after the late starts.
    * ``telemetry_emitters`` — the pack's timer emitters (each a
      ``TelemetryEmitter``: a ``name`` and a ``run_loop()``), which the core
      runs beside its own, each on its own supervised task registered as
      ``telemetry.<name>``. An emitter that reacts to polls or events rather
      than a timer is wired by the pack itself (a mesh update callback, a
      handler's own hook).
    """

    ingestion_handlers: list[Callable[..., Any]] = field(default_factory=list)
    pre_view_model_handlers: list[Callable[..., Any]] = field(default_factory=list)
    diag_views: dict[str, Any] = field(default_factory=dict)
    provided: dict[str, Any] = field(default_factory=dict)
    start_late: Callable[[LateLifespanContext], Awaitable[dict[str, Any]]] | None = None
    command_handlers: dict[str, CommandHandler] = field(default_factory=dict)
    on_command_service: list[Callable[[Any], None]] = field(default_factory=list)
    on_device_removed: list[Callable[[str, str], None]] = field(default_factory=list)
    fleet_aggregates: dict[str, Callable[[FleetReadContext], AggregateParts[Any]]] = field(default_factory=dict)
    dashboard_contributions: list[Callable[[DashboardRead], Mapping[str, Any]]] = field(default_factory=list)
    on_device_commissioned: list[Callable[[str, datetime], None]] = field(default_factory=list)
    commissioning_summary_contributions: list[Callable[[CommissioningSummaryRead], Mapping[str, Any]]] = field(
        default_factory=list
    )
    view_context: ViewContextSource | None = None
    advertise_gate: Callable[[MeshService], None] | None = None
    telemetry_emitters: list[TelemetryEmitter] = field(default_factory=list)
    poll_handlers: list[Callable[[PollHandlerDeps], Callable[[Any, Any], None]]] = field(default_factory=list)


class CorePort(str, Enum):
    """The names under which the core reads a pack's service (``PackServices``).

    ``provided`` and ``start_late`` return services by name. The core publishes
    every one on ``app.state``; these are the ones it also reads itself. A name
    no pack provides reads as ``None``, as a service that failed to start does.
    The values are the names the core reads, so a pack may use either the
    member or its value.
    """

    BULK_ORCHESTRATOR = "bulk_orchestrator"
    CALIBRATION_REPO = "calibration_repo"


@dataclass(frozen=True)
class PackRegistration:
    """Everything one product pack contributes to a composed gateway app.

    A product composition root builds ``[PackRegistration, ...]`` and hands it to
    ``src.app.create_app``. Fields are additive: a pack sets only what it has, and
    the composition root iterates each field in registration order. The object is
    frozen, its sequences are tuples and its lookups are typed ``Mapping``, so no
    reader changes what a pack contributed.

    Two packs never claim one thing: the same id, both a settings model or both
    a site rollup, one diagnostic command name, one exception type, one
    receiver role declared differently, two view-model variants of one kind,
    one core service name, one mock template name, or one method and path.
    Startup stops with a ``PackConflictError`` naming every clash
    (``src.composition.conflicts``) instead of letting one pack win.

    Each field and its reader:
      * ``routers`` — FastAPI routers mounted after the core baseline.
      * ``view_model_variants`` — device-kind ``NodeViewModel`` variant types
        a pack adds to the product-composed ``/api/v1/devices`` discriminated
        union. The generic (``unknown``) variant is always terminal and is NOT
        contributed here; a product whose packs contribute none serves a
        generic-only surface. Order is the wire-contract order the composition root
        preserves (it is baked into the generated union component schema name).
      * ``view_model_builders`` — for each device kind the pack adds, the function
        that builds its variant from the node, the fields every variant shares and
        the caller's other inputs (the build time, the device's property sync
        states, the gateway context: ``PackViewInputs`` in
        ``src.core.devices.rules.pack_view_builders``). The view-model builder
        asks it for any kind it does not build itself, before the generic
        variant. Composition refuses a builder for a kind the core builds, a kind
        two packs build, and a kind whose variant the product does not compose.
      * ``site_rollup`` — the pack's contribution to the product-composed
        ``/api/v1/site`` ``SiteViewModel`` (response model + HTTP builder; see
        ``SiteRollupContribution``). A product whose packs contribute
        none serves the generic ``CoreSiteViewModel``.
      * ``multicast_fota_roles`` — the device types whose firmware carries the
        multicast FOTA receiver, each with its board's first receiving release
        on each processor, the main SoC and the coprocessor
        (``src/core/mfota/rules/eligibility.py``), and
        under ``SIGNED_BUNDLES`` the first that reads a signed bundle; a
        campaign enrolls only these by default. The demo pack declares its
        environmental sensor.
      * ``diag_routers`` — diagnostic routers (admin and loopback lanes) mounted
        right after the core diagnostic pair, so they keep their place in the
        route table. A pack that contributes one lane contributes both.
      * ``dev_routers`` — routers mounted only when the gateway enables its dev
        endpoints, after the core dev router.
      * ``lifespan_services`` — builders the core calls from its lifespan with a
        ``LifespanContext``; each starts the pack's services and returns a
        ``PackServices`` for the core to wire (ingestion handlers, diagnostic
        views, named services).
      * ``diag_handlers`` — diagnostic command bodies by command name (for
        example ``cal-status``). A pack's diagnostic routes look their handler
        up here, through the composed app, so the core never imports the module
        that implements them.
      * ``vocabularies`` — the values this pack adds to the core's open
        vocabularies, keyed by the vocabulary's name: ``CommandKind``,
        ``EventKind``, ``SourceSubsystem`` and ``AlarmType``
        (``src.core.shared.vocabularies``). ``create_app`` registers them, so
        each parses through its enum and serves like a member, and the
        product's API description lists it, sorted in among the members. A
        value no composed pack registers does not parse, and the description
        of a product without the pack does not list it. A name that is not an
        open vocabulary stops startup; a value the core already has, or one two
        packs both register, is listed once. The demo pack registers its
        environmental sensor's ``humidity`` alarm type.
      * ``alarm_catalogs`` — the alarm vocabulary of this pack's boards, one
        ``AlarmCatalogEntry`` per feature set (alarm id to type, label and
        tier, the alarm-slot count). ``create_app`` registers them; a board the
        core has no code for has its ``count`` slots scanned for active and
        returned alarms. A board already registered must be declared exactly as
        it is.
      * ``device_kinds`` — the device kinds this pack's devices classify as
        (``DeviceKind``: the API-facing kind, the role that identifies it, its
        classification priority). ``create_app`` registers them before the app
        classifies a device; a kind the core already names must be declared
        exactly as the core has it, and a clash refuses startup.
      * ``broadcast_state`` — builds the store of the last fleet broadcast word
        (a ``BroadcastStateRepoPort``) from a session factory. The core reads
        it at startup, before any lifespan service runs, to seed the mesh
        advertisement, and hands it to the services that write it. With no pack
        providing one, the core reads "no record" and seeds 0.
      * ``broadcast_status_provider`` — builds the ``BroadcastStatusProvider``
        every mesh advertisement reads its 16-bit status word from, given the
        word last broadcast before the restart (from ``broadcast_state``, or 0).
        The pack decides what the word means and when it changes, and calls
        the mesh gateway's ``broadcast_word_changed()`` when it does. One pack
        at most may give it; with none, every advertisement carries 0.
      * ``mock_scenarios`` — a folder of mock-fleet scenario YAMLs whose nodes
        are this pack's templates. ``NodeFactory.compose`` records it and
        ``ScenarioLoader`` searches it after the core's own folder, so a
        product lists and loads only the scenarios it can build.
      * ``data_model_fragments`` — the data-model fragments this pack's devices
        need. The pack registers each with the data model when it is imported
        (``features_desc.register_fragment``); ``create_app`` refuses to start
        unless every one is in the assembled model, so a fragment registered
        too late, or never, stops the gateway instead of leaving it without
        the pack's feature sets and alarms.
      * ``orm_models`` — SQLAlchemy model registrars, run after the core's
        (``src.infrastructure.database.model_registry``).
      * ``migrations`` — the folder of this pack's Alembic revisions: one branch,
        labelled with the pack's id, whose first revision's ``down_revision`` is
        the core's head when the branch began. The runner upgrades every
        composed branch to its head (``src.infrastructure.database.migrations``).
        A pack whose tables the core's revisions create declares none.
      * ``exception_handlers`` — ``(exception type, handler)`` pairs registered
        after the core's (``register_exception_handlers``).
      * ``mock_templates`` — mock-node template name to node class, registered
        by ``NodeFactory.compose`` after the core's templates.
      * ``mock_firmware`` — ``(processor, version, size in bytes)`` entries the
        in-memory firmware library (``DEV_USE_MOCK_FIRMWARE``) holds, for this
        pack's boards and applications. An entry two packs give keeps the first.
      * ``mock_verbs`` — mock-node command verb name to handler, dispatched by
        ``MockNetwork.send_command`` beside the core's verbs once
        ``NodeFactory.compose`` has run. A verb the core already has may be
        declared only with the same handler.
      * ``mock_control_routers`` — routers the mock fleet's own control plane
        (``src.simulation.mock.control.server``) mounts after its core routes,
        for the controls of this pack's mock-node kinds. ``NodeFactory.compose``
        records them; a method and path two routers both serve stops the
        control app.
      * ``seeds`` — startup seed callables, each called with the device store
        (a pack's default configuration profile, say).
      * ``state_inits`` — named, ordered lifespan steps (``StateInit``), each
        started in the lifespan's optional phase and stopped at shutdown, such
        as a client a pack opens on demand and must close when the gateway
        stops. A pack whose services the core wires uses ``lifespan_services``.
      * ``radio_protocols`` — the radio protocols a pack adds to the core's
        (``wisun`` on ``subghz``, ``thread`` on ``2p4ghz``), each a
        ``RadioProtocol``: its radio, id, operator label, the compose service
        that runs it, its border router, its radio file keys and the radio
        firmware image it needs. ``create_app`` builds the gateway's
        ``RadioProtocols`` from the core's entries and every pack's, in pack
        order; the mesh settings offer each on its radio, and switching to one
        restarts its container. An entry with no border router is a protocol
        the radio runs with no platform mesh: the gateway builds no mesh, twins
        or CoAP for it.
      * ``status_options`` — named options the pack turns on in the core's
        node status rule. ``"setup_status_rung"`` (``SETUP_STATUS_RUNG``) adds a
        Setup rung below every alarm: a node whose commissioning checklist is
        incomplete reads ``pending`` on the node list, the node detail
        and the device view models, until it is named, its ``commission``
        settings have synced and it is in service. An option is on for the
        product when any composed pack names it; a product whose packs name
        none derives every status as it did without the option.
      * ``write_policies`` — a ``WritePolicy`` for each feature set of the
        pack's whose writes follow a rule, keyed by the set's name (``src.core.devices.rules.write_policies``):
        the properties that ride with a property every time it is written,
        unless the write names them itself, and the properties a fleet
        property job may not write, each with the reason the job's caller is
        given. ``create_app`` installs them before any write; two policies for
        one feature set stop startup.
      * ``feature_set_fields`` — a ``FeatureSetFields`` for each feature set of
        the pack's that fills fields of the core's responses, keyed by the
        set's name (``src.core.devices.rules.feature_set_fields``): its
        ``summary`` gives a device's list-row fields from the node and its
        reported sets, for a device that reported the set. The fields must be
        the response model's (``response_models``). ``create_app`` installs
        them; two declarations for one feature set stop startup.
      * ``response_models`` — for a response the core serves, by its slot in
        ``src.composition.response_models.RESPONSE_MODEL_SLOTS``, the subclass
        of the core's model that declares the fields the pack fills. The core
        builds that response's route from it, so the schema names the fields
        for a product that has them and for no other. At most one pack fills a
        slot; a slot no pack fills serves the core's model, and composition
        refuses a slot the core does not serve.
      * ``tag_types`` — the asset tag types the pack declares, by the value
        the API carries, each with its ``TagTypeAction``
        (``src.core.asset_tags.tag_types``): its name, its description, the
        preset it puts a device in or whether it lights the identify lamp.
        They are the values ``AssetTagType`` parses and the types
        ``GET /api/v1/asset-tags/types`` lists; the pack acts on them in
        its own ingestion handlers. Two packs declaring one value stop startup.
      * ``vm_field_classes`` — how each field of the sub-model a pack's
        view-model variant adds changes, keyed by the sub-model's serialized
        name, with field paths relative to it
        (``src.core.devices.rules.vm_field_classes``): ``STABLE``,
        ``VOLATILE_AT_SOURCE`` or ``REQUEST_TIME``. The view-model cache leaves
        the ``REQUEST_TIME`` fields out of its change key, at the variant's top
        level and inside each declared sub-model. Every field of a composed
        variant needs a class; a sub-model two packs classify stops startup.
      * ``alarm_thresholds`` — builds the source of each device's alarm
        thresholds (``src.core.alarms.threshold_source``): called once, when
        the alarm cache is built, with the hydrated Store and the cache, it
        writes each device's thresholds into the cache and keeps them
        current, and it names a device's sensor channels and describes the
        device for the alarm diagnostics. Two packs declaring one stop
        startup. Without one, no device has thresholds and every channel
        takes its generic name.
      * ``device_registrations`` — a sub-aggregate per device of each kind
        (``DeviceTypeRegistration``: the kind, the registry that keeps the
        sub-aggregates, the adapter that hands a poll's feature data to one,
        a hook run on every answered poll). The composition root builds each
        registry once per app and the device registry routes every poll to
        the kinds whose feature sets it carries, in the order given. The
        pack reads its registries back with ``device_registry.sub_registry``.
        Two registrations of one kind stop startup.
      * ``install_feature_set`` — the feature set a bulk commissioning job
        (``POST /api/v1/bulk-commissioning/bulk/set-install-params``) writes
        its install parameters to, each parameter a property of that set. One
        pack at most may name one; without one, every task of such a job fails
        and says why.
      * ``hot_routes`` — the pack's hot-route manifest: a JSON file in the form
        of the core's ``src/api/hot_routes.json``, listing the routes of the
        pack's that a screen polls, with what one request may cost. A
        product's hot routes are the core's followed by its packs'
        (``src.api.hot_routes.manifest_paths``), read by the read-path cost
        tests, the soak driver and a web app's polled-route check.
      * ``feed_events`` — the event kinds of the pack's that ship on the cloud's
        activity feed (``telemetry.device_event``) beside the core's, each with
        what its line adds: a function called with the ``DeviceEvent`` that
        returns fields by name, set after the core's fields and never over one,
        or None for a line with the core's fields alone
        (``src.core.observability.pack_telemetry``). A kind two packs ship
        stops startup.
      * ``feed_quiet_commands`` — command kinds whose ``command_issued`` stays
        off the activity feed, because an event the command records later (in
        ``feed_events``) describes the same act and says what was done.
      * ``alarm_scope_properties`` — the ``(feature set, property)`` pairs of
        the pack's whose reported change can take a device out of service or
        put it back, and so move its alarms out of or into the ones the site
        counts. A poll diff that carries one marks the counted alarm set
        (``telemetry.alarm_counted_set``) dirty, so the cloud hears of the
        change within a second instead of at the next minute's snapshot.
      * ``heater_mode_labels`` — the label the product gives a heater mode
        (``pwr.htrMode``, by its value). The core labels none
        (``src.core.devices.rules.power_wording``); a mode no pack labels
        reads ``Unknown``, and a mode two packs label stops startup.
      * ``power_status_fields`` — the builder that fills the power status
        fields the core leaves empty (``PowerStatus``: a charging phase, fault
        and decision words, a charge temperature window, why charging is
        limited) from the device's raw ``pwr`` readings, as its hardware
        means them (``src.core.devices.rules.power_status_fields``). Called
        with the readings, it returns fields by name, laid over the core's.
        Two packs giving one stops startup.
      * ``schema_descriptions`` — the descriptions the product gives the
        core's response schemas and their fields in its API document, where
        its hardware says more than the core's general words (a battery's
        voltage range, an indicator's colours)
        (``src.core.shared.schemas.schema_descriptions``). A key is a component
        schema of the served document (``"PowerStatus"``) or a schema and one
        of its properties as served (``"PowerStatus.chgStat"``). Only text
        changes; a key that names nothing in the document is refused when the
        document is built, and a key two packs word stops startup.
      * ``device_noun`` — the plural word the product's people use for its
        devices, which the gateway's sentences about many devices use instead
        of "devices" (the mesh health headline)
        (``src.core.shared.device_noun``). Two packs naming one stops startup.
      * ``command_summary_params`` — the command parameters, in order, that
        say what one of the pack's commands asks for, which every event the
        command emits names beside its kind and targets
        (``src.core.devices.rules.command_summary_params``), ``None`` for a
        command that does not carry one. A parameter two packs declare stops
        startup.
      * ``wall_clock_fields`` — the serialized names of the fields in the
        pack's responses that carry the moment a request was answered, not
        anything the gateway recorded (a summary window's start counted back
        from now, say) (``src.core.shared.wall_clock_fields``). A replay of
        recorded answers, the golden master's normalizer, masks each wherever
        it appears.
      * ``critical_alarm_types`` — the alarm types this pack's boards and site
        alarms raise that are a hardware or safety fault. ``create_app`` adds
        them to the core's (``src.core.alarms.critical_types``), so an alarm of
        one with no threshold magnitude classifies as critical; any other type
        of alarm classifies as a warning.
      * ``store_records`` — the record types this pack keeps in the Store, each
        a ``PackStoreRecord`` (``src.core.devices.pack_records``): the record
        class, how its stored records are loaded at startup and how one is
        saved or deleted, in the pack's own tables. The core registers each
        with the Store, hydrates it and persists every write to it, so it is
        read, written and observed like a core record. A record kept beside a
        node (``per_node``) is deleted with it and may fill fields of
        its detail. A type two packs declare, or a core type, stops startup.
      * ``discovered_device_defaults`` — what this pack records for a node the
        gateway has just discovered and auto-commissioned
        (``src.core.commissioning.discovered_defaults``): each is called once
        the node's ``NodeConfig`` is stored, with the Store, the database
        session the commissioning uses and the new node's id, and writes
        through the Store. One that raises is logged; the node is commissioned
        all the same.
      * ``volatile_state_chain_fields`` — the names of the per-poll values the
        pack's state-chain builders write into a link (in its metadata, say),
        beyond the core's countdowns
        (``src.core.shared.state_chain_key``). The view-model cache's change
        key, and any pack cache that keys on the same projection, drop each,
        at every level of the chain, so a value
        that moves on every poll does not republish a device whose state has
        not changed; the value still goes out on the wire.
      * ``library_kinds``: the kinds of file the pack keeps in the firmware
        library beside the core's images and bundles
        (``src.core.firmware.rules.library_kinds``): each kind's name and the
        check a whole upload must pass. The library stores, lists, serves and
        deletes ``<kind>-v<major>_<minor>.bin``; no rollout targets one. A
        kind two packs register, or one of the core's, stops startup.
      * ``image_targets``: the chips of the pack's boards whose firmware the
        gateway updates (``src.core.firmware.rules.image_targets``): each one's id
        (the library kind and rollout key), its words, the ``node`` set's
        properties that carry its goal, version, progress and state, its
        multicast header byte, and whether the node's core runs on it (held
        armed, installed by a commit) or feeds it. The rollout, the multicast
        update and the library read them, and ``GET /api/v1/firmware/targets``
        serves them to the console. Two packs may list the same target field
        for field; one id given two ways, a property the ``node`` set lacks,
        or two self-applied targets stops startup. A product whose packs list
        none rolls out application bundles only.
      * ``app_hold_effects``: what the safe hold of each of the pack's
        applications does to its device, by application name (``app.cur``
        before the ``@``): one sentence the core adds to the safe-hold alarm's
        text (``src.core.devices.use_cases.handlers.app_hold_alarm_handler``).
        The hold itself, its hourly retries and the alarm are the core's. An
        application two packs describe stops startup.
      * ``display_units``: the display units the pack adds to the site's
        settings, beside the core's temperature and length
        (``src.core.gateway.display_units``). Each names its field, the units
        it allows, the one a site starts with, and how the pack reads and
        stores it; the core serves it in ``GET /api/v1/gateway/settings`` and
        saves it with its own units in ``PUT /api/v1/gateway/display-units``.
        The pack declares the field on its ``gateway_settings``,
        ``display_units_request`` and ``display_units_response`` models. A
        field two packs give, or one with a core unit's name, stops startup.
      * ``status_rows``: the rows the pack adds to the gateway's network
        status, beside the core's mesh (``src.core.gateway.status_rows``):
        a service the product runs beside the gateway, such as a link to a
        hosted service or a VPN. Each names its key, the probe the core runs
        in a worker thread every few seconds, and, optionally, the component
        health row it also reports. The pack declares the keys on the model it
        gives the ``gateway_status`` response-model slot. A key two packs
        give, or the core's ``mesh``, stops startup.
      * ``gateway_derived_alarms``: the alarms the pack's own code raises with
        no bit on the node, by feature set and alarm id, in a set whose other
        alarms are the firmware's (``src.core.alarms.gateway_derived``). An
        acknowledgement of one writes nothing to the node, and the node's
        alarm masks never clear it: the handler that raised it (a
        ``PackServices.poll_handlers`` entry, say) returns it to normal. An
        id outside 0 to 63, a ``node`` alarm bit or one the set's alarm
        catalog names as a firmware bit, the gateway's offline alarm, or a set
        no alarm catalog describes stops startup.
    """

    id: str
    routers: tuple[APIRouter, ...] = ()
    diag_routers: tuple[APIRouter, ...] = ()
    dev_routers: tuple[APIRouter, ...] = ()
    diag_handlers: Mapping[str, Callable[..., Any]] = field(default_factory=dict)
    lifespan_services: tuple[Callable[[LifespanContext], PackServices], ...] = ()
    view_model_variants: tuple[type[Any], ...] = ()
    view_model_builders: Mapping[str, Callable[[Any, dict[str, Any], Any], Any]] = field(default_factory=dict)
    site_rollup: SiteRollupContribution | None = None
    state_inits: tuple[StateInit, ...] = ()
    orm_models: tuple[Any, ...] = ()
    migrations: Path | None = None
    exception_handlers: tuple[Any, ...] = ()
    mock_templates: Mapping[str, Any] = field(default_factory=dict)
    mock_verbs: Mapping[str, Callable[..., Any]] = field(default_factory=dict)
    mock_firmware: tuple[tuple[str, str, int], ...] = ()
    mock_scenarios: Path | None = None
    mock_control_routers: tuple[APIRouter, ...] = ()
    data_model_fragments: tuple[Fragment, ...] = ()
    seeds: tuple[Any, ...] = ()
    multicast_fota_roles: Mapping[str, Mapping[str, str]] = field(default_factory=dict)
    vocabularies: Mapping[str, tuple[str, ...]] = field(default_factory=dict)
    device_kinds: tuple[DeviceKind, ...] = ()
    alarm_catalogs: tuple[AlarmCatalogEntry, ...] = ()
    broadcast_state: Callable[[Callable[[], Any]], Any] | None = None
    broadcast_status_provider: Callable[[int], BroadcastStatusProvider] | None = None
    radio_protocols: tuple[RadioProtocol, ...] = ()
    status_options: frozenset[str] = frozenset()
    write_policies: Mapping[str, WritePolicy] = field(default_factory=dict)
    feature_set_fields: Mapping[str, FeatureSetFields] = field(default_factory=dict)
    response_models: Mapping[str, type[Any]] = field(default_factory=dict)
    tag_types: Mapping[str, TagTypeAction] = field(default_factory=dict)
    vm_field_classes: Mapping[str, Mapping[str, ChangeClass]] = field(default_factory=dict)
    alarm_thresholds: Callable[[AlarmThresholdContext], AlarmThresholdSource] | None = None
    device_registrations: tuple[DeviceTypeRegistration, ...] = ()
    install_feature_set: str | None = None
    hot_routes: Path | None = None
    feed_events: Mapping[str, Callable[[Any], Mapping[str, Any]] | None] = field(default_factory=dict)
    feed_quiet_commands: frozenset[str] = frozenset()
    alarm_scope_properties: frozenset[tuple[str, str]] = frozenset()
    heater_mode_labels: Mapping[int, str] = field(default_factory=dict)
    power_status_fields: PowerStatusFields | None = None
    schema_descriptions: Mapping[str, str] = field(default_factory=dict)
    device_noun: str | None = None
    command_summary_params: tuple[str, ...] = ()
    wall_clock_fields: frozenset[str] = frozenset()
    critical_alarm_types: frozenset[str] = frozenset()
    store_records: tuple[PackStoreRecord, ...] = ()
    discovered_device_defaults: tuple[Callable[[Any, Any, str], None], ...] = ()
    volatile_state_chain_fields: frozenset[str] = frozenset()
    library_kinds: tuple[LibraryKind, ...] = ()
    image_targets: tuple[ImageTarget, ...] = ()
    app_hold_effects: Mapping[str, str] = field(default_factory=dict)
    display_units: tuple[DisplayUnitSetting, ...] = ()
    status_rows: tuple[StatusRow, ...] = ()
    gateway_derived_alarms: frozenset[tuple[str, int]] = frozenset()
