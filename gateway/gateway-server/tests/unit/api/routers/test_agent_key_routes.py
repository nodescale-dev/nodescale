# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Per-account agent keys over HTTP: each person's key acts as them, live, and stops when they do.

A key is a token the gateway signs for one account (``kind`` ``agent-key``, no
role). Its agent host exchanges it at ``/api/v1/auth/agent-session`` for a
session that acts at the lowest of the person's role now, the key's cap and
operator. Every request on that session reads the account again, so a demotion,
a removal, a rotate or a turn-off counts from the agent's next call, with no
restart and no new token. Each refusal path below has a test that tries to get
past it.

The auth middleware runs live (``DEV_DISABLE_AUTH=false``): with the default,
every request gets a synthetic dev user and a broken key lane would still pass.
"""

from __future__ import annotations

import base64
import json
import queue
import re
import socket
import threading
from datetime import UTC, datetime, timedelta
from typing import TYPE_CHECKING, Any

import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from fastapi import Depends
from fastapi.testclient import TestClient
from sqlalchemy import create_engine
from sqlalchemy.orm import sessionmaker

from src.api.authz import Role, require_role
from src.api.routers.agent_token_routes import router as agent_token_router
from src.core.auth.agent_tokens import AGENT_KEY_PURPOSE, GATEWAY_ISSUER
from src.core.auth.first_owner import CodePurpose, display_code
from src.core.firmware.site_key import KEY_ALGORITHMS
from src.core.shared.clock import TestClock, reset_clock, set_clock
from src.infrastructure.auth.key_store import KeyStore
from src.infrastructure.auth.setup_code_store import SetupCodeStore, setup_code_path
from src.infrastructure.config import reset_settings
from src.infrastructure.persistence.models.gateway_models import GatewaySettingsModel
from src.infrastructure.server.request_context import get_actor, get_auth_source
from tests.unit.api.routers._people import PASSWORDS, browser, people_app, person, problem, users_on_disk, write_people

if TYPE_CHECKING:
    from collections.abc import Iterator
    from pathlib import Path

    import httpx
    from fastapi import FastAPI

pytestmark = pytest.mark.unit

SERIAL = "agent-key-gateway"
SITE = "Cold Storage North"
MY_KEY = "/api/v1/me/agent-key"
REVOKE_KEY_ROUTES = "/api/v1/agent-tokens"  # only revoke-key remains: the gateway mints no tokens
EXCHANGE = "/api/v1/auth/agent-session"
CLOUD_KID = "cloud-key"
CLOUD_ISSUER = "a-cloud"
NOW = datetime(2026, 11, 20, 9, 30, tzinfo=UTC)

STOPPED = f"Agent key for {SITE} stopped. Ask Alex Morgan or make a new one on Connect an Agent."
EXPIRED = f"Agent key for {SITE} expired. Make a new one on Connect an Agent or ask Alex Morgan."


def _b64u(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).decode("ascii").rstrip("=")


def _jws(sign: Any, kid: str, claims: dict[str, Any]) -> str:
    header = _b64u(json.dumps({"alg": "EdDSA", "kid": kid}).encode())
    payload = _b64u(json.dumps(claims).encode())
    return f"{header}.{payload}.{_b64u(sign(f'{header}.{payload}'.encode('ascii')))}"


def _claims(**overrides: Any) -> dict[str, Any]:
    iat = int(NOW.timestamp())
    claims: dict[str, Any] = {
        "iss": GATEWAY_ISSUER,
        "sub": "jamie.chen",
        "aud": SERIAL,
        "iat": iat,
        "exp": iat + 365 * 86_400,
        "jti": "forged-jti",
        "kind": "agent-key",
        "purpose": "mcp",
    }
    claims.update(overrides)
    return {k: v for k, v in claims.items() if v is not None}


class Cloud:
    """A cloud the gateway trusts, signing with its own key."""

    def __init__(self) -> None:
        self._key = Ed25519PrivateKey.generate()

    def keyset(self) -> dict[str, Any]:
        raw = self._key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
        return {"keys": [{"kid": CLOUD_KID, "kty": "OKP", "crv": "Ed25519", "x": _b64u(raw)}]}

    def sign(self, data: bytes) -> bytes:
        return self._key.sign(data)

    def token(self, **overrides: Any) -> str:
        claims = _claims(iss=CLOUD_ISSUER, exp=int(NOW.timestamp()) + 3600, jti="cloud-jti-1", kind="agent")
        claims.update(overrides)
        return _jws(self._key.sign, CLOUD_KID, {k: v for k, v in claims.items() if v is not None})


@pytest.fixture
def clock() -> Iterator[TestClock]:
    test_clock = TestClock(start=NOW.timestamp())
    set_clock(test_clock)
    yield test_clock
    reset_clock()


@pytest.fixture
def cloud() -> Cloud:
    return Cloud()


@pytest.fixture
def users_file(tmp_path: Path) -> Path:
    path = tmp_path / "users.json"
    write_people(path)
    users = users_on_disk(path)
    users["jamie.chen"].pop("agent_keys")  # everyone starts with no key
    path.write_text(json.dumps(users))
    return path


@pytest.fixture
def gateway(
    users_file: Path, tmp_path: Path, cloud: Cloud, clock: TestClock, monkeypatch: pytest.MonkeyPatch
) -> Iterator[FastAPI]:
    monkeypatch.setenv("DEV_DISABLE_AUTH", "false")
    monkeypatch.setenv("AUTH_USERS_FILE", str(users_file))
    monkeypatch.setenv("AUTH_KEYS_DIR", str(tmp_path / "keys"))
    monkeypatch.setenv("DEV_GATEWAY_SITE_NAME", SERIAL)
    keyset = tmp_path / "cloud.json"
    keyset.write_text(json.dumps(cloud.keyset()), encoding="utf-8")
    monkeypatch.setenv("AUTH_ASSERTION_KEYSET_FILE", str(keyset))
    monkeypatch.setenv("AUTH_ASSERTION_ISSUER", CLOUD_ISSUER)
    monkeypatch.delenv("AUTH_ASSERTION_IMAGE_KEYSET_FILE", raising=False)
    reset_settings()
    app = people_app(users_file)
    app.include_router(agent_token_router)
    app.state.session_factory = _site_settings(tmp_path, SITE)

    @app.get("/api/v1/whoami")
    async def whoami(user: dict[str, Any] = Depends(require_role(Role.VIEWER))) -> dict[str, Any]:
        return {"role": user.get("role"), "actor": get_actor(), "auth_source": get_auth_source()}

    @app.post("/api/v1/write")
    async def write(user: dict[str, Any] = Depends(require_role(Role.OPERATOR))) -> dict[str, Any]:
        return {"role": user.get("role"), "actor": get_actor(), "auth_source": get_auth_source()}

    _ = (whoami, write)
    yield app
    reset_settings()


def _site_settings(tmp_path: Path, site_name: str | None) -> Any:
    """A database holding the gateway's settings row, where the console's site name lives."""
    engine = create_engine(f"sqlite:///{tmp_path / 'gateway.db'}")
    GatewaySettingsModel.metadata.create_all(engine, tables=[GatewaySettingsModel.__table__])  # type: ignore[list-item]
    factory = sessionmaker(bind=engine)
    with factory() as db:
        db.merge(GatewaySettingsModel(id=1, site_name=site_name))
        db.commit()
    return factory


def _create(gateway: FastAPI, who: str, cap: str = "viewer") -> dict[str, Any]:
    resp = browser(gateway, who).post(MY_KEY, json={"cap": cap})
    assert resp.status_code == 201, resp.text
    data: dict[str, Any] = resp.json()["data"]
    return data


def _exchange(gateway: FastAPI, key: str) -> httpx.Response:
    return TestClient(gateway).post(EXCHANGE, headers={"Authorization": f"Bearer {key}"})


def _agent(gateway: FastAPI, key: str) -> TestClient:
    """A client holding only the session its key is exchanged for, as an agent's host would."""
    client = TestClient(gateway)
    resp = client.post(EXCHANGE, headers={"Authorization": f"Bearer {key}"})
    assert resp.status_code == 200, resp.text
    return client


