# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

"""Feature Set Definitions for Application Data Model

This module is the ENTRY POINT of the CBOR data model shared by the Gateway
(Python) and the Node nodes (C firmware). Import the data model from here:
every consumer (the gateway through its src/mesh symlink, the firmware and SIL
builds, tools) names this file.

The definitions themselves live in pack fragments:

    features_core.py   NodeScale core sets: node, pwr, tagctl, thrdnet, app
    features_demo.py   reference application sets: envsns, blesns

The framework's two (core, demo) are always assembled. Any other pack's
fragment joins only when registered, before the model is first used:
register_fragment(module) from Python (a gateway pack does it when imported),
or --fragment <path> on the command line (a firmware build that adds packs). This
module assembles them, gives each set its permanent enable-mask position
(FEATURE_SET_POSITIONS below, and each fragment's positions), and re-exports
every fragment's public names, so a pack set's FeatureSet constant is
importable from here once its fragment is registered. The model is built on first use; a registration after that raises.

Together they are the SINGLE SOURCE OF TRUTH for:
- Property names (string keys for debugging/logging)
- Property integer keys (for efficient CBOR encoding over the mesh)
- Property types, access flags, and descriptions
- Initialization values for each property
- Symbolic constants (array-size limits, alarm states, etc.)
- C struct definitions (generated from these definitions)

=============================================================================
                         HOW TO ADD A NEW PROPERTY
=============================================================================

1. Find the feature set (NODE_FEATURE in features_core.py, ENVSNS_FEATURE in
   features_demo.py, a pack's in its own fragment)
2. Add a PropDescriptor to the 'properties' list:
   
   PropDescriptor(
       "myProp",                    # Name (used in CBOR and C)
       key=16,                      # Unique integer key within feature set
       prop_type=PropType.FLOAT,   # Data type
       access=PropAccess.READ,     # READ, WRITE, or RW
       description="My property",  # Shows as EOL comment in generated C
       init_value=0.0,             # Default value at startup
   ),

   A property only an application on the node carries takes app_only=True:
   the application's bundle registers it, and no compiled image is built
   with it (build_image_registry), so no C firmware reports or accepts a
   setting it does not act on. The gateway's model (get_registry()) and the
   schema a bundle carries keep it.

   Never reuse a key listed in the set's retired_keys (tombstones).
   Removing a property means adding its key to retired_keys.
   A new enum value never takes a number in its enum's `reserved` map: those
   are held for values defined elsewhere (another line of development, or an
   image already deployed).

3. Run: python features_desc.py --generate
   and, for the core and demo packs' sets (what node applications register):
   python features_desc.py --generate-mpy --output-dir ../firmware/python/gen/nodescale_features
4. The property will appear in features.h struct and be initialized in features.c

=============================================================================
                        HOW TO ADD A NEW FEATURE SET
=============================================================================

1. Pick the owning pack's fragment and a key from that pack's range in its
   allocation lock (the core's in shared/feature_allocation.lock.yaml, a
   pack's in packs/<pack>/feature_allocation.lock.yaml):
   FEATURE_KEY_MYFEAT = 65  # Unique within the core and this pack, forever

   A key is read in the namespace of the node's pack (app.pack) beside the
   core's (TheoryOfOps.md 5.3): the core's range is [1, 31] and no pack's set may take
   a core key; an application pack's sets take keys in [32, 0xEF], and two
   packs may use the same key. Set names stay unique across every pack.

2. Create the FeatureSet definition in that fragment:
   
   MYFEAT_FEATURE = FeatureSet(
       name="myfeat",
       key=FEATURE_KEY_MYFEAT,
       description="My new feature set for ...",
       properties=[
           PropDescriptor("prop1", 1, PropType.UINT32, PropAccess.RW,
                         description="First property"),
           # ... more properties
       ],
       # Optional: feature-specific constants
       constants=[
           Constant("MYFEAT_MAX_ITEMS", 10, "Maximum items"),
       ],
       # Optional: feature-specific enums
       enums=[
           EnumDef("myfeat_mode_t", "Operating modes", [
               EnumValue("MYFEAT_MODE_OFF", 0, "Disabled"),
               EnumValue("MYFEAT_MODE_ON", 1, "Enabled"),
           ]),
       ],
   )

3. Add it to the fragment's Fragment(feature_sets=[...]) list
4. A core set gets the next free position in FEATURE_SET_POSITIONS below
   (append only). An application pack's set gets none: a node that registers
   sets at run time reports it once registered, with no mask bit.
5. Record the key in the owning lock (a core set's position too, in
   shared/feature_allocation.lock.yaml)
6. Run: python features_desc.py --generate (a compiled set), or
   --generate-mpy (the modules an application registers from)
7. Use features_get_myfeat() in C code to access a compiled set

=============================================================================
                              USAGE EXAMPLES
=============================================================================

Gateway code (Python):
    from features_desc import encode_message, decode_message

    # Send message with integer keys (bandwidth-efficient)
    msg = encode_message({'node': {'uptime': 12345, 'batV': 3.7}})
    # Result: {1: {4: 12345, 5: 3.7}}

    # Receive and decode message to readable form
    decoded = decode_message({1: {4: 12345, 5: 3.7}})  
    # Result: {'node': {'uptime': 12345, 'batV': 3.7}}

C code generation:
    python features_desc.py --generate

    This generates features.h and features.c in the current directory.

One device image's data model (only the sets it carries):
    python features_desc.py --generate --role envnode --output-dir <dir>
    python features_desc.py --generate --sets node,pwr,envsns --output-dir <dir>

    python features_desc.py --generate --role envnode --nv-layout extended --output-dir <dir>

    From Python: generate_files(<dir>, registry=build_image_registry(role="envnode",
    nv_layout="extended")). --nv-layout names the image's NVM3 key layout
    (NV_LAYOUTS in feature_encoder.py); without it features.h names none, which only an
    image with an NV manager of its own builds with: the runtime's nv_mgr.h requires one.
    Each set keeps its key and its FEATURE_SET_POSITIONS bit, so the gateway
    reads the image like any other; only the C array ids are renumbered.
"""

