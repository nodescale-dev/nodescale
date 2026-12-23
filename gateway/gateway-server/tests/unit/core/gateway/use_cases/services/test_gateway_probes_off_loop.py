# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway's status probes never hold the event loop.

Each probe blocks: a pack's status-row probe (an HTTP read, a command), an
RCP manager's Docker, systemd or ``ot-daemon`` query. They run in worker
threads, and the status reads (the status route, the health suppliers) return
what the last probe found, so a slow probe stalls neither the reads nor any
other coroutine: the mesh poll loop, the advertisement, every other request.

The tests hold every probe in its thread until the test, running on the loop,
releases it. A probe that held the loop, or a read that waited for a probe,
would keep the test from getting there until the probe gave up waiting
(``RELEASE_WAIT_S``), and a probe that gives up fails the test.
"""

from __future__ import annotations

import asyncio
import threading
from datetime import UTC, datetime
from unittest.mock import MagicMock

import pytest

from src.core.gateway.status_rows import StatusRow
from src.core.gateway.use_cases.services.gateway_service import Gateway
from src.core.shared.health import DOWN, OK, UNKNOWN

pytestmark = pytest.mark.unit

#: How long a probe waits for the test to release it. It bounds only a test that fails: the test
#: releases the probes as soon as its coroutine runs again, which takes far less than this however
#: loaded the machine, while a probe that holds the loop (or a read the test makes that waits for
#: a probe) keeps it from ever running, and the probe then gives up rather than leave the test stuck.
RELEASE_WAIT_S = 10.0


class _HeldProbes:
    """Every probe waits in whatever thread runs it until the test sets ``release``, then answers."""

    def __init__(self) -> None:
        self.started = threading.Event()
        self.release = threading.Event()
        #: Per probe, whether the test released it, rather than the probe giving up.
        self.released: list[bool] = []

    def _wait(self) -> None:
        self.started.set()
        self.released.append(self.release.wait(RELEASE_WAIT_S))

    def link(self) -> str:
        self._wait()
        return "online"

    def tunnel(self) -> str:
        self._wait()
        return "active"

    def rcp(self) -> str:
        self._wait()
        return "active"


def _link_health(status: str) -> tuple[str, str | None]:
    return (OK, None) if status == "online" else (UNKNOWN, "no_answer")


def _held_gateway(probes: _HeldProbes) -> Gateway:
    return Gateway(
        start_time=datetime.now(UTC),
        rcp_managers={"subghz": MagicMock(**{"get_status.side_effect": probes.rcp})},
        status_rows=[
            StatusRow(key="link", probe=probes.link, health_component="link", health=_link_health),
            StatusRow(key="tunnel", probe=probes.tunnel),
        ],
    )


async def _until_started(probes: _HeldProbes, refresh: asyncio.Task[None]) -> None:
    while not probes.started.is_set():
        if refresh.done():
            refresh.result()
            pytest.fail("the probe round ended without starting a probe")
        await asyncio.sleep(0.001)


async def test_a_coroutine_runs_while_the_probes_wait() -> None:
    probes = _HeldProbes()
    gateway = _held_gateway(probes)
    refresh = asyncio.create_task(gateway.refresh_probes())
    try:
        await _until_started(probes, refresh)
        # This coroutine has the loop while a probe waits: none can answer before the release.
        assert not refresh.done(), "the probes ran to the end before another coroutine got the loop"
    finally:
        probes.release.set()

    await refresh
    assert probes.released == [True, True, True]
    assert gateway.get_status(mesh_online=True)["network_status"] == {
        "link": "online",
        "mesh": "online",
        "tunnel": "active",
    }
    assert gateway.rcp_health("subghz") == (OK, None)


async def test_status_reads_answer_at_once_while_the_probes_wait() -> None:
    probes = _HeldProbes()
    gateway = _held_gateway(probes)
    refresh = asyncio.create_task(gateway.refresh_probes())
    try:
        await _until_started(probes, refresh)
        status = gateway.get_status(mesh_online=True)["network_status"]
        link, rcp = gateway.status_row_health("link"), gateway.rcp_health("subghz")
    finally:
        probes.release.set()

    # Nothing has answered yet, so every probed status is still unavailable.
    assert (status["link"], status["tunnel"]) == ("unavailable", "unavailable")
    assert link == (UNKNOWN, "no_answer")
    assert rcp == (UNKNOWN, "probe_unavailable")
    await refresh
    # The reads returned before any probe answered: none had to give up waiting.
    assert probes.released == [True, True, True]


async def test_the_probe_loop_keeps_the_last_statuses_when_a_round_fails(caplog: pytest.LogCaptureFixture) -> None:
    gateway = Gateway(
        start_time=datetime.now(UTC), rcp_managers={}, status_rows=[StatusRow("tunnel", lambda: "active")]
    )
    await gateway.refresh_probes()

    gateway.PROBE_INTERVAL_SECONDS = 0.01
    failing = MagicMock(side_effect=RuntimeError("probe bug"))
    gateway.refresh_probes = failing  # type: ignore[method-assign]
    loop = asyncio.create_task(gateway.run_probes())
    try:
        while failing.call_count < 2:
            await asyncio.sleep(0.005)
    finally:
        loop.cancel()
        with pytest.raises(asyncio.CancelledError):
            await loop
    assert gateway.get_status(mesh_online=False)["network_status"]["tunnel"] == "active"
    assert "Gateway status probes failed" in caplog.text


async def test_a_probe_that_raises_reads_unavailable(caplog: pytest.LogCaptureFixture) -> None:
    def broken() -> str:
        raise RuntimeError("probe bug")

    gateway = Gateway(start_time=datetime.now(UTC), rcp_managers={}, status_rows=[StatusRow("tunnel", broken)])
    await gateway.refresh_probes()
    assert gateway.get_status(mesh_online=True)["network_status"]["tunnel"] == "unavailable"
    assert "Status row tunnel's probe failed" in caplog.text


async def test_a_status_row_reports_its_health_under_its_component() -> None:
    def down(status: str) -> tuple[str, str | None]:
        return (DOWN, "refused") if status == "offline" else (OK, None)

    gateway = Gateway(
        start_time=datetime.now(UTC),
        rcp_managers={},
        status_rows=[StatusRow("link", lambda: "offline", health_component="link-health", health=down)],
    )
    await gateway.refresh_probes()
    assert gateway.health_rows == [("link-health", "link")]
    assert gateway.status_row_health("link") == (DOWN, "refused")


def test_without_status_rows_the_network_status_is_the_mesh() -> None:
    gateway = Gateway(start_time=datetime.now(UTC), rcp_managers={})
    assert gateway.get_status(mesh_online=True)["network_status"] == {"mesh": "online"}
    assert gateway.health_rows == []


def test_a_row_needs_its_health_component_and_mapping_together() -> None:
    with pytest.raises(ValueError, match="together"):
        StatusRow("link", lambda: "online", health_component="link-health")
