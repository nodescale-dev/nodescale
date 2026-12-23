# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Each laptop fake, and the node a test drives, through small applications written here."""

import errno
import os
import sys
import textwrap

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "src"))

from nodescale_sdk import cli  # noqa: E402
from nodescale_sdk.testing import AppCrashed, Node, TrialFailed  # noqa: E402


@pytest.fixture
def app(tmp_path):
    """make(main_py_body) -> a started-or-not Node of a fresh `app new probe` with that main.py."""
    made = []

    def make(body, **kwargs):
        cli.main(["app", "new", "probe", "--dir", str(tmp_path)])
        (tmp_path / "probe" / "main.py").write_text(textwrap.dedent(body))
        node = Node(tmp_path / "probe", **kwargs)
        made.append(node)
        return node

    yield make
    for node in made:
        node.close()


READY = """
    from nodescale import sys
    sys.ready()
"""


def test_ready_within_the_trial_and_the_clock_it_was_called_at(app):
    node = app("""
        import asyncio
        from nodescale import sys
        async def main():
            await asyncio.sleep(5)
            sys.ready()
        asyncio.run(main())
    """).start()
    assert node.ready_at == 5


def test_never_ready_fails_the_trial(app):
    node = app("import asyncio\nasync def main():\n    await asyncio.sleep(3600)\nasyncio.run(main())\n")
    with pytest.raises(TrialFailed):
        node.start()
    assert node.clock == pytest.approx(60, abs=0.1)


def test_main_raising_is_a_crash(app):
    with pytest.raises(AppCrashed, match="ZeroDivisionError"):
        app("x = 1 / 0\n").start()


def test_the_main_task_raising_is_a_crash(app):
    node = app("""
        import asyncio
        from nodescale import sys
        async def main():
            sys.ready()
            await asyncio.sleep(2)
            raise RuntimeError("boom")
        asyncio.run(main())
    """).start()
    with pytest.raises(AppCrashed, match="boom"):
        node.run_for(5)


def test_dm_takes_as_many_application_sets_as_a_bundle_may_carry():
    from types import SimpleNamespace

    from nodescale_sdk.check import codecs
    from nodescale_sdk.testing.datamodel import DataModel

    c = codecs(cli.bundle_tool())
    decl = {"key": 80, "props": {"1": {"name": "x", "type": "uint8", "access": "read"}}}

    def module(i):
        name = "s%d" % i
        return SimpleNamespace(NAME=name, SCHEMA=c.set_v1.schema_blob(name, dict(decl, key=80 + i)))

    dm = DataModel(lambda *a: None)
    for i in range(c.limits.MAX_LEARNED_SETS):
        assert dm.register(module(i), False) == "new"
    with pytest.raises(ValueError, match="too many sets"):
        dm.register(module(c.limits.MAX_LEARNED_SETS), False)


def test_dm_keeps_the_node_rules(app):
    node = app("""
        from nodescale import dm, sys
        from nodescale_features import probe, app as core_app
        assert dm.register(probe) == "new"
        assert dm.register(probe) == "same"
        dm.set(probe, probe.SAMPLES, 7)
        for bad, kind in ((lambda: dm.set(probe, probe.SAMPLE_INTERVAL, 1), ValueError),
                          (lambda: dm.set(probe, probe.SAMPLES, -1), ValueError),
                          (lambda: dm.set(probe, probe.SAMPLES, 1.5), TypeError),
                          (lambda: dm.register(core_app), ValueError),
                          (lambda: dm.set(core_app, 1, 0), ValueError)):
            try:
                bad()
            except kind:
                pass
            else:
                raise AssertionError("no %s" % kind.__name__)
        sys.ready()
    """).start()
    assert node.read("probe", "samples") == 7
    assert node.read("probe", "sample_interval") == 10
    with pytest.raises(ValueError, match="node's to write"):
        node.write("probe", "samples", 1)