import dataclasses
import importlib
import importlib.util
import os
import sys
from types import ModuleType
from typing import TYPE_CHECKING, Dict, FrozenSet, List, Optional, Tuple

# Import generic feature encoding infrastructure, and the framework's fragments
# below, from wherever this module itself was imported from. The gateway imports
# it as src.mesh.features_desc; the firmware and SIL builds run it as a script and
# tools import it as a top-level module beside its siblings. Keying on whether
# we are in a package, never on the package's name, keeps a renamed package
# (the gateway's src/ moved or renamed) on its own encoder, with no string to
# update; and keying on ourselves (rather than trying src.mesh first) keeps a
# script run against another
# tree -- a partial checkout, a scratch copy -- from quietly assembling the
# fragments of whichever gateway checkout happens to be importable, and keeps
# the fragments bound to the same encoder module objects as this file, so enum
# identity never splits.
if __package__:
    from .feature_encoder import *  # noqa: F403 -- the authoring API, feature_encoder.__all__
    _FRAGMENT_PACKAGE = __package__ + "."
else:
    from feature_encoder import *  # noqa: F403
    _FRAGMENT_PACKAGE = ""

if TYPE_CHECKING:  # the names the framework's fragments contribute, for static analysis
    from .features_core import *  # noqa: F401,F403
    from .features_demo import *  # noqa: F401,F403


# =============================================================================
#                         FRAGMENTS
# =============================================================================
# The framework's own fragments are always assembled: the core platform's
# first and the reference application's last. Any other pack's fragment is
# registered explicitly, by the program that carries the pack (the gateway) or
# by --fragment (the generator), before the data model is first used; the
# registered ones assemble between the two, in registration order. Order is
# load order: roles and shared global definitions are emitted in it, feature
# sets in position order.

_BUILTIN_HEAD = ("features_core",)
_BUILTIN_TAIL = ("features_demo",)


def _fragments_of(module: ModuleType) -> List[Fragment]:
    return [v for v in vars(module).values() if isinstance(v, Fragment)]


def _merge_names(module: ModuleType) -> None:
    """Re-export a fragment module's public names (``from features_desc import X``)."""
    for name, value in vars(module).items():
        if not name.isupper() or name.startswith("_"):
            continue
        if name in globals() and globals()[name] is not value:
            raise ImportError(f"data-model fragments both define {name} ({module.__name__} and an earlier one)")
        globals()[name] = value


_head = [importlib.import_module(_FRAGMENT_PACKAGE + name) for name in _BUILTIN_HEAD]
_tail = [importlib.import_module(_FRAGMENT_PACKAGE + name) for name in _BUILTIN_TAIL]
for _module in (*_head, *_tail):
    _merge_names(_module)
