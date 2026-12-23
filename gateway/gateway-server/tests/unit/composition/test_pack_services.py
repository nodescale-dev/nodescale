# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""``ComposedPackServices``: what the packs' lifespan services hand the core, joined once."""

from __future__ import annotations

from typing import Any
from unittest.mock import MagicMock

import pytest

from src.composition.contract import PackServices
from src.composition.errors import PackConflictError
from src.composition.pack_services import ComposedPackServices

pytestmark = pytest.mark.unit


def _late(provided: dict[str, Any]) -> Any:
    async def start_late(_context: Any) -> dict[str, Any]:
        return provided

    return start_late


def test_list_fields_join_in_pack_order_and_per_pack_fields_keep_their_pack() -> None:
    first, second = MagicMock(name="first"), MagicMock(name="second")
    composed = ComposedPackServices.of(
        [
            ("a", PackServices(ingestion_handlers=[first], command_handlers={"a_job": first})),
            ("b", PackServices(ingestion_handlers=[second], diag_views={"b_view": second})),
        ]
    )

    assert composed.ingestion_handlers == [first, second]
    assert composed.poll_handlers == []
    assert composed.command_handlers == [("a", {"a_job": first}), ("b", {})]
    assert composed.diag_views == {"b_view": second}


def test_provided_services_merge_by_name() -> None:
    service = object()

    composed = ComposedPackServices.of([("a", PackServices(provided={"bulk_orchestrator": service}))])

    assert composed.provided == {"bulk_orchestrator": service}


def test_a_name_two_packs_provide_stops_startup() -> None:
    with pytest.raises(PackConflictError):
        ComposedPackServices.of(
            [
                ("a", PackServices(provided={"calibration_repo": object()})),
                ("b", PackServices(provided={"calibration_repo": object()})),
            ]
        )


@pytest.mark.asyncio
async def test_a_late_start_adds_what_it_provides() -> None:
    service = object()
    composed = ComposedPackServices.of([("a", PackServices(start_late=_late({"late_service": service})))])

    await composed.start_late(MagicMock())

    assert composed.provided == {"late_service": service}


@pytest.mark.asyncio
async def test_a_late_start_providing_another_packs_name_stops_startup() -> None:
    composed = ComposedPackServices.of(
        [
            ("a", PackServices(provided={"calibration_repo": object()})),
            ("b", PackServices(start_late=_late({"calibration_repo": object()}))),
        ]
    )

    with pytest.raises(PackConflictError):
        await composed.start_late(MagicMock())


def test_a_field_reads_what_the_packs_hold_when_it_is_read() -> None:
    """A pack may fill a list after its builder returned (at its late start): the join sees it."""
    served = PackServices()
    composed = ComposedPackServices.of([("a", served)])
    view = object()

    served.diag_views["late_view"] = view

    assert composed.diag_views == {"late_view": view}
