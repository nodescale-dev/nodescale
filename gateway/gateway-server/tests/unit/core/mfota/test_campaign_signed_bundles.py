# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A bundle campaign sends the form a node fetches by TFTP: signed, in transit, or as uploaded.

The upload writes ``<app>-<version>.sfpk``, the bundle signed by the site key, beside the
``.fpk``. A secure node refuses an unsigned bundle at install whichever way it arrived, so the
campaign sends the ``.sfpk`` when there is one, and a gateway that holds a site key refuses to
send a bundle it has no signed form of.

The bundle, signed or not, crosses in transit (its ``.fpz``, target 5) when every enrolled node's
core expands it and the library's ``.fpz`` was made from the form sent, and whole (target 3)
otherwise.
"""

from __future__ import annotations

import asyncio
import copy
import importlib.util
import zlib
from functools import partial
from pathlib import Path
from types import SimpleNamespace
from typing import TYPE_CHECKING, Any

import pytest

from src.core import signing
from src.core.devices.node_domain import NodeRegistry
from src.core.devices.records import NodeConfig
from src.core.firmware.constants import BUNDLE_SIG_P256
from src.core.firmware.rules.bundle_rules import parse_bundle, sign_bundle
from src.core.firmware.rules.bundle_transit import compress_bundle
from src.core.mfota.entities import Campaign, CampaignStatus, MulticastMesh, PauseReason
from src.core.mfota.rules.fragments import HDR_LEN, KIND_DATA, TARGET_APP, TARGET_APP_TRANSIT, parse_header
from src.core.mfota.use_cases import campaign_service as svc_module
from src.core.mfota.use_cases.campaign_service import CampaignError, MfotaCampaignService
from src.core.shared.clock import TestClock, reset_clock, set_clock
from src.mesh.features_desc import NODE_SET
from src.packs.demo.registration import WP2_FIRST_RECEIVER
from src.testing.bundles import make_bundle

if TYPE_CHECKING:
    from collections.abc import Iterator
    from types import ModuleType

pytestmark = pytest.mark.unit

# mfota -> core -> unit -> tests -> gateway-server -> gateway -> the framework's root
FRAMEWORK = Path(__file__).resolve().parents[6]
TOOLS = FRAMEWORK / "firmware" / "python" / "tools"
BUNDLE = "envsensor@0.3.0"
FRAG = 64


def _bundle_tool() -> ModuleType:
    """The firmware's own bundle tool, whose ``read`` parses a bundle as the node's format has it."""
    spec = importlib.util.spec_from_file_location("bundle_tool", TOOLS / "bundle.py")
    assert spec is not None
    assert spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class _Store:
    def __init__(self, configs: list[NodeConfig]) -> None:
        self._configs = configs

    def get_all(self, record_type: Any) -> list[Any]:
        return list(self._configs) if record_type is NodeConfig else []

    def get(self, record_type: Any, key: str) -> Any:
        if record_type is not NodeConfig:
            return None
        return next((c for c in self._configs if c.node_id == key), None)


class _Repo:
    def __init__(self) -> None:
        self.saved: Campaign | None = None

    def load_latest(self) -> Campaign | None:
        return copy.deepcopy(self.saved)

    def save(self, campaign: Campaign) -> None:
        self.saved = copy.deepcopy(campaign)


class _Transport:
    def __init__(self) -> None:
        self.sent: list[bytes] = []

    def meshes(self) -> list[MulticastMesh]:
        return [MulticastMesh(id="subghz", technology="wisun")]

    async def send(self, mesh_id: str, datagram: bytes) -> None:
        self.sent.append(datagram)

    def seconds_since_advertisement(self, mesh_id: str) -> float | None:
        return None


class _Library:
    """The firmware library as the upload leaves it: ``<app>-<version>.fpk``, and the signed form beside it."""

    def __init__(self, root: Path) -> None:
        self.fpk = root / "envsensor-0.3.0.fpk"
        self.sfpk = root / "envsensor-0.3.0.sfpk"

    def get_firmware_path(self, processor: str, version: str) -> Path | None:
        return self.fpk if (processor, version) == ("app", BUNDLE) and self.fpk.exists() else None


class _Rollouts:
    def get_active_node_ids(self) -> set[str]:
        return set()


class _LinkHealth:
    def poll_success(self, mesh_id: str, since: Any, until: Any = None) -> float | None:
        return 0.98

    async def tx_duration(self, mesh_id: str) -> int | None:
        return None


class _Spawner:
    def __init__(self) -> None:
        self.coros: list[Any] = []

    def spawn(self, coro: Any, *, name: str) -> Any:
        self.coros.append(coro)
        return None


@pytest.fixture
def clock() -> Iterator[TestClock]:
    c = TestClock(auto_advance_sleep=True)
    set_clock(c)
    yield c
    reset_clock()


@pytest.fixture
def key() -> Any:
    return signing.generate_private_key()


@pytest.fixture
def parts(tmp_path: Path, clock: TestClock, monkeypatch: pytest.MonkeyPatch) -> Iterator[SimpleNamespace]:
    registry = NodeRegistry()
    configs = []
    for i, core in ((1, 1.2), (2, 1.3)):
        node = registry.get_or_create(f"MAC-{i}")
        node.merge_feature_data(NODE_SET, {"fwMainCur": core})
        node.merge_feature_data("app", {"cur": "envsensor@0.2.0", "set": "", "sta": 5, "err": 0, "pct": 0})
        node.merge_feature_data("envsns", {})
        node.update_connectivity(
            status="online", poll_count=1, response_count=1, failed_polls=0, last_seen=None, uri=None
        )
        configs.append(NodeConfig(node_id=f"node-{i}", device_id=f"MAC-{i}", name=f"Node {i}"))
    monkeypatch.setattr(svc_module, "set_device_properties", lambda **_: SimpleNamespace(status="queued"))
    p = SimpleNamespace(
        repo=_Repo(), transport=_Transport(), library=_Library(tmp_path), spawner=_Spawner(),
        store=_Store(configs), registry=registry,
    )  # fmt: skip
    yield p
    for coro in p.spawner.coros:  # a sender a test started and never ran
        coro.close()


def _upload(p: SimpleNamespace, key: Any | None) -> bytes:
    """Put the bundle in the library as the upload does: the .fpk, and with a key its signed .sfpk."""
    fpk = make_bundle()
    p.library.fpk.write_bytes(fpk)
    if key is None:
        p.library.sfpk.unlink(missing_ok=True)
        return fpk
    sfpk = sign_bundle(fpk, partial(signing.sign_digest, key))
    p.library.sfpk.write_bytes(sfpk)
    return sfpk


def _service(p: SimpleNamespace, *, signs_bundles: bool = False) -> MfotaCampaignService:
    service = MfotaCampaignService(
        repo=p.repo, transport=p.transport, images=p.library, rollouts=_Rollouts(), link_health=_LinkHealth(),
        spawner=p.spawner, store=p.store, node_registry=p.registry, mesh_service=None,
        receiver_roles={"env_sensor": WP2_FIRST_RECEIVER}, signs_bundles=lambda: signs_bundles,
    )  # fmt: skip
    service.start()
    return service


def _start(service: MfotaCampaignService) -> Campaign:
    return service.start_campaign(
        campaign_id="c-1", processor="app", version=BUNDLE, node_ids=["node-2"], rate_pps=4.0, frag_size=FRAG,
        parity=False, created_by="op",
    )  # fmt: skip


async def _sent(p: SimpleNamespace) -> tuple[bytes, set[int]]:
    """Run the sender until its idle guard pauses it; the image put back together from its data
    fragments, and the header targets it went out under."""
    while p.spawner.coros:
        await asyncio.wait_for(p.spawner.coros.pop(0), timeout=5)
    frags: dict[int, bytes] = {}
    targets: set[int] = set()
    size = 0
    for datagram in p.transport.sent:
        header = parse_header(datagram)
        targets.add(header.target)
        if header.kind == KIND_DATA:
            frags[header.index] = datagram[HDR_LEN:]
            size = header.image_size
    return b"".join(frags[i] for i in sorted(frags))[:size], targets


async def _sent_image(p: SimpleNamespace) -> bytes:
    return (await _sent(p))[0]


async def test_a_bundle_goes_out_as_the_signed_form_the_upload_wrote(parts: SimpleNamespace, key: Any) -> None:
    sfpk = _upload(parts, key)
    service = _service(parts, signs_bundles=True)
    assert service.sends_signed("app", BUNDLE)
    campaign = _start(service)
    assert (campaign.image_id, campaign.image_size) == (zlib.crc32(sfpk), len(sfpk))
    sent = await _sent_image(parts)
    assert sent == sfpk
    assert parse_bundle(sent).sig == BUNDLE_SIG_P256


async def test_the_sent_bytes_read_as_signed_by_the_site_key_in_the_firmwares_own_parser(
    parts: SimpleNamespace, key: Any
) -> None:
    _upload(parts, key)
    _start(_service(parts, signs_bundles=True))
    sent = await _sent_image(parts)
    header, files = _bundle_tool().read(sent, site_key=key.public_key())
    assert header["sig"] == BUNDLE_SIG_P256
    assert (header["app"], header["version"]) == ("envsensor", "0.3.0")
    assert set(files) == {"main.py", "lib/sensor.py"}


async def test_reading_ahead_reads_the_signed_form(
    parts: SimpleNamespace, key: Any, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The start that follows a read-ahead takes its bytes, so it reads no file on the event loop."""
    sfpk = _upload(parts, key)
    service = _service(parts, signs_bundles=True)
    await service.read_ahead({"app": BUNDLE})

    def no_read(self: Path) -> bytes:
        raise AssertionError(f"read {self.name} on the event loop")

    monkeypatch.setattr(Path, "read_bytes", no_read)
    assert _start(service).image_id == zlib.crc32(sfpk)


