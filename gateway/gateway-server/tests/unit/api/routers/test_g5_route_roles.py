# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Every route in the gateway settings, status, mesh, Wi-SUN, site, system,
admin and observability routers declares one minimum role, and the role the
role table gives it: reads are viewer, a write that changes the gateway is
operator, and only what is still the owner's is owner.
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Any

import pytest
from fastapi import APIRouter, FastAPI
from fastapi.routing import APIRoute
from fastapi.testclient import TestClient

from src.api.authz.require import declared_min_role
from src.api.dependencies import get_current_user, get_gateway_settings_service
from src.api.routers import (
    admin_routes,
    gateway_mesh_routes,
    gateway_settings_routes,
    gateway_status_routes,
    gateway_wisun_routes,
    observability_routes,
    site_routes,
    system_routes,
)
from src.core.auth.roles import Role
from src.core.gateway.use_cases.schemas.gateway_schemas import (
    CoreGatewayDisplayUnitsUpdateRequest,
    CoreGatewayDisplayUnitsUpdateResponse,
    CoreGatewaySettingsResponse,
    CoreGatewayStatus,
)
from src.core.site.schemas.site_view_model import CoreSiteViewModel
from src.infrastructure.errors.handler_registrations import register_domain_exception_handlers

if TYPE_CHECKING:
    from fastapi.dependencies.models import Dependant

pytestmark = pytest.mark.unit

V, OP, OW = Role.VIEWER, Role.OPERATOR, Role.OWNER

# The routers, keyed by name, each as the app would mount it. The factory-built
# routers (gateway GET /status, GET /settings, PUT /display-units, GET
# /api/v1/site) are built here from the core's models, as the composition root
# builds them when no pack gives its own.
ROUTERS: dict[str, APIRouter] = {
    "gateway_mesh_routes": gateway_mesh_routes.router,
    "gateway_settings_routes": gateway_settings_routes.router,
    "gateway_settings_routes.display_units_router": gateway_settings_routes.build_display_units_router(
        CoreGatewayDisplayUnitsUpdateRequest, CoreGatewayDisplayUnitsUpdateResponse
    ),
    "gateway_status_routes.status_router": gateway_status_routes.build_gateway_status_router(CoreGatewayStatus),
    "gateway_status_routes.settings_router": gateway_status_routes.build_gateway_settings_router(
        CoreGatewaySettingsResponse
    ),
    "gateway_wisun_routes": gateway_wisun_routes.router,
    "site_routes": site_routes.build_site_router(CoreSiteViewModel),
    "system_routes": system_routes.router,
    "admin_routes": admin_routes.router,
    "observability_routes": observability_routes.router,
}

# Every route, by ``METHOD path`` as the router declares it (gateway routers are
# mounted under /api/v1/gateway by the app), and the role it must declare.
EXPECTED: dict[str, dict[str, Role]] = {
    "gateway_mesh_routes": {
        "GET /poll-schedule": V,
        "POST /meshes/{radio}/rcp/reset": OP,
        "GET /border-router": V,
        "GET /meshes/{radio}/join-string": OP,
        "POST /meshes/{radio}/joiners": OP,
        "GET /meshes/{radio}/joiners": V,
        "DELETE /meshes/{radio}/joiners/{eui64}": OP,
        "POST /pan-version/increment": OP,
        "POST /rpl-dodag-version/increment": OP,
        "POST /reset-all-mesh-stats": OP,
        "GET /coap-resets": V,
        "GET /meshes": V,
        "PUT /meshes/{radio}": OP,
        "PUT /meshes/{radio}/tuning": OP,
    },
    "gateway_settings_routes": {
        "PUT /settings": OP,
        "PUT /site-name": OP,
        "PUT /site-notes": OP,
        "PUT /location": OP,
        "PUT /timezone": OP,
        "PATCH /settings/cache": OP,
    },
    "gateway_settings_routes.display_units_router": {"PUT /display-units": OP},
    "gateway_status_routes.status_router": {"GET /status": V},
    "gateway_status_routes.settings_router": {"GET /settings": V},
    "gateway_wisun_routes": {
        "GET /meshes/{radio}/network": V,
        "PUT /meshes/{radio}/network/size": OP,
        "POST /meshes/{radio}/network/start": OP,
        "POST /meshes/{radio}/network/restart": OP,
        "GET /meshes/{radio}/network/rename": V,
        "GET /meshes/{radio}/network/rename/devices": V,
        "POST /meshes/{radio}/network/rename": OP,
        "POST /meshes/{radio}/network/rename/switch": OP,
        "POST /meshes/{radio}/network/rename/cancel": OP,
        "POST /meshes/{radio}/network/start-with-saved-name": OP,
        "POST /meshes/{radio}/network/start-with-stored-name": OP,
    },
    "site_routes": {"GET /api/v1/site": V},
    "system_routes": {
        "GET /api/v1/system/version": V,
        "GET /api/v1/system/network": V,
        "GET /api/v1/system/updates": V,
    },
    "admin_routes": {"GET /api/v1/admin/test": OW},
    "observability_routes": {
        "GET /api/v1/observability/traffic": V,
        "GET /api/v1/observability/stats": V,
        "GET /api/v1/observability/mesh-trends": V,
    },
}

