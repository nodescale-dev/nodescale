# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Feature Encoder - Generic Feature Set Infrastructure for CBOR Communication

This module provides the generic infrastructure for defining feature sets and their
properties for CBOR communication between Gateway (Python) and IoT nodes (C firmware).

It provides:
- Property type and access enums
- Property and feature set descriptor dataclasses
- A FeatureRegistry class for lookup, validation, encoding/decoding and
  each set's schema blob

The C and MicroPython sources an image is built from are written from a
registry by feature_codegen.py, which the gateway never imports.

Application-specific feature definitions should be defined in a separate module
(e.g., features_desc.py) that uses this infrastructure.
"""

from dataclasses import dataclass, field
from typing import Dict, List, Optional, Any, Union, Tuple
from enum import IntEnum, IntFlag
import os
import sys

# The data model's authoring API: what a fragment, the generator (features_desc.py) and
# feature_codegen.py take from this module, by `from .feature_encoder import *` (or the
# top-level form). Other names are imported by name.
__all__ = [
    "BASE_SET_KEY",
    "CORE_PACK",
    "NV_LAYOUTS",
    "ChangeDetect",
    "Constant",
    "EnumDef",
    "EnumValue",
    "FeatureRegistry",
    "FeatureSet",
    "Fragment",
    "NotRegistrable",
    "NvLayout",
    "PropAccess",
    "PropDescriptor",
    "PropType",
    "Role",
    "spec_beside",
]

# -----------------------------------------------------------------------------
#                              Property Type System
# -----------------------------------------------------------------------------

class PropType(IntEnum):
    """Property data types (must match C enum prop_type_t)"""
    BOOL = 0
    UINT8 = 1
    UINT16 = 2
    UINT32 = 3
    INT32 = 4
    UINT64 = 5
    INT64 = 6
    FLOAT = 7
    FLOAT_ARRAY = 8
    UINT8_ARRAY = 9
    UINT64_ARRAY = 10
    BYTE_STRING = 11    # Native CBOR byte string (major 2). ~1 wire byte per
                        # data byte + small head — prefer over UINT8_ARRAY for
                        # blob-shaped payloads. Stored on firmware as a fixed
                        # uint8_t buffer (size = array_max_count) plus a
                        # uint16_t count field referenced via count_field.
    TEXT = 12           # Native CBOR text string (major 3), UTF-8. Stored on
                        # firmware as a NUL-terminated char buffer of
                        # array_max_count bytes, the NUL included; no
                        # count_field, so the buffer alone persists in NV.


class PropAccess(IntFlag):
    """Property access flags (must match C enum prop_access_t)"""
    READ = 0x01
    WRITE = 0x02
    RW = 0x03
    NV = 0x04       # Persist to NVM3 nonvolatile storage
    RW_NV = 0x07    # Convenience: RW | NV
    # VOLATILE marks props that are excluded from fget and from routine
    # differential get; firmware emits them only when the gateway explicitly
    # force-targets them via ondemand_targets. Use for heavy payloads (e.g.
    # trace byte_strings) or values too noisy for deadband-based
    # change detection. Combine with READ as PropAccess.READ_VOL.
    VOLATILE = 0x08
    READ_VOL = 0x09    # Convenience: READ | VOLATILE


class ChangeDetect(IntEnum):
    """Change detection modes (must match C enum change_detect_t)"""
    EXACT = 0
    DEADBAND_DEFAULT = 1  # 0.1 deadband
    DEADBAND_1_0 = 2      # 1.0 deadband (for temperatures)


# -----------------------------------------------------------------------------
#                              fget Payload Budget
# -----------------------------------------------------------------------------

# Worst-case byte budget for a single fget CoAP response payload. Must stay in
# lockstep with COAP_RPC_RESPONSE_BUFFER_SIZE in firmware/core/rpc_reply.h
# (firmware encodes the entire enabled-feature-set tree into that one buffer
# via QCBOR; overflow returns QCBOR_ERR_BUFFER_TOO_SMALL at runtime).
FGET_RESPONSE_BUDGET_BYTES = 1024

# Per-property worst-case value bytes, by PropType. Arrays handled separately
# because their size depends on resolved array_max_count.
#   BOOL    : CBOR major-7 simple-value           = 1 byte
#   UINT8   : major-0, arg in [24,255]            = 2 bytes
#   UINT16  : major-0, arg in [256,0xFFFF]        = 3 bytes
#   UINT32  : major-0, arg in [0x10000,0xFFFFFFFF]= 5 bytes
#   UINT64  : major-0, arg > 0xFFFFFFFF           = 9 bytes
#   INT32/INT64: neg-int head sizes mirror uint
#   FLOAT   : major-7 + tag 0xFA + 4 bytes        = 5 bytes  (firmware uses
#             QCBOREncode_AddFloat, single-precision; see data_model.c)
#
# BYTE_STRING is a native CBOR byte string (major type 2) and costs head(n) + n
# bytes for an n-byte payload. That's roughly half the wire footprint of the
# element-wise UINT8_ARRAY encoding (which spends 2 bytes per data byte in the
# worst case), so prefer BYTE_STRING for opaque blobs / packed binary payloads.
_PROP_VALUE_BYTES_SCALAR = {
    PropType.BOOL:   1,
    PropType.UINT8:  2,
    PropType.UINT16: 3,
    PropType.UINT32: 5,
    PropType.INT32:  5,
    PropType.UINT64: 9,
    PropType.INT64:  9,
    PropType.FLOAT:  5,
}

# Per-element worst-case bytes for array PropTypes (excluding array head).
# UINT8_ARRAY is element-wise (QCBOREncode_AddUInt64 per element in
# data_model.c:619, 711), not a CBOR byte-string — worst-case per element is
# 2 bytes (head 1 + arg 1 for values 24-255).
# BYTE_STRING is a single CBOR major-type-2 string: 1 byte per data byte +
# a length head that the shared _cbor_head_bytes already accounts for, so
# the "element" cost here is just the per-byte payload contribution.
_PROP_ARRAY_ELEMENT_BYTES = {
    PropType.FLOAT_ARRAY:  5,
    PropType.UINT8_ARRAY:  2,
    PropType.UINT64_ARRAY: 9,
    PropType.BYTE_STRING:  1,
    PropType.TEXT:         1,
}


def _cbor_head_bytes(value: int) -> int:
    """Return the number of bytes CBOR uses for the head of a value with the
    given argument (RFC 8949 section 3). Works for unsigned-int, neg-int,
    array length, map length, and byte/text-string length — all use the same
    argument-encoding table; only the major type differs.
    """
    if value < 0:
        raise ValueError(f"_cbor_head_bytes: negative argument {value}")
    if value <= 23:
        return 1
    if value <= 0xFF:
        return 2
    if value <= 0xFFFF:
        return 3
    if value <= 0xFFFFFFFF:
        return 5
    return 9


def _resolve_array_count(
    count: Union[int, str],
    fs_constants: List["Constant"],
    global_constants: List["Constant"],
) -> int:
    """Resolve a PropDescriptor.array_max_count to an int. Accepts an int
    literal or the name of a Constant (looked up first in the feature set's
    local constants, then in global constants). Raises ValueError if a name
    can't be resolved or the value isn't an int.
    """
    if isinstance(count, int):
        return count
    if isinstance(count, str):
        for src in (fs_constants, global_constants):
            for c in src:
                if c.name == count:
                    if not isinstance(c.value, int):
                        raise ValueError(
                            f"Constant '{count}' has non-int value {c.value!r}"
                        )
                    return c.value
        raise ValueError(f"Unresolved array_max_count constant '{count}'")
    raise ValueError(f"array_max_count must be int or str, got {type(count).__name__}")


# -----------------------------------------------------------------------------
#                              Constant Definition
# -----------------------------------------------------------------------------

@dataclass
class Constant:
    """Defines a symbolic constant for C code generation.
    
    Constants are emitted as #define statements in the generated header.
    They can be used in property definitions (e.g., array sizes, init values).
    """
    name: str                     # Constant name (e.g., "NODE_MAX_FEATURE_SETS")
    value: Union[int, float, str] # Constant value
    description: str = ""         # Optional description (becomes EOL comment)
    
    def to_c_define(self) -> str:
        """Generate C #define statement."""
        if isinstance(self.value, float):
            val_str = f"{self.value}f"
        elif isinstance(self.value, str):
            val_str = self.value  # Assumes already formatted (e.g., macro reference)
        elif self.value < 0:
            val_str = f"({self.value})"  # so `x-NAME` never reads as `x--20`
        else:
            val_str = str(self.value)
        
        if self.description:
            return f"#define {self.name:<30} {val_str:<10} // {self.description}"
        return f"#define {self.name} {val_str}"


