#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

#
# build.sh — build the firmware images
#
# Usage:
#   ./build.sh [project|all] [--clean] [--flash] [--release] [--require-margin]
#
# A project is a CMake project the port's toolchain generates. This script
# lists the framework's (the reference node's images and their dev-kit builds,
# below). A build may add its own projects through product-projects.sh beside
# it (or the file FIRMWARE_PRODUCT_PROJECTS names), an optional extension
# point. Without that file, only the framework's projects build. A project whose registry lists it but whose
# folder is missing is refused by name.
#
# Runs on bash 3.2 (macOS's /bin/bash): no associative arrays, no GNU-only
# coreutils flags.
#
# Examples:
#   ./build.sh all                  Build every project (debug)
#   ./build.sh wp2_fg25_app         Build the main SoC's application (debug)
#   ./build.sh wp2_fg25_app --release   Build optimized release
#   ./build.sh wp2_mg24_rcp_ot      Build the Thread RCP
#   ./build.sh wp2_fg25_rcp_wisun   Build the Wi-SUN RCP
#   ./build.sh wp2_fg25_hat_relay   Build the HAT FG25's relay to its MG24
#   ./build.sh dk_fg25_app          Build wp2_fg25_app for the xG25 dev kit (BRD4270B)
#   ./build.sh dk_mg24_app          Build a Thread envsensor node for the xG24 dev kit (BRD2606A)
#   ./build.sh wp2_fg25_boot_app --clean   Clean then build
#   ./build.sh wp2_fg25_app --flash        Build and flash
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ── Project Registry ──────────────────────────────────────────────
# Plain functions over `case`, not associative arrays: macOS ships bash 3.2,
# which has no `declare -A`, and this script must run there.
#
# Two registries: the framework's images, here, and an optional extension
# registry through which a build may add its own projects, sourced from
# product-projects.sh beside this script (or the file FIRMWARE_PRODUCT_PROJECTS
# names) when there is one. Each project's folder is relative to the folder of
# the registry that lists it.

# The framework's images: the reference node's application, coprocessor, RCP
# and bootloader images, and its applications on the two chips' dev kits. Their
# projects are in ports/<board>/, beside this folder.
FRAMEWORK_PROJECT_NAMES=(wp2_mg24_rcp_ot wp2_fg25_app wp2_mg24_app wp2_fg25_boot_app wp2_mg24_boot_app
                    wp2_fg25_rcp_wisun wp2_fg25_boot_rcp wp2_mg24_boot_rcp wp2_fg25_hat_relay
                    dk_fg25_app dk_mg24_app)
# Bootloaders first, then the applications.
FRAMEWORK_BUILD_ORDER=(wp2_mg24_rcp_ot wp2_fg25_boot_app wp2_mg24_boot_app wp2_fg25_app wp2_mg24_app
                  wp2_fg25_boot_rcp wp2_mg24_boot_rcp wp2_fg25_rcp_wisun wp2_fg25_hat_relay
                  dk_fg25_app dk_mg24_app)

framework_project_dir() {
    case "$1" in
        wp2_mg24_rcp_ot)    echo "../ports/wp2/wp2_mg24_rcp_ot/wp2_mg24_rcp_ot_cmake" ;;
        wp2_fg25_rcp_wisun) echo "../ports/wp2/wp2_fg25_rcp_wisun/wp2_fg25_rcp_wisun_cmake" ;;
        wp2_fg25_hat_relay) echo "../ports/wp2/wp2_fg25_hat_relay/wp2_fg25_hat_relay_cmake" ;;
        wp2_fg25_app)      echo "../ports/wp2/wp2_fg25_app/wp2_fg25_app_cmake" ;;
        wp2_mg24_app)      echo "../ports/wp2/wp2_mg24_app/wp2_mg24_app_cmake" ;;
        wp2_fg25_boot_app) echo "../ports/wp2/wp2_fg25_boot_app/wp2_fg25_boot_app_cmake" ;;
        wp2_mg24_boot_app) echo "../ports/wp2/wp2_mg24_boot_app/wp2_mg24_boot_app_cmake" ;;
        wp2_fg25_boot_rcp) echo "../ports/wp2/wp2_fg25_boot_rcp/wp2_fg25_boot_rcp_cmake" ;;
        wp2_mg24_boot_rcp) echo "../ports/wp2/wp2_mg24_boot_rcp/wp2_mg24_boot_rcp_cmake" ;;
        dk_fg25_app)       echo "../ports/dk_fg25/dk_fg25_app/dk_fg25_app_cmake" ;;
        dk_mg24_app)       echo "../ports/dk_mg24/dk_mg24_app/dk_mg24_app_cmake" ;;
        *) return 1 ;;
    esac
}
framework_bootloader_dir() {
    case "$1" in
        wp2_fg25_boot_app) echo "../ports/wp2/wp2_fg25_boot_app" ;;
        wp2_mg24_boot_app) echo "../ports/wp2/wp2_mg24_boot_app" ;;
        wp2_fg25_boot_rcp) echo "../ports/wp2/wp2_fg25_boot_rcp" ;;
        wp2_mg24_boot_rcp) echo "../ports/wp2/wp2_mg24_boot_rcp" ;;
        *) return 1 ;;
    esac
}
framework_device_part() {
    case "$1" in
        wp2_fg25_app|wp2_fg25_boot_app|wp2_fg25_rcp_wisun|wp2_fg25_boot_rcp|wp2_fg25_hat_relay)
                     echo "EFR32FG25A221F1920IM56" ;;
        wp2_mg24_rcp_ot|wp2_mg24_app|wp2_mg24_boot_app|wp2_mg24_boot_rcp)
                     echo "EFR32MG24A010F1024IM40" ;;
        dk_fg25_app) echo "EFR32FG25B222F1920IM56" ;;
        dk_mg24_app) echo "EFR32MG24B210F1536IM48" ;;
        *) return 1 ;;
    esac
}
# "<prefix> <version macro> <device_config.h>" for an application whose
# release build also writes a .gbl (build_gbl).
framework_gbl() {
    case "$1" in
        wp2_fg25_app) echo "main FW_MAIN_VERSION ../ports/wp2/wp2_fg25_app/device_config.h" ;;
        wp2_mg24_app) echo "coproc FW_COPROC_VERSION ../ports/wp2/wp2_mg24_app/device_config.h" ;;
        *) return 1 ;;
    esac
}
# Projects whose target is the radio board on a WSTK (the adapter's own
# MCU), not a board attached through its debug-out header.
framework_onboard_target() {
    case "$1" in
        dk_fg25_app|dk_mg24_app) return 0 ;;
        *) return 1 ;;
    esac
}