del _module

# Packs whose fragments every build carries: what node applications are built
# from (generate_mpy_files), so a build without any registered pack generates
# the same modules.
REQUIRED_PACKS: List[str] = [f.pack for m in (*_head, *_tail) for f in _fragments_of(m)]

_registered: List[ModuleType] = []

# The assembled data model: built on first use (get_registry(), the model's
# module constants, pack_enum()), never at import, so a product can register
# its packs' fragments first.
_registry: Optional[FeatureRegistry] = None


def register_fragment(module: ModuleType) -> None:
    """Add a pack's data-model fragment, before the data model is first used.

    ``module`` is the fragment's module object, imported by the caller. A
    module object rather than a path keeps the fragment bound to the same
    encoder module objects as this file, so enum identity never splits.
    Registering the same module again does nothing.

    The rule covers the compiled data model only: the fragments every reader
    of this module shares. Sets an application brings at run time are not
    registered here.

    Raises:
        RuntimeError: the data model has already been used. Every reader
            that came first would lack the fragment's sets and enums (an
            alarm catalog with none of the pack's alarms, say), and nothing else
            would say so.
        ValueError: the module defines no Fragment of this encoder.
    """
    if any(m is module for m in (*_head, *_registered, *_tail)):
        return
    if _registry is not None:
        raise RuntimeError(
            f"data-model fragment {module.__name__} registered after the data model was first used; "
            "register every pack's fragment before anything reads the model"
        )
    if not _fragments_of(module):
        raise ValueError(
            f"{module.__name__} defines no data-model Fragment (or one built with another copy of feature_encoder)"
        )
    _merge_names(module)
    _registered.append(module)


def _all_fragments() -> List[Fragment]:
    return [f for m in (*_head, *_registered, *_tail) for f in _fragments_of(m)]


# =============================================================================
#                         ENABLE-MASK POSITIONS
# =============================================================================
# Feature-set name -> node.featureMask bit. A set's bit is part of its wire
# identity, exactly like its key: bit N means the same set on every image, so
# an image built without some sets keeps every remaining set's bit and leaves
# gaps. APPEND ONLY -- never move or reuse a position (next free: 14), so
# every deployed mask keeps its meaning; recorded in the allocation
# lock, which the gateway's test_allocation_lock cross-checks. By name, not
# key: two packs may use one key (TheoryOfOps.md 5.3). A core set needs a position,
# and so does a set a role names, since a role's mask is built from its sets'
# bits (the reference application's envsns and blesns). Any other application
# pack set takes none: a node reports a registered set with no mask bit.
#
# These are the framework's sets. The bits in RESERVED_PACK_POSITIONS are left
# for other packs: a pack's fragment claims a bit by name for one of its sets
# (Fragment.positions), and no framework set takes them.

FEATURE_SET_POSITIONS: Dict[str, int] = {
    "node": 0,    # key 1
    "pwr": 5,      # key 6
    "tagctl": 8,   # key 9
    "envsns": 10,  # key 64
    "thrdnet": 11, # key 12
    "app": 12,     # key 13
    "blesns": 13,  # key 65
}

RESERVED_PACK_POSITIONS: FrozenSet[int] = frozenset({1, 2, 3, 4, 6, 7, 9})


# =============================================================================
#                         ASSEMBLY
# =============================================================================

def _positions(fragments: List[Fragment]) -> Dict[str, int]:
    """Every set's enable-mask bit: the framework's, then each fragment's claims.

    Raises:
        ValueError: a fragment claims a bit that is not reserved for packs, a
            bit another set holds, or a position for a set it does not define.
    """
    positions = dict(FEATURE_SET_POSITIONS)
    for f in fragments:
        own = {fs.name for fs in f.feature_sets}
        for name, bit in f.positions.items():
            if name not in own:
                raise ValueError(f"pack {f.pack!r} gives a position to {name!r}, which it does not define")
            if bit not in RESERVED_PACK_POSITIONS:
                raise ValueError(f"pack {f.pack!r} claims enable-mask bit {bit} for {name!r}; "
                                 f"a pack may claim only {sorted(RESERVED_PACK_POSITIONS)}")
            holder = next((n for n, b in positions.items() if b == bit), None)
            if holder is not None and holder != name:
                raise ValueError(f"enable-mask bit {bit} is held by {holder!r}; pack {f.pack!r} claims it for {name!r}")
            positions[name] = bit
    return positions


