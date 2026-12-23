# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""BLE scanning and advertising: AltBeacons, and service data the application decodes.

Native, in ``firmware/node/mp/modnodescale_ble.c``
(``TheoryOfOps.md`` 7.3). The core runs neither scanning, listening nor
advertising by itself: all are the application's, and stop when the VM restarts.

Each call waits in the VM task, 2 s at most, for the coprocessor that serves
BLE to answer. If it does not answer, the call raises ``OSError``
(``ETIMEDOUT``; ``EIO`` for another failure). The core keeps the scan and the
advertisement, and applies them again once the coprocessor is back; it does not
keep the listen (see :func:`listening`). BLE does not depend on the mesh: the
coprocessor serves it over the coprocessor link whichever mesh the node is on.

Windows wait in a one-window mailbox: a slow application loses windows rather
than queuing them (:func:`stats` counts them as ``dropped``, and
``svc_dropped`` for service data).

:func:`scan` hears AltBeacons. :func:`listen` hears service data (the AD type
that carries a 16-bit service UUID and then the service's bytes), which is how
many open sensor formats advertise, BTHome v2 (UUID ``0xFCD2``) among them. The
core does not know any sensor's format: it matches the UUID and hands the bytes
to :func:`on_service_data`, and the application decodes them. The two are
independent; the radio scans while either is on, at the larger of their duties.
"""

from typing import Any, Callable

def scan(
    enable: bool,
    *,
    mfg: int | None = None,
    prefix: bytes | None = None,
    window_ms: int = 1000,
    duty: int = 25,
) -> None:
    """Scan for AltBeacons, or stop scanning.

    Each window in which anything was heard reaches the :func:`on_beacon`
    callback. ``scan(False)`` stops, and ignores the other arguments.

    :param enable: start (or reconfigure) when true, stop when false.
    :param mfg: the manufacturer ID to match, 0 to 0xFFFF; ``None`` for any.
    :param prefix: the start of the 20-byte beacon ID to match, up to 20
        bytes; ``None`` for any.
    :param window_ms: how often to report, 100 to 60000 ms.
    :param duty: the percentage of the radio's time spent scanning, 1 to 100,
        which a Thread router gives up.
    :raises ValueError: for an argument out of range, or one the coprocessor refuses.
    :raises OSError: ``ETIMEDOUT`` when the coprocessor does not answer, ``EIO`` for
        another failure.
    """

def on_beacon(
    callback: Callable[[tuple[tuple[bytes, int, int, int, int, int, int, bytes], ...]], Any] | None,
) -> None:
    """Call ``callback(window)`` after each scan window in which anything was heard.

    ``window`` is a tuple of up to 24 tuples, one per beacon ID heard:
    ``(id, count, rssi_last, rssi_max, ref_rssi, mfg_rsvd, mfg, addr)``, with
    ``id`` 20 bytes, ``addr`` the advertiser's 6-byte address as received, and
    the RSSIs in dBm. ``None`` stops the calls. An exception in the callback
    is logged with a count, and the application keeps running.

    :raises TypeError: when ``callback`` is neither callable nor ``None``.
    """

def listen(uuids: list[int] | tuple[int, ...] | None, *, window_ms: int = 1000, duty: int = 25) -> None:
    """Hear service data whose 16-bit service UUID is in ``uuids``, or stop.

    Each window in which any was heard reaches the :func:`on_service_data`
    callback. ``listen(None)`` or ``listen([])`` stops, and ignores the other
    arguments. Independent of :func:`scan`: each keeps its own window.

    :param uuids: a list or tuple of 1 to 4 service UUIDs, each 0 to 0xFFFF
        (``[0xFCD2]`` for BTHome v2).
    :param window_ms: how often to report, 100 to 60000 ms.
    :param duty: the percentage of the radio's time spent scanning, 1 to 100,
        which a Thread router gives up. While :func:`scan` is on too, the radio
        scans at the larger of the two.
    :raises ValueError: for an argument out of range, or one the coprocessor
        refuses.
    :raises TypeError: when ``uuids`` is not a list, a tuple or ``None``.
    :raises OSError: ``ETIMEDOUT`` when the coprocessor does not answer, ``EIO``
        for another failure: a coprocessor too old to listen, one whose
        scanner does not start, the coprocessor link down or busy, the core's
        event queue full.

    The call's outcome is not the listen's: a call that times out may have
    been applied, and a coprocessor that restarts forgets the listen. Read
    :func:`listening` for what runs. A stop made while the link is down
    returns without an error: a new link session starts with no listen. A
    call that raises ``EIO`` may not have reached the core (its event queue
    full): the core may then hold the listen it held before, and does not look
    because of it, so make the call again, a few times, a few seconds apart.
    """

def listening() -> bool:
    """Whether the coprocessor runs a listen, as the core last saw it.

    While the coprocessor link is up and a listen is wanted or runs, or a
    :func:`listen` or a stop that reached the core failed and no look has
    succeeded since, the core asks the coprocessor every 2 seconds whether its
    scanner runs one, and this is its answer; a :func:`listen` the coprocessor
    answers with success counts too, until the next look. A coprocessor that
    drops its listen (its scanner did not start again) reads false at the next
    look. A new link session (the coprocessor restarted, or the link was lost)
    makes it false; a look or a call that fails (a refusal, a timeout, the
    link busy or down) leaves it as it was until a look succeeds. A
    coprocessor too old to know :func:`listen` reads false.

    The core does not keep a listen across a coprocessor restart. An
    application that wants one keeps it by comparing this with what it wants
    and calling :func:`listen` again, or ``listen(None)``, while they differ,
    a few seconds apart, a few times more after a call that raised
    ``OSError``, and once whenever what it
    wants changes, even while they agree: this may still show a listen whose
    stop never landed, which the core stops at its next look unless a listen
    is wanted, and a listen the coprocessor refused stays wanted, and looked
    for, until a stop. A repeated call is harmless. ``blesens.py`` does so.
    """

def on_service_data(
    callback: Callable[[tuple[tuple[bytes, int, int, int, int, bytes], ...]], Any] | None,
) -> None:
    """Call ``callback(reports)`` after each listen window in which anything was heard.

    ``reports`` is a tuple of up to 16 tuples, one per advertiser and UUID
    heard: ``(addr, uuid, count, rssi_last, rssi_max, data)``. ``addr`` is the
    advertiser's 6-byte address as received (the byte order :func:`on_beacon`
    gives), ``uuid`` the service UUID, ``count`` the reports coalesced, the
    RSSIs in dBm, and ``data`` the bytes after the UUID in the last report
    heard in the window, up to 27. ``None`` stops the calls. An exception in
    the callback is logged with a count, and the application keeps running.

    :raises TypeError: when ``callback`` is neither callable nor ``None``.
    """

def advertise(
    beacon_id: bytes,
    *,
    ref_rssi: int = -59,
    mfg_rsvd: int = 0,
    mfg: int = 0x005A,
    interval_ms: int = 1000,
    tx_dbm: int = 0,
) -> None:
    """Send one non-connectable AltBeacon, repeatedly, until :func:`advertise_stop`.

    :param beacon_id: exactly 20 bytes.
    :param ref_rssi: the RSSI at 1 m, -128 to 127 dBm.
    :param mfg_rsvd: the manufacturer's reserved byte, 0 to 255.
    :param mfg: the manufacturer ID, 0 to 0xFFFF; 0x005A is the one the
        asset tags in the field carry.
    :param interval_ms: the advertising interval, 20 to 10240 ms.
    :param tx_dbm: the transmit power, -30 to 20 dBm.
    :raises ValueError: for an argument out of range, or one the coprocessor refuses.
    :raises OSError: ``ETIMEDOUT`` when the coprocessor does not answer, ``EIO`` for
        another failure.
    """

def advertise_stop() -> None:
    """Stop advertising.

    :raises OSError: ``ETIMEDOUT`` when the coprocessor does not answer, ``EIO`` for
        another failure.
    """

def stats() -> dict[str, int]:
    """The scan's and the listen's counters.

    ``{"windows": n, "dropped": n, "overflow": n, "svc_windows": n,
    "svc_dropped": n, "svc_overflow": n}``. ``windows``: scan windows the VM
    took. ``dropped``: scan windows replaced before the VM took them (the VM was
    busy). ``overflow``: beacon IDs past the 24 a window holds. The ``svc_``
    keys count the same for :func:`listen`'s windows, whose overflow is
    advertiser and UUID pairs past the 16 a window holds.
    """
