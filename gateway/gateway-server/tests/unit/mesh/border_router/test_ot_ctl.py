# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The ot-daemon control-socket client: framing, errors, and one session at a time."""

from __future__ import annotations

import asyncio
import shutil
import socket
import tempfile
import threading
from pathlib import Path
from typing import TYPE_CHECKING

import pytest

from src.mesh.border_router.ot_ctl import (
    OtCtlBusyError,
    OtCtlClient,
    OtCtlCommandError,
    OtCtlTimeoutError,
    OtCtlUnavailableError,
)

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator

pytestmark = pytest.mark.unit


class FakeSession:
    """One daemon session: answers each command with scripted byte chunks.

    ``script`` maps a command to the chunks the daemon writes back; a chunk of
    ``b""`` is end-of-file, ``TimeoutError`` is a read that never completes.
    """

    def __init__(self, script: dict[str, list[bytes | type[TimeoutError]]], log: list[str]) -> None:
        self._script = script
        self._log = log
        self._pending: list[bytes | type[TimeoutError]] = []
        self.closed = False
        self.in_flight = False

    def settimeout(self, value: float | None, /) -> None:
        pass

    def sendall(self, data: bytes, /) -> None:
        assert not self.in_flight, "a second command was sent before the first was answered"
        command = data.decode().rstrip("\n")
        self._log.append(command)
        self._pending = list(self._script.get(command, [b"Error 35: InvalidCommand\r\n"]))
        self.in_flight = True

    def recv(self, bufsize: int, /) -> bytes:
        if not self._pending:
            raise TimeoutError
        chunk = self._pending.pop(0)
        if chunk is TimeoutError:
            raise TimeoutError
        assert isinstance(chunk, bytes)
        if b"Done" in chunk or b"Error " in chunk or chunk == b"":
            self.in_flight = False
        return chunk

    def close(self) -> None:
        self.closed = True


def _client(
    *sessions: dict[str, list[bytes | type[TimeoutError]]],
) -> tuple[OtCtlClient, list[str], list[FakeSession]]:
    log: list[str] = []
    opened: list[FakeSession] = []
    queue = list(sessions)

    def connect() -> FakeSession:
        if not queue:
            raise ConnectionRefusedError("no daemon")
        session = FakeSession(queue.pop(0), log)
        opened.append(session)
        return session

    return OtCtlClient("/run/openthread/test.sock", connect=connect), log, opened


def test_output_runs_until_done_without_prompt_or_line_endings() -> None:
    client, log, _ = _client({"state": [b"> leader\r\n", b"Done\r\n"]})
    response = client.run_sync("state")
    assert log == ["state"]
    assert response.ok
    assert response.lines == ("leader",)


def test_a_line_split_across_reads_is_reassembled() -> None:
    client, _, _ = _client({"extaddr": [b"8aa57d2c", b"603fe16c\r\nDo", b"ne\r\n"]})
    assert client.run_sync("extaddr").lines == ("8aa57d2c603fe16c",)


def test_an_error_line_ends_the_command_and_keeps_its_output() -> None:
    """meshdiag prints the routers that answered, then the error for the rest."""
    client, _, _ = _client(
        {
            "meshdiag topology": [
                b"id:02 rloc16:0x0800 ext-addr:8aa57d2c603fe16c ver:4 - me - leader\r\n",
                b"Error 28: ResponseTimeout\r\n",
            ]
        }
    )
    response = client.run_sync("meshdiag topology")
    assert not response.ok
    assert response.error == "Error 28: ResponseTimeout"
    assert response.lines == ("id:02 rloc16:0x0800 ext-addr:8aa57d2c603fe16c ver:4 - me - leader",)
    with pytest.raises(OtCtlCommandError, match="ResponseTimeout"):
        response.raise_for_error()


def test_the_session_is_reused_between_commands() -> None:
    client, log, opened = _client({"state": [b"leader\r\nDone\r\n"], "rloc16": [b"0800\r\nDone\r\n"]})
    client.run_sync("state")
    client.run_sync("rloc16")
    assert log == ["state", "rloc16"]
    assert len(opened) == 1


def test_a_session_closed_before_answering_is_retried_once() -> None:
    """Another ot-ctl connecting takes the daemon's only session from us."""
    client, log, opened = _client({"state": [b""]}, {"state": [b"leader\r\nDone\r\n"]})
    assert client.run_sync("state").lines == ("leader",)
    assert log == ["state", "state"]
    assert opened[0].closed


