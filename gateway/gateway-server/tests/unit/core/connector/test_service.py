# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The connector service: order, retry, resync, health and error edges, and the token kept private."""

from __future__ import annotations

import json
import logging
from typing import TYPE_CHECKING, Any

import pytest

from src.core.connector import queue as queue_module
from src.core.connector.payload import ConnectorBatch
from src.core.connector.ports import Delivery
from src.core.connector.queue import COMPACT_AFTER, EventQueue
from src.core.connector.service import BACKOFF_FIRST_S, BACKOFF_MAX_S, RESYNC_MIN_GAP_S, ConnectorService
from src.core.connector.settings import ConnectorSettings, ConnectorSettingsError, SettingsFile
from tests._off_loop import Held

if TYPE_CHECKING:
    from pathlib import Path

TOKEN = "connector-test-token"  # noqa: S105 -- a test value
URL = "https://receiver.example/in"
ALARM = {
    "uuid": "u1",
    "node_id": "node-1",
    "device_name": None,
    "feature_set": "envsns",
    "alarm_id": 0,
    "alarm_type": "high_temperature",
    "label": "Temperature high",
    "severity": "warning",
    "occurrence_count": 1,
    "started_at": None,
    "tripped_at": None,
    "returned_to_normal": False,
    "rtn_at": None,
    "acknowledged": False,
    "acknowledged_at": None,
}


class FakeTransport:
    def __init__(self) -> None:
        self.answers: list[Delivery] = []
        self.sent: list[dict[str, Any]] = []
        self.calls: list[tuple[str, str]] = []

    async def post(self, url: str, token: str, body: bytes) -> Delivery:
        self.calls.append((url, token))
        answer = self.answers.pop(0) if self.answers else Delivery(status=200)
        if answer.ok:
            self.sent.append(json.loads(body))
        return answer

    def events(self) -> list[dict[str, Any]]:
        return [e for batch in self.sent for e in batch["events"]]


class FakeHealth:
    def __init__(self) -> None:
        self.reports: list[tuple[str, str, str | None]] = []

    def report_health(self, component: str, state: str, reason: str | None = None) -> None:
        self.reports.append((component, state, reason))


class FakeErrors:
    def __init__(self) -> None:
        self.codes: list[str] = []
        self.messages: list[str] = []

    def report(self, *, error_code: str, severity: int, component: str, message: str, context: Any = None) -> None:
        self.codes.append(error_code)
        self.messages.append(message)


class Clock:
    def __init__(self) -> None:
        self.t = 1000.0

    def __call__(self) -> float:
        return self.t


def _service(
    tmp_path: Path,
    *,
    enabled: bool = True,
    open_alarms: list | None = None,
    heartbeat: Any = None,
    queue: EventQueue | None = None,
):
    settings_file = SettingsFile(tmp_path / "connector.json")
    if enabled:
        settings_file.save(ConnectorSettings(enabled=True, url=URL, token=TOKEN, heartbeat_interval_s=60))
    transport, health, errors, clock = FakeTransport(), FakeHealth(), FakeErrors(), Clock()
    svc = ConnectorService(
        settings_file=settings_file,
        queue=queue if queue is not None else EventQueue(tmp_path / "connector-queue.jsonl"),
        transport=transport,
        identity=lambda: {"id": "gw-1", "name": None, "product": "demo", "version": "1.0"},
        heartbeat=heartbeat
        or (lambda: {"nodes": {"total": 2, "online": 1}, "alarms": {"annunciated": 0}, "health": None}),
        open_alarms=lambda: list(open_alarms or []),
        now_iso=lambda: "2026-11-12T10:00:00+00:00",
        health=health,
        errors=errors,
        monotonic=clock,
    )
    return svc, transport, health, errors, clock


async def test_a_batch_is_valid_and_carries_the_token_only_in_the_header(tmp_path: Path) -> None:
    svc, transport, *_ = _service(tmp_path, open_alarms=[ALARM])
    svc.start()
    await svc.step()
    assert transport.calls == [(URL, TOKEN)]
    batch = transport.sent[0]
    ConnectorBatch.model_validate(batch)
    assert [e["kind"] for e in batch["events"]] == ["alarm_state", "heartbeat"]
    assert TOKEN not in json.dumps(batch)
    assert batch["events"][1]["data"]["nodes"] == {"total": 2, "online": 1}