def test_a_gateway_write_reaches_on_written(app):
    node = app("""
        from nodescale import dm, sys
        from nodescale_features import probe
        dm.register(probe)
        seen = []
        def written(s):
            seen.append(dm.get(s, probe.SAMPLE_INTERVAL))
            dm.set(s, probe.SAMPLES, len(seen))
        dm.on_written(probe, written)
        sys.ready()
    """).start()
    node.write("probe", "sample_interval", 3)
    assert node.read("probe", "samples") == 0      # the callback runs at the VM's next turn
    node.run_for(0.01)
    assert node.read("probe", "samples") == 1


def test_a_callback_raising_is_reported_not_raised(app):
    node = app("""
        from nodescale import dm, sys
        from nodescale_features import probe
        dm.register(probe)
        def written(s):
            raise KeyError("oops")
        dm.on_written(probe, written)
        sys.ready()
    """).start()
    node.write("probe", "sample_interval", 3)
    node.run_for(0.01)
    assert [type(e) for e in node.errors] == [KeyError]


def test_sys_time_and_logs(app):
    node = app("""
        import time
        from nodescale import sys
        sys.log(sys.WARNING, "boot %d", 1)
        assert sys.utc() == 1_767_225_600_000 and time.time() == 1_767_225_600
        t0 = time.ticks_ms()
        time.sleep_ms(250)
        assert time.ticks_diff(time.ticks_ms(), t0) == 250
        assert len(sys.unique_id()) == 8 and sys.reset_cause() == "POR"
        sys.ready()
    """).start()
    assert node.logs == [(2, "py: boot 1")]
    assert node.clock == pytest.approx(0.25)


def test_no_gateway_clock_yet(app):
    app("from nodescale import sys\nassert sys.utc() is None\nsys.ready()\n", utc_ms=None).start()


def test_cli_commands(app):
    node = app("""
        from nodescale import cli, sys
        cli.register("hello", lambda line: "hi " + line.split()[-1], "say hello")
        def broken(line):
            raise ValueError("bad argument")
        cli.register("broken", broken)
        try:
            cli.register("hello", print)
        except ValueError:
            pass
        sys.ready()
    """).start()
    assert node.cli("hello there") == "hi there"
    assert node.cli("broken") == "bad argument"
    with pytest.raises(KeyError):
        node.cli("nothing")


def _cli_run_probe(app, **kwargs):
    """A node whose `probe <line>` command answers what cli.run(<line>) gave, or raised, and
    `probeb <line>` the same for the line as bytes, each character one byte."""
    node = app("""
        from nodescale import cli, sys
        def answer(line):
            try:
                return "ok " + cli.run(line)
            except OSError as e:
                return "OSError " + str(e)
            except ValueError as e:
                return "ValueError " + str(e)
        cli.register("probe", lambda line: answer(line.split(" ", 1)[1]))
        cli.register("probeb", lambda line: answer(line.split(" ", 1)[1].encode("latin-1")))
        cli.register("env", lambda line: "the application's env")   # a table name this node lacks
        def taken(name):
            try:
                cli.register(name, print)
            except ValueError as e:
                return str(e)
        cli.register("taken", lambda line: taken(line.split()[1]))
        sys.ready()
    """, **kwargs)
    node.core_commands.update({"version": "core 1", "ot": "0x1c00", "dm": "a value", "dfu": "idle",
                               "nb": lambda line: "%d words" % len(line.split())})
    return node.start()


def test_cli_run_on_a_dev_node(app):
    node = _cli_run_probe(app)
    python = "ValueError a Python command: call it directly"
    assert node.cli("probe ot rloc16") == "ok 0x1c00"
    assert node.cli("probe dm node name 5") == "ok a value"
    assert node.cli("probe Version") == "ok core 1"                       # names match in any case
    assert node.cli("probe version\0dfu") == "ok core 1"                  # runs up to the NUL
    assert node.cli("probe dfu" + " " * 600 + "status") == "ok idle"      # runs its first 527 bytes
    assert node.cli("probe nothing") == "ValueError unknown command"
    assert node.cli("probe dfu\nstatus") == "ValueError unknown command"  # no separator
    assert node.cli("probe py x=1") == python
    assert node.cli("probe py" + " " * 600 + "x") == python  # read whole
    assert node.cli("probe version" + " a" * 16) == "ValueError too many arguments"
    assert node.cli("probe env") == python
    assert node.cli("probe nb" + " " * 525 + "x") == "ok 1 words"         # 528 bytes: cut at 527
    assert node.cli("probe nb" + " " * 524 + "x") == "ok 2 words"         # 527 bytes run whole
    assert node.cli("taken Version") == "Version is taken"                # a core reply, any case
    assert node.cli("taken ENV") == "ENV is taken"
    assert node.cli("probe  ") == "ValueError empty command"


