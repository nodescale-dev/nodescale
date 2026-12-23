# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""The environmental sensor's device view-model variant (kind ``env_sensor``).

The demo pack adds it to the ``/api/v1/devices`` union
(``PackRegistration.view_model_variants``) and builds it
(``build_env_sensor_view_model``).
"""

from __future__ import annotations

from typing import Literal

from pydantic import Field

from src.core.devices.rules.node_view_model_base import NodeViewModelBase
from src.core.shared.schemas.camel_model import CamelModel


class EnvSensorCondition(CamelModel):
    """One alarm condition the environmental sensor evaluates (one envsns alarm bit)."""

    id: Literal["temp_high", "temp_low", "hum_high", "hum_low", "board_absent"] = Field(
        ..., description="Stable condition id."
    )
    label: str = Field(..., description="What the condition means, from the data model.")
    active: bool = Field(False, description="Raised now.")
    returned_to_normal: bool = Field(False, description="Cleared, awaiting acknowledgement.")


class ThreadUplinkViewModel(CamelModel):
    """Where a Thread node sits in the mesh, from the node's own ``thrdnet`` report.

    Short addresses are ``0x`` + four lowercase hex digits, extended addresses 16.
    Every reading is ``None`` when the node reported none.
    """

    role: Literal["disabled", "detached", "child", "router", "leader"] | None = Field(
        None, description="The node's Thread device role."
    )
    rloc16: str | None = Field(None, description="The node's RLOC16.")
    ext_addr: str | None = Field(None, description="The node's extended address.")
    parent_rloc16: str | None = Field(None, description="Its uplink: a child's parent, a router's next hop.")
    parent_ext_addr: str | None = Field(None, description="The uplink's extended address.")
    border_router_rloc16: str | None = Field(None, description="The border router it reaches the gateway through.")
    path_cost: int | None = Field(None, description="Route cost to the border router (Thread units).")
    rssi_dbm: int | None = Field(None, description="Average RSSI heard from the uplink.")
    link_margin_db: int | None = Field(None, description="Link margin over the uplink.")


class BleSensorViewModel(CamelModel):
    """One BLE sensor the node hears (one element of its ``blesns`` arrays).

    Every reading is ``None`` when the sensor does not send it.
    """

    address: str = Field(..., description="The sensor's BLE address, six colon-separated hex bytes, first byte first.")
    temperature: float | None = Field(None, description="Temperature (°C).")
    humidity: float | None = Field(None, description="Relative humidity (%).")
    battery_pct: int | None = Field(None, description="Battery level (%).")
    battery_volts: float | None = Field(None, description="Battery voltage (V).")
    rssi_dbm: int | None = Field(None, description="Signal strength the node hears it at (dBm).")
    age_s: int | None = Field(None, description="Seconds since the node last heard it, in ten-second steps.")


class EnvSensorViewModel(CamelModel):
    """The environmental sensor's live state: readings, thresholds, alarm conditions, uplink."""

    air_temp: float | None = Field(None, description="Air temperature (°C); None before a valid sample.")
    humidity: float | None = Field(None, description="Relative humidity (%); None before a valid sample.")
    sensor_ok: bool | None = Field(None, description="The sensor board is responding.")
    temp_high: float | None = Field(None, description="High-temperature alarm threshold (°C).")
    temp_low: float | None = Field(None, description="Low-temperature alarm threshold (°C).")
    hum_high: float | None = Field(None, description="High-humidity alarm threshold (%).")
    hum_low: float | None = Field(None, description="Low-humidity alarm threshold (%).")
    alarm_hyst: float | None = Field(None, description="Return-to-normal band for every threshold.")
    conditions: list[EnvSensorCondition] = Field(default_factory=list)
    uplink: ThreadUplinkViewModel | None = Field(None, description="Present for a node that reports thrdnet.")
    ble_sensors: list[BleSensorViewModel] = Field(
        default_factory=list, description="The BLE sensors the node reports in blesns, in the node's order."
    )


class EnvSensorNodeViewModel(NodeViewModelBase):
    """Environmental sensor (the demo product's temp/humidity node)."""

    kind: Literal["env_sensor"] = "env_sensor"
    env_sensor: EnvSensorViewModel = Field(...)
