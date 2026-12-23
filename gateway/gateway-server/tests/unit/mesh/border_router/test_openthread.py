# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The OpenThread adapter against a fake ot-daemon (``ot_fake``), through the real parsers."""

from __future__ import annotations

import asyncio
import sys
import threading
from datetime import UTC, datetime
from typing import Any
from unittest.mock import AsyncMock, patch

import pytest

from src.mesh.border_router.contract import JoinDatasetUnavailableError
from src.mesh.border_router.node_reports import NodeUplinkReport
from src.mesh.border_router.openthread import (
    OPENTHREAD_CAPABILITIES,
    OpenThreadBorderRouterAdapter,
    OpenThreadRCPManager,
)
from src.mesh.border_router.ot_ctl import OtCtlClient
from tests._off_loop import Held

from .ot_fake import (
    DATASET_TLVS,
    GATEWAY_EUI64,
    GATEWAY_MLEID,
    FakeDaemonSession,
    FakeOtMesh,
    eui64,
    ext_addr,
    ml_eid,
    unreachable,
)

pytestmark = pytest.mark.unit

SWEEP_COMMANDS = {"meshdiag topology ip6-addrs children", "networkdiagnostic get ff03::1 0 1 8 23 37"}


class Clock:
    def __init__(self) -> None:
        self.t = 1000.0

    def __call__(self) -> float:
        return self.t


def adapter_for(mesh: FakeOtMesh | None, *, clock: Clock | None = None) -> OpenThreadBorderRouterAdapter:
    ctl = OtCtlClient("fake", connect=(lambda: FakeDaemonSession(mesh)) if mesh is not None else unreachable)
    adapter = OpenThreadBorderRouterAdapter(ctl=ctl)
    if clock is not None:
        adapter._mesh._monotonic = clock
    return adapter


def sweeps(mesh: FakeOtMesh) -> int:
    return sum(1 for c in mesh.log if c.startswith("meshdiag"))


async def background_sweep(adapter: OpenThreadBorderRouterAdapter) -> None:
    """Wait out the sweep a ``background`` read started."""
    task = adapter._mesh._sweep_task
    assert task is not None
    await task


def test_capabilities() -> None:
    caps = adapter_for(FakeOtMesh(4)).capabilities
    assert caps is OPENTHREAD_CAPABILITIES
    assert (caps.technology, caps.passive_full_topology, caps.has_parent_hierarchy) == ("thread", False, False)
    assert (caps.mesh_wide_link_metrics, caps.refresh_operations, caps.max_routing_nodes) == (True, (), 32)
    assert adapter_for(FakeOtMesh(4)).network_refresh is None


# -- topology ----------------------------------------------------------------


async def test_passive_reads_only_the_gateways_tables() -> None:
    mesh = FakeOtMesh(20)
    graph = await adapter_for(mesh).get_topology("passive")
    assert not SWEEP_COMMANDS & set(mesh.log)
    assert graph.complete is False
    assert graph.border_router_key == GATEWAY_EUI64
    # Its neighbourhood: every router (the router table lists them all), and its own children.
    assert sum(1 for n in graph.nodes if n.role == "router") == 5


async def test_active_sweeps_and_keys_everything_by_eui64() -> None:
    mesh = FakeOtMesh(20)
    graph = await adapter_for(mesh).get_topology("active")
    assert set(mesh.log) >= SWEEP_COMMANDS
    assert len(graph.nodes) == 21
    assert graph.complete is True
    assert all(n.eui64 == n.key for n in graph.nodes)
    edges = {(e.src, e.dst, e.kind) for e in graph.edges}
    # Router 3 hears router 1, not the gateway; router 1 hears the gateway.
    assert (eui64(3), eui64(1), "route") in edges
    assert (eui64(1), GATEWAY_EUI64, "route") in edges


async def test_cached_sweeps_once_then_reuses_it_until_it_is_old() -> None:
    mesh, clock = FakeOtMesh(8), Clock()
    adapter = adapter_for(mesh, clock=clock)
    await adapter.get_topology("cached")
    await adapter.get_topology("cached")
    assert sweeps(mesh) == 1
    clock.t += 301
    await adapter.get_topology("cached")
    assert sweeps(mesh) == 2