def _owner_writes(gateway: FastAPI, method: str, username: str, body: dict[str, Any] | None = None) -> None:
    owner = browser(gateway, "alex.morgan")
    version = person(owner, username)["version"]
    resp = owner.request(method, f"/api/v1/users/{username}?version={version}", json=body)
    assert resp.status_code == 200, resp.text


def _gateway_key(tmp_path: Path) -> Any:
    """The gateway's own agent signing key, as the server holds it (made by the first key created)."""
    return KeyStore(tmp_path / "keys", GATEWAY_ISSUER, algorithms=KEY_ALGORITHMS).signing_key(AGENT_KEY_PURPOSE)


# -- Making, reading and acting with a key (AC-4.1) -----------------------------------------


def test_a_key_is_shown_once_and_its_session_acts_as_the_person_at_the_chosen_cap(
    gateway: FastAPI, users_file: Path
) -> None:
    created = _create(gateway, "jamie.chen", "operator")
    assert set(created) >= {"jti", "token", "cap", "actingRole", "state", "createdAt", "expiresAt", "lastUsed"}
    assert (created["cap"], created["actingRole"], created["state"]) == ("operator", "operator", "active")
    expires = datetime.fromisoformat(created["expiresAt"])
    assert expires - datetime.fromisoformat(created["createdAt"]) == timedelta(days=365)

    shown = browser(gateway, "jamie.chen").get(MY_KEY).json()["data"]
    assert "token" not in shown
    assert shown["jti"] == created["jti"]
    record = users_on_disk(users_file)["jamie.chen"]["agent_keys"]
    assert len(record) == 1
    assert created["token"] not in json.dumps(record)  # the key itself is never stored

    agent = _agent(gateway, created["token"])
    assert agent.post("/api/v1/write").json() == {
        "role": "operator",
        "actor": "jamie.chen via agent",
        "auth_source": "agent-key",
    }