# The extension registry, when there is one. It defines the same functions
# with a product_ prefix and the PRODUCT_ arrays; these defaults list nothing.
PRODUCT_PROJECT_NAMES=()
PRODUCT_BUILD_ORDER=()
product_project_dir() { return 1; }
product_bootloader_dir() { return 1; }
product_device_part() { return 1; }
product_gbl() { return 1; }
product_onboard_target() { return 1; }
PRODUCT_REGISTRY="${FIRMWARE_PRODUCT_PROJECTS:-$SCRIPT_DIR/product-projects.sh}"
PRODUCT_DIR=""
if [[ -f "$PRODUCT_REGISTRY" ]]; then
    PRODUCT_DIR="$(cd "$(dirname "$PRODUCT_REGISTRY")" && pwd)"
    # shellcheck source=product-projects.sh
    source "$PRODUCT_REGISTRY"
fi

# Every project name, for usage text and for walking all of them. (An empty
# array's "${a[@]}" is an unbound variable to bash 3.2 under set -u.)
PROJECT_NAMES=(${PRODUCT_PROJECT_NAMES[@]+"${PRODUCT_PROJECT_NAMES[@]}"} "${FRAMEWORK_PROJECT_NAMES[@]}")
BUILD_ORDER=(${PRODUCT_BUILD_ORDER[@]+"${PRODUCT_BUILD_ORDER[@]}"} "${FRAMEWORK_BUILD_ORDER[@]}")

# name -> cmake dir, relative to project_root; fails for an unknown name.
project_dir() { product_project_dir "$1" || framework_project_dir "$1"; }
# The folder that the registry listing project $1 is relative to.
project_root() {
    if product_project_dir "$1" >/dev/null; then echo "$PRODUCT_DIR"; else echo "$SCRIPT_DIR"; fi
}
# The absolute cmake dir of project $1, without "..": a framework project's
# folder is named from this one (../ports/...), and CMake and the build
# report should see the plain path.
project_path() {
    local p
    p="$(project_root "$1")/$(project_dir "$1")"
    if [[ -d "$p" ]]; then (CDPATH='' cd -- "$p" && pwd); else echo "$p"; fi
}
bootloader_dir() { product_bootloader_dir "$1" || framework_bootloader_dir "$1"; }
device_part() { product_device_part "$1" || framework_device_part "$1"; }
gbl_spec() { product_gbl "$1" || framework_gbl "$1"; }
onboard_target() { product_onboard_target "$1" || framework_onboard_target "$1"; }

# The project folder (its cmake dir's parent, e.g. wp2_fg25_app) of project
# $1, relative to its registry, when this tree does not have it. Fails when
# the folder is present.
absent_project() {
    local dir
    dir=$(project_dir "$1")
    dir="${dir%/*}"
    [[ -d "$(project_root "$1")/$dir" ]] && return 1
    echo "$dir"
}

# ── Color helpers ─────────────────────────────────────────────────
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
BOLD='\033[1m'
NC='\033[0m'

info()  { echo -e "${CYAN}[INFO]${NC} $*"; }
ok()    { echo -e "${GREEN}[OK]${NC} $*"; }
warn()  { echo -e "${YELLOW}[WARN]${NC} $*"; }
err()   { echo -e "${RED}[ERROR]${NC} $*" >&2; }

# ── Toolchain pin ─────────────────────────────────────────────────
# pkg.slt pins every version. The pinned SDK ships its release
# libraries LTO-built with GCC 14.2.rel1; GCC 12 is not a supported toolchain for
# them, so the version is resolved explicitly rather than by whichever
# gcc-arm-none-eabi `slt where` happens to pick when several are installed.
source "$SCRIPT_DIR/tools/sdk_fetch.sh"
source "$SCRIPT_DIR/tools/slc_generate.sh"
ARM_GCC_VERSION=$(sdk_pin gcc-arm-none-eabi)
ARM_GCC_MIN_MAJOR=14

