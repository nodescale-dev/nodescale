# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A node on a laptop: an application's code running on fakes of the core's services.

``Node`` loads an application the way the bundle tool collects it (its modules, the libraries
``app.json`` names, the ``nodescale_features`` modules it imports or declares), and runs it under
CPython with fakes in place of ``nodescale``, ``machine``, ``board``, ``time`` and ``micropython``,
and a few MicroPython additions to ``asyncio``. The application's tasks run on an event loop
with a virtual clock. The test plays the gateway and the world: it writes properties, reads
them back, acknowledges alarms, takes the network down and up, and attaches devices to buses.

What the fakes cannot show needs a real node: the MicroPython VM itself, ``.mpy`` loading, the
heap's limits, native code and timing.
"""

from __future__ import annotations

import asyncio
import builtins
import errno
import os
from collections.abc import Callable
from types import ModuleType
from typing import Any

from .clock import VirtualClockLoop
from .datamodel import DataModel

HERE = os.path.dirname(os.path.abspath(__file__))
FAKES = os.path.join(os.path.dirname(HERE), "fakes")
#: Module name -> its fake's file under fakes/. Each node loads its own copies.
FAKE_MODULES = {
    "nodescale": "nodescale/__init__.py",
    "nodescale.sys": "nodescale/sys.py",
    "nodescale.dm": "nodescale/dm.py",
    "nodescale.cli": "nodescale/cli.py",
    "nodescale.net": "nodescale/net.py",
    "nodescale.nv": "nodescale/nv.py",
    "nodescale.led": "nodescale/led.py",
    "nodescale.ble": "nodescale/ble.py",
    "nodescale.safe": "nodescale/safe.py",
    "machine": "machine.py",
    "board": "board.py",
    "time": "time.py",
    "micropython": "micropython.py",
    "asyncio": "asyncio.py",
}
#: The default trial, in seconds, when app.json gives none.
DEFAULT_TRIAL = 60


class AppCrashed(Exception):
    """The application raised out of ``main.py`` or out of its main task."""


class TrialFailed(Exception):
    """The application did not call ``nodescale.sys.ready()`` within its trial."""


class _Exit(BaseException):
    """``nodescale.sys.restart_app()`` and ``machine.soft_reset()``: the VM unwinds."""


class Node:
    """One node running one application. See the module's docstring.

    :param app_dir: the application's folder (it holds ``app.json``).
    :param substitutes: libraries to carry in place of others, as the bundle tool's
        ``--substitute``: ``{"sht4x.py": "sht4x_sim.py"}``.
    :param network: ``"wisun"`` or ``"thread"``; default the first of ``app.json``'s networks.
    :param utc_ms: the gateway's clock at the start, or ``None`` for a node that has not heard
        the gateway yet.
    :param unique_id: the node's EUI-64.
    :param secure: a secure build: ``nodescale.cli.run()`` runs only the lines a secure node
        answers over the mesh, as a secure node does.
    """

    def __init__(
        self,
        app_dir: str | os.PathLike[str],
        *,
        substitutes: dict[str, str] | None = None,
        network: str | None = None,
        utc_ms: int | None = 1_767_225_600_000,
        unique_id: bytes = bytes.fromhex("0011223344556677"),
        secure: bool = False,
    ) -> None:
        from ..cli import bundle_tool

        self.app_dir = os.path.abspath(app_dir)
        name = os.path.basename(self.app_dir)
        tool = bundle_tool()
        try:
            self.meta, files = tool.collect(name, substitutes or {}, os.path.dirname(self.app_dir))
        except SystemExit as e:
            raise ValueError(str(e.code)) from None
        self.trial = int(self.meta.get("trial", DEFAULT_TRIAL))
        self._sources: dict[str, tuple[str, bytes]] = {}
        for path, src in files:
            if not path.endswith(".py"):
                continue
            module = path[4:] if path.startswith("lib/") else path
            module = module[:-3].replace("/", ".")
            if module.endswith(".__init__"):
                module = module[: -len(".__init__")]
            body = src if isinstance(src, bytes) else open(src, "rb").read()
            self._sources["__main__" if module == "main" else module] = (path, body)

        self.loop = VirtualClockLoop()
        self.loop.set_exception_handler(self._loop_error)
        self.dm = DataModel(self.call_soon)
        self.utc0_ms = utc_ms
        self.unique_id = unique_id
        self.secure = secure
        self.versions = {"core": "laptop fakes", "micropython": "CPython"}
        self.reset_cause = "POR"
        self.logs: list[tuple[int, str]] = []
        self.errors: list[BaseException] = []
        self.ready_at: float | None = None
        self.commands: dict[str, tuple[Callable[[str], Any], str]] = {}
        self.core_commands: dict[str, str | Callable[[str], str]] = {}
        #: The ``dm.batch()`` blocks open now.
        self.batch_depth = 0
        self.nv: dict[int, bytes] = {}
        networks = self.meta.get("networks") or ["wisun"]
        self.network = network or networks[0]
        self.net_state = "up"
        self.net_registered = True
        self.net_callback: Callable[[str, bool], Any] | None = None
        #: When the gateway was last heard, on the clock; ``None`` while it is heard all the time.
        self.heard_at: float | None = None
        #: The status word the gateway's advertisements carry; ``None`` before the first.
        self.gateway_word: int | None = None
        self.led_state = 0
        self.led_pattern = (500, 500)
        self.ble_scan: dict[str, Any] | None = None
        self.ble_advert: dict[str, Any] | None = None
        self.ble_callback: Callable[[Any], Any] | None = None
        #: The listen the coprocessor runs, which ``ble.listening()`` reports (a node's core sees
        #: it within 2 s; the fake at once); ``None`` plays a coprocessor that restarted and
        #: forgot it.
        self.ble_listen: dict[str, Any] | None = None
        #: Whether the coprocessor accepts ``ble.listen()``: false plays one that refuses it, or a
        #: link that is down. The call then raises ``OSError`` and ``ble_listen`` stays as it was.
        self.ble_accepts = True
        #: Whether the coprocessor's BLE scanner starts: false plays a BLE stack that has not
        #: booted or refuses. A listen then raises ``OSError``, and a listen or a scan drops the
        #: listen that ran, as the coprocessor does.
        self.ble_scanner = True
        self.ble_svc_callback: Callable[[Any], Any] | None = None
        self.ble_stats = {"windows": 0, "dropped": 0, "overflow": 0,
                          "svc_windows": 0, "svc_dropped": 0, "svc_overflow": 0}
        self.pins: dict[str, Any] = {}
        self.i2c: dict[Any, dict[int, Any]] = {}
        self.uart_rx: dict[int, bytearray] = {}
        self.uart_tx: dict[int, bytearray] = {}
        self.adc: dict[str, int] = {}
        self.counters: dict[int, int] = {}
        self.outputs: list[Any] = []
        self.exits = 0
        self._modules: dict[str, ModuleType] = {}
        self._main_task: asyncio.Task[Any] | None = None
        self._started = False

    # ------------------------------------------------------------ running it

    @property
    def clock(self) -> float:
        """Seconds since the node booted, on the virtual clock."""
        return self.loop.time()

    def start(self) -> Node:
        """Run ``main.py``, then the loop until it calls ``nodescale.sys.ready()``.

        :raises AppCrashed: when ``main.py`` raises.
        :raises TrialFailed: when ``ready()`` has not been called within the trial.
        """
        if self._started:
            raise RuntimeError("the node is already running its application")
        self._started = True
        if "__main__" not in self._sources:
            raise ValueError("%s has no main.py" % self.app_dir)
        try:
            self.load("__main__")
        except _Exit:
            self.exits += 1
        except Exception as e:
            raise AppCrashed("main.py raised %s: %s" % (type(e).__name__, e)) from e
        self.run_until(lambda: self.ready_at is not None, self.trial, fail=False)
        if self.ready_at is None:
            raise TrialFailed("the application did not call nodescale.sys.ready() within its %d s trial" % self.trial)
        return self

    def run_for(self, seconds: float) -> Node:
        """Run the application's tasks for *seconds* of virtual time."""
        self.loop.run_until_complete(asyncio.sleep(seconds))
        self._check()
        return self

    def run_until(self, predicate: Callable[[], bool], timeout: float, *, step: float = 0.01, fail: bool = True) -> bool:
        """Run until *predicate()* holds or *timeout* seconds pass; with *fail*, a timeout raises."""

        async def watch() -> bool:
            deadline = self.loop.time() + timeout
            while not predicate():
                if self.loop.time() >= deadline:
                    return False
                await asyncio.sleep(step)
            return True

        met = self.loop.run_until_complete(watch())
        self._check()
        if not met and fail:
            raise TimeoutError("not met within %g s" % timeout)
        return met

    def close(self) -> None:
        for task in asyncio.all_tasks(self.loop):
            task.cancel()
        try:
            self.loop.run_until_complete(asyncio.sleep(0))
        finally:
            self.loop.close()

    def _check(self) -> None:
        task = self._main_task
        if task is not None and task.done() and not task.cancelled():
            exc = task.exception()
            if exc is not None and not isinstance(exc, _Exit):
                raise AppCrashed("the main task raised %s: %s" % (type(exc).__name__, exc)) from exc

    def _loop_error(self, loop: asyncio.AbstractEventLoop, context: dict[str, Any]) -> None:
        exc = context.get("exception")
        if exc is None or isinstance(exc, _Exit):
            return
        self.errors.append(exc)
        self.logs.append((1, "%s: %s" % (type(exc).__name__, exc)))

    def call_soon(self, callback: Callable[..., Any], *args: Any) -> None:
        """Run a callback in the VM at its next turn; an exception is reported, not raised."""

        def run() -> None:
            try:
                callback(*args)
            except _Exit:
                self.exits += 1
            except Exception as e:
                self.errors.append(e)
                self.logs.append((1, "callback %s: %s: %s" % (getattr(callback, "__name__", callback),
                                                               type(e).__name__, e)))

        self.loop.call_soon(run)

    # ------------------------------------------------------------ the gateway's side

    def read(self, set_name: str, prop: str | int) -> Any:
        """A property's value, as the gateway would read it."""
        return self.dm.read(set_name, prop)

    def write(self, set_name: str, prop: str | int, value: Any) -> None:
        """A gateway write; the set's ``on_written`` callback runs at the VM's next turn."""
        self.dm.write(set_name, prop, value)

    def alarms(self, set_name: str) -> tuple[set[int], set[int], int]:
        """``(active alarm ids, returned-to-normal ids, alarm state)`` of a set."""
        return self.dm.alarms(set_name)

    def ack(self, set_name: str, *alarm_ids: int) -> None:
        """Acknowledge returned-to-normal alarms, as the gateway's ``alarms_ack`` write does."""
        mask = 0
        for i in alarm_ids:
            mask |= 1 << i
        self.write(set_name, "alarms_ack", mask)

    def cli(self, line: str) -> str:
        """Run an application's console command, as the USB console or the mesh's ``cmd`` does."""
        name = line.split(None, 1)[0] if line.strip() else ""
        if name not in self.commands:
            raise KeyError("no command %r (registered: %s)" % (name, ", ".join(sorted(self.commands))))
        try:
            reply = self.commands[name][0](line)
        except Exception as e:
            return str(e)
        return "" if reply is None else str(reply)

    def net_down(self) -> None:
        """The node loses the mesh, and with it the gateway's registration."""
        self.net_state, self.net_registered = "down", False
        self.gateway_silent()
        self._net_changed(False)

    def net_up(self, *, registered: bool = True, rejoined: bool = True) -> None:
        """The node is back on the mesh; *registered* once the gateway has polled it."""
        self.net_state, self.net_registered = "up", registered
        if registered:
            self.heard_at = None
        self._net_changed(rejoined)

    def gateway_silent(self) -> None:
        """The gateway stops being heard (its advertisements and its requests), the link up or not.

        ``nodescale.net.contact()`` counts from now until ``net_up()``.
        """
        if self.heard_at is None:
            self.heard_at = self.clock

    def gateway_silence_ms(self) -> int:
        """Milliseconds since the gateway was last heard, held at 2**30 - 1 as the core holds it."""
        if self.heard_at is None:
            return 0
        return min(int((self.clock - self.heard_at) * 1000), (1 << 30) - 1)

    def _net_changed(self, rejoined: bool) -> None:
        if self.net_callback is not None:
            self.call_soon(self.net_callback, self.net_state, rejoined)

    def beacons(self, window: tuple[Any, ...]) -> None:
        """Deliver one scan window's beacons to ``ble.on_beacon``'s callback, while scanning."""
        if self.ble_scan is not None and self.ble_scan["enable"] and self.ble_callback is not None:
            self.ble_stats["windows"] += 1
            self.call_soon(self.ble_callback, window)

    def service_data(self, reports: tuple[Any, ...]) -> None:
        """Deliver one listen window to ``ble.on_service_data``'s callback, while ``ble_listen`` runs.

        ``reports`` holds ``(addr, uuid, count, rssi_last, rssi_max, data)`` tuples. Those whose UUID
        the application is not listening for are left out, as the coprocessor leaves them out; a
        window with none left is not delivered.
        """
        if self.ble_listen is None or self.ble_svc_callback is None:
            return
        heard = tuple(r for r in reports if r[1] in self.ble_listen["uuids"])
        if heard:
            self.ble_stats["svc_windows"] += 1
            self.call_soon(self.ble_svc_callback, heard)

    def attach_i2c(self, bus: Any, address: int, device: Any) -> None:
        """Put a device on an I2C bus: an object with ``write(data)`` and ``read(n)``."""
        self.i2c.setdefault(bus, {})[address] = device

    def i2c_device(self, bus: Any, address: int) -> Any:
        device = self.i2c.get(bus, {}).get(address)
        if device is None:
            raise OSError(errno.EIO, "no device at 0x%02x" % address)
        return device

    def set_pin(self, pin: str, value: int) -> None:
        """Drive an input pin from outside; a matching ``irq`` handler runs."""
        state = self.pins.setdefault(pin, {"value": 0, "mode": -1, "irq": None, "trigger": 3, "obj": None})
        old, new = state["value"], 1 if value else 0
        state["value"] = new
        if state["irq"] is not None and old != new:
            edge = 1 if new else 2
            if state["trigger"] & edge:
                self.call_soon(state["irq"], state["obj"])

    def uart_feed(self, uart_id: int, data: bytes) -> None:
        """Bytes arriving on a UART's receive line."""
        self.uart_rx.setdefault(uart_id, bytearray()).extend(data)

    # ------------------------------------------------------------ the fakes' side

    def utc_ms(self) -> int | None:
        if self.utc0_ms is None:
            return None
        return self.utc0_ms + int(self.clock * 1000)

    def sleep(self, seconds: float) -> None:
        """A blocking sleep in the VM: the clock moves, nothing else runs meanwhile."""
        if seconds > 0:
            self.loop.advance(seconds)

    def exit(self) -> None:
        raise _Exit()

    def log(self, level: int, text: str) -> None:
        self.logs.append((level, text))

    def set_main_task(self, task: asyncio.Task[Any]) -> None:
        if self._main_task is None:
            self._main_task = task

    # ------------------------------------------------------------ loading modules

    def load(self, name: str) -> ModuleType:
        """The module *name*, as the application imports it: a fake, or the application's."""
        if name in self._modules:
            return self._modules[name]
        if name in FAKE_MODULES:
            path = os.path.join(FAKES, FAKE_MODULES[name])
            with open(path, "rb") as f:
                body = f.read()
            module = ModuleType(name)
            module.__file__ = path
            self._modules[name] = module
            exec(compile(body, path, "exec"), module.__dict__)  # noqa: S102
            module.__dict__["_node"] = self
        elif name in self._sources:
            path, body = self._sources[name]
            module = ModuleType(name)
            module.__file__ = path
            if any(other.startswith(name + ".") for other in self._sources):
                module.__path__ = []  # a package
            module.__dict__["__builtins__"] = self._builtins()
            self._modules[name] = module
            try:
                exec(compile(body, path, "exec"), module.__dict__)  # noqa: S102
            except BaseException:
                del self._modules[name]
                raise
        else:
            raise ImportError("no module named %r" % name)
        parent, _, child = name.rpartition(".")
        if parent:
            setattr(self.load(parent), child, module)
        return module

    def _builtins(self) -> dict[str, Any]:
        table = dict(vars(builtins))
        table["__import__"] = self._import
        return table

    def _known(self, name: str) -> bool:
        return name in FAKE_MODULES or name in self._sources

    def _import(self, name: str, globals: Any = None, locals: Any = None, fromlist: Any = (), level: int = 0) -> Any:
        if level:
            raise ImportError("relative imports are not supported on the node")
        top = name.split(".")[0]
        if not (self._known(top) or self._known(name)):
            return builtins.__import__(name, globals, locals, fromlist, level)
        parts = name.split(".")
        for i in range(1, len(parts) + 1):
            self.load(".".join(parts[:i]))
        module = self._modules[name]
        for item in fromlist or ():
            sub = name + "." + item
            if not hasattr(module, item) and self._known(sub):
                self.load(sub)
        return module if fromlist else self._modules[top]
