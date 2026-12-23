# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Feature Codegen: the sources a node image is built from, written from one data model.

It writes an image's features.h and features.c, and the nodescale_features modules
an application registers its sets with. The data model itself, the codec the
gateway decodes with and each set's schema blob are feature_encoder.py's; the
gateway never imports this module.

    codegen = FeatureCodegen(registry)
    header, source = codegen.generate_header(), codegen.generate_source()
"""

from typing import Any, Dict, List

# From wherever this module itself was imported, as features_desc.py does: the
# encoder module objects stay the ones the registry was built from, so enum
# identity never splits.
if __package__:
    from .feature_encoder import *  # noqa: F403 -- the authoring API, feature_encoder.__all__
else:
    from feature_encoder import *  # noqa: F403


class FeatureCodegen:
    """The C and MicroPython sources of one data model (a FeatureRegistry).

    It reads the model through the registry it is given: an attribute it does
    not define itself (``feature_sets``, ``positions``, ``schema_blob``, ...)
    is the registry's.
    """

    def __init__(self, registry: FeatureRegistry):
        self.registry = registry

    def __getattr__(self, name: str) -> Any:
        return getattr(self.registry, name)

    # -------------------------------------------------------------------------
    #                          C Code Generation Helpers
    # -------------------------------------------------------------------------

    @staticmethod
    def _prop_type_to_c(pt: PropType) -> str:
        """Convert PropType to C enum name."""
        return f"PROP_TYPE_{pt.name}"

    @staticmethod
    def _access_to_c(access: PropAccess) -> str:
        """Convert PropAccess to C enum name or expression."""
        has_nv = bool(access & PropAccess.NV)
        has_volatile = bool(access & PropAccess.VOLATILE)
        # Strip non-base bits before resolving the base access kind
        base_access = access & ~(PropAccess.NV | PropAccess.VOLATILE)

        if base_access == PropAccess.RW:
            base_str = "PROP_ACCESS_RW"
        elif base_access == PropAccess.READ:
            base_str = "PROP_ACCESS_READ"
        elif base_access == PropAccess.WRITE:
            base_str = "PROP_ACCESS_WRITE"
        else:
            base_str = "PROP_ACCESS_READ"

        parts = [base_str]
        if has_nv:
            parts.append("PROP_ACCESS_NV")
        if has_volatile:
            parts.append("PROP_ACCESS_VOLATILE")
        if len(parts) == 1:
            return parts[0]
        return "(" + " | ".join(parts) + ")"

    @staticmethod
    def _change_detect_to_c(cd: ChangeDetect) -> str:
        """Convert ChangeDetect to C enum name."""
        return f"CHANGE_{cd.name}"

    def _generate_struct_field(self, prop: PropDescriptor, fs: FeatureSet) -> str:
        """Generate a single struct field declaration."""
        c_type = prop.get_c_type()

        if prop.prop_type in (
            PropType.FLOAT_ARRAY,
            PropType.UINT8_ARRAY,
            PropType.UINT64_ARRAY,
            PropType.BYTE_STRING,
            PropType.TEXT,
        ):
            array_size = prop.array_max_count
            field_decl = f"    {c_type} {prop.c_field_name}[{array_size}];"
        else:
            field_decl = f"    {c_type} {prop.c_field_name};"

        # Pad to align comments
        if prop.description:
            field_decl = f"{field_decl:<40} // {prop.description}"

        return field_decl

    def _generate_init_statement(self, prop: PropDescriptor, fs: FeatureSet,
                                  var_name: str) -> List[str]:
        """Generate initialization statement(s) for a property."""
        lines = []

        if prop.prop_type in (
            PropType.FLOAT_ARRAY,
            PropType.UINT8_ARRAY,
            PropType.UINT64_ARRAY,
            PropType.BYTE_STRING,
            PropType.TEXT,
        ):
            # node.featSets is the keyed mirror of g_enabled_features (see
            # _source_feature_set_keys), not a configurable default.
            if self._is_featsets(fs, prop) and self._has_featsets():
                lines.append(f"    features_fill_feat_sets({var_name}->{prop.c_field_name}, g_enabled_features);")
                return lines
            if prop.prop_type == PropType.TEXT:
                lines.append(f"    {var_name}->{prop.c_field_name}[0] = '\\0';")
                return lines
            # Arrays need loop initialization
            init_val = prop.get_default_init_value()
            if init_val is None:
                init_val = "NAN" if prop.prop_type == PropType.FLOAT_ARRAY else "0"
            array_size = prop.array_max_count
            lines.append(f"    for (int i = 0; i < {array_size}; i++) {{")
            lines.append(f"        {var_name}->{prop.c_field_name}[i] = {init_val};")
            lines.append(f"    }}")
        else:
            # node.featureMask is a runtime mirror of g_enabled_features, not
            # a configurable default — initialise from the live mask so it is
            # correct even on the first poll after boot.
            if self._is_base(fs) and prop.name == "featureMask":
                lines.append(f"    {var_name}->{prop.c_field_name} = g_enabled_features;")
            else:
                init_val = prop.get_default_init_value()
                lines.append(f"    {var_name}->{prop.c_field_name} = {init_val};")

        return lines

    # -------------------------------------------------------------------------
    #                     C Header File Generation (features.h)
    # -------------------------------------------------------------------------

    def generate_header(self) -> str:
        """Generate the complete features.h file content."""
        sections = []

        # File header
        sections.append(self._header_file_header())

        # Include guard and standard includes
        sections.append(self._header_includes())

        # Property type system enums
        sections.append(self._header_type_system())

        # Global constants
        if self.global_constants:
            sections.append(self._header_global_constants())

        # Global enums
        if self.global_enums:
            sections.append(self._header_global_enums())

        # Feature set structures (with their own constants/enums)
        for fs in self.compiled_sets:
            sections.append(self._header_feature_set(fs))

        # Feature set identifiers
        sections.append(self._header_feature_identifiers())

        # The image's NV key layout, when it was generated with one
        if self.nv_layout is not None:
            sections.append(self._header_nv_layout(self.nv_layout))

        # Function declarations
        sections.append(self._header_function_declarations())

        # Close include guard
        sections.append("#endif // FEATURES_H\n")

        return "\n".join(sections)

    def _header_file_header(self) -> str:
        return f"""\