def _set_order(fs: FeatureSet, positions: Dict[str, int]) -> Tuple[int, int]:
    """Sets with a position by position, then those without by key."""
    if fs.name in positions:
        return (0, positions[fs.name])
    return (1, fs.key)


def _without_app_only(fs: FeatureSet) -> FeatureSet:
    """The set without its app_only properties (PropDescriptor.app_only).

    Raises:
        ValueError: a property the image keeps counts its elements in an
            app_only property.
    """
    dropped = {p.name for p in fs.properties if p.app_only}
    if not dropped:
        return fs
    kept = [p for p in fs.properties if not p.app_only]
    for p in kept:
        if p.count_field in dropped:
            raise ValueError(f"{fs.name}.{p.name} counts its elements in {p.count_field}, which is app_only")
    return dataclasses.replace(fs, properties=kept)


def _assemble(
    fragments: List[Fragment],
    set_names: Optional[List[str]] = None,
    nv_layout: Optional[NvLayout] = None,
    compiled: Optional[List[str]] = None,
    image: bool = False,
) -> FeatureRegistry:
    """Build a registry from fragments, optionally restricted to named sets.

    ``compiled`` names the sets the image compiles in when the rest of the
    model is registered at run time (FeatureRegistry). ``image`` builds a
    compiled image's model, which leaves out every app_only property.
    """
    sets = [fs for frag in fragments for fs in frag.feature_sets]
    if image:
        sets = [_without_app_only(fs) for fs in sets]
    if set_names is not None:
        wanted = set(set_names)
        sets = [fs for fs in sets if fs.name in wanted]
    all_positions = _positions(fragments)
    sets.sort(key=lambda fs: _set_order(fs, all_positions))
    present = {fs.name for fs in sets}
    if set_names is not None:
        # A conflict with a set the image does not carry can never trigger
        # (the image cannot enable it), and emitting it would name a
        # FEATURE_*_ENABLED macro the image does not define. Copies, so the
        # shared definitions keep their full rule set.
        sets = [
            dataclasses.replace(fs, conflicts=[c for c in fs.conflicts if c in present])
            if any(c not in present for c in fs.conflicts)
            else fs
            for fs in sets
        ]
    contributing = [f for f in fragments if any(fs.name in present for fs in f.feature_sets)]
    roles = [r for f in fragments for r in f.roles]
    if set_names is not None:
        # A subset keeps the presets it can express. The full assembly keeps
        # every role, so validate() still reports one naming an unknown set.
        roles = [r for r in roles if set(r.features) <= present]
    retired: Dict[int, str] = {}
    for f in fragments:
        retired.update(f.retired_feature_sets)
    positions = {fs.name: all_positions[fs.name] for fs in sets if fs.name in all_positions}
    packs = {fs.name: f.pack for f in fragments for fs in f.feature_sets if fs.name in present}
    return FeatureRegistry(
        sets,
        global_constants=[c for f in contributing for c in f.global_constants],
        global_enums=[e for f in contributing for e in f.global_enums],
        roles=roles,
        positions=positions,
        packs=packs,
        retired_feature_sets=retired,
        nv_layout=nv_layout,
        compiled=compiled,
    )


def _built() -> FeatureRegistry:
    """The assembled data model, built on first use; no fragment may join after."""
    global _registry
    if _registry is None:
        fragments = _all_fragments()
        _registry = _assemble(fragments)
        globals()["FRAGMENTS"] = fragments
    return _registry


def _model_fragments() -> List[Fragment]:
    """The fragments the built model was assembled from, in load order."""
    _built()
    return globals()["FRAGMENTS"]


def _all_packs_loaded(registry: FeatureRegistry) -> bool:
    """Every set with an enable-mask position is present, the pack-reserved ones included.

    Code that must tolerate an absent pack uses it to tell "not in this build"
    from a typo.
    """
    present = {fs.name for fs in registry.feature_sets}
    claimed = {registry.positions[name] for name in present if name in registry.positions}
    return all(name in present for name in FEATURE_SET_POSITIONS) and RESERVED_PACK_POSITIONS <= claimed


