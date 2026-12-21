# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The OpenThread adapter — a Thread radio run by ``ot-daemon``, reached through its control socket.

The gateway's Thread radio is an RCP on a UART; ``ot-daemon`` (in the
``openthread`` container, ``deploy/openthread/``) runs the Thread stack over it
and brings up ``wpan0``, which the gateway's CoAP and UDP servers already reach
nodes through. Everything else — health, the mesh's shape, the radio's restart
and log — comes from here, over the daemon's CLI socket (``ot_ctl``).

**Reading the mesh.** Two reads, of different cost (``ot_topology`` explains the
merge):

* the gateway's own tables — ``router table``, ``child table``,
  ``neighbor table`` and its identity — on every call. A few round trips on a
  local socket.
* a *sweep* — ``meshdiag topology ip6-addrs children`` then one multicast
  ``networkdiagnostic get`` — only when a caller asks for it. It sends queries
  across the mesh and takes seconds (a network-diagnostic query always waits
  its full 5 s), so it is single-flight: callers that arrive while one runs
  share its result instead of starting another.

``get_topology("passive")`` never sweeps. ``"active"`` always does.
``"cached"`` — and the parent-pointer view rollout depth and the map read — reuses the
last sweep while it is younger than ``sweep_max_age_s``, and takes one when it
is not. ``"background"`` never waits: it starts the sweep ``"cached"`` would
take and answers with the last one, and while a sweep holds the daemon's one
session it uses the gateway's tables as last read (no older than that sweep's
start) instead of queueing behind it. A screen that polls sees the new sweep on
its next read.

The mesh's reads never touch the active dataset: the mesh-local prefix they
need is the ``/64`` of the gateway's own ML-EID. The network key enters this
process only when an owner asks for the join string (``join_dataset``): read
from the daemon for that one answer, never cached, never logged.

**Admitting a node.** The gateway is also the network's on-mesh commissioner
(``ot_commissioner``): an operator gives a new node's EUI-64 and joining code,
and the node joins over MeshCoP without the network key ever leaving the mesh.