@pytest.mark.parametrize("secure", [False, True])
def test_cli_run_is_refused_inside_a_batch(app, secure):
    node = app("""
        from nodescale import cli, dm, sys
        said = []
        def run(line="version"):
            try:
                said.append(cli.run(line))
            except RuntimeError as e:
                said.append("RuntimeError " + str(e))
            except TypeError as e:
                said.append("TypeError " + str(e))
        def tries(line):
            dm.batch().__exit__(None, None, None)   # ends nothing
            with dm.batch():
                run(5)        # its type is looked at first
                run()
                with dm.batch():
                    pass
                run()         # the outer one still holds
                run("")       # before the line is looked at
            run()
            try:
                with dm.batch():
                    raise KeyError
            except KeyError:
                run()         # an exception ends it too
            return "; ".join(said)
        cli.register("tries", tries)
        sys.ready()
    """, secure=secure)
    node.core_commands["version"] = "core 1"
    node.start()
    refused = "RuntimeError not inside dm.batch()"
    assert node.cli("tries") == "; ".join(["TypeError can't convert 'int' object to str implicitly"] + [refused] * 3 + ["core 1"] * 2)


def test_cli_run_on_a_secure_node_runs_only_what_the_mesh_may(app):
    node = _cli_run_probe(app, secure=True)
    eperm = "OSError [Errno 1] EPERM"
    python = "ValueError a Python command: call it directly"
    assert node.cli("probe version") == "ok core 1"
    assert node.cli("probe dfu status") == "ok idle"
    assert node.cli("probe dm\tnode \tname") == "ok a value"     # tabs split words, as on the node
    assert node.cli("probe ot rloc16") == eperm                  # OpenThread's console: usb-only
    assert node.cli("probe dfu") == eperm
    assert node.cli("probe dm node name 5") == eperm             # a write
    # A core command the test gave no reply is refused as the node refuses it.
    assert node.cli("probe nv reset") == eperm
    assert node.cli("probe site key 00") == eperm
    # Words match the table exactly: another case of a core command is refused.
    assert node.cli("probe Version") == eperm
    assert node.cli("probe Dfu status") == eperm
    assert node.cli("probe dfu STATUS") == eperm
    # What the node checks before the policy keeps its answer.
    assert node.cli("probe dfu\nstatus") == "ValueError unknown command"
    assert node.cli("probe py x=1") == python
    assert node.cli("probe py\tx=1") == python
    assert node.cli("probe PY x=1") == python
    assert node.cli("probe \tpy x=1") == python
    assert node.cli("probe py") == eperm                                  # bare `py`: a core command
    assert node.cli("probe py \t ") == eperm                              # still bare
    assert node.cli("probe version" + " a" * 15) == eperm                 # 16 words: judged
    assert node.cli("probe version" + " a" * 16) == "ValueError too many arguments"
    assert node.cli("probe env") == python
    assert node.cli("probe nothing") == "ValueError unknown command"
    # A line the node would run cut short: bytes, not characters, from 528.
    assert node.cli("probe version" + " " * 520) == "ok core 1"                  # 527 bytes
    assert node.cli("probe version" + " " * 521) == "ValueError line too long"   # 528 bytes
    assert node.cli("probe " + "\u00e9" * 264) == "ValueError line too long"     # 264 characters
    assert node.cli("probe version\0dfu") == "ValueError a NUL in the line"
    # Bytes that are not UTF-8 stay in their words, as the node compares bytes.
    assert node.cli("probeb dfu status") == "ok idle"
    assert node.cli("probeb dfu status\xff") == eperm
    assert node.cli("probeb vers\xffion") == "ValueError unknown command"
    assert node.cli("probeb \xffdfu status") == "ValueError unknown command"