def test_making_and_rotating_a_key_name_the_server_for_the_site(gateway: FastAPI) -> None:
    """The name the pasted line adds the gateway under: the prefix and the site, the same for both answers."""
    created = _create(gateway, "riley.park")
    assert created["serverName"] == "nodescale-cold-storage-north"
    rotated = browser(gateway, "riley.park").post(f"{MY_KEY}/rotate", json={"jti": created["jti"]})
    assert rotated.status_code == 200, rotated.text
    assert rotated.json()["data"]["serverName"] == "nodescale-cold-storage-north"
    assert "serverName" not in browser(gateway, "riley.park").get(MY_KEY).json()["data"]


def test_the_server_name_follows_the_site_name_and_the_prefix_setting(
    gateway: FastAPI, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    gateway.state.session_factory = _site_settings(tmp_path, "North Warehouse")
    monkeypatch.setenv("AGENT_SERVER_PREFIX", "orchard")
    reset_settings()
    assert _create(gateway, "jamie.chen")["serverName"] == "orchard-north-warehouse"


def test_with_no_site_name_the_server_name_is_the_hosts(gateway: FastAPI, tmp_path: Path) -> None:
    gateway.state.session_factory = _site_settings(tmp_path, None)
    name = _create(gateway, "jamie.chen")["serverName"]
    slug = "-".join(re.findall(r"[a-z0-9]+", socket.gethostname().lower()))
    assert name == (f"nodescale-{slug}"[:32].rstrip("-") if slug else "nodescale")
    assert re.fullmatch(r"[a-z0-9-]{1,32}", name), name


def test_a_person_with_no_key_reads_none(gateway: FastAPI) -> None:
    resp = browser(gateway, "riley.park").get(MY_KEY)
    assert resp.status_code == 200
    assert resp.json()["data"] is None


@pytest.mark.parametrize(
    ("who", "cap", "acting"),
    [
        ("riley.park", "viewer", "viewer"),
        ("jamie.chen", "viewer", "viewer"),
        ("jamie.chen", "operator", "operator"),
        ("alex.morgan", "viewer", "viewer"),
        ("alex.morgan", "operator", "operator"),
    ],
)
def test_the_session_acts_at_the_lowest_of_role_cap_and_operator(
    gateway: FastAPI, who: str, cap: str, acting: str
) -> None:
    agent = _agent(gateway, _create(gateway, who, cap)["token"])
    assert agent.get("/api/v1/whoami").json()["role"] == acting
    assert agent.post("/api/v1/write").status_code == (200 if acting == "operator" else 403)
    assert agent.get("/api/v1/users").status_code == 403  # an agent never manages people, even an owner's


@pytest.mark.parametrize(
    ("who", "cap"), [("riley.park", "operator"), ("alex.morgan", "owner"), ("jamie.chen", "owner")]
)
def test_a_cap_above_the_persons_role_or_operator_is_refused(
    gateway: FastAPI, users_file: Path, who: str, cap: str
) -> None:
    before = users_on_disk(users_file)
    resp = browser(gateway, who).post(MY_KEY, json={"cap": cap})
    assert resp.status_code == 400, resp.text
    assert users_on_disk(users_file) == before


def test_a_second_key_while_one_is_live_is_refused(gateway: FastAPI) -> None:
    first = _create(gateway, "riley.park")
    resp = browser(gateway, "riley.park").post(MY_KEY, json={"cap": "viewer"})
    assert resp.status_code == 409
    assert browser(gateway, "riley.park").get(MY_KEY).json()["data"]["jti"] == first["jti"]


def test_no_one_signed_in_has_no_key_routes(gateway: FastAPI) -> None:
    anon = TestClient(gateway)
    assert anon.get(MY_KEY).status_code == 401
    assert anon.post(MY_KEY, json={"cap": "viewer"}).status_code == 401


def test_an_agent_session_cannot_make_rotate_or_turn_off_a_key(gateway: FastAPI) -> None:
    created = _create(gateway, "jamie.chen", "operator")
    agent = _agent(gateway, created["token"])
    assert agent.post(f"{MY_KEY}/rotate", json={"jti": created["jti"]}).status_code == 403
    assert agent.delete(f"{MY_KEY}?jti={created['jti']}").status_code == 403
    assert agent.post(MY_KEY, json={"cap": "viewer"}).status_code == 403
    assert browser(gateway, "jamie.chen").get(MY_KEY).json()["data"]["jti"] == created["jti"]


# -- The live re-check (AC-4.3, AC-4.4) ----------------------------------------------------


def test_a_demoted_persons_agent_session_loses_the_write_at_its_next_request(gateway: FastAPI) -> None:
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])
    assert agent.post("/api/v1/write").status_code == 200

    _owner_writes(gateway, "PATCH", "jamie.chen", {"role": "viewer"})

    assert agent.post("/api/v1/write").status_code == 403
    assert agent.get("/api/v1/whoami").json()["role"] == "viewer"


def test_a_promoted_persons_key_still_acts_no_higher_than_its_cap(gateway: FastAPI) -> None:
    agent = _agent(gateway, _create(gateway, "riley.park", "viewer")["token"])
    _owner_writes(gateway, "PATCH", "riley.park", {"role": "owner"})
    assert agent.get("/api/v1/whoami").json()["role"] == "viewer"
    assert agent.post("/api/v1/write").status_code == 403


