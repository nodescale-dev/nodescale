#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

#
# secure_build.sh: the only way to make a secure firmware image.
#
#   secure_build.sh <project> --profile <test-key|production> [--key <signer>]
#       Build <project> with build.sh, always clean and always release, with
#       NODESCALE_SECURE_BUILD set to the profile, check that the image carries
#       that profile's marker, and sign it (every project but a bootloader).
#   secure_build.sh <project> --profile <test-key|production> --no-sign --public-key <pem>
#       The same build and checks, for the signer whose public key is <pem>,
#       and no signing: sign it apart with sign.py's split stages.
#   secure_build.sh --check <image> --profile <test-key|production>
#       Check an image that was already built: it must carry the marker.
#
# The profiles are cmake/secure_profile.cmake's. A secure image always comes
# from a clean folder, so a build folder configured for a dev image can never
# leave a dev image behind that is then labelled secure; the marker check
# catches anything that still slips through. A dev build needs no wrapper:
# it is build.sh as always.
#
# The image checked is the raw <project>.bin (the GBL is compressed, so its
# bytes do not show the marker). It must also hold no default network
# credential and no Thread join by name (tools/check_no_default_creds.py). For a bootloader, the capabilities its table
# reports must also show signed upgrade and secure boot (bootloader_caps.py).
#
# Any other image is then signed by python/tools/sign.py, for secure boot and
# as a GBL, beside the .bin: <project>-<profile>.gbl and
# <project>-<profile>-secureboot.s37. The signer is --key, else
# NODESCALE_SIGNING_KEY, else ~/.config/nodescale/keys/dev.pem (make one with
# `sign.py genkey`); a missing key fails before anything is built, and so does
# a denylisted key in the production profile. sign.py checks its output with
# gbl.py. It needs Commander (COMMANDER or PATH) and the cryptography
# package, which uv supplies when python3 lacks it.
#
# With --no-sign, nothing is signed and no signer is read: the build compiles
# in the public key --public-key names, and whatever holds the signer signs the
# image later (python/tools/sign.py's extsign, sign-file, extsign-gbl and
# finish), so the build never holds it. The production profile refuses a
# denylisted public key before anything is built, as sign.py refuses the signer.
# Exits 0 when the image passes, 1 when the build fails or a check does, 2 on
# a usage error.
#
# Runs on bash 3.2 (macOS's /bin/bash).
set -euo pipefail

FIRMWARE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_SH="${BUILD_SH:-$FIRMWARE/build.sh}"
SIGN_PY="${SIGN_PY:-$FIRMWARE/python/tools/sign.py}"
CHECK_CREDS_PY="${CHECK_CREDS_PY:-$FIRMWARE/tools/check_no_default_creds.py}"
# The marker's fixed prefix, cmake/secure_profile.cmake's.
MARKER_PREFIX="NODESCALE-SECURE-PROFILE:"

usage() {
    sed -n '3,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

die() { echo "secure_build: $*" >&2; exit 1; }

# has_marker <image> <profile>: the marker, exactly, is in the image's bytes.
has_marker() {
    LC_ALL=C grep -aqF "${MARKER_PREFIX}$2" "$1"
}

check_image() {
    local image="$1" profile="$2"
    [[ -f "$image" ]] || die "no image at $image"
    if has_marker "$image" "$profile"; then
        echo "secure_build: $image carries the $profile marker"
        # No secure image holds a credential this repository ships, or the
        # join by name that uses one. A build given a product's Thread key
        # (cmake/thread_key.cmake) left it in its build folder, beside the
        # release/ the image is in: that key is refused too.
        local keyh="${image%/*}/../nodescale_thread_key/coproc_link_thread_key.h"
        if [[ -f "$keyh" ]]; then
            python3 "$CHECK_CREDS_PY" "$image" --thread-key-header "$keyh" \
                || die "$image carries a default network credential"
        else
            python3 "$CHECK_CREDS_PY" "$image" || die "$image carries a default network credential"
        fi
        return 0
    fi
    local other
    other=$(LC_ALL=C grep -aoE "${MARKER_PREFIX}[a-z-]+" "$image" | head -1 || true)
    if [[ -n "$other" ]]; then
        die "$image carries '${other}', not the $profile marker"
    fi
    die "$image carries no secure profile marker: it is not a secure build"
}

# sign_py <args...>: sign.py under a python3 that has cryptography, else uv's.
sign_py() {
    if python3 -c 'import cryptography' >/dev/null 2>&1; then
        python3 "$SIGN_PY" "$@"
    elif command -v uv >/dev/null 2>&1; then
        uv run --quiet --no-project --with-requirements "$FIRMWARE/python/tools/requirements.txt" \
            python "$SIGN_PY" "$@"
    else
        die "signing needs python3 with the cryptography package, or uv"
    fi
}

# The file a signer names, for a local key: <path> or local:<path>; empty for
# a signer that keeps its key elsewhere.
key_path() {
    case "$1" in
        local:*) echo "${1#local:}" ;;
        *:*)     if [[ -e "$1" ]]; then echo "$1"; fi ;;
        *)       echo "$1" ;;
    esac
}