# The SDK: SISDK_DIR when set, else the one pkg.slt pins, fetched through slt
# when it is not installed.
resolve_sdk() {
    [[ -n "${SISDK_DIR:-}" ]] && return 0
    sdk_resolve || return 1
    # An slt sdk_fetch downloaded resolves the tools below too.
    [[ "$SDK_FETCH_SLT" != */* ]] || export PATH="${SDK_FETCH_SLT%/*}:$PATH"
    export SISDK_DIR="$SIMPLICITY_SDK_DIR"
    info "SDK: $SISDK_DIR"
}

# ── Resolve SLT-installed tools ──────────────────────────────────
resolve_slt_tools() {
    command -v slt &>/dev/null || return 0

    # ARM GCC: set ARM_GCC_DIR from slt if not already set. ARM_GCC_DIR stays an
    # honored override, but check_prerequisites gates its GCC version so a stale
    # one (e.g. a ~/.bashrc still exporting the 12.2 tree) fails loudly instead
    # of silently building the pinned SDK with an unsupported compiler.
    if [[ -z "${ARM_GCC_DIR:-}" ]]; then
        local slt_gcc
        slt_gcc=$(slt where "gcc-arm-none-eabi/$ARM_GCC_VERSION" 2>/dev/null) \
            && [[ -n "$slt_gcc" ]] && export ARM_GCC_DIR="$slt_gcc"
    fi

    # cmake, ninja, commander: the pinned slt install's folder goes ahead on PATH
    # when the tool is not already there.
    for tool in cmake ninja commander; do
        if ! command -v "$tool" &>/dev/null; then
            local tool_dir
            tool_dir=$(sdk_tool_dir "$tool") || continue
            export PATH="$tool_dir:$PATH"
        fi
    done
}

# ── Prerequisite checks ──────────────────────────────────────────
check_prerequisites() {
    local fail=0

    # The SDK first: on a machine with none, its fetch installs the tools too.
    resolve_sdk || fail=1
    resolve_slt_tools

    # ARM GCC
    if [[ -z "${ARM_GCC_DIR:-}" ]]; then
        err "ARM_GCC_DIR not set and slt could not resolve gcc-arm-none-eabi/$ARM_GCC_VERSION."
        err "  slt install gcc-arm-none-eabi/$ARM_GCC_VERSION"
        err "or point ARM_GCC_DIR at a GCC $ARM_GCC_MIN_MAJOR+ arm-none-eabi toolchain."
        fail=1
    elif [[ ! -x "$ARM_GCC_DIR/bin/arm-none-eabi-gcc" ]]; then
        err "arm-none-eabi-gcc not found at $ARM_GCC_DIR/bin/"
        fail=1
    else
        local gcc_ver gcc_major
        gcc_ver=$("$ARM_GCC_DIR/bin/arm-none-eabi-gcc" --version | head -1)
        gcc_major=$("$ARM_GCC_DIR/bin/arm-none-eabi-gcc" -dumpversion | cut -d. -f1)
        info "GCC: $gcc_ver"
        if [[ ! "$gcc_major" =~ ^[0-9]+$ ]] || (( gcc_major < ARM_GCC_MIN_MAJOR )); then
            err "GCC $gcc_major is too old for Simplicity SDK $(sdk_pin simplicity-sdk) — its release"
            err "libraries are LTO-built with GCC $ARM_GCC_VERSION and will not link."
            err "  ARM_GCC_DIR=$ARM_GCC_DIR"
            err "Unset ARM_GCC_DIR (it is honored ahead of slt) or point it at:"
            err "  $(slt where "gcc-arm-none-eabi/$ARM_GCC_VERSION" 2>/dev/null || echo "slt install gcc-arm-none-eabi/$ARM_GCC_VERSION")"
            fail=1
        fi
    fi

    # CMake
    if ! command -v cmake &>/dev/null; then
        err "cmake not found. Install cmake 3.25+"
        fail=1
    else
        local cmake_ver
        cmake_ver=$(cmake --version | head -1)
        info "CMake: $cmake_ver"
    fi

    # Ninja
    if ! command -v ninja &>/dev/null; then
        err "ninja not found. Install ninja-build"
        fail=1
    else
        info "Ninja: $(ninja --version)"
    fi

    # Commander (optional — only required for bootloader CRC and flash)
    # Commander leads its --version output with a blank line, so report the
    # first non-empty line rather than the first line.
    if command -v commander &>/dev/null; then
        info "Commander: $(commander --version 2>&1 | awk 'NF{print; exit}')"
    elif command -v commander-cli &>/dev/null; then
        info "Commander: $(commander-cli --version 2>&1 | awk 'NF{print; exit}')"
    else
        warn "commander not found — bootloader CRC and flashing unavailable"
    fi

    if [[ $fail -ne 0 ]]; then
        err "Prerequisites not met. Aborting."
        exit 1
    fi
}

# ── Find commander binary ────────────────────────────────────────
find_commander() {
    if command -v commander &>/dev/null; then
        echo "commander"
    elif command -v commander-cli &>/dev/null; then
        echo "commander-cli"
    else
        return 1
    fi
}

# ── Verify the WSTK adapter is in MCU mode ───────────────────────
# A dev kit's radio board is the WSTK's own target: in OUT mode commander
# would program whatever hangs off the debug-out header instead.
check_dbgmode_mcu() {
    local cmd="$1"
    local out
    if ! out=$("$cmd" adapter dbgmode 2>&1); then
        warn "Could not query adapter debug mode — proceeding anyway"
        warn "$out"
        return 0
    fi
    if grep -qw 'MCU' <<<"$out"; then
        return 0
    fi
    err "Adapter is not in MCU mode — would not flash the WSTK's radio board."
    err "Current adapter status:"
    err "$out"
    err "Fix it with:  $cmd adapter dbgmode MCU"
    return 1
}

# ── Verify the WSTK adapter is in OUT mode ───────────────────────
# Every other flash target in this script is an external board; if the
# adapter is in any other mode commander silently programs the
# WSTK's on-board MCU instead of the attached chip.
check_dbgmode_out() {
    local cmd="$1"
    local out
    if ! out=$("$cmd" adapter dbgmode 2>&1); then
        warn "Could not query adapter debug mode — proceeding anyway"
        warn "$out"
        return 0
    fi
    # All other documented modes (MCU, IN, OFF, MINI, AUTO) lack the
    # substring "OUT", so a whole-word match is robust across the
    # phrasing differences between commander and commander-cli.
    if grep -qw 'OUT' <<<"$out"; then
        return 0
    fi
    err "Adapter is not in OUT mode — would flash the WSTK on-board MCU instead of the attached target."
    err "Current adapter status:"
    err "$out"
    err "Fix it with:  $cmd adapter dbgmode OUT"
    return 1
}

# ── Output artifact basename for a project ───────────────────────
output_basename() {
    local name="$1"
    basename "$(project_dir "$name")" | sed 's/_cmake$//'
}

# ── Discard a build dir pinned to a different toolchain ──────────
# CMake records the detected compiler in CMakeFiles/<ver>/CMakeCCompiler.cmake
# and reuses it on every later configure, so neither the pin in toolchain.cmake
# nor ARM_GCC_DIR can move an existing build dir onto another GCC. A build dir
# configured against another GCC keeps compiling and linking with it whatever
# ARM_GCC_DIR (and this script's version gate) says, and the only symptom is an
# LTO bytecode version mismatch against the SDK's prebuilt release archives:
#   lto1: fatal error: bytecode stream in file 'libbgapi_command.a' generated
#         with LTO version 14.0 instead of the expected 12.0
# Wipe the directory instead so the next configure re-detects the pinned GCC.
# The path with every symlink resolved, whether or not it exists (GNU
# `realpath -m`, which macOS lacks).
canonical_path() {
    python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1" 2>/dev/null
}

discard_stale_toolchain_cache() {
    local build_dir="$1"
    [[ -n "${ARM_GCC_DIR:-}" ]] || return 0

    local want cached f
    want=$(canonical_path "$ARM_GCC_DIR/bin/arm-none-eabi-gcc") || return 0

    for f in "$build_dir"/CMakeFiles/*/CMakeCCompiler.cmake; do
        [[ -f "$f" ]] || continue
        cached=$(sed -n 's/^set(CMAKE_C_COMPILER "\(.*\)")$/\1/p' "$f" | head -1)
        [[ -n "$cached" ]] || continue
        cached=$(canonical_path "$cached") || continue
        [[ "$cached" == "$want" ]] && continue

        warn "Build dir was configured with a different toolchain — reconfiguring from scratch."
        warn "  cached: $cached"
        warn "  pinned: $want"
        rm -rf "$build_dir"
        return 0
    done
}

# True if the project's CMakePresets.json names this build preset (plain grep:
# macOS's bash 3.2 and no jq on a bare machine).
has_build_preset() {
    grep -q "\"name\": *\"$2\"" "$1/CMakePresets.json" 2>/dev/null
}

# ── Build a single project ───────────────────────────────────────
# Variant builds (e.g. batdrain) use:
#   - configure preset:    project-<variant>
#   - build preset name:   debug-<variant>      (configuration is still "debug")
#   - binary dir:          <full_path>/build-<variant>/debug
# and skip GBL emission. Default builds keep their original layout. A project that
# defines a release-<variant> build preset (a board revision's, say) can also
# build its variant with --release, into build-<variant>/release.
build_project() {
    local name="$1"
    local clean="${2:-false}"
    local build_preset="${3:-debug}"
    local compile_commands="${4:-false}"
    local variant="${5:-}"
    local full_path
    full_path=$(project_path "$name")

    # A framework project's generated output is made at build (tools/slc_generate.sh).
    if ! product_project_dir "$name" >/dev/null; then
        slc_generate "${full_path%/*}" "$SISDK_DIR" || { err "slc generate failed for $name"; return 1; }
    fi
    if [[ ! -d "$full_path" ]]; then
        err "CMake directory not found: $full_path"
        err "Run 'slc generate' first for project '$name'"
        return 1
    fi

    local configure_preset="project"
    local build_preset_name="$build_preset"
    local binary_dir_name="build"
    local config_name="$build_preset"
    local label="$build_preset"

    if [[ -n "$variant" ]]; then
        configure_preset="project-${variant}"
        build_preset_name="debug-${variant}"
        binary_dir_name="build-${variant}"
        config_name="debug"
        label="debug-${variant}"
        if [[ "$build_preset" == "release" ]]; then
            if ! has_build_preset "$full_path" "release-${variant}"; then
                err "$name has no release-${variant} build preset: --variant ${variant} is debug-only there"
                return 1
            fi
            build_preset_name="release-${variant}"
            config_name="release"
            label="release-${variant}"
        fi
    fi

    echo ""
    echo -e "${BOLD}━━━ Building: $name ($label) ━━━${NC}"
    info "CMake dir: $(project_dir "$name")"

    # Clean if requested
    if [[ "$clean" == "true" && -d "$full_path/$binary_dir_name" ]]; then
        info "Cleaning build directory..."
        rm -rf "$full_path/$binary_dir_name"
    fi

    discard_stale_toolchain_cache "$full_path/$binary_dir_name"

    # Configure. build_project is always called from an `if`, which disables
    # `set -e` for its whole body — so every fallible step below checks its own
    # status explicitly. Without that, a failed configure or link would fall
    # through to the artifact check, and a *stale* .s37 would report [OK].
    info "Configuring..."
    local cmake_args=(--preset "$configure_preset" -S "$full_path")
    if [[ "$compile_commands" == "true" ]]; then
        cmake_args+=(-DCMAKE_EXPORT_COMPILE_COMMANDS=ON)
    fi
    local configure_log
    if ! configure_log=$(cmake "${cmake_args[@]}" 2>&1); then
        err "Configure failed for $name ($label):"
        echo "$configure_log" >&2
        return 1
    fi
    tail -5 <<<"$configure_log"

    # Build
    info "Building..."
    if ! (cd "$full_path" && cmake --build --preset "$build_preset_name"); then
        err "Build failed for $name ($label)"
        return 1
    fi

    # Find output artifacts
    local project_basename
    project_basename=$(output_basename "$name")
    local build_out="$full_path/$binary_dir_name/$config_name"

    if [[ -f "$build_out/$project_basename.s37" ]]; then
        ok "Built: $project_basename.s37 ($label)"
        ls -lh "$build_out/$project_basename".{s37,hex,bin,out} 2>/dev/null | \
            awk '{printf "  %-40s %s\n", $NF, $5}'
        report_size "$build_out/$project_basename.out"
        check_flash_margin "$name" "$build_out/$project_basename.out" "$build_out/$project_basename.map" || return 1
    else
        err "Build output not found in $binary_dir_name/$config_name/"
        return 1
    fi

    # Bootloader CRC post-build
    if bootloader_dir "$name" >/dev/null; then
        bootloader_crc "$name" "$build_out/$project_basename.out"
    fi

    # GBL generation for release builds of app projects (variant builds skip GBL).
    if [[ -z "$variant" && "$build_preset" == "release" ]]; then
        build_gbl "$name" "$build_out/$project_basename.s37"
    fi
}

# ── Section sizes, classified by load address ────────────────────
# Reported per address range rather than from `size`'s text/data/bss columns,
# because those columns are misleading on the pinned SDK: its linker
# script places .nvm and .internal_storage in a NOLOAD "DUMMY" region, and
# `size` folds NOLOAD sections into bss. On wp2_fg25_app that puts 40 KB of
# NVM3 in the bss column, which would read as 40 KB of static RAM.
report_size() {
    local out_file="$1"
    local size_util="${ARM_GCC_DIR:-}/bin/arm-none-eabi-size"
    [[ -f "$out_file" && -x "$size_util" ]] || return 0
    "$size_util" -A "$out_file" | awk '
        NF == 3 && $2 ~ /^[0-9]+$/ && $3 ~ /^[0-9]+$/ {
            name = $1; size = $2; addr = $3
            if (addr >= 134217728 && addr < 136314880)      flash += size   # 0x08000000..0x08200000
            else if (addr >= 536870912 && addr < 537919488) {               # 0x20000000..0x20100000
                # The heap is sized to whatever RAM is left over, so it absorbs
                # every static-RAM change and makes a plain RAM total useless for
                # spotting regressions. Reported separately: static RAM is the
                # number that moves, heap is the headroom left.
                if (name ~ /heap/) heap += size; else ram += size
            }
            else if (addr != 0)                             other += size   # NOLOAD accounting regions
        }
        END {
            printf "  %-40s flash %7d  static ram %7d", "sections:", flash, ram
            if (heap)  printf "  heap %7d", heap
            if (other) printf "  (+%d not loaded)", other
            printf "\n"
        }'
}

# ── Flash margin: what is really left in the image's FLASH region ───────
# report_size's flash figure counts sections by where they run, so it leaves
# out what is stored in flash and copied to RAM at boot (.data, RAM-resident
# code): on wp2_fg25_app that is 5.7 KB, and a debug image within 1 KB of
# overflowing read as 7 KB clear. This measures the region from the map's
# Memory Configuration against the end of the last section loaded into it
# (objdump's load addresses), prints it, and fails the build when a project
# with a stated margin has less left than that.
#
# FLASH_MARGIN_MIN overrides a project's margin, in bytes as decimal digits (0:
# never fail).
flash_margin_min() {
    case "$1" in
        wp2_fg25_app) echo 2048 ;;   # the debug core runs closest to full
        *)            echo 0 ;;
    esac
}

