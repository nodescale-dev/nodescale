# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Which nodes a campaign enrolls by default, and which it refuses."""

from __future__ import annotations

from dataclasses import replace

import pytest

from src.core.mfota.entities import NodeFacts
from src.core.mfota.rules.eligibility import SIGNED_BUNDLES, TRANSIT_ROLE, assess, takes_transit
from src.packs.demo.registration import WP2_FIRST_RECEIVER

pytestmark = pytest.mark.unit

# A made-up board's first receiving release per processor. Core names none: which boards run
# the receiver is a pack's fact, not core's.
_RECEIVER = {"main": "7.1", "coproc": "7.3"}

# The device types a product's packs declare as carrying the receiver, each with its board's
# first receiving release (two made-up kinds sharing one table).
_ROLES = {"probe": _RECEIVER, "gauge": _RECEIVER}


def _node(
    *, device_type: str | None = "probe", main_cur: float | None = 7.1, coproc_cur: float | None = 2.0,
    processor: str = "main",
) -> NodeFacts:  # fmt: skip
    return NodeFacts(
        node_id="wp",
        name="Row 1",
        device_type=device_type,
        online=True,
        last_seen=None,
        goal=None,
        pct=None,
        state=None,
        error=None,
        armed=None,
        processor=processor,
        versions={"main": main_cur, "coproc": coproc_cur},
    )


def test_receiver_capable_node_is_eligible() -> None:
    c = assess(_node(), processor="main", version="7.2", in_rollout=False, receiver_roles=_ROLES)
    assert (c.eligible, c.selectable, c.reason) == (True, True, None)


def test_a_second_declared_kind_is_eligible() -> None:
    assert assess(
        _node(device_type="gauge"), processor="main", version="7.2", in_rollout=False, receiver_roles=_ROLES
    ).eligible


def test_a_node_in_a_rollout_cannot_be_selected() -> None:
    c = assess(_node(), processor="main", version="7.2", in_rollout=True, receiver_roles=_ROLES)
    assert (c.eligible, c.selectable, c.reason) == (False, False, "in an active rollout")


@pytest.mark.parametrize(
    ("node", "reason"),
    [
        (_node(main_cur=7.0), "Main 7 has no multicast receiver (needs 7.1+)"),
        (_node(main_cur=None), "firmware version not reported yet"),
        (_node(device_type="relay"), "relay has no multicast receiver"),
        (_node(device_type=None), "device type not reported yet"),
        (_node(main_cur=7.2), "already runs 7.2"),
    ],
)
def test_soft_reasons_leave_the_node_selectable(node: NodeFacts, reason: str) -> None:
    c = assess(node, processor="main", version="7.2", in_rollout=False, receiver_roles=_ROLES)
    assert (c.eligible, c.selectable, c.reason) == (False, True, reason)


def _coproc(**kw) -> NodeFacts:
    return _node(processor="coproc", **kw)


def test_coproc_needs_the_main_release_that_stages_a_coproc_image() -> None:
    c = assess(_coproc(main_cur=7.2), processor="coproc", version="2.1", in_rollout=False, receiver_roles=_ROLES)
    assert (c.eligible, c.selectable) == (False, True)
    assert c.reason == "Main 7.2 has no Coprocessor multicast receiver (needs 7.3+)"


def test_coproc_candidate_on_7_3_is_eligible() -> None:
    c = assess(_coproc(main_cur=7.3), processor="coproc", version="2.1", in_rollout=False, receiver_roles=_ROLES)
    assert (c.eligible, c.reason, c.main_cur, c.coproc_cur) == (True, None, 7.3, 2.0)


def test_coproc_already_runs_compares_the_coproc_version() -> None:
    c = assess(
        _coproc(main_cur=7.3, coproc_cur=2.1),
        processor="coproc",
        version="2.1",
        in_rollout=False,
        receiver_roles=_ROLES,
    )
    assert c.reason == "already runs 2.1"
    # A main SoC version that happens to equal the image's is not the coprocessor running it.
    assert assess(
        _coproc(main_cur=7.3), processor="coproc", version="7.3", in_rollout=False, receiver_roles=_ROLES
    ).eligible


def test_coproc_version_not_reported_yet() -> None:
    c = assess(
        _coproc(main_cur=7.3, coproc_cur=None),
        processor="coproc",
        version="2.1",
        in_rollout=False,
        receiver_roles=_ROLES,
    )
    assert c.reason == "Coproc version not reported yet"