@dataclass
class EnumValue:
    """A single value in an enumeration."""
    name: str
    value: int
    description: str = ""


@dataclass
class EnumDef:
    """Defines an enumeration type for C code generation."""
    name: str                     # Enum type name (e.g., "alarm_state_t")
    values: List[EnumValue]       # Enum values
    description: str = ""         # Description for the enum
    # Numbers held for values defined elsewhere (another branch, an existing
    # device), value -> why. No value here may take one; the codegen emits none.
    reserved: Dict[int, str] = field(default_factory=dict)

    def __post_init__(self) -> None:
        taken = {ev.value: ev.name for ev in self.values if ev.value in self.reserved}
        if taken:
            clash = ", ".join(f"{name} = {num} ({self.reserved[num]})" for num, name in taken.items())
            raise ValueError(f"{self.name}: reserved numbers used: {clash}")

    def to_c_enum(self) -> str:
        """Generate C typedef uint8_t + anonymous enum definition.

        Uses typedef uint8_t instead of typedef enum to guarantee 1-byte size
        on all platforms (ARM enums default to 4 bytes). The anonymous enum
        provides the named constants without affecting the type's size.
        """
        lines = []
        if self.description:
            lines.append(f"// {self.description}")
        lines.append(f"typedef uint8_t {self.name};")
        lines.append(f"enum {{")
        for ev in self.values:
            if ev.description:
                lines.append(f"    {ev.name} = {ev.value},  // {ev.description}")
            else:
                lines.append(f"    {ev.name} = {ev.value},")
        lines.append(f"}};")
        return "\n".join(lines)


# -----------------------------------------------------------------------------
#                              Property Descriptor
# -----------------------------------------------------------------------------

# Sentinel for "no init value specified" (distinct from None which could be valid)
_NO_INIT = object()


@dataclass
class PropDescriptor:
    """Describes a single property in a feature set.
    
    Attributes:
        name: Property name (used in CBOR string encoding for debug)
        key: Integer key for efficient CBOR encoding
        prop_type: Data type (PropType enum)
        access: Access flags (PropAccess enum)
        description: Human-readable description (becomes EOL comment in C struct)
        change_detect: Change detection mode for differential updates
        array_max_count: For arrays: maximum element count (can be int or constant name)
        count_field: For arrays: name of field holding current element count
        init_value: Default initialization value (None means type default)
        c_field_name: Field name in C struct (defaults to name if not set)
        c_type_override: Override the C type (e.g., "alarm_state_t" instead of uint32_t)
        app_only: Carried only by an application on the node, which registers
            its set from its bundle; no compiled image is built with it
            (build_image_registry), so no C firmware reports, accepts or
            stores a setting it does not act on
    """
    name: str
    key: int
    prop_type: PropType
    access: PropAccess
    description: str = ""
    change_detect: ChangeDetect = ChangeDetect.EXACT
    array_max_count: Union[int, str] = 0  # Can be int or constant name string
    count_field: Optional[str] = None
    init_value: Any = _NO_INIT
    c_field_name: str = ""
    c_type_override: Optional[str] = None
    app_only: bool = False

    def __post_init__(self):
        if not self.c_field_name:
            self.c_field_name = self.name
    
    def get_c_type(self) -> str:
        """Get the C type string for this property."""
        if self.c_type_override:
            return self.c_type_override
        type_map = {
            PropType.BOOL: "bool",
            PropType.UINT8: "uint8_t",
            PropType.UINT16: "uint16_t",
            PropType.UINT32: "uint32_t",
            PropType.INT32: "int32_t",
            PropType.UINT64: "uint64_t",
            PropType.INT64: "int64_t",
            PropType.FLOAT: "float",
            PropType.FLOAT_ARRAY: "float",
            PropType.UINT8_ARRAY: "uint8_t",
            PropType.UINT64_ARRAY: "uint64_t",
            PropType.BYTE_STRING: "uint8_t",
            PropType.TEXT: "char",
        }
        return type_map[self.prop_type]
    
    def get_default_init_value(self) -> str:
        """Get the default initialization value as C code."""
        if self.init_value is not _NO_INIT:
            return self._format_init_value(self.init_value)
        
        # Type-based defaults
        defaults = {
            PropType.BOOL: "false",
            PropType.UINT8: "0",
            PropType.UINT16: "0",
            PropType.UINT32: "0",
            PropType.INT32: "0",
            PropType.UINT64: "0",
            PropType.INT64: "0",
            PropType.FLOAT: "0.0f",
            PropType.FLOAT_ARRAY: None,  # Arrays handled specially
            PropType.UINT8_ARRAY: None,  # Arrays handled specially
            PropType.UINT64_ARRAY: None,  # Arrays handled specially
            PropType.BYTE_STRING: None,  # Buffer handled specially (zeroed)
            PropType.TEXT: None,  # Buffer handled specially (empty string)
        }
        return defaults.get(self.prop_type, "0")
    
    def _format_init_value(self, value: Any) -> str:
        """Format an init value as C code."""
        if value is None:
            return "0"
        if isinstance(value, bool):
            return "true" if value else "false"
        if isinstance(value, float):
            if value != value:  # NaN check
                return "NAN"
            return f"{value}f"
        if isinstance(value, str):
            return value  # Assume it's already valid C (constant name, macro, etc.)
        return str(value)

    def worst_case_cbor_value_bytes(
        self,
        fs_constants: List["Constant"],
        global_constants: List["Constant"],
    ) -> int:
        """Worst-case bytes for the CBOR-encoded value of this property
        (excluding the property's map key). For arrays, assumes the array is
        full (count == array_max_count) and every element takes its maximum
        encoded size for its type.
        """
        scalar = _PROP_VALUE_BYTES_SCALAR.get(self.prop_type)
        if scalar is not None:
            return scalar
        elem = _PROP_ARRAY_ELEMENT_BYTES.get(self.prop_type)
        if elem is not None:
            n = _resolve_array_count(self.array_max_count, fs_constants, global_constants)
            return _cbor_head_bytes(n) + n * elem
        raise ValueError(f"Unsized prop_type {self.prop_type!r} for '{self.name}'")

    def worst_case_cbor_bytes(
        self,
        fs_constants: List["Constant"],
        global_constants: List["Constant"],
    ) -> int:
        """Worst-case bytes for this property as a (key, value) entry inside
        the feature set's inner CBOR map: head(key) + value bytes.
        """
        return _cbor_head_bytes(self.key) + self.worst_case_cbor_value_bytes(
            fs_constants, global_constants
        )


