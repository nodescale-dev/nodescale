# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""host/nodescale-radio against fake radios on pseudo-terminals.

Each fake is the far end of a pty: an XMODEM bootloader as the SDK's UART
XMODEM bootloader behaves (menu, '1', 'C', 133-byte CRC blocks, EOT, '2'), and
the MG24's FG25 link as the node application and node bootloader answer it.
gpioset is a script that logs each call and, for a held line, waits to be
stopped.

    python3 deploy/tests/test_nodescale_radio.py
"""

from __future__ import annotations

import importlib.machinery
import importlib.util
import os
import pty
import select
import signal
import subprocess
import struct
import sys
import tempfile
import threading
import time
import tty
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
TOOL = HERE.parent / "host" / "nodescale-radio"
loader = importlib.machinery.SourceFileLoader("nodescale_radio", str(TOOL))
spec = importlib.util.spec_from_loader("nodescale_radio", loader)
nr = importlib.util.module_from_spec(spec)
sys.modules["nodescale_radio"] = nr
loader.exec_module(nr)

GBL_MAGIC = b"\xeb\x17\xa6\x03"
MENU = b"\r\nGecko Bootloader v2.05.02\r\n1. upload gbl\r\n2. run\r\n3. ebl info\r\nBL > "


class Pty:
    def __init__(self) -> None:
        self.master, slave = pty.openpty()
        tty.setraw(self.master)
        self.path = os.ttyname(slave)
        self._slave = slave

    def read(self, n: int, timeout: float = 5.0) -> bytes:
        got = b""
        deadline = time.monotonic() + timeout
        while len(got) < n:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            ready, _, _ = select.select([self.master], [], [], left)
            if ready:
                got += os.read(self.master, n - len(got))
        return got

    def write(self, data: bytes) -> None:
        os.write(self.master, data)

    def close(self) -> None:
        for fd in (self.master, self._slave):
            try:
                os.close(fd)
            except OSError:
                pass


class FakeXmodem(threading.Thread):
    """A UART XMODEM bootloader: what it was sent, and whether it was told to run."""

    def __init__(self, tty_: Pty, refuse_block: int | None = None, verify: bool = True,
                 refuse_once: bool = False) -> None:
        super().__init__(daemon=True)
        self.tty = tty_
        self.refuse_block = refuse_block
        self.refuse_once = refuse_once
        self.verify = verify
        self.received = b""
        self.uploads: list[bytes] = []
        self.runs = 0
        self.stop = False

    def run(self) -> None:
        while not self.stop:
            c = self.tty.read(1, 0.2)
            if not c:
                continue
            if c == b"1":
                self._upload()
            elif c == b"2":
                self.runs += 1
            else:
                self.tty.write(MENU)

    def _upload(self) -> None:
        self.tty.write(b"\r\nbegin upload\r\n")
        self.tty.write(b"C")
        data = b""
        n = 0
        while True:
            head = self.tty.read(1)
            if head == bytes([nr.EOT]):
                ok = self.verify
                # Recorded before the answer, which the tool may return on at once.
                if ok:
                    self.uploads.append(data)
                self.tty.write(bytes([nr.ACK if ok else nr.CAN]))
                self.tty.write(b"\r\nSerial upload complete\r\n" if ok else b"\r\nSerial upload aborted\r\n")
                self.tty.write(MENU)
                return
            rest = self.tty.read(132)
            block = head + rest
            n += 1
            assert block[1] == n & 0xFF and block[2] == 0xFF - (n & 0xFF)
            assert nr.crc16_xmodem(block[3:131]) == int.from_bytes(block[131:133], "big")
            if self.refuse_block == n:
                if self.refuse_once:
                    self.refuse_block = None
                self.tty.write(bytes([nr.CAN]) + b"\r\nSerial upload aborted\r\nfile error 0x43")
                self.tty.write(MENU)
                return
            data += block[3:131]
            self.tty.write(bytes([nr.ACK]))


class FakeNodeLink(threading.Thread):
    """The MG24 on the FG25 link: its node application, then its node bootloader."""

    def __init__(self, tty_: Pty, answers: bool = True, version: int = -102) -> None:
        super().__init__(daemon=True)
        self.tty = tty_
        self.answers = answers
        self.version = version
        self.in_bootloader = False
        self.image = b""
        self.rebooted = False
        self.stop = False

    def run(self) -> None:
        buf = b""
        while not self.stop:
            buf += self.tty.read(1, 0.2)
            while b"\x00" in buf:
                raw, buf = buf.split(b"\x00", 1)
                if raw and self.answers:
                    self._handle(nr.unframe(raw))

    def _reply(self, name: str, args: list) -> None:
        self.tty.write(nr.frame(name, args))

    def _handle(self, msg: list) -> None:
        name, args = msg
        if not self.in_bootloader:
            if name == "hello":
                self._reply("re", [args[0], 0, 1, 2])
            elif name == "bootloader":
                self.in_bootloader = True
                self._reply("re", [args[0], 0])
            return
        if name == "get":
            self._reply("ret", [args[0], self.version, 0, 0])
        elif name == "dfu_init":
            self.image = b""
            self._reply("ret", [args[0], 1])
        elif name == "dfu_chunk":
            assert args[1] == len(self.image)
            self.image += args[2]
            self._reply("ret", [args[0], 1])
        elif name == "dfu_check":
            self._reply("ret", [args[0], 1 if self.image.startswith(GBL_MAGIC) else 0])
        elif name == "reboot":
            self.rebooted = True
            self._reply("ret", [args[0], 1])


def gbl(tag: bytes, size: int) -> bytes:
    return GBL_MAGIC + (tag * size)[: size - 4]


def bootloader_gbl(version: int, size: int = 3000, application: bool = False) -> bytes:
    """A GBL laid out as `commander gbl create --bootloader` makes one: header, bootloader, end."""
    def tag(t: int, body: bytes) -> bytes:
        return struct.pack("<II", t, len(body)) + body
    out = tag(0x03A617EB, struct.pack("<II", 0x03000000, 0))
    if application:
        out += tag(nr.GBL_TAG_APPLICATION, bytes(8))
    out += tag(nr.GBL_TAG_BOOTLOADER, struct.pack("<II", version, 0) + b"b" * size)
    return out + tag(0xFC0404FC, bytes(4))


class Base(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.log = Path(self.tmp.name) / "gpio.log"
        fake = Path(self.tmp.name) / "gpioset"
        fake.write_text(
            "#!/usr/bin/env python3\n"
            "import sys, time\n"
            f"open({str(self.log)!r}, 'a').write(' '.join(sys.argv[1:]) + '\\n')\n"
            "if '--toggle' not in sys.argv:\n"
            "    time.sleep(60)\n"
        )
        fake.chmod(0o755)
        get = Path(self.tmp.name) / "gpioget"
        get.write_text(
            "#!/usr/bin/env python3\n"
            "import sys\n"
            f"open({str(self.log)!r}, 'a').write('input ' + ' '.join(sys.argv[1:]) + '\\n')\n"
        )
        get.chmod(0o755)
        self.gpioset, self.gpioget = str(fake), str(get)
        self.lines = nr.Lines(str(fake), str(get))
        self.ttys: list[Pty] = []
        self.fakes: list[threading.Thread] = []

    def tearDown(self) -> None:
        self.lines.release_all()
        for f in self.fakes:
            f.stop = True
        for f in self.fakes:
            f.join(2)
        for t in self.ttys:
            t.close()
        self.tmp.cleanup()

    def pty(self) -> Pty:
        t = Pty()
        self.ttys.append(t)
        return t

    def start(self, fake: threading.Thread) -> threading.Thread:
        fake.start()
        self.fakes.append(fake)
        return fake

    def gpio_calls(self) -> list[str]:
        return self.log.read_text().splitlines() if self.log.exists() else []


class Framing(unittest.TestCase):
    def test_cobs_round_trip_including_zeros_and_long_runs(self) -> None:
        for data in (b"", b"\x00", b"\x00\x00", bytes(range(256)) * 3, b"\x01" * 600):
            encoded = nr.cobs_encode(data)
            self.assertNotIn(0, encoded)
            self.assertEqual(nr.cobs_decode(encoded), data)

    def test_a_frame_decodes_to_what_was_framed(self) -> None:
        raw = nr.frame("dfu_chunk", [1, 70000, b"\x00\xff" * 600])
        self.assertTrue(raw.endswith(b"\x00"))
        self.assertEqual(nr.unframe(raw[:-1]), ["dfu_chunk", [1, 70000, b"\x00\xff" * 600]])

    def test_a_bad_checksum_is_refused(self) -> None:
        raw = bytearray(nr.cobs_decode(nr.frame("get", [1])[:-1]))
        raw[-1] ^= 1
        with self.assertRaises(nr.RadioError):
            nr.unframe(nr.cobs_encode(bytes(raw)))

    def test_negative_versions_decode(self) -> None:
        self.assertEqual(nr.cbor_decode(nr.cbor_encode(["ret", [1, -102, 0, 0]])), ["ret", [1, -102, 0, 0]])

    def test_xmodem_blocks_carry_the_image_padded_with_a_crc(self) -> None:
        blocks = nr.xmodem_blocks(b"\xab" * 200)
        self.assertEqual([b[1] for b in blocks], [1, 2])
        self.assertEqual(blocks[1][3:131], b"\xab" * 72 + b"\xff" * 56)
        self.assertEqual(nr.crc16_xmodem(b"123456789"), 0x31C3)   # CRC-16/XMODEM check value


class Flash(Base):
    def test_flash_sends_the_image_through_the_bootloader_and_runs_it(self) -> None:
        t = self.pty()
        boot = self.start(FakeXmodem(t))
        image = gbl(b"rcp", 5000)
        nr.flash(nr.RADIOS["2p4ghz"], image, self.lines, t.path)
        self.assertEqual(boot.uploads, [image.ljust(5120, b"\xff")])
        time.sleep(0.3)
        self.assertEqual(boot.runs, 1)
        calls = self.gpio_calls()
        self.assertEqual(calls[0], "GPIO25=1")          # boot line held ...
        self.assertEqual(calls[1], "--toggle 100ms,0 GPIO23=0")   # ... through the reset
        self.assertEqual(calls[2:], ["input GPIO23", "input GPIO25"])   # and both let go as inputs

    def test_a_hangup_or_term_lets_the_held_boot_line_go(self) -> None:
        # As a dropped SSH session ends the job: the signal goes to the tool and its gpioset.
        image = Path(self.tmp.name) / "x.gbl"
        image.write_bytes(gbl(b"rcp", 500))
        env = {**os.environ, "NODESCALE_RADIO_GPIOSET": self.gpioset, "NODESCALE_RADIO_GPIOGET": self.gpioget}
        for sig in (signal.SIGHUP, signal.SIGTERM):
            with self.subTest(sig=sig.name):
                self.log.unlink(missing_ok=True)
                t = self.pty()   # a bootloader that never answers: the tool waits with the line held
                proc = subprocess.Popen([sys.executable, str(TOOL), "flash", "subghz", str(image), "--port", t.path],
                                        env=env, stderr=subprocess.DEVNULL, start_new_session=True)
                time.sleep(1.0)
                os.killpg(proc.pid, sig)
                # At once, not at the bootloader's own timeout seconds later.
                self.assertEqual(proc.wait(2), 1)
                calls = self.gpio_calls()
                self.assertIn("GPIO12=1", calls)
                self.assertIn("input GPIO12", calls[calls.index("GPIO12=1") :])

    def test_a_refused_block_fails_and_does_not_run(self) -> None:
        t = self.pty()
        boot = self.start(FakeXmodem(t, refuse_block=3))
        with self.assertRaisesRegex(nr.RadioError, "refused the image at block 3"):
            nr.flash(nr.RADIOS["subghz"], gbl(b"x", 1000), self.lines, t.path)
        self.assertEqual(boot.runs, 0)

    def test_an_image_the_bootloader_does_not_verify_fails(self) -> None:
        t = self.pty()
        self.start(FakeXmodem(t, verify=False))
        with self.assertRaisesRegex(nr.RadioError, "did not verify"):
            nr.flash(nr.RADIOS["subghz"], gbl(b"x", 300), self.lines, t.path)

    def test_a_radio_whose_bootloader_is_silent_fails(self) -> None:
        t = self.pty()
        with self.assertRaisesRegex(nr.RadioError, "bootloader did not answer"):
            nr.flash(nr.RADIOS["2p4ghz"], gbl(b"x", 300), self.lines, t.path)
        self.assertEqual(self.gpio_calls().count("--toggle 100ms,0 GPIO23=0"), 3)

    def test_the_command_refuses_a_file_that_is_not_a_gbl(self) -> None:
        bad = Path(self.tmp.name) / "x.bin"
        bad.write_bytes(b"\x00" * 64)
        self.assertEqual(nr.main(["flash", "subghz", str(bad), "--port", "/nonexistent"]), 1)


class Convert(Base):
    def setUp(self) -> None:
        super().setUp()
        self.fg, self.mg, self.relay = self.pty(), self.pty(), self.pty()
        self.ports = {"subghz": self.fg.path, "2p4ghz": self.mg.path, "relay": self.relay.path}
        self.images = {
            "relay": gbl(b"relay", 1000),
            "bootloader": bootloader_gbl(0x03020002),
            "rcp": gbl(b"rcp", 2000),
            "subghz": gbl(b"wisun", 1500),
        }
        self.fg_boot = self.start(FakeXmodem(self.fg))
        self.mg_boot = self.start(FakeXmodem(self.mg))

    def test_a_node_mg24_gets_the_rcp_bootloader_then_the_rcp_and_the_fg25_its_own_image(self) -> None:
        node = self.start(FakeNodeLink(self.relay))
        nr.convert(self.images, self.lines, self.ports)
        self.assertEqual(node.image, self.images["bootloader"])
        self.assertTrue(node.rebooted)
        self.assertEqual([u.rstrip(b"\xff") for u in self.fg_boot.uploads],
                         [self.images["relay"].rstrip(b"\xff"), self.images["subghz"].rstrip(b"\xff")])
        self.assertEqual([u.rstrip(b"\xff") for u in self.mg_boot.uploads], [self.images["rcp"].rstrip(b"\xff")])
        calls = self.gpio_calls()
        # The MG24's boot line is high across the reboot that installs the bootloader, and the reset after it.
        held = calls.index("GPIO25=1")
        self.assertEqual(calls[held + 1], "--toggle 100ms,0 GPIO23=0")
        # Every line driven ends as an input, the boot lines above all.
        for line in ("GPIO12", "GPIO24", "GPIO23", "GPIO25"):
            driven = max(i for i, c in enumerate(calls) if c.endswith(f"{line}=1") or c.endswith(f"{line}=0"))
            self.assertIn(f"input {line}", calls[driven + 1 :])

    def test_an_mg24_that_does_not_answer_fails_and_the_fg25_still_gets_its_image_back(self) -> None:
        self.start(FakeNodeLink(self.relay, answers=False))
        with self.assertRaisesRegex(nr.RadioError, "does not answer the FG25 link"):
            nr.convert(self.images, self.lines, self.ports)
        self.assertEqual(len(self.fg_boot.uploads), 2)
        self.assertEqual(self.fg_boot.uploads[-1].rstrip(b"\xff"), self.images["subghz"].rstrip(b"\xff"))
        self.assertEqual(self.mg_boot.uploads, [])

    def test_a_relay_the_fg25_refuses_still_puts_its_own_image_back(self) -> None:
        self.fg_boot.refuse_block, self.fg_boot.refuse_once = 3, True
        node = self.start(FakeNodeLink(self.relay))
        with self.assertRaisesRegex(nr.RadioError, "refused"):
            nr.convert(self.images, self.lines, self.ports)
        self.assertEqual([u.rstrip(b"\xff") for u in self.fg_boot.uploads], [self.images["subghz"].rstrip(b"\xff")])
        self.assertEqual(node.image, b"")
        self.assertEqual(self.mg_boot.uploads, [])

    def test_a_bootloader_image_that_would_not_install_is_refused_before_anything_is_flashed(self) -> None:
        node = self.start(FakeNodeLink(self.relay))
        for bad in (bootloader_gbl(nr.NODE_BOOTLOADER_GECKO), bootloader_gbl(0x03020002, application=True),
                    gbl(b"rcp", 2000)):
            with self.subTest(bad=bad[:16]):
                with self.assertRaisesRegex(nr.RadioError, "--bootloader is not"):
                    nr.convert({**self.images, "bootloader": bad}, self.lines, self.ports)
        self.assertEqual(self.fg_boot.uploads, [])
        self.assertEqual(node.image, b"")

    def test_an_older_node_bootloader_is_refused_and_the_fg25_gets_its_image_back(self) -> None:
        node = self.start(FakeNodeLink(self.relay, version=nr.NODE_BOOTLOADER_MIN + 1))
        with self.assertRaisesRegex(nr.RadioError, "is older than"):
            nr.convert(self.images, self.lines, self.ports)
        self.assertEqual(node.image, b"")
        self.assertEqual(self.fg_boot.uploads[-1].rstrip(b"\xff"), self.images["subghz"].rstrip(b"\xff"))
        self.assertEqual(self.mg_boot.uploads, [])

    def test_a_lost_terminal_does_not_stop_it(self) -> None:
        class Gone:
            def write(self, _: str) -> int:
                raise OSError(5, "Input/output error")

            def flush(self) -> None:
                raise OSError(5, "Input/output error")

        node = self.start(FakeNodeLink(self.relay))
        with mock.patch.object(sys, "stderr", Gone()):
            nr.convert(self.images, self.lines, self.ports)
        self.assertEqual(node.image, self.images["bootloader"])
        self.assertEqual(len(self.fg_boot.uploads), 2)
        self.assertEqual(len(self.mg_boot.uploads), 1)


class NodeCalls(Base):
    def test_a_late_reply_to_an_earlier_call_is_not_taken_for_this_one(self) -> None:
        tty_ = self.pty()
        port = nr.Port(tty_.path, nr.RELAY_BAUD)
        try:
            # A late answer to hello 1 waiting before the call is dropped; one arriving after it
            # is passed over for the answer with the call's id.
            tty_.write(nr.frame("re", [10, 1]))
            time.sleep(0.1)
            later = threading.Timer(0.2, lambda: tty_.write(nr.frame("re", [1, 0, 1, 2]) + nr.frame("re", [10, 0])))
            later.start()
            try:
                self.assertEqual(nr.NodeLink(port).call("bootloader", [10], "re"), [10, 0])
            finally:
                later.join()
        finally:
            port.close()

    def test_a_line_gpioset_cannot_hold_fails_and_is_let_go(self) -> None:
        lines = nr.Lines("false", self.gpioget)
        with self.assertRaisesRegex(nr.RadioError, "could not hold GPIO25 high"):
            lines.hold_high("GPIO25")
        self.assertEqual(self.gpio_calls(), ["input GPIO25"])

    def test_restore_makes_every_line_an_input_and_resets_each_radio(self) -> None:
        self.lines.hold_high("GPIO12")   # as a flash cut short leaves it
        both = list(nr.RADIOS.values())
        nr.restore(self.lines, both)
        nr.restore(self.lines, both)     # and again: nothing changes
        calls = self.gpio_calls()
        for line in ("GPIO12", "GPIO25", "GPIO24", "GPIO23"):
            self.assertIn(f"input {line}", calls)
        resets = [c for c in calls if c.startswith("--toggle")]
        self.assertEqual(resets, ["--toggle 100ms,0 GPIO24=0", "--toggle 100ms,0 GPIO23=0"] * 2)
        # Each reset with the boot lines inputs: the radios run their images.
        self.assertLess(calls.index("input GPIO12"), calls.index("--toggle 100ms,0 GPIO24=0"))
        self.assertLess(calls.index("input GPIO25"), calls.index("--toggle 100ms,0 GPIO23=0"))

    def test_a_terminal_gone_does_not_fail_the_restore(self) -> None:
        # stderr a pipe no one reads, as a dropped SSH session leaves it: exit 0, not 120.
        env = {**os.environ, "NODESCALE_RADIO_GPIOSET": self.gpioset, "NODESCALE_RADIO_GPIOGET": self.gpioget}
        r, w = os.pipe()
        os.close(r)
        try:
            proc = subprocess.run([sys.executable, str(TOOL), "restore", "both"], env=env, stderr=w, stdout=w)
        finally:
            os.close(w)
        self.assertEqual(proc.returncode, 0)

    def test_restore_touches_only_the_radio_it_is_given(self) -> None:
        nr.restore(self.lines, [nr.RADIOS["subghz"]])
        self.assertFalse([c for c in self.gpio_calls() if "GPIO23" in c or "GPIO25" in c])

    def test_restore_ends_a_gpioset_left_holding_a_line(self) -> None:
        # A nodescale-radio killed while it held a boot line leaves its gpioset running.
        orphan = subprocess.Popen([self.gpioset, "GPIO12=1"], start_new_session=True)
        # libgpiod v2's gpioset rewrites its own arguments: /proc shows `gpioset GPIO24 1`.
        rewritten = subprocess.Popen([self.gpioset, "GPIO24", "1"], start_new_session=True)
        other = subprocess.Popen([self.gpioset, "GPIO99=1"], start_new_session=True)   # not a radio's
        try:
            time.sleep(0.3)
            nr.restore(self.lines, [nr.RADIOS["subghz"]])
            self.assertIsNotNone(orphan.wait(2))
            self.assertIsNotNone(rewritten.wait(2))
            self.assertIsNone(other.poll())
        finally:
            for p in (orphan, rewritten, other):
                p.kill()
                p.wait()

    def test_a_signal_while_a_line_is_taken_still_lets_it_go(self) -> None:
        def interrupted(_: float) -> None:
            raise nr.Interrupted("interrupted (SIGHUP)")

        with mock.patch.object(nr.time, "sleep", interrupted), self.assertRaises(nr.Interrupted):
            self.lines.hold_high("GPIO25")
        self.lines.release_all()
        self.assertIn("input GPIO25", self.gpio_calls())

    def test_convert_puts_the_signal_handlers_back(self) -> None:
        before = [signal.getsignal(s) for s in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM)]
        # A bootloader it takes, so that convert gets past its check to its signals; it
        # then fails at the FG25, which no port answers for.
        images = {"relay": gbl(b"r", 100), "bootloader": bootloader_gbl(0x03020002), "rcp": gbl(b"c", 100),
                  "subghz": gbl(b"w", 100)}
        silent = self.pty()
        ports = {"subghz": silent.path, "2p4ghz": silent.path, "relay": silent.path}
        with self.assertRaises(nr.RadioError):
            nr.convert(images, self.lines, ports)
        self.assertEqual([signal.getsignal(s) for s in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM)], before)


if __name__ == "__main__":
    unittest.main(verbosity=1)
