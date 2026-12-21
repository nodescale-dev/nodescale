# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The border-router adapter contract — what any mesh border router owes the gateway.

The gateway talks to its nodes over plain IPv6/UDP/CoAP, and that data path is
already stack-neutral: the CoAP and UDP6 servers bind ``::`` and route by the
address a node registered from. What differs between border routers is the
*control and metadata plane* — how the gateway reads the mesh's shape, restarts
the radio, tails its log, and repairs routing. This module names that plane once,
so each stack (``wsbrd`` for Wi-SUN, OpenThread's ``ot-daemon`` for
Thread) plugs in by implementing one class instead of four scattered ones.

An adapter bundles:

* ``capabilities`` — what this stack can and cannot tell the gateway. The web
  reads it to decide, for example, whether a mesh depth is exact, instead of
  branching on the stack's name.
* ``topology_client`` — the parent-pointer view (``TopologyEntry``) that the
  site-map overlay and the depth-ordered firmware rollout read. Every adapter
  derives it from its own graph with ``parent_view`` (served by
  ``graph_client.GraphTopologyClient``), so a stack whose routers form a mesh
  rather than a tree produces it the same way, from each node's uplink.
* ``get_topology(mode)`` — the generic graph: nodes plus an edge list, stamped
  with when it was observed and whether it is complete. An edge list is the one
  representation honest for both a tree (Wi-SUN RPL) and a router mesh (Thread).
* ``create_rcp_manager`` / ``create_rcp_log_source`` — the radio's restart
  control and its log stream (``RCPManagerPort`` / ``RCPLogSourcePort``).
* ``network_refresh`` — **optional**, stack-specific. wsbrd can bump its PAN
  Version and its RPL DODAG version; those verbs have no Thread analogue, so
  they are not required of every adapter. An adapter without them returns
  ``None`` here and lists no ``refresh_operations`` in its capabilities.
