# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The pack guide routes serve each installed pack's agent topics, and nothing outside them."""

from __future__ import annotations

from typing import TYPE_CHECKING

import pytest

from src.simulation.mock.scenarios.factory import NodeFactory
from tests.e2e._harness import E2EHarness

if TYPE_CHECKING:
    from collections.abc import AsyncIterator

pytestmark = [pytest.mark.integration, pytest.mark.asyncio]


@pytest.fixture
async def demo_harness() -> AsyncIterator[E2EHarness]:
    import src.composition.demo

    NodeFactory.compose(packs=[])
    try:
        harness = E2EHarness(use_test_clock=True, scenario="demo_default", app_factory=src.composition.demo.create_app)
        await harness.start()
        try:
            yield harness
        finally:
            await harness.shutdown()
    finally:
        NodeFactory.reset_templates()


async def test_the_index_lists_the_reference_packs_topics(demo_harness: E2EHarness) -> None:
    resp = await demo_harness.client.get("/api/v1/facts/packs")
    assert resp.status_code == 200, resp.text
    [demo, zigbee] = resp.json()["data"]
    assert demo["id"] == "demo"
    assert [(t["name"], t["kind"]) for t in demo["topics"]] == [
        ("ble-sensors", "guide"),
        ("change-an-alarm-threshold", "operation"),
        ("environment-sensor", "guide"),
    ]
    assert zigbee["id"] == "zigbee"
    assert [(t["name"], t["kind"]) for t in zigbee["topics"]] == [
        ("pair-a-zigbee-device", "operation"),
        ("zigbee-devices", "guide"),
    ]
    assert all(t["summary"] for t in (*demo["topics"], *zigbee["topics"]))


async def test_a_topic_is_served_whole(demo_harness: E2EHarness) -> None:
    resp = await demo_harness.client.get("/api/v1/facts/packs/demo/topics/environment-sensor")
    assert resp.status_code == 200, resp.text
    topic = resp.json()["data"]
    assert (topic["packId"], topic["name"], topic["kind"]) == ("demo", "environment-sensor", "guide")
    assert topic["body"].startswith("# ")


@pytest.mark.parametrize(
    "path",
    [
        "/api/v1/facts/packs/nosuch/topics/environment-sensor",
        "/api/v1/facts/packs/demo/topics/nosuch",
        "/api/v1/facts/packs/demo/topics/..%2Fpack",
        "/api/v1/facts/packs/demo/topics/%2E%2E",
        "/api/v1/facts/packs/..%2Fdemo/topics/environment-sensor",
    ],
)
async def test_an_unknown_pack_or_topic_or_a_path_out_is_a_404(demo_harness: E2EHarness, path: str) -> None:
    resp = await demo_harness.client.get(path)
    assert resp.status_code == 404, f"{path}: {resp.status_code} {resp.text}"