async def test_with_no_signed_form_the_bundle_goes_out_as_uploaded(parts: SimpleNamespace) -> None:
    fpk = _upload(parts, None)
    service = _service(parts)
    assert not service.sends_signed("app", BUNDLE)
    service.check_image("app", BUNDLE)
    campaign = _start(service)
    assert (campaign.image_id, campaign.image_size) == (zlib.crc32(fpk), len(fpk))
    assert await _sent_image(parts) == fpk


def test_a_gateway_with_a_site_key_refuses_a_bundle_it_has_no_signed_form_of(parts: SimpleNamespace, key: Any) -> None:
    _upload(parts, None)
    service = _service(parts, signs_bundles=True)
    with pytest.raises(CampaignError, match="no signed form in the firmware library, so a secure node would refuse"):
        service.check_image("app", BUNDLE)
    with pytest.raises(CampaignError, match="upload it again so this gateway signs it"):
        _start(service)
    assert parts.repo.saved is None
    _upload(parts, key)
    service.check_image("app", BUNDLE)


def test_a_paused_campaign_started_on_the_unsigned_form_refuses_resume_once_a_signed_form_appears(
    parts: SimpleNamespace, key: Any
) -> None:
    """A campaign sent as the .fpk, restored after a restart into a gateway whose library holds
    the .sfpk, would change image mid-campaign: resume refuses and says what to do."""
    _upload(parts, None)
    _start(_service(parts))
    _upload(parts, key)
    restarted = _service(parts, signs_bundles=True)
    c = restarted.campaign()
    assert c is not None
    assert (c.status, c.pause_reason) == (CampaignStatus.PAUSED, PauseReason.GATEWAY_RESTART)
    with pytest.raises(CampaignError, match="no longer image .*stop this campaign and start a new one"):
        restarted.resume()