# --require-margin (CI's debug build): the build fails unless the check measured
# the image and held the project's own margin, so a project with none, a lower
# FLASH_MARGIN_MIN (0 included) or a build that never reached the check cannot
# pass.
require_margin=false
margin_held=false

# flash_margin_to_hold <project>: prints the margin the check holds, in bytes:
# FLASH_MARGIN_MIN when set, else the project's own. FLASH_MARGIN_MIN is decimal
# digits or the build fails, so every reader of it reads the same number. With
# --require-margin, a project with no margin, or a FLASH_MARGIN_MIN below its
# own, fails.
flash_margin_to_hold() {
    local name="$1" own min
    own=$(flash_margin_min "$name")
    min=$own
    if [[ -n "${FLASH_MARGIN_MIN:-}" ]]; then
        # Each digit named: in some locales the range [0-9] takes other digits too.
        if [[ ! "$FLASH_MARGIN_MIN" =~ ^[0123456789]{1,9}$ ]]; then
            err "$name: FLASH_MARGIN_MIN is a number of bytes in decimal digits, not '$FLASH_MARGIN_MIN'"
            return 1
        fi
        min=$((10#$FLASH_MARGIN_MIN))
    fi
    if [[ "$require_margin" == "true" ]]; then
        if (( own == 0 )); then
            err "$name: --require-margin, but the project holds no flash margin (flash_margin_min; firmware/AGENTS.md, \"Flash margin\")"
            return 1
        fi
        if (( min < own )); then
            err "$name: --require-margin, but FLASH_MARGIN_MIN=$min is below the project's margin of $own bytes"
            return 1
        fi
    fi
    echo "$min"
}

# With a margin to hold, a figure that cannot be measured fails the build, so a
# toolchain or linker script change cannot turn the check off unnoticed.
check_flash_margin() {
    local name="$1" out_file="$2" map_file="$3"
    local objdump="${ARM_GCC_DIR:-}/bin/arm-none-eabi-objdump"
    local min
    min=$(flash_margin_to_hold "$name") || return 1
    local unmeasured="" region="" headers="" origin="" length=""
    if [[ ! -x "$objdump" ]]; then
        unmeasured="no objdump at $objdump"
    elif [[ ! -f "$out_file" ]]; then
        unmeasured="no $out_file"
    elif [[ ! -f "$map_file" ]]; then
        unmeasured="no $map_file"
    elif ! region=$(awk '/^Memory Configuration/ { m = 1 } m && $1 == "FLASH" { print $2, $3; exit }' "$map_file") \
            || [[ -z "$region" ]]; then
        unmeasured="no FLASH region in the map's Memory Configuration"
    elif ! read -r origin length <<<"$region" \
            || [[ ! "$origin" =~ ^0x[0-9a-fA-F]+$ || ! "$length" =~ ^0x[0-9a-fA-F]+$ ]]; then
        unmeasured="the map's FLASH region is not an origin and length in hex: $region"
    elif ! headers=$("$objdump" -h "$out_file"); then
        unmeasured="objdump could not read $out_file"
    fi
    local status=0
    if [[ -z "$unmeasured" ]]; then
        # objdump -h: "Idx Name Size VMA LMA ...", flags on the line after.
        awk -v origin=$((origin)) -v length_=$((length)) -v min="$min" '
            function hex(s,   i, c, v) { v = 0; s = tolower(s)
                for (i = 1; i <= length(s); i++) { c = index("0123456789abcdef", substr(s, i, 1)) - 1; v = v * 16 + c }
                return v }
            $1 ~ /^[0-9]+$/ && NF >= 7 { size = hex($3); lma = hex($5); getline flags
                if (flags ~ /LOAD/ && size > 0 && lma >= origin && lma < origin + length_ && lma + size > end) end = lma + size }
            END {
                if (!end) exit 3
                used = end - origin; left = length_ - used
                printf "  %-40s flash %7d of %d, %d left", "flash region (all loaded):", used, length_, left
                if (min > 0) printf " (margin %d)", min
                printf "\n"
                if (min > 0 && left < min) exit 1
            }' <<<"$headers" || status=$?
        case $status in
            0|1) ;;
            3) unmeasured="no loaded section in the FLASH region" ;;
            *) unmeasured="awk could not read objdump's section list" ;;
        esac
    fi
    # The way past the check, except under --require-margin, which refuses it.
    local anyway="; FLASH_MARGIN_MIN=0 to build anyway"
    [[ "$require_margin" == "true" ]] && anyway=""
    if [[ -n "$unmeasured" ]]; then
        (( min > 0 )) || return 0
        err "$name: flash margin not measured: $unmeasured (firmware/AGENTS.md, \"Flash margin\")$anyway"
        return 1
    fi
    if (( status != 0 )); then
        err "$name: under ${min} bytes of flash left (firmware/AGENTS.md, \"Flash margin\")$anyway"
        return 1
    fi
    (( min > 0 )) && margin_held=true
    return 0
}