/* Feature Set Definitions - AUTO-GENERATED FILE
 *
 * Generated by: python features_desc.py --generate
 *
 * DO NOT EDIT THIS FILE MANUALLY!
 * Edit features_desc.py and regenerate.
 *
 * This header defines the feature sets ({self._base_name()}, pwr, etc.) that make up
 * the device data model. Client code (temp_mon.c, sys_mon.c, etc.) includes
 * this header to work with feature set data structures.
 *
 * The property definitions here are consumed by the data_model engine
 * (data_model.c) which handles CBOR encoding/decoding, change detection,
 * and differential updates generically.
 */
"""

    def _header_includes(self) -> str:
        return """\
#ifndef FEATURES_H
#define FEATURES_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
"""

    def _header_type_system(self) -> str:
        return """\
// =============================================================================
//                              Property Type System
// =============================================================================

// Property data types for CBOR encoding/decoding
typedef enum {
    PROP_TYPE_BOOL,
    PROP_TYPE_UINT8,
    PROP_TYPE_UINT16,
    PROP_TYPE_UINT32,
    PROP_TYPE_INT32,
    PROP_TYPE_UINT64,
    PROP_TYPE_INT64,
    PROP_TYPE_FLOAT,
    PROP_TYPE_FLOAT_ARRAY,    // Fixed-size array of floats
    PROP_TYPE_UINT8_ARRAY,    // Fixed-size array of uint8_t (element-wise CBOR uints)
    PROP_TYPE_UINT64_ARRAY,   // Fixed-size array of uint64_t
    PROP_TYPE_BYTE_STRING,    // Native CBOR byte string (uint8_t buf + uint16_t length)
    PROP_TYPE_TEXT,           // Native CBOR text string (NUL-terminated char buffer)
} prop_type_t;

// Property access flags
typedef enum {
    PROP_ACCESS_READ = 0x01,      // Property can be read (sent to gateway)
    PROP_ACCESS_WRITE = 0x02,     // Property can be written (received from gateway)
    PROP_ACCESS_RW = 0x03,        // Read and write
    PROP_ACCESS_NV = 0x04,        // Persist to NVM3 nonvolatile storage
    PROP_ACCESS_VOLATILE = 0x08,  // Excluded from fget and routine differential get;
                                  // emitted only when force-targeted via ondemand_targets
} prop_access_t;

// Access flag helper macros
#define PROP_IS_READABLE(access)  ((access) & PROP_ACCESS_READ)
#define PROP_IS_WRITABLE(access)  ((access) & PROP_ACCESS_WRITE)
#define PROP_IS_NV(access)        ((access) & PROP_ACCESS_NV)
#define PROP_IS_VOLATILE(access)  ((access) & PROP_ACCESS_VOLATILE)

// Change detection options (for floats)
typedef enum {
    CHANGE_EXACT = 0,             // Exact comparison (for non-floats)
    CHANGE_DEADBAND_DEFAULT,      // Use default deadband (0.1)
    CHANGE_DEADBAND_1_0,          // Use 1.0 deadband (for temperatures, etc.)
} change_detect_t;

// Property descriptor - describes a single property in a feature set
typedef struct {
    const char *cbor_name;        // Name used in CBOR encoding (for debug logging)
    int16_t cbor_key;             // Integer key for efficient CBOR encoding over the mesh
    prop_type_t type;             // Data type
    uint16_t offset;              // Offset in feature struct
    uint8_t access;               // Access flags (PROP_ACCESS_*)
    uint8_t change_detect;        // Change detection mode
    uint16_t array_count;         // For arrays: max element count (0 for non-arrays)
    uint16_t count_offset;        // For arrays: offset of element count field (0 if fixed)
} prop_descriptor_t;

// Feature set descriptor - describes a complete feature set
typedef struct {
    const char *name;             // Feature set name (e.g., "BASE_NAME", "pwr")
    int16_t cbor_key;             // Integer key for efficient CBOR encoding over the mesh
    uint32_t feature_bit;         // Feature enable bitmask
    const prop_descriptor_t *props; // Array of property descriptors
    size_t prop_count;            // Number of properties
    size_t data_size;             // Size of feature data struct
    void *data;                   // Pointer to live data
    void *snapshot;               // Pointer to snapshot for diff tracking
    void (*init_fn)(void *data);  // Optional initialization function
    uint64_t volatile_prop_mask;  // Bitmask of VOLATILE prop indices (1ULL << i for each
                                  // prop with PROP_ACCESS_VOLATILE set); encoder strips
                                  // these from auto-detected changes so they only emit
                                  // when explicitly force-targeted via ondemand_targets.
} feature_set_t;