def test_net_state_and_its_callback(app):
    node = app("""
        from nodescale import net, sys
        changes = []
        net.on_change(lambda state, rejoined: changes.append((state, rejoined, net.registered())))
        assert (net.state(), net.kind()) == ("up", "thread")
        sys.ready()
    """, network="thread").start()
    node.net_down()
    node.net_up(registered=False, rejoined=False)
    node.run_for(0.01)
    assert node.load("__main__").changes == [("down", False, False), ("up", False, False)]


def test_net_contact_counts_the_gateways_silence(app):
    node = app("""
        from nodescale import net, sys
        buf = [7, 7]
        sys.ready()
    """).start()
    main = node.load("__main__")
    net = node.load("nodescale.net")
    assert net.contact(main.buf) is main.buf and main.buf == [0, 0]
    assert net.gateway_status() is None
    node.gateway_silent()
    node.run_for(2.5)
    assert net.contact() == (2500, 2500)
    node.net_up()
    assert net.contact(main.buf) == [0, 0]
    node.gateway_word = 5
    assert net.gateway_status() == (5, 0)
    with pytest.raises(TypeError):
        net.contact((0, 0))


def test_dm_validate_holds_a_group_whole_and_remembers_a_refusal(app):
    node = app("""
        from nodescale import dm, sys
        from nodescale_features import probe
        asked = []
        def check(candidate, current):
            asked.append(candidate[probe.SAMPLE_INTERVAL])
            return 7 if candidate[probe.SAMPLE_INTERVAL] > 100 else None
        with dm.batch():
            dm.register(probe)
            dm.validate(probe, check, (probe.SAMPLE_INTERVAL,))
        sys.ready()
    """).start()
    main = node.load("__main__")
    node.write("probe", "sample_interval", 500)
    assert node.read("probe", "sample_interval") == 10
    assert node.dm.by_name("probe").refusals == [(7, {2: 500})]
    node.write("probe", "sample_interval", 500)            # the same candidate: not asked again
    node.write("probe", "sample_interval", 10)             # unchanged: applies without asking
    node.write("probe", "sample_interval", 20)
    assert main.asked == [500, 20] and node.read("probe", "sample_interval") == 20
    dm = node.load("nodescale.dm")
    with pytest.raises(ValueError, match="RW_NV"):
        dm.validate(main.probe, main.check, (1,))     # samples: read-only


def test_nv_records(app):
    node = app("""
        from nodescale import nv, sys
        nv.put(3, b"abc")
        assert nv.get(3) == b"abc" and nv.get(4) is None and nv.keys() == [3]
        for bad in (lambda: nv.put(256, b"x"), lambda: nv.put(1, b""), lambda: nv.put(1, bytes(255))):
            try:
                bad()
            except ValueError:
                pass
            else:
                raise AssertionError
        sys.ready()
    """).start()
    assert node.nv == {3: b"abc"}


def test_led_and_ble(app):
    node = app("""
        from nodescale import ble, led, sys
        led.indicate(led.IDENTIFY)
        heard = []
        ble.on_beacon(heard.append)
        ble.scan(True, mfg=0x118, window_ms=500)
        ble.advertise(bytes(20), tx_dbm=4)
        sys.ready()
    """).start()
    assert node.led_state == 3 and node.ble_advert["tx_dbm"] == 4
    node.beacons(({"id": b"x"},))
    node.run_for(0.01)
    assert node.load("__main__").heard == [({"id": b"x"},)]


