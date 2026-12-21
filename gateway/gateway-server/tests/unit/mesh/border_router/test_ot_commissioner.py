# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The gateway as its Thread network's commissioner: the ot-ctl commands it sends, and the joining code kept to one line."""

from __future__ import annotations

import pytest
from pydantic import SecretStr

from src.mesh.border_router.contract import CommissionerError
from src.mesh.border_router.openthread import OpenThreadBorderRouterAdapter
from src.mesh.border_router.ot_commissioner import OtJoinerCommissioner
from src.mesh.border_router.ot_ctl import OtCtlClient
from tests.unit.mesh.border_router.commissioner_fake import FakeCommissionerDaemon

pytestmark = pytest.mark.unit

EUI64 = "18b4300000000002"
CODE = "J01NME"


async def _no_sleep(_: float) -> None:
    return None


def _commissioner(daemon: FakeCommissionerDaemon, **kwargs: object) -> OtJoinerCommissioner:
    return OtJoinerCommissioner(daemon.client(), sleep=_no_sleep, **kwargs)  # type: ignore[arg-type]


async def test_a_disabled_commissioner_is_started_then_the_joiner_added() -> None:
    daemon = FakeCommissionerDaemon(petition_reads=2)
    await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 600)
    assert daemon.sent == [
        "commissioner state",
        "commissioner start",
        "commissioner state",
        "commissioner state",
        "commissioner state",
        f"commissioner joiner add {EUI64} {CODE} 600",
    ]
    assert daemon.joiners == {EUI64: (CODE, 600)}


async def test_an_active_commissioner_is_not_started_again() -> None:
    daemon = FakeCommissionerDaemon(state="active")
    await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 30)
    assert daemon.sent == ["commissioner state", f"commissioner joiner add {EUI64} {CODE} 30"]


async def test_a_petitioning_commissioner_is_waited_for() -> None:
    daemon = FakeCommissionerDaemon(state="petitioning", petition_reads=1)
    await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 600)
    assert "commissioner start" not in daemon.sent
    assert daemon.joiners == {EUI64: (CODE, 600)}


async def test_a_petition_the_leader_never_accepts_is_refused_in_time() -> None:
    daemon = FakeCommissionerDaemon(petition_reads=10_000)
    ticks = iter(range(1000))
    commissioner = _commissioner(daemon, start_timeout_s=5.0, monotonic=lambda: float(next(ticks)))
    with pytest.raises(CommissionerError) as raised:
        await commissioner.add_joiner(EUI64, SecretStr(CODE), 600)
    assert raised.value.reason == "unavailable"
    assert daemon.joiners == {}


async def test_a_gateway_on_no_network_cannot_commission() -> None:
    daemon = FakeCommissionerDaemon(attached=False)
    with pytest.raises(CommissionerError) as raised:
        await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 600)
    assert raised.value.reason == "not_ready"


async def test_a_daemon_built_without_a_commissioner_says_so() -> None:
    daemon = FakeCommissionerDaemon(has_commissioner=False)
    with pytest.raises(CommissionerError) as raised:
        await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 600)
    assert raised.value.reason == "unsupported"
    assert await _commissioner(daemon).state() == "unsupported"
    with pytest.raises(CommissionerError) as raised:
        await _commissioner(daemon).remove_joiner(EUI64)
    assert raised.value.reason == "unsupported"


async def test_a_full_joiner_table_is_refused_without_the_code() -> None:
    daemon = FakeCommissionerDaemon(state="active", capacity=0)
    with pytest.raises(CommissionerError) as raised:
        await _commissioner(daemon).add_joiner(EUI64, SecretStr(CODE), 600)
    assert raised.value.reason == "full"
    assert CODE not in str(raised.value)


async def test_a_radio_that_does_not_answer_is_unavailable() -> None:
    def refuse() -> object:
        raise ConnectionRefusedError("no daemon")

    commissioner = OtJoinerCommissioner(OtCtlClient("x", connect=refuse), sleep=_no_sleep)  # type: ignore[arg-type]
    with pytest.raises(CommissionerError) as raised:
        await commissioner.add_joiner(EUI64, SecretStr(CODE), 600)
    assert raised.value.reason == "unavailable"
    assert await commissioner.state() == "unavailable"


async def test_the_code_is_in_no_log_line_and_no_error(caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level("DEBUG")
    daemon = FakeCommissionerDaemon(petition_reads=0)
    daemon.unsolicited.append("Commissioner: Joiner start 2a3b4c5d6e7f8091")
    commissioner = _commissioner(daemon)
    await commissioner.add_joiner(EUI64, SecretStr(CODE), 600)
    daemon.state = "disabled"
    with pytest.raises(CommissionerError) as raised:
        daemon.start_error = "Error 1: Failed"
        await commissioner.add_joiner(EUI64, SecretStr(CODE), 600)
    assert "Joiner start 2a3b4c5d6e7f8091" in caplog.text
    assert CODE not in caplog.text
    assert CODE not in str(raised.value)


async def test_remove_sends_the_remove_and_tolerates_an_entry_already_gone() -> None:
    daemon = FakeCommissionerDaemon(state="active", joiners={EUI64: (CODE, 600)})
    commissioner = _commissioner(daemon)
    await commissioner.remove_joiner(EUI64)
    await commissioner.remove_joiner(EUI64)
    daemon.state = "disabled"
    await commissioner.remove_joiner(EUI64)
    assert daemon.sent == [f"commissioner joiner remove {EUI64}"] * 3
    assert daemon.joiners == {}


async def test_state_reads_the_commissioner_state() -> None:
    daemon = FakeCommissionerDaemon(state="active")
    assert await _commissioner(daemon).state() == "active"
    assert daemon.sent == ["commissioner state"]


def test_the_openthread_adapter_offers_its_commissioner() -> None:
    adapter = OpenThreadBorderRouterAdapter(ctl=FakeCommissionerDaemon().client())
    assert isinstance(adapter.joiner_commissioner, OtJoinerCommissioner)