# The gateway settings, mesh and Wi-SUN routes are all operator, so the guard is
# on what is still owner here: the admin probe. Any other owner route in these
# routers is a mistake.
OWNER_ROUTES = {
    ("admin_routes", "GET /api/v1/admin/test"),
}
assert {(r, op) for r, roles in EXPECTED.items() for op, role in roles.items() if role is OW} == OWNER_ROUTES


def _declared_roles(dependant: Dependant) -> set[Role]:
    """Every role declared anywhere in *dependant*'s dependency tree."""
    found: set[Role] = set()
    role = declared_min_role(dependant.call)
    if role is not None:
        found.add(role)
    for sub in dependant.dependencies:
        found |= _declared_roles(sub)
    return found


def _route_roles(router: APIRouter) -> dict[str, set[Role]]:
    roles: dict[str, set[Role]] = {}
    for route in router.routes:
        assert isinstance(route, APIRoute)
        for method in route.methods:
            roles[f"{method} {route.path}"] = _declared_roles(route.dependant)
    return roles


@pytest.mark.parametrize("name", sorted(ROUTERS))
def test_every_route_declares_exactly_one_role(name: str) -> None:
    roles = _route_roles(ROUTERS[name])
    assert roles, f"{name} has no routes"
    undeclared = sorted(key for key, found in roles.items() if not found)
    conflicting = sorted(key for key, found in roles.items() if len(found) > 1)
    assert undeclared == [], f"{name}: routes with no role"
    assert conflicting == [], f"{name}: routes with two roles"


@pytest.mark.parametrize("name", sorted(ROUTERS))
def test_each_route_declares_the_role_the_table_gives(name: str) -> None:
    roles = {key: next(iter(found)) for key, found in _route_roles(ROUTERS[name]).items() if len(found) == 1}
    assert roles == EXPECTED[name]


def test_no_route_still_uses_require_admin() -> None:
    from src.api.dependencies import auth_deps

    require_admin = getattr(auth_deps, "require_admin", None)
    if require_admin is None:
        return  # nothing left to still use

    def calls(dependant: Dependant) -> list[Any]:
        return [dependant.call, *(c for sub in dependant.dependencies for c in calls(sub))]

    for name, router in ROUTERS.items():
        for route in router.routes:
            assert isinstance(route, APIRoute)
            assert require_admin not in calls(route.dependant), f"{name}: {route.path}"


# ── The declared role is enforced ───────────────────────────────────────────


class _Settings:
    def set_view_model_cache_enabled(self, *, enabled: bool) -> None:
        self.enabled = enabled


def _settings_client(user: dict[str, Any]) -> TestClient:
    app = FastAPI()
    register_domain_exception_handlers(app)
    gateway = APIRouter(prefix="/api/v1/gateway")
    gateway.include_router(gateway_settings_routes.router)
    app.include_router(gateway)
    app.dependency_overrides[get_current_user] = lambda: user
    app.dependency_overrides[get_gateway_settings_service] = _Settings
    return TestClient(app, raise_server_exceptions=False)


@pytest.mark.parametrize(
    ("user", "status"),
    [
        ({"username": "o", "role": "owner"}, 200),
        ({"username": "legacy-admin", "is_admin": True}, 200),
        ({"username": "op", "role": "operator"}, 200),
        ({"username": "legacy-user", "is_admin": False}, 200),
        ({"username": "v", "role": "viewer"}, 403),
    ],
)
def test_the_cache_toggle_once_open_to_any_user_now_needs_an_operator(user: dict[str, Any], status: int) -> None:
    response = _settings_client(user).patch("/api/v1/gateway/settings/cache", json={"viewModelCacheEnabled": False})
    assert response.status_code == status