**The radio.** Health is the Thread role (``state``): attached is up, detached
or disabled is down. A restart is chosen the way wsbrd's is: where the gateway
runs as a container beside the radio's (the deployment), the ``openthread``
container is restarted — its entrypoint pulses the RCP's reset line and
``ot-daemon`` resumes the stored network; on bare metal the reset line is
pulsed by the host helper and ``ot-daemon`` restores the RCP in place.
"""

from __future__ import annotations

import asyncio
import contextlib
import ipaddress
import logging
import time
from typing import TYPE_CHECKING, Any, ClassVar

from src.core.shared.clock import now
from src.mesh.border_router.contract import (
    BorderRouterAdapter,
    BorderRouterKind,
    Capabilities,
    JoinDatasetUnavailableError,
    MeshGraph,
)
from src.mesh.border_router.graph_client import GraphTopologyClient
from src.mesh.border_router.ot_commissioner import OtJoinerCommissioner
from src.mesh.border_router.ot_ctl import (
    DEFAULT_OT_CTL_SOCKET,
    OtCtlBusyError,
    OtCtlClient,
    OtCtlCommandError,
    OtCtlError,
    OtCtlUnavailableError,
)
from src.mesh.border_router.ot_parsers import (
    OtParseError,
    parse_child_table,
    parse_dataset_tlvs,
    parse_hex64,
    parse_ipaddrs,
    parse_meshdiag_topology,
    parse_neighbor_table,
    parse_netdiag,
    parse_rloc16,
    parse_router_table,
    parse_state,
)
from src.mesh.border_router.ot_topology import LocalView, SweepView, build_mesh_graph
from src.mesh.coap_rpc import THREAD_TIMING

if TYPE_CHECKING:
    from collections.abc import Callable, Iterable, Sequence

    from src.core.gateway.ports import RCPLogSourcePort, RCPManagerPort
    from src.mesh.border_router.contract import JoinerCommissioner, TopologyMode
    from src.mesh.border_router.node_reports import NodeUplinkReport
    from src.mesh.topology_client import TopologyClient

log = logging.getLogger(__name__)

#: Thread routers form a mesh, so the whole graph needs every router asked; an
#: uplink is derived, not a ranked parent; the diagnostics carry per-link
#: quality for links the gateway is not on; Thread has no PAN- or DODAG-version
#: verbs; a partition holds at most 32 routers; otbr-agent does not log radio
#: faults in wsbrd's ``rcp error NAME`` form; a Thread mesh polls with Thread's
#: timing; its nodes register with their EUI-64s.
OPENTHREAD_CAPABILITIES = Capabilities(
    technology="thread",
    passive_full_topology=False,
    has_parent_hierarchy=False,
    mesh_wide_link_metrics=True,
    refresh_operations=(),
    max_routing_nodes=32,
    logs_rcp_faults=False,
    timing=THREAD_TIMING,
    ids_are_eui64=True,
)

#: The radio service's container name in ``deploy/openthread/compose.thread.yml``.
DEFAULT_CONTAINER = "openthread"
#: The Thread interface ot-daemon brings up (``OT_INTERFACE`` in ``deploy/openthread/entrypoint.sh``).
DEFAULT_INTERFACE = "wpan0"
#: The fixed gateway address the radio service pins on that interface (``OT_GATEWAY_ADDRESS``).
DEFAULT_GATEWAY_ADDRESS = "fdde:ad00:beef::1"
#: The RCP reset helper the openthread image installs (``deploy/openthread/rcp-reset.sh``).
DEFAULT_RCP_RESET_COMMAND: tuple[str, ...] = ("/usr/local/bin/rcp-reset.sh",)
#: How old a sweep may be before ``cached`` takes a new one.
DEFAULT_SWEEP_MAX_AGE_S = 300.0

#: ``meshdiag`` waits on each router in turn; a router that does not answer
#: costs its own timeout. Generous, so a large mesh is not cut short here.
_MESHDIAG_TIMEOUT_S = 60.0
#: A network-diagnostic query always waits 5 s for answers before ending.
_NETDIAG_TIMEOUT_S = 15.0
#: TLVs: 0 extended address, 1 RLOC16, 8 IPv6 addresses, 23 EUI-64, 37 enhanced route.
_NETDIAG_COMMAND = "networkdiagnostic get ff03::1 0 1 8 23 37"
_MESHDIAG_COMMAND = "meshdiag topology ip6-addrs children"
_MESHDIAG_TIMEOUT_ERROR = "ResponseTimeout"

#: Thread roles that mean the gateway is on a Thread network.
_ATTACHED = frozenset({"leader", "router", "child"})


def _empty_graph() -> MeshGraph:
    """What a read that got nothing returns: nothing, and not complete."""
    return MeshGraph(nodes=(), edges=(), as_of=now(), complete=False, border_router_key=None)


#: How long a ``background`` read waits for the daemon's session before using
#: the tables it last read: long enough for another quick command, far short of
#: a sweep's network diagnostic. While this mesh's own sweep runs it does not try.
_BACKGROUND_LOCK_TIMEOUT_S = 0.25


def _log_background_sweep(task: asyncio.Task[SweepView | None]) -> None:
    """A sweep nobody awaits: report its failure, as ``graph`` does for one it waits on."""
    if task.cancelled():
        return
    exc = task.exception()
    if exc is not None:
        log.warning("OpenThread background sweep failed, keeping the last one: %s", exc)


class OpenThreadMesh:
    """The mesh as the daemon reports it: local reads, sweeps, and the merge.

    Shared by the adapter and its topology client, so both views come from the
    same sweep. ``node_reports`` gives the uplinks the nodes last reported
    themselves (``node_reports.NodeUplinkReport``), read afresh for every graph.
    """

    def __init__(
        self,
        ctl: OtCtlClient,
        *,
        sweep_max_age_s: float = DEFAULT_SWEEP_MAX_AGE_S,
        monotonic: Callable[[], float] = time.monotonic,
        node_reports: Callable[[], Iterable[NodeUplinkReport]] = tuple,
    ) -> None:
        self.ctl = ctl
        self._node_reports = node_reports
        self._sweep_max_age_s = sweep_max_age_s
        self._monotonic = monotonic
        self._last_sweep: SweepView | None = None
        self._last_local: LocalView | None = None
        self._last_attempt_at: float | None = None
        self._sweep_task: asyncio.Task[SweepView | None] | None = None

    async def _lines(self, command: str, timeout: float = 5.0, lock_timeout: float | None = None) -> tuple[str, ...]:
        return (await self.ctl.run(command, timeout=timeout, lock_timeout=lock_timeout)).raise_for_error().lines

    async def read_local(self, *, lock_timeout: float | None = None) -> LocalView:
        """The gateway's own identity and tables. Raises ``OtCtlError`` / ``OtParseError``.

        ``lock_timeout`` bounds the wait for the daemon's session at each
        command (``OtCtlBusyError`` past it); ``None`` waits out a sweep.
        """

        async def lines(command: str) -> tuple[str, ...]:
            return await self._lines(command, lock_timeout=lock_timeout)

        rloc16 = parse_rloc16(await lines("rloc16"))
        ext_addr = parse_hex64(await lines("extaddr"), "extaddr")
        try:
            eui64: str | None = parse_hex64(await lines("eui64"), "eui64")
        except OtCtlBusyError:
            raise
        except (OtCtlError, OtParseError):
            eui64 = None
        (ml_eid,) = parse_ipaddrs(await lines("ipaddr mleid"))
        prefix = ipaddress.IPv6Network(f"{ml_eid}/64", strict=False)
        local = LocalView(
            rloc16=rloc16,
            ext_addr=ext_addr,
            eui64=eui64,
            ml_eid=str(ipaddress.IPv6Address(ml_eid)),
            mesh_local_prefix=str(prefix),
            routers=tuple(parse_router_table(await lines("router table"))),
            children=tuple(parse_child_table(await lines("child table"))),
            neighbors=tuple(parse_neighbor_table(await lines("neighbor table"))),
            observed_at=now(),
        )
        self._last_local = local
        return local

    async def _run_sweep(self) -> SweepView | None:
        """One sweep. ``None`` when meshdiag failed outright (the last sweep stands).

        The attempt is timed whether or not it succeeds, so a mesh that cannot
        be swept (a detached gateway) is retried once per ``sweep_max_age_s``,
        not on every cached read.
        """
        try:
            return await self._sweep_once()
        finally:
            self._last_attempt_at = self._monotonic()

    async def _sweep_once(self) -> SweepView | None:
        response = await self.ctl.run(_MESHDIAG_COMMAND, timeout=_MESHDIAG_TIMEOUT_S)
        timed_out = response.error is not None and _MESHDIAG_TIMEOUT_ERROR in response.error
        if response.error is not None and not timed_out:
            log.warning("OpenThread meshdiag failed: %s", response.error)
            return None
        routers = tuple(parse_meshdiag_topology(response.lines))
        diag = await self.ctl.run(_NETDIAG_COMMAND, timeout=_NETDIAG_TIMEOUT_S)
        if diag.error is not None:
            log.warning("OpenThread network diagnostic failed: %s", diag.error)
        sweep = SweepView(
            routers=routers,
            diagnostics=tuple(parse_netdiag(diag.lines)),
            observed_at=now(),
            timed_out=timed_out,
        )
        self._last_sweep = sweep
        return sweep

    async def sweep(self) -> SweepView | None:
        """Take a sweep, or join the one already running.

        ``None`` when the sweep failed outright or was abandoned by ``stop``. A
        caller that is itself cancelled still sees its own cancellation; the
        shared sweep carries on for the others.
        """
        if self._sweep_task is None or self._sweep_task.done():
            self._sweep_task = asyncio.ensure_future(self._run_sweep())
        task = self._sweep_task
        try:
            return await asyncio.shield(task)
        except asyncio.CancelledError:
            current = asyncio.current_task()
            if task.cancelled() and (current is None or not current.cancelling()):
                return None
            raise

    def _sweep_is_fresh(self) -> bool:
        return self._last_attempt_at is not None and self._monotonic() - self._last_attempt_at < self._sweep_max_age_s

    def _start_sweep(self) -> None:
        """Start a sweep, or leave the running one, without waiting for it."""
        if self._sweep_task is not None and not self._sweep_task.done():
            return
        self._sweep_task = asyncio.ensure_future(self._run_sweep())
        self._sweep_task.add_done_callback(_log_background_sweep)

    async def _graph_now(self) -> MeshGraph | None:
        """``background``: the gateway's tables (as last read, while a sweep holds the session) and the last sweep."""
        sweeping = self._sweep_task is not None and not self._sweep_task.done()
        try:
            local: LocalView | None = (
                self._last_local
                if sweeping and self._last_local is not None
                else await self.read_local(lock_timeout=_BACKGROUND_LOCK_TIMEOUT_S)
            )
        except OtCtlBusyError:
            local = self._last_local
        except (OtCtlError, OtParseError, ValueError) as exc:
            log.warning("OpenThread topology unavailable: %s", exc)
            local = None
        if not self._sweep_is_fresh():
            self._start_sweep()
        return build_mesh_graph(local, self._last_sweep, self._node_reports()) if local is not None else None

    async def graph(self, mode: TopologyMode) -> MeshGraph | None:
        """The graph, no staler than ``mode`` allows; ``None`` when the daemon cannot be read."""
        if mode == "background":
            return await self._graph_now()
        if mode == "active" or (mode == "cached" and not self._sweep_is_fresh()):
            try:
                await self.sweep()
            except (OtCtlError, OtParseError) as exc:
                log.warning("OpenThread sweep failed, using the last one: %s", exc)
        try:
            return build_mesh_graph(await self.read_local(), self._last_sweep, self._node_reports())
        except (OtCtlError, OtParseError, ValueError) as exc:
            log.warning("OpenThread topology unavailable: %s", exc)
            return None

    async def stop(self) -> None:
        """Cancel a sweep in flight; the daemon finishes its command on its own."""
        task, self._sweep_task = self._sweep_task, None
        if task is not None and not task.done():
            task.cancel()
            with contextlib.suppress(asyncio.CancelledError, OtCtlError):
                await task