def test_a_removed_persons_agent_session_and_key_stop_at_the_next_request(gateway: FastAPI) -> None:
    created = _create(gateway, "jamie.chen", "operator")
    agent = _agent(gateway, created["token"])
    assert agent.get("/api/v1/whoami").status_code == 200

    _owner_writes(gateway, "DELETE", "jamie.chen")

    assert problem(agent.get("/api/v1/whoami"))[0] == 401
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, STOPPED)


def test_an_account_removed_behind_the_servers_back_ends_the_session_at_the_next_request(gateway: FastAPI) -> None:
    """``gw-usermgr del`` writes the file directly: the session's next request still sees it."""
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])
    gateway.state.auth_manager.people._repository.update(
        lambda users: {k: v for k, v in users.items() if k != "jamie.chen"}
    )
    resp = agent.get("/api/v1/whoami")
    assert problem(resp)[::2] == (401, STOPPED)
    assert agent.get("/api/v1/whoami").status_code == 401


def test_a_key_struck_from_the_record_ends_its_session_at_the_next_request(gateway: FastAPI) -> None:
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])

    def strike(users: dict[str, Any]) -> dict[str, Any]:
        record = dict(users["jamie.chen"])
        record.pop("agent_keys")
        return {**users, "jamie.chen": record}

    gateway.state.auth_manager.people._repository.update(strike)
    assert problem(agent.get("/api/v1/whoami"))[::2] == (401, STOPPED)


# -- Rotate and turn off (AC-4.5, AC-4.6) --------------------------------------------------


def test_rotate_ends_the_old_key_everywhere_and_the_new_one_works(gateway: FastAPI, users_file: Path) -> None:
    old = _create(gateway, "riley.park")
    laptop, desktop = _agent(gateway, old["token"]), _agent(gateway, old["token"])

    resp = browser(gateway, "riley.park").post(f"{MY_KEY}/rotate", json={"jti": old["jti"]})
    assert resp.status_code == 200, resp.text
    new = resp.json()["data"]
    assert new["jti"] != old["jti"]
    assert new["token"] != old["token"]

    assert laptop.get("/api/v1/whoami").status_code == 401
    assert desktop.get("/api/v1/whoami").status_code == 401
    assert problem(_exchange(gateway, old["token"]))[::2] == (401, STOPPED)
    assert _agent(gateway, new["token"]).get("/api/v1/whoami").status_code == 200
    assert [k["jti"] for k in users_on_disk(users_file)["riley.park"]["agent_keys"]] == [new["jti"]]


def test_rotate_and_turn_off_from_a_stale_tab_answer_409_and_change_nothing(gateway: FastAPI, users_file: Path) -> None:
    old = _create(gateway, "riley.park")
    riley = browser(gateway, "riley.park")
    new = riley.post(f"{MY_KEY}/rotate", json={"jti": old["jti"]}).json()["data"]
    before = users_on_disk(users_file)

    assert riley.post(f"{MY_KEY}/rotate", json={"jti": old["jti"]}).status_code == 409
    assert riley.delete(f"{MY_KEY}?jti={old['jti']}").status_code == 409
    assert users_on_disk(users_file) == before
    assert _agent(gateway, new["token"]).get("/api/v1/whoami").status_code == 200


def test_rotate_or_turn_off_with_no_key_answers_409(gateway: FastAPI) -> None:
    riley = browser(gateway, "riley.park")
    assert riley.post(f"{MY_KEY}/rotate", json={"jti": "nothing"}).status_code == 409
    assert riley.delete(f"{MY_KEY}?jti=nothing").status_code == 409


def test_at_every_moment_of_a_rotate_exactly_one_key_is_on_record(gateway: FastAPI) -> None:
    """A reader polls the record while rotates run: never two keys, never none."""
    first = _create(gateway, "riley.park")
    riley = browser(gateway, "riley.park")
    repository = gateway.state.auth_manager.people._repository
    seen: list[int] = []
    done = threading.Event()

    def read() -> None:
        while not done.is_set():
            seen.append(len(repository.load()["riley.park"].get("agent_keys", [])))

    reader = threading.Thread(target=read)
    reader.start()
    jti = first["jti"]
    try:
        for _ in range(10):
            resp = riley.post(f"{MY_KEY}/rotate", json={"jti": jti})
            assert resp.status_code == 200, resp.text
            jti = resp.json()["data"]["jti"]
    finally:
        done.set()
        reader.join()
    assert seen
    assert set(seen) == {1}


