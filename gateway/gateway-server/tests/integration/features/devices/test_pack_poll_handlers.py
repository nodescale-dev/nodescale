# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""A pack's poll handlers run after the core's alarm handlers, with what they were promised.

Two test packs give poll handlers (``PackServices.poll_handlers``): the first
two, the second one. On every poll each runs after the core's last alarm
handler (the safe hold), in pack order and in list order within a pack, and
each factory was handed the app's alarm registry and node registry. An alarm
a handler raises and its pack names in ``gateway_derived_alarms`` survives the
node's alarm masks, which clear the same alarm left undeclared.
"""

from __future__ import annotations

from typing import TYPE_CHECKING, Any

import pytest

import src.core.devices.use_cases.handlers.app_hold_alarm_handler as app_hold_module
from src.app import create_app
from src.composition.contract import PackRegistration, PackServices, PollHandlerDeps
from src.composition.pack_registries import reset_to
from src.core.alarms.entities.alarm_events import AlarmEvent
from src.mesh.features_desc import NODE_SET
from src.simulation.mock.scenarios.factory import NodeFactory
from tests.e2e._harness import E2EHarness

if TYPE_CHECKING:
    from collections.abc import AsyncIterator, Callable

    from fastapi import FastAPI

pytestmark = [pytest.mark.integration, pytest.mark.asyncio]

DERIVED_ID = 40
UNDECLARED_ID = 41


class _Recorder:
    """What the handlers saw: the order they ran in, and the deps each factory was handed."""

    def __init__(self) -> None:
        self.ran: list[tuple[str, str]] = []
        self.deps: dict[str, PollHandlerDeps] = {}
        self.raised: set[str] = set()

    def factory(self, name: str, *, raise_alarms: bool = False) -> Callable[[PollHandlerDeps], Any]:
        def make(deps: PollHandlerDeps) -> Callable[[Any, Any], None]:
            self.deps[name] = deps

            def handler(_store: Any, result: Any) -> None:
                self.ran.append((name, result.device_id))
                if raise_alarms and result.device_id not in self.raised:
                    self._raise(deps, result.device_id)

            return handler

        return make

    def _raise(self, deps: PollHandlerDeps, device_id: str) -> None:
        node_id = deps.node_registry.node_for_mac(device_id)
        node = deps.node_registry.get(device_id)
        if node_id is None or node is None or "alarms_active" not in (node.get_feature_data(NODE_SET) or {}):
            return
        self.raised.add(device_id)
        deps.alarm_registry.get_or_create(node_id).process_alarm_events(
            [
                AlarmEvent(
                    node_id=node_id,
                    device_id=device_id,
                    alarm_id=alarm_id,
                    is_active=True,
                    causality="binary",
                    event_type="alarm_active",
                    feature_set=NODE_SET,
                    message=f"Test pack alarm {alarm_id}",
                )
                for alarm_id in (DERIVED_ID, UNDECLARED_ID)
            ]
        )


@pytest.fixture
async def two_packs(monkeypatch: pytest.MonkeyPatch) -> AsyncIterator[tuple[E2EHarness, _Recorder]]:
    recorder = _Recorder()
    make_hold = app_hold_module.make_app_hold_alarm_handler

    def make_recorded_hold(*args: Any, **kwargs: Any) -> Callable[[Any, Any], None]:
        hold = make_hold(*args, **kwargs)

        def handler(store: Any, result: Any) -> None:
            hold(store, result)
            recorder.ran.append(("core alarms", result.device_id))

        return handler

    # The app builds its chain from the module's name at startup.
    monkeypatch.setattr(app_hold_module, "make_app_hold_alarm_handler", make_recorded_hold)

    first = PackRegistration(
        id="first",
        lifespan_services=(
            lambda _ctx: PackServices(
                poll_handlers=[recorder.factory("first.1", raise_alarms=True), recorder.factory("first.2")]
            ),
        ),
        gateway_derived_alarms=frozenset({(NODE_SET, DERIVED_ID)}),
    )
    second = PackRegistration(
        id="second",
        lifespan_services=(lambda _ctx: PackServices(poll_handlers=[recorder.factory("second.1")]),),
    )

    def build() -> FastAPI:
        composed = [first, second]
        reset_to(composed)
        return create_app(packs=composed, border_router_default="mock")

    NodeFactory.compose(packs=[])
    try:
        harness = E2EHarness(use_test_clock=True, scenario="demo_default", app_factory=build)
        await harness.start()
        try:
            yield harness, recorder
        finally:
            await harness.shutdown()
    finally:
        NodeFactory.reset_templates()
        reset_to([])


async def test_pack_poll_handlers_run_after_the_core_alarms_in_pack_and_list_order(
    two_packs: tuple[E2EHarness, _Recorder],
) -> None:
    harness, recorder = two_packs
    await harness.advertise()
    for _ in range(3):
        await harness.poll()

    order = ["core alarms", "first.1", "first.2", "second.1"]
    runs = [i for i, (name, _) in enumerate(recorder.ran) if name == "core alarms"]
    assert runs, "no poll reached the handler chain"
    for start in runs:
        window = recorder.ran[start : start + len(order)]
        assert [name for name, _ in window] == order
        assert len({device for _, device in window}) == 1

    assert set(recorder.deps) == {"first.1", "first.2", "second.1"}
    for deps in recorder.deps.values():
        assert deps.alarm_registry is harness.app.state.alarm_registry
        assert deps.node_registry is harness.node_registry


async def test_a_pack_derived_alarm_survives_the_node_masks(two_packs: tuple[E2EHarness, _Recorder]) -> None:
    harness, recorder = two_packs
    await harness.advertise()
    for _ in range(4):
        await harness.poll()

    assert recorder.raised, "no node reported its node alarm masks"
    for mac in recorder.raised:
        node_id = harness.node_id_for(mac)
        active = harness.app.state.alarm_registry.get_or_create(node_id).active_alarms
        # The node's masks never carried either bit: the undeclared alarm is
        # reconciled away on the next poll, the declared one stays.
        assert (node_id, NODE_SET, DERIVED_ID) in active
        assert (node_id, NODE_SET, UNDECLARED_ID) not in active
