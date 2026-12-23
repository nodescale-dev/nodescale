# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Every registry the packs fill resets to the core's entries.

A process that composes one product after another (a test run) relies on
``reset_to`` leaving nothing of the last product behind. Each registry on the
roster (``REGISTRIES``) has a probe here that reads its state; installing
packs moves the probes, and resetting brings every one back to what the core
alone gives. A registry added to the roster without a probe fails
``test_every_registry_on_the_roster_has_a_probe``.
"""

from __future__ import annotations

import threading
from typing import TYPE_CHECKING, Any

import pytest

import src.core.devices.rules.device_classification as device_classification
from src.composition.contract import PackRegistration
from src.composition.pack_registries import OPEN_VOCABULARIES, REGISTRIES, reset_to
from src.core.alarms.catalog import DEFAULT_ALARM_CATALOG
from src.core.alarms.critical_types import critical_alarm_types
from src.core.alarms.gateway_derived import gateway_derived_alarms
from src.core.alarms.threshold_source import alarm_threshold_builder
from src.core.alarms.use_cases.schemas.alarm_detail_model import alarm_detail_model
from src.core.asset_tags.constants import AssetTagType
from src.core.asset_tags.tag_types import TAG_TYPES
from src.core.commissioning.discovered_defaults import discovered_device_defaults
from src.core.devices.pack_records import PACK_STORE_RECORDS
from src.core.devices.rules.command_summary_params import COMMAND_SUMMARY_PARAMS
from src.core.devices.rules.feature_set_fields import FEATURE_SET_FIELDS
from src.core.devices.rules.pack_view_builders import PACK_VIEW_BUILDERS
from src.core.devices.rules.power_status_fields import POWER_STATUS_FIELDS
from src.core.devices.rules.power_wording import POWER_WORDING
from src.core.devices.rules.vm_field_classes import VM_FIELD_CLASSES
from src.core.devices.rules.write_policies import WRITE_POLICIES, WritePolicy
from src.core.firmware.rules.image_targets import IMAGE_TARGETS
from src.core.firmware.rules.library_kinds import LIBRARY_KINDS
from src.core.observability.pack_telemetry import PACK_TELEMETRY
from src.core.shared.device_noun import DEVICE_NOUN
from src.core.shared.schemas.schema_descriptions import SCHEMA_DESCRIPTIONS
from src.core.shared.state_chain_key import PACK_VOLATILE_STATE_CHAIN_FIELDS
from src.core.shared.wall_clock_fields import WALL_CLOCK_FIELDS
from src.packs.demo.registration import demo_registration

if TYPE_CHECKING:
    from collections.abc import Callable

pytestmark = pytest.mark.unit

_LOCK_TYPES = (type(threading.Lock()), type(threading.RLock()))


def _held(registry: object) -> str:
    """What a registry object holds, its locks aside, as one comparable string."""
    state = vars(registry) if hasattr(registry, "__dict__") else {}
    slots = getattr(type(registry), "__slots__", ())
    state = {**state, **{name: getattr(registry, name) for name in slots if hasattr(registry, name)}}
    return repr(sorted((key, value) for key, value in state.items() if not isinstance(value, _LOCK_TYPES)))


PROBES: dict[str, Callable[[], Any]] = {
    "write policies": lambda: _held(WRITE_POLICIES),
    "feature set fields": lambda: _held(FEATURE_SET_FIELDS),
    "asset tag types": lambda: _held(TAG_TYPES),
    "view-model field classes": lambda: _held(VM_FIELD_CLASSES),
    "view-model builders": lambda: _held(PACK_VIEW_BUILDERS),
    "device kinds": lambda: repr(sorted(device_classification._device_kinds)),
    "alarm catalogs": lambda: repr(sorted(DEFAULT_ALARM_CATALOG._entries)),
    "alarm threshold source builder": alarm_threshold_builder,
    "alarm detail model": alarm_detail_model,
    "critical alarm types": critical_alarm_types,
    "gateway-derived alarms": gateway_derived_alarms,
    "store records": lambda: _held(PACK_STORE_RECORDS),
    "discovered device defaults": discovered_device_defaults,
    "telemetry": lambda: _held(PACK_TELEMETRY),
    "power wording": lambda: _held(POWER_WORDING),
    "power status fields": lambda: _held(POWER_STATUS_FIELDS),
    "schema descriptions": lambda: repr(sorted(SCHEMA_DESCRIPTIONS.items())),
    "device noun": lambda: DEVICE_NOUN.plural,
    "command summary parameters": lambda: COMMAND_SUMMARY_PARAMS.names,
    "wall-clock fields": WALL_CLOCK_FIELDS.names,
    "volatile state-chain fields": PACK_VOLATILE_STATE_CHAIN_FIELDS.names,
    "image targets": IMAGE_TARGETS.ids,
    "firmware-library kinds": LIBRARY_KINDS.names,
    "open vocabularies": lambda: {name: vocabulary.registered() for name, vocabulary in OPEN_VOCABULARIES.items()},
    "asset tag type values": AssetTagType.registered,
}


def _discovered_default(_store: Any, _node: Any, _mac: str) -> None:
    """A discovered-node default that records nothing."""


def _thresholds(_context: Any) -> Any:
    raise AssertionError("never built here")


def _power_status_fields(_pwr: Any) -> dict[str, Any]:
    """A power status builder that fills nothing."""
    return {}


# What a product adds beyond the reference application: one contribution to
# each registry the demo pack leaves alone, where one is cheap to give.
_EXTRA = PackRegistration(
    id="extra",
    write_policies={"extraSet": WritePolicy(optimistic=frozenset({"mode"}))},
    alarm_thresholds=_thresholds,
    critical_alarm_types=frozenset({"extra_critical"}),
    gateway_derived_alarms=frozenset({("node", 40)}),
    discovered_device_defaults=(_discovered_default,),
    feed_quiet_commands=frozenset({"extra_quiet"}),
    alarm_scope_properties=frozenset({("extraSet", "level")}),
    heater_mode_labels={7: "Extra"},
    power_status_fields=_power_status_fields,
    schema_descriptions={"PowerStatus.vBat": "Extra words"},
    device_noun="extras",
    command_summary_params=("extraParam",),
    wall_clock_fields=frozenset({"extraStamp"}),
    volatile_state_chain_fields=frozenset({"extraTick"}),
    vocabularies={"EventKind": ("extra_event",)},
)

# Registries neither pack fills here: each needs a real artefact (a response
# model, a store record type, a library kind, a core set key)
# that its own tests build. Their probes still prove reset leaves them as the
# core gives them.
_NOT_FILLED_HERE = frozenset(
    {
        "feature set fields",
        "alarm detail model",
        "store records",
        "firmware-library kinds",
    }
)


@pytest.fixture(autouse=True)
def _restore() -> Any:
    yield
    reset_to([])


def _probe_all() -> dict[str, Any]:
    return {name: probe() for name, probe in PROBES.items()}


def test_every_registry_on_the_roster_has_a_probe() -> None:
    names = [registry.name for registry in REGISTRIES]

    assert len(names) == len(set(names)), "a registry is on the roster twice"
    assert set(names) == set(PROBES)


def test_installing_packs_moves_each_registry_they_fill() -> None:
    reset_to([])
    core = _probe_all()

    reset_to([demo_registration(), _EXTRA])
    installed = _probe_all()

    moved = {name for name in PROBES if installed[name] != core[name]}
    assert moved == set(PROBES) - _NOT_FILLED_HERE


def test_reset_returns_every_registry_to_the_cores_entries() -> None:
    reset_to([])
    core = _probe_all()
    reset_to([demo_registration(), _EXTRA])

    reset_to([])

    assert _probe_all() == core