async def test_events_made_while_the_receiver_is_down_arrive_once_and_in_order(tmp_path: Path) -> None:
    svc, transport, health, errors, clock = _service(tmp_path)
    transport.answers = [Delivery(status=None, error="no response (ConnectError)")] * 3
    await svc.step()  # heartbeat 1: refused
    svc.on_alarm("raise", ALARM)
    clock.t += BACKOFF_FIRST_S
    await svc.step()  # refused again
    svc.on_alarm("clear", {**ALARM, "returned_to_normal": True})
    clock.t += 2 * BACKOFF_FIRST_S
    await svc.step()  # refused a third time
    svc.on_alarm("ack", {**ALARM, "returned_to_normal": True, "acknowledged": True})
    assert svc.status()["queued"] == 4
    assert health.reports[-1][1] == "DEGRADED"
    assert errors.codes == ["connector.delivery_failed"]  # once, on the edge
    clock.t += 4 * BACKOFF_FIRST_S
    await svc.step()
    events = transport.events()
    assert [e["seq"] for e in events] == [1, 2, 3, 4]
    assert [e["data"].get("transition") for e in events] == [None, "raise", "clear", "ack"]
    assert svc.status()["queued"] == 0
    assert health.reports[-1] == ("connector", "OK", None)
    await svc.step()
    assert transport.events() == events  # nothing sent twice


async def test_backoff_doubles_to_its_cap_and_nothing_is_sent_early(tmp_path: Path) -> None:
    svc, transport, _, _, clock = _service(tmp_path)
    transport.answers = [Delivery(status=503)] * 20
    await svc.step()
    waits = []
    for _ in range(8):
        retry_at = svc._retry_at
        waits.append(retry_at - clock.t)
        before = len(transport.calls)
        clock.t = retry_at - 1
        await svc.step()
        assert len(transport.calls) == before  # still backing off
        clock.t = retry_at
        await svc.step()
        assert len(transport.calls) == before + 1
    assert waits == [5, 10, 20, 40, 80, 160, 300, 300]
    assert (BACKOFF_FIRST_S, BACKOFF_MAX_S) == (5, 300)
    assert svc.status()["last_error"] == "HTTP 503"


async def test_while_off_nothing_is_queued_or_sent(tmp_path: Path) -> None:
    svc, transport, health, *_ = _service(tmp_path, enabled=False)
    svc.start()
    svc.on_alarm("raise", ALARM)
    await svc.step()
    assert transport.calls == []
    assert svc.status()["queued"] == 0
    assert health.reports[-1] == ("connector", "UNKNOWN", "off")


async def test_turning_on_sends_the_open_alarms_first(tmp_path: Path) -> None:
    svc, transport, *_ = _service(tmp_path, enabled=False, open_alarms=[ALARM])
    svc.configure(ConnectorSettings(enabled=True, url=URL, token=TOKEN))
    await svc.step()
    assert [e["kind"] for e in transport.events()] == ["alarm_state", "heartbeat"]
    assert transport.events()[0]["data"] == {"resync_id": None, "alarms": [ALARM]}


async def test_configure_refuses_unusable_settings_and_keeps_the_old(tmp_path: Path) -> None:
    svc, *_ = _service(tmp_path)
    with pytest.raises(ConnectorSettingsError):
        svc.configure(ConnectorSettings(enabled=True, url="http://receiver.example/in"))
    assert svc.settings.url == URL


async def test_a_resync_request_resends_the_open_alarms_once(tmp_path: Path) -> None:
    svc, transport, _, _, clock = _service(tmp_path, open_alarms=[ALARM])
    transport.answers = [Delivery(status=200, reply={"resync_request": {"id": "rq-1"}})]
    await svc.step()
    states = [e for e in transport.events() if e["kind"] == "alarm_state"]
    assert [s["data"]["resync_id"] for s in states] == ["rq-1"]
    transport.answers = [Delivery(status=200, reply={"resync_request": {"id": "rq-1"}})]
    clock.t += RESYNC_MIN_GAP_S + 61
    await svc.step()
    assert len([e for e in transport.events() if e["kind"] == "alarm_state"]) == 1  # the same id is served once
    transport.answers = [Delivery(status=200, reply={"resync_request": {"id": "rq-2"}})]
    clock.t += 61
    await svc.step()
    assert len([e for e in transport.events() if e["kind"] == "alarm_state"]) == 2


async def test_resync_requests_closer_than_the_gap_wait(tmp_path: Path) -> None:
    svc, transport, _, _, clock = _service(tmp_path)
    transport.answers = [
        Delivery(status=200, reply={"resync_request": {"id": "a"}}),
        Delivery(status=200, reply={"resync_request": {"id": "b"}}),
        Delivery(status=200, reply={"resync_request": {"id": ""}}),
    ]
    await svc.step()
    clock.t += 61
    await svc.step()
    clock.t += 61
    await svc.step()
    assert [e["data"]["resync_id"] for e in transport.events() if e["kind"] == "alarm_state"] == ["a"]


