# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway's commissioner admits a simulated Thread node by its joining code, on a live ot-daemon.

Runs the openthread image's ``simulation`` target (``deploy/openthread/Dockerfile``):
the entrypoint forms a network on the simulated radio, and the gateway's own
control client and commissioner (``ot_commissioner``) reach the daemon through
``otsim/ctlbridge.py``. Simulated nodes (``ot-cli-ftd``, built with a joiner)
then join with ``joiner start <code>``: the one added with the right code joins,
one with another code does not, and the code reaches no log line of the
gateway's or the daemon's.

Skipped unless ``OT_SIM_IMAGE`` names a built simulation image::

    docker build -f deploy/openthread/Dockerfile --target simulation -t localhost/openthread:sim .
    OT_SIM_IMAGE=localhost/openthread:sim uv run pytest -n0 \\
        tests/integration/mesh/border_router/test_otsim_commissioner.py
"""

from __future__ import annotations

import asyncio
import os
import shutil
import socket
import subprocess
import time
import uuid
from pathlib import Path
from typing import TYPE_CHECKING

import pytest
from pydantic import SecretStr

from src.mesh.border_router.ot_commissioner import OtJoinerCommissioner
from src.mesh.border_router.ot_ctl import OtCtlClient

if TYPE_CHECKING:
    from collections.abc import Iterator

IMAGE = os.environ.get("OT_SIM_IMAGE", "")
BRIDGE = Path(__file__).parent / "otsim" / "ctlbridge.py"
#: The bridge's port inside the container; the host side is whatever Docker picks.
BRIDGE_PORT = 47123
CODE = "J01NME"
WRONG_CODE = "W0RNGC0DE"

pytestmark = [
    pytest.mark.integration,
    pytest.mark.timeout(300),
    pytest.mark.skipif(not IMAGE or shutil.which("docker") is None, reason="OT_SIM_IMAGE is not set"),
]


def _docker(*args: str, check: bool = True, timeout: float = 60) -> str:
    return subprocess.run(  # noqa: S603 - fixed argv
        ["docker", *args], capture_output=True, text=True, check=check, timeout=timeout
    ).stdout


class SimGateway:
    def __init__(self, name: str) -> None:
        self.name = name

    def logs(self) -> str:
        result = subprocess.run(  # noqa: S603 - fixed argv
            ["docker", "logs", self.name], capture_output=True, text=True, check=False, timeout=30
        )
        return result.stdout + result.stderr

    def node(self, node_id: int, lines: list[tuple[str, float]], *, timeout: float = 120) -> str:
        """Type ``lines`` into simulated node ``node_id``'s CLI, each followed by its pause; its output."""
        script = "; ".join(f"echo '{line}'; sleep {pause}" for line, pause in lines)
        return _docker(
            "exec",
            self.name,
            "bash",
            "-c",
            f"({script}) | timeout {timeout} ot-cli-ftd {node_id} 2>&1 || true",
            timeout=timeout + 30,
        ).replace("\r", "")

    def eui64(self, node_id: int) -> str:
        out = self.node(node_id, [("eui64", 1)], timeout=10)
        return next(
            line.removeprefix("> ").strip() for line in out.splitlines() if len(line.removeprefix("> ").strip()) == 16
        )


@pytest.fixture(scope="module")
def gateway() -> Iterator[SimGateway]:
    name = f"otsim-commissioner-{uuid.uuid4().hex[:8]}"
    _docker(
        "run", "-d", "--name", name, "--cap-add", "NET_ADMIN", "--device", "/dev/net/tun",
        "-p", f"127.0.0.1::{BRIDGE_PORT}",
        "-e", "OT_RCP_RESET=0", "-e", "OT_NETWORK_NAME=CommissionerIT", "-e", "OT_CHANNEL=15",
        "-e", "OT_RADIO_URL=spinel+hdlc+forkpty:///usr/local/bin/ot-rcp?forkpty-arg=1",
        IMAGE,
    )  # fmt: skip
    sim = SimGateway(name)
    try:
        deadline = time.monotonic() + 90
        while "Thread started" not in sim.logs():
            if time.monotonic() > deadline:
                pytest.fail(f"the simulated gateway did not form its network:\n{sim.logs()}")
            time.sleep(1)
        _docker("cp", str(BRIDGE), f"{name}:/tmp/ctlbridge.py")
        _docker("exec", "-d", name, "python3", "/tmp/ctlbridge.py", str(BRIDGE_PORT))
        time.sleep(1)
        yield sim
    finally:
        _docker("rm", "-f", name, check=False)


@pytest.fixture
def ctl(gateway: SimGateway) -> Iterator[tuple[OtCtlClient, list[str]]]:
    host, port = _docker("port", gateway.name, str(BRIDGE_PORT)).splitlines()[0].rsplit(":", 1)

    def connect() -> socket.socket:
        return socket.create_connection((host, int(port)), timeout=5)

    events: list[str] = []
    client = OtCtlClient("ctlbridge", connect=connect, on_event=events.append)
    yield client, events
    client.close()


async def test_a_node_with_the_code_it_was_added_with_joins_and_no_other_does(
    gateway: SimGateway, ctl: tuple[OtCtlClient, list[str]], caplog: pytest.LogCaptureFixture
) -> None:
    caplog.set_level("DEBUG")
    client, events = ctl
    commissioner = OtJoinerCommissioner(client)
    # Thread has started; the gateway takes a few seconds more to become the leader.
    deadline = time.monotonic() + 30
    while (await client.run("state")).raise_for_error().lines != ("leader",):
        assert time.monotonic() < deadline, "the simulated gateway never became the leader"
        await asyncio.sleep(1)

    good, wrong = gateway.eui64(2), gateway.eui64(3)
    await commissioner.add_joiner(good, SecretStr(CODE), 300)
    await commissioner.add_joiner(wrong, SecretStr(CODE), 300)
    assert await commissioner.state() == "active"

    joined = gateway.node(
        2, [("ifconfig up", 1), (f"joiner start {CODE}", 25), ("thread start", 15), ("state", 1)], timeout=60
    )
    refused = gateway.node(3, [("ifconfig up", 1), (f"joiner start {WRONG_CODE}", 25)], timeout=40)

    assert "Join success" in joined
    assert any(line.removeprefix("> ").strip() in {"child", "router"} for line in joined.splitlines())
    assert "Join success" not in refused
    assert "Join failed" in refused

    # The daemon reported the joiner's progress on the gateway's session, out
    # of band; the client took it out of the answers and handed it over.
    await commissioner.state()
    assert any("Joiner finalize" in event for event in events)

    await commissioner.remove_joiner(good)
    await commissioner.remove_joiner(wrong)

    assert CODE not in caplog.text
    assert CODE not in gateway.logs()
