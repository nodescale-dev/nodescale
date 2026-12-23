# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Shared pytest configuration for every gateway-server suite."""

import os
import shutil
import sys
import tempfile
from collections.abc import Generator
from pathlib import Path
from typing import Any

import pytest

# Add parent directory to path so imports work correctly
project_root = Path(__file__).parent.parent
if str(project_root) not in sys.path:
    sys.path.insert(0, str(project_root))

_db_dir: str | None = None

# Set beside DB_URL when this conftest chose the database, so a pytest-xdist
# worker, which inherits the controller's environment, can tell the
# controller's choice (replaced) from the caller's (kept).
_DB_OWNED = "GATEWAY_TESTS_DB_OWNED"


def pytest_configure(config: pytest.Config) -> None:
    """Give each pytest process a database of its own.

    The settings default is ``iot_gateway.db`` in the working
    directory, the same file a developer's local gateway server keeps open; a
    test that boots the app without setting ``DB_URL`` would share it, and fail
    with "disk I/O error" while that server runs. Each process gets its own
    file, the xdist controller and every worker: the app migrates its database
    on first boot, and two workers migrating one file at once meet each other's
    half-built schema ("table ... already exists", "duplicate column name").
    A ``DB_URL`` the caller set (the e2e harness, the snapshot helper) still
    wins, in every process.
    """
    global _db_dir
    if _db_dir is None and ("DB_URL" not in os.environ or os.environ.get(_DB_OWNED) == "1"):
        worker = getattr(config, "workerinput", {}).get("workerid", "main")
        _db_dir = tempfile.mkdtemp(prefix=f"gateway-tests-{worker}-")
        os.environ["DB_URL"] = f"sqlite:///{_db_dir}/iot_gateway.db"
        os.environ[_DB_OWNED] = "1"


def pytest_unconfigure(config: pytest.Config) -> None:
    global _db_dir
    if _db_dir is not None:
        os.environ.pop("DB_URL", None)
        os.environ.pop(_DB_OWNED, None)
        shutil.rmtree(_db_dir, ignore_errors=True)
        _db_dir = None


@pytest.fixture(autouse=True)
def reset_process_globals() -> None:
    """Return process-global state to its start-of-run value before each test.

    The app is rebuilt per test, but these live outside it and survive for the
    life of the interpreter, so whatever the previous test left behind is what
    the next one starts from. That is the difference between a test that passes
    alone and the same test failing in a sequential run.

    Registered here rather than in a suite-local conftest so unit, e2e, and
    snapshot tests all get the same guarantee. Anything else module-global and
    mutable belongs in this list.
    """
    # A pack's own process-global state is reset by its test plugin, which a
    # product running these fixtures loads from its own conftest
    # (tests/README.md, "Running these tests against a product's packs").

    # Consecutive handler-failure counts, surfaced by the health endpoint.
    from src.core.devices.use_cases.handlers.poll_orchestration import (
        reset_handler_health,
    )

    reset_handler_health()

    # The view-model flag memo. It is process-wide so it outlives the
    # request-scoped settings service, which also makes it outlive the app: a
    # test would otherwise read the previous test's flag for up to 30 s.
    from src.core.gateway.use_cases.services.gateway_settings_service import (
        view_model_flag_cache,
    )

    view_model_flag_cache().invalidate()

    # The simulation generator, so every test draws the same sequence
    # regardless of how many draws the tests before it consumed.
    from src.simulation.sim_random import reseed_simulation

    reseed_simulation()

    # The mock-node template registry. Building an app composes it for that
    # app's packs, so a test that built an app with other packs would leave
    # every later harness building nodes from them. Compose the default test
    # packs (tests/_products.py: the reference application's, or the ones a
    # product set) afresh; a test that composes others does so after this runs.
    from src.simulation.mock.scenarios.factory import NodeFactory
    from tests._products import default_test_packs

    test_packs = default_test_packs()
    NodeFactory.compose(packs=test_packs)
    # The read-path meter's cumulative counters, so a test reading the totals
    # (the diagnostics route does) sees only its own work.
    from src.core.shared.read_path_meter import METER

    METER.reset()

    # Each device's learned alarm views, recorded by the alarm handler from the
    # bundle the node runs: a later test would read another test's node's ack
    # property and bit severities.
    from src.core.alarms.learned_alarms import LEARNED_ALARMS

    LEARNED_ALARMS.reset()

    # The registries a composition fills from its packs: the view-model
    # builders, the device kinds (with the classification cached from them and
    # the latch that refuses a kind once they are read), the alarm catalog,
    # the values the packs add to the open vocabularies (with the members each
    # enum made for them) and the write policies. A test that built another
    # product's app would leave its entries for the next. Return each to the
    # core's and install the default test product's, as its app would, so a
    # test that classifies a device or builds a view model without building an
    # app gets that product's.
    from src.composition.pack_registries import reset_to

    reset_to(test_packs)

    # The event loop policy. Starting a uvicorn server installs uvloop's for
    # the whole process, so every later asyncio.run would run on uvloop.
    import asyncio

    asyncio.set_event_loop_policy(None)