def test_a_signed_bundle_campaign_cannot_enroll_a_core_that_cannot_read_one(parts: SimpleNamespace, key: Any) -> None:
    _upload(parts, key)
    items = {c.node_id: c for c in _service(parts, signs_bundles=True).candidates("app", BUNDLE).items}
    assert (items["node-1"].eligible, items["node-1"].selectable) == (False, False)
    assert items["node-1"].reason == "Main 1.2 cannot read a signed bundle (needs 1.3+)"
    assert items["node-2"].eligible
    _upload(parts, None)
    items = {c.node_id: c for c in _service(parts).candidates("app", BUNDLE).items}
    assert items["node-1"].selectable


# A bundle whose transit file is worth sending: bytecode-like bytes that compress well.
_COMPRESSIBLE = b"FPK1" + b"sensor value report mesh " * 200


def _upload_with_transit(p: SimpleNamespace, cores: tuple[float, float] = (1.7, 1.7)) -> bytes:
    """The library as the gateway keeps an unsigned bundle: the .fpk and its .fpz; the nodes run ``cores``."""
    p.library.fpk.write_bytes(_COMPRESSIBLE)
    p.library.sfpk.unlink(missing_ok=True)
    fpz = compress_bundle(_COMPRESSIBLE)
    assert fpz is not None
    p.library.fpk.with_suffix(".fpz").write_bytes(fpz)
    for i, core in enumerate(cores, start=1):
        p.registry.get(f"MAC-{i}").merge_feature_data(NODE_SET, {"fwMainCur": core})
    return fpz