# With --require-margin, a build whose margin check never held a margin fails.
margin_required_held() {
    [[ "$require_margin" != "true" || "$margin_held" == "true" ]] && return 0
    err "$1: --require-margin, but the flash margin was never measured and held"
    return 1
}

# ── GBL generation (release builds of the main SoC and coprocessor applications)
# Emits <prefix>-v<major>_<minor>.gbl at the root of the repository holding
# the project. Its registry's *_gbl names the prefix ("main" or "coproc", which
# match the gateway's naming), the version macro (FW_MAIN_VERSION or
# FW_COPROC_VERSION) and the device_config.h that defines it. Applications
# without an entry write no .gbl.
# A node arms only an image built for its board
# (ports/wp2/wp2_fg25_app/fw_slot_owner.h).
build_gbl() {
    local name="$1"
    local s37_path="$2"
    local spec prefix version_macro device_config
    spec=$(gbl_spec "$name") || return 0
    read -r prefix version_macro device_config <<<"$spec"
    device_config="$(project_root "$name")/$device_config"

    local cmd
    if ! cmd=$(find_commander); then
        warn "Skipping GBL generation — commander not found"
        return 0
    fi

    if [[ ! -f "$s37_path" ]]; then
        warn "Skipping GBL generation — .s37 not found at $s37_path"
        return 0
    fi

    if [[ ! -f "$device_config" ]]; then
        warn "Skipping GBL generation — $device_config not found"
        return 0
    fi

    local version
    version=$(grep -oE "^[[:space:]]*#define[[:space:]]+${version_macro}[[:space:]]+[0-9]+\.[0-9]+" "$device_config" \
        | grep -oE "[0-9]+\.[0-9]+" \
        | tr '.' '_')
    if [[ -z "$version" ]]; then
        warn "Skipping GBL generation — could not extract $version_macro from $device_config"
        return 0
    fi

    local repo_root
    repo_root="$(cd "$(project_root "$name")/.." && pwd)"
    local output="$repo_root/${prefix}-v${version}.gbl"

    info "Generating GBL: $output"
    "$cmd" gbl create "$output" --app "$s37_path" --compress lzma >/dev/null

    if [[ -f "$output" ]]; then
        ok "GBL: $output"
        ls -lh "$output" | awk '{printf "  %-50s %s\n", $NF, $5}'
    else
        err "GBL generation failed — $output not created"
        return 1
    fi
}