_TEST_MACHINE_ID = "0123456789abcdef" * 2


@pytest.fixture(autouse=True)
def fixed_machine_id(monkeypatch: pytest.MonkeyPatch) -> None:
    """Give every test the same machine id, whatever host it runs on.

    The gateway's serial is its machine id, read from ``/etc/machine-id``.
    Every gateway has that file; a CI container may not, and py-machineid's
    fallback (the Docker container id) is absent on a hosted CI runner. The
    serial code still runs; only the read of the host is replaced. Tests that
    exercise the read itself patch ``machineid`` inside their own scope.
    """
    import machineid

    monkeypatch.setattr(machineid, "id", lambda *_args, **_kwargs: _TEST_MACHINE_ID)


@pytest.fixture(autouse=True)
def ipv6_literals_resolve_without_a_network(monkeypatch: pytest.MonkeyPatch) -> None:
    """Let aiocoap bind and send to ``::1`` on a host with no IPv6 network.

    aiocoap resolves every address with ``AI_ADDRCONFIG`` (a workaround for
    glibc bug 12377). That flag ignores loopback, so on a host whose only IPv6
    address is ``::1`` the lookup fails and aiocoap raises "No local bindable
    address found for ::1". A hosted CI runner is such a host. A gateway never
    is: its mesh interface always has an IPv6 address, so the filter never
    changes the result there.

    For an IPv6 address written as digits, resolve it directly; the sockets,
    retransmits and kernel errors the tests exercise are untouched. Host names
    and IPv4 addresses still go through aiocoap's own lookup.
    """
    import ipaddress
    import socket

    from aiocoap.transports import udp6

    routechecked = udp6.getaddrinfo

    async def literal_aware(loop: Any, log: Any, host: str, port: int) -> Any:
        try:
            ipaddress.IPv6Address(host)
        except ValueError:
            async for sockaddr in routechecked(loop, log, host, port):
                yield sockaddr
            return
        for *_, sockaddr in await loop.getaddrinfo(
            host,
            port,
            family=socket.AF_INET6,
            type=socket.SOCK_DGRAM,
            proto=socket.IPPROTO_UDP,
            flags=socket.AI_NUMERICHOST,
        ):
            yield sockaddr

    monkeypatch.setattr(udp6, "getaddrinfo", literal_aware)


@pytest.fixture(autouse=True)
def cleanup_database(request: Any) -> Generator[Any, None, None]:
    """Ensure database is clean between tests.

    This fixture automatically rolls back database transactions after each test
    to prevent state persistence that causes test isolation failures.
    """
    yield

    # Safely rollback db_session if it exists
    if "db_session" in request.fixturenames:
        try:
            db_session = request.getfixturevalue("db_session")
            if db_session is not None:
                db_session.rollback()
        except (AttributeError, AssertionError):
            # Session already torn down, nothing to clean
            pass


def pytest_terminal_summary(terminalreporter: Any) -> None:
    """Print every measurement a test recorded as ``latency.<name>``.

    A test calls ``record_property("latency.<name>", seconds)``; the value
    rides its report back from the xdist worker, so the summary shows it on
    every run, passing or failing, where a print from a passing test is
    captured and lost. CI's log then holds the spread its bounds are set from.
    """
    lines = []
    for outcome in ("passed", "failed"):
        for report in terminalreporter.getreports(outcome):
            if report.when != "call":
                continue
            for name, value in report.user_properties:
                if name.startswith("latency."):
                    lines.append(f"{name[len('latency.') :]} = {value} s  ({outcome}: {report.nodeid})")
    if lines:
        terminalreporter.section("recorded latencies")
        for line in lines:
            terminalreporter.line(line)