# The data model's module constants, computed from the registry on first
# access (PEP 562), which builds it:
#   FRAGMENTS            the assembled fragments, in load order
#   LOADED_PACKS         their packs
#   ALL_PACKS_LOADED     see _all_packs_loaded
#   FEATURE_SETS         every feature set, in position order
#   GLOBAL_ENUMS, GLOBAL_CONSTANTS
#                        shared across feature sets (from every fragment)
#   ROLES                named feature-set presets exposed via the C runtime so
#                        the CLI / gateway can pick a role by name (e.g.
#                        `features set envnode`). Always-on features (node,
#                        pwr) are OR'd in automatically. Each role is validated
#                        at codegen time against requires/conflicts.
#   RETIRED_FEATURE_SETS tombstones for feature-set keys: a key once handed
#                        out is never reallocated.
_MODEL_CONSTANTS = {
    "FRAGMENTS": lambda r: _model_fragments(),
    "LOADED_PACKS": lambda r: [f.pack for f in _model_fragments()],
    "ALL_PACKS_LOADED": _all_packs_loaded,
    "FEATURE_SETS": lambda r: list(r.feature_sets),
    "GLOBAL_ENUMS": lambda r: list(r.global_enums),
    "GLOBAL_CONSTANTS": lambda r: list(r.global_constants),
    "ROLES": lambda r: list(r.roles),
    "RETIRED_FEATURE_SETS": lambda r: dict(r.retired_feature_sets),
}


def __getattr__(name: str):
    if name in _MODEL_CONSTANTS:
        value = _MODEL_CONSTANTS[name](_built())
        globals()[name] = value
        return value
    if name.isupper():
        raise AttributeError(
            f"the data model has no {name!r}: is the fragment of the pack that defines it registered?"
        )
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


# =============================================================================
#                         MODULE-LEVEL API
# =============================================================================

def pack_enum(name: str) -> EnumDef:
    """A fragment's enum by its Python name, or an empty enum if its pack is absent.

    For code that must import on every product but only acts on a pack's
    devices (the gateway's alarm catalog, say, which names a pack's alarms).
    With the pack's fragment absent no device can carry its sets, so the
    vocabulary really is empty. With every fragment present an unknown name is
    a typo and raises, so a misspelling cannot hide behind an empty enum.
    """
    registry = _built()  # reading the model fixes it: no fragment may join after
    value = globals().get(name)
    if isinstance(value, EnumDef):
        return value
    if value is not None or _all_packs_loaded(registry):
        raise KeyError(f"no data-model enum named {name!r}")
    return EnumDef(name=name.lower(), description=f"{name}: its pack is not in this build", values=[])


def get_registry() -> FeatureRegistry:
    """Get the singleton FeatureRegistry instance for this application.

    It holds every set of every fragment present, opt-in ones included: it is
    what the gateway decodes with. The whole-model *image* is
    build_image_registry() with no selection.
    """
    return _built()


def _whole_image_sets() -> List[str]:
    """The sets the whole-model image carries: every set but the opt-in ones."""
    return [fs.name for fs in _built().feature_sets if not fs.opt_in]