def test_ble_service_data(app):
    node = app("""
        from nodescale import ble, sys
        heard = []
        ble.on_service_data(heard.append)
        for bad in ([0x10000], [1, 2, 3, 4, 5]):
            try:
                ble.listen(bad)
            except ValueError:
                pass
            else:
                raise AssertionError(bad)
        ble.listen([0xFCD2], window_ms=2000, duty=10)
        sys.ready()
    """).start()
    assert node.ble_listen == {"uuids": (0xFCD2,), "window_ms": 2000, "duty": 10}
    bthome = (b"\x01\x02\x03\x04\x05\x06", 0xFCD2, 3, -70, -64, b"\x40\x02\xca\x09")
    node.service_data((bthome, (b"\x0a" * 6, 0x181A, 1, -80, -80, b"")))
    node.service_data(((b"\x0a" * 6, 0x181A, 1, -80, -80, b""),))   # nothing listened for
    node.run_for(0.01)
    assert node.load("__main__").heard == [(bthome,)]
    assert node.load("__main__").ble.stats()["svc_windows"] == 1
    ble = node.load("__main__").ble
    assert ble.listening()
    node.ble_accepts = False     # a coprocessor that refuses, or a link that is down
    with pytest.raises(OSError):
        ble.listen(None)
    assert ble.listening()       # a refused stop changes nothing
    node.ble_listen = None       # the coprocessor restarts
    assert not ble.listening()
    with pytest.raises(OSError):
        ble.listen([0xFCD2])
    assert not ble.listening()   # nor does a refused listen
    node.ble_accepts = True
    ble.listen([0xFCD2])
    assert ble.listening()
    ble.listen(None)
    assert node.ble_listen is None and not ble.listening()
    ble.listen([0xFCD2])
    node.ble_scanner = False     # the coprocessor's scanner does not start
    with pytest.raises(OSError):
        ble.listen([0xFCD2])
    assert not ble.listening()   # its E_STATE dropped the listen that ran
    node.ble_scanner = True
    ble.listen([0xFCD2])
    node.ble_scanner = False
    ble.scan(True)               # the scanner does not start again for a scan
    assert not ble.listening() and node.ble_scan is not None


def test_a_safe_output_returns_to_safe_when_its_lease_runs_out(app):
    node = app("""
        from nodescale import safe, sys
        out = safe.Output("PC05", safe=0)
        out.drive(1000, 2000)
        sys.ready()
    """).start()
    out = node.outputs[0]
    assert out.value() == 1000
    node.run_for(2.5)
    assert out.value() == 0 and out.stats()["expired"] == 1


def test_machine_pins_i2c_uart_adc(app):
    node = app("""
        import board, machine
        from nodescale import sys
        presses = []
        button = machine.Pin(board.MB1_INT, machine.Pin.IN, machine.Pin.PULL_UP)
        button.irq(presses.append, machine.Pin.IRQ_FALLING)
        bus = machine.I2C(board.MB1_I2C)
        try:
            bus.readfrom(0x10, 2)
        except OSError as e:
            missing = e.errno
        uart = machine.UART(board.MB1_UART, 9600)
        uart.write(b"ping")
        adc = machine.ADC(board.MB1_AN)
        sys.ready()
    """).start()
    main = node.load("__main__")
    assert main.missing == errno.EIO
    node.set_pin("PC06", 0)
    node.run_for(0.01)
    assert main.presses == [main.button]
    assert node.uart_tx[0] == bytearray(b"ping")
    node.uart_feed(0, b"pong\n")
    assert main.uart.readline() == b"pong\n"
    node.adc["PC00"] = 32768
    assert main.adc.read_u16() == 32768


def test_a_blocking_sleep_moves_the_clock_but_runs_nothing_else(app):
    node = app("""
        import asyncio, time
        from nodescale import sys
        ticks = []
        async def ticker():
            while True:
                ticks.append(time.ticks_ms())
                await asyncio.sleep(1)
        async def main():
            asyncio.create_task(ticker())
            await asyncio.sleep(0)
            time.sleep(3)
            sys.ready()
            await asyncio.sleep(3600)
        asyncio.run(main())
    """).start()
    # The ticker's 1 s wake came due while main slept, and runs late, once, at 3 s.
    assert node.load("__main__").ticks == [0, 3000]
    node.run_for(1.5)
    assert node.load("__main__").ticks == [0, 3000, 4000]


def test_two_nodes_keep_separate_state(app, tmp_path):
    a = app(READY).start()
    b = Node(tmp_path / "probe").start()
    try:
        a.nv[1] = b"a"
        assert b.nv == {} and a.load("nodescale.sys") is not b.load("nodescale.sys")
    finally:
        b.close()


def test_an_unknown_import_is_cpythons(app):
    app("import json\nfrom nodescale import sys\nassert json.dumps(1) == '1'\nsys.ready()\n").start()
