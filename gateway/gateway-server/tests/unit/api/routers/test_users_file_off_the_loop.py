# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The setup claim, the welcome code, a password change, the Users page and agent keys run off the event loop.

Each waits for the users file's lock, and a code or a password also costs Argon2 work; both run
in a worker thread, while every other request goes on being served.

- An Argon2 test holds each hash and check in its thread until the event loop has run
  (``Held``), and checks that each ran off the loop and saw the loop run meanwhile.
- A lock test has another writer hold the real lock and let it go only from the event loop, and
  only once the request waits for it (``/proc/locks`` lists the wait). The request can finish
  only if the loop kept running while it waited, whichever code took the lock.

No clock is read. The wrong-code limits still count on the loop: the setup claim and welcome
route tests cover them.
"""

from __future__ import annotations

import asyncio
import contextlib
import sys
import threading
from pathlib import Path
from typing import TYPE_CHECKING, Any

import httpx
import pytest

from src.core.auth.first_owner import CodePurpose, display_code
from src.infrastructure.auth.auth_rules import pwd_context, users_file_lock
from src.infrastructure.auth.setup_code_store import SetupCodeStore, setup_code_path
from src.infrastructure.config import reset_settings
from tests._off_loop import Held
from tests.unit.api.routers._people import KEY, PASSWORDS, people_app, write_people

if TYPE_CHECKING:
    from collections.abc import AsyncIterator, Coroutine, Iterator

    from fastapi import FastAPI

pytestmark = pytest.mark.unit


@pytest.fixture
def users_file(tmp_path: Path) -> Path:
    path = tmp_path / "users.json"
    write_people(path)
    return path


@pytest.fixture
def gateway(users_file: Path, monkeypatch: pytest.MonkeyPatch) -> Iterator[FastAPI]:
    monkeypatch.setenv("DEV_DISABLE_AUTH", "false")
    reset_settings()
    yield people_app(users_file)
    reset_settings()


@contextlib.asynccontextmanager
async def _browser(gateway: FastAPI, username: str | None = None) -> AsyncIterator[httpx.AsyncClient]:
    """A browser on the test's own event loop, so the loop a held call waits for is the one serving it."""
    transport = httpx.ASGITransport(app=gateway)
    async with httpx.AsyncClient(transport=transport, base_url="http://testserver") as client:
        if username is not None:
            resp = await client.post("/api/v1/auth/login", json={"username": username, "password": PASSWORDS[username]})
            assert resp.status_code == 200, resp.text
        yield client


#: How long the other writer holds the lock with no word from the loop. It bounds only a test
#: that fails: a loop that keeps running lets the lock go as soon as the request waits for it,
#: which takes far less than this however loaded the machine, while a loop that waits for the lock
#: itself never does, and the writer then lets go anyway rather than leave the test stuck.
HOLD_S = 10.0

_PROC_LOCKS = Path("/proc/locks")
needs_proc_locks = pytest.mark.skipif(
    not sys.platform.startswith("linux") or not _PROC_LOCKS.exists(), reason="reads waits for a lock from /proc/locks"
)


def _waits_for(folder: Path) -> int:
    """How many ``flock`` waits ``/proc/locks`` lists on *folder*: its ``->`` lines on the folder's inode.

    Only the inode is matched: the device ``/proc/locks`` names is the filesystem's, which on some
    (a btrfs subvolume) is not the one ``stat`` reports.
    """
    inode = f":{folder.stat().st_ino}"
    return sum(
        1
        for line in _PROC_LOCKS.read_text().splitlines()
        if "->" in (fields := line.split()) and "FLOCK" in fields and any(f.endswith(inode) for f in fields)
    )


