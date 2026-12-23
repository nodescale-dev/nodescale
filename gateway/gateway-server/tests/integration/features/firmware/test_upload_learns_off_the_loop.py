# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""After an upload the stored bundle is read for its log strings and feature sets off the event loop.

Boots the demo on the E2E harness, whose client runs the app on the test's own event loop, and
holds every read of the stored bundle in its thread until that loop has run (``Held``). Each read
runs in a worker thread, the loop runs while it is in flight, and the bundle's feature sets are
still learned.
"""

from __future__ import annotations

from pathlib import Path
from typing import TYPE_CHECKING

import pytest

from src.core.firmware.rules.bundle_rules import parse_bundle
from src.simulation.mock.scenarios.factory import NodeFactory
from tests._off_loop import Held
from tests.e2e._harness import E2EHarness
from tests.fixtures.app_schemas import climate_bundle

if TYPE_CHECKING:
    from collections.abc import AsyncIterator

pytestmark = [pytest.mark.integration, pytest.mark.asyncio]

STORED = "climate-0.1.0.fpk"


@pytest.fixture
async def demo_harness() -> AsyncIterator[E2EHarness]:
    import src.composition.demo

    NodeFactory.compose(packs=[])
    try:
        harness = E2EHarness(scenario="demo_default", app_factory=src.composition.demo.create_app)
        await harness.start()
        try:
            yield harness
        finally:
            await harness.shutdown()
    finally:
        NodeFactory.reset_templates()


async def test_the_stored_bundle_is_read_off_the_loop(
    demo_harness: E2EHarness, monkeypatch: pytest.MonkeyPatch
) -> None:
    real = Path.read_bytes
    stored_reads = Held(real)

    def read_bytes(self: Path) -> bytes:
        return stored_reads(self) if self.name == STORED else real(self)

    monkeypatch.setattr(Path, "read_bytes", read_bytes)
    blob = climate_bundle()
    resp = await demo_harness.client.post(
        "/api/v1/firmware/upload", files={"file": (STORED, blob, "application/octet-stream")}
    )
    assert resp.status_code in (200, 201), resp.text
    assert stored_reads.on_loop, "the stored bundle was never read"
    assert not any(stored_reads.on_loop), stored_reads.on_loop
    assert all(stored_reads.loop_ran), stored_reads.loop_ran
    assert demo_harness.app.state.learned_schema_service.sets_of(parse_bundle(blob).sha256)