* ``join_dataset`` — **optional**. A stack whose nodes join with a string the
  owner hands them (Thread's active dataset, which holds the network key)
  returns it, read afresh on each call; any other stack answers ``None``.
* ``joiner_commissioner``: **optional**. A stack whose border router can admit
  a new node by its own joining code (Thread's on-mesh commissioner, MeshCoP)
  returns its ``JoinerCommissioner``; any other stack answers ``None``.
* ``tx_counter``, ``routed_nodes``, ``running_values`` — **optional** readers
  of what only some border routers keep: a transmit-time counter (the
  TX-wedge detector runs on a mesh whose adapter has one), the routed nodes
  with the MACs they register as (the registry is seeded from them), and the
  network name and size the radio runs with (the Wi-SUN card reads them). An
  adapter without one answers ``None``, and nothing that needs it starts.

The contract deliberately does not abstract the data path or credentials: neither
has a second implementation yet, and a port with one implementation only
guesses at the second. ``JoinerCommissioner`` is the narrow exception, shaped by
Thread's commissioner alone: add a joiner, remove one, read the commissioner's
state.
"""

from __future__ import annotations

import ipaddress
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import TYPE_CHECKING, ClassVar, Literal, get_args

if TYPE_CHECKING:
    from collections.abc import Awaitable, Callable, Iterable
    from datetime import datetime

    from pydantic import SecretStr

    from src.core.gateway.ports import RCPLogSourcePort, RCPManagerPort
    from src.mesh.border_router.wsbrd_dbus import WisunRunningValues
    from src.mesh.border_router_control import BorderRouterControlClient
    from src.mesh.coap_rpc import MeshTiming
    from src.mesh.topology_client import TopologyClient

#: The value of the ``BORDER_ROUTER`` setting: which adapter the gateway builds.
BorderRouterKind = Literal["wsbrd", "openthread", "mock"]
BORDER_ROUTER_KINDS: tuple[BorderRouterKind, ...] = get_args(BorderRouterKind)

#: The mesh technology an adapter speaks. The mock models a Wi-SUN field.
MeshTechnology = Literal["wisun", "thread"]

#: A node's place in the mesh. ``leaf`` routes for no one (Wi-SUN LFN, Thread
#: end device); ``router`` may carry other nodes' traffic.
NodeRole = Literal["border_router", "router", "leaf", "unknown"]

#: ``parent``: the node's uplink in a tree (one per node, ranked by
#: preference). ``route``: a next hop toward the border router in a router mesh.
#: ``neighbor``: a link heard but not necessarily used.
EdgeKind = Literal["parent", "route", "neighbor"]

#: Where an edge was learned. ``node_reported``: the node named its own uplink
#: in its regular poll. ``border_router``: the border router's own state — the
#: routing graph wsbrd holds, or the tables ``ot-daemon`` keeps about its own
#: neighbours. ``sweep``: a mesh-wide diagnostic query, which may be minutes old.
EdgeSource = Literal["node_reported", "border_router", "sweep"]

#: The highest link quality a stack reports (Thread LQI 0-3, from link margin:
#: 3 above 20 dB, 2 above 10 dB, 1 above 2 dB, 0 no usable link).
MAX_LINK_QUALITY = 3

#: How fresh ``get_topology`` must be. ``cached`` may return the adapter's last
#: observation; ``passive`` reads what the border router already holds without
#: sending anything on the mesh; ``active`` may query the mesh (Thread network
#: diagnostics), which costs airtime. ``background`` answers at once with what
#: the adapter holds, as ``passive`` does, and starts the query ``cached`` would
#: have waited for, so a caller that reads again shortly (a polled screen) sees
#: its result. A passive stack treats all four alike.
TopologyMode = Literal["cached", "passive", "active", "background"]

#: Stack-specific network-refresh verbs an adapter may offer.
RefreshOperation = Literal["pan_version_increment", "rpl_dodag_version_increment"]


@dataclass(frozen=True)
class TopologyEntry:
    """Single entry in the mesh routing graph.

    Attributes:
        node_ipv6: IPv6 address of the node
        is_leaf: Whether the node is a leaf — it routes for no other node. The
            name is stack-neutral: on Wi-SUN it is a Limited Function Node, on
            Thread an end device. On wsbrd's D-Bus reader this is wsbrd's RPL
            "external" flag, which is a proxy for LFN and not the same thing —
            see the caveat below.
        parent_ipv6_addrs: Parent addresses sorted by preference; empty = border
            router. The border router is still the only parentless entry.

    Two things about the wsbrd v2.10 shape are worth knowing before trusting an
    entry, and both come from one change ("Expose connecting routers in D-Bus
    RoutingGraph"):

    **A node here is not necessarily routable.** wsbrd fills the graph from RPL
    targets, then adds any IPv6 neighbour that has registered an address by
    NS(ARO) but has no RPL target yet. Through v2.7 that fallback was gated on
    the neighbour being an LFN; v2.10 dropped the gate, so a *connecting* FFN
    router now appears the moment it registers — before the border router holds
    a downward route to it, and listed as a direct child of the border router
    because that is the transit wsbrd synthesises for it.

    **``is_leaf`` is unreliable for exactly those entries.** wsbrd synthesises
    them with the RPL external flag set, and that flag is what the D-Bus field
    carries, so a connecting FFN router reports ``is_leaf=True``. Cross-check the
    ``Nodes`` property's ``node_role`` if the distinction ever matters; nothing
    in this server branches on ``is_leaf``.

    Both effects are transient: once the node's DAO arrives it becomes a normal
    RPL target with its real parent and its real flag.
    """

    node_ipv6: str
    is_leaf: bool
    parent_ipv6_addrs: list[str] = field(default_factory=list)


@dataclass(frozen=True)
class RoutedNode:
    """A node the border router routes to, named the way the registry names it."""

    mac: str
    ipv6: str


@dataclass(frozen=True)
class Capabilities:
    """What a border router can tell the gateway about its mesh.

    Attributes:
        technology: The mesh technology.
        passive_full_topology: The whole graph is readable from the border
            router without querying the mesh (wsbrd: yes; OpenThread: no — it
            must ask each router).
        has_parent_hierarchy: Every node has a ranked parent, so a node's depth
            is exact. Thread routers form a mesh, so depth there is derived from
            next hops and is only approximate.
        mesh_wide_link_metrics: Per-link quality is available for links the
            gateway is not itself on (Thread diagnostics can report it; wsbrd's
            routing graph carries none).
        refresh_operations: The stack-specific network-refresh verbs offered by
            ``BorderRouterAdapter.network_refresh``. Empty when there are none.
        max_routing_nodes: A hard cap on routing-capable nodes, if the stack has
            one (Thread: 32 routers), else ``None``.
        logs_rcp_faults: The daemon logs each fatal radio fault as an
            ``rcp error NAME`` line, the form the RCP health monitor parses
            (wsbrd: yes; otbr-agent: no — it reports radio trouble in its own
            words, so the monitor would read nothing from its log).
        timing: How long a CoAP exchange over this mesh may take: a node's
            RTO bounds and a probe's wait (``coap_rpc.MeshTiming``). The
            mesh's sweep polls with it.
        ids_are_eui64: The nodes register with EUI-64 ids, so a registration
            whose ids are not is dropped. An in-memory mesh's ids are names.
    """

    technology: MeshTechnology
    passive_full_topology: bool
    has_parent_hierarchy: bool
    mesh_wide_link_metrics: bool
    refresh_operations: tuple[RefreshOperation, ...]
    max_routing_nodes: int | None
    logs_rcp_faults: bool
    timing: MeshTiming
    ids_are_eui64: bool


@dataclass(frozen=True)
class NodeRecord:
    """One node of the generic mesh graph.

    Attributes:
        key: The node's identity within a ``MeshGraph`` — the value edges refer
            to. It is the node's EUI-64 (16 lowercase hex digits) when the stack
            reports one alongside the graph, otherwise its canonical mesh IPv6
            address: wsbrd's routing graph carries addresses only. Never a
            stack-local short address, which a node can change on re-attach.
        role: The node's place in the mesh.
        addresses: Known addresses, preferred first. Empty for a node the graph
            names only as some other node's parent.
        eui64: The node's EUI-64 when known, else ``None``.
        native_id: A stack-local identifier (a Thread RLOC16, say), for
            debugging only — never joined on.
    """

    key: str
    role: NodeRole
    addresses: tuple[str, ...] = ()
    eui64: str | None = None
    native_id: str | None = None


@dataclass(frozen=True)
class Edge:
    """One directed link of the generic mesh graph, from ``src`` toward ``dst``.

    Attributes:
        src: The reporting node's ``NodeRecord.key`` — the child, for a
            ``parent`` edge.
        dst: The node ``src`` reaches over this link.
        kind: What the link is (see ``EdgeKind``).
        preference: Rank among ``src``'s edges of the same kind; ``0`` is the
            preferred one. Wi-SUN lists parents in preference order and only the
            first is the route in use.
        observed_at: When this edge was seen. Per edge, because a graph an
            active stack assembles router by router is not one instant.
        source: Where the edge was learned (see ``EdgeSource``).
        lq_out: Link quality (0 to ``MAX_LINK_QUALITY``) of ``src`` → ``dst``,
            as ``dst`` hears it, when reported.
        lq_in: Link quality of ``dst`` → ``src``, as ``src`` hears it, when
            reported.
        link_margin_db: Link margin over this link — received signal above the
            receiver's noise floor — when reported. The measure that means the
            same on every radio, so a map colours by it first.
        rssi_dbm: Received signal strength over this link, when reported,
            from whichever end measured it. The one reading a map colours by
            when it has no margin; ``rssi_out_dbm`` / ``rssi_in_dbm`` say which
            end heard what, when the stack can tell.
        rssi_out_dbm: Signal of ``src`` → ``dst``, as ``dst`` hears it.
        rssi_in_dbm: Signal of ``dst`` → ``src``, as ``src`` hears it.
        path_cost: ``src``'s routing cost to the border router through this
            link, in the stack's own units, when known.

    Every quality field is ``None`` when the stack did not report it: an
    absent reading is not a bad one.
    """

    src: str
    dst: str
    kind: EdgeKind
    observed_at: datetime
    preference: int = 0
    source: EdgeSource = "border_router"
    lq_out: int | None = None
    lq_in: int | None = None
    link_margin_db: float | None = None
    rssi_dbm: float | None = None
    rssi_out_dbm: float | None = None
    rssi_in_dbm: float | None = None
    path_cost: int | None = None


@dataclass(frozen=True)
class MeshGraph:
    """A snapshot of the mesh: nodes, the edges between them, and how far to trust it.

    Attributes:
        nodes: Every node named by the graph; every edge endpoint is one of them.
        edges: The links, as an edge list.
        as_of: When the snapshot was taken.
        complete: ``True`` only when the adapter can vouch that nothing is
            missing. An empty read is never complete — it cannot tell an empty
            mesh from a border router that did not answer.
        border_router_key: The border router's ``NodeRecord.key`` when the graph
            includes it, else ``None``.
        unreachable: Keys of nodes the adapter tried to reach for this snapshot
            and could not.
    """

    nodes: tuple[NodeRecord, ...]
    edges: tuple[Edge, ...]
    as_of: datetime
    complete: bool
    border_router_key: str | None
    unreachable: tuple[str, ...] = ()


class BorderRouterAdapter(ABC):
    """One mesh border router, as the gateway sees it.

    Built once at startup by ``src.mesh.border_router.factory``, one per mesh
    the gateway runs; nothing else constructs a concrete adapter.
    """

    #: The ``BORDER_ROUTER`` value this adapter implements.
    kind: ClassVar[BorderRouterKind]

    @property
    @abstractmethod
    def capabilities(self) -> Capabilities:
        """What this border router can tell the gateway."""

    @property
    @abstractmethod
    def topology_client(self) -> TopologyClient:
        """The parent-pointer routing-graph reader that rollout depth and the map links use."""

    @abstractmethod
    async def get_topology(self, mode: TopologyMode = "cached") -> MeshGraph:
        """The generic graph, no staler than ``mode`` allows."""

    @abstractmethod
    def create_rcp_manager(self, force_container: bool | None = None) -> RCPManagerPort:
        """A restart control for this border router's radio co-processor.

        ``force_container`` overrides the Docker-vs-bare-metal auto-detection,
        as ``DEV_RCP_USE_CONTAINER`` does.
        """

    @abstractmethod
    def create_rcp_log_source(self, *, since_unix_s: int | None = None) -> RCPLogSourcePort:
        """A single-shot stream of the border-router daemon's log lines.

        ``since_unix_s`` resumes the stream after a reconnect; ``None`` means
        "from now".
        """

    @property
    def network_refresh(self) -> BorderRouterControlClient | None:
        """The stack-specific network-refresh verbs, or ``None`` if the stack has none."""
        return None

    @property
    def interface(self) -> str | None:
        """The host interface the mesh is reached through, or ``None`` for an in-memory mesh.

        The discovery advertisement leaves by it (``IPV6_MULTICAST_IF``), so a
        gateway with two meshes sends each its own, and a node's mesh is told
        by which interface's prefix its address falls in.
        """
        return None

    @property
    def advertise_source(self) -> str | None:
        """The address the discovery advertisement is sent from, or ``None`` to let the kernel choose.

        Nodes register back to the source they saw, so a stack whose interface
        carries addresses that move (a Thread routing or leader locator) pins
        one that does not.
        """
        return None

    async def join_dataset(self) -> str | None:
        """The string a node joins this mesh with, read from the stack now, or ``None`` if it has none.

        It holds the network's secret, so it is never cached, logged or put in
        an exception message; an owner asks for it, one read at a time.

        Raises:
            JoinDatasetUnavailableError: the stack has one but could not give it now.
        """
        return None

    @property
    def joiner_commissioner(self) -> JoinerCommissioner | None:
        """The border router's commissioner, which admits a new node by its joining code, or ``None``."""
        return None

    @property
    def tx_counter(self) -> Callable[[], Awaitable[int | None]] | None:
        """A reader of the border router's transmit-time counter, or ``None`` if it keeps none.

        The counter is a rolling window, not monotonic: its *movement* says the
        border router is transmitting. A mesh whose adapter has one runs the
        TX-wedge detector and the multicast campaign's link-health guard over
        it. The reader answers ``None`` when the counter cannot be read now.
        """
        return None

    @property
    def routed_nodes(self) -> Callable[[], Awaitable[list[RoutedNode]]] | None:
        """A reader of every node the border router routes to, with its MAC, or ``None``.

        The gateway otherwise learns a node exists only from its registration
        datagram, which needs a multicast advertisement to reach the node and
        an unacknowledged datagram to come back, both least reliable exactly
        where the mesh is deepest. A stack that can name a routed node's MAC
        offers this, and the registry is seeded from it.
        """
        return None

    @property
    def running_values(self) -> Callable[[], Awaitable[WisunRunningValues | None]] | None:
        """A reader of the network name and size the running radio uses, or ``None``.

        The Wi-SUN card reads it: what the radio runs with, as opposed to what
        its configuration file now says. The reader answers ``None`` when the
        radio's daemon does not answer.
        """
        return None

    async def close(self) -> None:  # noqa: B027 — optional hook; most adapters hold nothing
        """Release what the adapter itself holds.

        The topology client is not closed here: its lifetime belongs to the
        ``MeshService`` that reads it, which closes it when the mesh stops.
        """


class JoinDatasetUnavailableError(Exception):
    """The stack could not give its join string now. The message is safe to show; it never holds the string.

    Attributes:
        retryable: True when the radio's daemon did not answer (try again
            shortly); False when it answered that the network has no dataset.
    """

    def __init__(self, message: str, *, retryable: bool) -> None:
        super().__init__(message)
        self.retryable = retryable


#: The commissioner's state: ``disabled`` (not running), ``petitioning`` (asking
#: the leader to become the network's commissioner), ``active``;
#: ``unsupported`` when the radio's daemon has no commissioner, and
#: ``unavailable`` when the radio did not answer.
CommissionerState = Literal["disabled", "petitioning", "active", "unsupported", "unavailable"]


class JoinerCommissioner(ABC):
    """A border router's commissioner: it admits a node that proves it holds the joining code it was given.

    The joining code is a secret: an implementation sends it to the radio and
    nowhere else, never in a log line, an exception message or a return value.
    EUI-64s are 16 lowercase hex digits.
    """

    @abstractmethod
    async def state(self) -> CommissionerState:
        """The commissioner's state now."""

    @abstractmethod
    async def add_joiner(self, eui64: str, pskd: SecretStr, timeout_s: int) -> None:
        """Admit the node with factory EUI-64 ``eui64`` and joining code ``pskd`` for ``timeout_s`` seconds.

        Starts the commissioner first when it is not active. Adding a node
        already pending replaces its code and its window.

        Raises:
            CommissionerError: it could not be added.
        """

    @abstractmethod
    async def remove_joiner(self, eui64: str) -> None:
        """Stop admitting ``eui64``. A node not pending is not an error.

        Raises:
            CommissionerError: the radio did not answer.
        """


#: Why a commissioner refused: the radio did not answer (try again); the
#: border router has no commissioner; the gateway is on no network yet; the
#: commissioner holds as many joiners as it can.
CommissionerRefusal = Literal["unavailable", "unsupported", "not_ready", "full"]


class CommissionerError(Exception):
    """The commissioner could not do what was asked. The message is safe to show; it never holds a joining code."""

    def __init__(self, message: str, *, reason: CommissionerRefusal) -> None:
        super().__init__(message)
        self.reason = reason


def _canonical(address: str) -> str:
    """An IPv6 address in canonical compressed form; any other string unchanged.

    The mock mesh keys nodes by MAC string, which is not an address.
    """
    try:
        return str(ipaddress.IPv6Address(address))
    except ValueError:
        return address


def graph_from_routing_entries(
    entries: Iterable[TopologyEntry],
    *,
    as_of: datetime,
    border_router_key: str | None,
    eui64_of: Callable[[str], str | None] = lambda _key: None,
) -> MeshGraph:
    """Build the generic graph from a parent-pointer routing graph.

    Each entry's parents become ``parent`` edges ranked by list position. A
    parentless entry that is not the border router is taken to hang directly
    off it — that is how a tree lists its first tier when the border router
    itself is not an entry — so it gets a ``parent`` edge to
    ``border_router_key`` when one is given. A parent that is not itself an
    entry still becomes a node (role ``unknown``), so no edge points nowhere.

    Args:
        entries: The routing graph, as a ``TopologyClient`` returns it.
        as_of: When it was read; stamped on the graph and on every edge.
        border_router_key: The border router's key. Added as a node if no entry
            carries it.
        eui64_of: Maps a node key to its EUI-64 when the adapter knows it.
    """
    br = _canonical(border_router_key) if border_router_key is not None else None
    listed = list(entries)
    nodes: dict[str, NodeRecord] = {}
    edges: list[Edge] = []

    for entry in listed:
        key = _canonical(entry.node_ipv6)
        if key == br:
            role: NodeRole = "border_router"
        else:
            role = "leaf" if entry.is_leaf else "router"
        nodes[key] = NodeRecord(key=key, role=role, addresses=(entry.node_ipv6,), eui64=eui64_of(key))

        parents = [_canonical(p) for p in entry.parent_ipv6_addrs]
        if not parents and br is not None and key != br:
            parents = [br]
        edges.extend(
            Edge(src=key, dst=parent, kind="parent", preference=rank, observed_at=as_of)
            for rank, parent in enumerate(parents)
        )

    if listed and br is not None and br not in nodes:
        nodes[br] = NodeRecord(key=br, role="border_router")
    for edge in edges:
        if edge.dst not in nodes:
            nodes[edge.dst] = NodeRecord(key=edge.dst, role="unknown", eui64=eui64_of(edge.dst))

    return MeshGraph(
        nodes=tuple(nodes.values()),
        edges=tuple(edges),
        as_of=as_of,
        complete=bool(listed),
        border_router_key=br if br in nodes else None,
    )


#: The edge kinds that carry a node's traffic toward the border router.
UPLINK_KINDS: frozenset[EdgeKind] = frozenset({"parent", "route"})


def _is_ipv6(text: str) -> bool:
    try:
        ipaddress.IPv6Address(text)
    except ValueError:
        return False
    return True


def _address_of(node: NodeRecord) -> str | None:
    """The address a parent-pointer view names ``node`` by, or ``None`` if it has none.

    A node the graph names only as someone's parent has no addresses; wsbrd
    still keys it by its address, so the key stands in. A node keyed by
    anything else (the mock's border router) cannot be named.
    """
    if node.addresses:
        return node.addresses[0]
    return node.key if _is_ipv6(node.key) else None


def _break_loops(uplinks: dict[str, list[Edge]]) -> None:
    """Drop the stalest preferred uplink of every loop, in place.

    Following preferred uplinks must end at a node with none (the border
    router, or a node hanging off it). A graph assembled router by router —
    each router's uplink learned at a different moment — can hold a loop that
    no single instant had, and a loop has no end: rollout depth cannot order
    it. The uplink seen longest ago is the least trustworthy claim on the loop,
    so its node loses its uplinks and reads as hanging off the border router;
    the rest of the loop then hangs off it. Ties go to the first node met.
    """
    done: set[str] = set()
    for start in list(uplinks):
        path: list[str] = []
        on_path: set[str] = set()
        here: str | None = start
        while here is not None and here not in done and here not in on_path:
            path.append(here)
            on_path.add(here)
            preferred = uplinks.get(here)
            here = preferred[0].dst if preferred else None
        if here is not None and here in on_path:
            loop = path[path.index(here) :]
            stalest = min(loop, key=lambda key: uplinks[key][0].observed_at)
            uplinks[stalest] = []
        done.update(path)


def parent_view(graph: MeshGraph) -> list[TopologyEntry]:
    """The parent-pointer view of a graph — the one every adapter's ``topology_client`` serves.

    Rollout depth and the map links read one ranked parent list
    per node. This derives it from the generic graph, the same way for every
    stack, so those consumers never learn which stack built the graph:

    * one entry per node that has an address (``TopologyEntry`` is addressed);
    * a node's parents are its ``parent`` and ``route`` edges in preference
      order, each named by address — ``neighbor`` edges are not routes;
    * a parent that cannot be named by an address is left out. That is how
      the mock's first tier, whose border router the graph synthesises without
      an address, stays parentless — which is what "hangs off the border
      router" means to these consumers;
    * a loop is broken at its stalest uplink (``_break_loops``), and a node
      whose uplink is itself has none.

    A routing graph built by ``graph_from_routing_entries`` round-trips to the
    entries it was built from.
    """
    by_key = {node.key: node for node in graph.nodes}
    uplinks: dict[str, list[Edge]] = {}
    for edge in graph.edges:
        if edge.kind in UPLINK_KINDS and edge.src != edge.dst:
            uplinks.setdefault(edge.src, []).append(edge)
    for edges in uplinks.values():
        edges.sort(key=lambda edge: edge.preference)
    _break_loops(uplinks)

    entries = []
    for node in graph.nodes:
        address = _address_of(node) if node.addresses else None
        if address is None:
            continue
        parents = [
            parent
            for edge in uplinks.get(node.key, [])
            if edge.dst in by_key and (parent := _address_of(by_key[edge.dst])) is not None
        ]
        entries.append(TopologyEntry(node_ipv6=address, is_leaf=node.role == "leaf", parent_ipv6_addrs=parents))
    return entries
