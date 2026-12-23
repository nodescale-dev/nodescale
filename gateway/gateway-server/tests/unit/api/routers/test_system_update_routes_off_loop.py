# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The update check waits on the updater sidecar off the event loop.

It is an HTTP call with a 10 s timeout. While it waits, every other coroutine
(the mesh poll loop, the advertisement, other requests) keeps the loop. The test
holds the call in its thread until the loop has run (``Held``).
"""

from __future__ import annotations

from unittest.mock import MagicMock

import pytest

from src.api.routers.system_routes import get_updates
from tests._off_loop import Held

pytestmark = pytest.mark.unit


async def test_the_update_check_waits_for_the_tags_off_the_loop() -> None:
    list_tags = Held(lambda: ["v1.0.0"])
    registry = MagicMock(**{"list_tags.side_effect": list_tags})
    response = await get_updates(registry=registry)
    assert response.data is not None
    assert response.data.current_version is not None
    registry.list_tags.assert_called_once()
    assert list_tags.on_loop == [False]
    assert list_tags.loop_ran == [True]
