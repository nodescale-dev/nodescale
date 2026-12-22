# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The environmental sensor's alarm catalog entries (feature sets ``envsns`` and ``blesns``).

The demo product's temperature and humidity board (key 64): fixed-threshold
alarms on bits 0-3 and a board-absent bit 4, no threshold source. Keyed by the
raw firmware bit position: the alarm manager keys active alarms by
(node_id, feature_set, alarm_id), so envsns bit 0 (TEMP_HIGH) and tagctl
bit 0 (SCAN_FAULT) are two distinct alarms on one node.

- **Types.** Temperature crossings, high and low, share the
  ``high_temperature`` type; the message says which side. Humidity crossings
  are their own ``humidity`` type (the pack's vocabulary value), so a
  temperature filter or badge never shows a humidity alarm. Board-absent is
  ``sensor_offline``.
- **Messages** are the data model's enum descriptions, so a re-worded firmware
  alarm never drifts from the label the gateway emits.
- **Severities** are the alarm block of the set's spec (the fragment's
  ``spec`` file), as for a learned set: board-absent is critical, low humidity
  is info, the rest are warnings.
- **Count** is the enum's size, so an added bit lands with no gateway change
  once its type is mapped; ``envsns_alarm_catalog`` refuses an enum bit the
  type map lacks.
"""

from __future__ import annotations

from collections.abc import Mapping

from src.core.alarms.catalog import AlarmCatalogEntry
from src.core.alarms.learned_alarms import APP_ALARM_TYPE, bit_tiers
from src.mesh.compiled_specs import fragment_set_hints
from src.mesh.features_desc import BLESNS_ALARM_ENUM, DEMO_FRAGMENT, ENVSNS_ALARM_ENUM

ENVSNS_ALARM_TYPE_MAP: dict[int, str] = {
    0: "high_temperature",  # ENVSNS_ALM_TEMP_HIGH  — above temp_high threshold
    1: "high_temperature",  # ENVSNS_ALM_TEMP_LOW   — below temp_low threshold
    2: "humidity",  # ENVSNS_ALM_HUM_HIGH   — above hum_high threshold
    3: "humidity",  # ENVSNS_ALM_HUM_LOW    — below hum_low threshold
    4: "sensor_offline",  # ENVSNS_ALM_BRD_ABSENT — sensor board not responding
}


def envsns_alarm_catalog() -> AlarmCatalogEntry:
    """The board's catalog entry, its severities read from its spec's alarm block.

    Raises:
        RuntimeError: an ``ENVSNS_ALARM_ENUM`` bit has no type in the map.
    """
    ids = {ev.value for ev in ENVSNS_ALARM_ENUM.values}
    missing = ids - ENVSNS_ALARM_TYPE_MAP.keys()
    if missing:
        raise RuntimeError(
            f"ENVSNS_ALARM_TYPE_MAP is missing envsns alarm ids {sorted(missing)} present in "
            "ENVSNS_ALARM_ENUM; add them when extending the enum."
        )
    block = fragment_set_hints(DEMO_FRAGMENT)["envsns"].get("alarms")
    return AlarmCatalogEntry(
        feature_set="envsns",
        type_map=ENVSNS_ALARM_TYPE_MAP,
        messages={ev.value: ev.description for ev in ENVSNS_ALARM_ENUM.values},
        default_type="high_temperature",
        count=len(ENVSNS_ALARM_ENUM.values),
        label="Environmental sensor",
        severities=bit_tiers(block) if isinstance(block, Mapping) else {},
    )


#: blesns alarm bit -> type. A listener that does not answer is a failed
#: sensor. More sensors in range than the set reports is no fault: nothing
#: needs service, and it clears once fewer are in range. It is the application's
#: own condition, which the core's vocabulary names ``app_alarm`` (the type a
#: learned set's alarms carry, labelled by their spec's alarm block, as this
#: catalog's messages and severities are).
BLESNS_ALARM_TYPE_MAP: dict[int, str] = {
    0: "sensor_failure",  # BLESNS_ALM_LISTEN_FAULT: the coprocessor's listener does not answer
    1: APP_ALARM_TYPE,  # BLESNS_ALM_OVERFLOW: more sensors in range than reported
}


def blesns_alarm_catalog() -> AlarmCatalogEntry:
    """The BLE sensors' catalog entry, its severities read from its spec's alarm block.

    Raises:
        RuntimeError: a ``BLESNS_ALARM_ENUM`` bit has no type in the map.
    """
    missing = {ev.value for ev in BLESNS_ALARM_ENUM.values} - BLESNS_ALARM_TYPE_MAP.keys()
    if missing:
        raise RuntimeError(
            f"BLESNS_ALARM_TYPE_MAP is missing blesns alarm ids {sorted(missing)} present in "
            "BLESNS_ALARM_ENUM; add them when extending the enum."
        )
    block = fragment_set_hints(DEMO_FRAGMENT)["blesns"].get("alarms")
    return AlarmCatalogEntry(
        feature_set="blesns",
        type_map=BLESNS_ALARM_TYPE_MAP,
        messages={ev.value: ev.description for ev in BLESNS_ALARM_ENUM.values},
        default_type="sensor_failure",
        count=len(BLESNS_ALARM_ENUM.values),
        label="BLE sensors",
        severities=bit_tiers(block) if isinstance(block, Mapping) else {},
    )
