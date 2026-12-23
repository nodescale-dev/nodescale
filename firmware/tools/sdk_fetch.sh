# SPDX-License-Identifier: Apache-2.0
# Copyright Firia, Inc. and NodeScale contributors
#
# sdk_fetch.sh — the EFR32 port's toolchain fetch: find the Simplicity SDK and
# slc-cli that pkg.slt pins, and fetch them through the vendor's installer (slt)
# when they are not installed.
# Sourced by build.sh; runs on bash 3.2.
#
#   sdk_pin <id>      the version pkg.slt pins for <id> (exit 1 if none)
#   sdk_resolve       exports SIMPLICITY_SDK_DIR, the SDK root
#   sdk_is_root <dir> whether <dir> is an SDK root (holds simplicity_sdk.slcs)
#   sdk_trust_fetched tells slc to trust the SDK sdk_resolve fetched in this run
#   slc_resolve       exports SLC_CLI, the slc executable
#   sdk_tool_dir <id> the folder holding the executable <id> (cmake, ninja,
#                     commander) at its pinned version, as slt installed it
#
# Each honours its variable when it is already set. Otherwise it asks
# `slt where <id>/<pinned version>`, and when slt has not installed it, runs
# `slt install` in this folder (pkg.slt and pkg.lock), with no input and
# --non-interactive, then asks again. The fetch never answers a prompt: if slt
# asks for anything (a licence, a login), the install fails, and its output
# says what it wanted.
#
# With no slt on PATH, it downloads the installer pkg.slt pins (slt-cli) into
# .slt/ here, for a platform tools/slt-installers.txt lists with its SHA-256,
# and refuses a download whose checksum differs.

SDK_FETCH_DIR=${SDK_FETCH_DIR:-"$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"}
SDK_FETCH_SLT=${SDK_FETCH_SLT:-slt}
SDK_FETCH_SUMS=${SDK_FETCH_SUMS:-"$SDK_FETCH_DIR/tools/slt-installers.txt"}

sdk_fetch_err() { echo "sdk_fetch: $*" >&2; }