class _OtherWriter:
    """A thread that holds the users file's real lock until the event loop lets it go, or ``HOLD_S`` passes."""

    def __init__(self, users_file: Path) -> None:
        self._users_file = users_file
        self._holding = threading.Event()
        self._release = threading.Event()
        #: Whether the loop let the lock go, rather than the writer giving up on it.
        self.released_by_the_loop = False
        self._thread = threading.Thread(target=self._hold)

    def _hold(self) -> None:
        with users_file_lock(self._users_file):
            self._holding.set()
            self.released_by_the_loop = self._release.wait(HOLD_S)

    async def __aenter__(self) -> _OtherWriter:
        self._thread.start()
        await asyncio.to_thread(self._holding.wait)
        return self

    def release(self) -> None:
        self._release.set()

    async def __aexit__(self, *_: object) -> None:
        self.release()  # also when the test failed before it let the lock go
        await asyncio.to_thread(self._thread.join)


async def _against_the_held_lock(users_file: Path, request: Coroutine[Any, Any, httpx.Response]) -> httpx.Response:
    """Send *request* while another writer holds the lock; let the lock go from the loop once the request waits."""
    async with _OtherWriter(users_file) as writer:
        task = asyncio.create_task(request)
        while not _waits_for(users_file.parent) and not task.done():
            await asyncio.sleep(0.001)
        waited = not task.done()
        # Running here, with the request waiting for the lock, is the loop running meanwhile.
        writer.release()
    resp = await task
    assert writer.released_by_the_loop, "the event loop did not run while the request waited for the lock"
    assert waited, "the request finished without waiting for the lock"
    return resp


def _hold_argon2(monkeypatch: pytest.MonkeyPatch) -> list[Held[Any]]:
    held = [Held(pwd_context.hash), Held(pwd_context.verify)]
    monkeypatch.setattr(pwd_context, "hash", held[0])
    monkeypatch.setattr(pwd_context, "verify", held[1])
    return held


async def _version(owner: httpx.AsyncClient, username: str) -> str:
    rows = (await owner.get("/api/v1/users")).json()["data"]["users"]
    return str(next(row for row in rows if row["username"] == username)["version"])


def _recovery_code(users_file: Path) -> str:
    """A recovery code for the gateway, as ``gw-setup-code new`` prints it once it has an owner."""
    return display_code(SetupCodeStore(setup_code_path(users_file)).issue(CodePurpose.RECOVERY))


async def _claim(client: httpx.AsyncClient, code: str) -> httpx.Response:
    return await client.post(
        "/api/v1/setup/claim",
        json={"code": code, "username": "riley.park", "password": "riley-owner-password"},
        headers={"x-test-peer": "10.0.0.5"},
    )


