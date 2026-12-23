# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""src/mesh — the gateway's mesh adapter, Wi-SUN and Thread over CoAP (curated public API).

The complete gateway↔mesh-network interface lives in this folder. A firmware
engineer can read this slice end-to-end without leaving src/mesh/.

This ``__init__.py`` is the curated public surface. Modules referenced
directly (e.g., ``src.mesh.gateway``, ``src.mesh.codec``) are reserved for
intra-slice imports, simulation peers, and tests.

Under the hexagonal architecture this slice is core's public schema
vocabulary. See src/mesh/README.md (firmware engineer's entry point).

NOTE on what is NOT re-exported here
─────────────────────────────────────
``MeshService`` and ``MeshGateway`` (the live transport classes) and the
``log_coap_rpc`` / ``track_poll_performance`` decorators are intentionally
NOT re-exported from this module. They transitively import ``cbor2`` at
module-load time, and several domain modules do ``from src.mesh import X``
for the cbor2-clean schema vocabulary (``FEATURES``, ``PropAccess``, etc.).
Re-exporting cbor2-tainted symbols here would pull cbor2 into ``sys.modules``
the first time any domain module touches the slice, violating the
``domain_purity`` importlinter contract.

Callers that need the transport classes import them directly:
    from src.mesh.service import MeshService
    from src.mesh.gateway import MeshGateway
    from src.mesh.observability_decorators import log_coap_rpc, track_poll_performance

NOTE on pack decode helpers
───────────────────────────
Decode adapters in ``feature_data`` that serve one pack's feature sets are NOT
curated here. They are that pack's vocabulary, not the platform's generic
schema vocabulary, so the slice's public API does not bless them (mirrors the
``mesh_slice_isolation`` contract). Callers that need them reach the
``src.mesh.feature_data`` module path directly.
"""

import importlib
from typing import TYPE_CHECKING, Any

# ─── Schema vocabulary (core's public schema vocabulary) ─────────────
from src.mesh.codec import coerce_domain_properties
from src.mesh.feature_data import (
    FEATURES,
    ConnectionStatus,
    create_feature_data,
    is_known_feature,
)
from src.mesh.feature_encoder import (
    _NO_INIT,
    PropAccess,
    PropType,
)
from src.mesh.features_desc import FEATURE_KEY_NODE, NODE_SET, get_registry

# ─── Observability (cbor2-clean concrete loggers) ──────────
from src.mesh.performance_monitor import PerformanceMonitor
from src.mesh.time_jump_detector import TimeJumpDetector, TimeJumpEvent
from src.mesh.traffic_logger import CoAPTrafficLogger

# ─── Ports the slice satisfies / consumes ────────────────────────────
# Re-exported here for ergonomics; canonical definitions live in core. They
# are resolved on first use (``__getattr__`` below), never at import: core's
# own modules import src.mesh submodules, which runs this file, so an eager
# import here would re-enter a core module that is still loading.
#
# SyncStatus's canonical definition is the PropertySyncManager's working enum
# in core (commands_domain); the mesh keeps no mirror of it, which would drift.
# Re-exported so the mesh schema vocabulary that core may import from src.mesh
# keeps the name.
if TYPE_CHECKING:
    from src.core.devices.ports import MeshServicePort, TransportNodeView
    from src.core.devices.use_cases.commands.commands_domain import SyncStatus

_FROM_CORE = {
    "MeshServicePort": "src.core.devices.ports",
    "TransportNodeView": "src.core.devices.ports",
    "SyncStatus": "src.core.devices.use_cases.commands.commands_domain",
}


def __getattr__(name: str) -> Any:
    module = _FROM_CORE.get(name)
    if module is None:
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
    value = getattr(importlib.import_module(module), name)
    globals()[name] = value
    return value


__all__ = [
    "FEATURES",
    "FEATURE_KEY_NODE",
    "NODE_SET",
    "_NO_INIT",
    "CoAPTrafficLogger",
    "ConnectionStatus",
    "MeshServicePort",
    "PerformanceMonitor",
    "PropAccess",
    "PropType",
    "SyncStatus",
    "TimeJumpDetector",
    "TimeJumpEvent",
    "TransportNodeView",
    "coerce_domain_properties",
    "create_feature_data",
    "get_registry",
    "is_known_feature",
]