sdk_pin() {
    awk -v id="$1" '
        /^\[/ { sect = $0; next }
        sect == "[dependency]" {
            line = $0; sub(/[[:space:]]*#.*/, "", line)
            name = line; sub(/[[:space:]]*=.*/, "", name); gsub(/[[:space:]]/, "", name)
            if (name != id) next
            val = line; sub(/^[^=]*=[[:space:]]*/, "", val); gsub(/["[:space:]]/, "", val)
            print val; found = 1; exit
        }
        END { exit found ? 0 : 1 }
    ' "$SDK_FETCH_DIR/pkg.slt"
}

# _sdk_where <id>: the install path slt reports for <id> at its pinned version.
_sdk_where() {
    local ver path
    ver=$(sdk_pin "$1") || { sdk_fetch_err "pkg.slt pins no $1"; return 1; }
    path=$("$SDK_FETCH_SLT" where "$1/$ver" --non-interactive </dev/null 2>/dev/null | tail -1) || return 1
    [[ -n "$path" && -d "$path" ]] || return 1
    echo "$path"
}

_sdk_platform() {
    if [[ -n "${SDK_FETCH_PLATFORM:-}" ]]; then echo "$SDK_FETCH_PLATFORM"; return; fi
    case "$(uname -s) $(uname -m)" in
        "Linux x86_64") echo linux-x64 ;;
        "Darwin arm64") echo mac-arm64 ;;
        *) echo unknown ;;
    esac
}

_sdk_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

# _sdk_get_slt: the pinned installer in .slt/, downloaded and checked if absent.
_sdk_get_slt() {
    local ver plat sum url dir="$SDK_FETCH_DIR/.slt" tmp got
    ver=$(sdk_pin slt-cli) || { sdk_fetch_err "pkg.slt pins no slt-cli"; return 1; }
    if [[ -x "$dir/slt" ]] && "$dir/slt" --version 2>/dev/null | grep -q -F "$ver"; then
        SDK_FETCH_SLT="$dir/slt"; return 0
    fi
    plat=$(_sdk_platform)
    # The vendor publishes each installer under its version without the build number.
    url="https://www.silabs.com/documents/public/software/slt-cli-${ver%%-*}-$plat.zip"
    sum=$(awk -v v="$ver" -v p="$plat" '$1 == v && $2 == p {print $3}' "$SDK_FETCH_SUMS" 2>/dev/null)
    if [[ -z "$sum" ]]; then
        sdk_fetch_err "the SDK is not installed and slt is not on PATH, and there is no"
        sdk_fetch_err "  checksum for slt $ver on $plat in tools/slt-installers.txt. Install slt $ver"
        sdk_fetch_err "  ($url), or set SIMPLICITY_SDK_DIR to an SDK $(sdk_pin simplicity-sdk 2>/dev/null) root."
        return 1
    fi
    echo "sdk_fetch: downloading slt $ver ($url)" >&2
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/slt.XXXXXX") || return 1
    if ! curl -fsSL -o "$tmp/slt.zip" "$url"; then
        sdk_fetch_err "could not download $url"; rm -rf "$tmp"; return 1
    fi
    got=$(_sdk_sha256 "$tmp/slt.zip")
    if [[ "$got" != "$sum" ]]; then
        sdk_fetch_err "$url has SHA-256 $got, not the $sum tools/slt-installers.txt pins; not using it"
        rm -rf "$tmp"; return 1
    fi
    rm -rf "$dir"; mkdir -p "$dir"
    unzip -q -o "$tmp/slt.zip" -d "$dir" && chmod +x "$dir/slt" || { sdk_fetch_err "could not unpack $url"; rm -rf "$tmp"; return 1; }
    rm -rf "$tmp"
    SDK_FETCH_SLT="$dir/slt"
}

# _sdk_fetch: slt install in this folder, once per run.
_sdk_fetch() {
    [[ -z "${_SDK_FETCHED:-}" ]] || return 0
    command -v "$SDK_FETCH_SLT" >/dev/null 2>&1 || _sdk_get_slt || return 1
    echo "sdk_fetch: installing what pkg.slt pins (slt install in $SDK_FETCH_DIR)" >&2
    local log rc lock="$SDK_FETCH_DIR/pkg.lock" before=""
    [[ ! -f "$lock" ]] || { before=$(cat "$lock"; printf x); before=${before%x}; }
    log=$(cd "$SDK_FETCH_DIR" && "$SDK_FETCH_SLT" install --non-interactive </dev/null 2>&1); rc=$?
    _sdk_keep_lock "$lock" "$before"
    if [[ $rc -ne 0 ]]; then
        sdk_fetch_err "slt install failed (exit $rc):"
        printf '%s\n' "$log" | tail -20 >&2
        return 1
    fi
    _SDK_FETCHED=1
}

# _sdk_keep_lock <pkg.lock> <its text before the install>: slt rewrites pkg.lock
# as it installs, at times with only the lines of its [dependency] table in
# another order. That rewrite is undone, so a build that changes no pin leaves
# the tree as it was: an image built from a tree with changes names itself
# -dirty (build_id.cmake, MicroPython's os.uname()), and its size, which the
# flash margin is held to, would vary with slt's order. Blank lines and trailing
# spaces are not compared. Any other change is kept, an order elsewhere included
# (conan-repos lists its repositories by priority), and the build then says so.
_sdk_keep_lock() {
    local lock="$1" before="$2" after
    [[ -n "$before" && -f "$lock" ]] || return 0
    after=$(cat "$lock"; printf x); after=${after%x}
    [[ "$after" != "$before" ]] || return 0
    [[ "$(_sdk_lock_fixed <<<"$after")" == "$(_sdk_lock_fixed <<<"$before")" ]] || return 0
    [[ "$(_sdk_lock_deps <<<"$after")" == "$(_sdk_lock_deps <<<"$before")" ]] || return 0
    # Written beside it and moved over it, so pkg.lock is never half written; a
    # restore that fails leaves slt's rewrite, and the build goes on.
    { printf '%s' "$before" > "$lock.restore.$$" && mv -f "$lock.restore.$$" "$lock"; } 2>/dev/null ||
        rm -f "$lock.restore.$$"
}

# pkg.lock's lines on stdin, trailing spaces dropped and blank lines skipped:
# _sdk_lock_fixed prints every line outside the [dependency] table's entries, in
# order; _sdk_lock_deps prints that table's entries, sorted, each whole on one
# line of its own: an entry runs on while a bracket or brace it opened is open
# (those in a string or a comment aside), so a line that moves to another entry is a change, not a new order.
_sdk_lock_fixed() {
    awk '{ sub(/[ \t\r]+$/, "") } /^\[/ { deps = ($0 == "[dependency]") } $0 == "" { next } !deps || /^\[/ { print }'
}
_sdk_lock_deps() {
    awk '{ sub(/[ \t\r]+$/, "") } depth <= 0 && /^\[/ { deps = ($0 == "[dependency]"); next } $0 == "" || !deps { next }
         { s = $0; gsub(/"([^"\\]|\\.)*"|\047[^\047]*\047/, "", s); sub(/#.*/, "", s)
           depth += gsub(/[[{]/, "", s) - gsub(/[]}]/, "", s); printf "%s%s", $0, (depth > 0 ? "\037" : "\n") }' |
        LC_ALL=C sort
}

