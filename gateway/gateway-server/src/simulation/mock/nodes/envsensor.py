# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""EnvSensorNode — the demo product's environmental-sensing mock node.

Simulates the demo node role ``envsensor`` (features_desc.py): a single
off-the-shelf mikroBUS temp/humidity click board (SHT3x-class) reporting the
``envsns`` feature set, plus the always-on ``node``/``pwr`` base sets, the
``tagctl`` BLE asset-tag capability the role bundles alongside it, and the
``blesns`` report of the BTHome sensors it hears (``ble_sensors.py``).

It is a *core-clean* node by construction — it imports only ``base_node`` +
the symlinked ``features_desc``/``feature_encoder`` codec path, so the core
registers and builds it without any pack. ``envsns`` is a demo-range feature
set (key 64), and the node rides the core mock-template baseline, so every
product's mock fleet can have it.

Behaviour it models:

* a small mean-reverting drift on ``air_temp`` / ``humidity`` so the readings
  look live while staying near their configured base (a demo node parked above
  a threshold stays alarming; a nominal node stays healthy);
* fixed-threshold alarms with per-bit **hysteresis** driving the ``envsns``
  alarm quartet (``alarm`` / ``alarms_active`` / ``alarms_rtn`` / ``alarms_ack``)
  across bits 0-4 of ``envsns_alarm_id_t``. There is no dynamic alarm profile
  or rate-of-change rule;
* writes to the seven settings (``sample_interval``, ``heater_en`` and the
  five alarm thresholds and hysteresis), applied the way the envsensor
  application applies them: a value inside the range or enum the set's spec
  file gives takes effect at once (a new threshold trips on the next poll), and
  one outside it is refused, so the node keeps reporting the old value and the
  gateway sees the write not land.
