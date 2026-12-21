# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""FastAPI application entry point and composition root for the IoT gateway server.

The composition root for the IoT gateway server. The bottom half of this
module owns the lifespan context manager and every ``_init_*`` helper that
brings up the services on startup: lifespan is the composition root, so it
lives here. ``src/infrastructure/server/`` holds request-context plumbing.

Per-context ``composition.py`` modules (``src/core/<context>/composition.py``
and ``src/infrastructure/<x>/composition.py``) own
the construction of each context's services. The ``lifespan()`` function in
this file orchestrates them in the correct order with the correct dependencies.
"""

from __future__ import annotations

import asyncio
import functools
import logging
import os
import sys
from contextlib import asynccontextmanager, suppress
from pathlib import Path
from typing import TYPE_CHECKING, Any

from fastapi import Depends, FastAPI, HTTPException, Request
from fastapi.exceptions import RequestValidationError
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse
from fastapi.routing import APIRoute
from fastapi.templating import Jinja2Templates
from starlette.routing import compile_path

from src.api import required_order, vocabulary_order
from src.api.authz.fallback import refuse_undeclared
from src.api.authz.route_roles import stamp_route_roles, undeclared_api_routes
from src.api.middleware.auth import AuthMiddleware
from src.api.middleware.request import CacheControlMiddleware, RequestIdMiddleware
from src.api.openapi_descriptions import apply_schema_descriptions
from src.api.peer import is_trusted_cloud_origin
from src.api.router_manifest import composed_api_routers
from src.composition.advertisement import composed_broadcast_state, composed_broadcast_status, hand_over_advertise_gate
from src.composition.conflicts import check_composition, check_routes
from src.composition.contract import CorePort, LateLifespanContext, LifespanContext, PollHandlerDeps
from src.composition.pack_commands import hand_over_command_service, merge_command_handlers
from src.composition.pack_registries import install_pack_registries
from src.composition.pack_services import ComposedPackServices
from src.composition.read_models import init_read_models
from src.composition.view_context import compose_gateway_context
from src.core.alarms.use_cases.site_alarms import SiteAlarms
from src.core.commissioning.use_cases.queries.setup_status import setup_incomplete_for
from src.core.devices.records import NodeConfig, PropertySyncSnapshot
from src.core.devices.rules.field_summary_bucket import HourlyBucket
from src.core.devices.use_cases.temp_trends_registry import TempTrendsRegistry
from src.core.firmware.use_cases.firmware_provider import FirmwareProvider, InMemoryFirmwareProvider
from src.core.gateway.use_cases.services.gateway_defaults import ensure_gateway_settings, seed_development_location
from src.core.gateway.use_cases.services.gateway_service import Gateway
from src.core.gateway.use_cases.services.site_location_listeners import SiteLocationListeners
from src.core.observability.severity import Severity
from src.core.shared.clock import now, sleep
from src.core.shared.health import HealthRegistry
from src.core.shared.time_series import TimeSeriesWindow
from src.infrastructure.auth.setup_code_store import announce_setup_code
from src.infrastructure.config import get_settings
from src.infrastructure.connector.wiring import start_connector
from src.infrastructure.database import (
    fixup_pre_alembic_schema,
    get_engine,
    get_session_local,
    register_models,
)
from src.infrastructure.dev.memory_watchdog import memory_watchdog_loop
from src.infrastructure.errors import (
    ApiError,
    api_error_handler,
    http_exception_handler,
    unhandled_error_handler,
    validation_error_handler,
)
from src.infrastructure.errors.error_reporting import ErrorStoreReporter
from src.infrastructure.errors.error_store import get_error_store, init_error_store
from src.infrastructure.errors.handler_registrations import (
    register_domain_exception_handlers,
)
from src.infrastructure.persistence.repositories.audit_log import AuditLogRepository
from src.infrastructure.persistence.repositories.device_notes import DeviceNoteRepository
from src.infrastructure.persistence.repositories.mesh_rollups import MeshRollupRepository
from src.infrastructure.providers.firmware.firmware_provider import FilesystemFirmwareProvider
from src.infrastructure.tasks.service_registry import ServiceRegistry
from src.infrastructure.tasks.supervised_task import create_supervised_task
from src.infrastructure.tasks.telemetry_startup import start_telemetry_emitters
from src.mesh.data_model import check_data_model
from src.mesh.features_desc import NODE_SET
from src.mesh.service import MeshService

if TYPE_CHECKING:
    from collections.abc import AsyncIterator, Callable, Iterable, Mapping, Sequence

    from src.composition.contract import PackRegistration
    from src.core.mfota.rules.eligibility import ReceiverRoles
    from src.mesh.border_router.contract import BorderRouterKind
    from src.mesh.border_router.radios import RadioProtocols

log = logging.getLogger(__name__)

# Freshness sweep cadence: re-derive `quality` for silent devices (no poll -> no
# ingest) so their tier ages good->stale->bad without an event boundary.
FRESHNESS_SWEEP_SEC = 20

# ─── Utilities ──────────────────────────────────────────────────────────────


def _extract_cloud_context(request: Request) -> tuple[str, str]:
    """Return (cloud_user, cloud_gateway_id) for the SPA template.

    Both are empty unless the request originated from an allowlisted cloud
    proxy. This is the same guard check_cloud_auth applies
    (src/api/middleware/auth.py), and it must stay the same one: without it a
    forged header would render the dashboard in framed chrome while every
    API call behind it 401s.

    Exception: under DEV_DISABLE_AUTH the headers are taken as-is, so the
    cloud web app's dev proxy (which injects X-Cloud-User and targets a local
    gateway-server) can still exercise cloud-iframe chrome. AuthMiddleware
    already short-circuits to an admin user in that mode, so this grants
    nothing extra — and the flag is false in production.
    """
    settings = get_settings()
    if not settings.DEV_DISABLE_AUTH and not is_trusted_cloud_origin(request, settings.get_cloud_trusted_origins()):
        return "", ""
    return (
        request.headers.get("X-Cloud-User") or "",
        request.headers.get("X-Gateway-ID") or "",
    )


def _loop_exception_handler(_loop: Any, context: Any) -> None:
    exc = context.get("exception")
    message = context.get("message", "Unhandled asyncio exception")
    log.error("Asyncio loop error: %s (exception=%s)", message, exc)

    store = get_error_store()
    if store is not None and exc is not None:
        store.record_exception(exc, component="asyncio", severity=Severity.HIGH, error_code="asyncio_error")


def _run_migrations(packs: Sequence[PackRegistration] = (), retired: Sequence[Path | str] = ()) -> None:
    """Run Alembic migrations to bring database schema up to date.

    The core's revisions and each pack's branch (``PackRegistration.migrations``)
    go to their heads; a retired pack's folder (``retired``) is known but not
    upgraded (``src.infrastructure.database.migrations``).
    """
    from alembic import command
    from alembic.runtime.migration import MigrationContext
    from alembic.script import ScriptDirectory
    from sqlalchemy.exc import OperationalError

    from src.infrastructure.database.migrations import migration_config, upgrade_targets
    from src.infrastructure.database.revision_guard import check_database_revision

    alembic_cfg = migration_config(packs, retired)
    script = ScriptDirectory.from_config(alembic_cfg)
    targets = upgrade_targets(script, packs)

    engine = get_engine()

    with engine.connect() as conn:
        alembic_cfg.attributes["connection"] = conn

        # A database a newer image migrated: stop here with a typed error,
        # not inside upgrade with "Can't locate revision".
        check_database_revision(MigrationContext.configure(conn).get_current_heads(), script)

        try:
            for target in [targets] if isinstance(targets, str) else targets:
                command.upgrade(alembic_cfg, target)
        except OperationalError as exc:
            if "already exists" not in str(exc):
                raise
            conn.rollback()
            log.warning("Partial migration detected (%s). Recovering one revision at a time.", exc)
            original_err = str(exc)
            try:
                _recover_partial_migration(alembic_cfg, script, conn, engine, targets)
            except Exception:
                log.exception("Recovery from partial migration also failed; original error: %s", original_err)
                raise

        conn.commit()
    log.info("Database migrations complete")


def _recover_partial_migration(alembic_cfg: Any, script: Any, conn: Any, engine: Any, targets: Any) -> None:
    """Finish an upgrade that failed with "already exists", one revision at a time.

    Each pending revision runs on its own. One that fails with "already exists"
    gets the schema repaired from the models (``fixup_pre_alembic_schema``) and
    runs once more; if it fails so again, that revision alone is stamped, with a
    typed record, and every revision after it still runs. Any other failure
    stops startup.
    """
    from alembic import command
    from alembic.runtime.migration import MigrationContext
    from sqlalchemy.exc import OperationalError

    from src.infrastructure.database.migrations import pending_revisions
    from src.infrastructure.database.revision_guard import report_partial_migration_stamped

    def attempt(revision: str) -> OperationalError | None:
        try:
            command.upgrade(alembic_cfg, revision)
        except OperationalError as exc:
            if "already exists" not in str(exc):
                raise
            conn.rollback()
            return exc
        conn.commit()
        return None

    current = MigrationContext.configure(conn).get_current_heads()
    for revision in pending_revisions(script, current, targets):
        error = attempt(revision)
        if error is None:
            continue
        for change in fixup_pre_alembic_schema(engine):
            log.info("Recovery fixup: %s", change)
        if attempt(revision) is None:
            continue
        stamped_from = MigrationContext.configure(conn).get_current_heads()
        command.stamp(alembic_cfg, revision)
        conn.commit()
        # The repaired schema stands in for this one revision: say so with a typed record.
        report_partial_migration_stamped(stamped_from, revision, str(error))


def _log_startup_summary(services: ServiceRegistry, settings: Any) -> None:
    lines = ["", "═══ Startup Complete ═══"]
    if services.started:
        lines.append(f"  Started: {', '.join(services.started)}")
    if services.skipped:
        lines.append(f"  Skipped: {', '.join(services.skipped)}")
    if services.failed:
        lines.append(f"  FAILED:  {', '.join(services.failed)}")
    lines.append(f"  Version: {settings.SW_VERSION}")
    lines.append("")
    summary = "\n".join(lines)
    log.info(summary)


async def _noop_stop() -> None:
    pass


# ─── Core infrastructure (fatal on failure) ────────────────────────────────


def _init_database(settings: Any, packs: Sequence[PackRegistration], retired: Sequence[Path | str] = ()) -> Any:
    """Initialize database, run migrations, return a long-lived session.

    ``packs`` is the product's packs, whose models are registered with the
    core's; ``retired`` is the migration folders of packs it no longer composes.
    """
    announce_setup_code(settings.AUTH_USERS_FILE, login_on=not settings.DEV_DISABLE_AUTH)

    register_models(packs)
    _run_migrations(packs, retired)
    get_engine()

    SessionLocal = get_session_local()  # noqa: N806
    db = SessionLocal()
    ensure_gateway_settings(db)
    seed_development_location(db, settings.DEV_SEED_SITE_LAT, settings.DEV_SEED_SITE_LNG)
    log.info("Database initialized")
    return db, SessionLocal


async def _init_mesh(
    settings: Any,
    services: ServiceRegistry,
    *,
    sync_event_port: Any = None,
    broadcast_status_provider: Any = None,
    border_router_default: BorderRouterKind = "wsbrd",
    radio_protocols: RadioProtocols,
) -> Any:
    """Start the mesh networking service (CoAP/UDP6) over this gateway's meshes.

    The meshes and their border-router adapters are resolved and built first,
    so a gateway told to run a border router that does not exist refuses to
    start before it has opened a socket. ``radio_protocols`` is what each
    radio can run, and the border router each protocol brings.
    """
    import shlex

    from src.mesh.border_router.factory import OpenThreadOptions, create_meshes
    from src.mesh.border_router.node_reports import NodeUplinkReport, uplink_reports_from_nodes

    # The mock mesh draws its tree over the registered fleet, and the registry
    # exists only once the mesh has started — so the adapter reads it through
    # this late-bound source, which answers [] until the service is in place.
    mesh_ref: dict[str, Any] = {}

    def _registered_node_ids() -> list[str]:
        gateway = getattr(mesh_ref.get("service"), "gateway", None)
        return [n.mac for n in gateway.registered_nodes.values()] if gateway is not None else []

    # A Thread node reports its own uplink in its twin (the thrdnet feature
    # set); the OpenThread adapter merges those reports into its graph. The
    # registry is attached to the service later, so this reads it late-bound
    # too, and answers () until then.
    def _node_uplink_reports() -> tuple[NodeUplinkReport, ...]:
        registry = getattr(mesh_ref.get("service"), "node_registry", None)
        return uplink_reports_from_nodes(registry.all()) if registry is not None else ()

    meshes = create_meshes(
        radio_dir=settings.RADIO_DIR,
        protocols=radio_protocols,
        configured=settings.BORDER_ROUTER,
        product_default=border_router_default,
        mock_mesh_implied="mesh.mock" in sys.modules or settings.DEV_ENABLE_DEV_ENDPOINTS,
        registered_node_ids=_registered_node_ids,
        node_uplink_reports=_node_uplink_reports,
        openthread=OpenThreadOptions(
            ctl_socket=settings.OPENTHREAD_CTL_SOCKET,
            container_name=settings.OPENTHREAD_CONTAINER,
            rcp_reset_command=tuple(shlex.split(settings.OPENTHREAD_RCP_RESET_COMMAND)),
            gateway_address=settings.OPENTHREAD_GATEWAY_ADDRESS,
        ),
        mock_technology=settings.MOCK_MESH_TECHNOLOGY,
    )
    for mesh in meshes:
        log.info("Mesh on %s: %s (%s)", mesh.id, mesh.adapter.kind, type(mesh.adapter).__name__)
    if not meshes:
        log.warning("No mesh: no radio runs a mesh protocol")

    # Apply aiocoap monkey-patches before any Context.create_* call.
    # Must run here (not at module import time) so that test configurations
    # that skip _init_mesh also skip the patch, keeping the unit-test
    # environment clean. See src/mesh/_aiocoap_patches.py.
    from src.mesh import _aiocoap_patches

    _aiocoap_patches.apply()

    from src.core.devices.use_cases.on_demand_read_queue import OnDemandReadQueue
    from src.core.devices.use_cases.property_sync_manager import CommandsManager

    on_demand_read_queue = OnDemandReadQueue()
    commands_manager = CommandsManager(
        sync_event_port=sync_event_port,
        # A delivered NV write enqueues the written prop for a one-shot
        # deadband-bypass read, so the echo the gateway waits for is fresh
        # evidence rather than the accumulated twin (which goes stale when a
        # diff-carrying response is lost — firmware never re-reports an
        # unchanged property).
        force_read_port=on_demand_read_queue,
    )

    from src.infrastructure.persistence.repositories.device_links import DeviceLinkRepository
    from src.mesh.wire import ADVERTISE_PORT

    mesh_service = MeshService(
        meshes=meshes,
        on_demand_read_queue=on_demand_read_queue,
        broadcast_status_provider=broadcast_status_provider,
        multicast_address=f"[{settings.MESH_ADVERTISE_GROUP}]:{ADVERTISE_PORT}",
        link_store=DeviceLinkRepository(session_factory=get_session_local()),
    )
    mesh_ref["service"] = mesh_service
    mesh_service.sync_manager_factory = commands_manager.create_mesh_sync_manager
    # The STUCK threshold is a multiple of the poll interval, and an operator can
    # change that interval at runtime — so the sync managers read it live rather
    # than capturing it here. Wired after MeshService exists because it does not
    # yet at construction time (same reason as the seed source).
    commands_manager.set_poll_interval_source(mesh_service.poll_interval_sec)

    # Burst-classifier NodeStuckMonitor — inject before start() so MeshGateway
    # receives it during construction.
    from src.mesh.node_stuck_monitor import NodeStuckMonitor as _NodeStuckMonitor

    _node_stuck_monitor = _NodeStuckMonitor(
        threshold_sec=settings.MESH_NODE_STUCK_THRESHOLD_SEC,
    )
    mesh_service.node_stuck_monitor = _node_stuck_monitor

    await mesh_service.start()

    # Wire commands manager with MeshService functions (deferred to avoid circular import)
    commands_manager.wire(
        set_desired_fn=mesh_service.set_desired_property,
        request_expedited_poll_fn=mesh_service.request_expedited_poll,
    )

    # Register the sync manager observer to react to ONLINE<->OFFLINE transitions.
    # On recovery, properties parked OFFLINE are re-queued to PENDING, so writes
    # made while the node was away still reach it.
    from src.core.devices.use_cases.handlers.status_change_handler import (
        make_sync_manager_status_observer,
    )

    sync_observer = make_sync_manager_status_observer(commands_manager)
    mesh_service.register_status_change_observer(sync_observer)

    services.register("mesh", mesh_service.stop)
    # The adapter's own resources (the wsbrd control client's bus); the
    # topology client closes with the mesh service that reads it.

    async def _close_border_routers() -> None:
        for mesh in meshes:
            await mesh.adapter.close()

    services.register("border-router-control", _close_border_routers)
    log.info("Mesh service started")
    return mesh_service, meshes, commands_manager


def _init_error_store(services: ServiceRegistry) -> Any:
    """Initialize the centralized error store (bounded in-memory ring buffer)."""
    from src.infrastructure.logging.ring_emitters import ErrorStoreEmitter

    error_store = init_error_store(capacity=500)
    # Bridge ErrorStore records into the structured `error.*` log channel so
    # cloud-side observers see every recorded error as a typed envelope.
    error_store.add_observer(ErrorStoreEmitter().on_error_recorded)
    # No stop function needed — pure in-memory
    services.register("error-store", _noop_stop)
    log.info("ErrorStore initialized (capacity=500)")
    return error_store


def _init_observability_monitors(
    error_store: Any,
    mesh_service: Any,
    services: ServiceRegistry,
    *,
    meshes: Any,
    mesh_is_mocked: bool = False,
) -> tuple[Any, Any]:
    """Construct RCPHealthMonitor and FgetPayloadMonitor.

    Returns (rcp_health_monitor, fget_payload_monitor). Registers
    rcp_health_monitor for async stop. Injects fget_payload_monitor
    into MeshGateway.

    ``mesh_is_mocked`` (driven by ``DEV_DISABLE_RCP_HEALTH_MONITOR``): a
    mocked-mesh deployment has no RCP, so the RCP health monitor is skipped
    rather than left retry-looping against a docker-proxy that will never
    exist (the deployed demo gateway image defaults this on). FgetPayloadMonitor
    still runs — it watches poll payloads, which the mock fleet produces.

    It tails the log of the mesh whose border router logs radio faults in the
    ``rcp error NAME`` form the monitor parses (wsbrd, on the Wi-SUN radio),
    and is skipped when no mesh's does (ot-daemon does not). Tailing such a log
    would find nothing to record while the monitor held a log stream open for
    the life of the process; that radio's health is reported by its adapter's
    RCP manager instead.

    Returns (None, None) on construction failure (degraded startup).
    """
    try:
        from src.core.devices.use_cases.services.fget_payload_monitor import (
            FgetPayloadMonitor,
        )
        from src.core.observability.use_cases.diag_handlers import (
            set_fget_payload_monitor,
            set_rcp_health_monitor,
        )
        from src.infrastructure.rcp.rcp_health_monitor import RCPHealthMonitor

        rcp_monitor = None
        logged = next((m for m in meshes if m.adapter.capabilities.logs_rcp_faults), None)
        if mesh_is_mocked:
            services.mark_skipped("rcp-health-monitor")
            log.info("RCPHealthMonitor skipped (mock mesh — no RCP to monitor)")
        elif logged is None:
            services.mark_skipped("rcp-health-monitor")
            log.info("RCPHealthMonitor skipped (no mesh's border router logs RCP faults in the monitored form)")
        else:
            border_router = logged.adapter
            # log_source_factory: called on each (re)connect with the
            # last-seen Docker timestamp (floored to seconds) so the
            # adapter can resume the stream via Docker's `since=` query
            # param. Auto-detects Docker vs systemd mode via the factory.
            rcp_monitor = RCPHealthMonitor(
                error_store=error_store,
                log_source_factory=lambda since=None: border_router.create_rcp_log_source(since_unix_s=since),
                radio=logged.id,
            )
            set_rcp_health_monitor(rcp_monitor)
            services.register("rcp-health-monitor", rcp_monitor.stop)

        fget_monitor = FgetPayloadMonitor(error_store=error_store)
        set_fget_payload_monitor(fget_monitor)

        # Inject fget_monitor into MeshGateway so poll_node can call it.
        if mesh_service.gateway is not None:
            mesh_service.gateway.set_fget_payload_monitor(fget_monitor)
            log.info("FgetPayloadMonitor injected into MeshGateway")

        log.info("RCPHealthMonitor and FgetPayloadMonitor initialized")
        return rcp_monitor, fget_monitor  # noqa: TRY300

    except Exception:
        log.exception("Observability monitors failed to initialize; running degraded")
        return None, None


def _init_store(db: Any, services: ServiceRegistry) -> Any:
    """Create and hydrate the in-memory Store."""
    from src.core.devices.pack_records import PACK_STORE_RECORDS
    from src.infrastructure.store import Store
    from src.infrastructure.store.persistence import hydrate_store, make_flush_callback

    store = Store()
    store.register(NodeConfig, persistent=True)
    store.register(PropertySyncSnapshot, persistent=True)
    PACK_STORE_RECORDS.register_with(store, NodeConfig)
    store.set_persistence_callback(make_flush_callback(db))

    hydrate_counts = hydrate_store(store, db)
    services.register("store", _noop_stop)
    log.info("Store hydrated: %s", hydrate_counts)
    return store


def _seed_node_registry_from_configs(store: Any, node_registry: Any) -> list[Any]:
    """Recreate known devices in the NodeRegistry at boot, offline but typed.

    The registry is populated only by poll ingest, so after a restart it is
    empty and every commissioned device reads as type "Unknown" and drops out
    of the dashboard denominators until its own first poll lands. On a site
    with a few hundred devices that is several minutes during which the fleet
    looks like it is disappearing.

    Only the stored ``feature_mask`` is replayed -- the device's own
    declaration of what it is. Nothing operational is invented: no
    connectivity (the node stays offline until a real poll), and no property
    values. That restraint is load-bearing rather than tidy: a pack's boot
    recovery may wait until a device has reported, and decide it by asking
    whether any aggregate carries that feature set's data. A seeded *value*
    would answer yes on behalf of devices that have said nothing. The role
    registries are left empty for the same reason.

    Returns the seeded configs so the caller can prime their view models.
    """
    from src.core.devices.records import NodeConfig as _NodeConfig
    from src.mesh.features_desc import get_registry

    registry = get_registry()
    seeded: list[Any] = []
    for config in store.get_all(_NodeConfig):
        mask = config.feature_mask
        # None means the mask has never been observed here; 0 means a device
        # that declares nothing. Neither can be classified, so neither is
        # seeded -- such a device appears on its first poll.
        if not mask or not config.device_id:
            continue
        try:
            names = registry.feature_names_from_mask(mask)
            if not names:
                continue
            node = node_registry.get_or_create(config.device_id)
            # Two type surfaces have to agree: Node.device_type reads the mask,
            # while has_feature()/node_is_device_type() test for the presence of
            # a feature-set key. Seeding only the mask would make the roster name
            # a kind while the dashboard's kind filter dropped the same device.
            # The empty dicts carry no values -- just membership.
            #
            # Seed in feature-set declaration order, not in the order
            # ``names`` happens to iterate. ``names`` is a set of strings, so
            # its order is derived from Python's per-process string hash seed
            # and differs on every boot. That order is not cosmetic: it becomes
            # the key order of the node's feature-data dict, which in turn is
            # the order the device event log records one poll's diffs in. A
            # device with several feature sets therefore listed its events in a
            # different order after every restart, for the same underlying
            # data. ``registry.feature_sets`` is the ordered declaration list
            # the mask bits index into, so it gives the same order every boot
            # and the same order the data model declares.
            for feature_set in registry.feature_sets:
                if feature_set.name in names:
                    node.merge_feature_data(feature_set.name, {})
            node.merge_feature_data(NODE_SET, {"featureMask": mask})
            seeded.append(config)
        except Exception:  # noqa: BLE001 -- a bad row must not block startup
            log.warning("Could not seed device %s from stored feature mask", config.device_id, exc_info=True)

    if seeded:
        log.info("NodeRegistry seeded from stored feature masks: %d device(s), all offline", len(seeded))
    return seeded


def _prime_view_model_cache(
    view_model_cache: Any,
    context_service: Any,
    node_registry: Any,
    configs: list[Any],
    sync_state_seed: Any = None,
) -> None:
    """Build a view model for each seeded device so the frontend can see it.

    Seeding the registry alone is not enough: every read path the dashboard
    uses serves from the view-model cache, and that cache fills on poll.
    Without this the devices exist in memory and the screen still shows
    nothing.

    Runs separately from the seeding because neither the cache nor a usable
    context exists at that point -- the context reads services the packs
    start late, much further down the startup. A blanket
    ``recompute_all`` is not an alternative: it iterates the cache, which is
    empty, so it would do nothing at all.

    ``node_id`` and ``name`` must be passed rather than defaulted: the
    cache keys a VM by MAC when no node id is given, and the per-device
    route looks up by node id, so a defaulted entry 404s.
    """
    if view_model_cache is None or context_service is None or not configs:
        return

    from src.core.devices.aggregate.vm_build_inputs import VMBuildInputs

    primed = 0
    for config in configs:
        try:
            node = node_registry.get(config.device_id)
            if node is None:
                continue
            # Carries the operator's persisted desired values, which is how an
            # out-of-service device stays out of service across a restart
            # instead of reappearing as in-service until its first poll.
            #
            # Read the durable rows directly rather than through
            # CommandsManager.get_or_create. A sync manager seeds itself from
            # that table exactly once, on construction, and the write path for
            # a device this gateway has not registered records the operator's
            # target in the table and nowhere else. Building a manager here --
            # before any device has registered -- seeds it from the pre-reboot
            # table, so a write made during the rejoin never reaches it and the
            # gateway pushes the stale value back to the device and calls it
            # synced. Reading the rows leaves construction to registration.
            sync_states = None
            if sync_state_seed is not None:
                sync_states = sync_state_seed(config.device_id) or None
            view_model_cache.recompute_for_node(
                node,
                context_service.build_for_node(node),
                inputs=VMBuildInputs(
                    name=config.name,
                    node_id=config.node_id,
                    sync_states=sync_states,
                    is_detached=config.is_detached,
                ),
            )
            primed += 1
        except Exception:  # noqa: BLE001 -- one bad device must not block startup
            log.warning("Could not prime view model for %s", config.device_id, exc_info=True)

    if primed:
        log.info("View-model cache primed for %d seeded device(s)", primed)


# ─── Feature services (degraded on failure) ────────────────────────────────


def _init_alarm_system(store: Any, alarm_config_cache: Any, services: ServiceRegistry) -> Any:
    """Initialize AlarmRegistry with per-node AlarmManagers.

    Returns None when construction fails (degraded startup); the failure is
    marked on ``alarm-registry``.
    """
    try:
        from src.core.alarms.composition import build_alarm_system

        alarm_registry = build_alarm_system(store, alarm_config_cache)
        services.register("alarm-registry", _noop_stop)
    except Exception as e:
        log.exception("Alarm system failed to initialize")
        services.mark_failed("alarm-registry", f"{type(e).__name__}: {e}")
        return None
    else:
        return alarm_registry


def _init_alarm_catalog() -> Any:
    """Build the composed per-feature-set alarm catalog (the AlarmCatalog seam).

    The single explicit site that registers the product's alarm vocabulary (the
    boards its packs ship) into an ``AlarmCatalog``. Were the registration to
    move into the pack manifests, its shape would stay as it is.
    """
    from src.core.alarms.composition import build_alarm_catalog

    return build_alarm_catalog()


def _init_view_model_cache(
    services: ServiceRegistry,
    served_kinds: frozenset[str] | None = None,
) -> Any:
    """Initialize the view-model cache singleton (a feature service).

    Pure-Python in-memory cache. Hands out per-device node view models
    (a pack's kind rides its embedded variant) to API handlers
    as O(1) dict lookups. Recomputed on per-node ingest (via
    view_model_cache_handler) and on five context-change boundaries.

    ``served_kinds`` are the device kinds the product's view-model union
    carries; a node of any other kind is cached as the generic variant.
    """
    from src.core.devices.aggregate.view_model_cache import ViewModelCache
    from src.core.devices.rules.build_node_view_model import (
        build_node_view_model,
    )

    def node_builder(
        node: Any,
        now: Any,
        node_id: Any,
        name: Any,
        *,
        sync_states: Any = None,
        ctx: Any = None,
        active_alarm_count: int = 0,
        has_unacknowledged: bool = False,
        node_status: Any = None,
        is_detached: bool = False,
    ) -> Any:
        return build_node_view_model(
            node=node,
            now=now,
            node_id=node_id,
            name=name,
            sync_states=sync_states,
            fleet_ctx=ctx,
            active_alarm_count=active_alarm_count,
            has_unacknowledged=has_unacknowledged,
            node_status=node_status,
            is_detached=is_detached,
            served_kinds=served_kinds,
        )

    cache = ViewModelCache(node_vm_builder=node_builder)
    services.register("view-model-cache", _noop_stop)
    log.info("ViewModelCache initialized")
    return cache


async def _init_diagnostics(mesh_service: Any, services: ServiceRegistry) -> Any:
    """Initialize the poll tracer that feeds the diagnostic queries.

    The diagnostic *transport* is the HTTP API — ``/api/v1/diag``
    for remote callers and ``/api/internal/diag`` for on-box ones. What
    survives here is the state those routes read: ``PollTracer``, its mesh
    callback, and the 5 s failure sampler. ``poll-trace``, ``poll-errors``
    and ``health`` degrade **silently** without the sampler, which is why it
    stays registered as a service rather than being folded into a route.

    The diag ``buffer`` / ``stats`` queries read the unified ``DeviceEventRing`` filtered by
    ``REPORTED_CHANGE``, populated by the ``reported_change_handler``
    mesh observer registered in ``_init_observability`` lifespan code.
    """
    try:
        from src.core.observability.use_cases.poll_tracer import PollTracer

        poll_tracer = PollTracer(maxlen=200)
        mesh_service.register_update_callback(poll_tracer.on_node_update)

        async def _poll_tracer_sampler() -> None:
            while True:
                await sleep(5)
                nodes = mesh_service.get_discovered_nodes()
                poll_tracer.sample_failures(nodes)

        poll_tracer_task = create_supervised_task(
            _poll_tracer_sampler(),
            component="diagnostics",
            name="poll-tracer-sampler",
        )

        async def stop_diagnostics() -> None:
            poll_tracer_task.cancel()
            with suppress(asyncio.CancelledError):
                await poll_tracer_task

        services.register("diagnostics", stop_diagnostics)
        log.info("Diagnostics initialized (PollTracer)")
    except Exception as e:
        log.exception("Diagnostics failed to initialize")
        services.mark_failed("diagnostics", f"{type(e).__name__}: {e}")
        return None
    else:
        return poll_tracer


def _init_device_update_callback(
    store: Any,
    db: Any,
    mesh_service: Any,
    alarm_registry: Any,
    device_event_log: Any,
    field_summary_window: Any,
    services: ServiceRegistry,
    gateway_context_service: Any,
    device_registry: Any = None,
    temp_trends_registry: Any = None,
    asset_tag_registry: Any = None,
    tag_identify_orchestrator: Any = None,
    tag_demo_sightings: Any = None,
    view_model_cache: Any = None,
    commands_manager: Any = None,
    pack_ingestion_handlers: Sequence[Callable[..., Any]] = (),
    pack_pre_view_model_handlers: Sequence[Callable[..., Any]] = (),
    pack_poll_handlers: Sequence[Callable[[PollHandlerDeps], Any]] = (),
    device_event_ring: Any = None,
    polled_rows: tuple[Any, ...] = (),
    learned_schema_service: Any = None,
    setup_incomplete: Callable[[str], bool] | None = None,
    app_hold_effects: dict[str, str] | None = None,
) -> Any:
    """Wire the per-device update callback with all handlers.

    ``polled_rows`` are the maintained per-device read models a poll ingest
    must reach: each is marked before the handler chain and refreshed after it.
    ``pack_ingestion_handlers`` are the post-ingest handler factories the
    packs' lifespan services returned (``PackServices.ingestion_handlers``);
    ``pack_pre_view_model_handlers``
    the factories whose handlers run just before the view-model cache
    (``PackServices.pre_view_model_handlers``); ``pack_poll_handlers`` the
    factories whose handlers run after the core's alarm handlers
    (``PackServices.poll_handlers``). ``gateway_context_service``
    builds each rebuilt view model's context; it is returned when the
    view-model cache exists, and None otherwise.
    """
    try:
        from src.core.devices.node_domain import NodeRegistry
        from src.core.devices.use_cases.handlers.alarm_handler import make_alarm_handler
        from src.core.devices.use_cases.handlers.app_failure_alarm_handler import make_app_failure_alarm_handler
        from src.core.devices.use_cases.handlers.app_hold_alarm_handler import make_app_hold_alarm_handler
        from src.core.devices.use_cases.handlers.app_write_refused_handler import make_app_write_refused_handler
        from src.core.devices.use_cases.handlers.asset_tag_handler import make_asset_tag_handler
        from src.core.devices.use_cases.handlers.auto_commission_handler import make_auto_commission_handler
        from src.core.devices.use_cases.handlers.event_log_handler import make_event_log_handler
        from src.core.devices.use_cases.handlers.feature_mask_prune_handler import (
            make_feature_mask_prune_handler,
        )
        from src.core.devices.use_cases.handlers.field_summary_handler import make_field_summary_handler
        from src.core.devices.use_cases.handlers.force_read_event_handler import (
            make_force_read_event_handler,
        )
        from src.core.devices.use_cases.handlers.nv_config_handler import make_nv_config_handler
        from src.core.devices.use_cases.handlers.property_sync_handler import make_property_sync_handler
        from src.core.devices.use_cases.handlers.temp_trends_handler import make_temp_trends_handler
        from src.core.devices.use_cases.poll_ingest import PollIngest

        node_reg = device_registry.node_registry if device_registry is not None else NodeRegistry()

        # Build the view-model cache handler. Inserted between the NV
        # handlers and alarm_handler so cached VMs reflect post-NV state when
        # alarms evaluate.
        # The handler self-gates on view_model_cache_enabled; when the feature flag is
        # off it is a no-op and no VM computation is performed.
        vm_cache_handler = None
        context_service = None
        if view_model_cache is not None:
            from src.core.devices.use_cases.handlers.view_model_cache_handler import (
                make_view_model_cache_handler,
            )
            from src.core.gateway.use_cases.services.gateway_settings_service import (
                GatewaySettingsService,
            )

            _settings_service = GatewaySettingsService(db)
            context_service = gateway_context_service
            vm_cache_handler = make_view_model_cache_handler(
                cache=view_model_cache,
                node_registry=node_reg,
                context_service=context_service,
                settings_service=_settings_service,
                alarm_registry=alarm_registry,
                commands_manager=commands_manager,  # drift alarms
                setup_incomplete_fn=setup_incomplete,
            )
            if alarm_registry is not None:
                # The VM carries the alarm count, and the poll that rebuilds it
                # runs before the alarms it raises; an offline device then goes
                # unpolled, and an acknowledgement has no poll at all. Every
                # transition rebuilds that device's VM once it is over.
                from src.core.devices.use_cases.handlers.view_model_cache_handler import (
                    make_alarm_transition_rebuilder,
                )

                alarm_registry.add_transition_listener(
                    make_alarm_transition_rebuilder(
                        store=store,
                        cache=view_model_cache,
                        node_registry=node_reg,
                        context_service=context_service,
                        settings_service=_settings_service,
                        alarm_registry=alarm_registry,
                        commands_manager=commands_manager,
                        setup_incomplete_fn=setup_incomplete,
                    )
                )

            from src.core.devices.rules.write_policies import WRITE_POLICIES
            from src.core.devices.use_cases.handlers.write_recompute_handler import (
                CORE_OPTIMISTIC_WRITES,
                make_device_vm_rebuilder,
                make_name_change_observer,
                make_write_recompute_handler,
            )

            write_recompute = make_write_recompute_handler(
                cache=view_model_cache,
                node_registry=node_reg,
                context_service=context_service,
                settings_service=_settings_service,
                store=store,
                device_registry=device_registry,
                alarm_registry=alarm_registry,
                setup_incomplete_fn=setup_incomplete,
                watched_properties=CORE_OPTIMISTIC_WRITES | WRITE_POLICIES.optimistic_writes(),
            )
            mesh_service.register_write_observer(write_recompute)

            # A rename changes no property, so the write observer never sees it.
            # Rebuild the renamed device's view model inside the store write, so
            # the new name is on the read that follows the rename.
            store.register_observer(
                NodeConfig,
                make_name_change_observer(
                    cache=view_model_cache,
                    rebuild=make_device_vm_rebuilder(
                        cache=view_model_cache,
                        node_registry=node_reg,
                        context_service=context_service,
                        settings_service=_settings_service,
                        store=store,
                        device_registry=device_registry,
                        alarm_registry=alarm_registry,
                        setup_incomplete_fn=setup_incomplete,
                    ),
                    setup_incomplete_fn=setup_incomplete,
                ),
            )

        # Post-ingest handlers the composed packs contribute, each given this chain's node registry.
        pack_handlers = [make(node_registry=node_reg) for make in pack_ingestion_handlers]
        poll_deps = PollHandlerDeps(alarm_registry=alarm_registry, node_registry=node_reg)

        handlers = [
            make_auto_commission_handler(db, alarm_registry, mesh_service),
            make_event_log_handler(device_event_log, node_reg),
            # Record drained force-read batches (incl. unchanged
            # values + enqueue→response latency) into the unified event ring.
            make_force_read_event_handler(device_event_ring) if device_event_ring is not None else None,
            # Prune Node + nv_config from node.featureMask BEFORE the NV
            # handlers, so a feature set the firmware has dropped is gone
            # before anything re-records it.
            make_feature_mask_prune_handler(
                node_reg,
                mesh_service,
                learned_schema_service.sets_for if learned_schema_service is not None else None,
            ),
            make_nv_config_handler(node_reg),
            # After nv_config so the reported side it snapshots is the same
            # one that handler just merged, and after the prune so a pruned
            # feature set does not come straight back as a fresh row.
            make_property_sync_handler(node_reg, commands_manager, mesh_service.node_learned_sets)
            if commands_manager is not None
            else None,
            # After the delivery and echo of this poll are folded in, so the
            # writes it tags are only those the node was sent and did not
            # take; before the view-model cache so the refusal shows this poll.
            make_app_write_refused_handler(commands_manager, node_reg) if commands_manager is not None else None,
            make_field_summary_handler(field_summary_window, node_reg),
            *(make(node_registry=node_reg) for make in pack_pre_view_model_handlers),
            vm_cache_handler,
            make_alarm_handler(
                alarm_registry,
                node_registry=node_reg,
                learned_sets=learned_schema_service.node_sets if learned_schema_service is not None else None,
            ),
            make_app_failure_alarm_handler(alarm_registry, node_reg),
            make_app_hold_alarm_handler(alarm_registry, node_reg, app_hold_effects),
            # After the core's alarm handlers, so a pack's handler sees the alarms this poll raised.
            *(make(poll_deps) for make in pack_poll_handlers),
            make_temp_trends_handler(temp_trends_registry, node_reg) if temp_trends_registry is not None else None,
            make_asset_tag_handler(
                asset_tag_registry,
                node_reg,
                tag_identify_orchestrator,
                tag_demo_sightings,
            )
            if asset_tag_registry is not None
            else None,
            *pack_handlers,  # After the asset-tag ingest: a pack may act on this poll's sightings.
        ]
        handlers = [h for h in handlers if h is not None]

        poll_ingest = PollIngest(
            store=store, handlers=handlers, device_registry=device_registry, polled_rows=polled_rows
        )
        mesh_service.set_poll_ingest(poll_ingest)
        services.register("ingestion", _noop_stop)
        log.info("Poll ingest wired with %d handlers", len(handlers))

        # Rejoin signal: RejoinDispatcher and all its subscribers.
        from src.core.devices.use_cases.services.expected_down_clearance_observer import (
            ExpectedDownClearanceObserver,
        )
        from src.core.devices.use_cases.services.rejoin_dispatcher import (
            RejoinDispatcher,
        )

        rejoin_dispatcher = RejoinDispatcher(node_registry=node_reg)
        # Clears expected-down state on re-registration.
        rejoin_dispatcher.subscribe(ExpectedDownClearanceObserver(node_reg))
        # No observer clears the dropped-poll count: a node that registers
        # may still be unreachable, so only a poll reply resets it.
        # A rebooted device is the one most likely to be missing
        # writes, and its registration datagram arrives well before the
        # online/offline bookkeeping notices. Restart the retry ladder now
        # rather than waiting out a backoff set while it was unreachable.
        if commands_manager is not None:
            from src.core.devices.use_cases.services.sync_retry_kick_observer import (
                SyncRetryKickObserver,
            )

            rejoin_dispatcher.subscribe(SyncRetryKickObserver(commands_manager))
            log.info("SyncRetryKickObserver subscribed to RejoinDispatcher")
        else:
            log.warning("SyncRetryKickObserver not wired: commands_manager is None (mock/test path?)")
        # Stuck-transport burst-classifier clearance observer.
        from src.core.devices.use_cases.services.stuck_node_clearance_observer import (
            StuckNodeClearanceObserver,
        )

        _stuck_clearance = StuckNodeClearanceObserver(mesh_service.node_stuck_monitor)
        rejoin_dispatcher.subscribe(_stuck_clearance)
        log.info("StuckNodeClearanceObserver subscribed to RejoinDispatcher")
        node_reg.add_unregister_observer(_stuck_clearance.on_node_unregistered)
        log.info("StuckNodeClearanceObserver wired to NodeRegistry unregistration path")

        # One observer for a re-registration, fired by the gateway after its
        # dedup: a node re-sends `register` on every advertisement until it is
        # reached, and only the first of such a run is news. It marks the Node
        # for reclassification — the next poll's feature set is authoritative
        # and replaces the accumulated one, which firmware-swap and role-change
        # need (see Node.mark_for_reclassification and
        # DeviceRegistry._reconcile_sub_aggregates) — and fans out the rejoin.
        rejoin_tasks: set[asyncio.Task[None]] = set()

        def _on_registration(mac: str) -> None:
            node = node_reg.get(mac)
            if node is not None:
                node.mark_for_reclassification()
            task = asyncio.create_task(rejoin_dispatcher.on_rejoin(mac), name=f"rejoin_dispatch_{mac}")
            rejoin_tasks.add(task)
            task.add_done_callback(rejoin_tasks.discard)

        mesh_service.register_registration_observer(_on_registration)
        log.info(
            "Registration observer wired (reclassify + rejoin, %d subscriber(s))", rejoin_dispatcher.subscriber_count
        )

        # Wire the alarm status-change observer. Must happen AFTER the
        # sync status-change observer (registered in _init_mesh) so log output is
        # sync-first, alarm-second — matches operator expectations.
        from src.core.devices.use_cases.handlers.alarm_handler import make_alarm_status_observer

        alarm_observer = make_alarm_status_observer(alarm_registry, node_reg)
        mesh_service.register_status_change_observer(alarm_observer)
        log.info("Alarm status-change observer registered with mesh_service")
    except Exception as e:
        log.exception("Device update callback failed to initialize")
        services.mark_failed("ingestion", f"{type(e).__name__}: {e}")
        return None
    else:
        return context_service


def _init_device_event_log(mesh_service: Any, services: ServiceRegistry) -> Any:
    """Initialize the per-device + global event log ring buffers.

    Delegates construction + write-observer registration to
    ``src.core.devices.composition.build_device_event_log``; the composition
    root owns the service-registry slot and the failure-mode contract.
    """
    try:
        from src.core.devices.composition import build_device_event_log

        device_event_log = build_device_event_log(mesh_service)
        services.register("device-event-log", _noop_stop)
    except Exception as e:
        log.exception("DeviceEventLog failed to initialize")
        services.mark_failed("device-event-log", f"{type(e).__name__}: {e}")
        return None
    else:
        return device_event_log


def _init_node_log(
    settings: Any, mesh_service: Any, session_factory: Any, services: ServiceRegistry
) -> tuple[Any, Any]:
    """The tokenized log: its store and dictionary, and the reader that rides the polls.

    The dictionary starts with the core's formats (``log_formats_core.json``
    beside the data model), every format kept before, and the strings of each
    bundle in the firmware library, so one uploaded before this ran decodes too.
    Best-effort: without it the gateway polls as before and keeps no node log.
    """
    try:
        from src.core.devices.node_log.service import NodeLogService
        from src.infrastructure.persistence.repositories.node_logs import NodeLogRepository
        from src.mesh.node_log_reader import NodeLogReader

        service = NodeLogService(NodeLogRepository(session_factory=session_factory))
        core_dictionary = Path(__file__).resolve().parent / "mesh" / "log_formats_core.json"
        service.load_dictionary(core_dictionary.read_text() if core_dictionary.exists() else None)
        if not settings.DEV_USE_MOCK_FIRMWARE:
            for bundle in sorted(Path(settings.FIRMWARE_TFTP_ROOT).glob("*.fpk")):
                try:
                    service.add_bundle(bundle.read_bytes(), bundle.name)
                except (OSError, ValueError) as e:
                    log.warning("node log: no strings from %s: %s", bundle.name, e)
        reader = NodeLogReader(service)
        if mesh_service.gateway is not None:
            mesh_service.gateway.log_reader = reader
    except Exception as e:
        log.exception("Node log failed to initialize")
        services.mark_failed("node-log", f"{type(e).__name__}: {e}")
        return None, None
    else:
        return service, reader


def _init_learned_schemas(settings: Any, session_factory: Any, services: ServiceRegistry) -> Any:
    """The feature sets learned from application bundles: the store, and every bundle in the library.

    A bundle uploaded before this ran (or before the store existed) is learned
    here. Best-effort: without it the gateway decodes only its compiled sets, as before.
    """
    try:
        from src.core.firmware.learned.service import LearnedSchemaService
        from src.infrastructure.persistence.repositories.learned_schemas import LearnedSchemaRepository
        from src.mesh.features_desc import get_registry

        service = LearnedSchemaService(LearnedSchemaRepository(session_factory=session_factory), get_registry())
        if not settings.DEV_USE_MOCK_FIRMWARE:
            for bundle in sorted(Path(settings.FIRMWARE_TFTP_ROOT).glob("*.fpk")):
                try:
                    service.add_bundle(bundle.read_bytes(), bundle.name)
                except OSError as e:
                    log.warning("learned sets: cannot read %s: %s", bundle.name, e)
    except Exception as e:
        log.exception("Learned feature sets failed to initialize")
        services.mark_failed("learned-sets", f"{type(e).__name__}: {e}")
        return None
    else:
        return service


async def _init_firmware(
    db: Any,
    store: Any,
    mesh_service: Any,
    settings: Any,
    services: ServiceRegistry,
    error_store: Any = None,
    node_registry: Any = None,
    audit_log_repo: Any = None,
    packs: Sequence[PackRegistration] = (),
    on_commissioned: Sequence[Any] = (),
) -> Any:
    """Initialize firmware provider, rollout coordinator, and bulk commissioning.

    With ``DEV_USE_MOCK_FIRMWARE`` the library is in memory, seeded with the
    core's boards and then each pack's ``mock_firmware`` entries that are not
    already there.

    The composition root constructs the FirmwareProvider adapter (mock or
    filesystem) and the NodeAdapter — both are infrastructure-touching
    decisions. The pure firmware-context wiring is delegated to
    ``src.core.firmware.composition.build_firmware``; the bulk-commissioning
    service (which lives under the commissioning context but starts in the
    same feature-services stage of the lifespan) is delegated
    to ``src.core.commissioning.composition.build_bulk_commissioning_service``.
    """
    try:
        from src.core.commissioning.composition import build_bulk_commissioning_service
        from src.core.firmware.composition import build_firmware

        firmware_provider: FirmwareProvider
        if settings.DEV_USE_MOCK_FIRMWARE:
            _mock_fw = InMemoryFirmwareProvider()
            for pack in packs:
                for processor, version, size_bytes in pack.mock_firmware:
                    if version not in _mock_fw.get_available_versions(processor):
                        _mock_fw.add_version(processor, version, size_bytes=size_bytes)
            firmware_provider = _mock_fw
            log.info("Using mock firmware provider (DEV_USE_MOCK_FIRMWARE=true)")
        else:
            firmware_provider = FilesystemFirmwareProvider()
            # Each bundle's transit file (.fpz), for one uploaded before the
            # gateway wrote them. Best-effort: without them nodes fetch the .fpk.
            try:
                await asyncio.to_thread(firmware_provider.sync_transit)
            except OSError as e:
                log.warning("Bundles in transit not written: %s", e)

        # TFTP writability preflight. Firmware uploads write .gbl
        # files into FIRMWARE_TFTP_ROOT; if the dir is not writable the failure
        # otherwise only surfaces as an opaque HTTP 500 at upload time. Surface
        # it at boot instead: log remediation, record to ErrorStore, and mark
        # the firmware service degraded (the gateway still boots). Skipped under
        # mock firmware (it never writes real .gbl files, and /srv/tftp may
        # not exist on a dev box).
        if not settings.DEV_USE_MOCK_FIRMWARE:
            from src.core.firmware.rules.tftp_preflight import probe_tftp_writable

            ok, err = probe_tftp_writable(Path(settings.FIRMWARE_TFTP_ROOT))
            if ok:
                log.info("TFTP root %s is writable", settings.FIRMWARE_TFTP_ROOT)
            else:
                log.error(
                    "TFTP root %s is not writable — firmware upload will fail. "
                    "Fix with: sudo chown 1000:1000 %s && sudo chmod 775 %s  (error: %s)",
                    settings.FIRMWARE_TFTP_ROOT,
                    settings.FIRMWARE_TFTP_ROOT,
                    settings.FIRMWARE_TFTP_ROOT,
                    err,
                )
                if error_store is not None:
                    error_store.record_exception(
                        OSError(err),
                        component="firmware.tftp",
                        severity=Severity.HIGH,
                        error_code="tftp_root_not_writable",
                    )
                services.mark_failed("firmware", f"TFTP root not writable: {err}")
                return None, None, None, None, None

        from src.core.firmware.use_cases.node_adapter import FirmwareNodeAdapter
        from src.infrastructure.tasks.supervised_task import SupervisedTaskSpawner

        firmware_node_adapter = FirmwareNodeAdapter(store=store, mesh_service=mesh_service)
        rollout_coordinator, firmware_event_log, rollout_history_ring = await build_firmware(
            db=db,
            store=store,
            mesh_service=mesh_service,
            node_adapter=firmware_node_adapter,
            settings_path=Path(settings.FIRMWARE_SETTINGS_PATH),
            spawner=SupervisedTaskSpawner(component="firmware"),
            node_registry=node_registry,
            firmware_provider=firmware_provider,
        )
        # Wire OFFLINE→ONLINE recovery observer so RolloutCoordinator re-queues
        # processors that failed at trigger time because the device was offline.
        # Observer is isolated by the per-observer try/except; ordering
        # relative to sync/alarm observers is NOT load-bearing.
        from src.core.devices.use_cases.handlers.rollout_recovery_handler import (
            make_rollout_recovery_observer,
        )

        rollout_recovery_observer = make_rollout_recovery_observer(rollout_coordinator)
        mesh_service.register_status_change_observer(rollout_recovery_observer)
        log.info("Rollout-recovery observer registered on mesh_service")

        bulk_commissioning_service = build_bulk_commissioning_service(
            store=store,
            mesh_service=mesh_service,
            spawner=SupervisedTaskSpawner(component="commissioning"),
            audit_log_repo=audit_log_repo,
            on_commissioned=on_commissioned,
            install_feature_set=next((p.install_feature_set for p in packs if p.install_feature_set), None),
        )

        async def stop_firmware() -> None:
            await bulk_commissioning_service.stop()
            await rollout_coordinator.stop()

        services.register("firmware", stop_firmware)
    except Exception as e:
        log.exception("Firmware system failed to initialize")
        services.mark_failed("firmware", f"{type(e).__name__}: {e}")
        return None, None, None, None, None
    else:
        return (
            firmware_provider,
            rollout_coordinator,
            firmware_event_log,
            rollout_history_ring,
            bulk_commissioning_service,
        )


def _holds_site_key() -> bool:
    """Whether the gateway has made its site key, so it signs every bundle uploaded.

    A key store it cannot read counts as holding one: the campaign then sends only
    signed bundles, which every secure node can check.
    """
    from src.api.dependencies.assertion_deps import keys_folder
    from src.core.auth.agent_tokens import GATEWAY_ISSUER
    from src.core.firmware.site_key import KEY_ALGORITHMS, SITE_KEY_PURPOSE
    from src.infrastructure.auth.key_store import KeyStore, KeyStoreError

    try:
        store = KeyStore(keys_folder(), GATEWAY_ISSUER, algorithms=KEY_ALGORITHMS)
        return store.existing_key(SITE_KEY_PURPOSE) is not None
    except (KeyStoreError, OSError):
        return True


def _init_mfota(
    *,
    store: Any,
    mesh_service: Any,
    node_registry: Any,
    firmware_provider: Any,
    rollout_coordinator: Any,
    session_factory: Any,
    services: ServiceRegistry,
    receiver_roles: ReceiverRoles,
    meshes: Any,
) -> Any:
    """Initialize the multicast FOTA campaign service beside the rollout coordinator.

    It serves from the same firmware library and shares nodes with rollouts, so
    it needs both; without them there is nothing to broadcast and no one to
    hand a staged image to. A campaign that was running before this boot comes
    back paused.

    A campaign sends on one mesh, which the operator picks, so the sender has
    a socket per mesh, each leaving by that mesh's interface. A mesh whose
    border router keeps a transmit counter (wsbrd's TxDuration) guards on it
    too; on any other (Thread) the guardrail is the mesh's poll success alone.
    """
    if firmware_provider is None or rollout_coordinator is None:
        services.mark_skipped("mfota")
        return None
    if not meshes:
        log.info("Multicast FOTA sender skipped: no mesh to carry it")
        services.mark_skipped("mfota")
        return None
    try:
        from src.core.firmware.use_cases.settings_loader import load_firmware_settings
        from src.core.mfota.composition import build_mfota
        from src.core.mfota.entities import MulticastMesh
        from src.core.mfota.rules.pacing import MeshPacing, with_settings
        from src.infrastructure.config import get_settings
        from src.infrastructure.persistence.repositories.mfota_sessions import MfotaSessionRepository
        from src.infrastructure.tasks.supervised_task import SupervisedTaskSpawner
        from src.mesh.link_health import LinkHealth
        from src.mesh.mfota_sender import MfotaSender, MfotaSenders

        gateway = mesh_service.gateway
        firmware_settings_path = Path(get_settings().FIRMWARE_SETTINGS_PATH)

        def _pacing(technology: str) -> MeshPacing:
            # Read each time: the operator may change the settings between campaigns.
            return with_settings(
                technology, *load_firmware_settings(firmware_settings_path).multicast_pacing(technology)
            )

        def _advertised(mesh_id: str) -> Callable[[], float | None]:
            sweep = gateway.sweeps.get(mesh_id) if gateway is not None else None
            return lambda: sweep.last_advertisement_at if sweep is not None else None

        sender = MfotaSenders(
            [
                (
                    MulticastMesh(id=m.id, technology=m.technology),
                    MfotaSender(_advertised(m.id), interface=m.adapter.interface),
                )
                for m in meshes
            ]
        )
        mfota_service = build_mfota(
            repo=MfotaSessionRepository(session_factory),
            transport=sender,
            images=firmware_provider,
            rollouts=rollout_coordinator,
            link_health=LinkHealth(
                mesh_service.performance_monitor,
                {m.id: m.adapter.tx_counter for m in meshes if m.adapter.tx_counter is not None},
                lambda: {node.uri: node.mesh_id for node in mesh_service.get_discovered_nodes()},
            ),
            spawner=SupervisedTaskSpawner(component="mfota"),
            store=store,
            node_registry=node_registry,
            mesh_service=mesh_service,
            receiver_roles=receiver_roles,
            pacing=_pacing,
            signs_bundles=_holds_site_key,
        )
        rollout_coordinator.set_exclusion(mfota_service)

        async def stop_mfota() -> None:
            await mfota_service.stop_service()
            sender.close()

        services.register("mfota", stop_mfota)
    except Exception as e:
        log.exception("Multicast FOTA failed to initialize")
        services.mark_failed("mfota", f"{type(e).__name__}: {e}")
        return None
    else:
        return mfota_service


def _init_mfota_update(
    *,
    mfota_service: Any,
    store: Any,
    mesh_service: Any,
    node_registry: Any,
    rollout_coordinator: Any,
    session_factory: Any,
    services: ServiceRegistry,
    receiver_roles: ReceiverRoles,
) -> Any:
    """Initialize the multicast update service over the campaign service.

    An update chains campaigns and applies each to the nodes that staged it, so
    it holds nodes against rollouts as a campaign does: it takes the campaign
    service's place as the rollout coordinator's exclusion, and answers for
    both. Its apply pacing is the firmware settings' (``max_concurrent``,
    ``commit_rejoin_timeout_sec``), read each tick.
    """
    if mfota_service is None:
        services.mark_skipped("mfota_update")
        return None
    try:
        from src.core.firmware.use_cases.settings_loader import load_firmware_settings
        from src.core.mfota.composition import build_mfota_update
        from src.core.mfota.use_cases.update_service import ApplyPacing
        from src.infrastructure.config import get_settings
        from src.infrastructure.persistence.repositories.mfota_updates import MfotaUpdateRepository
        from src.infrastructure.tasks.supervised_task import SupervisedTaskSpawner

        firmware_settings_path = Path(get_settings().FIRMWARE_SETTINGS_PATH)

        def _apply_pacing() -> ApplyPacing:
            fw = load_firmware_settings(firmware_settings_path)
            return ApplyPacing(max_concurrent=fw.max_concurrent, timeout_s=float(fw.commit_rejoin_timeout_sec))

        update_service = build_mfota_update(
            repo=MfotaUpdateRepository(session_factory),
            campaigns=mfota_service,
            rollouts=rollout_coordinator,
            spawner=SupervisedTaskSpawner(component="mfota_update"),
            store=store,
            node_registry=node_registry,
            mesh_service=mesh_service,
            receiver_roles=receiver_roles,
            apply_pacing=_apply_pacing,
        )
        rollout_coordinator.set_exclusion(update_service)
        services.register("mfota_update", update_service.stop_service)
    except Exception as e:
        log.exception("Multicast updates failed to initialize")
        services.mark_failed("mfota_update", f"{type(e).__name__}: {e}")
        return None
    else:
        return update_service


# ─── Optional services (best-effort) ───────────────────────────────────────


def _init_monitoring(settings: Any, services: ServiceRegistry) -> Any:
    """Start memory watchdog background task."""
    try:
        memory_budget = settings.MEMORY_BUDGET_MB
        watchdog_task = create_supervised_task(
            memory_watchdog_loop(budget_mb=memory_budget, interval_seconds=60),
            component="infra",
            name="memory-watchdog",
        )

        async def stop_watchdog() -> None:
            watchdog_task.cancel()
            with suppress(asyncio.CancelledError):
                await watchdog_task

        services.register("memory-watchdog", stop_watchdog)
        log.info("Memory watchdog started (budget=%dMB)", memory_budget)
    except Exception as e:
        log.exception("Memory watchdog failed to start")
        services.mark_failed("memory-watchdog", f"{type(e).__name__}: {e}")
        return None
    else:
        return watchdog_task


def _init_pack_state(app: FastAPI, services: ServiceRegistry) -> None:
    """Run each pack's ``state_inits``, registering the stop each returns.

    Best-effort, like the rest of the optional services: a step that raises is recorded as
    failed and the gateway boots without it.
    """
    for pack in getattr(app.state, "product_packs", ()) or ():
        for step in pack.state_inits:
            try:
                stop = step.init(app)
            except Exception as e:
                log.exception("Pack %s: %s failed to start", pack.id, step.name)
                services.mark_failed(step.name, f"{type(e).__name__}: {e}")
                continue
            if stop is not None:
                services.register(step.name, stop)


async def _init_dev_services(settings: Any, services: ServiceRegistry) -> Any:
    """Initialize MockNetManager and, when DEV_MOCKNET_AUTOSTART is set, start
    the in-process mock fleet on the uvicorn event loop.

    The network must start on the lifespan's loop. One started on another
    loop (a background thread's, say) leaves its tasks bound there, and every
    dev-API scenario switch or reset then raises "Future attached to a
    different loop".
    """
    mocknet_manager = None
    if not settings.DEV_ENABLE_DEV_ENDPOINTS:
        services.mark_skipped("dev-tools")
        return mocknet_manager

    try:
        from src.simulation.manager import MockNetManager

        mocknet_manager = MockNetManager(
            default_scenario=settings.DEV_MOCKNET_DEFAULT_SCENARIO,
            control_port=settings.DEV_MOCKNET_CONTROL_PORT,
        )

        if settings.DEV_MOCKNET_AUTOSTART:
            status = await mocknet_manager.start()
            log.info(
                "MockNet auto-started: %s nodes, scenario=%s",
                status.get("node_count", 0),
                status.get("scenario"),
            )
        else:
            log.info("MockNetManager initialized")

        async def stop_dev() -> None:
            if mocknet_manager and mocknet_manager.is_running:
                await mocknet_manager.stop()

        services.register("dev-tools", stop_dev)
    except Exception as e:
        log.exception("Dev tools failed to initialize")
        services.mark_failed("dev-tools", f"{type(e).__name__}: {e}")
        return None
    else:
        return mocknet_manager


def _init_host_state(app: FastAPI, settings: Any, services: ServiceRegistry, *, meshes: Any, card: Any) -> None:
    """Publish what the routes reach of the host on ``app.state``: the radios, the updater and the auth singletons.

    ``card`` is the Wi-SUN card's services (``wisun_card.WisunCard``), None
    where it does not run. The lifespan writes ``app.state`` (here and in its own body); nothing in
    ``src/core/`` does (tests/unit/architecture/test_invariant_app_state_isolation.py).
    """
    from src.infrastructure.auth.session_store import SessionStore
    from src.infrastructure.auth.users_file_auth import users_file_auth
    from src.infrastructure.providers.system import (
        HostNetworkClient,
        HostTimeClient,
        RegistryClient,
    )
    from src.infrastructure.radio.radio_files import RadioFileStore, SetupRadios
    from src.infrastructure.radio.radio_firmware import NoRadioFirmware, RadioFirmwareRecords
    from src.infrastructure.radio.radio_services import DockerRadioServices

    # Each radio's protocol and settings: its file on a two-radio gateway, written from
    # the mesh settings; read-only on a gateway configured at setup.
    radio_protocols = app.state.radio_protocols
    # On a gateway configured at setup the Wi-SUN radio's settings are
    # wsbrd.conf's, read through the Wi-SUN card's own reader, so the mesh
    # card and the Wi-SUN card show one network name.
    wisun_files = card.sources.files if card is not None else None
    app.state.radio_files = (
        RadioFileStore(Path(settings.RADIO_DIR), radio_protocols)
        if settings.RADIO_DIR
        else SetupRadios(
            meshes,
            wisun_conf=(lambda: wisun_files.read_config().text) if wisun_files is not None else None,
        )
    )
    # What the host flashed each radio with, where it flashes them.
    app.state.radio_firmware = (
        RadioFirmwareRecords(Path(settings.RADIO_FIRMWARE_DIR))
        if settings.RADIO_DIR and settings.RADIO_FIRMWARE_DIR
        else NoRadioFirmware()
    )
    # Each protocol's radio service container, as its registry entry names it.
    app.state.radio_services = DockerRadioServices(radio_protocols.containers())
    app.state.wisun_network_sources = card.sources if card is not None else None
    app.state.wsbrd_fake_radio = card.fake_radio if card is not None else None
    app.state.wisun_operations = card.operations if card is not None else None
    app.state.network_rename = card.rename if card is not None else None
    app.state.network_switch = card.switch if card is not None else None
    # The updater sidecar's tag list, for GET /system/updates.
    app.state.registry_client = RegistryClient(
        updater_url=settings.UPDATER_URL,
        token=settings.UPDATER_TOKEN or None,
    )

    # Host network + clock readers for the Settings → Networking panel.
    # HostTimeClient is a singleton so its D-Bus connection is made once.
    app.state.host_network_client = HostNetworkClient()
    app.state.host_time_client = HostTimeClient()

    # Auth singletons — no module globals, no lazy first-request creation
    app.state.session_store = SessionStore()
    app.state.auth_manager = users_file_auth(settings.AUTH_USERS_FILE)
    log.info("Auth singletons initialized (users_file=%s)", settings.AUTH_USERS_FILE)

    # Service registry for health endpoint
    app.state.service_registry = services

    # Site context — pure view-model composition (no stateful services). The
    # ``/api/v1/site`` schema is shared but composed per product: the HTTP
    # builder is the first pack's site rollup ``build_view_model``, defaulting to the
    # core generic-asset builder (demo). The route reads it via
    # ``app.state.get_site_view_model``.
    from src.core.site.composition import build_site

    _site_bundle = build_site()
    _core_site_builder = _site_bundle["get_site_view_model"]
    _packs = getattr(app.state, "product_packs", ()) or ()
    app.state.get_site_view_model = next(
        (p.site_rollup.build_view_model for p in _packs if p.site_rollup is not None),
        _core_site_builder,
    )


def _served_view_model_kinds(packs: Sequence[PackRegistration]) -> frozenset[str]:
    """The device kinds the product's composed view-model union carries (generic included)."""
    from src.api.routers.device_view_model_routes import view_model_kinds
    from src.core.devices.rules.node_view_model_types import GenericNodeViewModel

    return view_model_kinds([*(v for pack in packs for v in pack.view_model_variants), GenericNodeViewModel])


def _run_freshness_sweep(view_model_cache: Any, context_service: Any) -> None:
    """Rebuild the VMs of devices whose freshness tier flipped with no new ingest.

    ``quality`` is fixed when a VM is built, so without this a device that
    stops answering keeps reading ``good`` on every GET until it polls again.
    A view model a pack's route builds per request needs no sweep: it judges
    each source's age at that moment.
    """
    if view_model_cache is None or context_service is None:
        return
    ctx = context_service.build_base()
    if ctx is None:
        return
    view_model_cache.recompute_stale_quality(ctx, node_context=_node_context(context_service, ctx))


def _run_context_change(view_model_cache: Any, context_service: Any) -> None:
    """Recompute all view models after a fleet-wide context change.

    The GETs read the cache, so this is what makes a fleet-wide change (a
    pack's site-wide mode, a protection change) show on every device.
    """
    if view_model_cache is None or context_service is None:
        return
    ctx = context_service.build_base()
    if ctx is None:
        return
    view_model_cache.recompute_all(ctx, node_context=_node_context(context_service, ctx))


def _node_context(context_service: Any, base: Any) -> Callable[[Any], Any]:
    """Each device's context for a fleet-wide rebuild: the one base, plus that device.

    A rebuild with no poll behind it must give a device the same context its
    poll does. With the fleet base alone, what the context knows of one device
    (when it was last heard, its pending writes) went missing from the rebuilt
    view model until its next poll, and an offline device has no next poll.
    The base is built once and shared, so its sources are read once per
    rebuild, not once per device.
    """
    return lambda node: context_service.build_for_node(node, base=base)


def _build_command_service(
    command_service: Any,
    command_ring: Any,
    device_event_ring: Any,
    command_status_port: Any,
    bulk_orchestrator: Any,
    rollout_coordinator: Any,
    bulk_commissioning_service: Any,
    mfota_service: Any = None,
    mfota_update_service: Any = None,
    network_rename: Any = None,
    pack_handlers: Iterable[tuple[str, Mapping[str, Any]]] = (),
) -> Any:
    """Assemble CommandService with the core's handlers and each pack's (``PackServices.command_handlers``)."""
    from src.core.devices.use_cases.commands.command_service import CommandService
    from src.core.observability.use_cases.event_kind import CommandKind

    handlers: dict[Any, Any] = {}
    if bulk_orchestrator is not None:
        from src.core.devices.use_cases.commands.handlers.property_job_handler import PropertyJobHandler

        handlers[CommandKind.FLEET_SET_PROPERTIES] = PropertyJobHandler(
            orchestrator=bulk_orchestrator,
            status_port=command_status_port,
        )
    if rollout_coordinator is not None:
        from src.core.devices.use_cases.commands.handlers.rollout_handler import RolloutHandler

        handlers[CommandKind.FIRMWARE_ROLLOUT] = RolloutHandler(
            coordinator=rollout_coordinator,
            status_port=command_status_port,
        )
    if bulk_commissioning_service is not None:
        from src.core.devices.use_cases.commands.handlers.commissioning_handler import CommissioningHandler

        handlers[CommandKind.COMMISSION] = CommissioningHandler(
            bulk_commissioning_service=bulk_commissioning_service,
            status_port=command_status_port,
        )
    if mfota_service is not None:
        from src.core.devices.use_cases.commands.handlers.mfota_handler import MfotaCampaignHandler

        handlers[CommandKind.MULTICAST_FOTA] = MfotaCampaignHandler(
            service=mfota_service,
            status_port=command_status_port,
        )
    if mfota_update_service is not None:
        from src.core.devices.use_cases.commands.handlers.mfota_update_handler import MfotaUpdateHandler

        handlers[CommandKind.MULTICAST_UPDATE] = MfotaUpdateHandler(
            service=mfota_update_service,
            status_port=command_status_port,
        )
    if network_rename is not None:
        from src.core.devices.use_cases.commands.handlers.network_rename_handler import NetworkRenameHandler

        handlers[CommandKind.NETWORK_RENAME] = NetworkRenameHandler(
            service=network_rename,
            status_port=command_status_port,
        )
    handlers = merge_command_handlers(handlers, pack_handlers)
    if not handlers:
        return command_service

    _expected: frozenset[Any] = frozenset(
        {
            CommandKind.FIRMWARE_ROLLOUT,
            CommandKind.COMMISSION,
            CommandKind.MULTICAST_FOTA,
            CommandKind.MULTICAST_UPDATE,
            CommandKind.NETWORK_RENAME,
        }
    )
    registered = frozenset(handlers.keys())
    missing = _expected - registered
    if missing:
        log.warning(
            "CommandService startup self-check: missing handlers for %d kind(s): %s. "
            "Routes invoking these kinds will receive CommandKindUnsupportedError → 503.",
            len(missing),
            ", ".join(sorted(k.value for k in missing)),
        )
    unexpected = registered - _expected
    if unexpected:
        log.info(
            "CommandService has handlers for non-canonical kinds: %s",
            ", ".join(sorted(k.value for k in unexpected)),
        )

    return CommandService(
        handlers=handlers,
        command_ring=command_ring,
        device_event_ring=device_event_ring,
    )


# ─── Main Lifespan ──────────────────────────────────────────────────────────


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncIterator[None]:  # noqa: C901
    """Application lifespan manager."""
    settings = get_settings()
    services = ServiceRegistry(stop_timeout_s=settings.SERVICE_STOP_TIMEOUT_S)
    # Exposed so a caller that drives the lifespan directly (the e2e harness)
    # can tell a clean shutdown from one that abandoned a live service.
    app.state.services = services

    # Refuse to start with auth disabled unless the dev-endpoints flag is also
    # on — this combination is only legitimate for local development.
    if settings.DEV_DISABLE_AUTH and not settings.DEV_ENABLE_DEV_ENDPOINTS:
        raise RuntimeError(
            "DEV_DISABLE_AUTH=true requires DEV_ENABLE_DEV_ENDPOINTS=true; "
            "refusing to start with auth disabled outside dev mode"
        )

    # ── Core infrastructure (fatal on failure) ───────────────────────
    db, SessionLocal = _init_database(  # noqa: N806
        settings, app.state.product_packs, getattr(app.state, "retired_migrations", ())
    )

    # The closes of the packs' long-lived resources (their database sessions),
    # run in the shutdown/failure paths below (alongside ``db``) so each
    # outlives every consumer: the ingest pipeline (mesh-driven, stopped last)
    # and the packs' supervised ticks. A pack appends each close the moment it
    # opens the resource, so the ``except`` path closes it even if startup fails
    # partway through the pack's builder.
    pack_closers: list[Callable[[], None]] = []

    def _close_pack_resources() -> None:
        for close in pack_closers:
            try:
                close()
            except Exception:
                log.exception("Error closing a pack resource")

    try:
        # Audit substrate — must be constructed BEFORE _init_mesh so
        # CommandsManager / PropertySyncManager receive the live emission port.
        from src.core.observability.use_cases.command_ring import CommandRing
        from src.core.observability.use_cases.device_event_ring import (
            DeviceEventRing,
        )
        from src.core.observability.use_cases.sync_event_port_adapter import (
            SyncEventPortAdapter,
        )

        device_event_ring = DeviceEventRing(capacity=1000)
        command_ring = CommandRing(capacity=1000)
        sync_event_port = SyncEventPortAdapter(device_event_ring)

        # Bridge ring transitions into structured `audit.*` / `event.*` /
        # `error.*` log channels so the cloud sees every device event and
        # command lifecycle transition as a typed envelope.
        from src.infrastructure.logging.ring_emitters import (
            CommandLifecycleEmitter,
            DeviceEventEmitter,
        )

        command_ring.add_status_observer(CommandLifecycleEmitter().on_status_change)
        device_event_ring.add_observer(DeviceEventEmitter().on_device_event)

        # Second observer on the same ring: feed-worthy kinds also ship as
        # `telemetry.device_event` envelopes, so the cloud gets a queryable
        # row (the Recent-activity feed) alongside the searchable log line.
        # The emitter's own allowlist keeps per-write sync chatter off the
        # wire; the ring and the log emitter above are untouched.
        from src.core.devices.node_queries import resolve_device_identity
        from src.infrastructure.tasks.telemetry_emitters import (
            DeviceEventTelemetryEmitter,
        )

        # The store is built further down this lifespan, so the lookup reads it
        # off app.state at call time. Nothing an operator does can reach the ring
        # before the app is serving, and by then the store is published; an
        # event that did arrive earlier would ship without a name, not fail.
        device_event_ring.add_observer(
            DeviceEventTelemetryEmitter(
                identity=lambda device_id: resolve_device_identity(getattr(app.state, "store", None), device_id)
            ).on_device_event
        )

        from src.core.devices.use_cases.commands.command_ring_status_port import (
            CommandRingStatusPort,
        )
        from src.core.devices.use_cases.commands.command_service import CommandService

        command_status_port = CommandRingStatusPort(command_ring)
        command_service = CommandService(
            handlers={},  # Empty until _build_command_service assembles the handlers below
            command_ring=command_ring,
            device_event_ring=device_event_ring,
        )

        error_store = _init_error_store(services)

        # Component health — current state, as opposed to the error store's
        # ring of past events. Built here so every reporter downstream can be
        # handed the same instance; the pull rows are registered below, once
        # the Gateway that probes them exists.
        health_registry = HealthRegistry()

        # The advertisement's word (src.composition.advertisement); the store is reused below.
        broadcast_state_repo = composed_broadcast_state(app.state.product_packs, get_session_local())
        broadcast_status = composed_broadcast_status(app.state.product_packs, broadcast_state_repo)

        mesh_service, meshes, commands_manager = await _init_mesh(
            settings,
            services,
            sync_event_port=sync_event_port,
            broadcast_status_provider=broadcast_status,
            border_router_default=app.state.border_router_default,
            radio_protocols=app.state.radio_protocols,
        )

        # Emit REPORTED_CHANGE events into the unified DeviceEventRing on
        # every successful poll, with the decoded wire payload and the
        # event_kind / source attribution.
        from src.core.devices.use_cases.handlers.reported_change_handler import (
            make_reported_change_handler,
        )

        mesh_service.register_update_callback(
            make_reported_change_handler(device_event_ring),
        )
        store = _init_store(db, services)

        # Restore each device's retry episode from the sync table. Pulled on
        # first use rather than pushed here, because PropertySyncManagers are
        # created lazily -- there is no moment at which they all exist.
        if commands_manager is not None:
            from src.core.devices.use_cases.sync_state_seed import make_sync_state_seed

            commands_manager.set_seed_source(make_sync_state_seed(store))
        # Learned sets are known only once a node answers, so their rows are restored then.
        from src.core.devices.use_cases.sync_state_seed import make_learned_write_restorer

        mesh_service.register_update_callback(make_learned_write_restorer(store, mesh_service))

        # Bulk audit event log (in-memory ring buffer) — used by Store observers and
        # bulk job orchestrators to emit audit events without DB writes. The
        # lifespan publishes it on app.state with the other services.
        from src.core.devices.composition import build_bulk_event_log

        bulk_event_log = build_bulk_event_log(store)

        # Each mesh's tuning, from its radio's row.
        if mesh_service.gateway:
            from src.infrastructure.persistence.repositories.mesh_tuning_repository import MeshTuningRepository

            tuning_store = MeshTuningRepository(db)
            for mesh in mesh_service.meshes:
                mesh_service.gateway.update_config(
                    {
                        **tuning_store.get(mesh.id).model_dump(by_alias=False),
                        "fget_max_retries": settings.MESH_FGET_MAX_RETRIES,
                        "fget_cooldown_sec": settings.MESH_FGET_COOLDOWN_SEC,
                    },
                    mesh_id=mesh.id,
                )

        # ── Device aggregate registries ──────────────────────────────
        from src.core.devices.aggregate.device_aggregate import DeviceRegistry
        from src.core.devices.aggregate.kind_registration import with_new_registries
        from src.core.devices.device_domain import NodeIndex
        from src.core.devices.node_domain import NodeRegistry

        node_index = NodeIndex()
        node_registry = NodeRegistry()

        # Plumb the canonical NodeRegistry into MeshGateway so the codec
        # can resolve sparse-delta arrays against the per-node prior state
        # on every poll after the first.
        mesh_service.set_node_registry(node_registry)
        # The rules for when a node is expected to go silent (a reboot, a
        # firmware install) read the gateway's settings on each use.
        from src.core.devices.use_cases.services.expected_down_windows import ExpectedDownWindows

        mesh_service.set_expected_down(ExpectedDownWindows(node_registry, settings=mesh_service.gateway_config))

        # Hydrate NodeIndex from persisted NodeConfig records, then keep
        # it current for devices commissioned after startup.
        for wp_config in store.get_all(NodeConfig):
            if wp_config.device_id:
                node_index.link(wp_config.device_id, wp_config.node_id)
        log.info("NodeIndex hydrated: %d links", node_index.count())

        from src.core.devices.composition import wire_node_index_to_store

        wire_node_index_to_store(store, node_index)

        # Rebuild known devices from their stored feature masks before anything
        # can observe an empty registry. Nothing awaits between the mesh start
        # above and this point, so no registration or poll callback can
        # interleave and see a half-seeded registry -- adding an await in
        # between would break that quietly.
        seeded_configs = _seed_node_registry_from_configs(store, node_registry)

        device_registry = DeviceRegistry(
            node_registry,
            commands_manager,
            node_index,
            registrations=with_new_registries(r for p in app.state.product_packs for r in p.device_registrations),
        )

        # ── Feature services (degraded on failure) ───────────────────
        # Pack-contributed seeds run here, inside the core infrastructure's fatal try: a boot
        # that cannot seed a pack's defaults fails loudly, and a product whose
        # packs seed nothing boots with an empty alarm config cache.
        # Each seed writes through the Store, which is hydrated by now, so a
        # profile already in the database wins.
        for _pack in app.state.product_packs:
            for _seed in _pack.seeds:
                _seed(store)
        # The cache replays what the Store holds (after hydration and the
        # default-profile seed above) and then follows it through observers.
        from src.core.alarms.composition import build_alarm_config_cache

        alarm_config_cache = build_alarm_config_cache(store)
        alarm_registry = _init_alarm_system(store, alarm_config_cache, services)
        # One wsbrd gate for the whole process. Every operation that stops,
        # starts or rewrites wsbrd -- the Wi-SUN mesh's RCP reset, the Wi-SUN
        # card's size change and radio start/restart, a mesh radio change from
        # Settings -- takes the same gate, so no two run at once.
        from src.core.gateway.use_cases.services.wsbrd_gate import WsbrdGate

        app.state.wsbrd_gate = WsbrdGate()
        # The nodes each Thread mesh's commissioner was asked to admit, kept in
        # memory for the console's list; never their joining codes.
        from src.core.gateway.use_cases.services.thread_joiners import ThreadJoiners

        app.state.thread_joiners = ThreadJoiners()
        # Alarm catalog: the per-feature-set alarm-vocabulary seam. Registered here
        # at composition (a single explicit site); the alarm engine reads its own
        # built-in default, so this exposes the composed catalog for pack-aware
        # consumers to come.
        app.state.alarm_catalog = _init_alarm_catalog()
        rcp_health_monitor, fget_payload_monitor = _init_observability_monitors(
            error_store,
            mesh_service,
            services,
            meshes=meshes,
            mesh_is_mocked=settings.DEV_DISABLE_RCP_HEALTH_MONITOR,
        )
        app.state.rcp_health_monitor = rcp_health_monitor
        app.state.fget_payload_monitor = fget_payload_monitor
        # Start the RCP log-tail coroutine only after registration, so the
        # asyncio event loop is already running.
        if rcp_health_monitor is not None:
            await rcp_health_monitor.start()
        view_model_cache = _init_view_model_cache(
            services,
            served_kinds=_served_view_model_kinds(app.state.product_packs),
        )
        poll_tracer = await _init_diagnostics(mesh_service, services)
        device_event_log = _init_device_event_log(mesh_service, services)

        # Every radio the gateway has gets an RCP row, a radio that is off
        # included: a two-radio gateway has both whatever runs on them; a
        # gateway without radio files has the one its mesh runs on.
        from src.mesh.border_router.radios import RADIOS

        running = {mesh.id: mesh.adapter for mesh in meshes}
        radio_ids = list(RADIOS) if settings.RADIO_DIR else list(running)
        gateway_instance = Gateway(
            start_time=now(),
            status_rows=[row for pack in app.state.product_packs for row in pack.status_rows],
            rcp_managers={
                radio: (
                    running[radio].create_rcp_manager(force_container=settings.DEV_RCP_USE_CONTAINER)
                    if radio in running
                    else None
                )
                for radio in radio_ids
            },
        )

        # The pull-only health rows: each radio's RCP, and each status row a
        # pack reports as a component. They sit behind cached status probes
        # with no transition to observe, so the registry reads them when
        # someone asks rather than being told. Registered against the Gateway
        # rather than the underlying clients so the mapping from a service
        # status to a health state stays in the context that owns it.
        for component, row_key in gateway_instance.health_rows:
            health_registry.register_supplier(component, functools.partial(gateway_instance.status_row_health, row_key))
        for radio in gateway_instance.radios:
            radio_health = functools.partial(gateway_instance.rcp_health, radio)
            health_registry.register_supplier(f"mesh.rcp.{radio}", radio_health)
        gateway_probes = create_supervised_task(
            gateway_instance.run_probes(), component="gateway", name="gateway-probes"
        )

        async def stop_gateway_probes() -> None:
            gateway_probes.cancel()
            with suppress(asyncio.CancelledError):
                await gateway_probes

        services.register("gateway-probes", stop_gateway_probes)
        field_summary_window = TimeSeriesWindow(24, HourlyBucket)
        temp_trends_registry = TempTrendsRegistry(window_size=24)

        from src.core.asset_tags.use_cases.asset_tag import AssetTagRegistry
        from src.infrastructure.persistence.repositories.asset_tag_settings_repository import (
            AssetTagSettingsRepository,
        )

        AssetTagSettingsRepository(db).get_or_create_default()
        asset_tag_registry = AssetTagRegistry()

        from src.core.asset_tags.use_cases.services.tag_demo_sightings import TagDemoSightings as _TagDemoSightings

        tag_demo_sightings = _TagDemoSightings() if settings.TAG_DEMO_MODE else None
        if tag_demo_sightings is not None:
            log.info("TAG_DEMO_MODE is on — TagDemoSightings service active")

        from src.core.asset_tags.use_cases.services.tag_identify_orchestrator import (
            TagIdentifyConfig,
            TagIdentifyOrchestrator,
        )

        def _lamp_enabled_provider() -> bool:
            return AssetTagSettingsRepository(db).get_or_create_default().identify_lamp_enabled

        tag_identify_orchestrator = TagIdentifyOrchestrator(
            config=TagIdentifyConfig(
                enabled=settings.TAG_LED_ENABLE,
                rssi_floor_dbm=settings.TAG_LED_RSSI_FLOOR_DBM,
                hysteresis_dbm=settings.TAG_LED_HYSTERESIS_DBM,
                stale_obs_sec=settings.TAG_LED_STALE_OBS_SEC,
                debounce_sec=settings.TAG_LED_DEBOUNCE_SEC,
            ),
            registry=asset_tag_registry,
            store=store,
            mesh_service=mesh_service,
            lamp_enabled_provider=_lamp_enabled_provider,
        )
        if settings.TAG_LED_ENABLE:
            log.info(
                "Tag-driven identify LED orchestrator enabled "
                "(floor=%d dBm, hysteresis=%d dBm, stale=%ds, debounce=%ds)",
                settings.TAG_LED_RSSI_FLOOR_DBM,
                settings.TAG_LED_HYSTERESIS_DBM,
                settings.TAG_LED_STALE_OBS_SEC,
                settings.TAG_LED_DEBOUNCE_SEC,
            )

        # Core: the read models below take the view-model cache switch from it on
        # every product.
        from src.core.gateway.use_cases.services.gateway_settings_service import (
            GatewaySettingsService as _GatewaySettingsService,
        )

        # Each composed pack starts its own lifespan services here
        # (``PackRegistration.lifespan_services``) and hands back what this lifespan
        # wires around them: post-ingest handlers, diagnostic views and named
        # services. Built before the handler chain so its handlers can join it.
        # A pack's builder runs only for a product that composes it.
        pack_context = LifespanContext(
            session_factory=SessionLocal,
            store=store,
            node_registry=node_registry,
            mesh_service=mesh_service,
            settings=settings,
            services=services,
            state=app.state,
            closers=pack_closers,
            command_status_port=command_status_port,
            device_event_ring=device_event_ring,
            commands_manager=commands_manager,
            asset_tag_registry=asset_tag_registry,
        )
        # Services the packs hand the core by name (``provided``): a name no
        # pack provides reads as None, as a service that failed to start does;
        # a name two packs provide stops startup.
        packs_served = ComposedPackServices.of(
            [(pack.id, build(pack_context)) for pack in app.state.product_packs for build in pack.lifespan_services]
        )
        built, provided = packs_served.built, packs_served.provided
        # What each pack forgets when a device is deleted, for the delete routes.
        app.state.device_removed_hooks = packs_served.on_device_removed
        app.state.device_commissioned_hooks = packs_served.on_device_commissioned
        app.state.dashboard_contributions = packs_served.dashboard_contributions
        app.state.commissioning_summary_contributions = packs_served.commissioning_summary_contributions
        bulk_orchestrator = provided.get(CorePort.BULK_ORCHESTRATOR)

        # Ahead of the device-update callback on purpose: that callback is what
        # marks a device's summary dirty when its poll lands, so the service has
        # to exist before it is built. Constructed after, the summaries would be
        # refreshed only by their staleness backstop.
        # The Setup status, for a product whose packs turn it on (else None). The
        # learned-schema service starts below, so it is read when asked.
        app.state.setup_incomplete = setup_incomplete_for(
            app.state.product_packs,
            store=store,
            node_registry=node_registry,
            commands_manager=commands_manager,
            learned_service_of=lambda: getattr(app.state, "learned_schema_service", None),
        )
        device_summary_service, pack_rows, fleet_aggregate_service = init_read_models(
            store=store,
            node_registry=node_registry,
            alarm_registry=alarm_registry,
            commands_manager=commands_manager,
            device_registry=device_registry,
            view_model_cache=view_model_cache,
            cache_enabled=_GatewaySettingsService(db).get_view_model_cache_enabled,
            setup_incomplete=app.state.setup_incomplete,
            pack_aggregates=packs_served.fleet_aggregates,
        )

        if device_summary_service is not None and alarm_registry is not None:
            # An alarm transition changes the device's alarm count and the status
            # derived from it, and the poll trigger above does not cover it.
            # Two reasons, both real:
            #
            #  * Ordering. A poll marks its device dirty *before* the handler
            #    chain runs, and the alarm handler is in that chain. A read
            #    landing between the two rebuilds the row from pre-alarm state
            #    and then counts as clean — so the count would not appear until
            #    something else moved the device.
            #  * Acknowledgement has no poll at all. It is an operator action
            #    over HTTP that changes alarm state directly.
            #
            # The frontend refetches its device lists on exactly these events,
            # so without this the refetch can be served the pre-transition row —
            # the "3 alarms / Normal" disagreement, arriving by way of a stale
            # summary.
            alarm_rows = tuple(rows for rows in (device_summary_service, *pack_rows) if rows is not None)

            def _alarm_changed(node_id: str, device_id: str | None) -> None:
                for rows in alarm_rows:
                    if device_id:
                        rows.mark_dirty(device_id)
                    else:
                        # No MAC on the alarm: fall back to the node lookup.
                        # Alarms are rare relative to polls, and this branch is
                        # rarer still.
                        rows.mark_dirty_by_node(node_id)

            alarm_registry.set_change_listener(_alarm_changed)

        # Before the ingestion chain and the first poll: both read each node's
        # learned feature sets (decode, and the featSets prune beside it).
        app.state.learned_schema_service = _init_learned_schemas(settings, SessionLocal, services)
        if app.state.learned_schema_service is not None and mesh_service.gateway is not None:
            mesh_service.gateway.learned_sets = app.state.learned_schema_service

        # The view-model context: the core's per-device fields plus the packs'
        # view context. The routes' uncached builds read it too.
        app.state.gateway_context_service = compose_gateway_context(built, commands_manager)
        context_service = _init_device_update_callback(
            store,
            db,
            mesh_service,
            alarm_registry,
            device_event_log,
            field_summary_window,
            services,
            app.state.gateway_context_service,
            device_registry=device_registry,
            temp_trends_registry=temp_trends_registry,
            asset_tag_registry=asset_tag_registry,
            tag_identify_orchestrator=tag_identify_orchestrator,
            tag_demo_sightings=tag_demo_sightings,
            view_model_cache=view_model_cache,
            commands_manager=commands_manager,  # drift alarms
            pack_ingestion_handlers=packs_served.ingestion_handlers,
            pack_pre_view_model_handlers=packs_served.pre_view_model_handlers,
            pack_poll_handlers=packs_served.poll_handlers,
            device_event_ring=device_event_ring,
            polled_rows=tuple(rows for rows in (device_summary_service, *pack_rows) if rows is not None),
            learned_schema_service=app.state.learned_schema_service,
            setup_incomplete=app.state.setup_incomplete,
            app_hold_effects={
                name: effect for pack in app.state.product_packs for name, effect in pack.app_hold_effects.items()
            },
        )

        def context_change_notifier() -> None:
            _run_context_change(view_model_cache, context_service)

        async def _freshness_sweep() -> None:
            # Re-derive `quality` on a timer so a SILENT device (no poll -> no
            # ingest) still transitions good->stale->bad. Only devices whose tier
            # flipped are rebuilt.
            while True:
                await sleep(FRESHNESS_SWEEP_SEC)
                try:
                    _run_freshness_sweep(view_model_cache, context_service)
                except Exception:
                    log.exception("freshness sweep cycle failed -- continuing")

        freshness_sweep_task = create_supervised_task(
            _freshness_sweep(),
            component="devices",
            name="freshness-sweep",
        )

        async def stop_freshness_sweep() -> None:
            freshness_sweep_task.cancel()
            with suppress(asyncio.CancelledError):
                await freshness_sweep_task

        services.register("freshness-sweep", stop_freshness_sweep)
        log.info("Freshness sweep initialized (quality re-derivation every %ss)", FRESHNESS_SWEEP_SEC)

        site_location_listeners = SiteLocationListeners()
        app.state.site_location_listeners = site_location_listeners

        # Each pack's late start runs now that the view-model context exists (a
        # service that rebuilds that context on a change starts here). Its
        # services join the named ones.
        late_context = LateLifespanContext(
            db=db,
            session_factory=SessionLocal,
            settings=settings,
            services=services,
            state=app.state,
            store=store,
            node_registry=node_registry,
            mesh_service=mesh_service,
            device_registry=device_registry,
            broadcast_state_repo=broadcast_state_repo,
            boot_time=gateway_instance.start_time,
            error_reporter=ErrorStoreReporter(error_store),
            health_reporter=health_registry,
            on_context_change=context_change_notifier,
            site_location_listeners=site_location_listeners,
            # Raises and clears alarms about the whole site; absent when the
            # alarm registry failed to build.
            site_alarms=SiteAlarms(alarm_registry) if alarm_registry is not None else None,
        )
        await packs_served.start_late(late_context)
        hand_over_advertise_gate(built, mesh_service)

        # Now that the packs' late start has bound what their view context
        # reads, the context service can build a real context -- so the devices
        # seeded from the stored configs at startup can get view models and
        # actually reach the screen.
        from src.core.devices.use_cases.sync_state_seed import (
            make_sync_state_seed as _make_sync_state_seed,
        )

        _prime_view_model_cache(
            view_model_cache,
            context_service,
            node_registry,
            seeded_configs,
            sync_state_seed=_make_sync_state_seed(store),
        )

        # ── Audit sink for service-layer writes (short-lived sessions) ──
        # Built here rather than alongside the other repositories below because
        # bulk commissioning needs it at construction time: the audit row is
        # what makes a fleet commissioning attributable to a person.
        audit_log_repo = AuditLogRepository(session_factory=SessionLocal)
        from src.infrastructure.logging.ring_emitters import AuditLogEmitter

        audit_log_repo.add_observer(AuditLogEmitter().on_audit_written)

        (
            firmware_provider,
            rollout_coordinator,
            firmware_event_log,
            rollout_history_ring,
            bulk_commissioning_service,
        ) = await _init_firmware(
            db,
            store,
            mesh_service,
            settings,
            services,
            error_store=error_store,
            node_registry=node_registry,
            audit_log_repo=audit_log_repo,
            packs=app.state.product_packs,
            on_commissioned=app.state.device_commissioned_hooks,
        )
        receiver_roles = {
            role: first for pack in app.state.product_packs for role, first in pack.multicast_fota_roles.items()
        }
        mfota_service = _init_mfota(
            store=store,
            mesh_service=mesh_service,
            node_registry=node_registry,
            firmware_provider=firmware_provider,
            rollout_coordinator=rollout_coordinator,
            session_factory=SessionLocal,
            services=services,
            receiver_roles=receiver_roles,
            meshes=meshes,
        )
        mfota_update_service = _init_mfota_update(
            mfota_service=mfota_service,
            store=store,
            mesh_service=mesh_service,
            node_registry=node_registry,
            rollout_coordinator=rollout_coordinator,
            session_factory=SessionLocal,
            services=services,
            receiver_roles=receiver_roles,
        )

        # ── Build CommandService with all registered handlers ────────
        # The Wi-SUN card comes first: a rename runs as a NETWORK_RENAME command.
        from src.infrastructure.providers.gateway.wisun_card import build_wisun_card

        wisun_card = build_wisun_card(
            settings=settings,
            meshes=meshes,
            gate=app.state.wsbrd_gate,
            mesh_service=mesh_service,
            store=store,
            node_registry=node_registry,
            error_store=error_store,
        )
        command_service = _build_command_service(
            command_service=command_service,
            command_ring=command_ring,
            device_event_ring=device_event_ring,
            command_status_port=command_status_port,
            bulk_orchestrator=bulk_orchestrator,
            rollout_coordinator=rollout_coordinator,
            bulk_commissioning_service=bulk_commissioning_service,
            mfota_service=mfota_service,
            mfota_update_service=mfota_update_service,
            network_rename=wisun_card.rename if wisun_card is not None else None,
            pack_handlers=packs_served.command_handlers,
        )
        if wisun_card is not None:
            await wisun_card.start(services.register)
        hand_over_command_service(built, command_service)
        # View-model-cache diagnostic views — built independently of the diag
        # socket so the HTTP `vm-cache` route survives a degraded diagnostics
        # start (``_init_diagnostics`` returns ``None, None`` on failure).
        vm_cache_diag_views: Any = None
        if view_model_cache is not None:
            from src.core.devices.use_cases.queries.vm_cache_diag_views import (
                VmCacheDiagViews,
            )

            # The SAME context the recompute path builds with, so a diag
            # rebuild diffs only what really changed.
            vm_cache_diag_views = VmCacheDiagViews(view_model_cache, node_registry, app.state.gateway_context_service)

        # Per-context diagnostic views. Each is built unconditionally, outside
        # any diagnostics guard, because the HTTP diag lanes read them off
        # app.state and must not lose a command just because diagnostics
        # initialization failed (`_init_diagnostics` returns ``None``).
        alarms_diag_views: Any = None
        if alarm_registry is not None:
            from src.core.alarms.use_cases.queries.alarms_diag_views import AlarmsDiagViews

            # ``store`` and ``node_registry`` are only read by the ``counts``
            # view, which scopes its walk to commissioned, in-service
            # nodes. The other four views need neither.
            alarms_diag_views = AlarmsDiagViews(
                alarm_registry,
                alarm_config_cache,
                store=store,
                node_registry=node_registry,
            )

        # Diagnostic views the composed packs' lifespan services returned, published
        # on app.state by name for each pack's own diagnostic routes. A product
        # whose packs contribute none serves those routes as unavailable.
        pack_diag_views = packs_served.diag_views

        # ── Optional services (best-effort) ──────────────────────────
        mocknet_manager = await _init_dev_services(settings, services)
        _init_monitoring(settings, services)
        _init_pack_state(app, services)
        # Built here rather than with the other repositories below, because the
        # ten-minute mesh flush is wired inside start_telemetry_emitters and a
        # repo that arrives afterwards would leave the first window unwritten.
        mesh_rollup_repo = MeshRollupRepository(session_factory=SessionLocal)
        app.state.alarm_resender = start_telemetry_emitters(
            settings,
            services,
            sync_event_port=sync_event_port,
            mesh_service=mesh_service,
            pack_emitters=packs_served.telemetry_emitters,
            node_registry=node_registry,
            store=store,
            alarm_registry=alarm_registry,
            mesh_rollup_repo=mesh_rollup_repo,
        )

        # ── Repositories for service-layer writes (short-lived sessions) ──
        # (audit_log_repo is built earlier, before firmware init — see above.)
        calibration_repo = provided.get(CorePort.CALIBRATION_REPO)
        device_note_repo = DeviceNoteRepository(session_factory=SessionLocal)
        app.state.node_log_service, app.state.node_log_reader = _init_node_log(
            settings, mesh_service, SessionLocal, services
        )

        # ── Publish the services on app.state ────────────────────────
        # The packs' names first, so none can replace one of the core's below.
        for name, service in {**pack_diag_views, **provided}.items():
            setattr(app.state, name, service)
        app.state.gateway_instance = gateway_instance
        app.state.gateway_service = mesh_service
        app.state.mesh_service = mesh_service
        # The Wi-SUN mesh's network_refresh extension, under its own name for the routes.
        app.state.border_router_control = next(
            (m.adapter.network_refresh for m in meshes if m.adapter.network_refresh is not None), None
        )
        # The meshes this gateway runs (``border_router.radios.Mesh``), each a
        # radio and its BorderRouterAdapter.
        app.state.meshes = meshes
        _init_host_state(app, settings, services, meshes=meshes, card=wisun_card)
        app.state.field_summary_window = field_summary_window
        app.state.temp_trends_registry = temp_trends_registry
        app.state.asset_tag_registry = asset_tag_registry
        app.state.tag_identify_orchestrator = tag_identify_orchestrator
        app.state.tag_demo_sightings = tag_demo_sightings
        app.state.firmware_provider = firmware_provider
        app.state.rollout_coordinator = rollout_coordinator
        app.state.mfota_service = mfota_service
        app.state.mfota_update_service = mfota_update_service
        app.state.firmware_event_log = firmware_event_log
        app.state.rollout_history_ring = rollout_history_ring
        app.state.device_event_log = device_event_log
        app.state.bulk_event_log = bulk_event_log
        app.state.bulk_orchestrator = bulk_orchestrator
        app.state.bulk_commissioning_service = bulk_commissioning_service
        app.state.mocknet_manager = mocknet_manager
        # The HTTP diag routes read the poll tracer here.
        app.state.poll_tracer = poll_tracer
        app.state.vm_cache_diag_views = vm_cache_diag_views
        app.state.alarms_diag_views = alarms_diag_views
        app.state.error_store = error_store
        app.state.health_registry = health_registry
        app.state.device_event_ring = device_event_ring
        app.state.sync_event_port = sync_event_port
        app.state.command_ring = command_ring
        app.state.command_service = command_service
        app.state.command_status_port = command_status_port
        app.state.store = store
        app.state.node_registry = node_registry
        app.state.node_index = node_index
        app.state.device_registry = device_registry
        app.state.commands_manager = commands_manager
        app.state.alarm_config_cache = alarm_config_cache
        app.state.alarm_registry = alarm_registry
        app.state.view_model_cache = view_model_cache
        # None when the read models failed to build: the routes keep an inline build path.
        app.state.device_summary_service = device_summary_service
        app.state.fleet_aggregate_service = fleet_aggregate_service
        app.state.traffic_logger = mesh_service.traffic_logger
        app.state.performance_monitor = mesh_service.performance_monitor
        app.state.audit_log_repo = audit_log_repo
        app.state.calibration_repo = calibration_repo
        app.state.device_note_repo = device_note_repo
        app.state.mesh_rollup_repo = mesh_rollup_repo
        app.state.session_factory = SessionLocal
        app.state.context_change_notifier = context_change_notifier
        # The owner's outbound connector: heartbeat and alarm events to the receiver they set.
        app.state.connector = start_connector(app, settings, services)
        if calibration_repo is None:
            log.info("No pack provides a calibration repository: commissioning records no calibration readings")

        # Asyncio loop exception handler
        loop = asyncio.get_running_loop()
        loop.set_exception_handler(_loop_exception_handler)

        _log_startup_summary(services, settings)

        yield

        # ── Shutdown ─────────────────────────────────────────────────
        log.info("Shutting down application...")
        await services.shutdown_all()
        # Close the packs' sessions AFTER every service has stopped (their
        # ticks and the mesh-driven ingest path are both quiesced by now), then
        # the request-shared session.
        _close_pack_resources()
        db.close()
        log.info("Application shutdown complete")

    except Exception:
        log.exception("Fatal error during application startup")
        _close_pack_resources()
        db.close()
        raise


# ─── FastAPI app construction ───────────────────────────────────────────────


# ─── Router composition (the product seam) ──────────────────────────────────
#
# The core baseline (``core_api_routers()``) is looped directly onto the app in
# ``create_app`` below; a pack's routers ride ``PackRegistration.routers``, so a
# product mounts only the packs its composition root passes, and a route no
# composed pack serves answers 404 by construction. The core router objects live
# under ``src.api.routers``; the manifest owns only the grouping.


def web_build_dir(configured: str) -> Path:
    """The built web app to serve: ``configured``, else web-build/ beside src/."""
    if configured:
        return Path(configured).resolve()
    return (Path(__file__).parent / ".." / "web-build").resolve()


def create_app(  # noqa: C901
    packs: Sequence[PackRegistration],
    *,
    border_router_default: BorderRouterKind = "wsbrd",
    retired_migrations: Sequence[Path | str] = (),
) -> FastAPI:
    """Create and configure a product's FastAPI application.

    ``packs`` is the product's list of pack contributions layered on the core
    baseline. This module composes no product of its own: each product's
    composition root passes its packs (``src.composition.demo`` passes the demo
    pack), and callers that want a product's app import ``create_app`` from that
    root; an empty list builds the core baseline alone.

    ``border_router_default`` is the product's border router when the gateway's
    ``BORDER_ROUTER`` setting is unset. The default is wsbrd, the Wi-SUN border
    router.

    ``retired_migrations`` is the migration folder of each pack the product once
    composed and does not compose now. A gateway that ran that pack has its branch
    in the database; the folder keeps those revisions known, so it still boots, and
    the branch is not upgraded.
    """
    settings = get_settings()

    resolved_packs: list[PackRegistration] = list(packs)
    # Two packs claiming one thing stop startup, naming every clash, rather than
    # one silently winning.
    check_composition(resolved_packs)
    # Every data-model fragment the packs declare must be in the model: a
    # missing one stops startup here rather than dropping the pack's sets.
    check_data_model(fragment for pack in resolved_packs for fragment in pack.data_model_fragments)
    # The packs' view-model builders, device kinds, alarm catalogs, vocabulary values, write policies and tag types.
    vocabularies = install_pack_registries(resolved_packs)

    app = FastAPI(
        title="IoT Gateway API",
        version="1.0.0",
        lifespan=lifespan,
        redirect_slashes=False,
        # Deny by default: an app-wide dependency, so it rides every route
        # included below and answers 403 for any guarded /api route that
        # declares no role.
        dependencies=[Depends(refuse_undeclared)],
    )

    # Make the product's pack contributions reachable to the lifespan and to the
    # synchronous wiring below (routers and state travel together on the
    # registration object). The router loop below, the lifespan and the
    # exception-handler registration read it.
    app.state.product_packs = resolved_packs
    # Read by the lifespan when it builds the border-router adapter.
    app.state.border_router_default = border_router_default
    app.state.retired_migrations = tuple(retired_migrations)
    # What each radio can run: the core's protocols, then each pack's. Read by
    # the lifespan when it builds the meshes, and by the mesh settings routes.
    from src.infrastructure.radio.radio_files import core_radio_protocols
    from src.mesh.border_router.radios import RadioProtocols

    app.state.radio_protocols = RadioProtocols(
        (
            *core_radio_protocols(openthread_container=settings.OPENTHREAD_CONTAINER),
            *(protocol for pack in resolved_packs for protocol in pack.radio_protocols),
        )
    )

    # Register exception handlers (RFC 9457 Problem Details)
    app.add_exception_handler(ApiError, api_error_handler)
    app.add_exception_handler(HTTPException, http_exception_handler)
    app.add_exception_handler(RequestValidationError, validation_error_handler)
    app.add_exception_handler(Exception, unhandled_error_handler)
    # Per-type handlers for plain-Exception domain types:
    register_domain_exception_handlers(app)
    # Each open vocabulary lists the values the product's packs add, sorted.
    vocabulary_order.install(app, vocabularies)
    # Each schema lists its required properties sorted, wherever a pack declares them.
    required_order.install(app)

    # Middleware (order matters: first added = outermost = runs first on request)
    # RequestIdMiddleware must be first to set request ID for all handlers
    app.add_middleware(RequestIdMiddleware)

    # CORS middleware
    fe_port = os.environ.get("VITE_GATEWAY_PORT", "5180")
    default_origins = [
        f"http://localhost:{fe_port}",
        f"http://127.0.0.1:{fe_port}",
    ]
    extra_origins = settings.get_cors_origins_list()
    all_origins = default_origins + [o for o in extra_origins if o not in default_origins]
    app.add_middleware(
        CORSMiddleware,
        allow_origins=all_origins,
        allow_credentials=True,
        allow_methods=["*"],
        allow_headers=["*"],
    )

    # Auth and cache control middleware
    app.add_middleware(AuthMiddleware)
    app.add_middleware(CacheControlMiddleware)

    # Every router the product mounts, in order (``composed_api_routers``):
    # the health checks, the core baseline, the diagnostic lanes, the core
    # groups the packs compose, then each pack's routers in product order.
    for mount in composed_api_routers(resolved_packs):
        app.include_router(mount.router, **mount.include_kwargs())

    # Register dev router conditionally (stress testing endpoints)
    if settings.DEV_ENABLE_DEV_ENDPOINTS:
        from src.api.routers.dev_routes import build_dev_router

        app.include_router(build_dev_router(resolved_packs))
        log.info("Dev endpoints enabled at /api/v1/dev/*")
        # A pack's dev endpoints (``PackRegistration.dev_routers``) are
        # product-gated: only a product that composed the pack mounts them, so
        # the demo's dev surface carries only its own.
        for pack in resolved_packs:
            for router in pack.dev_routers:
                app.include_router(router)

    # /mcp to the agent host, where no reverse proxy does it (src/api/routers/agent_host_forward.py)
    if settings.DEV_AGENT_HOST_URL:
        from src.api.routers.agent_host_forward import build_agent_host_router

        app.include_router(build_agent_host_router(settings.DEV_AGENT_HOST_URL))
        log.info("/mcp goes to the agent host at %s", settings.DEV_AGENT_HOST_URL)

    # Strip trailing slashes from API routes (best practice: no trailing slashes)
    # This runs after all routers are registered to normalize paths like
    # /api/v1/nodes/ -> /api/v1/nodes
    for route in app.routes:
        if isinstance(route, APIRoute) and route.path.endswith("/") and route.path != "/":
            route.path = route.path.rstrip("/")
            route.path_regex, route.path_format, route.param_convertors = compile_path(route.path)
    # With every path final: a second route at a method and path already mounted
    # could never answer.
    check_routes(app.routes)
    # Every route's role into its OpenAPI operation as x-min-role, and startup
    # stops here when a route declares two different roles. After every router
    # and the slash strip, before the SPA catch-all (which is not /api).
    stamp_route_roles(app)
    # The packs' wording of the core's schemas, on the document every route above built.
    apply_schema_descriptions(app)
    undeclared = undeclared_api_routes(app)
    if undeclared:
        log.warning(
            "%d /api route(s) declare no role and answer 403 to everyone: %s",
            len(undeclared),
            ", ".join(undeclared),
        )

    # Serve frontend SPA from web-build directory
    web_build_path = web_build_dir(settings.API_WEB_BUILD_DIR)

    if web_build_path.is_dir():
        templates = Jinja2Templates(directory=web_build_path)

        def get_template_context(request: Request) -> dict[str, Any]:
            # Origin-guarded: a forged X-Cloud-User from an
            # untrusted peer must not flip the SPA into framed chrome.
            cloud_user, gateway_id = _extract_cloud_context(request)
            return {
                "request": request,
                "version": settings.SW_VERSION,
                "cloud_mode": "true" if cloud_user else "false",
                "cloud_gateway_id": gateway_id,
                "cloud_user": cloud_user,
            }

        # include_in_schema=False — this is a static-file/SPA catch-all, not an
        # API endpoint. Excluding it keeps /openapi.json deterministic regardless
        # of whether a web-build/ directory happens to be present (the route is
        # only registered when it is), and keeps the catch-all out of the
        # frontend's generated API client.
        #
        # All methods, not GET-only: a GET-only catch-all turns every non-GET
        # request to an unmounted API path into a 405 ("path exists, method
        # doesn't" — untrue): a route of a pack the product does not compose must
        # answer JSON 404, indistinguishable from never-existing. Unmounted
        # api/* paths now answer the same JSON 404 under every method; non-GET
        # requests to SPA paths stay 405 (the SPA is a GET-only surface).
        @app.api_route(
            "/{full_path:path}",
            methods=["GET", "POST", "PUT", "PATCH", "DELETE"],
            include_in_schema=False,
        )
        async def serve_spa(request: Request, full_path: str) -> Any:
            """Serve static files or templated index.html for SPA routing."""
            from fastapi.responses import JSONResponse

            # Don't serve SPA for unmatched API routes - return proper 404
            if full_path.startswith("api/") or full_path == "api":
                return JSONResponse(
                    status_code=404,
                    content={"detail": f"API endpoint not found: /{full_path}"},
                )

            # HEAD rides the GET handler (Starlette auto-registers it).
            if request.method not in ("GET", "HEAD"):
                return JSONResponse(
                    status_code=405,
                    content={"detail": "Method Not Allowed"},
                )

            # Serve static file if it exists
            if full_path and full_path != "index.html":
                file_path = web_build_path / full_path
                # Defense-in-depth: reject path traversal attempts
                try:
                    file_path.resolve().relative_to(web_build_path.resolve())
                except ValueError:
                    return JSONResponse(
                        status_code=404,
                        content={"detail": "Not found"},
                    )
                if file_path.is_file():
                    return FileResponse(file_path)

            # Serve templated index.html for SPA routes
            response = templates.TemplateResponse("index.html", get_template_context(request))
            response.headers["Cache-Control"] = "no-cache, no-store, must-revalidate"
            response.headers["Pragma"] = "no-cache"
            response.headers["Expires"] = "0"
            return response
    else:
        log.warning("web-build directory not found at %s", web_build_path)

    return app