// =============================================================================
//                              Macros and Constants
// =============================================================================

// Maximum number of properties per feature set (limited by 64-bit change mask)
#define FEATURE_SET_MAX_PROPERTIES 64

// Deadband thresholds
#define FLOAT_DEADBAND_DEFAULT 0.1f
#define FLOAT_DEADBAND_TEMP    1.0f
""".replace("BASE_NAME", self._base_name())

    def _header_global_constants(self) -> str:
        lines = [
            "",
            "// Global constants",
        ]
        for const in self.global_constants:
            lines.append(const.to_c_define())
        return "\n".join(lines)

    def _header_global_enums(self) -> str:
        lines = [""]
        for enum_def in self.global_enums:
            lines.append(enum_def.to_c_enum())
            lines.append("")
        return "\n".join(lines)

    def _header_feature_set(self, fs: FeatureSet) -> str:
        lines = []

        # Section header
        lines.append(f"""
// =============================================================================
//                      {fs.name.upper()} Feature Set
// =============================================================================
""")

        # Description
        if fs.description:
            lines.append(f"// {fs.description}")
            lines.append("")

        # Feature-specific constants
        for const in fs.constants:
            lines.append(const.to_c_define())
        if fs.constants:
            lines.append("")

        # Feature-specific enums
        for enum_def in fs.enums:
            lines.append(enum_def.to_c_enum())
            lines.append("")

        # Struct definition
        lines.append(f"typedef struct {{")
        for prop in fs.properties:
            lines.append(self._generate_struct_field(prop, fs))
        lines.append(f"}} {fs.c_struct_name};")

        return "\n".join(lines)

    def _header_feature_identifiers(self) -> str:
        lines = ["""
// =============================================================================
//                           Feature Set Identifiers
// =============================================================================