def test_rotate_exchanges_one_key_at_a_time_while_a_reader_tries_both(gateway: FastAPI) -> None:
    """After each rotate, exactly one of the previous and the latest key exchanges: the latest.

    A reader on a thread of its own, as an agent's host would be, makes the exchanges. It takes
    turns with the rotates: each rotate hands it the two keys and waits for its answer, so the test
    makes one read per rotate whatever the machine's load. An exchange that raises hands its error
    back, and the test raises it.
    """
    riley = browser(gateway, "riley.park")
    keys = [_create(gateway, "riley.park")]
    to_read: queue.Queue[tuple[str, str] | None] = queue.Queue()
    answers: queue.Queue[tuple[int, int] | BaseException] = queue.Queue()

    def read() -> None:
        while (pair := to_read.get()) is not None:
            previous, latest = pair
            try:
                answers.put((_exchange(gateway, previous).status_code, _exchange(gateway, latest).status_code))
            except BaseException as error:  # noqa: BLE001 - handed to the test's thread, which raises it
                answers.put(error)
                return

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    results: list[tuple[int, int]] = []
    try:
        for _ in range(5):
            resp = riley.post(f"{MY_KEY}/rotate", json={"jti": keys[-1]["jti"]})
            assert resp.status_code == 200, resp.text
            keys.append(resp.json()["data"])
            to_read.put((keys[-2]["token"], keys[-1]["token"]))
            answer = answers.get(timeout=30)
            if isinstance(answer, BaseException):
                raise answer
            results.append(answer)
    finally:
        to_read.put(None)
        reader.join(timeout=30)
    assert not reader.is_alive()
    assert results == [(401, 200)] * 5, results


def test_turn_off_stops_the_key_and_its_sessions_and_leaves_no_key(gateway: FastAPI) -> None:
    created = _create(gateway, "riley.park")
    agent = _agent(gateway, created["token"])
    riley = browser(gateway, "riley.park")
    assert riley.delete(f"{MY_KEY}?jti={created['jti']}").status_code == 200

    assert agent.get("/api/v1/whoami").status_code == 401
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, STOPPED)
    assert riley.get(MY_KEY).json()["data"] is None
    assert _create(gateway, "riley.park")["jti"] != created["jti"]


def test_an_owner_turns_off_someone_elses_key(gateway: FastAPI) -> None:
    created = _create(gateway, "jamie.chen", "operator")
    agent = _agent(gateway, created["token"])
    assert browser(gateway, "riley.park").delete("/api/v1/users/jamie.chen/agent-key").status_code == 403
    assert browser(gateway, "jamie.chen").delete("/api/v1/users/riley.park/agent-key").status_code == 403
    assert agent.get("/api/v1/whoami").status_code == 200

    resp = browser(gateway, "alex.morgan").delete("/api/v1/users/jamie.chen/agent-key")
    assert resp.status_code == 200, resp.text
    assert agent.get("/api/v1/whoami").status_code == 401
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, STOPPED)
    assert person(browser(gateway, "alex.morgan"), "jamie.chen")["agentKey"] is None


def test_owner_turn_off_of_someone_with_no_key_or_no_account(gateway: FastAPI) -> None:
    owner = browser(gateway, "alex.morgan")
    assert owner.delete("/api/v1/users/riley.park/agent-key").status_code == 409
    assert owner.delete("/api/v1/users/nobody/agent-key").status_code == 404


# -- The token itself: forgery and the wrong kind ------------------------------------------


def test_a_key_signed_by_an_unknown_key_under_the_gateways_kid_is_refused(gateway: FastAPI, tmp_path: Path) -> None:
    real = _create(gateway, "jamie.chen", "operator")
    kid = _gateway_key(tmp_path).kid
    forger = Ed25519PrivateKey.generate()
    token = _jws(forger.sign, kid, _claims(jti=real["jti"]))
    assert _exchange(gateway, token).status_code == 401


def test_a_key_naming_a_kid_the_gateway_does_not_hold_is_refused(gateway: FastAPI, tmp_path: Path) -> None:
    real = _create(gateway, "jamie.chen", "operator")
    signer = _gateway_key(tmp_path)
    token = _jws(signer.sign, "made-up-kid", _claims(jti=real["jti"]))
    assert _exchange(gateway, token).status_code == 401


def test_a_key_whose_sub_is_renamed_is_refused(gateway: FastAPI, tmp_path: Path) -> None:
    real = _create(gateway, "jamie.chen", "operator")
    header, payload, signature = real["token"].split(".")
    claims = json.loads(base64.urlsafe_b64decode(payload + "=" * (-len(payload) % 4)))
    tampered = f"{header}.{_b64u(json.dumps({**claims, 'sub': 'alex.morgan'}).encode())}.{signature}"
    assert _exchange(gateway, tampered).status_code == 401

    # Even signed by the gateway, a key works only for the account whose record holds its jti.
    resigned = _jws(_gateway_key(tmp_path).sign, _gateway_key(tmp_path).kid, {**claims, "sub": "alex.morgan"})
    assert problem(_exchange(gateway, resigned))[::2] == (401, STOPPED)


def test_a_key_for_another_gateway_is_refused(gateway: FastAPI, tmp_path: Path) -> None:
    real = _create(gateway, "jamie.chen", "operator")
    signer = _gateway_key(tmp_path)
    token = _jws(signer.sign, signer.kid, _claims(jti=real["jti"], aud="another-gateway"))
    assert _exchange(gateway, token).status_code == 401


