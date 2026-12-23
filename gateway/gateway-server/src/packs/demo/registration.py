# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The reference application's pack (id ``demo``): what it adds to the core.

The environmental sensor's device kind and alarm vocabulary, its trends
(``services.py``) and their endpoint (``routes.py``), its view-model variant,
its builder and how each of its fields changes, its humidity alarm type, its
board's firmware image targets and multicast receiver, and its application bundle in the in-memory
firmware library. ``src.composition.demo``
composes it into the reference application; its manifest
(``packs/demo/pack.yaml``) names ``demo_registration``.
"""

from __future__ import annotations

from src.composition.contract import PackRegistration
from src.core.asset_tags.tag_types import TagTypeAction
from src.core.commissioning.use_cases.queries.setup_status import SETUP_STATUS_RUNG
from src.core.devices.rules.vm_field_classes import ChangeClass
from src.core.mfota.rules.eligibility import SIGNED_BUNDLES, TRANSIT_ROLE
from src.packs.demo.alarms import blesns_alarm_catalog, envsns_alarm_catalog
from src.packs.demo.build_env_sensor_view_model import build_env_sensor_variant
from src.packs.demo.device_kinds import ENV_SENSOR
from src.packs.demo.image_targets import WP2_IMAGE_TARGETS, WP2_MOCK_FIRMWARE
from src.packs.demo.services import build_demo_services
from src.packs.demo.view_model_types import EnvSensorNodeViewModel

# The first main-processor release whose receiver takes each processor's image on
# the sensor's board: the core's receiver takes both images from 0.3
# (firmware/docs/MulticastUpdate.md), and application
# bundles from 1.2. Every core from 1.3 reads a signed bundle; 1.2 was built both
# before and after the core learned to, so a 1.2 node is not sent one. Every core
# from 1.7 expands a bundle in transit.
WP2_FIRST_RECEIVER = {"main": "0.3", "coproc": "0.3", "app": "1.2", SIGNED_BUNDLES: "1.3", TRANSIT_ROLE: "1.7"}

_S = ChangeClass.STABLE
_V = ChangeClass.VOLATILE_AT_SOURCE

# The sensor block of its view model (``envSensor``): the readings, the uplink's
# signal figures and the BLE sensors' readings move on most polls, the rest only
# when the sensor, its route or the BLE sensors in range change.
ENV_SENSOR_FIELD_CLASSES = {
    "airTemp": _V,
    "humidity": _V,
    "sensorOk": _S,
    "tempHigh": _S,
    "tempLow": _S,
    "humHigh": _S,
    "humLow": _S,
    "alarmHyst": _S,
    "conditions[].id": _S,
    "conditions[].label": _S,
    "conditions[].active": _S,
    "conditions[].returnedToNormal": _S,
    "uplink.role": _S,
    "uplink.rloc16": _S,
    "uplink.extAddr": _S,
    "uplink.parentRloc16": _S,
    "uplink.parentExtAddr": _S,
    "uplink.borderRouterRloc16": _S,
    "uplink.pathCost": _S,
    "uplink.rssiDbm": _V,
    "uplink.linkMarginDb": _V,
    "bleSensors[].address": _S,
    "bleSensors[].temperature": _V,
    "bleSensors[].humidity": _V,
    "bleSensors[].batteryPct": _V,
    "bleSensors[].batteryVolts": _V,
    "bleSensors[].rssiDbm": _V,
    "bleSensors[].ageS": _V,
}


def demo_registration() -> PackRegistration:
    """The demo pack: the environmental sensor's device kind, its trends and its alarm type."""
    from fastapi import APIRouter

    from src.packs.demo.routes import router as env_sensor_router

    devices = APIRouter(prefix="/api/v1/devices", tags=["Devices"])
    devices.include_router(env_sensor_router)
    return PackRegistration(
        id="demo",
        routers=(devices,),
        view_model_variants=(EnvSensorNodeViewModel,),
        view_model_builders={"env_sensor": build_env_sensor_variant},
        vm_field_classes={"envSensor": ENV_SENSOR_FIELD_CLASSES},
        # The sensor's humidity crossings are their own alarm type.
        vocabularies={"AlarmType": ("humidity",)},
        # The environmental sensor, classified after every kind of lower priority.
        device_kinds=(ENV_SENSOR,),
        # Its trend series: filled from each poll, read by the trend route,
        # dropped with a deleted device.
        lifespan_services=(build_demo_services,),
        # The sensor's alarm vocabulary (its five alarm slots) and its BLE
        # sensor listener's (two), tiered by their spec.
        alarm_catalogs=(envsns_alarm_catalog(), blesns_alarm_catalog()),
        # The board's images and the sensor's application bundle, in the
        # in-memory firmware library.
        mock_firmware=(*WP2_MOCK_FIRMWARE, ("app", "envsensor@0.3.0", 24000)),
        # The sensor's board runs the node core, which carries the receiver.
        multicast_fota_roles={"env_sensor": WP2_FIRST_RECEIVER},
        # The board's two chips whose firmware the gateway updates.
        image_targets=WP2_IMAGE_TARGETS,
        # A node still being set up reads Setup until its checklist is complete.
        status_options=frozenset({SETUP_STATUS_RUNG}),
        # One tag type, so an operator can commission and label a tag. The core
        # lights the identify lamp of the device nearest any tag it sees.
        tag_types={
            "inspection": TagTypeAction(
                display_name="Inspection",
                description="Identify lamp lit on the nearest device",
                lights_lamp=True,
            )
        },
    )