@dataclass
class FeatureSet:
    """Describes a complete feature set (e.g., node, envsns).

    Attributes:
        name: Feature set name (used as prefix for C identifiers)
        key: Integer key for the feature set in CBOR encoding
        properties: List of property descriptors
        description: Human-readable description (becomes header comment for struct)
        constants: Constants specific to this feature set
        enums: Enum types specific to this feature set
        c_struct_name: Name of C struct (defaults to {name}_properties_t)
        include_in_features_mask: Whether to include in CFG_FEATURE_SETS options
        always_on: If True, this feature set must be enabled in every valid mask
        requires: Names of feature sets that must also be enabled when this one is
        conflicts: Names of feature sets that cannot coexist with this one
        retired_keys: Tombstones -- property keys this set once used, mapped to
            the name they had. A retired key can still arrive from an older
            image, so it is never handed to a new property; validate() fails
            generation if one is.
        opt_in: Carried only by a device image that names it (in --sets or
            through its role). The whole-model image -- what --generate emits
            with no selection, which an image that names no sets builds --
            leaves it out, so adding such a set never changes an image that
            does not name it. The gateway's registry always holds it: a node that
            carries it is decoded like any other.
    """
    name: str
    key: int
    properties: List[PropDescriptor]
    description: str = ""
    constants: List[Constant] = field(default_factory=list)
    enums: List[EnumDef] = field(default_factory=list)
    c_struct_name: str = ""
    include_in_features_mask: bool = True
    always_on: bool = False
    requires: List[str] = field(default_factory=list)
    conflicts: List[str] = field(default_factory=list)
    retired_keys: Dict[int, str] = field(default_factory=dict)
    opt_in: bool = False

    # These are built in __post_init__
    _by_name: Dict[str, PropDescriptor] = field(default_factory=dict, init=False, repr=False)
    _by_key: Dict[int, PropDescriptor] = field(default_factory=dict, init=False, repr=False)
    
    def __post_init__(self):
        if not self.c_struct_name:
            self.c_struct_name = f"{self.name}_properties_t"
        # Build lookup dicts
        self._by_name = {p.name: p for p in self.properties}
        self._by_key = {p.key: p for p in self.properties}
    
    def get_prop_by_name(self, name: str) -> Optional[PropDescriptor]:
        return self._by_name.get(name)

    def get_prop_by_key(self, key: int) -> Optional[PropDescriptor]:
        return self._by_key.get(key)

    def worst_case_cbor_bytes(
        self,
        global_constants: List["Constant"],
        include_volatile: bool = True,
    ) -> int:
        """Worst-case bytes for this feature set's inner CBOR map (just the
        map containing its properties — does not include the outer root map
        head or the feature-set key entry; see FeatureRegistry for that).

        Set include_volatile=False to size the fget payload only — VOLATILE
        props are excluded by the firmware encoder so they don't contribute
        to the fget budget.
        """
        props = [
            p for p in self.properties
            if include_volatile or not (p.access & PropAccess.VOLATILE)
        ]
        total = _cbor_head_bytes(len(props))  # map header
        for prop in props:
            total += prop.worst_case_cbor_bytes(self.constants, global_constants)
        return total


@dataclass
class Role:
    """A named preset of feature sets — a device 'role' (e.g., envnode).

    Roles are convenience aliases for common feature-set combinations. They
    are codegen'd into the C runtime so the CLI and gateway can resolve a
    role name to a mask (see features_find_role()). Always-on features are
    OR'd into the resulting mask automatically; the registry validates each
    role against requires/conflicts at codegen time.
    """
    name: str
    features: List[str]
    description: str = ""
    # A preset names a feature mix for the firmware CLI (`features set <name>`)
    # and nothing more. A capability role is also a classification a gateway
    # reports on every device, so a role whose sets all belong to another role
    # must be a preset: as a capability role it would subtract those sets out
    # of the other role's discriminators and add a key to every role map.
    preset_only: bool = False


@dataclass
class Fragment:
    """One pack's contribution to the data model.

    A data model is assembled from fragments -- the core platform, each product
    pack, the demo sets -- so a pack's sets, roles and shared definitions can
    be left out of a build by leaving its fragment out. Identity never depends
    on which fragments are present: keys are global, and so are enable-mask
    positions (assigned by the assembler, not by list order).

    Attributes:
        pack: Owning pack name (matches the allocation lock's ``pack`` column)
        feature_sets: The pack's feature sets
        global_constants: Constants the pack contributes to the global section
        global_enums: Enums the pack contributes to the global section
        roles: Role presets naming the pack's sets (may also name core sets)
        retired_feature_sets: Tombstones for the pack's retired set keys
        spec: Path of a spec v1 document (``spec/spec_v1.py``) giving the
            display hints of the pack's sets: label, unit, range, enum labels,
            kind and the alarm block, keyed by property key. A set's units and
            ranges live here, never in property description text. None when
            the pack declares no hints. Build it with ``spec_beside``, so it
            points at the real file wherever the fragment is imported from.
        positions: The enable-mask bit of each of the pack's sets that has
            one (``node.featureMask``). Only a bit the assembler reserves for
            other packs (``features_desc.RESERVED_PACK_POSITIONS``) may be
            claimed, each by one set; an application pack's new set takes none.
    """
    pack: str
    feature_sets: List[FeatureSet]
    global_constants: List[Constant] = field(default_factory=list)
    global_enums: List[EnumDef] = field(default_factory=list)
    roles: List[Role] = field(default_factory=list)
    retired_feature_sets: Dict[int, str] = field(default_factory=dict)
    spec: Optional[str] = None
    positions: Dict[str, int] = field(default_factory=dict)


def spec_beside(module_file: str, relative: str) -> str:
    """The absolute path of ``relative``, taken from the folder that really holds ``module_file``.

    A fragment module is often imported through a symbolic link (the gateway's
    ``src/mesh/`` links to these files); resolving the link first keeps the
    spec path pointing at the file beside the fragment's real copy.
    """
    return os.path.join(os.path.dirname(os.path.realpath(module_file)), relative)


@dataclass(frozen=True)
class NvLayout:
    """How one device image lays out its NVM3 keys (see the firmware's nv_mgr.h).

    The NV manager stores a persisted property under
    ``(feature_key << 8) | prop_key`` and keeps its own records (battery SoC,
    network name, feature mask, ...) from ``user_key_min`` up, inside the
    0x00000-0x0FFFF NVM3 user region. Every feature key a layout persists must
    therefore sit below ``user_key_min``; a set keyed beyond ``max_feature_key``
    is not persisted.

    Attributes:
        name: Layout name, as passed to ``features_desc.py --nv-layout``
        max_feature_key: Highest feature-set key whose NV properties persist
        max_prop_key: Highest property key that persists
        user_key_min: First NVM3 key of the image's own (non-property) records
    """
    name: str
    max_feature_key: int
    max_prop_key: int
    user_key_min: int

    @staticmethod
    def nv_key(feature_key: int, prop_key: int) -> int:
        return (feature_key << 8) | prop_key


# The layouts an image may be generated with. None may ever change: an NV key
# already written to a device's flash has to mean the same thing after a
# firmware update. A new layout gets a new name.
NV_LAYOUTS: Dict[str, NvLayout] = {
    # The node core's layout: feature keys 0-0xEF (NV keys 0x0000-0xEF3F), user
    # records from 0xF000, so the demo range (64-95) and every other allocated
    # range persists without touching them.
    "extended": NvLayout("extended", max_feature_key=0xEF, max_prop_key=63, user_key_min=0x0F000),
}


class NotRegistrable(ValueError):
    """A set the node core cannot register at run time, and why."""


class UnresolvedInit(NotRegistrable):
    """A property's init value is a symbol only the C image defines."""