# The root holds simplicity_sdk.slcs. Not platform/: the SDK slt installs splits
# its folders by package (platform_core/platform/...) and has none at the top.
sdk_is_root() { [[ -f "$1/simplicity_sdk.slcs" ]]; }

sdk_resolve() {
    if [[ -n "${SIMPLICITY_SDK_DIR:-}" ]]; then
        sdk_is_root "$SIMPLICITY_SDK_DIR" && return 0
        sdk_fetch_err "SIMPLICITY_SDK_DIR ($SIMPLICITY_SDK_DIR) is not an SDK root"; return 1
    fi
    local dir
    dir=$(_sdk_where simplicity-sdk) || { _sdk_fetch && dir=$(_sdk_where simplicity-sdk) && _SDK_FROM_FETCH=$dir; } || {
        sdk_fetch_err "slt could not resolve simplicity-sdk/$(sdk_pin simplicity-sdk 2>/dev/null)"; return 1; }
    export SIMPLICITY_SDK_DIR="$dir"
}

# slc refuses an SDK it has not been told to trust ("Untrusted SDK"), and the
# vendor's setup has `slc signature trust --sdk` follow every slt install. This
# trusts only the SDK this run fetched itself, at the version pkg.slt pins: the
# same trust as the fetch. An SDK someone set or installed is never trusted on
# their behalf; slc's refusal names the command for them to run. --ignore-slt: in
# a folder holding pkg.slt (build.sh's), slc takes that file as its SDK setting
# and refuses --sdk.
sdk_trust_fetched() {
    [[ -n "${_SDK_FROM_FETCH:-}" && -z "${_SDK_TRUSTED:-}" ]] || return 0
    slc_resolve || return 1
    "$SLC_CLI" signature trust --ignore-slt --sdk "$_SDK_FROM_FETCH" </dev/null >&2 ||
        { sdk_fetch_err "slc could not trust the SDK it fetched ($_SDK_FROM_FETCH)"; return 1; }
    _SDK_TRUSTED=1
}

slc_resolve() {
    if [[ -n "${SLC_CLI:-}" ]]; then
        [[ -x "$SLC_CLI" ]] && return 0
        sdk_fetch_err "SLC_CLI ($SLC_CLI) is not executable"; return 1
    fi
    local dir
    dir=$(_sdk_where slc-cli) || { _sdk_fetch && dir=$(_sdk_where slc-cli); } || {
        sdk_fetch_err "slt could not resolve slc-cli/$(sdk_pin slc-cli 2>/dev/null)"; return 1; }
    [[ -x "$dir/slc" ]] || { sdk_fetch_err "no slc in $dir"; return 1; }
    export SLC_CLI="$dir/slc"
}

# The first of the package's folders that holds <id>: bin/, its root, or the
# macOS app bundle's. slt can unpack the cmake and ninja packages without their
# execute bits, so a tool that has none gets it here, for every user of the
# install; one that cannot (an install another user owns) fails, naming the
# file. A tool that already has the bit is left as it is. A tool slt has not
# installed fails with no message.
#
# When that folder is a bin/, the programs beside the tool (cmake's ctest,
# cpack and ccmake) get the bit too, as far as this user may set it: the build
# runs none of them, so one left without it fails nothing here. A link there is
# left as it is, as its file may lie elsewhere. A package's root or macosx/
# folder also holds its licences and documents, so there only the tool is
# changed.
sdk_tool_dir() {
    local root dir file
    root=$(_sdk_where "$1") || return 1
    for dir in "$root/bin" "$root" "$root/CMake.app/Contents/bin" "$root/macosx/CMake.app/Contents/bin" \
               "$root/macosx"; do
        [[ -f "$dir/$1" ]] || continue
        if [[ ! -x "$dir/$1" ]]; then
            chmod a+x "$dir/$1" 2>/dev/null ||
                { sdk_fetch_err "$dir/$1 is not executable and could not be made so"; return 1; }
        fi
        if [[ "${dir##*/}" = bin ]]; then
            for file in "$dir"/*; do
                if [[ -f "$file" && ! -L "$file" && ! -x "$file" ]]; then chmod a+x "$file" 2>/dev/null || true; fi
            done
        fi
        echo "$dir"; return 0
    done
    sdk_fetch_err "slt's $1 install ($root) holds no $1"; return 1
}