def _start_both(service: MfotaCampaignService) -> Campaign:
    return service.start_campaign(
        campaign_id="c-1", processor="app", version=BUNDLE, node_ids=["node-1", "node-2"], rate_pps=4.0,
        frag_size=FRAG, parity=False, created_by="op",
    )  # fmt: skip


async def test_a_bundle_goes_in_transit_when_every_core_expands_it(parts: SimpleNamespace) -> None:
    fpz = _upload_with_transit(parts)
    _start_both(_service(parts))
    sent, targets = await _sent(parts)
    assert (sent, targets) == (fpz, {TARGET_APP_TRANSIT})
    assert len(fpz) < len(_COMPRESSIBLE)


async def test_one_core_that_does_not_expand_it_gets_the_bundle_whole(parts: SimpleNamespace) -> None:
    _upload_with_transit(parts, cores=(1.7, 1.6))
    _start_both(_service(parts))
    assert await _sent(parts) == (_COMPRESSIBLE, {TARGET_APP})


async def test_with_no_transit_file_the_bundle_goes_whole(parts: SimpleNamespace) -> None:
    _upload_with_transit(parts)
    parts.library.fpk.with_suffix(".fpz").unlink()
    _start_both(_service(parts))
    assert await _sent(parts) == (_COMPRESSIBLE, {TARGET_APP})


async def test_a_transit_file_left_from_another_build_is_never_sent(parts: SimpleNamespace) -> None:
    _upload_with_transit(parts)
    rebuilt = _COMPRESSIBLE + b"rebuilt"
    parts.library.fpk.write_bytes(rebuilt)  # uploaded again; its .fpz not yet made
    _start_both(_service(parts))
    assert await _sent(parts) == (rebuilt, {TARGET_APP})


async def test_a_transit_file_of_the_unsigned_form_is_never_sent_for_a_signed_bundle(
    parts: SimpleNamespace, key: Any
) -> None:
    _upload_with_transit(parts)
    sfpk = _upload(parts, key)  # a real bundle, signed, over the compressible stand-in
    _start_both(_service(parts, signs_bundles=True))
    assert await _sent(parts) == (sfpk, {TARGET_APP})


def _upload_signed_with_transit(p: SimpleNamespace, key: Any, cores: tuple[float, float]) -> tuple[bytes, bytes]:
    """The library as a gateway that signs keeps a bundle: the .fpk, its .sfpk, and the .fpz made
    from the .sfpk; the nodes run ``cores``."""
    fpk = make_bundle(files={"main.py": b"import nodescale\n" + b"nodescale.sys.ready()\n" * 400})
    p.library.fpk.write_bytes(fpk)
    sfpk = sign_bundle(fpk, partial(signing.sign_digest, key))
    p.library.sfpk.write_bytes(sfpk)
    fpz = compress_bundle(sfpk)
    assert fpz is not None
    p.library.fpk.with_suffix(".fpz").write_bytes(fpz)
    for i, core in enumerate(cores, start=1):
        p.registry.get(f"MAC-{i}").merge_feature_data(NODE_SET, {"fwMainCur": core})
    return sfpk, fpz


async def test_the_signed_form_goes_in_transit_when_every_core_expands_it(parts: SimpleNamespace, key: Any) -> None:
    _, fpz = _upload_signed_with_transit(parts, key, (1.7, 1.7))
    _start_both(_service(parts, signs_bundles=True))
    assert await _sent(parts) == (fpz, {TARGET_APP_TRANSIT})


async def test_the_signed_form_goes_whole_to_a_core_that_does_not_expand_it(parts: SimpleNamespace, key: Any) -> None:
    sfpk, _ = _upload_signed_with_transit(parts, key, (1.7, 1.6))
    _start_both(_service(parts, signs_bundles=True))
    assert await _sent(parts) == (sfpk, {TARGET_APP})


async def test_a_campaign_in_transit_resumes_in_transit_after_a_restart(parts: SimpleNamespace) -> None:
    fpz = _upload_with_transit(parts)
    _start_both(_service(parts))
    await _sent(parts)  # one pass, then the idle guard pauses it
    parts.transport.sent.clear()
    restarted = _service(parts)
    c = restarted.campaign()
    assert c is not None
    assert c.status == CampaignStatus.PAUSED
    restarted.resume()
    assert await _sent(parts) == (fpz, {TARGET_APP_TRANSIT})
