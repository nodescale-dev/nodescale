# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The nodes an operator asked a Thread mesh's commissioner to admit, and whether each has joined.

The commissioner (``JoinerCommissioner``, the mesh's border router) admits a
node; this keeps what the gateway asked of it, in memory only, so the console
can show each node's progress. A node has **joined** once a node registers
with the gateway on that mesh, from the link whose MAC is the EUI-64 it was
added with, after it was added: that is the node on the network and talking
to the gateway, which is what the operator is waiting for. Until then it is
**pending**, and after its window it is **expired**.

The joining code is never kept: it passes through ``add`` to the radio.
"""

from __future__ import annotations

from dataclasses import dataclass
from datetime import UTC, datetime
from typing import TYPE_CHECKING

from src.core.gateway.use_cases.schemas.gateway_schemas import ThreadJoiner, ThreadJoinerList
from src.core.shared.clock import epoch

if TYPE_CHECKING:
    from collections.abc import Callable, Iterable

    from pydantic import SecretStr

    from src.core.gateway.use_cases.schemas.gateway_schemas import ThreadJoinerState
    from src.mesh.border_router.contract import JoinerCommissioner
    from src.mesh.border_router.radios import Mesh

#: How long an expired node stays on the list, so the operator sees that it expired.
EXPIRED_KEPT_S = 3600.0


class JoinersUnsupportedError(Exception):
    """The mesh's border router has no commissioner (a Wi-SUN mesh, or the mock)."""


@dataclass(frozen=True)
class Registration:
    """What the gateway knows of a registered node, for telling whether a pending one joined.

    Attributes:
        mesh_id: The mesh it registered on.
        link_mac: The MAC of the link it registered from: on Thread, its radio's factory EUI-64.
        device_id: The node's device id.
        last_registration_at: Epoch seconds of its latest registration.
    """

    mesh_id: str
    link_mac: str
    device_id: str
    last_registration_at: float | None


@dataclass(frozen=True)
class _Record:
    eui64: str
    added_at: float
    expires_at: float


def _hex(mac: str) -> str:
    return mac.replace(":", "").replace("-", "").lower()


def _dt(ts: float) -> datetime:
    return datetime.fromtimestamp(ts, tz=UTC)


class ThreadJoiners:
    """One per gateway: every Thread mesh's added nodes, keyed by mesh and EUI-64."""

    def __init__(self, *, clock: Callable[[], float] = epoch) -> None:
        self._clock = clock
        self._records: dict[str, dict[str, _Record]] = {}

    @staticmethod
    def _commissioner(mesh: Mesh) -> JoinerCommissioner:
        commissioner = mesh.adapter.joiner_commissioner
        if commissioner is None:
            raise JoinersUnsupportedError(
                f"The {mesh.technology} mesh on radio '{mesh.id}' admits nodes another way; "
                "only a Thread mesh's commissioner takes a joining code."
            )
        return commissioner

    async def add(self, mesh: Mesh, eui64: str, pskd: SecretStr, timeout_s: int) -> ThreadJoiner:
        """Have the mesh's commissioner admit ``eui64`` for ``timeout_s`` seconds, replacing it if it is listed.

        Raises:
            JoinersUnsupportedError: the mesh has no commissioner.
            CommissionerError: the commissioner refused, or the radio did not answer.
        """
        commissioner = self._commissioner(mesh)
        await commissioner.add_joiner(eui64, pskd, timeout_s)
        now = self._clock()
        record = _Record(eui64=eui64, added_at=now, expires_at=now + timeout_s)
        self._records.setdefault(mesh.id, {})[eui64] = record
        return self._view(record, "pending", None)

    async def remove(self, mesh: Mesh, eui64: str) -> bool:
        """Stop admitting ``eui64`` and take it off the list. Returns whether it was on the list.

        Raises:
            JoinersUnsupportedError: the mesh has no commissioner.
            CommissionerError: the radio did not answer.
        """
        commissioner = self._commissioner(mesh)
        await commissioner.remove_joiner(eui64)
        return self._records.get(mesh.id, {}).pop(eui64, None) is not None

    async def list(self, mesh: Mesh, registrations: Iterable[Registration]) -> ThreadJoinerList:
        """The mesh's added nodes, most recent first, each with its state, and the commissioner's state.

        Raises:
            JoinersUnsupportedError: the mesh has no commissioner.
        """
        commissioner = self._commissioner(mesh)
        state = await commissioner.state()
        now = self._clock()
        records = self._records.get(mesh.id, {})
        # Each added EUI-64's latest registration on this mesh, as (when, device id).
        latest: dict[str, tuple[float, str]] = {}
        for reg in registrations:
            key = _hex(reg.link_mac)
            if reg.mesh_id != mesh.id or reg.last_registration_at is None or key not in records:
                continue
            if key not in latest or reg.last_registration_at > latest[key][0]:
                latest[key] = (reg.last_registration_at, reg.device_id)
        joiners: list[ThreadJoiner] = []
        for eui64, record in list(records.items()):
            registered = latest.get(eui64)
            if registered is not None and registered[0] >= record.added_at:
                joiners.append(self._view(record, "joined", registered[1]))
            elif now >= record.expires_at + EXPIRED_KEPT_S:
                del records[eui64]
            elif now >= record.expires_at:
                joiners.append(self._view(record, "expired", None))
            else:
                joiners.append(self._view(record, "pending", None))
        joiners.sort(key=lambda joiner: joiner.added_at, reverse=True)
        return ThreadJoinerList(mesh=mesh.id, commissioner=state, joiners=joiners)

    @staticmethod
    def _view(record: _Record, state: ThreadJoinerState, device_id: str | None) -> ThreadJoiner:
        return ThreadJoiner(
            eui64=record.eui64,
            added_at=_dt(record.added_at),
            expires_at=_dt(record.expires_at),
            state=state,
            device_id=device_id,
        )