def build_image_registry(
    sets: Optional[List[str]] = None,
    role: Optional[str] = None,
    nv_layout: Optional[str] = None,
    runtime_sets: bool = False,
) -> FeatureRegistry:
    """The data model of one device image: only the feature sets it carries.

    Pass the image's sets by name, or a role, which selects the role's sets
    plus the always-on ones.

    Identity stays global, so a gateway reads a subset image exactly as it
    reads a full one: each set keeps its key (``node.featSets`` lists keys)
    and its enable-mask bit (``node.featureMask`` bit N names the same set on
    every image; the image leaves gaps where its absent sets sit). Only the C
    array ids (``FEATURE_SET_*``) are renumbered densely, and they never leave
    the device. The generated ``features_validate_mask`` rejects any bit the
    image does not carry.

    No image carries an app_only property (PropDescriptor.app_only): only an
    application registers it, from its bundle. get_registry() keeps it.

    With neither, the result is the whole-model image: every set of every
    fragment present except the opt-in ones (FeatureSet.opt_in), which only an
    image that names them carries. That is what an image that names no sets
    compiles; leaving opt-in sets out of it means a new set for a new device
    can never change that image.

    ``nv_layout`` names the image's NVM3 key layout (a key of NV_LAYOUTS,
    ``extended``). It is emitted into features.h as FEATURES_NV_*, which the
    runtime's nv_mgr.h requires, and every NV property is checked against it.
    None emits nothing, for an image whose NV manager is its own.

    ``runtime_sets=True`` is the node core (TheoryOfOps.md 5.3): the image
    compiles in the named sets and knows no other, and an application registers
    its own sets while the image runs, each identified by the schema blob its
    bundle carries. The C output leaves node.featSets for the engine to fill
    with the sets present. The node core names only the core pack's sets, so a
    new application, in any pack, never needs a core release (TheoryOfOps.md 5.3).

    Raises:
        ValueError: both ``sets`` and ``role`` given; an unknown set, role or
            NV layout; an always-on set left out; a set whose ``requires`` is
            left out.
    """
    if sets is not None and role is not None:
        raise ValueError("pass either sets or role, not both")
    layout = None
    if nv_layout is not None:
        if nv_layout not in NV_LAYOUTS:
            raise ValueError(f"unknown NV layout {nv_layout!r}; layouts: {', '.join(sorted(NV_LAYOUTS))}")
        layout = NV_LAYOUTS[nv_layout]
    if runtime_sets and sets is None:
        raise ValueError("runtime sets need the compiled sets named with sets")
    registry = _built()
    fragments = _model_fragments()
    if sets is None and role is None:
        return _assemble(fragments, _whole_image_sets(), nv_layout=layout, image=True)

    known = [fs.name for fs in registry.feature_sets]
    if role is not None:
        match = next((r for r in registry.roles if r.name == role), None)
        if match is None:
            raise ValueError(
                f"unknown role {role!r}; roles in this build: {', '.join(r.name for r in registry.roles)}"
            )
        always_on = [fs.name for fs in registry.feature_sets if fs.always_on]
        sets = always_on + [name for name in match.features if name not in always_on]

    selected = list(dict.fromkeys(sets))
    unknown = [name for name in selected if name not in known]
    if unknown:
        raise ValueError(
            f"unknown feature set(s): {', '.join(unknown)}; sets in this build: {', '.join(known)}"
        )
    missing_always_on = [
        fs.name for fs in registry.feature_sets if fs.always_on and fs.name not in selected
    ]
    if missing_always_on:
        raise ValueError(f"always-on feature set(s) missing: {', '.join(missing_always_on)}")
    for fs in registry.feature_sets:
        if fs.name in selected:
            for req in fs.requires:
                if req not in selected:
                    if not runtime_sets:
                        raise ValueError(f"{fs.name} requires {req}, which the image leaves out")
    if runtime_sets:
        # The model is the compiled sets alone: an application's sets are its
        # own pack's, registered from its bundle. (The node core names only the
        # core pack's; a dev-kit image may compile an application's in C.)
        return _assemble(fragments, selected, nv_layout=layout, compiled=selected, image=True)
    return _assemble(fragments, selected, nv_layout=layout, image=True)


def encode_message(data: dict) -> dict:
    """Encode a complete message from string keys to integer keys."""
    return _built().encode_message(data)


def decode_message(data: dict) -> dict:
    """Decode a complete message from integer keys to string keys."""
    return _built().decode_message(data)


# =============================================================================
#                         MAIN ENTRY POINT
# =============================================================================

def _codegen(registry: FeatureRegistry):
    """The generator of ``registry``'s sources (feature_codegen.py).

    Imported here, from beside this module as the encoder is, so the gateway,
    which decodes with the data model alone, never loads the generator.
    """
    if __package__:
        from .feature_codegen import FeatureCodegen
    else:
        from feature_codegen import FeatureCodegen
    return FeatureCodegen(registry)