def test_a_key_carrying_a_role_or_another_purpose_is_refused(gateway: FastAPI, tmp_path: Path) -> None:
    real = _create(gateway, "riley.park")
    signer = _gateway_key(tmp_path)
    assert (
        _exchange(
            gateway, _jws(signer.sign, signer.kid, _claims(sub="riley.park", jti=real["jti"], purpose="web"))
        ).status_code
        == 401
    )
    with_role = _claims(sub="riley.park", jti=real["jti"], role="operator")
    resp = _exchange(gateway, _jws(signer.sign, signer.kid, with_role))
    assert resp.status_code == 401  # a key's role is read live, never from the token


def test_an_agent_key_signed_by_a_trusted_cloud_is_refused(gateway: FastAPI, cloud: Cloud) -> None:
    real = _create(gateway, "jamie.chen", "operator")
    token = cloud.token(kind="agent-key", sub="jamie.chen", jti=real["jti"], exp=int(NOW.timestamp()) + 3600)
    assert _exchange(gateway, token).status_code == 401
    token = cloud.token(kind="agent-key", iss=GATEWAY_ISSUER, sub="jamie.chen", jti=real["jti"])
    assert _exchange(gateway, token).status_code == 401


@pytest.mark.parametrize("signer", ["gateway", "cloud"])
def test_a_25_hour_token_of_another_kind_is_still_capped_at_a_day(
    gateway: FastAPI, tmp_path: Path, cloud: Cloud, signer: str
) -> None:
    _create(gateway, "riley.park")  # makes the gateway's agent key
    exp = int(NOW.timestamp()) + 25 * 3600
    if signer == "cloud":
        token = cloud.token(exp=exp, role="viewer")
    else:
        key = _gateway_key(tmp_path)
        token = _jws(key.sign, key.kid, _claims(kind="agent", role="viewer", sub="agent:x", jti="t25", exp=exp))
    assert _exchange(gateway, token).status_code == 401


def test_a_trusted_clouds_agent_token_still_opens_a_session_with_no_account(gateway: FastAPI, cloud: Cloud) -> None:
    """AC-5.2: a cloud's agent session has no users-file account and is not re-read."""
    agent = _agent(gateway, cloud.token(sub="someone@example.com:assistant", role="operator"))
    first = agent.get("/api/v1/whoami").json()
    assert (first["role"], first["auth_source"]) == ("operator", "cloud-assert-agent")
    assert agent.post("/api/v1/write").status_code == 200
    assert agent.get("/api/v1/whoami").status_code == 200


# -- Sessions, last use, expiry and idling (AC-4.7) ----------------------------------------


def test_a_key_session_lasts_at_most_a_day(gateway: FastAPI, clock: TestClock) -> None:
    created = _create(gateway, "riley.park")
    session = _exchange(gateway, created["token"]).json()["data"]
    stored = gateway.state.session_store.get_session(session["sessionId"])
    assert stored["expires_at"] == NOW + timedelta(hours=24)

    clock.advance_by(timedelta(hours=24, seconds=1))
    again = _exchange(gateway, created["token"])
    assert again.status_code == 200
    assert again.json()["data"]["sessionId"] != session["sessionId"]


def test_the_same_key_reuses_its_session_and_rechecks_it(gateway: FastAPI) -> None:
    created = _create(gateway, "jamie.chen", "operator")
    first = _exchange(gateway, created["token"]).json()["data"]
    again = _exchange(gateway, created["token"]).json()["data"]
    assert first["sessionId"] == again["sessionId"]
    assert again["role"] == "operator"

    _owner_writes(gateway, "PATCH", "jamie.chen", {"role": "viewer"})
    assert _exchange(gateway, created["token"]).json()["data"]["role"] == "viewer"

    _owner_writes(gateway, "DELETE", "jamie.chen")
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, STOPPED)


def test_last_used_is_kept_to_the_hour_and_written_at_most_once_an_hour(
    gateway: FastAPI, users_file: Path, clock: TestClock
) -> None:
    created = _create(gateway, "riley.park")
    _exchange(gateway, created["token"])
    assert users_on_disk(users_file)["riley.park"]["agent_keys"][0]["last_used"] == "2026-11-20T09:00:00+00:00"

    stamp = users_file.stat().st_mtime_ns
    clock.advance_by(timedelta(minutes=20))  # 09:50, the same hour
    _exchange(gateway, created["token"])
    assert users_file.stat().st_mtime_ns == stamp

    clock.advance_by(timedelta(minutes=20))  # 10:10
    _exchange(gateway, created["token"])
    assert users_on_disk(users_file)["riley.park"]["agent_keys"][0]["last_used"] == "2026-11-20T10:00:00+00:00"


def test_last_used_survives_a_restart(gateway: FastAPI, users_file: Path, clock: TestClock) -> None:
    created = _create(gateway, "riley.park")
    _exchange(gateway, created["token"])
    restarted = people_app(users_file)
    shown = browser(restarted, "riley.park").get(MY_KEY).json()["data"]
    assert shown["lastUsed"] == "2026-11-20T09:00:00+00:00"