// Feature set indices (for array access)
typedef enum {"""]

        for i, fs in enumerate(self.compiled_sets):
            lines.append(f"    FEATURE_SET_{fs.name.upper()} = {i},")
        lines.append(f"    FEATURE_SET_COUNT")
        lines.append("} feature_set_id_t;")

        lines.append("")
        lines.append("// Feature set enable bitmasks")
        if self.is_dense:
            for fs in self.feature_sets:
                if fs.include_in_features_mask:
                    lines.append(f"#define FEATURE_{fs.name.upper()}_ENABLED   (1 << FEATURE_SET_{fs.name.upper()})")
        else:
            lines.append("// This image carries a subset of the data model. Each set keeps its global")
            lines.append("// bit position, so a mask means the same sets on every image; the ids above")
            lines.append("// stay dense because they index arrays. Bits of absent sets are unused.")
            if self.registers:
                lines.append("// An application registers its own sets while the image runs")
                lines.append("// (data_model.h); they take no bit here.")
            for fs in self.feature_sets:
                # A set with no position (an application pack's) takes no bit.
                if fs.include_in_features_mask and fs.name in self.positions:
                    lines.append(
                        f"#define FEATURE_{fs.name.upper()}_ENABLED   (1UL << {self.positions[fs.name]})"
                    )

        lines.append("")
        lines.append("// Feature set CBOR keys")
        for fs in self.feature_sets:
            lines.append(f"#define FEATURE_KEY_{fs.name.upper()} {fs.key}")

        return "\n".join(lines)

    def _header_nv_layout(self, layout: NvLayout) -> str:
        return f"""
// =============================================================================
//                              NV Key Layout
// =============================================================================
// This image's NVM3 key layout ('{layout.name}'), which nv_mgr.h requires: a
// property persists under (feature_key << 8) | prop_key, the image's own
// records start at FEATURES_NV_KEY_USER_MIN, and every persisted key sits
// below it.
#define FEATURES_NV_LAYOUT_{layout.name.upper()} 1
#define FEATURES_NV_MAX_FEATURE_KEY {layout.max_feature_key}
#define FEATURES_NV_MAX_PROP_KEY {layout.max_prop_key}
#define FEATURES_NV_KEY_USER_MIN 0x{layout.user_key_min:05X}
"""

    def _header_function_declarations(self) -> str:
        lines = ["""
// =============================================================================
//                          Public Function Declarations
// =============================================================================

/**
 * @brief Initialize feature sets with default values
 * @note Called by data_model_init()
 */
void features_init(void);

/**
 * @brief Get the array of registered feature sets
 * @param count Output: number of feature sets
 * @return Pointer to feature set array
 */
const feature_set_t* features_get_all(size_t *count);

/**
 * @brief Get a specific feature set by ID
 * @param id Feature set ID
 * @return Pointer to feature set, or NULL if not found
 */
const feature_set_t* features_get_by_id(feature_set_id_t id);

/**
 * @brief Get the enabled feature bitmask
 * @return Bitmask of enabled features
 */
uint32_t features_get_enabled_mask(void);

/**
 * @brief Set the live enabled-features mask.
 *
 * Should be called exactly once at boot, before features_init(), to apply a
 * mask loaded from NV. Caller is responsible for validating the mask first
 * via features_validate_mask().
 */
void features_set_enabled_mask(uint32_t mask);

/**
 * @brief Get the bitmask of always-on feature sets.
 *
 * These bits must be set in any valid mask. OR this into a user-supplied
 * mask before validation if you want always-on bits applied implicitly.
 */
uint32_t features_get_always_on_mask(void);

/**
 * @brief Validate a feature-set bitmask against requires/conflicts/always-on rules.
 *
 * @param mask    Mask to validate.
 * @param err     Optional buffer for human-readable failure description.
 *                May be NULL to skip the message.
 * @param err_sz  Size of err buffer (including NUL terminator).
 * @return true if valid, false otherwise (err is filled when non-NULL).
 */
bool features_validate_mask(uint32_t mask, char *err, size_t err_sz);

/**
 * @brief Look up a feature set by name (case-insensitive).
 * @return Pointer to feature set, or NULL if no match.
 */
const feature_set_t* features_find_by_name(const char *name);

// =============================================================================
//                              Feature Roles
// =============================================================================
// A role is a named preset of feature sets (e.g., "envnode"). The C
// runtime exposes them so the CLI / gateway can resolve a name to a mask
// without duplicating the list. Always-on features are already OR'd in.

typedef struct {
    const char *name;            // Role name (e.g., "envnode")
    uint32_t mask;               // Pre-computed feature mask (always_on already OR'd)
    const char *description;     // Human-readable description (may be empty)
} feature_role_t;

/**
 * @brief Get the array of registered roles.
 * @param count Output: number of roles (may be 0).
 * @return Pointer to role array (never NULL when count > 0).
 */
const feature_role_t* features_get_roles(size_t *count);

/**
 * @brief Look up a role by name (case-insensitive).
 * @return Pointer to role, or NULL if no match.
 */
const feature_role_t* features_find_role(const char *name);
"""]

        if self.registers:
            lines.append("""
// =============================================================================
//                              The Core's Model
// =============================================================================
// The sets compiled into this image, by position. A set an application
// registers is not here: its schema blob is its identity
// (data_model_register()), and it takes no enable bit.

typedef struct {
    const char *name;            // Feature set name
    int16_t cbor_key;            // Its CBOR key
    uint32_t feature_bit;        // Its enable bit (1 << position)
} feature_set_info_t;

/**
 * @brief The sets compiled into this image.
 * @param count Output: number of sets.
 */
const feature_set_info_t* features_get_model(size_t *count);
""")

        # Accessor functions for each feature set
        for fs in self.compiled_sets:
            lines.append(f"""
/**
 * @brief Direct access to {fs.name} properties
 * @return Pointer to {fs.name} properties struct
 */
{fs.c_struct_name}* features_get_{fs.name}(void);""")

        lines.append("")
        return "\n".join(lines)

    # -------------------------------------------------------------------------
    #                     C Source File Generation (features.c)
    # -------------------------------------------------------------------------

    def generate_source(self) -> str:
        """Generate the complete features.c file content."""
        sections = []

        # File header
        sections.append(self._source_file_header())

        # Includes
        sections.append(self._source_includes())

        # Static data instances
        sections.append(self._source_static_data())

        # Property descriptor tables
        sections.append(self._source_prop_descriptors())

        # Initialization functions
        sections.append(self._source_init_functions())

        # Feature set registration (defines g_enabled_features)
        sections.append(self._source_feature_registration())

        # Feature mask validator (writes g_enabled_features, must follow registration)
        sections.append(self._source_validator())

        # Roles table + name-based lookup
        sections.append(self._source_roles())

        # Public function implementations
        sections.append(self._source_public_functions())

        # The core's model, when the image registers sets at run time
        if self.registers:
            sections.append(self._source_model_table())

        return "\n".join(sections)

    def _source_file_header(self) -> str:
        return f"""\
/* Feature Set Implementation - AUTO-GENERATED FILE
 *
 * Generated by: python features_desc.py --generate
 *
 * DO NOT EDIT THIS FILE MANUALLY!
 * Edit features_desc.py and regenerate.
 *
 * This file contains:
 * - Static data instances for each feature set
 * - Property descriptor tables
 * - Initialization functions
 * - Feature set registration
 */
"""

    def _source_includes(self) -> str:
        lines = [
            '#include "features.h"',
            '#include "device_config.h"',
            '#include "app_log.h"',
            '#include <stdio.h>',
            '#include <string.h>',
            '#include <strings.h>',
            '#include <math.h>',
        ]
        for inc in self.external_includes:
            lines.append(f'#include "{inc}"')
        lines.append("")
        return "\n".join(lines)

    def _source_static_data(self) -> str:
        lines = ["""\
// =============================================================================
//                           Static Data Instances
// =============================================================================
"""]

        for fs in self.compiled_sets:
            lines.append(f"// {fs.name.capitalize()} feature set data")
            lines.append(f"static {fs.c_struct_name} g_{fs.name}_data;")
            lines.append(f"static {fs.c_struct_name} g_{fs.name}_snapshot;")
            lines.append("")

        return "\n".join(lines)

    def _source_prop_descriptors(self) -> str:
        lines = ["""\
// =============================================================================
//                          Property Descriptor Tables
// =============================================================================
"""]

        for fs in self.compiled_sets:
            lines.append(f"// {fs.name.upper()} property descriptors")
            lines.append(f"static const prop_descriptor_t g_{fs.name}_props[] = {{")

            for prop in fs.properties:
                lines.append(f"    // {prop.name}" + (f" - {prop.description}" if prop.description else ""))
                lines.append(f"    {{")
                lines.append(f'        .cbor_name = "{prop.name}",')
                lines.append(f"        .cbor_key = {prop.key},")
                lines.append(f"        .type = {self._prop_type_to_c(prop.prop_type)},")
                lines.append(f"        .offset = offsetof({fs.c_struct_name}, {prop.c_field_name}),")
                lines.append(f"        .access = {self._access_to_c(prop.access)},")
                lines.append(f"        .change_detect = {self._change_detect_to_c(prop.change_detect)},")

                if prop.prop_type in (
                    PropType.FLOAT_ARRAY,
                    PropType.UINT8_ARRAY,
                    PropType.UINT64_ARRAY,
                    PropType.BYTE_STRING,
                    PropType.TEXT,
                ):
                    count_offset = f"offsetof({fs.c_struct_name}, {prop.count_field})" if prop.count_field else "0"
                    lines.append(f"        .array_count = {prop.array_max_count},")
                    lines.append(f"        .count_offset = {count_offset},")
                else:
                    lines.append(f"        .array_count = 0,")
                    lines.append(f"        .count_offset = 0,")

                lines.append(f"    }},")

            lines.append("};")
            lines.append(f"#define {fs.name.upper()}_PROP_COUNT (sizeof(g_{fs.name}_props) / sizeof(g_{fs.name}_props[0]))")
            lines.append("")

        return "\n".join(lines)

    def _is_base(self, fs: FeatureSet) -> bool:
        """True for the core's base set (BASE_SET_KEY)."""
        return fs.key == BASE_SET_KEY and self.packs.get(fs.name) == CORE_PACK

    def _base_name(self) -> str:
        """The base set's name."""
        return next((fs.name for fs in self.feature_sets if self._is_base(fs)), "node")

    def _feat_sets_bound(self) -> str:
        """The constant that bounds the base set's featSets array."""
        return next(str(p.array_max_count) for fs in self.feature_sets for p in fs.properties
                    if self._is_featsets(fs, p))

    def _is_featsets(self, fs: FeatureSet, prop: PropDescriptor) -> bool:
        """True for ``node.featSets``, the keyed enabled-set declaration."""
        return self._is_base(fs) and prop.name == "featSets"

    def _has_featsets(self) -> bool:
        """True when the generated code fills node.featSets from the mask.

        Not with runtime sets: featSets names the sets registered, which only
        the engine knows (data_model.c).
        """
        return not self.registers and any(
            self._is_featsets(fs, p) for fs in self.feature_sets for p in fs.properties
        )

    def _source_feature_set_keys(self) -> str:
        """Emit the id->key table and the filler for ``node.featSets``.

        ``featureMask`` is positional (bit i = FEATURE_SET_* id i), which a
        gateway can only decode against the layout the image was built with.
        ``featSets`` names each enabled set by its CBOR key instead, which means
        the same set on every image, so a gateway reads it without knowing
        the image's layout. Both are
        derived from the one runtime mask, at the same two points (node init
        and features_set_enabled_mask), so they can never disagree.
        """
        if not self._has_featsets():
            return ""
        base, bound = self._base_name(), self._feat_sets_bound()
        lines = ["""\
// =============================================================================
//                     Keyed Enabled-Set Declaration (featSets)
// =============================================================================
// CBOR key of each feature set, indexed by FEATURE_SET_* id. Used to turn the
// positional enabled mask into BASE.featSets: the enabled keys in id order,
// zero-padded (key 0 is never a feature set, so padding decodes to nothing).
static const uint8_t k_feature_set_keys[FEATURE_SET_COUNT] = {""".replace("BASE", base)]
        for fs in self.feature_sets:
            lines.append(f"    [FEATURE_SET_{fs.name.upper()}] = FEATURE_KEY_{fs.name.upper()},")
        lines.append("};")
        lines.append("")
        if not self.is_dense:
            lines.append("// Enable bit of each set, indexed by FEATURE_SET_* id. In this image the")
            lines.append("// bits are global positions, not 1 << id.")
            lines.append("static const uint32_t k_feature_set_bits[FEATURE_SET_COUNT] = {")
            for fs in self.feature_sets:
                lines.append(f"    [FEATURE_SET_{fs.name.upper()}] = FEATURE_{fs.name.upper()}_ENABLED,")
            lines.append("};")
            lines.append("")
        lines.append("// featSets is a uint8 array: every key must fit one element.")
        for fs in self.feature_sets:
            lines.append(
                f"_Static_assert(FEATURE_KEY_{fs.name.upper()} >= 1 && "
                f"FEATURE_KEY_{fs.name.upper()} <= UINT8_MAX,"
            )
            lines.append(f'               "feature-set key {fs.name} does not fit {base}.featSets");')
        bit_test = "(1UL << id)" if self.is_dense else "k_feature_set_bits[id]"
        lines.append("""// Every mask the uint32 can hold must fit the array, so no enabled set is ever
// dropped from the declaration. Raise BOUND (a reviewed
// descriptor edit) if the feature-set count outgrows it.
_Static_assert(FEATURE_SET_COUNT <= BOUND,
               "more feature sets than BASE.featSets can declare");
_Static_assert(FEATURE_SET_COUNT <= 32, "the enabled mask is a uint32");

static void features_fill_feat_sets(uint8_t *dst, uint32_t mask)
{
    uint32_t n = 0;
    for (uint32_t id = 0; id < FEATURE_SET_COUNT; id++) {
        if (mask & BIT_TEST) {
            dst[n++] = k_feature_set_keys[id];
        }
    }
    while (n < BOUND) {
        dst[n++] = 0;
    }
}
""".replace("BIT_TEST", bit_test).replace("BOUND", bound).replace("BASE", base))
        return "\n".join(lines)

    def _source_init_functions(self) -> str:
        lines = ["""\
// =============================================================================
//                          Initialization Functions
// =============================================================================
// Tentative declaration: g_enabled_features is fully defined (with its
// CFG_FEATURE_SETS initializer) in the feature-set registration block below.
SEEDS
static uint32_t g_enabled_features;

""".replace("SEEDS", (
            "// We tentatively-declare it here so BASE_init can seed BASE.featureMask and\n"
            "// BASE.featSets from the live runtime mask without forcing a section reorder."
        ) if self._has_featsets() else (
            "// We tentatively-declare it here so BASE_init can seed BASE.featureMask\n"
            "// from the live runtime mask without forcing a section reorder."
        )).replace("BASE", self._base_name())]
        keys = self._source_feature_set_keys()
        if keys:
            lines.append(keys)

        for fs in self.compiled_sets:
            var_name = fs.name
            lines.append(f"static void {fs.name}_init(void *data)")
            lines.append("{")
            lines.append(f"    {fs.c_struct_name} *{var_name} = ({fs.c_struct_name} *)data;")
            lines.append("")

            for prop in fs.properties:
                init_lines = self._generate_init_statement(prop, fs, var_name)
                lines.extend(init_lines)

            lines.append("}")
            lines.append("")

        return "\n".join(lines)

    def _source_feature_registration(self) -> str:
        lines = ["""\
// =============================================================================
//                          Feature Set Registration
// =============================================================================

static feature_set_t g_feature_sets[FEATURE_SET_COUNT] = {"""]

        for fs in self.compiled_sets:
            vol_mask = 0
            for i, prop in enumerate(fs.properties):
                if prop.access & PropAccess.VOLATILE:
                    vol_mask |= (1 << i)
            vol_mask_str = f"0x{vol_mask:016X}ULL" if vol_mask else "0ULL"
            lines.append(f"    [FEATURE_SET_{fs.name.upper()}] = {{")
            lines.append(f'        .name = "{fs.name}",')
            lines.append(f"        .cbor_key = FEATURE_KEY_{fs.name.upper()},")
            lines.append(f"        .feature_bit = FEATURE_{fs.name.upper()}_ENABLED,")
            lines.append(f"        .props = g_{fs.name}_props,")
            lines.append(f"        .prop_count = {fs.name.upper()}_PROP_COUNT,")
            lines.append(f"        .data_size = sizeof({fs.c_struct_name}),")
            lines.append(f"        .data = &g_{fs.name}_data,")
            lines.append(f"        .snapshot = &g_{fs.name}_snapshot,")
            lines.append(f"        .init_fn = {fs.name}_init,")
            lines.append(f"        .volatile_prop_mask = {vol_mask_str},")
            lines.append(f"    }},")

        lines.append("};")
        lines.append("")
        lines.append("// Enabled features mask. Initialised to CFG_FEATURE_SETS as the factory")
        lines.append("// default; overwritten by features_set_enabled_mask() at boot if NV holds")
        lines.append("// a valid mask.")
        lines.append("static uint32_t g_enabled_features = CFG_FEATURE_SETS;")
        lines.append("")

        return "\n".join(lines)

    def _source_validator(self) -> str:
        lines = ["""\
// =============================================================================
//                          Feature Mask Validator
// =============================================================================
// Validation rules sourced from features_desc.py (always_on / requires / conflicts).

typedef struct {
    const char *name;
    uint32_t bit;
    uint32_t requires;
    uint32_t conflicts;
} features_constraint_t;
"""]

        # Constraint table
        lines.append("static const features_constraint_t k_feature_constraints[] = {")
        for fs in self.feature_sets:
            bit = f"FEATURE_{fs.name.upper()}_ENABLED"
            req = (" | ".join(f"FEATURE_{r.upper()}_ENABLED" for r in fs.requires)
                   if fs.requires else "0")
            conf = (" | ".join(f"FEATURE_{c.upper()}_ENABLED" for c in fs.conflicts)
                    if fs.conflicts else "0")
            lines.append(f'    {{ "{fs.name}", {bit}, {req}, {conf} }},')
        lines.append("};")
        lines.append("#define K_FEATURE_CONSTRAINT_COUNT "
                     "(sizeof(k_feature_constraints) / sizeof(k_feature_constraints[0]))")
        lines.append("")

        # Always-on mask constant
        always_terms = [f"FEATURE_{fs.name.upper()}_ENABLED"
                        for fs in self.feature_sets if fs.always_on]
        always = " | ".join(always_terms) if always_terms else "0"
        lines.append(f"static const uint32_t k_always_on_mask = {always};")
        lines.append("")
        if not self.is_dense:
            present = " | ".join(f"FEATURE_{fs.name.upper()}_ENABLED" for fs in self.feature_sets)
            lines.append("// Every set this image carries. A subset image rejects a mask naming a set")
            lines.append("// it was built without, rather than storing a bit nothing will act on.")
            lines.append(f"static const uint32_t k_present_mask = {present};")
            lines.append("")

        # Helper + public functions
        present_check = "" if self.is_dense else """\
    uint32_t absent = mask & ~k_present_mask;
    if (absent) {
        if (err && err_sz) {
            snprintf(err, err_sz, "no such feature set in this image: 0x%lX",
                     (unsigned long)absent);
        }
        return false;
    }
"""
        lines.append("""\
// Append comma-separated names of feature sets matching `mask` to buf at offset.
static int append_feature_names(uint32_t mask, char *buf, size_t buf_sz, int offset)
{
    bool first = true;
    for (size_t i = 0; i < K_FEATURE_CONSTRAINT_COUNT; i++) {
        if (mask & k_feature_constraints[i].bit) {
            size_t remaining = (offset >= 0 && (size_t)offset < buf_sz) ? buf_sz - (size_t)offset : 0;
            int n = snprintf(buf + offset, remaining, "%s%s",
                             first ? "" : ",", k_feature_constraints[i].name);
            if (n > 0) offset += n;
            first = false;
        }
    }
    return offset;
}

uint32_t features_get_always_on_mask(void)
{
    return k_always_on_mask;
}

bool features_validate_mask(uint32_t mask, char *err, size_t err_sz)
{
PRESENT_CHECK    uint32_t missing_always = (~mask) & k_always_on_mask;
    if (missing_always) {
        if (err && err_sz) {
            int o = snprintf(err, err_sz, "missing always-on: ");
            if (o < 0) o = 0;
            append_feature_names(missing_always, err, err_sz, o);
        }
        return false;
    }
    for (size_t i = 0; i < K_FEATURE_CONSTRAINT_COUNT; i++) {
        const features_constraint_t *c = &k_feature_constraints[i];
        if (!(mask & c->bit)) {
            continue;
        }
        uint32_t missing_req = (~mask) & c->requires;
        if (missing_req) {
            if (err && err_sz) {
                int o = snprintf(err, err_sz, "%s requires ", c->name);
                if (o < 0) o = 0;
                append_feature_names(missing_req, err, err_sz, o);
            }
            return false;
        }
        uint32_t conflicting = mask & c->conflicts;
        if (conflicting) {
            if (err && err_sz) {
                int o = snprintf(err, err_sz, "%s conflicts with ", c->name);
                if (o < 0) o = 0;
                append_feature_names(conflicting, err, err_sz, o);
            }
            return false;
        }
    }
    return true;
}

void features_set_enabled_mask(uint32_t mask)
{
    g_enabled_features = mask;""".replace("PRESENT_CHECK", present_check))
        base = next((fs for fs in self.compiled_sets if self._is_base(fs)), None)
        if base is not None:
            lines.append(f"""\
    // Mirror into {base.name}.featureMask so the gateway sees the live mask in
    // every poll (drives nv_config pruning when feature sets change).
    g_{base.name}_data.featureMask = mask;""")
        if base is not None and self._has_featsets():
            lines.append(f"""\
    // And into {base.name}.featSets, the keyed form of the same declaration.
    features_fill_feat_sets(g_{base.name}_data.featSets, mask);""")
        lines.append("""\
}
""")

        return "\n".join(lines)

    def _source_roles(self) -> str:
        lines = ["""\
// =============================================================================
//                              Feature Roles
// =============================================================================
// Named presets sourced from features_desc.py. Always-on bits are baked in
// at codegen time; do not OR them in again at the call site.
"""]

        if self.roles:
            lines.append("static const feature_role_t k_feature_roles[] = {")
            always_terms = [f"FEATURE_{fs.name.upper()}_ENABLED"
                            for fs in self.feature_sets if fs.always_on]
            always = " | ".join(always_terms) if always_terms else "0"
            for role in self.roles:
                feat_terms = [f"FEATURE_{f.upper()}_ENABLED" for f in role.features]
                # Skip duplicates of always-on features (they're already in `always`)
                feat_terms = [t for t in feat_terms if t not in always_terms]
                if feat_terms:
                    mask_expr = f"({always}) | " + " | ".join(feat_terms)
                else:
                    mask_expr = f"({always})"
                desc = role.description.replace('"', '\\"') if role.description else ""
                lines.append(
                    f'    {{ "{role.name}", {mask_expr}, "{desc}" }},'
                )
            lines.append("};")
            lines.append("static const size_t k_feature_role_count = "
                         "sizeof(k_feature_roles) / sizeof(k_feature_roles[0]);")
        else:
            lines.append("static const feature_role_t k_feature_roles[1] = {{0}};")
            lines.append("static const size_t k_feature_role_count = 0;")
        lines.append("")

        lines.append("""\
const feature_role_t* features_get_roles(size_t *count)
{
    if (count) *count = k_feature_role_count;
    return k_feature_role_count ? k_feature_roles : NULL;
}

const feature_role_t* features_find_role(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < k_feature_role_count; i++) {
        if (strcasecmp(name, k_feature_roles[i].name) == 0) {
            return &k_feature_roles[i];
        }
    }
    return NULL;
}

const feature_set_t* features_find_by_name(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < FEATURE_SET_COUNT; i++) {
        if (strcasecmp(name, g_feature_sets[i].name) == 0) {
            return &g_feature_sets[i];
        }
    }
    return NULL;
}
""")
        return "\n".join(lines)

    def _source_model_table(self) -> str:
        lines = ["""\
// =============================================================================
//                              The Core's Model
// =============================================================================

static const feature_set_info_t k_feature_model[] = {"""]
        for fs in self.compiled_sets:
            lines.append(
                f'    {{ "{fs.name}", FEATURE_KEY_{fs.name.upper()}, '
                f'FEATURE_{fs.name.upper()}_ENABLED }},'
            )
        lines.append("};")
        lines.append("""
const feature_set_info_t* features_get_model(size_t *count)
{
    if (count != NULL) {
        *count = sizeof(k_feature_model) / sizeof(k_feature_model[0]);
    }
    return k_feature_model;
}
""")
        return "\n".join(lines)

    def _source_public_functions(self) -> str:
        lines = ["""\
// =============================================================================
//                      Public Function Implementations
// =============================================================================

void features_init(void)
{
    // Initialize each feature set
    for (size_t i = 0; i < FEATURE_SET_COUNT; i++) {
        feature_set_t *fs = &g_feature_sets[i];

        // Validate property count doesn't exceed change mask capacity
        if (fs->prop_count > FEATURE_SET_MAX_PROPERTIES) {
            app_log_level(APP_LOG_LEVEL_ERROR,
                "ERROR: Feature set '%s' has %zu properties, max is %d. Truncating!\\n",
                fs->name, fs->prop_count, FEATURE_SET_MAX_PROPERTIES);
            fs->prop_count = FEATURE_SET_MAX_PROPERTIES;
        }

        if (fs->init_fn != NULL) {
            fs->init_fn(fs->data);
        }
        // Copy data to snapshot for initial state
        memcpy(fs->snapshot, fs->data, fs->data_size);
    }
}

const feature_set_t* features_get_all(size_t *count)
{
    if (count != NULL) {
        *count = FEATURE_SET_COUNT;
    }
    return g_feature_sets;
}

const feature_set_t* features_get_by_id(feature_set_id_t id)
{
    if (id >= FEATURE_SET_COUNT) {
        return NULL;
    }
    return &g_feature_sets[id];
}

uint32_t features_get_enabled_mask(void)
{
    return g_enabled_features;
}
"""]

        # Accessor functions for each feature set
        for fs in self.compiled_sets:
            lines.append(f"{fs.c_struct_name}* features_get_{fs.name}(void)")
            lines.append("{")
            lines.append(f"    return &g_{fs.name}_data;")
            lines.append("}")
            lines.append("")

        return "\n".join(lines)

    @staticmethod
    def _py_const_name(name: str) -> str:
        """``airTemp``, ``air_temp`` and ``meshRssi`` become AIR_TEMP and MESH_RSSI."""
        import re
        snake = re.sub(r"(?<=[a-z0-9])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z])", "_", name)
        return snake.upper()

    def generate_mpy_module(self, fs: FeatureSet) -> str:
        """``nodescale_features/<set>.py``: the set's schema blob and its names."""
        enums = list(fs.enums)
        overrides = {p.c_type_override for p in fs.properties if p.c_type_override}
        enums += [e for e in self.global_enums if e.name in overrides]
        lines = [
            f"# nodescale_features.{fs.name}: AUTO-GENERATED by",
            "#   python shared/features_desc.py --generate-mpy",
            "# DO NOT EDIT. Edit the set in shared/ and regenerate (TheoryOfOps.md 5.4).",
            f'"""{fs.description or fs.name}"""',
            "from micropython import const",
            "",
            f'NAME = "{fs.name}"',
            f"KEY = const({fs.key})",
        ]
        try:
            blob = self.schema_blob(fs)
        except NotRegistrable as exc:
            # An init value only the C image can supply (a build macro): the
            # core compiles this set in and no application registers it.
            lines += [
                f"# Not registrable at run time: {exc}.",
                "SCHEMA = None",
            ]
        else:
            lines += [
                "# What nodescale.dm.register() builds the set from.",
                f"SCHEMA = {blob!r}",
            ]
        lines += [
            "",
            "# Property keys",
        ]
        taken: Dict[str, str] = {n: "the module" for n in ("NAME", "KEY", "BIT", "SCHEMA")}

        def add(name: str, value: Any, what: str, comment: str = "") -> None:
            if name in taken:
                raise ValueError(f"[{fs.name}] Python name {name} is both {taken[name]} and {what}")
            taken[name] = what
            text = f"{name} = const({value})"
            lines.append(f"{text:<40} # {comment}" if comment else text)

        for prop in fs.properties:
            add(self._py_const_name(prop.name), prop.key, f"property {prop.name}", prop.description)
        numeric = [c for c in fs.constants if isinstance(c.value, int) and not isinstance(c.value, bool)]
        if numeric:
            lines += ["", "# Constants"]
            for c in numeric:
                add(c.name, c.value, f"constant {c.name}", c.description)
        for enum_def in enums:
            lines += ["", f"# {enum_def.name}: {enum_def.description}"]
            for v in enum_def.values:
                add(v.name, v.value, f"enum value {v.name}", v.description)
        lines.append("")
        return "\n".join(lines)