async def test_a_failed_reading_is_sent_as_null(tmp_path: Path) -> None:
    def broken() -> dict:
        raise RuntimeError("boom")

    svc, transport, *_ = _service(tmp_path, heartbeat=broken)
    await svc.step()
    data = transport.events()[0]["data"]
    assert (data["nodes"], data["alarms"], data["health"]) == (None, None, None)
    ConnectorBatch.model_validate(transport.sent[0])


async def test_the_token_is_in_no_status_error_or_log_line(tmp_path: Path, caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level(logging.DEBUG)
    svc, transport, health, errors, clock = _service(tmp_path)
    transport.answers = [Delivery(status=401)]
    await svc.step()
    svc.configure(ConnectorSettings(enabled=True, url=URL, token=TOKEN + "x"))
    clock.t += BACKOFF_FIRST_S
    await svc.step()
    seen = json.dumps([svc.status(), health.reports, errors.messages]) + caplog.text
    assert TOKEN not in seen


async def test_queued_events_survive_a_restart(tmp_path: Path) -> None:
    svc, transport, _, _, _ = _service(tmp_path)
    transport.answers = [Delivery(status=500)]
    await svc.step()
    svc.on_alarm("raise", ALARM)
    await svc.flush()  # what the service does when it stops
    again, transport2, *_ = _service(tmp_path)
    await again.step()
    kinds = [e["kind"] for e in transport2.events()]
    assert kinds[:2] == ["heartbeat", "alarm"]
    assert [e["seq"] for e in transport2.events()] == [1, 2, 3]
    assert transport2.events()[0]["session"] != transport2.events()[2]["session"]


async def test_an_alarm_on_a_full_queue_is_written_and_compacted_off_the_loop(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The append's fsync and the full queue's compaction both run in a worker thread."""
    path = tmp_path / "connector-queue.jsonl"
    svc, *_ = _service(tmp_path, queue=EventQueue(path, max_events=3))
    for _ in range(3 + COMPACT_AFTER - 1):  # full, one drop short of a compaction
        svc.on_alarm("raise", ALARM)
    await svc.flush()
    assert len(path.read_text().splitlines()) == 3 + COMPACT_AFTER - 1
    fsync = Held(queue_module.os.fsync)
    monkeypatch.setattr(queue_module.os, "fsync", fsync)
    svc.on_alarm("clear", {**ALARM, "returned_to_normal": True})
    await svc.flush()
    assert fsync.on_loop == [False, False]  # the append, then the compaction's rewrite
    assert fsync.loop_ran == [True, True]
    assert len(path.read_text().splitlines()) == 3
    assert svc.status()["queued"] == 3
    assert svc.status()["dropped"] == COMPACT_AFTER


async def test_a_delivered_batch_leaves_the_queue_off_the_loop(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Dropping what the receiver took rewrites the queue's file, in a worker thread."""
    queue = EventQueue(tmp_path / "connector-queue.jsonl")
    svc, transport, *_ = _service(tmp_path, queue=queue)
    svc.on_alarm("raise", ALARM)
    drop = Held(queue.drop_through)
    monkeypatch.setattr(queue, "drop_through", drop)
    await svc.step()
    assert [e["kind"] for e in transport.events()] == ["alarm", "heartbeat"]
    assert drop.on_loop == [False]
    assert drop.loop_ran == [True]
    assert svc.status()["queued"] == 0


async def test_an_event_that_cannot_be_written_is_dropped_and_its_seq_used_again(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    svc, transport, _, errors, _ = _service(tmp_path)
    real = EventQueue.append_many
    failures = [OSError(28, "No space left on device")]

    def append_many(queue: EventQueue, events: list[dict[str, Any]]) -> None:
        if failures:
            raise failures.pop()
        real(queue, events)

    monkeypatch.setattr(EventQueue, "append_many", append_many)
    svc.on_alarm("raise", ALARM)
    await svc.flush()
    assert svc.status()["dropped"] == 1
    assert svc.status()["queued"] == 0
    assert errors.codes == ["connector.queue_write_failed"]
    svc.on_alarm("clear", {**ALARM, "returned_to_normal": True})
    await svc.step()
    assert [(e["seq"], e["kind"]) for e in transport.events()] == [(1, "alarm"), (2, "heartbeat")]
    assert errors.codes == ["connector.queue_write_failed"]  # once, on the edge