def test_the_receiver_roles_come_from_the_caller() -> None:
    """A pack that ships the receiver on another board makes that board eligible,
    and a product whose packs declare none enrolls nothing by default."""
    node = _node(device_type="envsensor")
    assert assess(
        node, processor="main", version="7.2", in_rollout=False, receiver_roles={"envsensor": _RECEIVER}
    ).eligible
    c = assess(_node(), processor="main", version="7.2", in_rollout=False, receiver_roles={})
    assert (c.eligible, c.selectable, c.reason) == (False, True, "probe has no multicast receiver")


_DEMO_ROLES = {"env_sensor": WP2_FIRST_RECEIVER}


def test_a_wp2_receiver_counts_from_its_own_core_release() -> None:
    """The core of a node with a coprocessor numbers from 0.1: 0.3 carries the receiver for both processors."""
    wp2 = _node(device_type="env_sensor", main_cur=0.3, coproc_cur=0.2)
    c = assess(wp2, processor="main", version="0.4", in_rollout=False, receiver_roles=_DEMO_ROLES)
    assert (c.eligible, c.reason) == (True, None)
    wp2_coproc = _node(device_type="env_sensor", main_cur=0.3, coproc_cur=0.2, processor="coproc")
    assert assess(wp2_coproc, processor="coproc", version="0.3", in_rollout=False, receiver_roles=_DEMO_ROLES).eligible
    old = _node(device_type="env_sensor", main_cur=0.2)
    c = assess(old, processor="main", version="0.4", in_rollout=False, receiver_roles=_DEMO_ROLES)
    assert (c.eligible, c.reason) == (False, "Main 0.2 has no multicast receiver (needs 0.3+)")


def _app_node(main_cur: float | None, app_cur: str | None = "envsensor@0.2.0") -> NodeFacts:
    node = _node(device_type="env_sensor", main_cur=main_cur, processor="app")
    return replace(node, app_cur=app_cur, runs_apps=True)


@pytest.mark.parametrize("main_cur", [1.2, 1.1])
def test_a_core_that_cannot_read_a_signed_bundle_is_refused_one(main_cur: float) -> None:
    """A core older than its type's SIGNED_BUNDLES release refuses a signed bundle outright, so a
    campaign sending the signed form cannot enroll it; the unsigned form it takes as before."""
    node = _app_node(main_cur)
    signed = assess(
        node, processor="app", version="envsensor@0.3.0", in_rollout=False, receiver_roles=_DEMO_ROLES, signed=True
    )
    first = WP2_FIRST_RECEIVER[SIGNED_BUNDLES]
    assert (signed.eligible, signed.selectable) == (False, False)
    assert signed.reason == f"Main {main_cur:g} cannot read a signed bundle (needs {first}+)"
    unsigned = assess(node, processor="app", version="envsensor@0.3.0", in_rollout=False, receiver_roles=_DEMO_ROLES)
    assert unsigned.selectable
    assert unsigned.reason != signed.reason


def test_a_core_that_reads_signed_bundles_is_eligible_for_one() -> None:
    first = float(WP2_FIRST_RECEIVER[SIGNED_BUNDLES])
    c = assess(
        _app_node(first), processor="app", version="envsensor@0.3.0", in_rollout=False,
        receiver_roles=_DEMO_ROLES, signed=True,
    )  # fmt: skip
    assert (c.eligible, c.selectable, c.reason) == (True, True, None)


def test_a_type_that_names_no_signed_bundle_release_is_not_refused_for_one() -> None:
    roles = {"env_sensor": {k: v for k, v in WP2_FIRST_RECEIVER.items() if k != SIGNED_BUNDLES}}
    c = assess(
        _app_node(1.2), processor="app", version="envsensor@0.3.0", in_rollout=False, receiver_roles=roles,
        signed=True,
    )  # fmt: skip
    assert (c.eligible, c.selectable) == (True, True)


def test_the_signed_bundle_release_gates_only_a_bundle() -> None:
    node = _node(device_type="env_sensor", main_cur=1.2)
    c = assess(node, processor="main", version="1.4", in_rollout=False, receiver_roles=_DEMO_ROLES, signed=True)
    assert (c.eligible, c.reason) == (True, None)


@pytest.mark.parametrize(
    ("node", "takes"),
    [
        (_node(main_cur=7.4), True),
        (_node(main_cur=7.5), True),
        (_node(main_cur=7.3), False),  # drops a target-5 campaign unseen
        (_node(main_cur=None), False),  # its core not reported yet
        (_node(device_type=None, main_cur=7.4), False),
        (_node(device_type="gauge", main_cur=7.4), False),  # its type names no transit release
    ],
)
def test_a_bundle_in_transit_goes_to_a_core_that_expands_it(node: NodeFacts, takes: bool) -> None:
    roles = {"probe": {**_RECEIVER, TRANSIT_ROLE: "7.4"}, "gauge": _RECEIVER}
    assert takes_transit(node, roles) is takes