def test_a_session_closed_twice_is_unavailable() -> None:
    client, _, _ = _client({"state": [b""]}, {"state": [b""]})
    with pytest.raises(OtCtlUnavailableError, match="closed the session"):
        client.run_sync("state")


def test_a_session_closed_part_way_is_not_retried() -> None:
    client, log, _ = _client({"router table": [b"| ID |", b""]}, {"router table": [b"Done\r\n"]})
    with pytest.raises(OtCtlUnavailableError, match="part-way"):
        client.run_sync("router table")
    assert log == ["router table"]


def test_no_daemon_is_unavailable() -> None:
    client, _, _ = _client()
    with pytest.raises(OtCtlUnavailableError, match="not reachable"):
        client.run_sync("state")


def test_a_timeout_drops_the_session_so_late_output_cannot_leak() -> None:
    client, _, opened = _client({"meshdiag topology": [TimeoutError]}, {"state": [b"leader\r\nDone\r\n"]})
    with pytest.raises(OtCtlTimeoutError):
        client.run_sync("meshdiag topology", timeout=0.05)
    assert opened[0].closed
    assert client.run_sync("state").lines == ("leader",)
    assert len(opened) == 2


def test_one_command_line_at_a_time() -> None:
    client, _, _ = _client({})
    with pytest.raises(ValueError, match="one command line"):
        client.run_sync("state\nfactoryreset")


def test_commissioner_events_are_taken_out_of_the_answer_and_reported() -> None:
    """The daemon writes them when they happen, so they land in whichever answer is read next."""
    events: list[str] = []
    session_script: dict[str, list[bytes | type[TimeoutError]]] = {
        "state": [b"Commissioner: Joiner start 2a3b4c5d6e7f8091\r\n> leader\r\n", b"Commissioner: active\r\nDone\r\n"]
    }
    session = FakeSession(session_script, [])
    client = OtCtlClient("x", connect=lambda: session, on_event=events.append)
    assert client.run_sync("state").lines == ("leader",)
    assert events == ["Commissioner: Joiner start 2a3b4c5d6e7f8091", "Commissioner: active"]


def test_an_event_split_across_reads_is_read_whole_by_the_next_command() -> None:
    """The daemon writes one event line in several writes; part may follow a Done in the same read."""
    events: list[str] = []
    session_script: dict[str, list[bytes | type[TimeoutError]]] = {
        "commissioner start": [b"Done\r\n> Commissioner: Joiner connect 2a3b"],
        "commissioner state": [b"4c5d6e7f8091\r\n> Commissioner: active", b"\r\nactive\r\nDone\r\n"],
    }
    session = FakeSession(session_script, [])
    client = OtCtlClient("x", connect=lambda: session, on_event=events.append)
    assert client.run_sync("commissioner start").ok
    assert client.run_sync("commissioner state").lines == ("active",)
    assert events == ["Commissioner: Joiner connect 2a3b4c5d6e7f8091", "Commissioner: active"]


def test_an_event_after_done_in_the_same_read_is_reported() -> None:
    events: list[str] = []
    session_script: dict[str, list[bytes | type[TimeoutError]]] = {
        "state": [b"leader\r\nDone\r\nCommissioner: Joiner end 2a3b4c5d6e7f8091\r\n"],
        "channel": [b"25\r\nDone\r\n"],
    }
    session = FakeSession(session_script, [])
    client = OtCtlClient("x", connect=lambda: session, on_event=events.append)
    assert client.run_sync("state").lines == ("leader",)
    assert client.run_sync("channel").lines == ("25",)
    assert events == ["Commissioner: Joiner end 2a3b4c5d6e7f8091"]