main() {
    local project="" image="" profile="" no_sign=0 public=""
    local key="${NODESCALE_SIGNING_KEY:-$HOME/.config/nodescale/keys/dev.pem}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --profile) [[ $# -ge 2 ]] || usage; profile="$2"; shift 2 ;;
            --check)   [[ $# -ge 2 ]] || usage; image="$2"; shift 2 ;;
            --key)     [[ $# -ge 2 ]] || usage; key="$2"; shift 2 ;;
            --no-sign) no_sign=1; shift ;;
            --public-key) [[ $# -ge 2 ]] || usage; public="$2"; shift 2 ;;
            -h|--help) usage ;;
            -*)        echo "secure_build: unknown option $1" >&2; usage ;;
            *)         [[ -z "$project" ]] || usage; project="$1"; shift ;;
        esac
    done
    case "$profile" in
        test-key|production) ;;
        "") echo "secure_build: --profile is required" >&2; usage ;;
        *) echo "secure_build: profile '$profile': use test-key or production" >&2; usage ;;
    esac

    if [[ -n "$image" ]]; then
        [[ -z "$project" ]] || usage
        check_image "$image" "$profile"
        return
    fi
    [[ -n "$project" ]] || usage

    local signs=1 path
    case "$project" in *_boot_*) signs=0 ;; esac
    if [[ "$no_sign" -eq 1 || -n "$public" ]]; then
        [[ "$no_sign" -eq 1 && -n "$public" ]] || { echo "secure_build: --no-sign and --public-key go together" >&2; usage; }
        [[ -f "$public" ]] || die "no public key at $public"
        if [[ "$profile" == production ]]; then
            local listed
            listed=$(sign_py fingerprint "$public") || die "reading the public key $public failed"
            case "$listed" in
                *denylisted*) die "the production profile refuses this key: $listed" ;;
            esac
        fi
    elif [[ "$signs" -eq 1 ]]; then
        path=$(key_path "$key")
        if [[ -n "$path" && ! -f "$path" ]]; then
            die "no signing key at $path: make one with python/tools/sign.py genkey, or pass --key"
        fi
    fi

    # The public half of the signer, for the build to compile in: a secure main
    # SoC checks coprocessor images against it before it updates the coprocessor
    # (cmake/secure_profile.cmake, secure_profile_radio_check).
    local header=""
    if [[ "$signs" -eq 1 ]]; then
        header_dir=$(mktemp -d)
        trap 'rm -rf "$header_dir"' EXIT
        header="$header_dir/nodescale_signing_key.h"
        if [[ -n "$public" ]]; then
            sign_py pubkey --public "$public" --out "$header" >/dev/null || die "reading the public key $public failed"
        else
            # --profile: sign.py refuses a signer the profile refuses (in production, one
            # on signing-denylist.txt) before anything is built to trust it.
            sign_py pubkey --key "$key" --profile "$profile" --out "$header" >/dev/null \
                || die "reading the signer's public key failed, or the $profile profile refuses it"
        fi
    fi

    NODESCALE_SECURE_BUILD="$profile" NODESCALE_SIGNING_KEY_HEADER="$header" "$BUILD_SH" "$project" --clean --release \
        || die "build.sh failed for $project ($profile)"

    # build.sh's release output: <project dir>/build/release/<name>.bin, the
    # project in ports/ beside this folder or in this one.
    local bin roots=("$FIRMWARE")
    if [[ -d "$FIRMWARE/../ports" ]]; then
        roots+=("$(cd "$FIRMWARE/../ports" && pwd)")
    fi
    bin=$(find "${roots[@]}" -path "*/${project}_cmake/build/release/${project}.bin" -print -quit 2>/dev/null || true)
    if [[ -z "$bin" ]]; then
        bin=$(find "${roots[@]}" -path "*_cmake/build/release/${project}.bin" -print -quit 2>/dev/null || true)
    fi
    [[ -n "$bin" ]] || die "no release image for $project under ${roots[*]}"
    check_image "$bin" "$profile"
    # A bootloader also reports what it enforces: the compiled image must say
    # signed upgrade and secure boot.
    case "$project" in
        *_boot_*) python3 "$FIRMWARE/tools/bootloader_caps.py" "$bin" --profile "$profile" \
                      || die "$bin does not enforce what the $profile profile requires" ;;
    esac
    [[ "$signs" -eq 1 && "$no_sign" -eq 0 ]] || return 0

    local dir="${bin%/*}"
    [[ -f "$dir/$project.s37" ]] || die "no $project.s37 beside $bin to sign"
    sign_py sign "$dir/$project.s37" --key "$key" --profile "$profile" \
        --out "$dir/$project-$profile.gbl" || die "signing $project failed"
}

main "$@"