"""

from __future__ import annotations

import logging
from typing import TYPE_CHECKING, Any

from src.mesh import features_desc
from src.mesh.compiled_specs import compiled_set_hints
from src.mesh.feature_data import create_feature_data
from src.mesh.features_desc import NODE_SET
from src.simulation.mock.core.base_node import MockNode
from src.simulation.mock.nodes.ble_sensors import BleSensorListener
from src.simulation.sim_random import sim_rng

if TYPE_CHECKING:
    from src.mesh.coap_rpc import CoAPRPC
    from src.mesh.udp6_rpc import UDP6RPC

log = logging.getLogger(__name__)

# envsns_alarm_id_t bit positions (features_desc.py ENVSNS_ALARM_ENUM). Fixed,
# low and contiguous — safe against tagctl's low bits because the gateway keys
# alarms by (node_id, feature_set, alarm_id), feature_set included
# (alarm_manager.py:206-211).
ENVSNS_ALM_TEMP_HIGH = 0
ENVSNS_ALM_TEMP_LOW = 1
ENVSNS_ALM_HUM_HIGH = 2
ENVSNS_ALM_HUM_LOW = 3
ENVSNS_ALM_BRD_ABSENT = 4

# alarm_state_t summary enum values (features_desc.py ALARM_STATE_ENUM).
_ALARM_STATE_NO_ALARM = 0
_ALARM_STATE_ALARM = 1
_ALARM_STATE_RETURNED_TO_NORMAL = 3

#: The envsns settings the node applies on a write, with the type each is held as.
WRITABLE_SETTINGS: dict[str, type] = {
    "sample_interval": int,
    "heater_en": bool,
    "temp_high": float,
    "temp_low": float,
    "hum_high": float,
    "hum_low": float,
    "alarm_hyst": float,
}


def setting_accepts(name: str, value: Any) -> bool:
    """Whether the envsensor application would take ``value`` for setting ``name``.

    The bounds are the set's spec file's: ``min`` and ``max`` for a number, the
    ``enum`` values for a switch. A setting the spec gives neither takes any
    value of its type.
    """
    cast = WRITABLE_SETTINGS[name]
    if not isinstance(value, int | float) or (isinstance(value, bool) and cast is not bool):
        return False
    if cast is int and value != int(value):
        return False
    # Read the data model only now: reading it at import would close it to the packs' fragments.
    key = next(p.key for p in features_desc.get_registry().features["envsns"].properties if p.name == name)
    hints = compiled_set_hints().get("envsns", {}).get("props", {}).get(str(key), {})
    if "enum" in hints:
        return int(value) == value and str(int(value)) in hints["enum"]
    if "min" in hints and value < hints["min"]:
        return False
    return not ("max" in hints and value > hints["max"])


class EnvSensorNode(MockNode):
    """Demo environmental-sensing node: temp/humidity + fixed-threshold alarms.

    Emits ``node`` + ``pwr`` (base) + ``envsns`` + ``tagctl`` + ``blesns`` (the
    ``envsensor`` role). ``envsns`` readings drift gently around a configurable base; the four
    threshold alarms latch with hysteresis and the board-absent alarm follows
    ``sensor_ok``.
    """

    def __init__(
        self,
        device_id: str,
        coap_rpc: CoAPRPC | None = None,
        udp_rpc: UDP6RPC | None = None,
        air_temp: float = 22.0,
        humidity: float = 45.0,
        temp_high: float = 60.0,
        temp_low: float = -20.0,
        hum_high: float = 85.0,
        hum_low: float = 15.0,
        alarm_hyst: float = 2.0,
        sample_interval: int = 10,
        *,
        sensor_ok: bool = True,
        heater_en: bool = False,
        drift: bool = True,
        tag_scanning: bool = True,
        ble_sensors: bool = True,
        offline: bool = False,
        initial_coproc_version: float = 0.0,
    ):
        """Initialize an EnvSensorNode.

        Args:
            device_id: Unique identifier for this node.
            coap_rpc: CoAP RPC instance (optional).
            udp_rpc: UDP RPC instance (optional).
            air_temp: Initial air-temperature reading / drift base (C).
            humidity: Initial relative-humidity reading / drift base (%RH).
            temp_high / temp_low: High/low temperature alarm thresholds (C).
            hum_high / hum_low: High/low humidity alarm thresholds (%RH).
            alarm_hyst: Return-to-normal hysteresis band applied to all four
                thresholds (deg C / %RH). Schema default 2.0.
            sample_interval: Reported sensor sample interval (seconds).
            sensor_ok: Board-present heartbeat. False raises ENVSNS_ALM_BRD_ABSENT.
            heater_en: Reported SHT3x on-chip heater enable (NV config echo).
            drift: Apply a small mean-reverting drift each poll (default True);
                pass False for deterministic readings (used by unit tests that
                drive threshold crossings by setting the reading directly).
            tag_scanning: Enable the BLE asset-tag capability the envsensor role
                bundles (default True → the node also reports tagctl).
            ble_sensors: Hear three simulated BTHome sensors and report them
                in blesns, as the envsensor application does (default True).
            offline: Start offline (registers but ignores polls).
            initial_coproc_version: Coprocessor baseline version to report (0.0 = "never
                reported" sentinel; see MockNode).
        """
        super().__init__(
            device_id,
            coap_rpc,
            udp_rpc,
            tag_scanning=tag_scanning,
            offline=offline,
            initial_coproc_version=initial_coproc_version,
        )

        # Thresholds + config (RW_NV props on envsns; echoed back on every poll).
        self.temp_high = temp_high
        self.temp_low = temp_low
        self.hum_high = hum_high
        self.hum_low = hum_low
        self.alarm_hyst = alarm_hyst
        self.sample_interval = sample_interval
        self.sensor_ok = sensor_ok
        self.heater_en = heater_en

        # Current readings + their drift base (mean-reversion anchor).
        self._air_temp = air_temp
        self._air_temp_base = air_temp
        self._humidity = humidity
        self._humidity_base = humidity
        self._drift = drift
        self._drift_temp = 0.5  # deg C amplitude
        self._drift_hum = 1.0  # %RH amplitude

        # Per-bit latched alarm state for hysteresis (bit -> currently tripped).
        self._alarm_latched: dict[int, bool] = {}

        # The BLE sensors it hears (blesns).
        self.ble_sensors: BleSensorListener | None = BleSensorListener(device_id) if ble_sensors else None

    @property
    def node_type(self) -> str:
        """Return the node type identifier."""
        return "envsensor"

    def set_reading(self, *, air_temp: float | None = None, humidity: float | None = None) -> None:
        """Set the current reading (and its drift base) for temp and/or humidity.

        Updates the base too, so with ``drift`` enabled the value mean-reverts to
        the new setpoint instead of the construction-time one. Kwarg-only to match
        the FBT-compliant setter convention used elsewhere in the mock fleet.
        """
        if air_temp is not None:
            self._air_temp = self._air_temp_base = air_temp
        if humidity is not None:
            self._humidity = self._humidity_base = humidity

    def _apply_drift(self) -> None:
        """Nudge readings around their base so the demo fleet looks live."""
        self._air_temp = self._air_temp_base + sim_rng.uniform(-self._drift_temp, self._drift_temp)
        drifted_hum = self._humidity_base + sim_rng.uniform(-self._drift_hum, self._drift_hum)
        self._humidity = min(100.0, max(0.0, drifted_hum))

    def _eval_threshold(self, bit: int, value: float, threshold: float, *, high: bool) -> None:
        """Latch one fixed-threshold alarm bit with hysteresis.

        Trips when ``value`` crosses ``threshold`` (above for a high alarm, below
        for a low alarm); clears only once ``value`` recovers past
        ``threshold ∓ alarm_hyst`` — the hysteresis band that stops chatter at the
        boundary.
        """
        latched = self._alarm_latched.get(bit, False)
        if high:
            if latched:
                if value < threshold - self.alarm_hyst:
                    latched = False
            elif value > threshold:
                latched = True
        else:  # low-side alarm
            if latched:
                if value > threshold + self.alarm_hyst:
                    latched = False
            elif value < threshold:
                latched = True
        self._alarm_latched[bit] = latched

    def _evaluate_alarms(self) -> tuple[int, int, int]:
        """Evaluate the envsns alarm quartet from the current readings.

        Returns ``(alarms_active, alarms_rtn, alarm_state)``. RTN bits latch when
        an active bit clears and persist until acknowledged (envsns.alarms_ack);
        the summary enum follows firmware precedence (active > rtn > none).
        """
        self._eval_threshold(ENVSNS_ALM_TEMP_HIGH, self._air_temp, self.temp_high, high=True)
        self._eval_threshold(ENVSNS_ALM_TEMP_LOW, self._air_temp, self.temp_low, high=False)
        self._eval_threshold(ENVSNS_ALM_HUM_HIGH, self._humidity, self.hum_high, high=True)
        self._eval_threshold(ENVSNS_ALM_HUM_LOW, self._humidity, self.hum_low, high=False)
        # Board-absent (bit 4): no hysteresis — tracks sensor_ok directly.
        self._alarm_latched[ENVSNS_ALM_BRD_ABSENT] = not self.sensor_ok

        alarms_active = 0
        for bit, tripped in self._alarm_latched.items():
            if tripped:
                alarms_active |= 1 << bit

        # RTN latching (cleared only via alarms_ack): a bit that just went
        # active->inactive returns to normal; a bit that re-activates leaves RTN.
        newly_cleared = self.previous_active_bitmask & ~alarms_active
        self.alarms_rtn_persistent |= newly_cleared
        self.alarms_rtn_persistent &= ~alarms_active
        self.previous_active_bitmask = alarms_active

        if alarms_active:
            alarm_state = _ALARM_STATE_ALARM
        elif self.alarms_rtn_persistent:
            alarm_state = _ALARM_STATE_RETURNED_TO_NORMAL
        else:
            alarm_state = _ALARM_STATE_NO_ALARM

        return alarms_active, self.alarms_rtn_persistent, alarm_state

    def _generate_envsns_data(self) -> dict[str, Any]:
        """Generate the envsns feature set (readings + config echo + alarms)."""
        data = create_feature_data("envsns")

        if self._drift:
            self._apply_drift()

        alarms_active, alarms_rtn, alarm_state = self._evaluate_alarms()

        data["air_temp"] = round(self._air_temp, 1)
        data["humidity"] = round(self._humidity, 1)
        data["sensor_ok"] = self.sensor_ok
        data["sample_interval"] = self.sample_interval
        data["heater_en"] = self.heater_en
        data["temp_high"] = self.temp_high
        data["temp_low"] = self.temp_low
        data["hum_high"] = self.hum_high
        data["hum_low"] = self.hum_low
        data["alarm_hyst"] = self.alarm_hyst
        data["alarm"] = alarm_state
        data["alarms_active"] = alarms_active
        data["alarms_rtn"] = alarms_rtn
        # alarms_ack is a write register — a read always reports it clear.
        data["alarms_ack"] = 0

        return data

    def _generate_feature_data(self) -> dict[str, Any]:
        """Generate the full envsensor feature set for a poll response."""
        data: dict[str, Any] = {
            NODE_SET: self._generate_node_data(),
            "envsns": self._generate_envsns_data(),
            "pwr": self._generate_power_data(),
        }
        if self._tag_scanner is not None:
            data["tagctl"] = self._tag_scanner.to_tagctl_dict()
        if self.ble_sensors is not None:
            data["blesns"] = self.ble_sensors.to_blesns_dict()
        return data

    async def _process_desired_properties(self, desired: dict[str, Any]) -> None:
        """Handle the envsns writes on top of the generic desired-property flow.

        The base handles the node / pwr / tagctl branches, and the BLE sensor
        listener its blesns settings and acknowledgement. envsns's settings
        take a value inside their spec range (``setting_accepts``) and keep
        their old one otherwise; its ack register clears acknowledged RTN bits.
        """
        await super()._process_desired_properties(desired)

        blesns_props = desired.get("blesns")
        if isinstance(blesns_props, dict) and self.ble_sensors is not None:
            self.ble_sensors.process_desired(blesns_props)

        envsns_props = desired.get("envsns")
        if not isinstance(envsns_props, dict):
            return
        for name, cast in WRITABLE_SETTINGS.items():
            if name not in envsns_props:
                continue
            value = envsns_props[name]
            if setting_accepts(name, value):
                setattr(self, name, cast(value))
                log.info("[%s] envsns.%s set to %r", self.device_id, name, getattr(self, name))
            else:
                log.info("[%s] envsns.%s refused %r: outside its range", self.device_id, name, value)
        if "alarms_ack" in envsns_props:
            ack_mask = int(envsns_props["alarms_ack"])
            self.alarms_rtn_persistent &= ~ack_mask
            log.info(
                "[%s] envsns alarms acknowledged: 0x%016X, RTN now: 0x%016X",
                self.device_id,
                ack_mask,
                self.alarms_rtn_persistent,
            )

    def get_state(self) -> Any:
        """Get current node state with env readings + alarm lamp for the control plane."""
        state = super().get_state()
        state.temperatures = {"air_temp": round(self._air_temp, 1)}
        state.extra = {"humidity": round(self._humidity, 1)}
        if self.previous_active_bitmask:
            state.lamp_status = "RED"
        elif self.alarms_rtn_persistent:
            state.lamp_status = "YELLOW"
        else:
            state.lamp_status = "GREEN"
        return state
