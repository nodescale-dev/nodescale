# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""/api/v1/gateway/meshes/{radio}/joiners: a Thread mesh's commissioner admits a new node by its joining code.

The joining code is a secret. These drive the routes through the real
OpenThread commissioner and control client, against a fake daemon, and check
that the code reaches the daemon's command line and nothing else: no response,
log line, audit record or error record, on the paths that succeed and the ones
that fail.
"""

from __future__ import annotations

from typing import Any
from unittest.mock import MagicMock

import pytest
from fastapi import APIRouter, FastAPI, Request
from fastapi.exceptions import RequestValidationError
from fastapi.testclient import TestClient

from src.api.dependencies import get_mesh_service, get_meshes
from src.api.dependencies.mesh_deps import get_thread_joiners
from src.api.dependencies.node_deps import get_audit_log_repo
from src.core.gateway.use_cases.services.thread_joiners import ThreadJoiners
from src.infrastructure.errors import ApiError, api_error_handler
from src.infrastructure.errors.error_store import ErrorStore
from src.infrastructure.errors.exception_handlers import validation_error_handler
from src.infrastructure.errors.handler_registrations import register_domain_exception_handlers
from src.infrastructure.server.request_context import set_actor
from src.mesh.border_router.openthread import OpenThreadBorderRouterAdapter
from src.mesh.border_router.radios import Mesh
from tests.unit.mesh.border_router.commissioner_fake import FakeCommissionerDaemon

pytestmark = pytest.mark.unit

EUI64 = "18b4300000000002"
CODE = "J01NME"
URL = "/api/v1/gateway/meshes/2p4ghz/joiners"


class AuditLog:
    def __init__(self) -> None:
        self.rows: list[dict[str, Any]] = []

    def write(self, *, action: str, target: str, user: str, details: dict[str, Any]) -> None:
        self.rows.append({"action": action, "target": target, "user": user, "details": details})


class Fixture:
    def __init__(self, *meshes: Mesh, user: dict[str, Any] | None = None, twins: list[Any] | None = None) -> None:
        from src.api.routers.gateway_mesh_routes import router as gateway_mesh_router

        self.audit = AuditLog()
        self.joiners = ThreadJoiners()
        self.mesh_service = MagicMock()
        self.mesh_service.get_discovered_nodes.return_value = twins or []
        app = FastAPI()
        app.add_exception_handler(ApiError, api_error_handler)
        app.add_exception_handler(RequestValidationError, validation_error_handler)
        register_domain_exception_handlers(app)
        gateway = APIRouter(prefix="/api/v1/gateway")
        gateway.include_router(gateway_mesh_router)
        app.include_router(gateway)
        app.dependency_overrides[get_meshes] = lambda: meshes
        app.dependency_overrides[get_thread_joiners] = lambda: self.joiners
        app.dependency_overrides[get_audit_log_repo] = lambda: self.audit
        app.dependency_overrides[get_mesh_service] = lambda: self.mesh_service
        signed_in = user if user is not None else {"username": "olive", "role": "operator"}

        @app.middleware("http")
        async def _as_user(request: Request, call_next: Any) -> Any:
            request.state.user = signed_in
            set_actor(signed_in["username"])
            return await call_next(request)

        self.client = TestClient(app, raise_server_exceptions=False)


def _thread(daemon: FakeCommissionerDaemon | None = None) -> Mesh:
    return Mesh("2p4ghz", OpenThreadBorderRouterAdapter(ctl=(daemon or FakeCommissionerDaemon()).client()))


@pytest.fixture
def error_store(monkeypatch: pytest.MonkeyPatch) -> ErrorStore:
    """The error record every refused request writes, tracebacks included."""
    store = ErrorStore(capacity=100)
    monkeypatch.setattr("src.infrastructure.errors.exception_handlers.get_error_store", lambda: store)
    return store


def _recorded(store: ErrorStore) -> str:
    return repr(store.get_recent(limit=100))


def test_an_operator_adds_a_node_and_the_code_goes_only_to_the_radio(
    caplog: pytest.LogCaptureFixture, error_store: ErrorStore
) -> None:
    caplog.set_level("DEBUG")
    daemon = FakeCommissionerDaemon()
    fixture = Fixture(_thread(daemon))

    response = fixture.client.post(URL, json={"eui64": "18:B4:30:00:00:00:00:02", "pskd": "j01nme", "timeout_s": 900})

    assert response.status_code == 201
    data = response.json()["data"]
    assert data["eui64"] == EUI64
    assert data["state"] == "pending"
    assert set(data) == {"eui64", "addedAt", "expiresAt", "state", "deviceId"}
    assert f"commissioner joiner add {EUI64} {CODE} 900" in daemon.sent
    assert daemon.joiners == {EUI64: (CODE, 900)}
    assert fixture.audit.rows == [
        {
            "action": "add_thread_joiner",
            "target": EUI64,
            "user": "olive",
            "details": {"mesh": "2p4ghz", "timeout_s": 900},
        }
    ]
    assert f"Thread joiner {EUI64} added on the 2p4ghz mesh by olive" in caplog.text
    for text in (CODE, CODE.lower()):
        assert text not in response.text
        assert text not in caplog.text
        assert text not in repr(fixture.audit.rows)
        assert text not in _recorded(error_store)


def test_the_window_defaults_to_ten_minutes() -> None:
    daemon = FakeCommissionerDaemon()
    Fixture(_thread(daemon)).client.post(URL, json={"eui64": EUI64, "pskd": CODE})
    assert daemon.joiners == {EUI64: (CODE, 600)}


@pytest.mark.parametrize(
    ("body", "field"),
    [
        ({"eui64": EUI64, "pskd": "J01NMZ"}, "pskd"),
        ({"eui64": EUI64, "pskd": "J0"}, "pskd"),
        ({"eui64": EUI64, "pskd": 123456}, "pskd"),
        ({"eui64": "*", "pskd": CODE}, "eui64"),
        ({"pskd": CODE}, "eui64"),
        ({"eui64": EUI64, "pskd": CODE, "timeout_s": 10}, "timeout_s"),
        ({"eui64": EUI64, "pskd": CODE, "timeout_s": 3601}, "timeout_s"),
        ([CODE], "body"),
    ],
)
def test_a_bad_body_is_refused_without_echoing_it(
    body: Any, field: str, caplog: pytest.LogCaptureFixture, error_store: ErrorStore
) -> None:
    caplog.set_level("DEBUG")
    daemon = FakeCommissionerDaemon()
    response = Fixture(_thread(daemon)).client.post(URL, json=body)

    assert response.status_code == 422
    assert field in {error["field"] for error in response.json()["errors"]}
    assert daemon.sent == []
    assert _recorded(error_store) != "[]"
    for secret in ("J01NMZ", "J0", "123456", CODE):
        assert secret not in response.text
        assert secret not in caplog.text
        assert secret not in _recorded(error_store)


def test_a_body_that_is_not_json_is_refused() -> None:
    response = Fixture(_thread()).client.post(URL, content=b"pskd=J01NME", headers={"content-type": "text/plain"})
    assert response.status_code == 422
    assert CODE not in response.text


@pytest.mark.parametrize(
    ("daemon", "status", "type_suffix"),
    [
        (FakeCommissionerDaemon(attached=False), 409, "commissioner-not-ready"),
        (FakeCommissionerDaemon(has_commissioner=False), 409, "commissioner-unsupported"),
        (FakeCommissionerDaemon(state="active", capacity=0), 409, "commissioner-full"),
        (FakeCommissionerDaemon(start_error="Error 1: Failed"), 503, "commissioner-unavailable"),
    ],
)
def test_a_commissioner_that_cannot_take_the_node(
    daemon: FakeCommissionerDaemon,
    status: int,
    type_suffix: str,
    caplog: pytest.LogCaptureFixture,
    error_store: ErrorStore,
) -> None:
    caplog.set_level("DEBUG")
    fixture = Fixture(_thread(daemon))
    response = fixture.client.post(URL, json={"eui64": EUI64, "pskd": CODE})
    assert response.status_code == status
    assert response.json()["type"] == f"urn:problem-type:{type_suffix}"
    assert fixture.audit.rows == []
    assert CODE not in response.text
    assert CODE not in caplog.text
    assert _recorded(error_store) != "[]"
    assert CODE not in _recorded(error_store)


def test_a_radio_that_does_not_answer_is_503() -> None:
    def refuse() -> Any:
        raise ConnectionRefusedError("no daemon")

    from src.mesh.border_router.ot_ctl import OtCtlClient

    mesh = Mesh("2p4ghz", OpenThreadBorderRouterAdapter(ctl=OtCtlClient("x", connect=refuse)))
    response = Fixture(mesh).client.post(URL, json={"eui64": EUI64, "pskd": CODE})
    assert response.status_code == 503


def _wisun() -> Mesh:
    adapter = MagicMock()
    adapter.capabilities.technology = "wisun"
    adapter.joiner_commissioner = None
    return Mesh("subghz", adapter)


@pytest.mark.parametrize(
    ("method", "path"),
    [
        ("post", "/api/v1/gateway/meshes/subghz/joiners"),
        ("get", "/api/v1/gateway/meshes/subghz/joiners"),
        ("delete", f"/api/v1/gateway/meshes/subghz/joiners/{EUI64}"),
    ],
)
def test_a_mesh_that_is_not_thread_has_no_joiners(method: str, path: str) -> None:
    client = Fixture(_wisun()).client
    kwargs = {"json": {"eui64": EUI64, "pskd": CODE}} if method == "post" else {}
    response = getattr(client, method)(path, **kwargs)
    assert response.status_code == 409
    assert response.json()["type"] == "urn:problem-type:mesh-operation-unsupported"


def test_a_radio_running_no_mesh_is_404() -> None:
    response = Fixture(_thread()).client.post(
        "/api/v1/gateway/meshes/subghz/joiners", json={"eui64": EUI64, "pskd": CODE}
    )
    assert response.status_code == 404


@pytest.mark.parametrize(
    ("method", "path"),
    [("post", URL), ("delete", f"{URL}/{EUI64}")],
)
def test_a_viewer_may_not_add_or_remove(method: str, path: str) -> None:
    daemon = FakeCommissionerDaemon()
    client = Fixture(_thread(daemon), user={"username": "vic", "role": "viewer"}).client
    kwargs = {"json": {"eui64": EUI64, "pskd": CODE}} if method == "post" else {}
    assert getattr(client, method)(path, **kwargs).status_code == 403
    assert daemon.sent == []


def test_the_list_shows_each_node_and_whether_it_joined() -> None:
    daemon = FakeCommissionerDaemon()
    twin = MagicMock(mesh_id="2p4ghz", link_mac="18:B4:30:00:00:00:00:02", mac="AA:BB:CC:DD:EE:FF:00:11")
    fixture = Fixture(_thread(daemon), twins=[twin])
    fixture.client.post(URL, json={"eui64": EUI64, "pskd": CODE})
    fixture.client.post(URL, json={"eui64": "18b4300000000003", "pskd": CODE})
    twin.last_registration_at = 4_000_000_000.0

    listed = fixture.client.get(URL)

    assert listed.status_code == 200
    data = listed.json()["data"]
    assert data["mesh"] == "2p4ghz"
    assert data["commissioner"] == "active"
    states = {joiner["eui64"]: (joiner["state"], joiner["deviceId"]) for joiner in data["joiners"]}
    assert states == {EUI64: ("joined", "AA:BB:CC:DD:EE:FF:00:11"), "18b4300000000003": ("pending", None)}
    assert CODE not in listed.text


def test_a_viewer_may_read_the_list() -> None:
    fixture = Fixture(_thread(), user={"username": "vic", "role": "viewer"})
    assert fixture.client.get(URL).status_code == 200


def test_remove_stops_admitting_the_node_and_is_audited(caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level("INFO")
    daemon = FakeCommissionerDaemon()
    fixture = Fixture(_thread(daemon))
    fixture.client.post(URL, json={"eui64": EUI64, "pskd": CODE})

    response = fixture.client.delete(f"{URL}/18:B4:30:00:00:00:00:02")

    assert response.status_code == 200
    assert response.json()["data"] == {"mesh": "2p4ghz", "eui64": EUI64, "wasListed": True}
    assert daemon.sent[-1] == f"commissioner joiner remove {EUI64}"
    assert daemon.joiners == {}
    assert fixture.audit.rows[-1] == {
        "action": "remove_thread_joiner",
        "target": EUI64,
        "user": "olive",
        "details": {"mesh": "2p4ghz"},
    }
    assert f"Thread joiner {EUI64} removed on the 2p4ghz mesh by olive" in caplog.text
    assert fixture.client.get(URL).json()["data"]["joiners"] == []


def test_remove_refuses_what_is_not_an_eui64() -> None:
    daemon = FakeCommissionerDaemon()
    response = Fixture(_thread(daemon)).client.delete(f"{URL}/*")
    assert response.status_code == 422
    assert daemon.sent == []