# ── Find build output directory for a project ────────────────────
# For variant builds, the binary dir is build-<variant>/<debug|release>.
find_build_out() {
    local full_path="$1"
    local project_basename="$2"
    local build_preset="${3:-debug}"
    local variant="${4:-}"
    local config_dir
    if [[ -n "$variant" ]]; then
        config_dir="$full_path/build-${variant}/$build_preset"
    else
        config_dir="$full_path/build/$build_preset"
    fi
    if [[ -f "$config_dir/$project_basename.out" ]]; then
        echo "$config_dir"
        return 0
    fi
    return 1
}

# ── Bootloader CRC insertion ─────────────────────────────────────
bootloader_crc() {
    local name="$1"
    local out_file="$2"
    local bl_dir
    bl_dir=$(bootloader_dir "$name")
    local artifact_dir
    artifact_dir="$(project_root "$name")/$bl_dir/artifact"
    local project_name
    project_name=$(basename "$bl_dir")

    local cmd
    if ! cmd=$(find_commander); then
        warn "Skipping CRC insertion — commander not found"
        return 0
    fi

    info "Running bootloader CRC post-build for $name..."
    mkdir -p "$artifact_dir"

    # Step 1: Convert .out to .s37
    "$cmd" convert "$out_file" -o "$artifact_dir/$project_name.s37"

    # Step 2: Insert CRC
    "$cmd" convert "$artifact_dir/$project_name.s37" --crc -o "$artifact_dir/$project_name-crc.s37"

    ok "CRC artifact: $artifact_dir/$project_name-crc.s37"
    ls -lh "$artifact_dir/$project_name"-*.s37 | awk '{printf "  %-50s %s\n", $NF, $5}'
}