class OpenThreadRCPManager:
    """``RCPManagerPort`` for an ``ot-daemon`` radio.

    Args:
        ctl: The daemon's control client, for ``get_status``.
        restart_container: Restarts the radio's container, or ``None`` on bare
            metal.
        reset_command: The host command that pulses the RCP reset line, used
            when there is no container.
    """

    #: A status probe runs on the caller's thread; it must not wait long.
    _STATUS_LOCK_TIMEOUT_S = 0.05
    _STATUS_TIMEOUT_S = 1.0
    _RESET_TIMEOUT_S = 10.0

    def __init__(
        self,
        ctl: OtCtlClient,
        *,
        restart_container: RCPManagerPort | None,
        reset_command: Sequence[str] = DEFAULT_RCP_RESET_COMMAND,
    ) -> None:
        self._ctl = ctl
        self._container = restart_container
        self._reset_command = tuple(reset_command)
        self._reset_lock = asyncio.Lock()
        self._last_status: str | None = None

    def get_status(self) -> str:
        """``active`` while attached to a Thread network, ``inactive`` when not, ``unavailable`` if unknown.

        A daemon that is not there (no socket, refused) is ``inactive``: the
        radio service is down. A daemon too busy to answer promptly (a sweep
        holds its one session) reports the last status seen.
        """
        try:
            response = self._ctl.run_sync(
                "state", timeout=self._STATUS_TIMEOUT_S, lock_timeout=self._STATUS_LOCK_TIMEOUT_S
            )
            role = parse_state(response.raise_for_error().lines)
        except OtCtlBusyError:
            return self._last_status or "unavailable"
        except OtCtlUnavailableError:
            status = "inactive"
        except (OtCtlError, OtParseError) as exc:
            log.debug("OpenThread state unavailable: %s", exc)
            status = "unavailable"
        else:
            status = "active" if role in _ATTACHED else "inactive"
        self._last_status = status
        return status

    async def reset_rcp(self) -> dict[str, Any]:
        """Restart the radio: its container where there is one, else pulse the RCP reset line."""
        if self._container is not None:
            return await self._container.reset_rcp()
        if self._reset_lock.locked():
            return {
                "step": "rejected",
                "status": "failed",
                "error": "RCP reset already in progress. Please wait for current operation to complete.",
                "service_status": "unknown",
            }
        async with self._reset_lock:
            return await self._pulse_reset_line()

    async def _pulse_reset_line(self) -> dict[str, Any]:
        started = time.monotonic()
        try:
            proc = await asyncio.create_subprocess_exec(
                *self._reset_command, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT
            )
            output, _ = await asyncio.wait_for(proc.communicate(), self._RESET_TIMEOUT_S)
        except (OSError, TimeoutError) as exc:
            return {"step": "reset_line", "status": "failed", "error": str(exc), "service_status": "unknown"}
        if proc.returncode != 0:
            return {
                "step": "reset_line",
                "status": "failed",
                "error": output.decode(errors="replace").strip() or f"exit {proc.returncode}",
                "service_status": "unknown",
            }
        return {
            "step": "complete",
            "status": "success",
            "service_status": await asyncio.to_thread(self.get_status),
            "duration": f"{time.monotonic() - started:.1f}s",
        }

    async def reset_rcp_destructive(self) -> dict[str, Any]:
        """Not offered: wiping a Thread network's credentials is not an RCP reset."""
        raise NotImplementedError(
            "OpenThread has no destructive RCP reset; a restart keeps the stored network, "
            "and forming a new one is an operator's decision made in the radio container"
        )


