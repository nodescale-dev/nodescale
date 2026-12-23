# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Fake of ``nodescale.ble``: AltBeacon scanning, service data and advertising.

``Node.beacons(window)`` delivers a scan window, ``Node.service_data(reports)`` a listen window.
``Node.ble_listen`` is the listen the coprocessor runs, which ``listening()`` reports (on a node,
as the core's next look at the coprocessor shows it, within 2 s; here at once), with the core's
and the coprocessor's rules: a call the coprocessor accepts sets it, and one it refuses
(``Node.ble_accepts`` false) raises ``OSError`` and leaves it as it was. While
``Node.ble_scanner`` is false the coprocessor's scanner does not start: a listen raises
``OSError`` (its E_STATE) and the coprocessor drops the listen it ran, and so does a scan, which
restarts the scanner. Setting ``Node.ble_listen`` to ``None`` plays a coprocessor that
restarted, which forgets the listen.
"""

import errno

#: The node this copy belongs to: the loader sets it once the module has run.
_node = None


def scan(enable, *, mfg=None, prefix=None, window_ms=1000, duty=25):
    if not _node.ble_scanner:
        _node.ble_listen = None   # the scanner did not start again: the listen is dropped
    if not enable:
        _node.ble_scan = None
        return
    if mfg is not None and not 0 <= mfg <= 0xFFFF:
        raise ValueError("mfg is 0 to 0xFFFF")
    if prefix is not None and len(prefix) > 20:
        raise ValueError("a prefix is up to 20 bytes")
    if not 100 <= window_ms <= 60000:
        raise ValueError("window_ms is 100 to 60000")
    if not 1 <= duty <= 100:
        raise ValueError("duty is 1 to 100")
    _node.ble_scan = {"enable": True, "mfg": mfg, "prefix": None if prefix is None else bytes(prefix),
                      "window_ms": window_ms, "duty": duty}


def on_beacon(callback):
    if callback is not None and not callable(callback):
        raise TypeError("the callback must be callable or None")
    _node.ble_callback = callback


def listen(uuids, *, window_ms=1000, duty=25):
    if not uuids:
        _answer()
        _node.ble_listen = None
        return
    uuids = tuple(uuids)
    if len(uuids) > 4:
        raise ValueError("uuids: 1 to 4")
    if not all(0 <= u <= 0xFFFF for u in uuids):
        raise ValueError("a UUID is 0 to 0xFFFF")
    if not 100 <= window_ms <= 60000:
        raise ValueError("window_ms is 100 to 60000")
    if not 1 <= duty <= 100:
        raise ValueError("duty is 1 to 100")
    _answer()
    if not _node.ble_scanner:
        _node.ble_listen = None
        raise OSError(errno.EIO, "the coprocessor's scanner did not start")
    _node.ble_listen = {"uuids": uuids, "window_ms": window_ms, "duty": duty}


def _answer():
    if not _node.ble_accepts:
        raise OSError(errno.EIO, "the coprocessor refused the listen")


def listening():
    return _node.ble_listen is not None


def on_service_data(callback):
    if callback is not None and not callable(callback):
        raise TypeError("the callback must be callable or None")
    _node.ble_svc_callback = callback


def advertise(beacon_id, *, ref_rssi=-59, mfg_rsvd=0, mfg=90, interval_ms=1000, tx_dbm=0):
    if len(beacon_id) != 20:
        raise ValueError("a beacon ID is exactly 20 bytes")
    if not (-128 <= ref_rssi <= 127 and 0 <= mfg_rsvd <= 255 and 0 <= mfg <= 0xFFFF
            and 20 <= interval_ms <= 10240 and -30 <= tx_dbm <= 20):
        raise ValueError("an argument is out of range")
    _node.ble_advert = {"beacon_id": bytes(beacon_id), "ref_rssi": ref_rssi, "mfg_rsvd": mfg_rsvd,
                        "mfg": mfg, "interval_ms": interval_ms, "tx_dbm": tx_dbm}


def advertise_stop():
    _node.ble_advert = None


def stats():
    return dict(_node.ble_stats)