# ── Fuse compile_commands.json ────────────────────────────────────
fuse_compile_commands() {
    local files=()
    local name
    for name in "${PROJECT_NAMES[@]}"; do
        local cc
        cc="$(project_path "$name")/build/compile_commands.json"
        [[ -f "$cc" ]] && files+=("$cc")
    done

    if [[ ${#files[@]} -eq 0 ]]; then
        warn "No compile_commands.json files found to merge"
        return 0
    fi

    local out="$SCRIPT_DIR/compile_commands.json"
    python3 -c "
import json, sys
merged = []
for path in sys.argv[1:]:
    with open(path) as f:
        merged.extend(json.load(f))
with open('$out', 'w') as f:
    json.dump(merged, f, indent=2)
print(f'Merged {len(merged)} entries from {len(sys.argv)-1} project(s)')
" "${files[@]}"

    ok "compile_commands.json -> $out"
}

# ── Flash a project ──────────────────────────────────────────────
flash_project() {
    local name="$1"
    local build_preset="${2:-debug}"
    local variant="${3:-}"
    local full_path
    full_path=$(project_path "$name")
    local project_basename
    project_basename=$(output_basename "$name")
    local build_out
    build_out=$(find_build_out "$full_path" "$project_basename" "$build_preset" "$variant") || true

    local cmd
    if ! cmd=$(find_commander); then
        err "commander not found — cannot flash"
        return 1
    fi

    local flash_file
    # For bootloaders, flash the CRC version
    local bl_dir
    if bl_dir=$(bootloader_dir "$name"); then
        local project_name
        project_name=$(basename "$bl_dir")
        flash_file="$(project_root "$name")/$bl_dir/artifact/$project_name-crc.s37"
    else
        flash_file="$build_out/$project_basename.s37"
    fi

    if [[ ! -f "$flash_file" ]]; then
        err "Flash file not found: $flash_file"
        err "Build the project first."
        return 1
    fi

    if onboard_target "$name"; then
        check_dbgmode_mcu "$cmd" || return 1
    else
        check_dbgmode_out "$cmd" || return 1
    fi

    local device
    device=$(device_part "$name")
    info "Flashing: $flash_file (device: $device)"
    "$cmd" flash "$flash_file" --device "$device"
    ok "Flash complete"
}

# ── Main ──────────────────────────────────────────────────────────
main() {
    local target="${1:-}"
    local do_clean=false
    local do_flash=false
    local do_compile_commands=false
    local build_preset="debug"
    local variant=""

    # Parse flags. Iterate from 0 because the first arg (positional target) is
    # also checked against flag patterns — old behavior used `for arg in "$@"`,
    # which we preserve so e.g. `build.sh --help` still works without a target.
    local i=0
    local args=("$@")
    while [[ $i -lt ${#args[@]} ]]; do
        local arg="${args[$i]}"
        case "$arg" in
            --clean) do_clean=true ;;
            --flash) do_flash=true ;;
            --compile-commands) do_compile_commands=true ;;
            --release) build_preset="release" ;;
            --require-margin) require_margin=true ;;
            --variant)
                ((++i))
                if [[ $i -ge ${#args[@]} ]]; then
                    err "--variant requires a name (e.g. batdrain)"; exit 1
                fi
                variant="${args[$i]}"
                ;;
            --variant=*) variant="${arg#--variant=}" ;;
            --help|-h)
                echo "Usage: $0 [project|all] [--clean] [--flash] [--release] [--variant <name>] [--require-margin]"
                echo ""
                echo "Projects: ${PROJECT_NAMES[*]}"
                echo "  all — build all projects"
                echo ""
                echo "Flags:"
                echo "  --clean            Remove build directory before building"
                echo "  --flash            Flash after building (requires Commander + J-Link)"
                echo "  --release          Build with -Os, LTO, no debug symbols (default: debug)"
                echo "  --require-margin   Fail unless the project's flash margin was measured and"
                echo "                     held (one project with a margin; FLASH_MARGIN_MIN may raise"
                echo "                     it, never lower it)"
                echo "  --variant <name>   Build a non-default variant (e.g. batdrain). Debug only,"
                echo "                     uses configure preset 'project-<name>' and build preset"
                echo "                     'debug-<name>'. Output goes to build-<name>/debug/."
                echo "                     With --release only where the project has a"
                echo "                     'release-<name>' preset."
                exit 0
                ;;
            --*) err "Unknown flag: $arg"; exit 1 ;;
        esac
        ((++i))
    done

    # --release with --variant: build_project checks the project has a release-<variant>
    # build preset, and refuses otherwise (a variant with only a debug preset).
    if [[ -n "$variant" && "$do_compile_commands" == "true" ]]; then
        err "--compile-commands is not supported with --variant"
        exit 1
    fi

    # Remove flags from target
    target="${1:-}"
    if [[ "$target" == --* ]]; then
        target=""
    fi

    if [[ -z "$target" ]]; then
        echo "Usage: $0 [project|all] [--clean] [--flash] [--release] [--variant <name>] [--require-margin]"
        echo "Projects: ${PROJECT_NAMES[*]}"
        exit 1
    fi

    if [[ "$do_compile_commands" == "true" && "$target" != "all" ]]; then
        err "--compile-commands can only be used with 'all'"
        exit 1
    fi

    if [[ "$require_margin" == "true" && "$target" == "all" ]]; then
        err "--require-margin takes one project, not 'all'"
        exit 1
    fi

    if [[ "$target" != "all" ]]; then
        if ! project_dir "$target" >/dev/null; then
            err "Unknown project: $target"
            echo "Projects: ${PROJECT_NAMES[*]}"
            exit 1
        fi
        local missing
        if missing=$(absent_project "$target"); then
            err "Project $target is not in this tree: firmware/$missing/ is absent."
            exit 1
        fi
        # The margin to hold is settled before the build, so a wrong one fails at once.
        flash_margin_to_hold "$target" >/dev/null || exit 1
    fi

    check_prerequisites
    if [[ -n "$variant" ]]; then
        info "Config: debug (variant: $variant)"
    else
        info "Config: $build_preset"
    fi
    echo ""

    local failed=0
    local built=0

    if [[ "$target" == "all" ]]; then
        for name in "${BUILD_ORDER[@]}"; do
            local missing
            if missing=$(absent_project "$name"); then
                warn "Skipping $name — firmware/$missing/ is not in this tree"
            elif [[ -d "$(project_path "$name")" ]]; then
                if build_project "$name" "$do_clean" "$build_preset" "$do_compile_commands" "$variant"; then
                    ((++built))
                    if [[ "$do_flash" == "true" ]]; then
                        flash_project "$name" "$build_preset" "$variant" || true
                    fi
                else
                    ((++failed))
                fi
            else
                warn "Skipping $name — CMake directory not yet generated"
            fi
        done
    else
        if ! build_project "$target" "$do_clean" "$build_preset" "$do_compile_commands" "$variant"; then
            ((++failed))
        elif ! margin_required_held "$target"; then
            ((++failed))
        else
            ((++built))
            if [[ "$do_flash" == "true" ]]; then
                flash_project "$target" "$build_preset" "$variant"
            fi
        fi
    fi

    # Merge compile_commands.json from all built projects
    if [[ "$do_compile_commands" == "true" ]]; then
        echo ""
        fuse_compile_commands
    fi

    echo ""
    echo -e "${BOLD}━━━ Summary ━━━${NC}"
    if [[ -n "$variant" ]]; then
        ok "Built: $built ($build_preset-$variant)"
    else
        ok "Built: $built ($build_preset)"
    fi
    if [[ $failed -gt 0 ]]; then
        err "Failed: $failed"
        exit 1
    fi
}

# Sourced (tools/flash_margin.test.sh), it only defines its functions.
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    main "$@"
fi