# -----------------------------------------------------------------------------
#                              Feature Registry
# -----------------------------------------------------------------------------

# The framework's pack: its sets' keys are read on every node (TheoryOfOps.md 5.3).
CORE_PACK = "core"

# The key of the core's base set, which every node carries: its featureMask
# and featSets declare the sets the node has enabled, so the generated C fills
# them. The generator finds the set by this key.
BASE_SET_KEY = 1


class FeatureRegistry:
    """Registry for feature sets with encoding/decoding.
    
    This class holds the feature set definitions and provides methods for:
    - Looking up properties by name or key
    - Encoding messages from string keys to integer keys
    - Decoding messages from integer keys to string keys
    - Writing a set's schema blob (schema_blob)

    The C and MicroPython sources are FeatureCodegen's (feature_codegen.py).
    """
    
    def __init__(self, feature_sets: List[FeatureSet],
                 global_constants: List[Constant] = None,
                 global_enums: List[EnumDef] = None,
                 external_includes: List[str] = None,
                 roles: List[Role] = None,
                 positions: Optional[Dict[str, int]] = None,
                 retired_feature_sets: Optional[Dict[int, str]] = None,
                 nv_layout: Optional[NvLayout] = None,
                 compiled: Optional[List[str]] = None,
                 packs: Optional[Dict[str, str]] = None):
        """Initialize the registry with feature sets and global definitions.

        Args:
            feature_sets: List of FeatureSet objects to register, in ascending
                position order
            global_constants: Constants shared across all feature sets
            global_enums: Enum types shared across all feature sets
            external_includes: Additional #include files for features.c
            roles: Named feature-set presets exposed via the C runtime
            positions: Feature-set name -> enable-mask bit. A set's bit is
                part of its wire identity (``node.featureMask`` bit N means
                the set at position N on every image), so an image that
                carries only some sets keeps each one's bit and leaves gaps.
                Defaults to the list index, i.e. a dense layout.
            retired_feature_sets: Tombstones -- feature-set keys once in use,
                mapped to the set's former name. Never reallocated.
            nv_layout: The image's NVM3 key layout. Emitted into features.h as
                FEATURES_NV_* (which the firmware's nv_mgr.h takes) and checked
                against every NV property. None emits nothing and checks
                nothing, for an image whose NV manager is its own (the
                runtime's nv_mgr.h requires a layout).
            compiled: The sets the C image compiles in, by name, when the
                image also registers sets at run time (the node core,
                TheoryOfOps.md 5.3): node.featSets is then left for the
                engine to fill with the sets present. Any set the registry
                holds beyond these is a runtime set, given identity (key,
                enable bit, mask rules) in C but no storage. None compiles
                every set and registers none.
            packs: Feature-set name -> its pack. A set key is unique within
                the core and one pack, not across packs (TheoryOfOps.md 5.3): a node
                reports its pack (app.pack), and set_for_key() reads its keys
                in that pack's namespace beside the core's. None puts every
                set in the core's.
        """
        self.feature_sets = feature_sets
        self.features: Dict[str, FeatureSet] = {fs.name: fs for fs in feature_sets}
        self.packs: Dict[str, str] = {fs.name: (packs or {}).get(fs.name, CORE_PACK) for fs in feature_sets}
        # Per namespace: the core's sets, and each pack's.
        self._by_pack: Dict[str, Dict[int, FeatureSet]] = {}
        for fs in feature_sets:
            self._by_pack.setdefault(self.packs[fs.name], {})[fs.key] = fs
        # Keys no two packs share: every key this repository allocated, read
        # for a node that names no pack (firmware without packs, or a bundle
        # built before packs).
        holders: Dict[int, List[FeatureSet]] = {}
        for fs in feature_sets:
            holders.setdefault(fs.key, []).append(fs)
        self.features_by_key: Dict[int, FeatureSet] = {k: v[0] for k, v in holders.items() if len(v) == 1}
        self.global_constants = global_constants or []
        self.global_enums = global_enums or []
        self.external_includes = external_includes or []
        self.roles: List[Role] = roles or []
        if positions is None:
            positions = {fs.name: i for i, fs in enumerate(feature_sets)}
        self.positions: Dict[str, int] = dict(positions)
        self.retired_feature_sets: Dict[int, str] = dict(retired_feature_sets or {})
        self.nv_layout = nv_layout
        # The image registers sets at run time: an application's sets, which
        # the image need not know (data_model.c).
        self.registers = compiled is not None
        if compiled is None:
            self.compiled_sets: List[FeatureSet] = list(feature_sets)
        else:
            unknown = [n for n in compiled if n not in self.features]
            if unknown:
                raise ValueError(f"compiled set(s) not in the registry: {', '.join(unknown)}")
            self.compiled_sets = [fs for fs in feature_sets if fs.name in compiled]

    @property
    def runtime_sets(self) -> List[FeatureSet]:
        """Sets an application registers at run time: identity only in C."""
        compiled = {fs.name for fs in self.compiled_sets}
        return [fs for fs in self.feature_sets if fs.name not in compiled]

    @property
    def is_dense(self) -> bool:
        """True when every set's bit equals its array index (0..n-1).

        A dense image's bits are its array ids, so its C takes each set's bit
        as 1 << id, with no table of bits. An image that carries only some sets, as a
        per-device image does, is sparse: its ids stay dense (they index
        arrays) while its bits keep their global positions.
        """
        return not self.registers and all(
            self.positions.get(fs.name) == i for i, fs in enumerate(self.feature_sets)
        )

    def pack_of(self, name: str) -> str:
        """The pack a feature set belongs to."""
        return self.packs[name]

    def set_for_key(self, key: int, pack: Optional[str] = None) -> Optional[FeatureSet]:
        """The set a node's key names: the core's, else its pack's.

        A key is unique within the core and one pack (TheoryOfOps.md 5.3). A node that
        names no pack (``None`` or ``""``) reads the keys no two packs share.
        A pack this registry does not carry finds only the core's sets.
        """
        core = self._by_pack.get(CORE_PACK, {}).get(key)
        if core is not None:
            return core
        if pack:
            return self._by_pack.get(pack, {}).get(key)
        return self.features_by_key.get(key)

    def has_position(self, name: str) -> bool:
        """Whether a feature set has an enable-mask position (an application
        pack's new set has none)."""
        return name in self.positions

    def position(self, name: str) -> int:
        """The enable-mask bit position of a feature set."""
        if name not in self.features:
            raise KeyError(f"Unknown feature set: {name}")
        return self.positions[name]
    
    # -------------------------------------------------------------------------
    #                              Validation
    # -------------------------------------------------------------------------
    
    def validate(self) -> Tuple[List[str], List[str]]:
        """Validate the feature definitions.
        
        Returns:
            Tuple of (errors, warnings) lists
        """
        errors = []
        warnings = []

        # Validate enum sizes (all enums use typedef uint8_t, max 256 values)
        all_enum_defs = list(self.global_enums)
        for fs in self.feature_sets:
            all_enum_defs.extend(fs.enums)
        for enum_def in all_enum_defs:
            if len(enum_def.values) > 256:
                errors.append(
                    f"Enum '{enum_def.name}' has {len(enum_def.values)} values, "
                    f"max is 256 (underlying type is uint8_t)"
                )

        # Check for duplicate feature set keys: a key is unique within the
        # core and one pack, and no pack's set takes a core key (TheoryOfOps.md 5.3).
        seen_fs_keys: Dict[Tuple[str, int], str] = {}
        core_keys = {fs.key: fs.name for fs in self.feature_sets if self.packs[fs.name] == CORE_PACK}
        seen_names: set = set()
        for fs in self.feature_sets:
            pack = self.packs[fs.name]
            if (pack, fs.key) in seen_fs_keys:
                errors.append(
                    f"Duplicate feature set key {fs.key}: "
                    f"'{fs.name}' conflicts with '{seen_fs_keys[(pack, fs.key)]}'"
                )
            elif pack != CORE_PACK and fs.key in core_keys:
                errors.append(
                    f"Duplicate feature set key {fs.key}: '{fs.name}' ({pack} pack) "
                    f"takes the core's '{core_keys[fs.key]}' key"
                )
            seen_fs_keys[(pack, fs.key)] = fs.name
            if fs.name in seen_names:
                errors.append(f"Duplicate feature set name '{fs.name}': names are unique across every pack")
            seen_names.add(fs.name)
            if fs.opt_in and fs.always_on:
                errors.append(
                    f"[{fs.name}] is both opt_in and always_on; every image carries an "
                    "always-on set, so it cannot be left to the images that name it"
                )
            if fs.key in self.retired_feature_sets:
                errors.append(
                    f"[{fs.name}] reuses RETIRED feature-set key {fs.key} "
                    f"(formerly '{self.retired_feature_sets[fs.key]}'); retired keys are never reallocated"
                )

        # Check enable-mask positions: one per set, unique, inside the uint32
        # mask, and ascending with the list (ids and bits then order alike).
        seen_positions: Dict[int, str] = {}
        previous = -1
        for fs in self.feature_sets:
            pos = self.positions.get(fs.name)
            if pos is None:
                if self.packs[fs.name] == CORE_PACK:
                    errors.append(f"[{fs.name}] has no enable-mask position (a core set needs one)")
                continue
            if not 0 <= pos < 32:
                errors.append(f"[{fs.name}] position {pos} is outside the uint32 enable mask (0-31)")
            if pos in seen_positions:
                errors.append(
                    f"Duplicate enable-mask position {pos}: "
                    f"'{fs.name}' conflicts with '{seen_positions[pos]}'"
                )
            seen_positions[pos] = fs.name
            if pos <= previous:
                errors.append(f"[{fs.name}] position {pos} is out of order: sets must be listed by position")
            previous = max(previous, pos)
        for name in self.positions:
            if name not in self.features:
                errors.append(f"Position given for unknown feature set '{name}'")
        if errors:
            # Mask helpers below index positions; stop before they raise.
            return errors, warnings

        # Check the image's NV layout can hold its persisted properties
        if self.nv_layout is not None:
            layout = self.nv_layout
            if layout.nv_key(layout.max_feature_key, layout.max_prop_key) >= layout.user_key_min:
                errors.append(
                    f"NV layout '{layout.name}': feature key {layout.max_feature_key} / prop key "
                    f"{layout.max_prop_key} reach its user region at 0x{layout.user_key_min:05X}"
                )
            for fs in self.feature_sets:
                nv_props = [p for p in fs.properties if p.access & PropAccess.NV]
                if not nv_props:
                    continue
                if fs.key > layout.max_feature_key:
                    errors.append(
                        f"[{fs.name}] key {fs.key} (0x{fs.key:02X}) is beyond NV layout '{layout.name}' "
                        f"(feature keys 0-{layout.max_feature_key}): its NV properties are not persisted"
                    )
                    continue
                for prop in nv_props:
                    if prop.key > layout.max_prop_key:
                        errors.append(
                            f"[{fs.name}.{prop.name}] key {prop.key} is beyond NV layout '{layout.name}' "
                            f"(prop keys 0-{layout.max_prop_key}): not persisted"
                        )

        # Check requires/conflicts reference known feature sets
        all_names = {fs.name for fs in self.feature_sets}
        for fs in self.feature_sets:
            for req in fs.requires:
                if req not in all_names:
                    errors.append(
                        f"[{fs.name}] requires unknown feature set '{req}'"
                    )
                if req == fs.name:
                    errors.append(f"[{fs.name}] cannot require itself")
            for conf in fs.conflicts:
                if conf not in all_names:
                    errors.append(
                        f"[{fs.name}] conflicts with unknown feature set '{conf}'"
                    )
                if conf == fs.name:
                    errors.append(f"[{fs.name}] cannot conflict with itself")

        # Check roles
        seen_role_names = set()
        for role in self.roles:
            if role.name in seen_role_names:
                errors.append(f"Duplicate role name '{role.name}'")
            seen_role_names.add(role.name)
            unknown = [f for f in role.features if f not in all_names]
            if unknown:
                errors.append(
                    f"Role '{role.name}' references unknown feature set(s): {','.join(unknown)}"
                )
                continue
            mask = self.always_on_mask()
            for fname in role.features:
                mask |= self.feature_bit(fname)
            ok, reason = self.validate_mask(mask)
            if not ok:
                errors.append(f"Role '{role.name}' produces invalid mask: {reason}")
        
        # Check each feature set
        for fs in self.feature_sets:
            # Check property count (changed_mask in data_model.c is uint64_t)
            if len(fs.properties) > 64:
                errors.append(
                    f"[{fs.name}] Feature set has {len(fs.properties)} properties, "
                    f"max is 64 (data model uses uint64_t bitmask for change tracking)"
                )

            # Check for duplicate property keys within feature set
            seen_prop_keys = {}
            seen_prop_names = {}
            
            for prop in fs.properties:
                if prop.key in seen_prop_keys:
                    errors.append(
                        f"[{fs.name}] Duplicate property key {prop.key}: "
                        f"'{prop.name}' conflicts with '{seen_prop_keys[prop.key]}'"
                    )
                seen_prop_keys[prop.key] = prop.name
                if prop.key in fs.retired_keys:
                    errors.append(
                        f"[{fs.name}] Property '{prop.name}' reuses RETIRED key {prop.key} "
                        f"(formerly '{fs.retired_keys[prop.key]}'); retired keys are never reused"
                    )
                
                if prop.c_field_name in seen_prop_names:
                    errors.append(
                        f"[{fs.name}] Duplicate C field name '{prop.c_field_name}': "
                        f"'{prop.name}' conflicts with '{seen_prop_names[prop.c_field_name]}'"
                    )
                seen_prop_names[prop.c_field_name] = prop.name
                
                # Warn if no description
                if not prop.description:
                    warnings.append(
                        f"[{fs.name}] Property '{prop.name}' has no description"
                    )
                
                # Check init_value type matches prop_type
                if prop.init_value is not _NO_INIT and prop.init_value is not None:
                    iv = prop.init_value
                    pt = prop.prop_type
                    # String init values are C constants/macros — always allowed
                    if not isinstance(iv, str):
                        if pt == PropType.BOOL:
                            if not isinstance(iv, bool):
                                errors.append(
                                    f"[{fs.name}] Property '{prop.name}': init_value {iv!r} "
                                    f"is {type(iv).__name__}, expected bool (or str for C constant)"
                                )
                        elif pt in (PropType.UINT8, PropType.UINT16, PropType.UINT32,
                                    PropType.INT32, PropType.UINT64, PropType.INT64):
                            # bool is a subclass of int in Python, reject it for integer types
                            if isinstance(iv, bool) or not isinstance(iv, int):
                                errors.append(
                                    f"[{fs.name}] Property '{prop.name}': init_value {iv!r} "
                                    f"is {type(iv).__name__}, expected int (or str for C constant)"
                                )
                        elif pt in (PropType.FLOAT, PropType.FLOAT_ARRAY):
                            if isinstance(iv, bool) or not isinstance(iv, (int, float)):
                                errors.append(
                                    f"[{fs.name}] Property '{prop.name}': init_value {iv!r} "
                                    f"is {type(iv).__name__}, expected int or float (or str for C constant)"
                                )
                        elif pt in (PropType.UINT8_ARRAY, PropType.UINT64_ARRAY):
                            if isinstance(iv, bool) or not isinstance(iv, int):
                                errors.append(
                                    f"[{fs.name}] Property '{prop.name}': init_value {iv!r} "
                                    f"is {type(iv).__name__}, expected int (or str for C constant)"
                                )
                        elif pt == PropType.TEXT:
                            errors.append(
                                f"[{fs.name}] Property '{prop.name}': a TEXT property starts empty; "
                                f"init_value is not supported"
                            )
                        elif pt == PropType.BYTE_STRING:
                            if isinstance(iv, bool) or not isinstance(iv, int):
                                errors.append(
                                    f"[{fs.name}] Property '{prop.name}': init_value {iv!r} "
                                    f"is {type(iv).__name__}, expected int per-byte fill "
                                    f"(or str for C constant)"
                                )

                # Check c_type_override referencing an EnumDef must use UINT8
                if prop.c_type_override:
                    all_enums = {e.name: e for e in (self.global_enums + fs.enums)}
                    enum_def = all_enums.get(prop.c_type_override)
                    if enum_def and prop.prop_type != PropType.UINT8:
                        errors.append(
                            f"[{fs.name}] Property '{prop.name}': c_type_override='{prop.c_type_override}' "
                            f"is an EnumDef (uint8_t) but PropType is {prop.prop_type.name}, must be UINT8"
                        )

                # Check array configuration
                if prop.prop_type in (
                    PropType.FLOAT_ARRAY,
                    PropType.UINT8_ARRAY,
                    PropType.UINT64_ARRAY,
                    PropType.BYTE_STRING,
                ):
                    if not prop.array_max_count:
                        errors.append(
                            f"[{fs.name}] Array property '{prop.name}' missing array_max_count"
                        )
                    if not prop.count_field:
                        warnings.append(
                            f"[{fs.name}] Array property '{prop.name}' has no count_field"
                        )
                if prop.prop_type == PropType.TEXT:
                    if not prop.array_max_count:
                        errors.append(
                            f"[{fs.name}] TEXT property '{prop.name}' missing array_max_count "
                            f"(its buffer, the NUL included)"
                        )
                    if prop.count_field:
                        errors.append(
                            f"[{fs.name}] TEXT property '{prop.name}' takes no count_field: "
                            f"its length is where the NUL is"
                        )

        return errors, warnings

    # -------------------------------------------------------------------------
    #                       fget Payload Size Estimation
    # -------------------------------------------------------------------------
    # The firmware encodes an fget response as a single CBOR root map keyed by
    # feature-set integer key, each value being that feature set's inner map
    # (see build_fget_reply_internal in firmware/core/data_model.c). Worst-case sizing must
    # mirror exactly what QCBOR emits: definite-length maps/arrays, single-
    # precision floats, element-wise uint8 array encoding.

    def _enabled_feature_sets_for_role(self, role_name: str) -> List[FeatureSet]:
        """Return the list of FeatureSets enabled for a role, in registry
        order (matches the encoding order in data_model_build_fget_reply).
        """
        for r in self.roles:
            if r.name == role_name:
                role = r
                break
        else:
            raise KeyError(f"Unknown role: {role_name}")
        enabled_names = {fs.name for fs in self.feature_sets if fs.always_on}
        enabled_names.update(role.features)
        return [fs for fs in self.feature_sets if fs.name in enabled_names]

    def worst_case_role_bytes(
        self,
        role_name: str,
        budget: Optional[int] = None,
    ) -> Dict[str, Any]:
        if budget is None:
            budget = FGET_RESPONSE_BUDGET_BYTES
        """Compute the worst-case fget payload size for a role.

        Returns a dict with per-FS breakdown, root-map overhead, total, budget
        and over_by (max(0, total-budget)).
        """
        enabled = self._enabled_feature_sets_for_role(role_name)
        # Role fget budget excludes VOLATILE props — firmware encoder skips
        # them in fget responses (gateway force-fetches via ondemand_targets).
        per_fs = {
            fs.name: fs.worst_case_cbor_bytes(self.global_constants, include_volatile=False)
            for fs in enabled
        }
        # Root-map overhead: head over N entries + per-FS key head
        root_overhead = _cbor_head_bytes(len(enabled)) + sum(
            _cbor_head_bytes(fs.key) for fs in enabled
        )
        total = root_overhead + sum(per_fs.values())
        always_on = [fs.name for fs in enabled if fs.always_on]
        role_feats = [fs.name for fs in enabled if not fs.always_on]
        return {
            "role": role_name,
            "always_on": always_on,
            "role_features": role_feats,
            "per_fs_bytes": per_fs,
            "root_overhead_bytes": root_overhead,
            "total_bytes": total,
            "budget_bytes": budget,
            "over_by": max(0, total - budget),
        }

    def worst_case_all_roles(
        self,
        budget: Optional[int] = None,
    ) -> List[Dict[str, Any]]:
        """Compute worst-case fget payload size for every role."""
        if budget is None:
            budget = FGET_RESPONSE_BUDGET_BYTES
        return [self.worst_case_role_bytes(r.name, budget) for r in self.roles]

    def validate_sizes(
        self,
        budget: Optional[int] = None,
        near_fraction: float = 0.9,
    ) -> Tuple[List[str], List[str]]:
        """Validate that every role's worst-case fget payload fits the budget.

        Returns (errors, warnings). Errors fire when a role exceeds the budget.
        Warnings fire when a role is at or above near_fraction of the budget
        (default 90%) — a runway signal so we see problems coming.
        """
        if budget is None:
            budget = FGET_RESPONSE_BUDGET_BYTES
        errors: List[str] = []
        warnings: List[str] = []

        # Surface unresolved array_max_count constants as clean errors rather
        # than letting them raise.
        for fs in self.feature_sets:
            for prop in fs.properties:
                if prop.prop_type in _PROP_ARRAY_ELEMENT_BYTES:
                    try:
                        _resolve_array_count(
                            prop.array_max_count, fs.constants, self.global_constants
                        )
                    except ValueError as e:
                        errors.append(f"[{fs.name}.{prop.name}] {e}")

        if errors:
            return errors, warnings

        for role in self.roles:
            info = self.worst_case_role_bytes(role.name, budget)
            top_fs = sorted(
                info["per_fs_bytes"].items(), key=lambda kv: -kv[1]
            )
            breakdown = ", ".join(f"{n}={b}" for n, b in top_fs)
            if info["over_by"] > 0:
                errors.append(
                    f"Role '{role.name}' fget worst-case payload is "
                    f"{info['total_bytes']} B, exceeds budget {budget} B by "
                    f"{info['over_by']} B (per-FS: {breakdown})"
                )
            elif info["total_bytes"] >= int(budget * near_fraction):
                pct = 100 * info["total_bytes"] / budget
                warnings.append(
                    f"Role '{role.name}' fget worst-case payload is "
                    f"{info['total_bytes']} B / {budget} B ({pct:.0f}%) — "
                    f"near budget (per-FS: {breakdown})"
                )
        return errors, warnings

    def print_sizes(
        self,
        file=sys.stderr,
        budget: Optional[int] = None,
    ):
        """Print the worst-case CBOR sizing report: per feature set and per role."""
        if budget is None:
            budget = FGET_RESPONSE_BUDGET_BYTES
        print(f"\n{'='*60}", file=file)
        print(f"  Worst-case CBOR fget Payload Sizing  (budget {budget} B)", file=file)
        print(f"{'='*60}", file=file)

        print(f"\n  Feature Set Sizes (inner CBOR map, full arrays):", file=file)
        rows = []
        for fs in self.feature_sets:
            try:
                size = fs.worst_case_cbor_bytes(self.global_constants)
            except ValueError as e:
                print(f"    {fs.name:<12} ??? ({e})", file=file)
                continue
            rows.append((fs.name, len(fs.properties), size))
        rows.sort(key=lambda r: -r[2])
        for name, n_props, size in rows:
            print(f"    {name:<12} {size:>5} B   ({n_props:>2} props)", file=file)

        print(f"\n  Role Worst-Case fget Payload:", file=file)
        for role in self.roles:
            info = self.worst_case_role_bytes(role.name, budget)
            total = info["total_bytes"]
            pct = 100 * total / budget if budget else 0
            if info["over_by"] > 0:
                tag = f"[ OVER by {info['over_by']:>3} B ]"
            elif total >= int(budget * 0.9):
                tag = f"[ NEAR, {pct:>3.0f}% ]"
            else:
                tag = f"[ OK,   {pct:>3.0f}% ]"
            members = "+".join(info["always_on"] + info["role_features"])
            print(f"    {role.name:<12} {total:>5} B   {tag}   {members}", file=file)
        print(f"{'='*60}\n", file=file)

    # -------------------------------------------------------------------------
    #                              Lookup API
    # -------------------------------------------------------------------------
    
    def get_key(self, feature_name: str, prop_name: str) -> int:
        """Get the integer CBOR key for a property."""
        fs = self.features.get(feature_name)
        if fs is None:
            raise KeyError(f"Unknown feature set: {feature_name}")
        prop = fs.get_prop_by_name(prop_name)
        if prop is None:
            raise KeyError(f"Unknown property '{prop_name}' in feature set '{feature_name}'")
        return prop.key
    
    def get_name(self, feature_name: str, prop_key: int) -> str:
        """Get the property name from its integer key."""
        fs = self.features.get(feature_name)
        if fs is None:
            raise KeyError(f"Unknown feature set: {feature_name}")
        prop = fs.get_prop_by_key(prop_key)
        if prop is None:
            raise KeyError(f"Unknown property key {prop_key} in feature set '{feature_name}'")
        return prop.name
    
    def get_feature_key(self, feature_name: str) -> int:
        """Get the integer CBOR key for a feature set."""
        fs = self.features.get(feature_name)
        if fs is None:
            raise KeyError(f"Unknown feature set: {feature_name}")
        return fs.key
    
    def get_feature_name(self, feature_key: int, pack: Optional[str] = None) -> str:
        """Get the feature set name from its integer key, in @p pack's namespace."""
        fs = self.set_for_key(feature_key, pack)
        if fs is None:
            raise KeyError(f"Unknown feature set key: {feature_key}")
        return fs.name
    
    def encode_with_int_keys(self, feature_name: str, props: Dict[str, Any]) -> Dict[int, Any]:
        """Convert a dict with string property names to integer keys."""
        return {self.get_key(feature_name, name): value for name, value in props.items()}
    
    def decode_to_string_keys(self, feature_name: str, props: Dict[int, Any]) -> Dict[str, Any]:
        """Convert a dict with integer keys to string property names."""
        return {self.get_name(feature_name, key): value for key, value in props.items()}
    
    def encode_message(self, data: Dict[str, Dict[str, Any]]) -> Dict[int, Dict[int, Any]]:
        """Encode a complete message from string keys to integer keys."""
        result = {}
        for feature_name, props in data.items():
            feature_key = self.get_feature_key(feature_name)
            result[feature_key] = self.encode_with_int_keys(feature_name, props)
        return result

    def decode_message(self, data: Dict[int, Dict[int, Any]],
                       pack: Optional[str] = None) -> Dict[str, Dict[str, Any]]:
        """Decode a complete message from integer keys to string keys, its
        sets' keys read in @p pack's namespace beside the core's."""
        result = {}
        for feature_key, props in data.items():
            feature_name = self.get_feature_name(feature_key, pack)
            result[feature_name] = self.decode_to_string_keys(feature_name, props)
        return result

    # -------------------------------------------------------------------------
    #                          Feature Mask Helpers
    # -------------------------------------------------------------------------
    # The C runtime represents enabled feature sets as a bitmask where bit N is
    # the set at position N (FEATURE_<NAME>_ENABLED in features.h). Positions
    # are global: a set has the same bit on every image, whichever other sets
    # that image carries.

    def feature_bit(self, name: str) -> int:
        """Return the (1 << position) bit for a feature set, matching FEATURE_<NAME>_ENABLED."""
        return 1 << self.position(name)

    def feature_names_from_mask(self, mask: int) -> set[str]:
        """Decode a feature-set bitmask into the set of enabled feature-set names.

        Inverse of `feature_bit`. Bits not corresponding to any declared
        feature set are ignored, so an old gateway can safely decode masks
        emitted by newer firmware (the unknown bits are simply dropped).
        """
        return {fs.name for fs in self._positioned() if mask & self.feature_bit(fs.name)}

    def _positioned(self) -> List[FeatureSet]:
        """The sets with an enable-mask position: the ones a mask can name."""
        return [fs for fs in self.feature_sets if fs.name in self.positions]

    def present_mask(self) -> int:
        """Bitmask of every feature set this registry carries a bit for."""
        m = 0
        for fs in self._positioned():
            m |= self.feature_bit(fs.name)
        return m

    def always_on_mask(self) -> int:
        """Bitmask of feature sets that must be enabled in every valid mask."""
        m = 0
        for fs in self.feature_sets:
            if fs.always_on:
                m |= self.feature_bit(fs.name)
        return m

    @property
    def capability_roles(self) -> List[Role]:
        """The roles a gateway classifies devices by: every role but presets."""
        return [r for r in self.roles if not r.preset_only]

    def role_mask(self, role_name: str) -> int:
        """Return the mask for a role, with always-on bits OR'd in."""
        for r in self.roles:
            if r.name == role_name:
                m = self.always_on_mask()
                for fname in r.features:
                    if self.has_position(fname):
                        m |= self.feature_bit(fname)
                return m
        raise KeyError(f"Unknown role: {role_name}")

    def validate_mask(self, mask: int) -> Tuple[bool, str]:
        """Validate a feature-set bitmask against always-on / requires / conflicts.

        Returns (True, "") if valid, or (False, reason) describing the first
        violation. Mirrors the C `features_validate_mask()` emitted into
        features.c so firmware and gateway agree on the rule set.
        """
        if not self.is_dense:
            absent = mask & ~self.present_mask()
            if absent:
                return False, f"mask bit(s) 0x{absent:X} name no feature set in this image"
        aom = self.always_on_mask()
        if (mask & aom) != aom:
            missing = aom & ~mask
            names = [fs.name for fs in self._positioned() if self.feature_bit(fs.name) & missing]
            return False, f"missing always-on feature(s): {','.join(names)}"
        for fs in self._positioned():
            bit = self.feature_bit(fs.name)
            if not (mask & bit):
                continue
            for req in fs.requires:
                req_bit = self.feature_bit(req) if self.has_position(req) else 0
                if req_bit and not (mask & req_bit):
                    return False, f"{fs.name} requires {req}"
            for conf in fs.conflicts:
                conf_bit = self.feature_bit(conf) if self.has_position(conf) else 0
                if mask & conf_bit:
                    return False, f"{fs.name} conflicts with {conf}"
        return True, ""
    
    # -------------------------------------------------------------------------
    #                  Schema Blobs for Runtime Registration
    # -------------------------------------------------------------------------
    # The node core registers an application's feature set from a schema blob the
    # application passes it (TheoryOfOps.md 5.3, 5.4). The blob is parsed by
    # firmware/core/dm_schema.c; the two must change together, and the version
    # byte says which layout a blob uses. Little-endian throughout:
    #
    #   u8 version (SCHEMA_VERSION), u8 set key, u8 enable-mask position
    #   (NO_POSITION for none), u8 property count, u8 name length, name
    #   then per property, in descriptor order:
    #   u8 key, u8 type (PropType), u8 access (PropAccess), u8 change detect,
    #   u16 array count (0 for a scalar), u8 index of its count property
    #   (0xFF for none), u8 name length, name,
    #   8 bytes of init value: a float as f32 then 4 zero bytes, anything else
    #   as a two's-complement i64. An array's elements all take it.

    SCHEMA_VERSION = 1
    NO_POSITION = 0xFF

    def _resolve_init(self, prop: PropDescriptor, fs: FeatureSet) -> Union[int, float]:
        """A property's init value as a number: what features.c would assign."""
        iv = prop.init_value
        is_float = prop.prop_type in (PropType.FLOAT, PropType.FLOAT_ARRAY)
        if iv is _NO_INIT or iv is None:
            if prop.prop_type == PropType.FLOAT:
                return 0.0
            return float("nan") if prop.prop_type == PropType.FLOAT_ARRAY else 0
        if isinstance(iv, str):
            if iv == "NAN":
                return float("nan")
            for enum_def in self.global_enums + fs.enums:
                for v in enum_def.values:
                    if v.name == iv:
                        return v.value
            for c in fs.constants + self.global_constants:
                if c.name == iv and isinstance(c.value, (int, float)):
                    return c.value
            raise UnresolvedInit(f"{prop.name}'s init value {iv} is a symbol of the C image")
        if isinstance(iv, bool):
            return int(iv)
        return float(iv) if is_float else int(iv)

    _ARRAY_TYPES = (
        PropType.FLOAT_ARRAY,
        PropType.UINT8_ARRAY,
        PropType.UINT64_ARRAY,
        PropType.BYTE_STRING,
        PropType.TEXT,
    )
    # The node core's engine reads a count at its own property's width.
    _COUNT_TYPES = (PropType.UINT8, PropType.UINT16, PropType.UINT32)

    def schema_blob(self, fs: FeatureSet) -> bytes:
        """The schema blob the node core registers ``fs`` from."""
        import math
        import struct

        def small(value: int, what: str) -> int:
            if not 0 <= value <= 0xFF:
                raise ValueError(f"[{fs.name}] {what} {value} does not fit the schema blob's byte")
            return value

        def name_bytes(name: str) -> bytes:
            raw = name.encode("ascii")
            return bytes([small(len(raw), f"name {name!r} length")]) + raw

        if len(fs.properties) > 64:
            raise ValueError(f"[{fs.name}] {len(fs.properties)} properties; the engine takes 64")
        out = bytearray([
            self.SCHEMA_VERSION,
            small(fs.key, "set key"),
            # A set with no enable-mask position (an application pack's,
            # TheoryOfOps.md 5.3) writes 0xFF; the core ignores a registered set's
            # position either way.
            small(self.positions.get(fs.name, self.NO_POSITION), "position"),
            len(fs.properties),
        ])
        out += name_bytes(fs.name)
        index_by_field = {p.c_field_name: i for i, p in enumerate(fs.properties)}
        for prop in fs.properties:
            count = 0
            count_index = 0xFF
            if prop.prop_type in self._ARRAY_TYPES:
                count = _resolve_array_count(prop.array_max_count, fs.constants, self.global_constants)
                if prop.count_field:
                    if prop.count_field not in index_by_field:
                        raise ValueError(
                            f"[{fs.name}.{prop.name}] count field {prop.count_field!r} is no property of the set"
                        )
                    count_index = index_by_field[prop.count_field]
                    counter = fs.properties[count_index]
                    if counter.prop_type not in self._COUNT_TYPES:
                        raise ValueError(
                            f"[{fs.name}.{prop.name}] count field {counter.name} is "
                            f"{counter.prop_type.name}, not an unsigned integer"
                        )
            out += struct.pack(
                "<BBBBHB",
                small(prop.key, "property key"),
                int(prop.prop_type),
                int(prop.access),
                int(prop.change_detect),
                count,
                count_index,
            )
            out += name_bytes(prop.name)
            init = self._resolve_init(prop, fs)
            if prop.prop_type in (PropType.FLOAT, PropType.FLOAT_ARRAY):
                out += struct.pack("<f", float(init)) + bytes(4)
            else:
                out += struct.pack("<q", int(init))
        return bytes(out)

    # -------------------------------------------------------------------------
    #                              Wire Table
    # -------------------------------------------------------------------------

    _ACCESS_BITS = (PropAccess.READ, PropAccess.WRITE, PropAccess.NV, PropAccess.VOLATILE)

    def wire_table(self) -> List[str]:
        """The numbers the model puts on the wire, one line each, to compare two models.

        A line per set, ``set <pack> <key> <name> position <bit, or ->``,
        and one per property, ``prop <pack> <set key> <set name> <key>
        <name> <type> <access>``, the access as its flags joined by ``|``.
        Sets go in pack order (the core's first), then by key; properties
        by key. The set's name is a field of its own, so two models that
        differ only by a set's name give tables that are equal once that
        name is mapped (``sed 's/ old / new /'``).
        """
        def access(a: PropAccess) -> str:
            return "|".join(str(flag.name) for flag in self._ACCESS_BITS if a & flag) or "0"

        lines: List[str] = []
        for fs in sorted(self.feature_sets, key=lambda f: (self.packs[f.name] != CORE_PACK, self.packs[f.name], f.key)):
            pack = self.packs[fs.name]
            position = self.positions.get(fs.name)
            lines.append(f"set {pack} {fs.key} {fs.name} position {'-' if position is None else position}")
            for prop in sorted(fs.properties, key=lambda p: p.key):
                lines.append(
                    f"prop {pack} {fs.key} {fs.name} {prop.key} {prop.name} "
                    f"{prop.prop_type.name} {access(prop.access)}"
                )
        return lines

    # -------------------------------------------------------------------------
    #                          Generation Statistics
    # -------------------------------------------------------------------------
    
    def get_stats(self) -> Dict[str, Any]:
        """Get statistics about the feature definitions."""
        total_props = sum(len(fs.properties) for fs in self.feature_sets)
        total_constants = len(self.global_constants) + sum(len(fs.constants) for fs in self.feature_sets)
        total_enums = len(self.global_enums) + sum(len(fs.enums) for fs in self.feature_sets)
        
        return {
            "feature_sets": len(self.feature_sets),
            "total_properties": total_props,
            "total_constants": total_constants,
            "total_enums": total_enums,
            "feature_details": [
                {"name": fs.name, "properties": len(fs.properties), "key": fs.key}
                for fs in self.feature_sets
            ],
        }
    
    def print_stats(self, file=sys.stderr):
        """Print generation statistics to stderr."""
        stats = self.get_stats()
        print(f"\n{'='*60}", file=file)
        print(f"  Feature Set Generation Summary", file=file)
        print(f"{'='*60}", file=file)
        print(f"  Feature sets:     {stats['feature_sets']}", file=file)
        print(f"  Total properties: {stats['total_properties']}", file=file)
        print(f"  Total constants:  {stats['total_constants']}", file=file)
        print(f"  Total enums:      {stats['total_enums']}", file=file)
        print(f"\n  Feature Set Details:", file=file)
        for fd in stats["feature_details"]:
            print(f"    {fd['name']:<12} key={fd['key']:<3} properties={fd['properties']}", file=file)
        print(f"{'='*60}\n", file=file)