async def test_concurrent_sweeps_share_one() -> None:
    gate = threading.Event()
    mesh = FakeOtMesh(8, meshdiag_gate=gate)
    adapter = adapter_for(mesh)
    first = asyncio.create_task(adapter.get_topology("active"))
    second = asyncio.create_task(adapter.get_topology("active"))
    await asyncio.sleep(0.05)
    gate.set()
    graphs = await asyncio.gather(first, second)
    assert sweeps(mesh) == 1
    assert [g.complete for g in graphs] == [True, True]


async def test_background_answers_at_once_and_the_next_read_has_the_sweep() -> None:
    gate = threading.Event()
    mesh = FakeOtMesh(20, meshdiag_gate=gate)
    adapter = adapter_for(mesh)
    first = await asyncio.wait_for(adapter.get_topology("background"), timeout=1)
    assert first.complete is False
    assert first.border_router_key == GATEWAY_EUI64
    gate.set()
    await background_sweep(adapter)
    second = await adapter.get_topology("background")
    assert (second.complete, len(second.nodes)) == (True, 21)
    assert sweeps(mesh) == 1


async def test_background_does_not_queue_behind_a_sweep_holding_the_session() -> None:
    gate = threading.Event()
    mesh = FakeOtMesh(20, meshdiag_gate=gate)
    adapter = adapter_for(mesh)
    await adapter.get_topology("background")  # reads the tables, starts the sweep
    try:
        # The sweep holds the daemon's one session: the tables as last read stand in.
        during = await asyncio.wait_for(adapter.get_topology("background"), timeout=2)
    finally:
        gate.set()
    assert during.border_router_key == GATEWAY_EUI64
    assert sum(1 for n in during.nodes if n.role == "router") == 5
    await background_sweep(adapter)
    assert sweeps(mesh) == 1


async def test_a_router_that_does_not_answer_makes_the_graph_incomplete() -> None:
    mesh = FakeOtMesh(20, silent_routers=frozenset({5}))
    graph = await adapter_for(mesh).get_topology("active")
    assert graph.complete is False
    assert graph.unreachable == (eui64(5),)


async def test_a_failed_sweep_keeps_the_local_view_and_is_not_retried_on_every_read() -> None:
    mesh, clock = FakeOtMesh(8, meshdiag_error="Error 13: InvalidState"), Clock()
    adapter = adapter_for(mesh, clock=clock)
    graph = await adapter.get_topology("cached")
    assert graph.border_router_key == GATEWAY_EUI64
    assert graph.complete is False
    await adapter.get_topology("cached")
    assert sweeps(mesh) == 1


async def test_a_daemon_that_is_not_running_gives_an_empty_graph() -> None:
    adapter = adapter_for(None)
    graph = await adapter.get_topology("active")
    assert (graph.nodes, graph.complete) == ((), False)
    assert await adapter.topology_client.get_routing_graph() == []


async def test_the_parent_pointer_view_names_nodes_by_ml_eid() -> None:
    entries = await adapter_for(FakeOtMesh(20)).topology_client.get_routing_graph()
    parents = {e.node_ipv6: e.parent_ipv6_addrs for e in entries}
    assert parents[GATEWAY_MLEID] == []
    assert parents[ml_eid(3)] == [ml_eid(1)]
    assert parents[ml_eid(1)] == [GATEWAY_MLEID]
    assert sum(1 for e in entries if not e.parent_ipv6_addrs) == 1