def test_a_key_unused_for_90_days_stops_and_its_record_stays(gateway: FastAPI, clock: TestClock) -> None:
    created = _create(gateway, "riley.park")
    clock.advance_by(timedelta(days=89))
    assert _exchange(gateway, created["token"]).status_code == 200  # used on day 89: another 90 days
    clock.advance_by(timedelta(days=89))
    assert _exchange(gateway, created["token"]).status_code == 200
    clock.advance_by(timedelta(days=90))
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, EXPIRED)
    shown = browser(gateway, "riley.park").get(MY_KEY).json()["data"]
    assert shown["state"] == "unused"


def test_an_idle_keys_open_session_stops_too(gateway: FastAPI, clock: TestClock) -> None:
    created = _create(gateway, "riley.park")
    agent = _agent(gateway, created["token"])
    clock.advance_by(timedelta(days=90, hours=1))
    assert agent.get("/api/v1/whoami").status_code == 401


def test_a_key_stops_after_a_year_and_a_new_one_replaces_the_record(
    gateway: FastAPI, users_file: Path, clock: TestClock
) -> None:
    created = _create(gateway, "riley.park")
    for _ in range(4):  # used every 80 days, never idle
        clock.advance_by(timedelta(days=80))
        assert _exchange(gateway, created["token"]).status_code == 200
    clock.advance_by(timedelta(days=44, hours=23))  # 364 days 23 hours: still live
    assert _exchange(gateway, created["token"]).status_code == 200
    clock.advance_by(timedelta(hours=1))
    assert problem(_exchange(gateway, created["token"]))[::2] == (401, EXPIRED)
    assert browser(gateway, "riley.park").get(MY_KEY).json()["data"]["state"] == "expired"
    replaced = _create(gateway, "riley.park")
    assert [k["jti"] for k in users_on_disk(users_file)["riley.park"]["agent_keys"]] == [replaced["jti"]]


# -- Recovery and the Users list (AC-4.9) --------------------------------------------------


def test_owner_recovery_turns_off_every_key_and_ends_every_session(gateway: FastAPI, users_file: Path) -> None:
    keys = {who: _create(gateway, who) for who in ("alex.morgan", "jamie.chen", "riley.park")}
    agents = {who: _agent(gateway, k["token"]) for who, k in keys.items()}
    code = display_code(SetupCodeStore(setup_code_path(users_file)).issue(CodePurpose.RECOVERY))
    resp = TestClient(gateway).post(
        "/api/v1/setup/claim", json={"code": code, "username": "riley.park", "password": "a-recovered-password-1"}
    )
    assert resp.status_code == 200, resp.text

    for who, k in keys.items():
        assert agents[who].get("/api/v1/whoami").status_code == 401
        assert _exchange(gateway, k["token"]).status_code == 401
        assert "agent_keys" not in users_on_disk(users_file)[who] or users_on_disk(users_file)[who]["agent_keys"] == []
    assert browser(gateway, "riley.park", "a-recovered-password-1").get(MY_KEY).json()["data"] is None


def test_the_users_list_shows_each_key_live(gateway: FastAPI) -> None:
    _create(gateway, "jamie.chen", "operator")
    owner = browser(gateway, "alex.morgan")
    assert person(owner, "jamie.chen")["agentKey"]["actingRole"] == "operator"
    _owner_writes(gateway, "PATCH", "jamie.chen", {"role": "viewer"})
    assert person(owner, "jamie.chen")["agentKey"]["actingRole"] == "viewer"


def test_a_password_change_or_reset_leaves_the_key_working(gateway: FastAPI) -> None:
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])
    jamie = browser(gateway, "jamie.chen")
    resp = jamie.post(
        "/api/v1/me/password", json={"currentPassword": PASSWORDS["jamie.chen"], "newPassword": "jamie-new-pw-2"}
    )
    assert resp.status_code == 200, resp.text
    owner = browser(gateway, "alex.morgan")
    version = person(owner, "jamie.chen")["version"]
    assert owner.post(f"/api/v1/users/jamie.chen/reset?version={version}").status_code == 200
    assert agent.post("/api/v1/write").status_code == 200


# -- What the refusal says when names are long or missing (AC-4.4) -------------------------


def test_a_long_site_and_owner_name_are_cut_and_the_refusal_still_names_both(
    gateway: FastAPI, users_file: Path, tmp_path: Path
) -> None:
    site = "Cold Storage North Distribution Centre 7"  # 40 characters
    owner = "Alexandra Morgan-Fitzwilliam J"  # 30 characters
    assert (len(site), len(owner)) == (40, 30)
    gateway.state.session_factory = _site_settings(tmp_path, site)
    _owner_writes(gateway, "PATCH", "alex.morgan", {"displayName": owner})
    created = _create(gateway, "jamie.chen", "operator")
    _owner_writes(gateway, "DELETE", "jamie.chen")

    _, _, detail = problem(_exchange(gateway, created["token"]))
    assert detail == (
        "Agent key for Cold Storage North Di... stopped. Ask Alexandra Morgan... or make a new one on Connect an Agent."
    )
    assert len(detail) == 110
    assert detail.isascii()


