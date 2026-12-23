# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The multicast FOTA campaign service: enroll, broadcast at a fixed rate, report progress.

One campaign at a time, for one processor, on one mesh: the main SoC's slot holds one
image, and a datagram reaches only the mesh it is sent on. The operator picks the
mesh (the gateway's Wi-SUN mesh when they do not); the campaign sends on that
mesh's interface at that mesh's pacing (``rules/pacing.py``), enrolls only its
nodes, and judges its guardrails by its polls alone. Starting
one writes ``goal = -v`` (the image target's goal property; for an application
bundle, ``app.set = "-<app>@<version>"``) to each chosen
node (enrollment) and begins a paced loop that sends the
image's passes -- the data fragments, then the parity tail -- to every node in the
PAN. It sends until the operator stops it. Two things pause it on their own
and never stop it: a pass after which no enrolled node gained (the idle
guard), and a gateway restart. The campaign distributes; an ordinary Rollout of that
one processor to ``+v`` applies (§10.4): a main SoC image by the commit, a coprocessor image
by a DFU the node feeds from its own flash, a bundle by the node's install and
trial of the bundle it holds (an app rollout to ``<app>@<version>``).

While a campaign is running or paused it holds its enrolled nodes: a Rollout
refuses them (``held_node_ids``) and a campaign refuses nodes a Rollout
holds. Stopping releases them, which is the hand-off to the apply rollout.

Starting, resuming and checking a campaign are synchronous (a command handler
starts one), so they cannot wait for a file read. An async caller first calls
``read_ahead`` (or ``read_ahead_resume``), which reads the library image in a
worker thread; the call that follows takes those bytes when the file has not
changed since, and reads the file itself only when it has, or when no caller
read ahead.

A bundle goes out in the form a node fetches by TFTP: the signed ``.sfpk`` the
upload wrote beside the ``.fpk`` when there is one, so a secure node checks the
site key's signature on it at install, whichever way it arrived. A gateway that
holds a site key refuses to send a bundle it has no signed form of, since a
secure node would refuse it; one with no site key sends the ``.fpk``.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
from collections import deque
from dataclasses import dataclass, replace
from datetime import timedelta
from typing import TYPE_CHECKING, Any

from src.core.devices.use_cases.commands.set_device_properties import set_device_properties
from src.core.firmware.constants import APP_PROCESSOR as APP
from src.core.firmware.constants import BUNDLE_FILE_EXTENSION
from src.core.firmware.rules import get_firmware_properties
from src.core.firmware.rules.bundle_rules import signed_form_path
from src.core.firmware.rules.bundle_transit import transit_filename, transit_names
from src.core.mfota.entities import Campaign, CampaignStatus, CurvePoint, PassRecord, PauseReason
from src.core.mfota.rules import eligibility, progress
from src.core.mfota.rules.fragments import TARGET_APP_TRANSIT, Image, target_bytes
from src.core.mfota.rules.pacing import MeshPacing, frag_size_for, pacing_for
from src.core.mfota.schemas import (
    MulticastCampaignView,
    MulticastCandidatesResponse,
    MulticastCurvePoint,
    MulticastGuardrails,
    MulticastMeshOption,
    MulticastNode,
    MulticastPass,
)
from src.core.mfota.use_cases.fleet_reader import read_depths, read_node_facts, read_poll_cycles
from src.core.observability.use_cases.source_taxonomy import SourceKind, SourceSubsystem
from src.core.shared.clock import monotonic, now, sleep
from src.mesh.features_desc import NODE_SET

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping
    from datetime import datetime
    from pathlib import Path

    from src.core.mfota.entities import MulticastMesh, NodeFacts
    from src.core.mfota.ports import (
        CampaignRepoPort,
        ImageLibraryPort,
        LinkHealthPort,
        MfotaTransportPort,
        RolloutMembershipPort,
    )
    from src.core.mfota.rules.eligibility import ReceiverRoles
    from src.core.shared.ports import TaskSpawnerPort

log = logging.getLogger(__name__)

# The advertisement shares the broadcast dwell and the MPL queue, and it is one
# of each node's comms-loss clocks; fragments hold off this long after one goes out.
HOLD_AFTER_ADVERTISEMENT_S = 2.0

# The mesh's poll success before the campaign (baseline) and now (current).
BASELINE_WINDOW_S = 600.0
CURRENT_WINDOW_S = 180.0

# A drop in poll success this large against the baseline flags the guardrail:
# the border router drops unicast silently, so this is the only sign a campaign
# is starving the poll loop.
POLL_SUCCESS_DROP_ALERT = 0.10

# How often the running loop samples progress for the fleet curve and saves its
# position, so a restarted gateway resumes near where it stopped.
SAMPLE_INTERVAL_S = 60.0

# Window over which the achieved send rate is measured.
SENT_RATE_WINDOW_S = 60.0

# How long the sender waits for the enrollments to be echoed before its first
# fragment. An enrollment reaches a node on its next poll and comes back on the
# one after, so the wait is a few of the slowest waiting node's poll cycles (the
# mesh's measured period), within bounds; 60 s when no cycle is known. It ends as
# soon as every online node has echoed, so a quick mesh barely waits at all. An
# offline node does not hold it: it enrolls when it is back.
ENROLLMENT_CYCLES = 3
ENROLLMENT_WAIT_MIN_S = 30.0
ENROLLMENT_WAIT_MAX_S = 1800.0
ENROLLMENT_WAIT_UNKNOWN_S = 60.0
ENROLLMENT_POLL_S = 1.0

# What identifies one version of a library file: modification time, size and inode.
_Stamp = tuple[int, int, int]


def _stamp(path: Path) -> _Stamp | None:
    try:
        st = path.stat()
    except OSError:
        return None
    return (st.st_mtime_ns, st.st_size, st.st_ino)


@dataclass(frozen=True)
class _ReadImage:
    """A library file's bytes, read ahead, and the version of the file they came from."""

    path: Path
    stamp: _Stamp | None
    data: bytes


def _never() -> bool:
    return False


def _read_image(path: Path) -> _ReadImage:
    stamp = _stamp(path)
    return _ReadImage(path=path, stamp=stamp, data=path.read_bytes())


class CampaignError(ValueError):
    """A campaign request the current state refuses."""


class CampaignConflictError(CampaignError):
    """The request conflicts with another campaign or with a rollout."""


class MfotaCampaignService:
    def __init__(
        self,
        *,
        repo: CampaignRepoPort,
        transport: MfotaTransportPort,
        images: ImageLibraryPort,
        rollouts: RolloutMembershipPort,
        link_health: LinkHealthPort,
        spawner: TaskSpawnerPort,
        store: Any,
        node_registry: Any,
        mesh_service: Any,
        receiver_roles: ReceiverRoles,
        pacing: Callable[[str], MeshPacing] = pacing_for,
        signs_bundles: Callable[[], bool] = _never,
    ) -> None:
        self._repo = repo
        self._signs_bundles = signs_bundles
        """Whether this gateway holds a site key, so every bundle it sends must be the signed form."""
        self._pacing = pacing
        """A mesh technology's pacing as the firmware settings set it (the defaults when not wired)."""
        self._transport = transport
        self._receiver_roles = receiver_roles
        self._images = images
        self._rollouts = rollouts
        self._link_health = link_health
        self._spawner = spawner
        self._store = store
        self._node_registry = node_registry
        self._mesh_service = mesh_service
        self._campaign: Campaign | None = None
        self._image: Image | None = None
        self._task: asyncio.Task[Any] | None = None
        self._loop_gen = 0
        """Bumped whenever the loop must end; a loop runs only while its generation is current."""
        self._sent_at: deque[float] = deque()
        self._send_failing = False
        self._reserved_by: str | None = None
        """The multicast update that owns the sender; a campaign it did not start is refused."""
        self._read_ahead: dict[str, _ReadImage] = {}
        """Library images read off the event loop, by processor, each taken by the next load of it."""

    # ─── lifecycle ──────────────────────────────────────────────────────

    def start(self) -> None:
        """Load the latest campaign. One that was running comes back paused, never sending."""
        campaign = self._repo.load_latest()
        if campaign is not None and campaign.status is CampaignStatus.RUNNING:
            campaign.status = CampaignStatus.PAUSED
            campaign.pause_reason = PauseReason.GATEWAY_RESTART
            campaign.pause_detail = "The gateway restarted; resume to continue sending."
            self._repo.save(campaign)
            log.info("Multicast campaign %s restored paused after a gateway restart", campaign.campaign_id)
        self._campaign = campaign

    async def stop_service(self) -> None:
        """Shutdown: end the loop and save the sender's position. The campaign stays RUNNING
        in the record, so the next boot restores it paused."""
        self._loop_gen += 1
        task, self._task = self._task, None
        if task is not None and not task.done():
            task.cancel()
            await asyncio.wait({task})
        campaign = self._campaign
        if campaign is not None and campaign.status is CampaignStatus.RUNNING:
            self._repo.save(campaign)

    # ─── queries ────────────────────────────────────────────────────────

    def campaign(self) -> Campaign | None:
        """The latest campaign, stopped or not."""
        return self._campaign

    def reserve(self, owner: str) -> None:
        """Hold the sender for a multicast update, between its campaigns as well as during them."""
        self._reserved_by = owner

    def release(self, owner: str) -> None:
        if self._reserved_by == owner:
            self._reserved_by = None

    async def read_ahead(self, images: Mapping[str, str]) -> None:
        """Read the library file of each image (processor to version) in a worker thread.

        The next start, resume or check that loads one of them takes its bytes
        from here rather than reading the file on the event loop. A file that is
        missing or cannot be read is left for that call to refuse, in its own words.
        """
        for processor, version in images.items():
            path, _ = self._library_file(processor, version)
            if path is None:
                continue
            try:
                self._read_ahead[processor] = await asyncio.to_thread(_read_image, path)
            except OSError:
                self._read_ahead.pop(processor, None)

    async def read_ahead_resume(self) -> None:
        """Read the paused campaign's image ahead of a resume that will load it (after a gateway restart)."""
        c = self._campaign
        if c is None or c.status is not CampaignStatus.PAUSED:
            return
        if self._image is None or self._image.image_id != c.image_id:
            await self.read_ahead({c.processor: c.version})

    def check_image(self, processor: str, version: str, mesh_id: str | None = None) -> None:
        """Raise CampaignError unless a campaign for this image could start on this mesh."""
        _require_processor(processor)
        mesh = self._mesh(mesh_id)
        self._load_image(processor, version, None, technology=mesh.technology)

    def sends_signed(self, processor: str, version: str) -> bool:
        """Whether a campaign for this image sends a bundle's signed form, which only a core that
        reads signatures accepts."""
        return self._library_file(processor, version)[1]

    def active_campaign_id(self) -> str | None:
        c = self._campaign
        return c.campaign_id if c is not None and c.is_active else None

    def held_node_ids(self) -> set[str]:
        """Nodes a running or paused campaign holds; a Rollout must not trigger them."""
        c = self._campaign
        return set(c.node_ids) if c is not None and c.is_active else set()

    def meshes(self) -> list[MulticastMeshOption]:
        """The meshes a campaign can send on, the default first, each with its pacing."""
        meshes = self._transport.meshes()
        default = _default_mesh(meshes)
        ordered = [m for m in meshes if m is default] + [m for m in meshes if m is not default]
        return [
            MulticastMeshOption(
                id=m.id,
                technology=m.technology,
                default_rate_pps=self._pacing(m.technology).default_rate_pps,
                max_rate_pps=self._pacing(m.technology).max_rate_pps,
            )
            for m in ordered
        ]

    def candidates(self, processor: str, version: str, mesh_id: str | None = None) -> MulticastCandidatesResponse:
        _require_processor(processor)
        mesh = self._mesh(mesh_id)
        in_rollout = self._rollouts.get_active_node_ids()
        signed = self.sends_signed(processor, version)
        facts = read_node_facts(store=self._store, node_registry=self._node_registry, processor=processor)
        items = [
            eligibility.assess(
                f,
                processor=processor,
                version=version,
                in_rollout=f.node_id in in_rollout,
                receiver_roles=self._receiver_roles,
                mesh_id=mesh.id,
                signed=signed,
            )
            for f in facts
        ]
        items.sort(key=lambda c: (not c.eligible, not c.selectable, c.name))
        return MulticastCandidatesResponse(
            processor=processor, version=version, mesh_id=mesh.id, meshes=self.meshes(), items=items
        )

    async def status(self) -> MulticastCampaignView | None:
        c = self._campaign
        if c is None:
            return None
        facts = await self._facts(c, with_depth=True)
        t = now()
        stalled = progress.stalled(facts, c.version, c.last_pass_gainers, len(c.passes))
        baseline = c.baseline_poll_success
        current = (
            self._link_health.poll_success(c.mesh_id, _ago(t, CURRENT_WINDOW_S))
            if c.status is not CampaignStatus.STOPPED
            else None
        )
        buckets = progress.bucket_counts(facts, c.version)
        summary = (
            progress.outcome_summary(buckets, enrolled=len(c.node_ids), passes=len(c.passes), version=c.version)
            if c.status is CampaignStatus.STOPPED
            else progress.stop_summary(
                staged_by_pass=[p.staged for p in c.passes],
                gaining=len(c.last_pass_gainers),
                stalled_count=len(stalled),
            )
        )
        return MulticastCampaignView(
            campaign_id=c.campaign_id,
            status=c.status.value,
            pause_reason=c.pause_reason.value if c.pause_reason and c.status is CampaignStatus.PAUSED else None,
            pause_detail=c.pause_detail if c.status is CampaignStatus.PAUSED else None,
            mesh_id=c.mesh_id,
            processor=c.processor,
            version=c.version,
            image_id=f"0x{c.image_id:08X}",
            image_size=c.image_size,
            frag_size=c.frag_size,
            frag_count=c.frag_count,
            packets_per_pass=c.packets_per_pass,
            rate_pps=c.rate_pps,
            sent_pps=self._sent_pps(),
            parity=c.parity,
            pass_number=c.pass_number,
            next_packet=c.next_packet,
            packets_sent=c.packets_sent,
            created_by=c.created_by,
            created_at=c.created_at,
            stopped_at=c.stopped_at,
            enrolled=len(c.node_ids),
            buckets=buckets,
            fleet_fraction=progress.fleet_fraction(facts, c.version),
            gaining=len(c.last_pass_gainers),
            stalled=len(stalled),
            summary=summary,
            oldest_report_s=progress.oldest_report_s(facts, t),
            passes=[
                MulticastPass(number=p.number, ended_at=p.ended_at, staged=p.staged, gained=p.gained) for p in c.passes
            ],
            curve=[MulticastCurvePoint(at=p.at, fraction=p.fraction) for p in c.curve],
            depth_tiers=progress.depth_tiers(facts, c.version),
            guardrails=MulticastGuardrails(
                baseline_poll_success=baseline,
                current_poll_success=current,
                tx_duration=await self._link_health.tx_duration(c.mesh_id),
                degraded=baseline is not None and current is not None and current < baseline - POLL_SUCCESS_DROP_ALERT,
            ),
        )

    async def devices(self) -> list[MulticastNode]:
        c = self._campaign
        if c is None:
            return []
        facts = await self._facts(c, with_depth=True)
        gained = set(c.last_pass_gainers)
        stalled = set(progress.stalled(facts, c.version, gained, len(c.passes)))
        return [
            MulticastNode(
                node_id=f.node_id,
                name=f.name,
                depth=f.depth,
                pct=progress.pct_held(f, c.version),
                bucket=progress.bucket(f, c.version),
                state=f.state,
                state_label=progress.state_label(f, c.version),
                error=f.error,
                online=f.online,
                last_seen=f.last_seen,
                gained_last_pass=f.node_id in gained,
                stalled=f.node_id in stalled,
            )
            for f in facts
        ]

    # ─── commands ───────────────────────────────────────────────────────

    def start_campaign(
        self,
        *,
        campaign_id: str,
        processor: str,
        version: str,
        node_ids: list[str],
        rate_pps: float | None = None,
        frag_size: int | None = None,
        parity: bool = True,
        created_by: str,
        mesh_id: str | None = None,
        owner: str | None = None,
    ) -> Campaign:
        """Validate and record the campaign, then enroll the chosen nodes and send, in the sender's task.

        ``mesh_id`` None is the default mesh (``_default_mesh``); ``rate_pps``
        None is the rate the firmware settings give the mesh, ``frag_size`` None
        their fragment size, larger if the image needs it (``pacing.frag_size_for``).
        ``owner`` is the multicast update starting it; while an update holds the
        sender (``reserve``), no other campaign starts.
        """
        if self._reserved_by is not None and owner != self._reserved_by:
            raise CampaignConflictError(f"Multicast update {self._reserved_by} is in progress; cancel it first")
        if self._campaign is not None and self._campaign.is_active:
            raise CampaignConflictError(
                f"Campaign {self._campaign.campaign_id} is still {self._campaign.status.value}; stop it first"
            )
        _require_processor(processor)
        mesh = self._mesh(mesh_id)
        pacing = self._pacing(mesh.technology)
        if rate_pps is None:
            rate_pps = pacing.default_rate_pps
        if not 0 < rate_pps <= pacing.max_rate_pps:
            raise CampaignError(
                f"Rate must be above 0 and at most {pacing.max_rate_pps} packets/s on the {mesh.id} mesh"
            )
        if not node_ids:
            raise CampaignError("Choose at least one node to enroll")
        in_rollout = sorted(set(node_ids) & self._rollouts.get_active_node_ids())
        if in_rollout:
            raise CampaignConflictError(f"In an active rollout: {', '.join(in_rollout)}")
        facts = read_node_facts(
            store=self._store, node_registry=self._node_registry, processor=processor, node_ids=node_ids
        )
        elsewhere = sorted(f"{f.name} ({f.mesh_id})" for f in facts if f.mesh_id is not None and f.mesh_id != mesh.id)
        if elsewhere:
            raise CampaignError(f"Not on the {mesh.id} mesh: {', '.join(elsewhere)}")
        # A bundle goes in transit when every node's core expands it; one that
        # does not, or one with no facts to tell, would drop the campaign unseen.
        transit = (
            processor == APP
            and {f.node_id for f in facts} >= set(node_ids)
            and all(eligibility.takes_transit(f, self._receiver_roles) for f in facts)
        )

        image = self._load_image(processor, version, frag_size, technology=mesh.technology, transit=transit)
        t = now()
        campaign = Campaign(
            campaign_id=campaign_id,
            processor=processor,
            version=version,
            image_id=image.image_id,
            image_size=image.size,
            frag_size=image.frag_size,
            frag_count=image.frag_count,
            packets_per_pass=image.pass_length(parity=parity),
            rate_pps=rate_pps,
            parity=parity,
            node_ids=list(dict.fromkeys(node_ids)),
            created_by=created_by,
            created_at=t,
            baseline_poll_success=self._link_health.poll_success(mesh.id, _ago(t, BASELINE_WINDOW_S), t),
            mesh_id=mesh.id,
        )
        self._repo.save(campaign)
        self._campaign, self._image = campaign, image
        self._spawn_loop(campaign, enroll=True)
        log.info(
            "Multicast campaign %s started on %s: %s %s%s, image 0x%08X, K=%d x %d B, %d nodes, %.2f pkt/s, parity %s",
            campaign_id, mesh.id, processor, version if processor == APP else f"v{version}",
            " in transit" if image.target == TARGET_APP_TRANSIT else "",
            image.image_id, image.frag_count, image.frag_size,
            len(campaign.node_ids), rate_pps, "on" if parity else "off",
        )  # fmt: skip
        return campaign

    def pause(self) -> Campaign:
        c = self._require(CampaignStatus.RUNNING)
        self._pause(c, PauseReason.OPERATOR, None)
        return c

    def resume(self) -> Campaign:
        c = self._require(CampaignStatus.PAUSED)
        if self._image is None or self._image.image_id != c.image_id:
            image = self._load_image(c.processor, c.version, c.frag_size)
            if image.image_id != c.image_id and c.processor == APP:
                image = self._load_image(c.processor, c.version, c.frag_size, transit=True)
            if image.image_id != c.image_id:
                raise CampaignError(
                    f"The library's {c.processor} {c.version} is no longer image 0x{c.image_id:08X}; "
                    "stop this campaign and start a new one"
                )
            self._image = image
        c.status, c.pause_reason, c.pause_detail = CampaignStatus.RUNNING, None, None
        self._repo.save(c)
        self._spawn_loop(c)
        return c

    def stop(self) -> Campaign:
        """End the campaign and release its nodes. Enrolled nodes keep their goal and staged image."""
        c = self._campaign
        if c is None or not c.is_active:
            raise CampaignError("No campaign is running or paused")
        c.status, c.pause_reason, c.pause_detail, c.stopped_at = CampaignStatus.STOPPED, None, None, now()
        self._loop_gen += 1
        self._repo.save(c)
        self._image = None
        log.info("Multicast campaign %s stopped after %d packets", c.campaign_id, c.packets_sent)
        return c

    async def unenroll(self) -> list[str]:
        """Write ``fw*set = 0`` to the stopped campaign's nodes that still hold its goal.

        Nodes a Rollout has since taken are left alone. Returns the nodes written.
        """
        c = self._campaign
        if c is None or c.is_active:
            raise CampaignError("Stop the campaign before un-enrolling its nodes")
        taken = self._rollouts.get_active_node_ids()
        still = [f.node_id for f in self._enrolled_facts(c) if f.node_id not in taken and _holds_enrollment(f)]
        refused = await self._write_goals(replace(c, node_ids=still), "" if c.processor == APP else 0.0)
        return [w for w in still if w not in refused]

    # ─── the sender ─────────────────────────────────────────────────────

    def _spawn_loop(self, campaign: Campaign, *, enroll: bool = False) -> None:
        self._loop_gen += 1
        self._task = self._spawner.spawn(
            self._run(campaign, self._loop_gen, enroll=enroll), name=f"mfota-{campaign.campaign_id[:8]}"
        )

    async def _run(self, campaign: Campaign, gen: int, *, enroll: bool) -> None:
        """Run the sender; if it raises, pause the campaign with the error rather than leave
        a RUNNING record that nothing is sending for."""
        try:
            await self._send_loop(campaign, gen, enroll=enroll)
        except Exception as exc:
            if self._loop_gen == gen and campaign.status is CampaignStatus.RUNNING:
                self._pause(campaign, PauseReason.SENDER_FAILED, f"The sender failed: {exc!r}")
            raise

    async def _send_loop(self, campaign: Campaign, gen: int, *, enroll: bool) -> None:
        """Enroll first when starting; then send until the campaign leaves RUNNING, or a pause,
        stop or newer loop ends this one."""
        if enroll and not await self._enroll(campaign, gen):
            return
        interval = 1.0 / campaign.rate_pps
        next_due = monotonic()
        last_sample = monotonic()
        while self._loop_gen == gen and campaign.status is CampaignStatus.RUNNING:
            image = self._image
            if image is None:
                return
            since_adv = self._transport.seconds_since_advertisement(campaign.mesh_id)
            if since_adv is not None and since_adv < HOLD_AFTER_ADVERTISEMENT_S:
                await sleep(HOLD_AFTER_ADVERTISEMENT_S - since_adv)
                continue
            wait = next_due - monotonic()
            if wait > 0:
                await sleep(wait)
                continue

            await self._send(campaign.mesh_id, image.pass_datagram(campaign.next_packet, parity=campaign.parity))
            campaign.next_packet += 1
            campaign.packets_sent += 1
            # A late wake sends once and re-paces from now; it never bursts to catch up.
            next_due = max(next_due + interval, monotonic())

            if campaign.next_packet >= campaign.packets_per_pass:
                self._end_pass(campaign)
            if monotonic() - last_sample >= SAMPLE_INTERVAL_S:
                last_sample = monotonic()
                self._sample(campaign)

    async def _enroll(self, campaign: Campaign, gen: int) -> bool:
        """Write ``fw*set = -v`` (a bundle's ``app.set = "-<app>@<version>"``) to every chosen node;
        False if the campaign cannot send."""
        goal = f"-{campaign.version}" if campaign.processor == APP else -float(campaign.version)
        refused = await self._write_goals(campaign, goal)
        if self._loop_gen != gen:
            return False
        if len(refused) == len(campaign.node_ids):
            self._pause(campaign, PauseReason.ENROLLMENT_FAILED, "No node accepted the enrollment write.")
            return False
        campaign.node_ids = [w for w in campaign.node_ids if w not in refused]
        self._repo.save(campaign)
        log.info("Multicast campaign %s enrolled %d node(s)", campaign.campaign_id, len(campaign.node_ids))
        if not await self._await_enrollment(campaign, gen):
            return False
        campaign.pass_start_pct = self._pct_snapshot(campaign)
        return True

    async def _await_enrollment(self, campaign: Campaign, gen: int) -> bool:
        """Hold the first fragment until every online enrolled node has echoed its enrollment, or
        ``enrollment_wait_s`` passes; False if the loop was ended meanwhile.

        A node opens its receiver only once the goal reaches it on a poll, and a
        bundle's pass can be over in seconds: sent at once, the first pass would
        go out to nobody, and the idle guard would pause the campaign after it.
        """
        deadline: float | None = None
        while self._loop_gen == gen and campaign.status is CampaignStatus.RUNNING:
            waiting = [
                f for f in self._enrolled_facts(campaign) if f.online and not progress.is_enrolled(f, campaign.version)
            ]
            if not waiting:
                return True
            if deadline is None:
                cycles = read_poll_cycles(
                    store=self._store, mesh_service=self._mesh_service, node_ids=[f.node_id for f in waiting]
                )
                wait_s = enrollment_wait_s([cycles.get(f.node_id) for f in waiting])
                deadline = monotonic() + wait_s
                log.info(
                    "Multicast campaign %s waiting up to %.0f s for %d enrollment(s) to be echoed",
                    campaign.campaign_id, wait_s, len(waiting),
                )  # fmt: skip
            if monotonic() >= deadline:
                log.info(
                    "Multicast campaign %s sending with %d enrollment(s) not yet echoed: %s",
                    campaign.campaign_id, len(waiting), ", ".join(f.node_id for f in waiting),
                )  # fmt: skip
                return True
            await sleep(ENROLLMENT_POLL_S)
        return False

    async def _send(self, mesh_id: str, datagram: bytes) -> None:
        try:
            await self._transport.send(mesh_id, datagram)
        except OSError as exc:
            # The mesh's interface drops out while its border router restarts
            # (tun0 with wsbrd, wpan0 with openthread). Keep pacing: the
            # campaign stops only when the operator stops it, and a lost packet is
            # what parity and later passes are for.
            if not self._send_failing:
                log.warning("Multicast send failing: %s", exc)
            self._send_failing = True
            return
        if self._send_failing:
            log.info("Multicast send recovered")
        self._send_failing = False
        t = monotonic()
        self._sent_at.append(t)
        while self._sent_at and t - self._sent_at[0] > SENT_RATE_WINDOW_S:
            self._sent_at.popleft()

    def _end_pass(self, campaign: Campaign) -> None:
        facts = self._enrolled_facts(campaign)
        gained = progress.gainers(facts, campaign.version, campaign.pass_start_pct)
        staged = sum(1 for f in facts if progress.is_staged(f, campaign.version))
        t = now()
        campaign.passes.append(PassRecord(number=campaign.pass_number, ended_at=t, staged=staged, gained=len(gained)))
        campaign.last_pass_gainers = gained
        campaign.add_curve_point(CurvePoint(at=t, fraction=progress.fleet_fraction(facts, campaign.version)))
        log.info(
            "Multicast campaign %s pass %d done: %d staged, %d gained",
            campaign.campaign_id, campaign.pass_number, staged, len(gained),
        )  # fmt: skip
        campaign.pass_number += 1
        campaign.next_packet = 0
        campaign.pass_start_pct = {f.node_id: progress.pct_held(f, campaign.version) for f in facts}
        if not gained:
            self._pause(
                campaign,
                PauseReason.IDLE_GUARD,
                f"No enrolled node gained during pass {campaign.pass_number - 1} "
                f"({staged} of {len(facts)} staged). Resume to keep sending, or stop.",
            )
        else:
            self._repo.save(campaign)

    def _sample(self, campaign: Campaign) -> None:
        facts = self._enrolled_facts(campaign)
        campaign.add_curve_point(CurvePoint(at=now(), fraction=progress.fleet_fraction(facts, campaign.version)))
        self._repo.save(campaign)

    # ─── helpers ────────────────────────────────────────────────────────

    def _pause(self, campaign: Campaign, reason: PauseReason, detail: str | None) -> None:
        self._loop_gen += 1
        campaign.status, campaign.pause_reason, campaign.pause_detail = CampaignStatus.PAUSED, reason, detail
        self._repo.save(campaign)
        log.info("Multicast campaign %s paused (%s)", campaign.campaign_id, reason.value)

    def _mesh(self, mesh_id: str | None) -> MulticastMesh:
        meshes = self._transport.meshes()
        if mesh_id is None:
            default = _default_mesh(meshes)
            if default is None:
                raise CampaignError("The gateway runs no mesh to send on")
            return default
        mesh = next((m for m in meshes if m.id == mesh_id), None)
        if mesh is None:
            raise CampaignError(f"No {mesh_id!r} mesh to send on; this gateway runs {_names(meshes)}")
        return mesh

    def _require(self, status: CampaignStatus) -> Campaign:
        c = self._campaign
        if c is None or c.status is not status:
            raise CampaignError(f"No campaign is {status.value}")
        return c

    def _library_file(self, processor: str, version: str) -> tuple[Path | None, bool]:
        """The library file a campaign for this image sends, and whether it is a bundle's signed
        form: the one the upload wrote beside the bundle when there is one, else the file as uploaded."""
        path = self._images.get_firmware_path(processor, version)
        if path is None or processor != APP:
            return path, False
        signed = signed_form_path(path)
        if signed is not None and signed.is_file():
            return signed, True
        return path, False

    def _load_image(
        self, processor: str, version: str, frag_size: int | None, *, technology: str = "wisun", transit: bool = False
    ) -> Image:
        """The image a campaign sends: a bundle's signed form when there is one, else the file as
        uploaded; in transit (its .fpz, target 5) instead when ``transit`` and the library has
        one made from that very form."""
        path, signed = self._library_file(processor, version)
        if path is None:
            raise CampaignError(f"{processor} {version} is not in the firmware library")
        bundle = processor == APP
        if bundle and not signed and self._signs_bundles():
            raise CampaignError(
                f"{version} has no signed form in the firmware library, so a secure node would refuse it: "
                "upload it again so this gateway signs it"
            )
        target = target_bytes()[processor]
        # The bundle crosses in transit when asked, signed or not: the node
        # expands it into the form it was made from and checks that as a whole one.
        data = self._image_bytes(processor, path)
        if bundle and transit:
            # Only a transit file made from this very build and form: one left
            # from a bundle uploaded again over it would send the old build, and
            # one of the unsigned form a secure node would refuse.
            fpz = path.with_name(transit_filename(path.with_suffix(BUNDLE_FILE_EXTENSION).name))
            with contextlib.suppress(OSError):
                if fpz.is_file() and transit_names(packed := fpz.read_bytes(), data):
                    data, target = packed, TARGET_APP_TRANSIT
        try:
            return Image(
                target=target,
                version=0.0 if bundle else float(version),
                app_id=version if bundle else None,
                data=data,
                frag_size=frag_size
                if frag_size is not None
                else frag_size_for(technology, len(data), self._pacing(technology)),
            )
        except ValueError as exc:
            raise CampaignError(str(exc)) from exc

    def _image_bytes(self, processor: str, path: Path) -> bytes:
        """The file's bytes: those read ahead for *processor* while the file is unchanged since, else read now."""
        ahead = self._read_ahead.pop(processor, None)
        if ahead is not None and ahead.path == path and ahead.stamp == _stamp(path):
            return ahead.data
        return path.read_bytes()

    async def _write_goals(self, campaign: Campaign, goal: float | str) -> list[str]:
        """Write the campaign processor's ``fw*set = goal`` (a bundle's ``app.set``) to every
        campaign node; return the ones refused.

        Each write persists to the database, so the loop yields between nodes rather
        than holding the event loop (and the poll loop) for a whole fleet's worth.
        """
        feature, goal_prop = (
            ("app", "set")
            if campaign.processor == APP
            else (NODE_SET, get_firmware_properties(campaign.processor).target)
        )
        refused: list[str] = []
        for node_id in campaign.node_ids:
            await sleep(0)
            try:
                result = set_device_properties(
                    store=self._store,
                    mesh_service=self._mesh_service,
                    node_id=node_id,
                    properties={feature: {goal_prop: goal}},
                    source=(SourceKind.SYSTEM, SourceSubsystem.MFOTA),
                    request_id=f"mfota:{campaign.campaign_id}",
                )
                ok = result.status == "queued"
            except Exception:
                log.exception("%s=%s write to %s raised", goal_prop, goal, node_id)
                ok = False
            if not ok:
                refused.append(node_id)
        if refused:
            log.warning("%s=%s refused by %d node(s): %s", goal_prop, goal, len(refused), ", ".join(refused))
        return refused

    def _enrolled_facts(self, campaign: Campaign) -> list[NodeFacts]:
        return read_node_facts(
            store=self._store,
            node_registry=self._node_registry,
            processor=campaign.processor,
            node_ids=campaign.node_ids,
        )

    async def _facts(self, campaign: Campaign, *, with_depth: bool) -> list[NodeFacts]:
        depths: dict[str, int] = {}
        if with_depth and self._mesh_service is not None:
            try:
                depths = await read_depths(
                    store=self._store, mesh_service=self._mesh_service, node_ids=campaign.node_ids
                )
            except Exception:  # noqa: BLE001 -- no topology means untiered sending, not a failed campaign
                log.debug("Topology unavailable for multicast depth tiers", exc_info=True)
        return read_node_facts(
            store=self._store,
            node_registry=self._node_registry,
            processor=campaign.processor,
            node_ids=campaign.node_ids,
            depths=depths,
        )

    def _pct_snapshot(self, campaign: Campaign) -> dict[str, int]:
        return {f.node_id: progress.pct_held(f, campaign.version) for f in self._enrolled_facts(campaign)}

    def _sent_pps(self) -> float:
        if len(self._sent_at) < 2:
            return 0.0
        span = self._sent_at[-1] - self._sent_at[0]
        return round((len(self._sent_at) - 1) / span, 2) if span > 0 else 0.0


def _default_mesh(meshes: list[MulticastMesh]) -> MulticastMesh | None:
    """The gateway's Wi-SUN mesh, where every receiver in the field is; else its first mesh."""
    return next((m for m in meshes if m.technology == "wisun"), meshes[0] if meshes else None)


def _names(meshes: list[MulticastMesh]) -> str:
    return ", ".join(m.id for m in meshes) or "none"


def enrollment_wait_s(cycle_periods: list[float | None]) -> float:
    """The longest the sender waits for enrollments: ENROLLMENT_CYCLES of the slowest known
    poll cycle among the waiting nodes, within bounds; ENROLLMENT_WAIT_UNKNOWN_S with none known."""
    known = [p for p in cycle_periods if p is not None and p > 0]
    if not known:
        return ENROLLMENT_WAIT_UNKNOWN_S
    return min(ENROLLMENT_WAIT_MAX_S, max(ENROLLMENT_WAIT_MIN_S, ENROLLMENT_CYCLES * max(known)))


def _holds_enrollment(node: NodeFacts) -> bool:
    """The node's goal is still an enrollment, of any version: a negative ``fw*set``, or ``app.set`` ``"-..."``."""
    if isinstance(node.goal, str):
        return node.goal.startswith("-")
    return node.goal is not None and node.goal < 0


def _require_processor(processor: str) -> None:
    supported = target_bytes()
    if processor not in supported:
        raise CampaignError(f"Multicast supports {', '.join(supported)} only, not {processor!r}")


def _ago(t: datetime, seconds: float) -> datetime:
    return t - timedelta(seconds=seconds)