async def test_a_nodes_own_report_names_its_uplink_without_a_sweep() -> None:
    """A child of another router is invisible to the gateway's tables until it reports."""
    mesh = FakeOtMesh(4)  # router 1 (0x0400); child 101 (0x0401) hangs off it
    report = NodeUplinkReport(
        eui64=eui64(101),
        rloc16=0x0401,
        ext_addr=ext_addr(101),
        role="child",
        up_rloc16=0x0400,
        up_ext_addr=ext_addr(1),
        path_cost=2,
        rssi_dbm=-50.0,
        link_margin_db=45.0,
        observed_at=datetime.now(UTC),
    )
    ctl = OtCtlClient("fake", connect=lambda: FakeDaemonSession(mesh))
    graph = await OpenThreadBorderRouterAdapter(ctl=ctl, node_reports=lambda: [report]).get_topology("passive")
    assert not SWEEP_COMMANDS & set(mesh.log)
    (edge,) = [e for e in graph.edges if e.src == eui64(101)]
    assert (edge.kind, edge.source, edge.link_margin_db, edge.rssi_dbm) == ("parent", "node_reported", 45.0, -50.0)


async def test_the_network_key_is_never_read() -> None:
    mesh = FakeOtMesh(8)
    adapter = adapter_for(mesh)
    for mode in ("passive", "cached", "active", "background"):
        await adapter.get_topology(mode)  # type: ignore[arg-type]
    adapter.create_rcp_manager(force_container=False).get_status()
    assert not [c for c in mesh.log if "dataset" in c or "networkkey" in c or "pskc" in c]


async def test_close_stops_a_sweep_in_flight() -> None:
    gate = threading.Event()
    adapter = adapter_for(FakeOtMesh(8, meshdiag_gate=gate))
    task = asyncio.create_task(adapter.get_topology("active"))
    await asyncio.sleep(0.05)
    await adapter.close()
    gate.set()
    graph = await task
    assert graph.border_router_key == GATEWAY_EUI64
    await adapter.topology_client.close()


