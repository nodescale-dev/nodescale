# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The process-wide registries a product's packs fill, installed and reset in one place.

The registries the composed packs fill live outside the app, for the life of
the interpreter. ``REGISTRIES`` is their roster: each entry names one
registry, how the packs' contributions install into it (adding to what the
core registered) and how it returns to the core's own entries.
``create_app`` installs them with :func:`install_pack_registries`, in the
roster's order. A process that composes one product after another (a test
run) calls :func:`reset_to`, which first resets every registry on the roster,
so nothing the last product registered survives into the next.
"""

from __future__ import annotations

from dataclasses import dataclass
from types import MappingProxyType
from typing import TYPE_CHECKING

from src.composition.response_models import composed_response_model
from src.core.alarms.catalog import DEFAULT_ALARM_CATALOG, register_alarm_catalogs, reset_alarm_catalogs
from src.core.alarms.critical_types import register_critical_alarm_types, reset_critical_alarm_types
from src.core.alarms.gateway_derived import register_gateway_derived_alarms, reset_gateway_derived_alarms
from src.core.alarms.learned_alarms import APP_ALARM_TYPE
from src.core.alarms.threshold_source import register_alarm_threshold_builder, reset_alarm_threshold_builder
from src.core.alarms.use_cases.schemas.alarm_detail_model import install_alarm_detail_model, reset_alarm_detail_model
from src.core.alarms.use_cases.schemas.alarm_responses import AlarmDetail
from src.core.asset_tags.constants import AssetTagType
from src.core.asset_tags.tag_types import TAG_TYPES
from src.core.commissioning.discovered_defaults import (
    register_discovered_device_defaults,
    reset_discovered_device_defaults,
)
from src.core.devices.enums import AlarmType
from src.core.devices.pack_records import PACK_STORE_RECORDS
from src.core.devices.records import NodeConfig, PropertySyncSnapshot
from src.core.devices.rules.command_summary_params import COMMAND_SUMMARY_PARAMS
from src.core.devices.rules.device_classification import register_device_kinds, reset_device_kinds
from src.core.devices.rules.feature_set_fields import FEATURE_SET_FIELDS
from src.core.devices.rules.pack_view_builders import PACK_VIEW_BUILDERS
from src.core.devices.rules.power_status_fields import POWER_STATUS_FIELDS
from src.core.devices.rules.power_wording import POWER_WORDING
from src.core.devices.rules.vm_field_classes import VM_FIELD_CLASSES
from src.core.devices.rules.write_policies import WRITE_POLICIES
from src.core.devices.schemas.base import PowerStatus
from src.core.devices.schemas.node import NodeDetail, NodeSummaryFlat
from src.core.firmware.rules.image_targets import IMAGE_TARGETS
from src.core.firmware.rules.library_kinds import LIBRARY_KINDS
from src.core.observability.pack_telemetry import PACK_TELEMETRY
from src.core.observability.use_cases.event_kind import CommandKind, EventKind
from src.core.observability.use_cases.source_taxonomy import SourceSubsystem
from src.core.shared.device_noun import DEVICE_NOUN
from src.core.shared.schemas.schema_descriptions import SCHEMA_DESCRIPTIONS
from src.core.shared.state_chain_key import PACK_VOLATILE_STATE_CHAIN_FIELDS
from src.core.shared.wall_clock_fields import WALL_CLOCK_FIELDS

if TYPE_CHECKING:
    from collections.abc import Callable, Mapping, Sequence

    from src.composition.contract import PackRegistration
    from src.core.shared.vocabularies import OpenVocabulary

__all__ = [
    "OPEN_VOCABULARIES",
    "REGISTRIES",
    "PackRegistry",
    "compose_vocabularies",
    "install_pack_registries",
    "reset_to",
]

OPEN_VOCABULARIES: Mapping[str, type[OpenVocabulary]] = MappingProxyType(
    {vocabulary.__name__: vocabulary for vocabulary in (AlarmType, CommandKind, EventKind, SourceSubsystem)}
)
"""The open vocabularies a pack may add values to (``PackRegistration.vocabularies``), by name."""

# The values the core itself registers beyond the members: the alarm type every
# learned set's alarms carry, which the core names in its learned-alarm rules
# rather than as a member.
_CORE_VALUES: Mapping[str, tuple[str, ...]] = MappingProxyType({AlarmType.__name__: (APP_ALARM_TYPE,)})


def compose_vocabularies(packs: Sequence[PackRegistration]) -> Mapping[str, tuple[str, ...]]:
    """The values the core and *packs* add beyond the members, by vocabulary, each once and in order.

    A value a member already has is left out, so the result is exactly what
    registration adds. A name that is not an open vocabulary stops startup,
    naming the pack: a value registered under a misspelt name would otherwise
    never parse, and its routes would fail only when a device first used it.
    """
    composed: dict[str, dict[str, None]] = {name: {} for name in OPEN_VOCABULARIES}
    sources = [("core", _CORE_VALUES), *((pack.id, pack.vocabularies) for pack in packs)]
    for source, vocabularies in sources:
        for name, values in vocabularies.items():
            vocabulary = OPEN_VOCABULARIES.get(name)
            if vocabulary is None:
                known = ", ".join(sorted(OPEN_VOCABULARIES))
                raise ValueError(f"pack {source!r} adds values to {name!r}, which is not an open vocabulary ({known})")
            members = {member.value for member in vocabulary}
            composed[name].update((value, None) for value in values if value not in members)
    return MappingProxyType({name: tuple(values) for name, values in composed.items() if values})


def _catalog_alarm_types() -> tuple[str, ...]:
    """Every alarm type the registered alarm catalogs give their boards' alarms, each once.

    The alarm engine classifies a board's alarm by its catalog, so each of
    these types must parse in any product that registers the catalog, or an
    alarm from such a board would fail to build. Parsing one is not describing it: a product's description
    lists only the values its packs add to the vocabulary.
    """
    types: dict[str, None] = {}
    for feature_set in DEFAULT_ALARM_CATALOG.feature_sets():
        entry = DEFAULT_ALARM_CATALOG.entry_for(feature_set)
        if entry is not None:
            types.update(
                (alarm_type, None) for alarm_type in (*entry.type_map.values(), entry.default_type) if alarm_type
            )
    return tuple(types)


def _register_vocabularies(packs: Sequence[PackRegistration]) -> None:
    for name, values in compose_vocabularies(packs).items():
        OPEN_VOCABULARIES[name].register(values)
    AlarmType.register(_catalog_alarm_types())


def _reset_vocabularies() -> None:
    for vocabulary in OPEN_VOCABULARIES.values():
        vocabulary.reset()


@dataclass(frozen=True, slots=True)
class PackRegistry:
    """One process-wide registry the packs fill.

    ``install`` adds the packs' contributions; one that conflicts (with
    another pack's, or with the core's) stops startup, naming it. ``reset``
    returns the registry to the core's own entries, as a fresh process has.
    """

    name: str
    install: Callable[[Sequence[PackRegistration]], object]
    reset: Callable[[], object]


REGISTRIES: tuple[PackRegistry, ...] = (
    # The write policies; two for one feature set stop startup.
    PackRegistry(
        "write policies",
        lambda packs: WRITE_POLICIES.install(item for pack in packs for item in pack.write_policies.items()),
        WRITE_POLICIES.reset,
    ),
    # The fields the packs fill from their feature sets, and the response
    # models that carry them.
    PackRegistry(
        "feature set fields",
        lambda packs: FEATURE_SET_FIELDS.install(
            (item for pack in packs for item in pack.feature_set_fields.items()),
            summary_model=composed_response_model(packs, "node_summary", NodeSummaryFlat),
            detail_model=composed_response_model(packs, "node_detail", NodeDetail),
        ),
        FEATURE_SET_FIELDS.reset,
    ),
    # The asset tag types; one declared twice stops startup.
    PackRegistry(
        "asset tag types",
        lambda packs: TAG_TYPES.install(item for pack in packs for item in pack.tag_types.items()),
        TAG_TYPES.reset,
    ),
    # The view-model field classes; a sub-model two packs classify stops startup.
    PackRegistry(
        "view-model field classes",
        lambda packs: VM_FIELD_CLASSES.install(item for pack in packs for item in pack.vm_field_classes.items()),
        VM_FIELD_CLASSES.reset,
    ),
    # The view-model builders.
    PackRegistry(
        "view-model builders",
        lambda packs: PACK_VIEW_BUILDERS.install(item for pack in packs for item in pack.view_model_builders.items()),
        PACK_VIEW_BUILDERS.reset,
    ),
    # The device kinds, which join the classification table before anything
    # classifies a device; one that clashes with a registered kind stops startup.
    PackRegistry(
        "device kinds",
        lambda packs: register_device_kinds(kind for pack in packs for kind in pack.device_kinds),
        reset_device_kinds,
    ),
    # The boards' alarm catalogs, which join before the alarm engine reads them.
    PackRegistry(
        "alarm catalogs",
        lambda packs: register_alarm_catalogs(entry for pack in packs for entry in pack.alarm_catalogs),
        reset_alarm_catalogs,
    ),
    # The one alarm threshold source builder; two stop startup.
    PackRegistry(
        "alarm threshold source builder",
        lambda packs: register_alarm_threshold_builder(
            [pack.alarm_thresholds for pack in packs if pack.alarm_thresholds]
        ),
        reset_alarm_threshold_builder,
    ),
    # The alarm detail model.
    PackRegistry(
        "alarm detail model",
        lambda packs: install_alarm_detail_model(composed_response_model(packs, "alarm_detail", AlarmDetail)),
        reset_alarm_detail_model,
    ),
    # The critical alarm types.
    PackRegistry(
        "critical alarm types",
        lambda packs: register_critical_alarm_types(
            alarm_type for pack in packs for alarm_type in pack.critical_alarm_types
        ),
        reset_critical_alarm_types,
    ),
    # The alarms the packs raise with no bit on the node; an id outside an
    # alarm mask's 64 slots stops startup.
    PackRegistry(
        "gateway-derived alarms",
        lambda packs: register_gateway_derived_alarms(pair for pack in packs for pair in pack.gateway_derived_alarms),
        reset_gateway_derived_alarms,
    ),
    # The record types the packs keep in the Store; one declared twice, or a
    # core type, stops startup.
    PackRegistry(
        "store records",
        lambda packs: PACK_STORE_RECORDS.install(
            (record for pack in packs for record in pack.store_records),
            core_types=(NodeConfig, PropertySyncSnapshot),
        ),
        PACK_STORE_RECORDS.reset,
    ),
    # What the packs record for a discovered node.
    PackRegistry(
        "discovered device defaults",
        lambda packs: register_discovered_device_defaults(
            record for pack in packs for record in pack.discovered_device_defaults
        ),
        reset_discovered_device_defaults,
    ),
    # What the packs add to the cloud telemetry (activity feed kinds, quiet
    # commands, alarm scope properties); a feed kind two packs ship stops startup.
    PackRegistry(
        "telemetry",
        lambda packs: PACK_TELEMETRY.install(
            feed_events=(item for pack in packs for item in pack.feed_events.items()),
            quiet_commands=(kind for pack in packs for kind in pack.feed_quiet_commands),
            scope_properties=(pair for pack in packs for pair in pack.alarm_scope_properties),
        ),
        PACK_TELEMETRY.reset,
    ),
    # The words the packs give the power readings; a mode value two packs
    # label stops startup.
    PackRegistry(
        "power wording",
        lambda packs: POWER_WORDING.install(
            heater_mode_labels=(item for pack in packs for item in pack.heater_mode_labels.items()),
        ),
        POWER_WORDING.reset,
    ),
    # The power status model the product serves and the builder that fills it
    # from its hardware's readings; two packs giving a builder, or a detail
    # model that does not nest the power status model, stop startup.
    PackRegistry(
        "power status fields",
        lambda packs: POWER_STATUS_FIELDS.install(
            {pack.id: pack.power_status_fields for pack in packs if pack.power_status_fields is not None},
            model=composed_response_model(packs, "power_status", PowerStatus),
            detail_model=composed_response_model(packs, "node_detail", NodeDetail),
        ),
        POWER_STATUS_FIELDS.reset,
    ),
    # The descriptions the packs give the core's schemas in the served API
    # document; a key two packs word stops startup.
    PackRegistry(
        "schema descriptions",
        lambda packs: SCHEMA_DESCRIPTIONS.install(item for pack in packs for item in pack.schema_descriptions.items()),
        SCHEMA_DESCRIPTIONS.reset,
    ),
    # The product's word for its devices; two packs naming one stop startup.
    PackRegistry(
        "device noun",
        lambda packs: DEVICE_NOUN.install(
            {pack.id: pack.device_noun for pack in packs if pack.device_noun is not None}
        ),
        DEVICE_NOUN.reset,
    ),
    # The command parameters a command's events name; one two packs declare
    # stops startup.
    PackRegistry(
        "command summary parameters",
        lambda packs: COMMAND_SUMMARY_PARAMS.install(name for pack in packs for name in pack.command_summary_params),
        COMMAND_SUMMARY_PARAMS.reset,
    ),
    # The response fields the packs fill from the wall clock.
    PackRegistry(
        "wall-clock fields",
        lambda packs: WALL_CLOCK_FIELDS.install(name for pack in packs for name in pack.wall_clock_fields),
        WALL_CLOCK_FIELDS.reset,
    ),
    # The per-poll values the packs' state chains carry.
    PackRegistry(
        "volatile state-chain fields",
        lambda packs: PACK_VOLATILE_STATE_CHAIN_FIELDS.install(
            name for pack in packs for name in pack.volatile_state_chain_fields
        ),
        PACK_VOLATILE_STATE_CHAIN_FIELDS.reset,
    ),
    # The chips a pack's nodes take images for; before the library kinds, since
    # a registered kind may not take a target's id.
    PackRegistry(
        "image targets",
        lambda packs: IMAGE_TARGETS.install(target for pack in packs for target in pack.image_targets),
        IMAGE_TARGETS.reset,
    ),
    # The firmware-library kinds; one two packs register, or one of the
    # core's, stops startup.
    PackRegistry(
        "firmware-library kinds",
        lambda packs: LIBRARY_KINDS.install(kind for pack in packs for kind in pack.library_kinds),
        LIBRARY_KINDS.reset,
    ),
    # The values the packs add to the open vocabularies, with the alarm type
    # every learned set's alarms carry, and every alarm type a registered
    # catalog gives a board's alarms (so each parses, described or not).
    # After the alarm catalogs, which it reads.
    PackRegistry("open vocabularies", _register_vocabularies, _reset_vocabularies),
    # The asset tag types, as AssetTagType values (it has no members). After
    # the asset tag types, which it reads.
    PackRegistry(
        "asset tag type values",
        lambda _packs: AssetTagType.register(tuple(TAG_TYPES.all())),
        AssetTagType.reset,
    ),
)
"""Every registry the packs fill, in the order they install."""


def install_pack_registries(packs: Sequence[PackRegistration]) -> Mapping[str, tuple[str, ...]]:
    """Install what the packs contribute to each registry on the roster; return the values they add to each vocabulary.

    The returned mapping is what the API description lists beyond each
    vocabulary's members: the values the packs (and the core) add to the
    open vocabularies, and the asset tag types. A pack that adds to a name
    that is no open vocabulary stops startup before anything installs.
    """
    vocabularies = compose_vocabularies(packs)
    for registry in REGISTRIES:
        registry.install(packs)
    tag_types = tuple(TAG_TYPES.all())
    if not tag_types:
        return vocabularies
    return MappingProxyType({**vocabularies, AssetTagType.__name__: tag_types})


def reset_to(packs: Sequence[PackRegistration]) -> Mapping[str, tuple[str, ...]]:
    """Return every registry on the roster to the core's entries, then install these packs'."""
    for registry in REGISTRIES:
        registry.reset()
    return install_pack_registries(packs)
