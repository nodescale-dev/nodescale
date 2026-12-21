# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A fake ``ot-daemon`` session that answers the commissioner commands as the pinned OpenThread does.

``commissioner start`` writes ``Commissioner: petitioning`` before its
``Done``, as the daemon does, and the commissioner turns active after
``petition_reads`` more ``commissioner state`` reads. Every command line sent
is in ``sent``; a test checks it, and nothing else, for the joining code.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from src.mesh.border_router.ot_ctl import OtCtlClient


@dataclass
class FakeCommissionerDaemon:
    attached: bool = True
    has_commissioner: bool = True
    state: str = "disabled"
    #: ``commissioner state`` reads that still answer ``petitioning`` after a start.
    petition_reads: int = 1
    #: What the next ``commissioner start`` answers instead of starting (``Error 13: InvalidState``).
    start_error: str | None = None
    #: How many joiners fit before ``joiner add`` answers ``NoBufs``.
    capacity: int = 16
    #: EUI-64 -> (code, timeout), as the daemon holds them.
    joiners: dict[str, tuple[str, int]] = field(default_factory=dict)
    sent: list[str] = field(default_factory=list)
    #: Lines the daemon writes on its own, ahead of the next answer.
    unsolicited: list[str] = field(default_factory=list)

    def answer(self, command: str) -> list[str]:
        words = command.split()
        if words[0] != "commissioner" or not self.has_commissioner:
            return ["Error 35: InvalidCommand"]
        verb = words[1]
        if verb == "state":
            if self.state == "petitioning":
                if self.petition_reads <= 0:
                    self.state = "active"
                else:
                    self.petition_reads -= 1
            return [self.state, "Done"]
        if verb == "start":
            if self.start_error is not None:
                return [self.start_error]
            if not self.attached:
                return ["Error 13: InvalidState"]
            if self.state != "disabled":
                return ["Error 24: Already"]
            self.state = "petitioning"
            return ["Commissioner: petitioning", "Done"]
        if verb == "joiner" and words[2] == "add":
            if self.state != "active":
                return ["Error 13: InvalidState"]
            eui64, code, timeout = words[3], words[4], int(words[5])
            if eui64 not in self.joiners and len(self.joiners) >= self.capacity:
                return ["Error 3: NoBufs"]
            self.joiners[eui64] = (code, timeout)
            return ["Done"]
        if verb == "joiner" and words[2] == "remove":
            if self.state != "active":
                return ["Error 13: InvalidState"]
            if self.joiners.pop(words[3], None) is None:
                return ["Error 23: NotFound"]
            return ["Done"]
        return ["Error 7: InvalidArgs"]

    def client(self) -> OtCtlClient:
        return OtCtlClient("/run/openthread/test.sock", connect=lambda: _Session(self))


class _Session:
    def __init__(self, daemon: FakeCommissionerDaemon) -> None:
        self._daemon = daemon
        self._pending = b""

    def settimeout(self, value: float | None, /) -> None:
        pass

    def sendall(self, data: bytes, /) -> None:
        command = data.decode().rstrip("\n")
        self._daemon.sent.append(command)
        lines = [*self._daemon.unsolicited, *self._daemon.answer(command)]
        self._daemon.unsolicited.clear()
        self._pending = "".join(f"> {line}\r\n" for line in lines).encode()

    def recv(self, bufsize: int, /) -> bytes:
        chunk, self._pending = self._pending[:bufsize], self._pending[bufsize:]
        if not chunk:
            raise TimeoutError
        return chunk

    def close(self) -> None:
        pass