async def test_closing_the_session_waits_for_a_command_in_flight_off_the_event_loop(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """A cancelled sweep's meshdiag holds the session in its thread; the close must not hold the loop meanwhile."""
    gate = threading.Event()
    mesh = FakeOtMesh(8, meshdiag_gate=gate)
    adapter = adapter_for(mesh)
    close = Held(adapter._ctl.close)
    monkeypatch.setattr(adapter._ctl, "close", close)
    sweep = asyncio.create_task(adapter.get_topology("active"))
    closing: asyncio.Task[None] | None = None
    try:
        while sweeps(mesh) == 0:  # then the sweep's meshdiag holds the session until the gate opens
            if sweep.done():
                pytest.fail("the sweep ended before it sent its meshdiag")
            await asyncio.sleep(0.001)
        closing = asyncio.create_task(adapter.topology_client.close())
        while not close.on_loop:  # until the close has been called, to wait for the session
            if closing.done():
                pytest.fail("the topology client's close finished without closing the session")
            await asyncio.sleep(0.001)
        assert not closing.done(), "the close held the event loop until the command in flight finished"
    finally:
        gate.set()
    if closing is not None:
        await closing
    await sweep
    assert close.on_loop == [False]
    assert close.loop_ran == [True]


# -- the radio ---------------------------------------------------------------


@pytest.mark.parametrize(
    ("state", "status"),
    [
        ("leader", "active"),
        ("router", "active"),
        ("child", "active"),
        ("detached", "inactive"),
        ("disabled", "inactive"),
    ],
)
def test_status_is_the_thread_role(state: str, status: str) -> None:
    manager = adapter_for(FakeOtMesh(1, state=state)).create_rcp_manager(force_container=False)
    assert manager.get_status() == status


def test_a_daemon_that_is_not_running_is_inactive() -> None:
    assert adapter_for(None).create_rcp_manager(force_container=False).get_status() == "inactive"


def test_a_busy_daemon_reports_the_last_status_seen() -> None:
    adapter = adapter_for(FakeOtMesh(1))
    manager = adapter.create_rcp_manager(force_container=False)
    assert manager.get_status() == "active"
    with adapter._ctl._lock:
        assert manager.get_status() == "active"
    fresh = adapter.create_rcp_manager(force_container=False)
    with adapter._ctl._lock:
        assert fresh.get_status() == "unavailable"


async def test_in_a_container_a_reset_restarts_the_radio_container() -> None:
    with patch("src.infrastructure.rcp.docker_rcp.RCPManagerContainer") as container_cls:
        container = container_cls.return_value
        container.reset_rcp = AsyncMock(return_value={"status": "success"})
        manager = adapter_for(FakeOtMesh(1)).create_rcp_manager(force_container=True)
        assert (await manager.reset_rcp())["status"] == "success"
    container_cls.assert_called_once_with(container_name="openthread")


async def test_on_bare_metal_a_reset_pulses_the_reset_line() -> None:
    ok = OpenThreadRCPManager(
        OtCtlClient("fake", connect=lambda: FakeDaemonSession(FakeOtMesh(1))),
        restart_container=None,
        reset_command=(sys.executable, "-c", "pass"),
    )
    result = await ok.reset_rcp()
    assert (result["status"], result["service_status"]) == ("success", "active")
    failing = OpenThreadRCPManager(
        OtCtlClient("fake", connect=unreachable),
        restart_container=None,
        reset_command=(sys.executable, "-c", "import sys; print('no gpiochip'); sys.exit(1)"),
    )
    result = await failing.reset_rcp()
    assert (result["status"], result["error"]) == ("failed", "no gpiochip")


async def test_a_reset_line_that_is_missing_fails_without_raising() -> None:
    manager = OpenThreadRCPManager(
        OtCtlClient("fake", connect=unreachable), restart_container=None, reset_command=("/nonexistent/rcp-reset",)
    )
    assert (await manager.reset_rcp())["status"] == "failed"


async def test_there_is_no_destructive_reset() -> None:
    for force in (True, False):
        with pytest.raises(NotImplementedError):
            await adapter_for(FakeOtMesh(1)).create_rcp_manager(force_container=force).reset_rcp_destructive()


def test_the_log_comes_from_the_radio_container() -> None:
    with patch("src.infrastructure.rcp.factory._is_running_in_docker", return_value=True):
        source: Any = adapter_for(FakeOtMesh(1)).create_rcp_log_source(since_unix_s=123)
    assert (source._container_name, source._since_unix_s) == ("openthread", 123)


def test_the_rcp_manager_follows_docker_detection() -> None:
    with (
        patch("src.infrastructure.rcp.factory._is_running_in_docker", return_value=True),
        patch("src.infrastructure.rcp.docker_rcp.RCPManagerContainer") as container_cls,
    ):
        adapter_for(FakeOtMesh(1)).create_rcp_manager()
    container_cls.assert_called_once_with(container_name="openthread")
    with (
        patch("src.infrastructure.rcp.factory._is_running_in_docker", return_value=False),
        patch("src.infrastructure.rcp.docker_rcp.RCPManagerContainer") as container_cls,
    ):
        adapter_for(FakeOtMesh(1)).create_rcp_manager()
    container_cls.assert_not_called()


# -- the join string ----------------------------------------------------------


async def test_join_dataset_is_read_from_the_daemon_on_every_call() -> None:
    mesh = FakeOtMesh(size=2)
    adapter = adapter_for(mesh)
    assert await adapter.join_dataset() == DATASET_TLVS
    assert await adapter.join_dataset() == DATASET_TLVS
    assert mesh.log.count("dataset active -x") == 2


async def test_no_active_dataset_is_not_retryable() -> None:
    adapter = adapter_for(FakeOtMesh(size=2, dataset_tlvs=None))
    with pytest.raises(JoinDatasetUnavailableError) as raised:
        await adapter.join_dataset()
    assert not raised.value.retryable


async def test_a_daemon_that_is_not_there_is_retryable() -> None:
    with pytest.raises(JoinDatasetUnavailableError) as raised:
        await adapter_for(None).join_dataset()
    assert raised.value.retryable


async def test_the_join_dataset_reaches_no_log_line(caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level("DEBUG")
    await adapter_for(FakeOtMesh(size=2)).join_dataset()
    assert DATASET_TLVS not in caplog.text
