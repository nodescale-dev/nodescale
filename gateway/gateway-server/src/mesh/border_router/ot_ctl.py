# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A client for OpenThread's ``ot-daemon`` control socket — ``ot-ctl`` without the binary.

``ot-daemon`` serves its CLI on a UNIX stream socket
(``/run/openthread/openthread-wpan0.sock`` in the gateway's image). ``ot-ctl``
is a thin client for it, and this module speaks the same protocol, so
gateway-server needs the socket mounted and nothing installed. The protocol,
from OpenThread's ``src/posix/client.cpp``:

* write one command line, newline-terminated;
* read output lines until one *begins* with ``Done`` or ``Error `` — the
  daemon's end-of-command markers. A line may start with the CLI prompt
  ``"> "``, which is not output and is dropped.

Two properties of the daemon shape this client:

* **One session at a time.** ``ot-daemon`` accepts a single connection; a new
  one closes the old (``src/posix/platform/daemon.cpp``). Every command the
  gateway sends therefore goes through one lock — the async and the synchronous
  paths share it — and an operator's ``ot-ctl`` in the container can still cut
  a command short. That surfaces as end-of-file, which the client retries once
  when nothing had been read yet.
* **Some commands answer late.** ``meshdiag topology`` and
  ``networkdiagnostic get`` return only when the mesh has answered (a fixed 5 s
  for a network-diagnostic query). Callers pass a timeout longer than the
  daemon's own; on a timeout the session is closed, because the daemon would
  otherwise deliver the late output to the next command.
* **Some output is no command's.** While the gateway is the network's
  commissioner the daemon writes its state changes and each joiner's progress
  (``Commissioner: active``, ``Commissioner: Joiner connect <id>``) to the
  session whenever they happen, so they arrive ahead of, or amid, the next
  command's answer, and one line may come in several writes. The client takes
  every line that begins ``Commissioner: `` out of the answer and logs it, and
  keeps the start of one that follows a command's ``Done`` in the same read for
  the next command, so a line split across reads is still read whole.

A command that carries a secret (a joiner's joining code) is sent with
``redacted``: the text every error message and the response name it by, so the
line itself is never in an exception, a log line or a response.
"""

from __future__ import annotations

import asyncio
import contextlib
import logging
import socket
import threading
import time
from dataclasses import dataclass
from typing import TYPE_CHECKING, Protocol

if TYPE_CHECKING:
    from collections.abc import Callable

#: Where the gateway's openthread image puts the daemon socket for ``wpan0``.
DEFAULT_OT_CTL_SOCKET = "/run/openthread/openthread-wpan0.sock"

#: A plain CLI command answers in milliseconds; this bounds a daemon that is
#: alive but wedged.
DEFAULT_TIMEOUT_S = 5.0

_PROMPT = "> "

#: How the daemon begins a line it writes on its own while the commissioner runs.
_COMMISSIONER_EVENT = "Commissioner: "

log = logging.getLogger(__name__)


class OtCtlError(Exception):
    """Anything that kept a command from getting an answer."""


class OtCtlUnavailableError(OtCtlError):
    """The daemon is not there: no socket, connection refused, or the session closed."""


class OtCtlTimeoutError(OtCtlError):
    """The daemon took longer than the caller allowed."""


class OtCtlBusyError(OtCtlError):
    """Another command held the session for longer than the caller would wait."""


class OtCtlCommandError(OtCtlError):
    """The daemon answered ``Error N: ...``."""

    def __init__(self, response: OtCtlResponse) -> None:
        super().__init__(f"{response.command!r}: {response.error}")
        self.response = response


@dataclass(frozen=True)
class OtCtlResponse:
    """One command's output.

    Attributes:
        command: The command line sent, or its ``redacted`` text when it
            carried a secret.
        lines: The output lines, prompt and line endings removed, without the
            closing ``Done`` / ``Error`` line.
        error: The closing ``Error N: Message`` line, or ``None`` when the
            command ended with ``Done``. A command that fails part-way (a
            ``meshdiag topology`` whose routers did not all answer) still
            carries the output it produced before the error.
    """

    command: str
    lines: tuple[str, ...]
    error: str | None = None

    @property
    def ok(self) -> bool:
        return self.error is None

    def raise_for_error(self) -> OtCtlResponse:
        """This response, or ``OtCtlCommandError`` if it ended in an error."""
        if self.error is not None:
            raise OtCtlCommandError(self)
        return self


class Connection(Protocol):
    """The slice of a socket this client uses; tests substitute a fake."""

    def settimeout(self, value: float | None, /) -> None: ...
    def sendall(self, data: bytes, /) -> None: ...
    def recv(self, bufsize: int, /) -> bytes: ...
    def close(self) -> None: ...


def _unix_connector(path: str) -> Callable[[], Connection]:
    def connect() -> Connection:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(path)
        except BaseException:
            sock.close()
            raise
        return sock

    return connect


def _is_end(line: str) -> bool:
    return line.startswith(("Done", "Error "))


class OtCtlClient:
    """Serialized access to one ``ot-daemon``.

    Args:
        socket_path: The daemon's control socket.
        connect: Opens a session. Defaults to connecting to ``socket_path``.
        on_event: Receives each line the daemon wrote on its own (see the
            module's notes). Defaults to an info log line.
    """

    def __init__(
        self,
        socket_path: str = DEFAULT_OT_CTL_SOCKET,
        *,
        connect: Callable[[], Connection] | None = None,
        on_event: Callable[[str], None] | None = None,
    ) -> None:
        self.socket_path = socket_path
        self._connect = connect if connect is not None else _unix_connector(socket_path)
        self._on_event = on_event if on_event is not None else _log_event
        self._conn: Connection | None = None
        # What followed the last command's closing line in the same read.
        self._pending = ""
        self._lock = threading.Lock()

    async def run(
        self,
        command: str,
        *,
        timeout: float = DEFAULT_TIMEOUT_S,
        lock_timeout: float | None = None,
        redacted: str | None = None,
    ) -> OtCtlResponse:
        """Run ``command``, waiting for any command already in flight first (``run_sync``'s ``lock_timeout``)."""
        return await asyncio.to_thread(
            self.run_sync, command, timeout=timeout, lock_timeout=lock_timeout, redacted=redacted
        )

    def run_sync(
        self,
        command: str,
        *,
        timeout: float = DEFAULT_TIMEOUT_S,
        lock_timeout: float | None = None,
        redacted: str | None = None,
    ) -> OtCtlResponse:
        """Run ``command`` on the calling thread.

        Args:
            command: One CLI command line.
            timeout: How long the daemon has to finish answering.
            lock_timeout: How long to wait for a command already in flight;
                ``None`` waits for it. A caller that must not wait behind a
                long command (the RCP status probe) passes a small value and
                handles ``OtCtlBusyError``.
            redacted: What errors and the response call the command, for a
                command that carries a secret; ``None`` names it as sent.

        Raises:
            OtCtlUnavailableError: The daemon is not reachable.
            OtCtlTimeoutError: It did not finish answering in time.
            OtCtlBusyError: The session stayed busy past ``lock_timeout``.
        """
        label = command if redacted is None else redacted
        if "\n" in command or "\r" in command:
            raise ValueError(f"one command line at a time, got {label!r}")
        acquired = self._lock.acquire(timeout=-1 if lock_timeout is None else lock_timeout)
        if not acquired:
            raise OtCtlBusyError(f"ot-daemon session busy; {label!r} not sent")
        try:
            return self._exchange(command, label, timeout)
        finally:
            self._lock.release()

    def close(self) -> None:
        with self._lock:
            self._drop()

    # -- internals (lock held) --------------------------------------------

    def _drop(self) -> None:
        if self._conn is not None:
            with contextlib.suppress(OSError):
                self._conn.close()
            self._conn = None
        self._pending = ""

    def _session(self) -> Connection:
        if self._conn is None:
            try:
                self._conn = self._connect()
            except (FileNotFoundError, ConnectionRefusedError) as exc:
                raise OtCtlUnavailableError(f"ot-daemon not reachable at {self.socket_path}: {exc}") from exc
            except OSError as exc:
                raise OtCtlUnavailableError(f"cannot open ot-daemon session at {self.socket_path}: {exc}") from exc
        return self._conn

    def _exchange(self, command: str, label: str, timeout: float) -> OtCtlResponse:
        # A session the daemon closed (another client connected, or the
        # daemon restarted) shows up as end-of-file before any output. The
        # command never ran, so it is sent once more on a fresh session.
        for attempt in (1, 2):
            conn = self._session()
            try:
                return self._send_and_read(conn, command, label, timeout)
            except _SessionClosedEarlyError as exc:
                self._drop()
                if attempt == 2:
                    raise OtCtlUnavailableError(f"ot-daemon closed the session: {label!r}") from exc
            except OtCtlTimeoutError:
                # Late output would be read as the next command's answer.
                self._drop()
                raise
            except OSError as exc:
                self._drop()
                raise OtCtlUnavailableError(f"ot-daemon session failed during {label!r}: {exc}") from exc
        raise AssertionError("unreachable")  # pragma: no cover

    def _send_and_read(self, conn: Connection, command: str, label: str, timeout: float) -> OtCtlResponse:
        deadline = time.monotonic() + timeout
        conn.settimeout(timeout)
        conn.sendall(f"{command}\n".encode())
        buffer = self._pending
        self._pending = ""
        lines: list[str] = []
        received_any = False
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise OtCtlTimeoutError(f"ot-daemon did not finish {label!r} within {timeout:g} s")
            conn.settimeout(remaining)
            try:
                chunk = conn.recv(4096)
            except TimeoutError as exc:
                raise OtCtlTimeoutError(f"ot-daemon did not finish {label!r} within {timeout:g} s") from exc
            if not chunk:
                if received_any:
                    raise OtCtlUnavailableError(f"ot-daemon closed the session part-way through {label!r}")
                raise _SessionClosedEarlyError
            received_any = True
            buffer += chunk.decode("utf-8", errors="replace")
            *complete, buffer = buffer.split("\n")
            for i, raw in enumerate(complete):
                line = raw.rstrip("\r")
                line = line.removeprefix(_PROMPT)
                if line.startswith(_COMMISSIONER_EVENT):
                    self._on_event(line)
                    continue
                if _is_end(line):
                    error = None if line.startswith("Done") else line
                    self._after_end(complete[i + 1 :], buffer)
                    return OtCtlResponse(command=label, lines=tuple(lines), error=error)
                lines.append(line)


    def _after_end(self, complete: list[str], partial: str) -> None:
        # What came after a command's closing line in the same read is no
        # command's answer: report its events now, and keep a partial line that
        # may be the start of one for the next command to read whole. Anything
        # else is dropped, so it can never end or join the next answer.
        for raw in complete:
            line = raw.rstrip("\r").removeprefix(_PROMPT)
            if line.startswith(_COMMISSIONER_EVENT):
                self._on_event(line)
        text = partial.removeprefix(_PROMPT)
        if _PROMPT.startswith(partial) or text.startswith(_COMMISSIONER_EVENT) or _COMMISSIONER_EVENT.startswith(text):
            self._pending = partial


def _log_event(line: str) -> None:
    log.info("ot-daemon: %s", line)


class _SessionClosedEarlyError(Exception):
    """End-of-file before any output: the command was never answered."""