def test_commissioner_events_are_logged_by_default(caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level("INFO")
    client, _, _ = _client({"state": [b"Commissioner: Joiner end 2a3b4c5d6e7f8091\r\nleader\r\nDone\r\n"]})
    assert client.run_sync("state").lines == ("leader",)
    assert "Commissioner: Joiner end 2a3b4c5d6e7f8091" in caplog.text


SECRET_COMMAND = "commissioner joiner add 18b4300000000002 J01NME 600"
REDACTED = "commissioner joiner add 18b4300000000002 <joining code> 600"


def test_a_redacted_command_is_sent_as_is_and_named_by_its_redacted_text() -> None:
    client, log, _ = _client({SECRET_COMMAND: [b"Error 7: InvalidArgs\r\n"]})
    response = client.run_sync(SECRET_COMMAND, redacted=REDACTED)
    assert log == [SECRET_COMMAND]
    assert response.command == REDACTED
    with pytest.raises(OtCtlCommandError) as raised:
        response.raise_for_error()
    assert "J01NME" not in str(raised.value)


@pytest.mark.parametrize(
    ("sessions", "error"),
    [
        (({SECRET_COMMAND: [TimeoutError]},), OtCtlTimeoutError),
        (({SECRET_COMMAND: [b""]}, {SECRET_COMMAND: [b""]}), OtCtlUnavailableError),
        (({SECRET_COMMAND: [b"partial", b""]},), OtCtlUnavailableError),
    ],
)
def test_no_error_names_a_redacted_command_as_sent(sessions: tuple[dict, ...], error: type[Exception]) -> None:
    client, _, _ = _client(*sessions)
    with pytest.raises(error) as raised:
        client.run_sync(SECRET_COMMAND, timeout=0.05, redacted=REDACTED)
    assert "J01NME" not in str(raised.value)
    assert "<joining code>" in str(raised.value)


def test_a_busy_session_does_not_name_a_redacted_command() -> None:
    client, _, _ = _client({})
    client._lock.acquire()
    try:
        with pytest.raises(OtCtlBusyError) as raised:
            client.run_sync(SECRET_COMMAND, lock_timeout=0.01, redacted=REDACTED)
    finally:
        client._lock.release()
    assert "J01NME" not in str(raised.value)


def test_a_busy_session_is_reported_to_a_caller_that_will_not_wait() -> None:
    client, _, _ = _client({"state": [b"leader\r\nDone\r\n"]})
    client._lock.acquire()
    try:
        with pytest.raises(OtCtlBusyError):
            client.run_sync("state", lock_timeout=0.01)
    finally:
        client._lock.release()


async def test_concurrent_commands_never_interleave() -> None:
    """FakeSession asserts if a command is sent while another is unanswered."""
    gate = threading.Event()

    class SlowSession(FakeSession):
        def recv(self, bufsize: int, /) -> bytes:
            gate.wait(1.0)
            return super().recv(bufsize)

    log: list[str] = []
    script: dict[str, list[bytes | type[TimeoutError]]] = {
        "router table": [b"| ID |\r\n", b"Done\r\n"],
        "child table": [b"| ID |\r\n", b"Done\r\n"],
    }
    session = SlowSession(script, log)
    client = OtCtlClient("x", connect=lambda: session)
    first = asyncio.create_task(client.run("router table"))
    second = asyncio.create_task(client.run("child table"))
    await asyncio.sleep(0.05)
    gate.set()
    results = await asyncio.gather(first, second)
    assert [r.command for r in results] == ["router table", "child table"]
    assert sorted(log) == ["child table", "router table"]


# -- a real UNIX socket, to prove the default connector ---------------------


@pytest.fixture
def daemon_socket() -> Iterator[tuple[str, Callable[[], list[str]]]]:
    """A one-shot fake ot-daemon on a real UNIX socket.

    macOS caps a socket path at 104 bytes, and pytest's tmp_path is longer, so
    the socket lives in a short directory under /tmp.
    """
    directory = tempfile.mkdtemp(prefix="otctl", dir="/tmp")
    path = str(Path(directory) / "s.sock")
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(1)
    received: list[str] = []

    def serve() -> None:
        conn, _ = server.accept()
        with conn:
            data = b""
            while not data.endswith(b"\n"):
                data += conn.recv(64)
            received.append(data.decode())
            conn.sendall(b"> 0x0800\r\nDone\r\n")

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        yield path, lambda: received
    finally:
        server.close()
        thread.join(1.0)
        shutil.rmtree(directory, ignore_errors=True)


def test_the_default_connector_speaks_to_a_unix_socket(daemon_socket: tuple[str, Callable[[], list[str]]]) -> None:
    path, received = daemon_socket
    client = OtCtlClient(path)
    try:
        assert client.run_sync("rloc16").lines == ("0x0800",)
    finally:
        client.close()
    assert received() == ["rloc16\n"]


def test_a_missing_socket_is_unavailable() -> None:
    client = OtCtlClient("/tmp/no-such-ot-daemon.sock")  # noqa: S108 — must not exist
    with pytest.raises(OtCtlUnavailableError, match="not reachable"):
        client.run_sync("state")