class OpenThreadBorderRouterAdapter(BorderRouterAdapter):
    """``ot-daemon`` over its control socket: health, the mesh's shape, and the radio's restart and log.

    Args:
        ctl_socket: The daemon's control socket.
        container_name: The radio service's container.
        rcp_reset_command: The host command that pulses the RCP reset line.
        gateway_address: The fixed address the radio service pins on the
            Thread interface; the advertisement is sent from it.
        ctl: A control client to use instead of one on ``ctl_socket`` (tests).
        sweep_max_age_s: How old a sweep may be before ``cached`` takes a new one.
        node_reports: The uplinks the nodes last reported themselves, merged
            into every graph (see ``ot_topology``).
    """

    kind: ClassVar[BorderRouterKind] = "openthread"

    def __init__(
        self,
        *,
        ctl_socket: str = DEFAULT_OT_CTL_SOCKET,
        container_name: str = DEFAULT_CONTAINER,
        rcp_reset_command: Sequence[str] = DEFAULT_RCP_RESET_COMMAND,
        gateway_address: str = DEFAULT_GATEWAY_ADDRESS,
        ctl: OtCtlClient | None = None,
        sweep_max_age_s: float = DEFAULT_SWEEP_MAX_AGE_S,
        node_reports: Callable[[], Iterable[NodeUplinkReport]] = tuple,
    ) -> None:
        self._ctl = ctl if ctl is not None else OtCtlClient(ctl_socket)
        self._mesh = OpenThreadMesh(self._ctl, sweep_max_age_s=sweep_max_age_s, node_reports=node_reports)
        self._commissioner = OtJoinerCommissioner(self._ctl)
        self._topology = GraphTopologyClient(self.get_topology, on_close=self._close_session)
        self._container_name = container_name
        self._rcp_reset_command = tuple(rcp_reset_command)
        self._gateway_address = gateway_address

    @property
    def capabilities(self) -> Capabilities:
        return OPENTHREAD_CAPABILITIES

    @property
    def interface(self) -> str:
        return DEFAULT_INTERFACE

    @property
    def advertise_source(self) -> str:
        return self._gateway_address

    @property
    def topology_client(self) -> TopologyClient:
        return self._topology

    async def get_topology(self, mode: TopologyMode = "cached") -> MeshGraph:
        """The mesh graph; ``passive`` reads only the gateway's tables, ``active`` sweeps the mesh."""
        graph = await self._mesh.graph(mode)
        return graph if graph is not None else _empty_graph()

    async def join_dataset(self) -> str:
        """The active dataset as hex (``dataset active -x``): what a node joins with, the network key in it.

        Read from the daemon on every call and returned, never kept. The errors
        it raises name what failed, never the output.
        """
        try:
            response = await self._ctl.run("dataset active -x")
            return parse_dataset_tlvs(response.raise_for_error().lines)
        except OtCtlCommandError:
            raise JoinDatasetUnavailableError(
                "The Thread network has no active dataset yet. Turn the radio on and wait for the network to form.",
                retryable=False,
            ) from None
        except (OtCtlError, OtParseError):
            raise JoinDatasetUnavailableError(
                "The Thread radio did not answer. Try again in a minute.", retryable=True
            ) from None

    @property
    def joiner_commissioner(self) -> JoinerCommissioner:
        """The gateway as the network's on-mesh commissioner (``ot_commissioner``)."""
        return self._commissioner

    def create_rcp_manager(self, force_container: bool | None = None) -> RCPManagerPort:
        from src.infrastructure.rcp.factory import is_running_in_docker

        use_container = force_container if force_container is not None else is_running_in_docker()
        container: RCPManagerPort | None = None
        if use_container:
            from src.infrastructure.rcp.docker_rcp import RCPManagerContainer

            container = RCPManagerContainer(container_name=self._container_name)
        return OpenThreadRCPManager(self._ctl, restart_container=container, reset_command=self._rcp_reset_command)

    def create_rcp_log_source(self, *, since_unix_s: int | None = None) -> RCPLogSourcePort:
        from src.infrastructure.rcp.factory import is_running_in_docker

        if is_running_in_docker():
            from src.infrastructure.rcp.docker_log_source import DockerProxyRCPLogSource

            return DockerProxyRCPLogSource(container_name=self._container_name, since_unix_s=since_unix_s)
        from src.infrastructure.rcp.log_source import SystemdJournalRCPLogSource

        return SystemdJournalRCPLogSource()

    async def _close_session(self) -> None:
        """The topology client's close: stop a sweep in flight, then end the control session.

        A cancelled sweep's command still holds the session in its worker
        thread until the daemon answers or it times out, so the close waits
        for it in a thread of its own.
        """
        await self._mesh.stop()
        await asyncio.to_thread(self._ctl.close)

    async def close(self) -> None:
        """Stop a sweep in flight. The control session belongs to the topology client's close."""
        await self._mesh.stop()