def load_fragment_file(path: str) -> ModuleType:
    """Import a fragment file as the top-level module its name gives.

    For the command line (--fragment) and for tools that import this file as
    a top-level module: both use the top-level feature_encoder module, and a
    fragment imported as a top-level module binds to that same module object.
    The gateway imports its packs' fragments from their packages instead.
    """
    name = os.path.splitext(os.path.basename(path))[0]
    loaded = sys.modules.get(name)
    if loaded is not None and os.path.realpath(getattr(loaded, "__file__", "")) == os.path.realpath(path):
        return loaded
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load {path} as a Python module")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def main():
    import argparse
    
    parser = argparse.ArgumentParser(
        description="Feature set definitions and C code generator",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  python features_desc.py --generate          Generate features.h and features.c
  python features_desc.py --test              Run self-tests
  python features_desc.py --generate --role envnode --output-dir out
                                              One image: the role's sets only
  python features_desc.py --generate --sets node,pwr,envsns --output-dir out
                                              One image: exactly these sets
  python features_desc.py --generate --role envnode --nv-layout extended --output-dir out
                                              ... with the image's NV key layout
  python features_desc.py --generate --sets node,pwr,thrdnet,app --nv-layout extended --runtime-sets
                                              The node core: the rest registered at run time
  python features_desc.py --generate-mpy --output-dir firmware/python/gen/nodescale_features
                                              The modules applications register sets from
  python features_desc.py --wire-table        The model's keys, positions, types and access
  python features_desc.py --fragment <pack fragment> --generate --sets node,pwr,<pack sets> ...
                                              An image with a pack's sets: its fragment added
"""
    )
    parser.add_argument(
        "--generate", action="store_true",
        help="Generate features.h and features.c files"
    )
    parser.add_argument(
        "--test", action="store_true",
        help="Run lookup API tests"
    )
    parser.add_argument(
        "--output-dir", type=str, default=".",
        help="Output directory for generated files (default: current directory)"
    )
    parser.add_argument(
        "--allow-oversize", action="store_true",
        help="Demote fget size-budget errors to warnings during --generate"
    )
    image = parser.add_mutually_exclusive_group()
    image.add_argument(
        "--sets", type=str, default=None,
        help="Emit only these feature sets (comma-separated names, always-on "
             "sets included): one device image's data model"
    )
    image.add_argument(
        "--role", type=str, default=None,
        help="Emit only this role's feature sets plus the always-on ones"
    )
    parser.add_argument(
        "--nv-layout", choices=sorted(NV_LAYOUTS), default=None,
        help="Emit this NVM3 key layout into features.h (FEATURES_NV_*) and check "
             "every NV property against it; omitted, features.h names none (the runtime's nv_mgr.h "
             "requires one)"
    )
    parser.add_argument(
        "--runtime-sets", action="store_true",
        help="Compile in only the --sets named; every other set of the model is "
             "registered by an application at run time (the node core)"
    )
    parser.add_argument(
        "--fragment", action="append", default=[], metavar="PATH",
        help="Add this pack's data-model fragment (a features_<pack>.py file); "
             "repeatable. The framework's fragments (core, demo) are always in"
    )
    parser.add_argument(
        "--wire-table", action="store_true",
        help="Print the keys, enable-mask positions, types and access of every set and "
             "property of the model, one line each, to compare two trees"
    )
    parser.add_argument(
        "--generate-mpy", action="store_true",
        help="Write the Python modules applications register sets with "
             "(nodescale_features/<set>.py, TheoryOfOps.md 5.4) into --output-dir"
    )
    args = parser.parse_args()

    for path in args.fragment:
        try:
            register_fragment(load_fragment_file(path))
        except (OSError, ImportError, ValueError) as exc:
            parser.error(f"--fragment {path}: {exc}")

    try:
        registry = build_image_registry(
            sets=[n.strip() for n in args.sets.split(",") if n.strip()] if args.sets else None,
            role=args.role,
            nv_layout=args.nv_layout,
            runtime_sets=args.runtime_sets,
        )
    except ValueError as exc:
        parser.error(str(exc))

    if args.test:
        run_tests()
        return

    if args.wire_table:
        print("\n".join(get_registry().wire_table()))
        return

    if args.generate_mpy:
        generate_mpy_files(args.output_dir)
        return

    if args.generate:
        generate_files(args.output_dir, allow_oversize=args.allow_oversize, registry=registry)
        return

    # Default: show help
    parser.print_help()


def run_tests():
    """Run self-tests for the lookup API."""
    print("Testing lookup API...")
    registry = _built()
    
    # Test property key lookups
    assert registry.get_key('node', 'uptime') == 4
    assert registry.get_name('node', 4) == 'uptime'
    assert registry.get_feature_key('node') == FEATURE_KEY_NODE
    assert registry.get_feature_name(FEATURE_KEY_NODE) == 'node'
    
    # Every assembled set, a registered pack's included, looks up by name
    for name, fs in registry.features.items():
        assert registry.get_feature_key(name) == fs.key
    
    # Test encoding/decoding
    test_data = {'node': {'uptime': 12345, 'meshRssi': -85}}
    encoded = encode_message(test_data)
    print(f"  Encoded: {encoded}")
    decoded = decode_message(encoded)
    print(f"  Decoded: {decoded}")
    assert decoded == test_data
    
    # Test validation
    errors, warnings = registry.validate()
    if errors:
        print(f"\n  Validation ERRORS:")
        for e in errors:
            print(f"    {e}")
    if warnings:
        print(f"\n  Validation warnings:")
        for w in warnings:
            print(f"    {w}")
    
    print("\nAll tests passed!")


def generate_files(output_dir: str, allow_oversize: bool = False,
                   registry: Optional[FeatureRegistry] = None):
    """Generate features.h and features.c files.

    If allow_oversize is True, fget size-budget violations are demoted from
    errors to warnings (prefixed [ALLOW-OVERSIZE]). Otherwise they abort
    generation alongside any other validation errors.

    ``registry`` is the data model to emit -- one device image's, from
    build_image_registry() -- and defaults to the whole-model image.
    """
    if registry is None:
        registry = build_image_registry()
    # Schema validation (types, keys, requires/conflicts, …)
    errors, warnings = registry.validate()

    # fget payload sizing — separate pass so we can apply --allow-oversize
    size_errors, size_warnings = registry.validate_sizes()
    warnings.extend(size_warnings)
    if allow_oversize:
        for e in size_errors:
            warnings.append(f"[ALLOW-OVERSIZE] {e}")
    else:
        errors.extend(size_errors)

    if warnings:
        print("Warnings:", file=sys.stderr)
        for w in warnings:
            print(f"  {w}", file=sys.stderr)

    if errors:
        print("ERRORS - generation aborted:", file=sys.stderr)
        for e in errors:
            print(f"  {e}", file=sys.stderr)
        sys.exit(1)

    # Print stats + sizing report
    registry.print_stats()
    registry.print_sizes()
    
    # A device build may name a directory nothing has created yet.
    os.makedirs(output_dir, exist_ok=True)
    codegen = _codegen(registry)

    # Generate header
    header_path = os.path.join(output_dir, "features.h")
    with open(header_path, "w", newline="\n") as f:
        f.write(codegen.generate_header())
    print(f"Generated: {header_path}", file=sys.stderr)

    # Generate source
    source_path = os.path.join(output_dir, "features.c")
    with open(source_path, "w", newline="\n") as f:
        f.write(codegen.generate_source())
    print(f"Generated: {source_path}", file=sys.stderr)
    
    print("\nGeneration complete!", file=sys.stderr)


def generate_mpy_files(output_dir: str) -> None:
    """Write nodescale_features/<set>.py for every set of the required packs (5.4).

    ``output_dir`` is the package directory itself (for the tree,
    firmware/python/gen/nodescale_features). Core sets get modules too: an
    application that takes ``pwr`` over registers it like its own, and reads a
    core set's keys from its module. A registered product pack's sets get
    none: node applications are not built from them, and they stay with their
    pack. Files of sets no longer generated are removed.
    """
    registry = get_registry()
    errors, warnings = registry.validate()
    if errors:
        print("ERRORS - generation aborted:", file=sys.stderr)
        for e in errors:
            print(f"  {e}", file=sys.stderr)
        sys.exit(1)
    codegen = _codegen(registry)
    os.makedirs(output_dir, exist_ok=True)
    wanted = {"__init__.py"}
    init_path = os.path.join(output_dir, "__init__.py")
    with open(init_path, "w", newline="\n") as f:
        f.write(
            "# nodescale_features: AUTO-GENERATED by python shared/features_desc.py --generate-mpy\n"
            '"""The data model\'s feature sets, one module each (TheoryOfOps.md 5.4)."""\n'
        )
    packs = [f for f in _model_fragments() if f.pack in REQUIRED_PACKS]
    wanted_sets = {(f.pack, fs.key) for f in packs for fs in f.feature_sets}
    for fs in registry.feature_sets:
        if (registry.pack_of(fs.name), fs.key) not in wanted_sets:
            continue
        name = f"{fs.name}.py"
        wanted.add(name)
        with open(os.path.join(output_dir, name), "w", newline="\n") as f:
            f.write(codegen.generate_mpy_module(fs))
    for stale in sorted(set(os.listdir(output_dir)) - wanted):
        if stale.endswith(".py"):
            os.remove(os.path.join(output_dir, stale))
    print(f"Generated {len(wanted)} modules in {output_dir}", file=sys.stderr)


if __name__ == "__main__":
    main()
