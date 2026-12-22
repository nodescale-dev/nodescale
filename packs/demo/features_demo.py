# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Demo data-model fragment: the demo product's feature sets.

envsns (a mikroBUS temp/humidity board), blesns (BLE sensors heard nearby) and
the envsensor/envnode role presets.
Assembled into the data model by features_desc.py, which is the entry point:
import from there, not here.
"""

# Import generic feature encoding infrastructure: the same module objects
# features_desc.py uses. It imports this fragment under its own package (the
# gateway: src.mesh.*; scripts and the firmware build: top-level modules beside
# this file), so whether we are in a package says which encoder is the right one:
# the package's own, whatever its name.
if __package__:
    from .feature_encoder import *  # noqa: F403 -- the authoring API, feature_encoder.__all__
else:
    from feature_encoder import *  # noqa: F403


# =============================================================================
#                         FEATURE SET INTEGER KEYS
# =============================================================================
# Transmitted over the air: permanent once deployed. Allocations and ranges
# (core 1-31, other packs 32-63, demo 64-95; a few sets hold keys below these ranges) are
# recorded in the demo pack's lock, packs/demo/feature_allocation.lock.yaml;
# each set's enable-mask position stays in shared/feature_allocation.lock.yaml.

# 64 is the first demo-range key; 66-95 are free for more demo sets.
FEATURE_KEY_ENVSNS = 64  # Environmental sensing (temp/humidity) — DEMO product
FEATURE_KEY_BLESNS = 65  # BLE sensors heard nearby (BTHome v2) — DEMO product


# =============================================================================
#                         ENVSNS FEATURE SET  (DEMO product, key 64)
# =============================================================================
# Environmental sensing demo: a single off-the-shelf mikroBUS temp/humidity
# click board (SHT3x-class, I2C). Self-contained — config + readings + fixed-
# threshold alarms in one set. Deliberately simple: no multi-
# channel array, no dynamically configured / rate-of-change alarms (those belong to a
# fuller sensing pack).
#
# NV PERSISTENCE: the node core's images (every image that registers sets at
# run time) are generated with `--nv-layout extended` (NV_LAYOUTS in
# feature_encoder.py): a property persists at
# NV_KEY(f, p) = (feature_key << 8) | prop_key for feature keys up to 0xEF,
# and the core's own records start at 0xF000. envsns's seven RW_NV properties
# (keys 4-10: sample_interval, heater_en and the five alarm thresholds)
# persist at 0x4004-0x400A, restored when the envsensor application registers
# the set (firmware/python/docs/EnvSensor.md section 4).

# Environmental-sensor alarm IDs (bit positions in the alarm bitmask).
# All fixed alarms, allocated low and contiguous (0-4) — envsns has no dynamic
# configured alarms owning the low bits (unlike a pack with dynamic alarms, which may reserve a high bit for its
# one fixed hardware alarm). Low bits are SAFE here because the gateway keys
# alarms by (node_id, feature_set, alarm_id) — INCLUDING the feature set
# (the gateway's alarm manager). That feature_set discriminator is what keeps envsns
# TEMP_HIGH(0)/TEMP_LOW(1) from colliding with tagctl SCAN_FAULT(0)/OVERFLOW(1) on
# the shared envsensor node; avoiding particular bits could not.
ENVSNS_ALARM_ENUM = EnumDef(
    name="envsns_alarm_id_t",
    description="Environmental sensor alarm IDs (bit positions in alarm bitmask)",
    values=[
        EnumValue("ENVSNS_ALM_TEMP_HIGH",  0, "Temperature above temp_high threshold"),
        EnumValue("ENVSNS_ALM_TEMP_LOW",   1, "Temperature below temp_low threshold"),
        EnumValue("ENVSNS_ALM_HUM_HIGH",   2, "Humidity above hum_high threshold"),
        EnumValue("ENVSNS_ALM_HUM_LOW",    3, "Humidity below hum_low threshold"),
        EnumValue("ENVSNS_ALM_BRD_ABSENT", 4, "Sensor board not responding"),
    ],
)

ENVSNS_FEATURE = FeatureSet(
    name="envsns",
    key=FEATURE_KEY_ENVSNS,
    description="Environmental sensing: mikroBUS temp/humidity click board with alarms",
    # conflicts=[] is deliberate and load-bearing. The mikroBUS-socket mutual
    # exclusion with other packs' roles is enforced by
    # PRODUCT COMPOSITION, not here: the demo build contains envsns and none of
    # those; another pack's build contains those and not envsns — they never share a
    # registry. A cross-pack conflict name would break a build of the core and
    # demo fragments alone, because validate() errors when a conflict references a feature set
    # absent from the composed FEATURE_SETS (feature_encoder.py:583-586).
    conflicts=[],
    enums=[
        ENVSNS_ALARM_ENUM,
    ],
    properties=[
        # --- Readings (a temperature and humidity pair) ---
        PropDescriptor("air_temp", 1, PropType.FLOAT, PropAccess.READ,
                      description="Air temperature (C)",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      init_value=float('nan')),
        PropDescriptor("humidity", 2, PropType.FLOAT, PropAccess.READ,
                      description="Relative humidity (%)",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      init_value=float('nan')),

        # --- Sensor health (a sensor-responding flag) ---
        PropDescriptor("sensor_ok", 3, PropType.BOOL, PropAccess.READ,
                      description="Temp/humidity sensor responding",
                      init_value=False),

        # --- Sample config (NV) ---
        PropDescriptor("sample_interval", 4, PropType.UINT16, PropAccess.RW_NV,
                      description="Sensor sample interval (seconds)",
                      init_value=10),
        # The SHT40's on-chip heater for condensation clearing — config, not
        # process actuation. The envsensor
        # application pulses it after each sample while this is set.
        PropDescriptor("heater_en", 5, PropType.BOOL, PropAccess.RW_NV,
                      description="Enable sensor on-chip heater (condensation clearing)",
                      init_value=False),

        # --- Alarm thresholds (NV). The defaults are placeholders suited to a
        # warehouse demo. ---
        PropDescriptor("temp_high", 6, PropType.FLOAT, PropAccess.RW_NV,
                      description="High-temperature alarm threshold (C)",
                      init_value=60.0),
        PropDescriptor("temp_low", 7, PropType.FLOAT, PropAccess.RW_NV,
                      description="Low-temperature alarm threshold (C)",
                      init_value=-20.0),
        PropDescriptor("hum_high", 8, PropType.FLOAT, PropAccess.RW_NV,
                      description="High-humidity alarm threshold (%)",
                      init_value=85.0),
        PropDescriptor("hum_low", 9, PropType.FLOAT, PropAccess.RW_NV,
                      description="Low-humidity alarm threshold (%)",
                      init_value=15.0),
        # Single return-to-normal hysteresis band applied to all four thresholds.
        # Shaped like pwr.htrHystC. The band is on the device; the other sets
        # return to normal through gateway-side alarm rules.
        PropDescriptor("alarm_hyst", 10, PropType.FLOAT, PropAccess.RW_NV,
                      description="Return-to-normal hysteresis band applied to all "
                                  "thresholds (deg C / %RH)",
                      init_value=2.0),

        # --- Alarm status (standard quartet; keys kept <=23 for 1-byte heads) ---
        PropDescriptor("alarm", 20, PropType.UINT8, PropAccess.READ,
                      description="Overall alarm state",
                      c_field_name="alarm_state",
                      c_type_override="alarm_state_t",
                      init_value="ALARM_STATE_NO_ALARM"),
        PropDescriptor("alarms_active", 21, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of alarm IDs currently active",
                      init_value=0),
        PropDescriptor("alarms_rtn", 22, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of alarm IDs returned to normal",
                      init_value=0),
        PropDescriptor("alarms_ack", 23, PropType.UINT64, PropAccess.RW,
                      description="Write to acknowledge RTN alarms",
                      init_value=0),
    ],
)
# The click board is the MIKROE-4496 (Temp&Hum 15), a Sensirion SHT40: temp + RH
# only. Should the demo move to a BME280-class board, it adds barometric
# pressure — append ONE property at key 11 (do NOT renumber the alarm block):
#     PropDescriptor("pressure", 11, PropType.FLOAT, PropAccess.READ,
#                   description="Barometric pressure (hPa)",
#                   change_detect=ChangeDetect.DEADBAND_1_0,
#                   init_value=float('nan')),
# (+ press_high/press_low thresholds and two more alarm bits only if the demo
# wants pressure alarms.)


# =============================================================================
#                         BLESNS FEATURE SET  (DEMO product, key 65)
# =============================================================================
# BLE sensors near the node that broadcast their readings in the open BTHome
# v2 format (service data UUID 0xFCD2, unencrypted): a coin-cell temperature
# tag, a temperature and humidity sensor. The envsensor application listens
# for them (firmware/python/lib/blesens.py) and reports the strongest
# BLESNS_MAX_SENSORS in range, one array element per sensor, every array as
# long as sens_count. The node orders the reported sensors by address, so an
# element keeps its sensor while the same ones stay in range.
#
# A reading the sensor does not send is NaN (temperature, humidity, voltage)
# or BLESNS_BATT_NONE (battery). sens_age is the seconds since the sensor was
# last heard, in BLESNS_AGE_STEP_S steps, so it moves once every few seconds
# rather than on every poll. A uint8 holds it because sens_timeout, which no
# reported sensor's age passes, is at most 250 s: a stale reading's age is
# the real one rounded down to a step, never a cap.
#
# Its three settings persist at (65 << 8) | key (0x4101-0x4103), as envsns's
# do (the extended NV layout above).

BLESNS_ALARM_ENUM = EnumDef(
    name="blesns_alarm_id_t",
    description="BLE sensor alarm IDs (bit positions in alarm bitmask)",
    values=[
        EnumValue("BLESNS_ALM_LISTEN_FAULT", 0, "BLE listener failure on the coprocessor"),
        EnumValue("BLESNS_ALM_OVERFLOW", 1, "More sensors in range than BLESNS_MAX_SENSORS"),
    ],
)

BLESNS_FEATURE = FeatureSet(
    name="blesns",
    key=FEATURE_KEY_BLESNS,
    description="BLE sensors: BTHome v2 temperature, humidity and battery readings heard nearby",
    conflicts=[],
    constants=[
        # Six, not tagctl's eight: the envsensor role carries envsns, tagctl
        # and this set in one fget reply, and six keeps that reply's worst
        # case under 90 % of its 1024-byte budget (eight would take 93 %).
        Constant("BLESNS_MAX_SENSORS", 6, "Maximum number of BLE sensors reported"),
        Constant("BLESNS_BATT_NONE", 255, "sens_batt of a sensor that sends no battery level"),
        Constant("BLESNS_AGE_STEP_S", 10, "sens_age's step (seconds)"),
    ],
    enums=[
        BLESNS_ALARM_ENUM,
    ],
    properties=[
        # --- Settings (NV) ---
        PropDescriptor("listen_en", 1, PropType.BOOL, PropAccess.RW_NV,
                      description="Listen for BLE sensors",
                      init_value=True),
        PropDescriptor("sens_timeout", 2, PropType.UINT16, PropAccess.RW_NV,
                      description="Seconds not heard before a sensor is dropped (at most 250)",
                      init_value=180),
        PropDescriptor("rssi_thresh", 3, PropType.INT32, PropAccess.RW_NV,
                      description="Min RSSI to consider a sensor in range (dBm)",
                      init_value=-90),

        # --- Status ---
        PropDescriptor("sens_count", 8, PropType.UINT8, PropAccess.READ,
                      description="Number of sensors reported",
                      init_value=0),

        # --- Alarm status (standard quartet, as tagctl's) ---
        PropDescriptor("alarm", 12, PropType.UINT8, PropAccess.READ,
                      description="Overall alarm state",
                      c_field_name="alarm_state",
                      c_type_override="alarm_state_t",
                      init_value="ALARM_STATE_NO_ALARM"),
        PropDescriptor("alarms_active", 13, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of active alarm IDs",
                      init_value=0),
        PropDescriptor("alarms_rtn", 14, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of alarms returned to normal",
                      init_value=0),
        PropDescriptor("alarms_ack", 15, PropType.UINT64, PropAccess.RW,
                      description="Write to acknowledge RTN alarms",
                      init_value=0),

        # --- Per-sensor arrays, ordered by address ---
        PropDescriptor("sens_addr", 16, PropType.UINT64_ARRAY, PropAccess.READ,
                      description="Per-sensor BLE address (lower 48 bits of uint64)",
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=0),
        PropDescriptor("sens_temp", 17, PropType.FLOAT_ARRAY, PropAccess.READ,
                      description="Per-sensor temperature (C); NaN when not sent",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=float('nan')),
        PropDescriptor("sens_hum", 18, PropType.FLOAT_ARRAY, PropAccess.READ,
                      description="Per-sensor relative humidity (%); NaN when not sent",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=float('nan')),
        PropDescriptor("sens_batt", 19, PropType.UINT8_ARRAY, PropAccess.READ,
                      description="Per-sensor battery level (%); BLESNS_BATT_NONE when not sent",
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=0),
        PropDescriptor("sens_volt", 20, PropType.FLOAT_ARRAY, PropAccess.READ,
                      description="Per-sensor battery voltage (V); NaN when not sent",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=float('nan')),
        PropDescriptor("sens_rssi", 21, PropType.FLOAT_ARRAY, PropAccess.READ,
                      description="Per-sensor RSSI (dBm), the strongest in the last window it was heard",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=float('nan')),
        PropDescriptor("sens_age", 22, PropType.UINT8_ARRAY, PropAccess.READ,
                      description="Per-sensor seconds since it was last heard "
                                  "(BLESNS_AGE_STEP_S steps, at most sens_timeout)",
                      array_max_count="BLESNS_MAX_SENSORS",
                      count_field="sens_count",
                      init_value=0),
    ],
)

# =============================================================================
#                              ROLES
# =============================================================================

DEMO_ROLES = [
    Role(
        # DEMO product node. node + pwr are always-on and OR'd in automatically.
        # Bundles both demo showcase apps on one node — temp/humidity on the
        # mikroBUS socket, BLE tags and BLE sensors on the node's BLE radio (no
        # hardware contention). A
        # tags-free env-only role (features=["envsns"]) is the trivial split
        # alternative if the demo wants the two apps on separate devices.
        name="envsensor",
        features=["envsns", "tagctl", "blesns"],
        description="Environmental sensing demo node (temp/humidity + BLE asset tags + BLE sensors)",
    ),
    Role(
        # DEMO product node without BLE tags: the bare temp/humidity sensor, for
        # an image that has no tag scanner. A preset, not a capability role:
        # envsns is already envsensor's discriminator, so a gateway reports this
        # node as envsensor, and a separate role would strip envsns out of
        # envsensor's discriminators (leaving no role to name the node) while
        # adding a key to every device's role map on every product.
        name="envnode",
        features=["envsns"],
        description="Environmental sensing demo node (temp/humidity only)",
        preset_only=True,
    ),
    Role(
        # DEMO product node on Thread: the bare temp/humidity sensor plus the
        # node's own mesh report (thrdnet, owned by the OpenThread network
        # adapter). A preset for the same reason as envnode; its own name
        # because envnode images on other networks (the SIL responder) carry
        # no Thread stack to fill thrdnet.
        name="thread_envnode",
        features=["envsns", "thrdnet"],
        description="Environmental sensing demo node on Thread (temp/humidity + mesh report)",
        preset_only=True,
    ),
]


# =============================================================================
#                              FRAGMENT
# =============================================================================

DEMO_FRAGMENT = Fragment(
    pack="demo",
    feature_sets=[ENVSNS_FEATURE, BLESNS_FEATURE],
    roles=DEMO_ROLES,
    spec=spec_beside(__file__, "demo.spec.json"),
)
