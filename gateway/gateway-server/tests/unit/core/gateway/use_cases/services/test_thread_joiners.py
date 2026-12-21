# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The nodes a Thread mesh's commissioner was asked to admit: pending, joined once the node registers, expired."""

from __future__ import annotations

from datetime import UTC, datetime
from unittest.mock import MagicMock

import pytest
from pydantic import SecretStr

from src.core.gateway.use_cases.services.thread_joiners import (
    EXPIRED_KEPT_S,
    JoinersUnsupportedError,
    Registration,
    ThreadJoiners,
)
from src.mesh.border_router.contract import CommissionerError, CommissionerState, JoinerCommissioner
from src.mesh.border_router.radios import Mesh

pytestmark = pytest.mark.unit

EUI64 = "18b4300000000002"
LINK_MAC = "18:B4:30:00:00:00:00:02"
CODE = SecretStr("J01NME")
T0 = 1_800_000_000.0


class FakeCommissioner(JoinerCommissioner):
    def __init__(self) -> None:
        self.added: dict[str, int] = {}
        self.removed: list[str] = []
        self.refusal: CommissionerError | None = None
        self.current: CommissionerState = "active"

    async def state(self) -> CommissionerState:
        return self.current

    async def add_joiner(self, eui64: str, pskd: SecretStr, timeout_s: int) -> None:
        if self.refusal is not None:
            raise self.refusal
        self.added[eui64] = timeout_s

    async def remove_joiner(self, eui64: str) -> None:
        self.removed.append(eui64)
        self.added.pop(eui64, None)


class Clock:
    def __init__(self) -> None:
        self.now = T0

    def __call__(self) -> float:
        return self.now


def _thread_mesh(commissioner: JoinerCommissioner | None) -> Mesh:
    adapter = MagicMock()
    adapter.capabilities.technology = "thread" if commissioner is not None else "wisun"
    adapter.joiner_commissioner = commissioner
    return Mesh("2p4ghz", adapter)


def _registered(at: float, *, mesh_id: str = "2p4ghz", link_mac: str = LINK_MAC) -> Registration:
    return Registration(
        mesh_id=mesh_id, link_mac=link_mac, device_id="AA:BB:CC:DD:EE:FF:00:11", last_registration_at=at
    )


async def test_an_added_node_is_pending_until_its_window_ends() -> None:
    clock = Clock()
    commissioner = FakeCommissioner()
    joiners = ThreadJoiners(clock=clock)
    mesh = _thread_mesh(commissioner)

    added = await joiners.add(mesh, EUI64, CODE, 600)
    assert commissioner.added == {EUI64: 600}
    assert added.state == "pending"
    assert added.added_at == datetime.fromtimestamp(T0, tz=UTC)
    assert added.expires_at == datetime.fromtimestamp(T0 + 600, tz=UTC)

    listed = await joiners.list(mesh, [])
    assert listed.commissioner == "active"
    assert [(j.eui64, j.state) for j in listed.joiners] == [(EUI64, "pending")]

    clock.now = T0 + 600
    assert (await joiners.list(mesh, [])).joiners[0].state == "expired"

    clock.now = T0 + 600 + EXPIRED_KEPT_S
    assert (await joiners.list(mesh, [])).joiners == []


async def test_a_node_that_registers_from_its_eui64_after_being_added_has_joined() -> None:
    clock = Clock()
    joiners = ThreadJoiners(clock=clock)
    mesh = _thread_mesh(FakeCommissioner())
    await joiners.add(mesh, EUI64, CODE, 600)

    listed = await joiners.list(mesh, [_registered(T0 + 20)])
    assert listed.joiners[0].state == "joined"
    assert listed.joiners[0].device_id == "AA:BB:CC:DD:EE:FF:00:11"

    # Joined stays joined after its window.
    clock.now = T0 + 10_000
    assert (await joiners.list(mesh, [_registered(T0 + 20)])).joiners[0].state == "joined"


@pytest.mark.parametrize(
    "registration",
    [
        # Registered before it was added: a node that was on the mesh already.
        _registered(T0 - 1),
        # Another mesh.
        _registered(T0 + 20, mesh_id="subghz"),
        # Another node.
        _registered(T0 + 20, link_mac="18:B4:30:00:00:00:00:03"),
        Registration(mesh_id="2p4ghz", link_mac=LINK_MAC, device_id="x", last_registration_at=None),
    ],
)
async def test_any_other_registration_is_not_this_node_joining(registration: Registration) -> None:
    joiners = ThreadJoiners(clock=Clock())
    mesh = _thread_mesh(FakeCommissioner())
    await joiners.add(mesh, EUI64, CODE, 600)
    assert (await joiners.list(mesh, [registration])).joiners[0].state == "pending"


async def test_adding_again_replaces_the_entry_and_restarts_its_window() -> None:
    clock = Clock()
    joiners = ThreadJoiners(clock=clock)
    mesh = _thread_mesh(FakeCommissioner())
    await joiners.add(mesh, EUI64, CODE, 600)
    clock.now = T0 + 700
    await joiners.add(mesh, EUI64, CODE, 60)
    listed = await joiners.list(mesh, [])
    assert [(j.state, j.expires_at.timestamp()) for j in listed.joiners] == [("pending", T0 + 760)]


async def test_the_list_is_most_recent_first() -> None:
    clock = Clock()
    joiners = ThreadJoiners(clock=clock)
    mesh = _thread_mesh(FakeCommissioner())
    await joiners.add(mesh, EUI64, CODE, 600)
    clock.now += 1
    await joiners.add(mesh, "18b4300000000003", CODE, 600)
    assert [j.eui64 for j in (await joiners.list(mesh, [])).joiners] == ["18b4300000000003", EUI64]


async def test_a_refused_add_is_not_listed() -> None:
    commissioner = FakeCommissioner()
    commissioner.refusal = CommissionerError("full", reason="full")
    joiners = ThreadJoiners(clock=Clock())
    mesh = _thread_mesh(commissioner)
    with pytest.raises(CommissionerError):
        await joiners.add(mesh, EUI64, CODE, 600)
    assert (await joiners.list(mesh, [])).joiners == []


async def test_remove_tells_the_commissioner_and_drops_the_entry() -> None:
    commissioner = FakeCommissioner()
    joiners = ThreadJoiners(clock=Clock())
    mesh = _thread_mesh(commissioner)
    await joiners.add(mesh, EUI64, CODE, 600)
    assert await joiners.remove(mesh, EUI64) is True
    assert await joiners.remove(mesh, EUI64) is False
    assert commissioner.removed == [EUI64, EUI64]
    assert (await joiners.list(mesh, [])).joiners == []


async def test_a_mesh_without_a_commissioner_is_unsupported() -> None:
    joiners = ThreadJoiners(clock=Clock())
    mesh = _thread_mesh(None)
    with pytest.raises(JoinersUnsupportedError, match="wisun"):
        await joiners.add(mesh, EUI64, CODE, 600)
    with pytest.raises(JoinersUnsupportedError):
        await joiners.list(mesh, [])
    with pytest.raises(JoinersUnsupportedError):
        await joiners.remove(mesh, EUI64)


async def test_nothing_kept_holds_the_code() -> None:
    joiners = ThreadJoiners(clock=Clock())
    mesh = _thread_mesh(FakeCommissioner())
    added = await joiners.add(mesh, EUI64, CODE, 600)
    listed = await joiners.list(mesh, [])
    assert "J01NME" not in repr(joiners.__dict__)
    assert "J01NME" not in added.model_dump_json()
    assert "J01NME" not in listed.model_dump_json()
