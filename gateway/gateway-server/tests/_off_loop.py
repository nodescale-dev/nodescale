# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Proof that a blocking call runs off the event loop while the loop goes on running.

The gateway serves every request, poll and timer from one event loop, so blocking work (a lock
wait, a password hash, an fsync, a large read, a probe) belongs in a worker thread. A test wraps
the blocking call in ``Held``. Each call records whether it ran on an event loop's thread, and
one that did not holds its thread until the loop has run a callback the call scheduled, then
does the real work:

- ``on_loop`` says, per call, whether the call ran on a loop's thread, where it would block
  every other coroutine for as long as it takes;
- ``loop_ran`` says, per call, whether the loop ran while the call was in flight. It is checked
  once, after the call starts and before *fn* runs, not over the whole call. It is false for a
  call on the loop, and for a call in a worker thread that the loop sat waiting for (a future's
  ``result()`` on the loop, say): that loop cannot run the callback until the call returns.

No clock is read, so neither answer depends on how fast or how loaded the machine is.
"""

from __future__ import annotations

import asyncio
import threading
from typing import TYPE_CHECKING, Any, Generic, TypeVar

if TYPE_CHECKING:
    from collections.abc import Callable

T = TypeVar("T")

#: How long a call off the loop waits for the loop to run its callback. It bounds only a test
#: that fails: a free loop runs the callback at its next turn, which takes far less than this
#: however loaded the machine, while a loop that waits for the call never runs it, and the call
#: then gives up, records ``False`` and goes on rather than leaving the test stuck.
LOOP_WAIT_S = 10.0


def _on_a_loop() -> bool:
    try:
        asyncio.get_running_loop()
    except RuntimeError:
        return False
    return True


class Held(Generic[T]):
    """*fn*, but each call off the loop first waits for the loop to run; see the module docstring.

    Make it on the event loop that runs the code under test: it keeps that loop to schedule its
    callbacks on.
    """

    def __init__(self, fn: Callable[..., T]) -> None:
        self._fn = fn
        self._loop = asyncio.get_running_loop()
        self.on_loop: list[bool] = []
        self.loop_ran: list[bool] = []

    def __call__(self, *args: Any, **kwargs: Any) -> T:
        if _on_a_loop():
            # Waiting here for the loop would wait for this very thread.
            self.on_loop.append(True)
            self.loop_ran.append(False)
        else:
            ran = threading.Event()
            self._loop.call_soon_threadsafe(ran.set)
            self.on_loop.append(False)
            self.loop_ran.append(ran.wait(LOOP_WAIT_S))
        return self._fn(*args, **kwargs)
