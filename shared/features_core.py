# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Core data-model fragment: the NodeScale core feature sets.

Two sets every node carries (always_on): the base set (NODE_SET) and pwr
(battery and charger). The rest are optional (opt_in): tagctl (BLE asset tags),
thrdnet (a Thread node's place in the mesh) and app (the application bundle),
each carried only by an image that names it. Assembled into the data model by
features_desc.py, which is the entry point: import from there, not here.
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
# recorded in shared/feature_allocation.lock.yaml.

FEATURE_KEY_NODE = BASE_SET_KEY  # 1: base properties every device has (system status, LEDs, FW version)
FEATURE_KEY_PWR = 6      # Power management (battery and charger)
FEATURE_KEY_TAGCTL = 9   # Tag scanning control (BLE asset tag detection)
FEATURE_KEY_THRDNET = 12 # A Thread node's own place in the mesh (opt-in)
FEATURE_KEY_APP = 13     # The application bundle a node runs (opt-in)

# The name of the base set, which every node carries (always_on). Code that
# names the set, in the gateway, its tests and any pack built on it, uses
# this constant rather than spelling the name.
NODE_SET = "node"

# Each radio's transmit power with none written, dBm: what each mesh's border
# router asks for with none set. It is also the radio's ceiling: the setting
# exists to turn a radio down, and a radio run above the power a device is
# certified at could break its certification on a part that delivers more.
NODE_TX_POWER_MAIN_DEFAULT = 20
NODE_TX_POWER_COPROC_DEFAULT = 10

# The core sets an image may leave out: a node without BLE tags carries no
# tagctl, and one that does not run Thread no thrdnet. An image names the ones
# it compiles (firmware/cmake/optional_sets.cmake), and core firmware fills one
# only under #if defined(FEATURE_<SET>_ENABLED)
# (firmware/tools/check_optional_sets.py). app is opt_in too, but the node
# core's bundle manager fills it, so an image that runs applications always
# compiles it.
OPTIONAL_SETS = ("tagctl", "thrdnet")


# =============================================================================
#                         GLOBAL ENUMS (Shared)
# =============================================================================
# These enums are used across multiple feature sets or are fundamental types.

ALARM_STATE_ENUM = EnumDef(
    name="alarm_state_t",
    description="Alarm state values",
    values=[
        EnumValue("ALARM_STATE_NO_ALARM", 0, "No alarm condition"),
        EnumValue("ALARM_STATE_ALARM", 1, "Active alarm"),
        EnumValue("ALARM_STATE_UNKNOWN", 2, "State not yet determined"),
        EnumValue("ALARM_STATE_RETURNED_TO_NORMAL", 3, "Alarm cleared, awaiting ack"),
    ],
)

# =============================================================================
#                         NODE FEATURE SET
# =============================================================================
# Base properties every device has: system status, LED control, firmware versioning

# Node alarm IDs (bit positions in alarm bitmasks)
NODE_ALARM_ENUM = EnumDef(
    name="node_alarm_id_t",
    description="Node alarm IDs (bit positions in the alarm bitmask)",
    values=[
        EnumValue("NODE_ALM_LOWBATT", 0, "Battery low: the resting battery voltage or the state of charge is at or below its low threshold"),
        # Bits 1-3 are raised by a unit whose application set has no alarms of
        # its own for these conditions; a set that does raises its own instead.
        EnumValue("NODE_ALM_COPROC_LINK", 1, "The coprocessor is not answering: no battery readings, so battery protections cannot see the battery"),
        EnumValue("NODE_ALM_NO_CHARGE", 2, "A charge window passed with no charge accepted while the battery was not full"),
        EnumValue("NODE_ALM_PACK_DEAD", 3, "A fitted battery reads below the battery-absent threshold: the battery is unusable, and protections are held"),
    ],
)

COPROC_ANT_ENUM = EnumDef(
    name="coproc_ant_t",
    description="Coprocessor antenna selection (BLE and 802.15.4)",
    values=[
        EnumValue("COPROC_ANT_EXTERNAL", 0, "External antenna"),
        EnumValue("COPROC_ANT_INTERNAL", 1, "Internal antenna (default)"),
    ],
)

# OTA state machine, reported per processor (fwMainSta / fwCoprocSta). The
# vocabulary deliberately matches the gateway's MainPhase so no translation
# layer is needed: the device reports what it is doing; the fw*set target
# properties are gateway-owned goals the firmware never writes.
FW_OTA_STATE_ENUM = EnumDef(
    name="fw_ota_state_t",
    description="Firmware OTA state (per processor)",
    values=[
        EnumValue("FW_OTA_IDLE", 0, "No request outstanding, or target already met"),
        EnumValue("FW_OTA_DOWNLOADING", 1, "Transfer in progress (fw*pct is meaningful)"),
        EnumValue("FW_OTA_ARMED", 2, "Image verified and held: the main SoC's for fwMainCmt; the coprocessor's staged in the main SoC's flash for |fwCoprocSet|"),
        EnumValue("FW_OTA_COMMITTING", 3, "Commit accepted, rebooting to apply"),
        EnumValue("FW_OTA_ERROR", 4, "Attempt failed (see fw*err); retrying after local holdoff"),
    ],
)

FW_OTA_ERR_ENUM = EnumDef(
    name="fw_ota_err_t",
    description="Firmware OTA failure reason (meaningful when fw*sta == FW_OTA_ERROR)",
    values=[
        EnumValue("FW_OTA_ERR_NONE", 0, "No error"),
        EnumValue("FW_OTA_ERR_ERASE", 1, "Storage slot erase failed"),
        EnumValue("FW_OTA_ERR_WRITE", 2, "Storage write failed"),
        EnumValue("FW_OTA_ERR_VERIFY", 3, "Image verification failed"),
        EnumValue("FW_OTA_ERR_TFTP", 4, "TFTP transport error or timeout"),
        EnumValue("FW_OTA_ERR_STALL", 5, "Transfer stalled, retries exhausted"),
        EnumValue("FW_OTA_ERR_COPROC_RPC", 6, "Coprocessor DFU RPC failed"),
        EnumValue("FW_OTA_ERR_SLOT_BUSY", 7, "Storage slot held by another writer (multicast receive refused)"),
        EnumValue("FW_OTA_ERR_REVERTED", 8, "The new core never confirmed; the node reinstalled the previous one"),
        EnumValue("FW_OTA_ERR_REVERT_PENDING", 9, "The new core never confirmed; fetching the previous one keeps failing"),
        EnumValue("FW_OTA_ERR_SIGNATURE", 10, "The image's signature was refused"),
    ],
)

NODE_FEATURE = FeatureSet(
    name=NODE_SET,
    key=FEATURE_KEY_NODE,
    description="Base properties every device has: system status, LEDs, firmware version tracking",
    always_on=True,  # Required for any device role
    # Tombstones: keys an existing device may still send, never reassigned.
    retired_keys={7: "inpV", 8: "inpI", 20: "battSoc"},
    enums=[
        NODE_ALARM_ENUM,
        COPROC_ANT_ENUM,
        FW_OTA_STATE_ENUM,
        FW_OTA_ERR_ENUM,
    ],
    constants=[
        # Storage bound for the featSets enabled-set array: the max number of
        # feature sets that can be simultaneously enabled on one device (a device
        # runs core + exactly one pack). Comfortably exceeds the largest role;
        # bump it (a reviewed descriptor edit) if the enabled-set union ever grows
        # past it. Unused slots are zero-padded and decode to nothing (key 0 is
        # never a valid feature set).
        Constant("NODE_MAX_FEATURE_SETS", 16,
                 "Max simultaneously-enabled feature sets (featSets array bound)"),
        # The transmit powers txPwrMain and txPwrCoproc take, dBm: from the
        # least up to each radio's default. The node holds a stored value to
        # these, and the radio holds it to what its part delivers.
        Constant("NODE_TX_POWER_LEAST", -20, "Lowest transmit power a node takes, dBm"),
        Constant("NODE_TX_POWER_MAIN_MOST", NODE_TX_POWER_MAIN_DEFAULT,
                 "Highest transmit power txPwrMain takes, its default, dBm"),
        Constant("NODE_TX_POWER_COPROC_MOST", NODE_TX_POWER_COPROC_DEFAULT,
                 "Highest transmit power txPwrCoproc takes, its default, dBm"),
        Constant("NODE_TX_POWER_MAIN_DEFAULT", NODE_TX_POWER_MAIN_DEFAULT,
                 "txPwrMain with none written, and in a transmit power fallback, dBm"),
        Constant("NODE_TX_POWER_COPROC_DEFAULT", NODE_TX_POWER_COPROC_DEFAULT,
                 "txPwrCoproc with none written, and in a transmit power fallback, dBm"),
        Constant("NODE_TX_POWER_FALLBACK_MAIN", 1, "txPwrFallback bit: Wi-SUN runs its fallback"),
        Constant("NODE_TX_POWER_FALLBACK_COPROC", 2, "txPwrFallback bit: Thread runs its fallback"),
    ],
    properties=[
        # LED control
        PropDescriptor("ledA1", 1, PropType.BOOL, PropAccess.RW,
                      description="LED A1 state"),
        PropDescriptor("ledA2", 2, PropType.BOOL, PropAccess.RW,
                      description="LED A2 state"),
        PropDescriptor("ledB1", 3, PropType.BOOL, PropAccess.RW,
                      description="LED B1 state"),
        
        # System status
        PropDescriptor("uptime", 4, PropType.UINT32, PropAccess.READ,
                      description="System uptime in seconds",
                      init_value=0),
        PropDescriptor("meshRssi", 5, PropType.INT32, PropAccess.READ,
                      description="Signal level of the node's link to its mesh parent (dBm)",
                      init_value=-255),
        PropDescriptor("sysTmp", 9, PropType.FLOAT, PropAccess.READ,
                      description="System temperature",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      init_value=25.0),

        # Identify mode
        PropDescriptor("do_id", 6, PropType.BOOL, PropAccess.RW,
                      description="Identify mode (flash all annunciators)",
                      c_field_name="do_identify", init_value=False),

        # Firmware version tracking: the main SoC
        PropDescriptor("fwMainCur", 10, PropType.FLOAT, PropAccess.READ,
                      description="Main SoC current firmware version",
                      init_value="FW_MAIN_VERSION"),
        # Sign selects the transport: > 0 downloads that version over TFTP;
        # < 0 enrolls the node to receive the multicast image for |v| and
        # stage it (mfota_rx.h). Applying either is fwMainCmt.
        PropDescriptor("fwMainSet", 11, PropType.FLOAT, PropAccess.RW_NV,
                      description="Main SoC target firmware version (>0 TFTP download, <0 multicast enrollment for |v|)",
                      init_value="FW_MAIN_VERSION"),
        PropDescriptor("fwMainPct", 12, PropType.INT32, PropAccess.READ,
                      description="Main SoC upgrade progress percent",
                      init_value=0),
        # OTA commit signal: gateway writes this to release the held/armed
        # image for apply+reboot (fwMainSta reports FW_OTA_ARMED while holding).
        PropDescriptor("fwMainCmt", 28, PropType.FLOAT, PropAccess.RW,
                      description="Main SoC commit: apply the armed image matching this version",
                      init_value=0.0),
        # OTA state reporting: firmware reports what it is doing; fw*set stays
        # a gateway-owned goal the firmware never writes. Keys 7/8/20 are
        # retired — do not reuse.
        PropDescriptor("fwMainSta", 29, PropType.UINT8, PropAccess.READ,
                      description="Main SoC OTA state",
                      c_type_override="fw_ota_state_t",
                      init_value="FW_OTA_IDLE"),
        PropDescriptor("fwMainArm", 31, PropType.FLOAT, PropAccess.READ,
                      description="Version of the main SoC image currently held armed (0.0 = none); a multicast-staged hold survives a reboot",
                      init_value=0.0),
        PropDescriptor("fwMainErr", 32, PropType.UINT8, PropAccess.READ,
                      description="Main SoC OTA failure reason (fw_ota_err_t)",
                      c_type_override="fw_ota_err_t",
                      init_value="FW_OTA_ERR_NONE"),

        # Firmware version tracking: the coprocessor
        PropDescriptor("fwCoprocCur", 13, PropType.FLOAT, PropAccess.READ,
                      description="Coprocessor current firmware version",
                      init_value=0.0),
        # Sign selects the transport, as for fwMainSet: > 0 updates the
        # coprocessor to that version, from the staged image when it is that
        # version, else over TFTP; < 0 enrolls the node to receive the
        # multicast coprocessor image for |v| and stage it in the main SoC's
        # flash slot (mfota_rx.h).
        PropDescriptor("fwCoprocSet", 14, PropType.FLOAT, PropAccess.RW_NV,
                      description="Coprocessor target firmware version (>0 update, fed from the staged image when it matches; <0 multicast enrollment for |v|)",
                      init_value=0.0),
        PropDescriptor("fwCoprocPct", 15, PropType.INT32, PropAccess.READ,
                      description="Coprocessor upgrade progress percent",
                      init_value=0),
        PropDescriptor("fwCoprocSta", 30, PropType.UINT8, PropAccess.READ,
                      description="Coprocessor OTA state",
                      c_type_override="fw_ota_state_t",
                      init_value="FW_OTA_IDLE"),
        PropDescriptor("fwCoprocErr", 33, PropType.UINT8, PropAccess.READ,
                      description="Coprocessor OTA failure reason (fw_ota_err_t)",
                      c_type_override="fw_ota_err_t",
                      init_value="FW_OTA_ERR_NONE"),
        
        # Time and location
        PropDescriptor("utcSync", 16, PropType.BOOL, PropAccess.READ,
                      description="Time is synchronized to UTC",
                      init_value=False),
        PropDescriptor("lat", 17, PropType.INT32, PropAccess.RW_NV,
                      description="Latitude in decimicrodegrees (10^-7 deg)",
                      init_value=0),
        PropDescriptor("lon", 18, PropType.INT32, PropAccess.RW_NV,
                      description="Longitude in decimicrodegrees (10^-7 deg)",
                      init_value=0),
        PropDescriptor("elevation", 19, PropType.INT32, PropAccess.RW_NV,
                      description="Elevation in mm",
                      init_value=0),
        
        # Alarms
        PropDescriptor("alarm", 21, PropType.UINT8, PropAccess.READ,
                      description="Overall alarm state",
                      c_field_name="alarm_state",
                      c_type_override="alarm_state_t",
                      init_value="ALARM_STATE_NO_ALARM"),
        PropDescriptor("alarms_active", 22, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of alarm IDs currently active",
                      init_value=0),
        PropDescriptor("alarms_rtn", 23, PropType.UINT64, PropAccess.READ,
                      description="Bitmask of alarm IDs returned to normal",
                      init_value=0),
        PropDescriptor("alarms_ack", 24, PropType.UINT64, PropAccess.RW,
                      description="Write to acknowledge RTN alarms",
                      init_value=0),

        # Coprocessor radio configuration
        PropDescriptor("coprocAnt", 25, PropType.UINT8, PropAccess.RW_NV,
                      description="Coprocessor antenna selection (BLE and 802.15.4)",
                      c_type_override="coproc_ant_t",
                      init_value="COPROC_ANT_INTERNAL"),

        # Reboot scheduler
        PropDescriptor("rebootTmo", 26, PropType.UINT16, PropAccess.RW,
                      description="Reboot in N seconds (0 = idle/cancel). "
                                  "Firmware self-clears to 0 after consuming.",
                      init_value=0),

        # Runtime feature-set mask (mirrors firmware's NV_KEY_FEATURE_MASK).
        # Gateway uses this to prune nv_config entries for feature sets the
        # device is no longer running. Updated by firmware on every
        # `features set` / `features add` / `features remove` commit.
        PropDescriptor("featureMask", 27, PropType.UINT32, PropAccess.READ,
                      description="Bitmask of currently-enabled feature sets",
                      init_value=0),

        # Diff-report acknowledgment counter. Stamped into every get
        # response before change detection runs, so it self-dirties and rides
        # along in each diff; the gateway echoes the last value it successfully
        # decoded back as the third `get` args element, which is how the node
        # learns a report landed and may release its retained changes.
        #
        # Deliberately NOT PropAccess.VOLATILE: the counter is "volatile" only
        # in the sense of being RAM-only (never NV-persisted). The VOLATILE
        # access flag would exclude it from fgets and routine diffs, which
        # would break the acknowledgment loop entirely.
        #
        # UINT16 wraps naturally on ++ (~3.8 days at a 5 s poll cadence), and
        # wrap is harmless: the gateway compares for equality, and CBOR `null`
        # — never 0 — is the "nothing decoded yet" sentinel.
        PropDescriptor("reportSeq", 34, PropType.UINT16, PropAccess.READ,
                      description="Response sequence number; gateway echoes last decoded value to ack",
                      init_value=0),
        # In-service flag. Administrative state, not a capability:
        # clearing it takes a device out of service without destroying its name,
        # calibration or NV goals. RW_NV rather than RW because it must survive
        # a power cycle and be replayed to a replaced device — a one-shot write
        # would report success against firmware that never stored it.
        # Lives on `node` because it is the always-on base set and the flag
        # applies to every device type.
        # Key 35, not 29: fwMainSta holds 29, which anchors the
        # contiguous 29-34 OTA block the firmware implements.
        PropDescriptor("commissioned", 35, PropType.BOOL, PropAccess.RW_NV,
                      description="Device is commissioned and in service",
                      init_value=False),
        # Key-indexed enabled-set declaration. An explicit array of the enabled
        # feature-set *keys* (e.g. [1, 6, 9, 64]), zero-padded to
        # NODE_MAX_FEATURE_SETS. Unlike the positional `featureMask` (key 27),
        # a key means the same set on every image forever, with no 32-bit
        # positional ceiling. The gateway
        # decodes it via the key registry (layout-independent); key 0 is never a
        # valid feature set, so trailing zero padding decodes to nothing.
        #
        # Key 36, not 29. 29 is fwMainSta, the anchor of the contiguous 29-34 OTA
        # block the firmware implements, so it is not available — 36 is the
        # first key past the set's high-water mark. Do not reuse the
        # 7, 8 and 20 gaps: a retired key can still arrive from an old image.
        PropDescriptor("featSets", 36, PropType.UINT8_ARRAY, PropAccess.READ,
                      description="Enabled feature-set keys (0-padded)",
                      array_max_count="NODE_MAX_FEATURE_SETS",
                      init_value=0),
        # The tokenized log (firmware/core/log_ring.h): records written to the
        # node's ring, so the gateway reads it with `lget` only when this has
        # passed its cursor. It moves at every warning, so it is VOLATILE: the
        # node sends it only when a poll targets it, and the gateway's log
        # reader takes it from the reply before the twin sees it. An image
        # without the log ring carries it at 0.
        PropDescriptor("logSeq", 37, PropType.UINT32, PropAccess.READ_VOL,
                      description="Records written to the node's log ring (the next record's sequence number); targeted reads only",
                      init_value=0),
        # Transmit power of each radio, dBm, kept across restarts. Turning
        # them down shortens every link, so a small site can be made to
        # take several hops. The defaults match what each mesh's border
        # router asks for with none set. txPwrMain is the Wi-SUN mesh's,
        # on the main SoC's own radio, and takes a new value when the node
        # next restarts; txPwrCoproc is Thread's, which always runs on the
        # coprocessor's 802.15.4 radio, and takes one at once. A node out
        # of gateway contact runs each one set below its default at the
        # default until it restarts (node/tx_power.h).
        PropDescriptor("txPwrMain", 38, PropType.INT32, PropAccess.RW_NV,
                      description="Wi-SUN transmit power, dBm (applied at the next restart)",
                      init_value=NODE_TX_POWER_MAIN_DEFAULT),
        PropDescriptor("txPwrCoproc", 39, PropType.INT32, PropAccess.RW_NV,
                      description="Thread transmit power (the coprocessor's 802.15.4 radio), dBm",
                      init_value=NODE_TX_POWER_COPROC_DEFAULT),
        # Which radios run a transmit power fallback now, so the gateway sees
        # one: NODE_TX_POWER_FALLBACK_MAIN (Wi-SUN, this boot) and
        # NODE_TX_POWER_FALLBACK_COPROC (Thread, until the next restart or a
        # new setting). 0 on a node with none in force.
        PropDescriptor("txPwrFallback", 40, PropType.UINT8, PropAccess.READ,
                      description="Radios running a transmit power fallback (bit 0 Wi-SUN, bit 1 Thread)",
                      init_value=0),
    ],
)

# =============================================================================
#                         PWR FEATURE SET
# =============================================================================
# Power: the battery and its charger, reported generically: charging, full,
# a fault, not measured. A pack brings a device's own charging and power
# behaviour. The heater properties (keys 15, 16 and 18-22) are retired: kept
# on the wire for existing devices, unused by the core.

# Charging status values
PWR_CHG_STAT_ENUM = EnumDef(
    name="pwr_chg_stat_t",
    description="Charging status, as the charger reports it",
    values=[
        EnumValue("PWR_CHG_NOT_CHARGING", 0, "Not charging"),
        EnumValue("PWR_CHG_TRICKLE", 1, "Charging: battery very low, at a reduced current"),
        EnumValue("PWR_CHG_PRECHARGE", 2, "Charging: battery low, at a reduced current"),
        EnumValue("PWR_CHG_FAST_CC", 3, "Charging"),
        EnumValue("PWR_CHG_TAPER_CV", 4, "Charging: nearly full, current falling"),
        EnumValue("PWR_CHG_RESERVED", 5, "Reserved"),
        EnumValue("PWR_CHG_TOPOFF", 6, "Charging: finishing"),
        EnumValue("PWR_CHG_DONE", 7, "Full: charging done"),
    ],
)

# Fault bitmask
PWR_FAULT_ENUM = EnumDef(
    name="pwr_fault_bit_t",
    description="Power fault bits (positions in the faults bitmask)",
    values=[
        EnumValue("PWR_FAULT_RESERVED", 0, "Reserved"),
        EnumValue("PWR_FAULT_VDRV_FLT", 1, "Charger internal supply fault"),
        EnumValue("PWR_FAULT_CHG_TMO", 2, "Charge timeout"),
        EnumValue("PWR_FAULT_THERM_SHDN", 3, "Thermal shutdown"),
        EnumValue("PWR_FAULT_BAT_OV", 4, "Battery overvoltage"),
        EnumValue("PWR_FAULT_BAT_OCP", 5, "Battery overcurrent"),
        EnumValue("PWR_FAULT_VIN_OV", 6, "Input overvoltage"),
        EnumValue("PWR_FAULT_VIN_UV", 7, "Input undervoltage"),
    ],
)

# Heater modes (retired: kept on the wire for existing devices)
PWR_HTR_MODE_ENUM = EnumDef(
    name="htr_mode_t",
    description="Retired: heater mode, kept on the wire for existing devices",
    values=[
        EnumValue("HTR_MODE_OFF", 0, "Retired: off"),
        EnumValue("HTR_MODE_INPUT_ONLY", 1, "Retired: on input power only"),
        EnumValue("HTR_MODE_BAT_AND_INPUT", 2, "Retired: on battery or input power"),
        EnumValue("HTR_MODE_FORCE_ON", 3, "Retired: forced on"),
    ],
)

# The battery's temperature status for charging, reported in chgWhy[2:0]
PWR_TS_STAT_ENUM = EnumDef(
    name="pwr_ts_stat_t",
    description="Battery temperature status for charging: charging stops when the battery is too cold or too hot, and may be reduced when it is cool or warm (tsCfg)",
    values=[
        EnumValue("PWR_TS_NORMAL", 0, "Normal: charging allowed"),
        EnumValue("PWR_TS_WARM", 1, "Warm: charging reduced or stopped, per tsCfg"),
        EnumValue("PWR_TS_COOL", 2, "Cool: charging reduced or stopped, per tsCfg"),
        EnumValue("PWR_TS_COLD", 3, "Too cold: charging stopped"),
        EnumValue("PWR_TS_HOT", 4, "Too hot: charging stopped"),
    ],
)

# chgWhy flag bit positions (bits 3-11). Bits [2:0] hold pwr_ts_stat_t and
# bits [15:12] hold a wrapping count of charger-setting corrections
# (see PWR_CHGWHY_* constants below).
PWR_CHGWHY_ENUM = EnumDef(
    name="pwr_chgwhy_bit_t",
    description="Why the node is or is not charging: flag bits in pwr.chgWhy",
    values=[
        EnumValue("PWR_WHY_VAC_DPM", 3, "Input voltage limit active (source weaker than minVin)"),
        EnumValue("PWR_WHY_IAC_DPM", 4, "Input current limit active (iLim reached)"),
        EnumValue("PWR_WHY_PGOOD", 5, "Input power good"),
        EnumValue("PWR_WHY_ACFET_ON", 6, "Input switch on"),
        EnumValue("PWR_WHY_BATFET_ON", 7, "Battery switch on"),
        EnumValue("PWR_WHY_HIZ", 8, "Input path held off"),
        EnumValue("PWR_WHY_REVERSE", 9, "Reverse mode active: the battery supplies the input"),
        EnumValue("PWR_WHY_NO_COMM", 10, "Charger not answering; all other charger state is stale"),
        EnumValue("PWR_WHY_CHG_PAUSED", 11, "Charging paused by the firmware"),
    ],
)

PWR_FEATURE = FeatureSet(
    name="pwr",
    key=FEATURE_KEY_PWR,
    description="Power: battery and charger readings and charge settings",
    always_on=True,  # Required for any device role
    enums=[
        PWR_CHG_STAT_ENUM,
        PWR_FAULT_ENUM,
        PWR_HTR_MODE_ENUM,
        PWR_TS_STAT_ENUM,
        PWR_CHGWHY_ENUM,
    ],
    constants=[
        Constant("PWR_CHGWHY_TSSTAT_MASK", 0x0007, "chgWhy[2:0]: pwr_ts_stat_t"),
        Constant("PWR_CHGWHY_DRIFT_SHIFT", 12, "chgWhy[15:12]: wrapping count of charger-setting corrections"),
        Constant("PWR_CHGWHY_DRIFT_MASK", 0xF000, "chgWhy correction-count field mask"),
        Constant("PWR_CHGREGS_BYTES", 63, "Charger register snapshot (chgRegs) size, in bytes"),
        Constant("PWR_BATSOC_NOT_MEASURED", "0xFF",
                 "batSoc on a node with no battery monitor: no SoC, not an empty battery"),
    ],
    properties=[
        # Input measurements
        PropDescriptor("vIn", 1, PropType.FLOAT, PropAccess.READ,
                      description="Input voltage",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      init_value=0.0),
        PropDescriptor("iIn", 2, PropType.FLOAT, PropAccess.READ,
                      description="Input current",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      init_value=0.0),
        
        # Battery measurements
        PropDescriptor("vBat", 3, PropType.FLOAT, PropAccess.READ,
                      description="Battery voltage",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      init_value=0.0),
        PropDescriptor("iBat", 4, PropType.FLOAT, PropAccess.READ,
                      description="Battery current",
                      change_detect=ChangeDetect.DEADBAND_DEFAULT,
                      init_value=0.0),
        PropDescriptor("tmpBat", 5, PropType.FLOAT, PropAccess.READ,
                      description="Battery temperature (C)",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      init_value=25.0),
        PropDescriptor("batSoc", 14, PropType.UINT8, PropAccess.READ,
                      description="Battery state of charge (0-100%)",
                      init_value=0),
        PropDescriptor("batSocSet", 17, PropType.UINT8, PropAccess.RW,
                      description="Write 0-100 to set the state of charge; reads 0xFF once applied",
                      init_value=0xFF),
        
        # Charge control settings
        PropDescriptor("iChgSet", 6, PropType.FLOAT, PropAccess.RW_NV,
                      description="Charge current limit",
                      init_value=1.0),
        PropDescriptor("iChgTrm", 7, PropType.FLOAT, PropAccess.RW_NV,
                      description="Charge termination current",
                      init_value=0.25),
        PropDescriptor("enChg", 8, PropType.BOOL, PropAccess.RW_NV,
                      description="Enable charging",
                      init_value=True),
        PropDescriptor("chgVsel", 9, PropType.FLOAT, PropAccess.READ,
                      description="Selected charge voltage",
                      init_value=0.0),
        
        # Input limits
        PropDescriptor("iLim", 10, PropType.FLOAT, PropAccess.RW_NV,
                      description="Input current limit",
                      init_value=3.0),
        PropDescriptor("minVin", 11, PropType.FLOAT, PropAccess.RW_NV,
                      description="vIn below which charging gives way (the input voltage limit)",
                      init_value=7.0),
        
        # Status and faults
        PropDescriptor("chgStat", 12, PropType.UINT8, PropAccess.READ,
                      description="Charging status (pwr_chg_stat_t)",
                      c_type_override="pwr_chg_stat_t",
                      init_value="PWR_CHG_NOT_CHARGING"),
        PropDescriptor("faults", 13, PropType.UINT8, PropAccess.RW,
                      description="Fault bitmask (pwr_fault_bit_t), write to clear",
                      init_value=0),
        
        # Retired heater properties: kept on the wire for existing devices
        PropDescriptor("htrLvl", 15, PropType.UINT8, PropAccess.RW_NV,
                      description="Retired: heater maximum duty (0 off to 255 full)",
                      init_value=0),
        PropDescriptor("htrOn", 16, PropType.BOOL, PropAccess.READ,
                      description="Retired: heater running",
                      init_value=False),
        PropDescriptor("htrMode", 18, PropType.UINT8, PropAccess.RW_NV,
                      description="Retired: heater mode (htr_mode_t)",
                      c_type_override="htr_mode_t",
                      init_value="HTR_MODE_INPUT_ONLY"),
        PropDescriptor("htrTgtC", 19, PropType.FLOAT, PropAccess.RW_NV,
                      description="Retired: heater turn-on temperature (C)",
                      init_value=0.0),
        PropDescriptor("htrHystC", 20, PropType.FLOAT, PropAccess.RW_NV,
                      description="Retired: heater hysteresis (C)",
                      init_value=5.0),
        PropDescriptor("htrLvdV", 21, PropType.FLOAT, PropAccess.RW_NV,
                      description="Retired: heater cut-off voltage (V)",
                      init_value=22.0),
        PropDescriptor("htrMinSoc", 22, PropType.UINT8, PropAccess.RW_NV,
                      description="Retired: heater minimum state of charge (%)",
                      init_value=15),

        # Battery protection (firmware-driven, externally read-only)
        PropDescriptor("lowBattLockout", 23, PropType.BOOL, PropAccess.READ,
                      description="Low-battery lockout: the battery is too low to power optional loads, so the node refuses them. The battery stays connected. Read-only: the gateway cannot override it.",
                      init_value=False),

        # Why this node is or is not charging, from one read: [2:0]
        # pwr_ts_stat_t, [11:3] pwr_chgwhy_bit_t flags, [15:12] the
        # correction count (see PWR_CHGWHY_* constants). The coprocessor
        # refreshes it from the charger every second.
        PropDescriptor("chgWhy", 24, PropType.UINT16, PropAccess.READ,
                      description="Why the node is or is not charging: battery temperature status, input limits, power and switch state, charger contact, correction count",
                      init_value=0),

        # The charge temperature window and its cool/warm charging limits,
        # in the charger's own encoding, which a pack that drives the charger
        # interprets. The default is a 0-60 C window with the cool/warm
        # limits on.
        PropDescriptor("tsCfg", 25, PropType.UINT16, PropAccess.RW_NV,
                      description="Charge temperature window and its cool/warm charging limits, in the charger's encoding",
                      init_value=0x9657),

        # Raw charger register snapshot, for diagnosis (VOLATILE / on demand):
        # refreshed each 1 s poll on the coprocessor and carried in every
        # pget; skipped in routine differential polls, force-read when needed.
        PropDescriptor("chgRegsLen", 26, PropType.UINT16, PropAccess.READ,
                      description="Length of `chgRegs` (bytes); 0 until the first snapshot arrives",
                      init_value=0),
        PropDescriptor("chgRegs", 27, PropType.BYTE_STRING, PropAccess.READ_VOL,
                      description="Raw charger register snapshot, for diagnosis; its layout is the charger's",
                      array_max_count="PWR_CHGREGS_BYTES",
                      count_field="chgRegsLen",
                      init_value=0),
        PropDescriptor("coprocAge", 28, PropType.UINT32, PropAccess.READ,
                      description="Seconds since the coprocessor last answered a power "
                                  "query; 0xFFFFFFFF = never this boot. Every "
                                  "pwr.* value is this old, batSoc included: the "
                                  "gauge is held while stale. >300 s = stale: no "
                                  "decision is made on a stale value"),
        PropDescriptor("inDayS", 29, PropType.UINT32, PropAccess.READ,
                      description="Seconds with charger input present "
                                  "during the last charge window judged, "
                                  "fresh samples only; "
                                  "0xFFFFFFFF = no window judged yet this boot"),
        PropDescriptor("chgDayS", 30, PropType.UINT32, PropAccess.READ,
                      description="Seconds in a charging state during the last "
                                  "charge window judged, fresh samples only; "
                                  "0xFFFFFFFF = no window judged yet this boot"),
    ],
)

# =============================================================================
#                         TAGCTL FEATURE SET
# =============================================================================
# Tag scanning control: BLE asset tag sighting reports. The node reports
# the tags it sees; the gateway owns the tag registry and decides what action
# (maintenance, cleaning, etc.) to take based on tag type.
#
# opt_in: only an image that names the set carries it, since only a node with
# a BLE scanner can fill it. A node without it is an ordinary node to the
# gateway: it shows no tags and takes no tag-scan writes.

# Tag alarm IDs
TAG_ALARM_ENUM = EnumDef(
    name="tag_alarm_id_t",
    description="Tag alarm IDs (bit positions in alarm bitmask)",
    values=[
        EnumValue("TAG_ALM_SCAN_FAULT", 0, "BLE scanner failure on the coprocessor"),
        EnumValue("TAG_ALM_OVERFLOW", 1, "More tags detected than TAG_MAX_TAGS capacity"),
    ],
)

TAGCTL_FEATURE = FeatureSet(
    name="tagctl",
    key=FEATURE_KEY_TAGCTL,
    description="Tag scanning control: BLE asset tag sighting reports",
    opt_in=True,
    constants=[
        Constant("TAG_MAX_TAGS", 8, "Maximum number of tracked BLE tags"),
    ],
    enums=[
        TAG_ALARM_ENUM,
    ],
    properties=[
        # Scan configuration (NV)
        PropDescriptor("scan_en", 1, PropType.BOOL, PropAccess.RW_NV,
                      description="Enable BLE tag scanning on the coprocessor",
                      init_value=False),
        PropDescriptor("scan_interval", 2, PropType.UINT16, PropAccess.RW_NV,
                      description="Scan window interval (ms)",
                      init_value=1000),
        PropDescriptor("rssi_thresh", 3, PropType.INT32, PropAccess.RW_NV,
                      description="Min RSSI to consider a tag in range (dBm)",
                      init_value=-70),
        PropDescriptor("tag_timeout", 4, PropType.UINT16, PropAccess.RW_NV,
                      description="Seconds of no advertisement before removing a tag",
                      init_value=30),

        # Status
        PropDescriptor("tag_count", 8, PropType.UINT8, PropAccess.READ,
                      description="Number of tags currently tracked",
                      init_value=0),

        # Alarms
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

        # Per-tag data arrays
        PropDescriptor("tag_rssi", 16, PropType.FLOAT_ARRAY, PropAccess.READ,
                      description="Per-tag RSSI (dBm)",
                      change_detect=ChangeDetect.DEADBAND_1_0,
                      array_max_count="TAG_MAX_TAGS",
                      count_field="tag_count",
                      init_value=float('nan')),
        PropDescriptor("tag_mac", 19, PropType.UINT64_ARRAY, PropAccess.READ,
                      description="Per-tag BLE MAC address (lower 48 bits of uint64)",
                      array_max_count="TAG_MAX_TAGS",
                      count_field="tag_count",
                      init_value=0),

    ],
)

# =============================================================================
#                         THRDNET FEATURE SET  (key 12, opt-in)
# =============================================================================
# A Thread node's own view of where it sits in the mesh: who it is, and the
# link it uses toward the border router (its uplink). The gateway draws the
# mesh map from these reports and fills gaps from its own ot-ctl sweep; a
# node's report is fresher (every poll) and costs no airtime of its own.
#
# Core, not demo: the node core reports it from the Thread radio's link state
# (firmware/docs/TheoryOfOps.md §7.2), whatever the product. Key 12 is the
# first free key of the core range (11 is a retired set's tombstone).
#
# opt_in: only an image that names the set carries it. A Wi-SUN image that
# generates only its own sets leaves it out, so its data model does not
# change.
#
# The uplink is the node's parent when it is a child, and its next hop toward
# the border router when it is a router or leader. node.meshRssi keeps meaning
# "the signal of my uplink": a Thread node copies upRssi into it, so a gateway
# that knows nothing of this set still colours the node's link.
#
# Sentinels: 0xFFFE is Thread's own "no RLOC16"; 255 means a path cost or
# link margin the node could not read; -255 an RSSI it could not read (the
# same "no reading" meshRssi uses; OpenThread's own invalid value is 127).

THRDNET_ROLE_ENUM = EnumDef(
    name="thrdnet_role_t",
    description="Thread device role (the values of OpenThread's otDeviceRole)",
    values=[
        EnumValue("THRDNET_ROLE_DISABLED", 0, "Thread stack disabled"),
        EnumValue("THRDNET_ROLE_DETACHED", 1, "Not attached to a partition"),
        EnumValue("THRDNET_ROLE_CHILD", 2, "Attached as a child of a router"),
        EnumValue("THRDNET_ROLE_ROUTER", 3, "A router"),
        EnumValue("THRDNET_ROLE_LEADER", 4, "The partition's leader (also a router)"),
    ],
)

THRDNET_FEATURE = FeatureSet(
    name="thrdnet",
    key=FEATURE_KEY_THRDNET,
    description="Thread mesh position: own identity and the uplink toward the border router",
    opt_in=True,
    constants=[
        Constant("THRDNET_RLOC16_NONE", "0xFFFE", "No RLOC16 (Thread's invalid short address)"),
        Constant("THRDNET_UNKNOWN", 255, "Path cost or link margin not known"),
        Constant("THRDNET_RSSI_NONE", "(-255)", "No RSSI reading"),
    ],
    enums=[
        THRDNET_ROLE_ENUM,
    ],
    properties=[
        # --- The node itself ---
        PropDescriptor("rloc16", 1, PropType.UINT16, PropAccess.READ,
                      description="Own RLOC16 (0xFFFE: none)",
                      init_value=0xFFFE),
        PropDescriptor("extAddr", 2, PropType.UINT64, PropAccess.READ,
                      description="Own IEEE 802.15.4 extended address (big-endian)",
                      init_value=0),
        PropDescriptor("role", 3, PropType.UINT8, PropAccess.READ,
                      description="Thread device role (thrdnet_role_t)",
                      init_value=0),

        # --- The uplink: parent (child) or next hop to the border router ---
        PropDescriptor("upRloc16", 4, PropType.UINT16, PropAccess.READ,
                      description="Uplink RLOC16 (0xFFFE: none)",
                      init_value=0xFFFE),
        PropDescriptor("upExtAddr", 5, PropType.UINT64, PropAccess.READ,
                      description="Uplink extended address (big-endian; 0: unknown)",
                      init_value=0),
        PropDescriptor("pathCost", 6, PropType.UINT8, PropAccess.READ,
                      description="Path cost to the border router (255: unknown)",
                      init_value=255),
        PropDescriptor("upRssi", 7, PropType.INT32, PropAccess.READ,
                      description="Uplink average RSSI (dBm; -255: no reading)",
                      init_value=-255),
        PropDescriptor("upMargin", 8, PropType.UINT8, PropAccess.READ,
                      description="Uplink link margin (dB; 255: unknown)",
                      init_value=255),
        PropDescriptor("brRloc16", 9, PropType.UINT16, PropAccess.READ,
                      description="The border router's RLOC16 as the node found it (0xFFFE: not found)",
                      init_value=0xFFFE),
    ],
)

# =============================================================================
#                         APP FEATURE SET  (key 13, opt-in)
# =============================================================================
# The application bundle a node runs, and the one the gateway wants it to
# run (firmware/docs/TheoryOfOps.md §6.3). `set` is the gateway's goal,
# "<app>@<version>": the node downloads <app>-<version>.fpk from the gateway's
# TFTP server, installs it and runs it on trial; empty is no goal, and the
# running application stays. A goal that failed is not tried again until `set`
# changes: write it empty, then back, to retry.
#
# Its own set rather than node properties: node is in every image, and these
# would cost every image without an application runtime 116 B of fget budget
# for nothing (a deployed role would be over). opt_in, like thrdnet: only the
# node core names it, and it enables it on every node it runs.

APP_STATE_ENUM = EnumDef(
    name="app_state_t",
    description="Application bundle state",
    values=[
        EnumValue("APP_STA_IDLE", 0, "No application installed and none asked for"),
        EnumValue("APP_STA_DOWNLOADING", 1, "The bundle `set` names is downloading into the slot"),
        EnumValue("APP_STA_VERIFYING", 2, "Its header and hash are being checked"),
        EnumValue("APP_STA_INSTALLING", 3, "The VM is unpacking it into the inactive directory"),
        EnumValue("APP_STA_TRIAL", 4, "The new application runs on trial, until it calls ready()"),
        EnumValue("APP_STA_ACTIVE", 5, "The application in `cur` is running"),
        EnumValue("APP_STA_FAILED", 6, "Installing `set` failed (see err); the previous application runs; not tried again until `set` changes"),
        EnumValue("APP_STA_CRASHED", 7, "The application in `cur` raised out of main.py, or stopped answering the heartbeat; the supervisor restarts it after its backoff"),
        EnumValue("APP_STA_STOPPED", 8, "The application in `cur` ended, or was stopped"),
        EnumValue("APP_STA_STAGED", 9, "Enrolled (`set` is -<app>@<version>): that bundle is received by multicast and checked in the slot; a goal naming it installs it with no download"),
        EnumValue("APP_STA_HOLD", 10, "The application's safe hold runs in its place (err says why: no application, its image taken or damaged, a failed trial with no copy, or a crash loop); `cur` names the application in a crash loop, and is empty when none is installed"),
    ],
)

APP_ERR_ENUM = EnumDef(
    name="app_err_t",
    description="Why installing `set` failed (sta APP_STA_FAILED), or why the node lost the application it had (sta APP_STA_IDLE)",
    values=[
        EnumValue("APP_ERR_NONE", 0, "No error"),
        EnumValue("APP_ERR_NOT_FOUND", 1, "The gateway has no such bundle"),
        EnumValue("APP_ERR_NET", 2, "The download failed, its attempts spent"),
        EnumValue("APP_ERR_SLOT", 3, "The slot was busy, or refused the bundle"),
        EnumValue("APP_ERR_BAD_BUNDLE", 4, "Not a bundle, or its hash does not match"),
        EnumValue("APP_ERR_INCOMPATIBLE", 5, "Built for a nodescale API or .mpy version this core does not run; at a VM start, the installed bundle after a core update"),
        EnumValue("APP_ERR_UNPACK", 6, "The installer could not unpack it"),
        EnumValue("APP_ERR_TRIAL_CRASH", 7, "main.py raised before ready()"),
        EnumValue("APP_ERR_TRIAL_EXIT", 8, "main.py ended, or was stopped, before ready()"),
        EnumValue("APP_ERR_TRIAL_TIMEOUT", 9, "No ready() within the bundle's trial"),
        EnumValue("APP_ERR_TRIAL_RESET", 10, "The node reset during the install or its trial"),
        EnumValue("APP_ERR_BAD_GOAL", 11, "`set` is not <app>@<version>"),
        EnumValue("APP_ERR_FS_FORMATTED", 12, "The file system was formatted (fsFmt counts it): the application and /data are gone, and `set` is fetched again"),
        EnumValue("APP_ERR_DAMAGED", 13, "A file of the installed bundle failed its CRC-32, or its bundle.json did not read: it is not run, and `set` is fetched again"),
        EnumValue("APP_ERR_UNSIGNED", 14, "A secure build refused the bundle: it is not signed"),
        EnumValue("APP_ERR_BAD_SIGNATURE", 15, "A secure build refused the bundle: its signature is not the site key's (changed, or signed by another key)"),
        EnumValue("APP_ERR_NO_SITE_KEY", 16, "A secure build refused the bundle: no site key is stored (`site key <hex>` over USB), so it installs none"),
        EnumValue("APP_ERR_SLOT_TAKEN", 17, "A core download needed the slot's pages the application lies in: it stopped, and `set` is fetched again once the core is installed"),
        EnumValue("APP_ERR_CRASH_LOOP", 18, "The application failed 5 times in a row: the safe hold runs, and gives it another run every hour (holdTry counts them) until it runs 10 minutes, an install, `app restart` or a new `set`"),
    ],
)

APP_FEATURE = FeatureSet(
    name="app",
    key=FEATURE_KEY_APP,
    description="Application bundle: the one running, the one wanted, and the install between them",
    opt_in=True,
    constants=[
        # An application name (23 characters) and a version (15), the @ and
        # the NUL (core/ota/bundle.h).
        Constant("APP_ID_CHARS", 40, "cur and set buffer, the NUL included"),
        Constant("APP_HASH_CHARS", 17, "hash buffer: 16 hex digits and the NUL"),
        Constant("APP_FAULT_CHARS", 64, "fault buffer, the NUL included"),
        Constant("APP_EXC_CHARS", 64, "exc buffer, the NUL included"),
        # A pack name (23 characters, [a-z0-9_]) and the NUL (core/ota/bundle.h).
        Constant("APP_PACK_CHARS", 24, "pack buffer, the NUL included"),
    ],
    enums=[
        APP_STATE_ENUM,
        APP_ERR_ENUM,
    ],
    properties=[
        PropDescriptor("cur", 1, PropType.TEXT, PropAccess.READ,
                      description="Running application bundle, <app>@<version>; empty for none",
                      array_max_count="APP_ID_CHARS"),
        PropDescriptor("set", 2, PropType.TEXT, PropAccess.RW_NV,
                      description="Application bundle the gateway wants, <app>@<version>; -<app>@<version> enrolls for that bundle by multicast, installing nothing; empty for no goal",
                      array_max_count="APP_ID_CHARS"),
        PropDescriptor("sta", 3, PropType.UINT8, PropAccess.READ,
                      description="Application bundle state (app_state_t)",
                      c_type_override="app_state_t",
                      init_value="APP_STA_IDLE"),
        PropDescriptor("err", 4, PropType.UINT8, PropAccess.READ,
                      description="Why installing `set` failed, or why the application was lost (app_err_t)",
                      c_type_override="app_err_t",
                      init_value="APP_ERR_NONE"),
        PropDescriptor("hash", 5, PropType.TEXT, PropAccess.READ,
                      description="First 16 hex digits of the running bundle's SHA-256; empty for none",
                      array_max_count="APP_HASH_CHARS"),
        PropDescriptor("pct", 6, PropType.UINT8, PropAccess.READ,
                      description="Percent of the bundle held: the download of `set`, or the multicast image an enrollment is receiving; 100 once staged",
                      init_value=0),
        PropDescriptor("fsFmt", 7, PropType.UINT16, PropAccess.READ,
                      description="Times the file system was formatted on this node: one that did not mount, a core update that took its room, or `fs format`",
                      init_value=0),
        PropDescriptor("faultCnt", 8, PropType.UINT16, PropAccess.READ,
                      description="Processor faults on this node (HardFault, MemManage, BusFault, UsageFault), each recorded and reset from at once",
                      init_value=0),
        PropDescriptor("fault", 9, PropType.TEXT, PropAccess.READ,
                      description="The last processor fault: its kind, the fault status bits, the task and the PC, e.g. \"UsageFault INVSTATE in VM at 0x08000000\"; empty for none",
                      array_max_count="APP_FAULT_CHARS"),
        PropDescriptor("pack", 10, PropType.TEXT, PropAccess.READ,
                      description="The pack of the application started, from its bundle: the namespace its feature-set keys are read in, beside the core's (TheoryOfOps.md 5.3); empty for none",
                      array_max_count="APP_PACK_CHARS"),
        PropDescriptor("crashCnt", 11, PropType.UINT16, PropAccess.READ,
                      description="Application failures on this node: main.py raised, returned or stopped answering the heartbeat, each restarted by the supervisor; the gateway alarms when it rises",
                      init_value=0),
        PropDescriptor("exc", 12, PropType.TEXT, PropAccess.READ,
                      description="The last application failure: the innermost frame's file and line, then the exception, e.g. \"/apps/b/sensor.py:42 OSError: [Errno 19] ENODEV\"; \"hung\" for a heartbeat stall, \"main.py returned\"; empty for none",
                      array_max_count="APP_EXC_CHARS"),
        PropDescriptor("dev", 13, PropType.BOOL, PropAccess.READ,
                      description="/apps/dev is present: files put there by hand are found before the installed bundle's, or run as the application when none is installed; a node left so in the field",
                      init_value=False),
        PropDescriptor("wrongNet", 14, PropType.BOOL, PropAccess.READ,
                      description="The application's app.json names the networks it supports, and this node's is not among them; the node runs it anyway",
                      init_value=False),
        PropDescriptor("wrRefused", 15, PropType.UINT32, PropAccess.READ,
                      description="The last gateway write the application refused (nodescale.dm.validate): the set's key in bits 31 to 24, the code in 23 to 16 (1 to 239 the application's, 253 its check failed, 254 it did not answer, 255 no application), a sequence number in 15 to 0 that moves on with each refusal; 0 for none since boot",
                      init_value=0),
        PropDescriptor("holdTry", 16, PropType.UINT16, PropAccess.READ,
                      description="Runs the safe hold has given a crash-looping application (err APP_ERR_CRASH_LOOP), one an hour; 0 once it runs 10 minutes, or after an install, `app restart` or a new `set`",
                      init_value=0),
        PropDescriptor("nvBudgetRefused", 17, PropType.UINT32, PropAccess.READ,
                      description="nodescale.nv writes the write budget refused since power-on (900 B of flash an hour, up to 8 KB; AppGuide 4.3): an application writing too often for the store's 20-year life; a reset keeps the count",
                      init_value=0),
    ],
)

# =============================================================================
#                              FRAGMENT
# =============================================================================

CORE_FRAGMENT = Fragment(
    pack="core",
    feature_sets=[NODE_FEATURE, PWR_FEATURE, TAGCTL_FEATURE, THRDNET_FEATURE, APP_FEATURE],
    global_enums=[ALARM_STATE_ENUM],
    spec=spec_beside(__file__, "spec/sets/core.spec.json"),
)