@pytest.mark.usefixtures("gateway")
async def test_a_setup_claim_checks_the_code_and_hashes_the_password_off_the_loop(
    users_file: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    code = _recovery_code(users_file)
    hash_, verify = _hold_argon2(monkeypatch)
    # Made after Argon2 is held: the setup claim takes its hash function when the gateway is made.
    async with _browser(people_app(users_file)) as riley:
        resp = await _claim(riley, code)
    assert resp.status_code == 200, resp.text
    assert resp.json()["data"]["recovered"] is True
    assert hash_.on_loop == [False]
    assert verify.on_loop == [False, False]  # the code, then the new owner's sign-in
    assert hash_.loop_ran == [True]
    assert verify.loop_ran == [True, True]


async def test_a_wrong_setup_code_is_checked_off_the_loop(
    gateway: FastAPI, users_file: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    _recovery_code(users_file)
    _, verify = _hold_argon2(monkeypatch)
    async with _browser(gateway) as stranger:
        resp = await _claim(stranger, "2222-2222-2222")
    assert resp.status_code == 401
    assert verify.on_loop == [False]
    assert verify.loop_ran == [True]


@needs_proc_locks
async def test_a_setup_claim_waits_for_the_lock_off_the_loop(gateway: FastAPI, users_file: Path) -> None:
    code = _recovery_code(users_file)
    async with _browser(gateway) as riley:
        resp = await _against_the_held_lock(users_file, _claim(riley, code))
    assert resp.status_code == 200, resp.text


async def test_a_welcome_checks_the_code_and_hashes_the_password_off_the_loop(
    gateway: FastAPI, monkeypatch: pytest.MonkeyPatch
) -> None:
    async with _browser(gateway, "alex.morgan") as alex:
        resp = await alex.post("/api/v1/users", json={"username": "priya.shah", "displayName": "P", "role": "viewer"})
        code = resp.json()["data"]["code"]
    hash_, verify = _hold_argon2(monkeypatch)
    async with _browser(gateway) as priya:
        resp = await priya.post(
            "/api/v1/auth/welcome",
            json={"code": code, "password": "priya-password-1", "confirm": "priya-password-1"},
            headers={"x-test-peer": "10.0.0.5"},
        )
    assert resp.status_code == 200, resp.text
    assert hash_.on_loop == [False]
    assert verify.on_loop == [False]
    assert hash_.loop_ran == [True]
    assert verify.loop_ran == [True]


async def test_a_wrong_welcome_code_is_checked_off_the_loop(gateway: FastAPI, monkeypatch: pytest.MonkeyPatch) -> None:
    async with _browser(gateway, "alex.morgan") as alex:
        await alex.post("/api/v1/users", json={"username": "priya.shah", "displayName": "P", "role": "viewer"})
    _, verify = _hold_argon2(monkeypatch)
    async with _browser(gateway) as stranger:
        resp = await stranger.post(
            "/api/v1/auth/welcome",
            json={"code": "AAAA-BBBB-CCCC", "password": "guess-password-1", "confirm": "guess-password-1"},
            headers={"x-test-peer": "10.0.0.9"},
        )
    assert resp.status_code == 401
    assert verify.on_loop == [False]
    assert verify.loop_ran == [True]


async def test_a_password_change_checks_and_hashes_off_the_loop(
    gateway: FastAPI, monkeypatch: pytest.MonkeyPatch
) -> None:
    async with _browser(gateway, "riley.park") as riley:
        hash_, verify = _hold_argon2(monkeypatch)
        resp = await riley.post(
            "/api/v1/me/password",
            json={"currentPassword": PASSWORDS["riley.park"], "newPassword": "a-new-password-1"},
        )
    assert resp.status_code == 200, resp.text
    assert verify.on_loop == [False]
    assert hash_.on_loop == [False]
    assert verify.loop_ran == [True]
    assert hash_.loop_ran == [True]


async def _add(owner: httpx.AsyncClient) -> httpx.Response:
    return await owner.post("/api/v1/users", json={"username": "sam.lee", "displayName": "Sam", "role": "viewer"})


async def _change(owner: httpx.AsyncClient) -> httpx.Response:
    version = await _version(owner, "riley.park")
    return await owner.patch(f"/api/v1/users/riley.park?version={version}", json={"role": "operator"})


async def _reset(owner: httpx.AsyncClient) -> httpx.Response:
    version = await _version(owner, "riley.park")
    return await owner.post(f"/api/v1/users/riley.park/reset?version={version}")


async def _remove(owner: httpx.AsyncClient) -> httpx.Response:
    version = await _version(owner, "riley.park")
    return await owner.delete(f"/api/v1/users/riley.park?version={version}")


async def _turn_off_a_key(owner: httpx.AsyncClient) -> httpx.Response:
    return await owner.delete("/api/v1/users/jamie.chen/agent-key")


async def _turn_off_my_key(jamie: httpx.AsyncClient) -> httpx.Response:
    return await jamie.delete(f"/api/v1/me/agent-key?jti={KEY['jti']}")


@pytest.mark.parametrize(
    ("who", "write"),
    [
        ("alex.morgan", _add),
        ("alex.morgan", _change),
        ("alex.morgan", _reset),
        ("alex.morgan", _remove),
        ("alex.morgan", _turn_off_a_key),
        ("jamie.chen", _turn_off_my_key),
    ],
    ids=["add", "change", "reset", "remove", "turn-off-a-key", "turn-off-my-key"],
)
@needs_proc_locks
async def test_a_users_file_write_waits_for_the_lock_off_the_loop(
    gateway: FastAPI, users_file: Path, who: str, write: Any
) -> None:
    async with _browser(gateway, who) as client:
        resp = await _against_the_held_lock(users_file, write(client))
    assert resp.status_code in (200, 201), resp.text
