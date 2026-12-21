# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway as its Thread network's commissioner, through ``ot-daemon``'s CLI.

A new node joins with MeshCoP: the commissioner is told the node's factory
EUI-64 and its joining code (PSKd), the node proves it holds that code over a
DTLS session, and the commissioner's network hands it the network
credentials. The gateway is on the mesh already, so it is a native (on-mesh)
commissioner: ``commissioner start`` petitions the leader (the gateway itself,
most often) and the commissioner is active a moment later.

The commands, at the OpenThread commit ``deploy/openthread/Dockerfile`` pins:

* ``commissioner state``: ``disabled``, ``petitioning`` or ``active``.
* ``commissioner start``: begin petitioning. ``Already`` when it is running.
* ``commissioner joiner add <eui64> <pskd> <timeout>``: admit one node for
  ``timeout`` seconds. The daemon drops the entry itself when the window ends,
  and a short while after the node has joined.
* ``commissioner joiner remove <eui64>``: stop admitting it; ``NotFound`` when
  the daemon holds no such entry.

``commissioner joiner table`` is never sent: it prints every joining code.
The add is sent with ``redacted`` text, so the code is in no error message;
the daemon's image is built without its CLI log (``build-ot.sh``), so the line
is not in its log either.
"""

from __future__ import annotations

import asyncio
import time
from typing import TYPE_CHECKING, cast

from src.mesh.border_router.contract import CommissionerError, JoinerCommissioner
from src.mesh.border_router.ot_ctl import OtCtlError

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable

    from pydantic import SecretStr

    from src.mesh.border_router.contract import CommissionerState
    from src.mesh.border_router.ot_ctl import OtCtlClient, OtCtlResponse

#: How long the commissioner may take to become active once started. A
#: petition is one exchange with the leader, so this allows for a deep mesh.
START_TIMEOUT_S = 30.0
#: How often its state is read while it petitions.
_POLL_INTERVAL_S = 0.5

_STATES: frozenset[str] = frozenset({"disabled", "petitioning", "active"})


def _error_name(response: OtCtlResponse) -> str:
    """``InvalidState`` from ``Error 13: InvalidState``."""
    return (response.error or "").rsplit(":", 1)[-1].strip()


class OtJoinerCommissioner(JoinerCommissioner):
    """``JoinerCommissioner`` over one ``ot-daemon``'s control client.

    Args:
        ctl: The daemon's control client.
        start_timeout_s: How long ``add_joiner`` waits for the commissioner to
            become active.
        sleep, monotonic: The clock, for tests.
    """

    def __init__(
        self,
        ctl: OtCtlClient,
        *,
        start_timeout_s: float = START_TIMEOUT_S,
        sleep: Callable[[float], Awaitable[None]] = asyncio.sleep,
        monotonic: Callable[[], float] = time.monotonic,
    ) -> None:
        self._ctl = ctl
        self._start_timeout_s = start_timeout_s
        self._sleep = sleep
        self._monotonic = monotonic
        self._lock = asyncio.Lock()

    async def _run(self, command: str, *, redacted: str | None = None) -> OtCtlResponse:
        try:
            return await self._ctl.run(command, redacted=redacted)
        except OtCtlError:
            raise CommissionerError(
                "The Thread radio did not answer. Try again in a minute.", reason="unavailable"
            ) from None

    async def _read_state(self) -> str:
        response = await self._run("commissioner state")
        if _error_name(response) == "InvalidCommand":
            raise CommissionerError(
                "This gateway's Thread radio service has no commissioner. Update its openthread image.",
                reason="unsupported",
            )
        if response.error is not None or len(response.lines) != 1 or response.lines[0] not in _STATES:
            raise CommissionerError(
                "The Thread radio gave an answer this gateway does not understand. Try again in a minute.",
                reason="unavailable",
            )
        return response.lines[0]

    async def state(self) -> CommissionerState:
        try:
            state = await self._read_state()
        except CommissionerError as exc:
            return "unsupported" if exc.reason == "unsupported" else "unavailable"
        # _read_state answers only one of _STATES.
        return cast("CommissionerState", state)

    async def _ensure_active(self) -> None:
        state = await self._read_state()
        if state == "active":
            return
        if state == "disabled":
            response = await self._run("commissioner start")
            name = _error_name(response)
            if name == "InvalidState":
                raise CommissionerError(
                    "The gateway is not on a Thread network yet. Turn the radio on and wait for the network to form.",
                    reason="not_ready",
                )
            if response.error is not None and name != "Already":
                raise CommissionerError(
                    f"The Thread radio would not start its commissioner ({name}).", reason="unavailable"
                )
        deadline = self._monotonic() + self._start_timeout_s
        while (state := await self._read_state()) != "active":
            if state == "disabled" or self._monotonic() >= deadline:
                raise CommissionerError(
                    "The network's leader did not accept this gateway as its commissioner. "
                    "Another commissioner may be running; try again in a minute.",
                    reason="unavailable",
                )
            await self._sleep(_POLL_INTERVAL_S)

    async def add_joiner(self, eui64: str, pskd: SecretStr, timeout_s: int) -> None:
        async with self._lock:
            await self._ensure_active()
            response = await self._run(
                f"commissioner joiner add {eui64} {pskd.get_secret_value()} {timeout_s}",
                redacted=f"commissioner joiner add {eui64} <joining code> {timeout_s}",
            )
        name = _error_name(response)
        if name == "NoBufs":
            raise CommissionerError(
                "The commissioner holds as many nodes as it can. Remove one, or wait for one to join or expire.",
                reason="full",
            )
        if response.error is not None:
            raise CommissionerError(
                f"The Thread radio would not add the node ({name}). Try again in a minute.", reason="unavailable"
            )

    async def remove_joiner(self, eui64: str) -> None:
        async with self._lock:
            response = await self._run(f"commissioner joiner remove {eui64}")
        # NotFound: the daemon dropped it already (it joined, or its window
        # ended). InvalidState: the commissioner is not running, so it admits
        # no one. Either way the node is no longer admitted.
        if _error_name(response) == "InvalidCommand":
            raise CommissionerError(
                "This gateway's Thread radio service has no commissioner. Update its openthread image.",
                reason="unsupported",
            )
        if response.error is not None and _error_name(response) not in {"NotFound", "InvalidState"}:
            raise CommissionerError(
                f"The Thread radio would not remove the node ({_error_name(response)}).", reason="unavailable"
            )