def test_with_no_site_name_the_refusal_names_the_host(gateway: FastAPI, tmp_path: Path) -> None:
    gateway.state.session_factory = _site_settings(tmp_path, None)
    created = _create(gateway, "riley.park")
    browser(gateway, "riley.park").delete(f"{MY_KEY}?jti={created['jti']}")
    detail = problem(_exchange(gateway, created["token"]))[2]
    host = socket.gethostname()
    assert detail.startswith(f"Agent key for {host if len(host) <= 24 else host[:21] + '...'} stopped.")


# -- Rotating the gateway's own agent key, and keys signed by anyone else -------------------


def test_revoking_the_gateways_agent_key_stops_every_persons_key_and_its_open_sessions(gateway: FastAPI) -> None:
    """The owner's way to stop every key at once, when the gateway's agent key may be exposed."""
    keys = {who: _create(gateway, who, cap) for who, cap in (("jamie.chen", "operator"), ("riley.park", "viewer"))}
    agents = {who: _agent(gateway, k["token"]) for who, k in keys.items()}
    kid = gateway.state.key_store.existing_key(AGENT_KEY_PURPOSE).kid

    resp = browser(gateway, "alex.morgan").post(f"{REVOKE_KEY_ROUTES}/revoke-key", json={"kid": kid})
    assert resp.status_code == 200, resp.text
    assert resp.json()["data"]["sessionsEnded"] == 2

    for who, k in keys.items():
        assert agents[who].get("/api/v1/whoami").status_code == 401
        assert _exchange(gateway, k["token"]).status_code == 401
        # The person's page no longer shows a working key, and a new one can be made at once.
        assert browser(gateway, who).get(MY_KEY).json()["data"] is None
        fresh = _create(gateway, who)
        assert _agent(gateway, fresh["token"]).get("/api/v1/whoami").status_code == 200


def test_revoking_a_clouds_key_leaves_every_persons_key_working(gateway: FastAPI) -> None:
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])
    resp = browser(gateway, "alex.morgan").post(f"{REVOKE_KEY_ROUTES}/revoke-key", json={"kid": CLOUD_KID})
    assert resp.status_code == 200, resp.text
    assert agent.post("/api/v1/write").status_code == 200
    assert browser(gateway, "jamie.chen").get(MY_KEY).json()["data"]["state"] == "active"


def test_a_key_is_refused_before_the_gateway_has_an_agent_key_of_its_own(gateway: FastAPI, tmp_path: Path) -> None:
    keys = KeyStore(tmp_path / "keys", GATEWAY_ISSUER, algorithms=KEY_ALGORITHMS)
    assert keys.existing_key(AGENT_KEY_PURPOSE) is None
    forger = Ed25519PrivateKey.generate()
    resp = _exchange(gateway, _jws(forger.sign, "agent-guess", _claims()))
    assert resp.status_code == 401
    assert "Alex Morgan" not in resp.text  # an unsigned caller never learns an owner's name


def test_a_cloud_key_published_under_the_gateways_kid_cannot_sign_an_agent_key(
    gateway: FastAPI, tmp_path: Path, cloud: Cloud
) -> None:
    own = _gateway_key(tmp_path)
    keyset = cloud.keyset()
    keyset["keys"][0]["kid"] = own.kid
    (tmp_path / "cloud.json").write_text(json.dumps(keyset), encoding="utf-8")
    real = _create(gateway, "jamie.chen", "operator")
    assert real["jti"]
    resp = _exchange(gateway, _jws(cloud.sign, own.kid, _claims(jti=real["jti"])))
    assert resp.status_code == 401
    assert "Alex Morgan" not in resp.text


def test_an_outside_write_that_strikes_the_key_ends_the_session_at_the_next_request(
    gateway: FastAPI, users_file: Path
) -> None:
    """``gw-usermgr`` replaces the file from another process; the server's cached copy must not hide it."""
    agent = _agent(gateway, _create(gateway, "jamie.chen", "operator")["token"])
    assert agent.get("/api/v1/whoami").status_code == 200
    users = users_on_disk(users_file)
    users["jamie.chen"].pop("agent_keys")
    staged = users_file.with_suffix(".tmp")
    staged.write_text(json.dumps(users), encoding="utf-8")
    staged.replace(users_file)
    resp = agent.get("/api/v1/whoami")
    assert problem(resp)[::2] == (401, STOPPED)


def test_a_demoted_person_rotates_into_a_key_capped_at_their_role_now(gateway: FastAPI) -> None:
    held = _create(gateway, "jamie.chen", "operator")
    _owner_writes(gateway, "PATCH", "jamie.chen", {"role": "viewer"})
    resp = browser(gateway, "jamie.chen").post(f"{MY_KEY}/rotate", json={"jti": held["jti"]})
    assert resp.status_code == 200, resp.text
    rotated = resp.json()["data"]
    assert (rotated["cap"], rotated["actingRole"]) == ("viewer", "viewer")
    agent = _agent(gateway, rotated["token"])
    assert agent.post("/api/v1/write").status_code == 403
    assert _exchange(gateway, held["token"]).status_code == 401
