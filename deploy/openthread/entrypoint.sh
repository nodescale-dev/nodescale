#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Entrypoint for the openthread container: reset the RCP, start ot-daemon, and
# bring the Thread network up — restoring the stored one, or forming it once.
#
# compose.yml mounts this file over the image's copy, as it does wsbrd's, so
# startup logic ships with the compose files, not an image build.
#
# Settings (environment, all optional):
#   OT_RADIO_URL           Spinel radio URL. Default: an RCP on the Raspberry
#                          Pi's UART0 with hardware flow control. When its
#                          device does not exist, the container logs "no radio
#                          device at <path>; idle" and waits for a stop signal,
#                          exiting 0, rather than crash-loop.
#   OT_INTERFACE           Thread interface name. Default wpan0.
#   OT_RCP_RESET           1 (default): pulse the RCP reset line before starting.
#                          0: skip it (a simulated radio has no reset line).
#   OT_NETWORK_NAME        Thread network name, 1-16 bytes: the name nodes are
#                          configured to join (`thread name`). Formed with.
#                          Default NodeScale, the name node firmware joins
#                          when its port names no other
#                          (firmware/net/net_mesh.h).
#   OT_NETWORK_KEY         Formed with. Default: the insecure dev key,
#                          OT_DEV_NETWORK_KEY, with a warning; see below.
#   OT_CHANNEL             Used only when forming, and it wins: set, the network
#                          forms on exactly this channel, with no scan, whether
#                          or not it is in OT_CHANNELS. Unset = the quietest of
#                          OT_CHANNELS by an energy scan.
#   OT_CHANNELS            The channels a gateway picks from when OT_CHANNEL is
#                          unset. Default "15 20 25".
#   OT_SCAN_MS             Energy scan time per candidate channel, ms. Default 1000.
#   OT_PANID, OT_EXT_PANID Formed with; unset = random, as OpenThread's
#                          `dataset init new` chooses.
#
# A network is formed once with its name, key and PAN IDs, and a new value of
# any of them forms a new network (below).
#   OT_MESH_LOCAL_PREFIX   The mesh-local /64. Default fdde:ad00:beef:0::/64.
#   OT_GATEWAY_ADDRESS     A fixed address for the gateway inside that prefix.
#                          Default fdde:ad00:beef:0::1. See below.
#   OT_TX_POWER            Transmit power in dBm. Default 10: the most the reference
#                          RCP transmits, and what the reference nodes
#                          transmit at too.
#   OT_ANTENNA             internal (default): the on-board antenna. external:
#                          the U.FL connector, which needs an antenna on it.
#                          Set at every start through the RCP's `diag antenna`
#                          (ports/wp2/wp2_mg24_rcp_ot/app.c), which keeps it
#                          across the RCP's own resets.
#   OT_DAEMON_ARGS         Extra ot-daemon arguments (e.g. "-d 5" for more log).
#
# The network is stored in /var/lib/openthread (a host volume): the first start
# forms it, every later start restores it, so nodes that joined stay joined.
#
# How nodes find it. Every node built with the framework's default settings
# carries the same well-known network key, OT_DEV_NETWORK_KEY below, and a
# network name; it joins the network whose name matches by an MLE discovery
# scan. So a gateway forms with that key and its configured name, and with its
# own random PAN ID and extended PAN ID. The key is no secret: it is in this
# file and in the node firmware, so anyone in radio range can join the network
# or read its traffic. It only keeps these nodes off networks formed with
# OpenThread's example key, and theirs off these. Set OT_NETWORK_KEY, and the
# same key on the nodes, for a network of your own (README.md).
#
# The channel is one of a few favourable ones, 15, 20 and 25, which sit between
# or above Wi-Fi channels 1, 6 and 11, so a node scans those 3 first rather than
# all 16 (it falls back to the full band, which is what finds a gateway an
# operator moved with OT_CHANNEL). Of those, the gateway takes the quietest by
# an energy scan when it forms: the site's Wi-Fi is wherever it is, so a channel
# clear of Wi-Fi on paper can be the loudest on a given site. Each reading
# is the peak over OT_SCAN_MS, long enough to catch a Wi-Fi burst. The scan runs
# only when forming; a stored network keeps its channel.
#
# Why a fixed gateway address. Nodes learn where the gateway is from the source
# address of its advertisements, then register to it and fetch firmware from it.
# The Thread interface carries several addresses that the kernel could pick as
# that source — the mesh-local EID, the routing locator (which changes with the
# gateway's router ID) and, while it leads the partition, the leader anycast
# locator (which moves to another device if leadership does). So the gateway
# pins one address that never moves, OT_GATEWAY_ADDRESS, and gateway-server
# sends its advertisements from exactly that address (OPENTHREAD_GATEWAY_ADDRESS).
# It is added to the kernel's wpan0, not through `ot-ctl ipaddr add`: ot-daemon
# copies an address added to its interface into the Thread stack, which then
# answers address queries for it so nodes can route to it, but it does not copy
# an ot-ctl-added address out to the kernel, where gateway-server must bind it.
# It must lie inside the mesh-local prefix, which is why a stored network with
# a different prefix is refused below rather than started with a gateway no
# node could reach.

set -euo pipefail

# While `nodescale-gateway radio` drives the HAT radio this service uses, it keeps a file named
# for that radio in HAT_BUSY_DIR. Wait for it to go before touching the radio, so a start from
# the console, gateway-server or udev during a flash takes no serial port and pulses no reset.
HAT_BUSY_DIR="${HAT_BUSY_DIR:-/run/nodescale-radio-busy}"
if [ -e "$HAT_BUSY_DIR/2p4ghz" ]; then
    echo "openthread: a radio command is driving the HAT's 2p4ghz radio; waiting for it to end"
    trap 'exit 0' TERM INT
    while [ -e "$HAT_BUSY_DIR/2p4ghz" ]; do sleep 1 & wait $! || true; done
    trap - TERM INT
fi

# RADIO, when set, names a radio file (RADIO_DIR/<RADIO>.conf) that says whether
# this radio runs Thread, as which network, with which settings: an optional hook
# for a gateway with more than one radio. They set the OT_ settings above; a
# radio file that names no network idles rather than form a default. RADIO_CONFIG
# is the shell library that reads it, mounted by the deployment that uses it.
RADIO_DIR="${RADIO_DIR:-/radio}"
if [ -n "${RADIO:-}" ]; then
    # shellcheck source=/dev/null
    . "${RADIO_CONFIG:-/usr/local/lib/radio-config.sh}"
    radio_config_load "$RADIO_DIR/${RADIO}.conf"
    if [ "$RADIO_PROTOCOL" != thread ]; then
        radio_idle "radio $RADIO runs '$RADIO_PROTOCOL', not thread"
    fi
    if [ -z "${RADIO_NETWORK_NAME:-}" ]; then
        radio_idle "radio $RADIO runs thread but names no NETWORK_NAME"
    fi
    for setting in NETWORK_NAME CHANNELS CHANNEL PANID EXT_PANID NETWORK_KEY TX_POWER ANTENNA; do
        var="RADIO_$setting"
        if [ -n "${!var:-}" ]; then
            printf -v "OT_$setting" '%s' "${!var}"
        fi
    done
fi

OT_ANTENNA="${OT_ANTENNA:-internal}"
case "$OT_ANTENNA" in
    internal | external) ;;
    *)
        echo "openthread-entrypoint: ANTENNA '$OT_ANTENNA' is neither internal nor external; using internal"
        OT_ANTENNA=internal
        ;;
esac
OT_RADIO_URL="${OT_RADIO_URL:-spinel+hdlc+uart:///dev/ttyAMA0?uart-baudrate=460800&uart-flow-control}"
OT_INTERFACE="${OT_INTERFACE:-wpan0}"
OT_RCP_RESET="${OT_RCP_RESET:-1}"
OT_NETWORK_NAME="${OT_NETWORK_NAME:-NodeScale}"
# The insecure dev network key: well known, and carried by node firmware built
# with the framework's defaults (see the header). Used only when OT_NETWORK_KEY
# is unset, and logged when it is.
OT_DEV_NETWORK_KEY=6ba0785efbf6c9a9156e2d153ba2faab
OT_NETWORK_KEY_IS_DEV=0
if [ -z "${OT_NETWORK_KEY:-}" ]; then
    OT_NETWORK_KEY="$OT_DEV_NETWORK_KEY"
    OT_NETWORK_KEY_IS_DEV=1
fi
OT_CHANNELS="${OT_CHANNELS:-15 20 25}"
OT_SCAN_MS="${OT_SCAN_MS:-1000}"
OT_MESH_LOCAL_PREFIX="${OT_MESH_LOCAL_PREFIX:-fdde:ad00:beef:0::/64}"
OT_GATEWAY_ADDRESS="${OT_GATEWAY_ADDRESS:-fdde:ad00:beef:0::1}"
OT_DAEMON_ARGS="${OT_DAEMON_ARGS:-}"
# Where ot-daemon keeps the network (the image's build default; a host volume).
OT_STORAGE="${OT_STORAGE:-/var/lib/openthread}"

log() { echo "openthread-entrypoint: $*"; }

if [ "$OT_NETWORK_KEY_IS_DEV" = 1 ]; then
    log "WARNING: OT_NETWORK_KEY is not set; using the insecure dev default OT_DEV_NETWORK_KEY, which is published. Anyone in radio range can join this network or read its traffic. Set OT_NETWORK_KEY (and the same key on the nodes)."
fi

# No radio: when the radio URL names a device that does not exist, wait for a
# stop signal and exit 0, so `restart: unless-stopped` leaves the container be
# instead of restarting a daemon that would die at once.
radio_device="${OT_RADIO_URL#*://}"
radio_device="${radio_device%%\?*}"
case "$OT_RADIO_URL" in
    *+uart://*)
        if [ ! -e "$radio_device" ]; then
            log "no radio device at $radio_device; idle"
            trap 'exit 0' TERM INT
            while :; do sleep 3600 & wait $!; done
        fi
        ;;
esac

# ot-ctl prints "Done" or "Error N: ..." and exits 0 either way, so success is
# read from the output, never from the exit status: it ends in "Done" and holds
# no "Error" line. A "Done" anywhere is not enough, since output can carry
# another command's late answer (below, where the socket is opened).
ctl() {
    local out last
    out="$(ot-ctl -I "$OT_INTERFACE" "$@" 2>&1)" || true
    printf '%s\n' "$out"
    last="$(printf '%s\n' "$out" | tr -d '\r' | sed '/^ *$/d' | tail -n 1)"
    [ "$last" = Done ] && ! printf '%s\n' "$out" | grep -q '^Error '
}

# The channel of the active dataset, as the daemon holds it (empty if none).
active_channel() {
    ctl dataset active | tr -d '\r' | sed -n 's/^Channel: *\([0-9]\{1,\}\)$/\1/p' | head -n 1
}

ctl_or_die() {
    if ! ctl "$@" > /dev/null; then
        # Name the command, never the network key's value.
        if [ "${1:-}" = dataset ] && [ "${2:-}" = networkkey ]; then
            log "ot-ctl dataset networkkey (value withheld) failed"
        else
            log "ot-ctl $* failed"
        fi
        exit 1
    fi
}

if [ "$OT_RCP_RESET" = 1 ]; then
    # A failed pulse is not fatal: a HAT without the reset line fitted still
    # runs, it just cannot be reset from here.
    rcp-reset.sh || log "RCP reset pulse failed; starting without it"
fi

# OpenThread's limit is 16 bytes; refuse here, before the daemon starts, with
# the reason rather than the bare "InvalidArgs" a too-long name gets later.
if [ -z "$OT_NETWORK_NAME" ] || [ "$(printf '%s' "$OT_NETWORK_NAME" | wc -c)" -gt 16 ]; then
    log "OT_NETWORK_NAME '$OT_NETWORK_NAME' must be 1 to 16 bytes"
    exit 1
fi

mkdir -p /run/openthread "$OT_STORAGE"

# Nodes join by name and need the network key, so a network with another name,
# key or PAN ID is a new one, and the stored network belongs to the old. The
# storage is stamped with what it was formed with: the name, and a digest of
# the name, key and PAN IDs (never the key itself). A radio file that changes
# any of them clears the storage, and the network is formed afresh below.
# Storage with no stamp is checked against the stored dataset instead.
NAME_STAMP="$OT_STORAGE/network-name"
FORMED_STAMP="$OT_STORAGE/network-formed"
formed="$(printf '%s\n' "$OT_NETWORK_NAME" "$OT_NETWORK_KEY" "${OT_PANID:-}" "${OT_EXT_PANID:-}" | sha256sum)"
formed="${formed%% *}"
if [ -f "$FORMED_STAMP" ] && [ "$(cat "$FORMED_STAMP")" != "$formed" ]; then
    old_name="$(cat "$NAME_STAMP" 2> /dev/null || true)"
    if [ "$old_name" != "$OT_NETWORK_NAME" ]; then
        log "network renamed '$old_name' -> '$OT_NETWORK_NAME': clearing the stored network"
    else
        log "network '$OT_NETWORK_NAME' has a new key or PAN ID: clearing the stored network"
    fi
    find "$OT_STORAGE" -mindepth 1 -delete
fi

log "starting ot-daemon on $OT_INTERFACE ($OT_RADIO_URL)"
# shellcheck disable=SC2086  # OT_DAEMON_ARGS is a word list on purpose
ot-daemon -I "$OT_INTERFACE" -v $OT_DAEMON_ARGS "$OT_RADIO_URL" &
daemon_pid=$!
trap 'kill -TERM "$daemon_pid" 2>/dev/null || true' TERM INT

ready=0
for _ in $(seq 1 30); do
    if ! kill -0 "$daemon_pid" 2>/dev/null; then
        wait "$daemon_pid" || true
        log "ot-daemon exited during startup"
        exit 1
    fi
    if ctl state > /dev/null; then
        ready=1
        break
    fi
    sleep 1
done
if [ "$ready" != 1 ]; then
    log "ot-daemon did not answer on its control socket within 30 s"
    kill -TERM "$daemon_pid" 2>/dev/null || true
    exit 1
fi

# The first four groups of a /64 prefix, expanded, so "fdde:ad00:beef:0::/64"
# and "fdde:ad00:beef::/64" compare equal.
prefix64() {
    local p="${1%%/*}" head tail out=() i
    if [[ "$p" == *::* ]]; then head="${p%%::*}"; tail="${p#*::}"; else head="$p"; tail=""; fi
    IFS=: read -r -a h <<< "$head"
    IFS=: read -r -a t <<< "$tail"
    # ${a[@]+...}: an empty half (as in "fd00::") is not an unset variable.
    out=(${h[@]+"${h[@]}"})
    for ((i = ${#out[@]} + ${#t[@]}; i < 8; i++)); do out+=(0); done
    out+=(${t[@]+"${t[@]}"})
    printf '%04x:%04x:%04x:%04x' "0x${out[0]:-0}" "0x${out[1]:-0}" "0x${out[2]:-0}" "0x${out[3]:-0}"
}

# The quietest channel of a space-separated list, by an energy scan of each
# (the first on a tie). With no reading at all, one of them at random. Logs the
# readings to stderr, so the caller's $(...) gets only the channel.
pick_channel() {
    local list ch rssi best="" best_rssi="" readings=""
    read -r -a list <<< "$1"
    for ch in "${list[@]}"; do
        # A table row: "| 15 |  -35 |".
        rssi="$(ctl scan energy "$OT_SCAN_MS" "$ch" | sed -n "s/^| *$ch *| *\(-\{0,1\}[0-9]\{1,\}\) *|.*/\1/p" | head -n 1)"
        [ -n "$rssi" ] || continue
        readings="$readings $ch:${rssi}dBm"
        if [ -z "$best" ] || [ "$rssi" -lt "$best_rssi" ]; then
            best="$ch"
            best_rssi="$rssi"
        fi
    done
    if [ -n "$best" ]; then
        log "energy scan:$readings" >&2
    else
        best="${list[RANDOM % ${#list[@]}]}"
        log "energy scan gave no reading; channel $best at random" >&2
    fi
    printf '%s' "$best"
}

wanted_prefix="${OT_MESH_LOCAL_PREFIX%/*}"
if active="$(ctl dataset active)"; then
    stored_prefix="$(printf '%s\n' "$active" | sed -n 's/^Mesh Local Prefix: *\([^/]*\)\/64.*/\1/p' | tr -d '\r')"
    stored_name="$(printf '%s\n' "$active" | sed -n 's/^Network Name: //p' | tr -d '\r')"
    log "restoring the stored Thread network '$stored_name' (mesh-local prefix $stored_prefix/64)"
    # Nodes join by name, so a stored network under another name is one no
    # node configured for OT_NETWORK_NAME will find. A rename through the
    # radio file clears the storage above; this catches storage with no stamp.
    if [ "$stored_name" != "$OT_NETWORK_NAME" ]; then
        log "the stored network is '$stored_name', not OT_NETWORK_NAME '$OT_NETWORK_NAME'. Empty"
        log "the network's storage (the host folder mounted at $OT_STORAGE) to form '$OT_NETWORK_NAME'"
        log "(every node must then be configured for the new name)."
        kill -TERM "$daemon_pid" 2>/dev/null || true
        exit 1
    fi
    if [ "$(prefix64 "$stored_prefix")" != "$(prefix64 "$wanted_prefix")" ]; then
        log "the stored network's mesh-local prefix ($stored_prefix/64) is not OT_MESH_LOCAL_PREFIX ($OT_MESH_LOCAL_PREFIX),"
        log "so OT_GATEWAY_ADDRESS ($OT_GATEWAY_ADDRESS) would be unreachable. Set OT_MESH_LOCAL_PREFIX to match,"
        log "or empty the network's storage (the host folder mounted at $OT_STORAGE) to form a new network (every node must then rejoin)."
        kill -TERM "$daemon_pid" 2>/dev/null || true
        exit 1
    fi
else
    log "no stored Thread network; forming '$OT_NETWORK_NAME'"
    ctl_or_die dataset init new
    ctl_or_die dataset networkname "$OT_NETWORK_NAME"
    ctl_or_die dataset meshlocalprefix "$wanted_prefix"
    # OT_CHANNEL, when set, is the channel, scanned or not and in OT_CHANNELS
    # or not; unset, the quietest of OT_CHANNELS.
    channel="${OT_CHANNEL:-$(pick_channel "$OT_CHANNELS")}"
    log "forming on channel $channel"
    ctl_or_die dataset channel "$channel"
    [ -n "${OT_PANID:-}" ] && ctl_or_die dataset panid "$OT_PANID"
    [ -n "${OT_EXT_PANID:-}" ] && ctl_or_die dataset extpanid "$OT_EXT_PANID"
    ctl_or_die dataset networkkey "$OT_NETWORK_KEY"
    ctl_or_die dataset commit active
    # Read back what was committed. `dataset init new` picks a random channel,
    # and a `dataset channel` that never took effect leaves the network on it.
    # Refuse that before Thread starts, and clear what the commit stored, so
    # the container's restart forms again rather than restore a network on a
    # channel nobody chose.
    # A read that fails leaves it empty, which is refused below like any
    # other channel.
    formed_channel="$(active_channel || true)"
    if [ "$formed_channel" != "$channel" ]; then
        log "ERROR: asked to form on channel $channel, but the active dataset says channel '${formed_channel}'; clearing it, not starting"
        kill -TERM "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
        find "$OT_STORAGE" -mindepth 1 -delete
        exit 1
    fi
fi

# The antenna, in diagnostics mode, which needs the interface down. An RCP
# without `diag antenna` (older than the command) runs the on-board antenna it
# selects at boot: fine when that is the one asked for, logged loudly when not,
# and Thread starts either way.
set_antenna() {
    local out
    if ! ctl diag start > /dev/null; then
        log "ot-ctl diag start failed; the antenna stays as the RCP has it"
        return
    fi
    if out="$(ctl diag antenna "$OT_ANTENNA")"; then
        log "antenna: $OT_ANTENNA"
    elif [ "$OT_ANTENNA" = internal ]; then
        log "antenna: the RCP has no diag antenna; it runs the on-board antenna"
    else
        log "ERROR: antenna external asked for, but the RCP refused it ($(printf '%s' "$out" | tr '\n' ' ')); it runs the on-board antenna. Flash a current wp2_mg24_rcp_ot"
    fi
    ctl diag stop > /dev/null || log "ot-ctl diag stop failed"
}
set_antenna

ctl_or_die txpower "${OT_TX_POWER:-10}"
ctl_or_die ifconfig up
ctl_or_die thread start
# nodad: the address is ours by construction, and a tentative address would
# refuse gateway-server's bind for the first second after every start.
if ! ip -6 addr replace "$OT_GATEWAY_ADDRESS/64" dev "$OT_INTERFACE" nodad; then
    log "could not add $OT_GATEWAY_ADDRESS to $OT_INTERFACE"
    exit 1
fi

# Everything the gateway sends into the mesh-local prefix leaves from
# OT_GATEWAY_ADDRESS, not only its advertisements. gateway-server polls from a
# socket bound to "::", so the kernel picks the source, and wpan0's addresses
# (this one, the mesh-local EID, the routing locator) tie under RFC 6724: the
# pick follows the order ot-daemon happened to add them. When it is the RLOC,
# OpenThread on the node answers from its own RLOC, a different address from
# the one polled, and gateway-server drops every reply as unmatched. On one
# gateway an ot-daemon restart did exactly that: the dev kit answered every poll
# and stayed offline. A preferred source on the prefix's route breaks the tie. The
# kernel recreates that route whenever ot-daemon re-adds its addresses (a
# re-attach, a new partition), so it is checked again every few seconds for as
# long as the daemon runs.
mesh_route="$wanted_prefix/64"
# The kernel prints addresses in canonical form (fdde:ad00:beef::1), which the
# setting need not be written in (fdde:ad00:beef:0::1); compare in its form.
gateway_src="$(ip -6 route get "$OT_GATEWAY_ADDRESS" | sed -n 's/^local \([^ ]*\) .*/\1/p')"
pin_source() {
    ip -6 route show "$mesh_route" dev "$OT_INTERFACE" 2> /dev/null | grep -q " src $gateway_src " && return 0
    if ip -6 route replace "$mesh_route" dev "$OT_INTERFACE" proto kernel metric 256 src "$OT_GATEWAY_ADDRESS"; then
        log "mesh-local traffic leaves from $OT_GATEWAY_ADDRESS"
    else
        log "could not pin the source of $mesh_route to $OT_GATEWAY_ADDRESS"
    fi
}
pin_source
(
    while kill -0 "$daemon_pid" 2> /dev/null; do
        sleep 5
        pin_source
    done
) &
pin_loop_pid=$!

printf '%s\n' "$OT_NETWORK_NAME" > "$NAME_STAMP"
printf '%s\n' "$formed" > "$FORMED_STAMP"

# Only now is the control socket opened to gateway-server. ot-daemon creates it
# root's, 0755, and connecting to a Unix socket needs write permission on it;
# gateway-server runs unprivileged, so it is opened to every user (the
# directory is a volume only this container and gateway-server mount). Not
# before: the daemon serves one session at a time and a new connection closes
# the old, so gateway-server's polls would cut this script's commands short:
# an empty energy scan, and a `dataset channel` that never takes, leaving the
# random channel of `dataset init new`.
# The channel is read first: once the socket opens, gateway-server's polls
# may cut the read short.
started_channel="$(active_channel || true)"
chmod 0666 "/run/openthread/openthread-$OT_INTERFACE.sock"
log "Thread started on channel ${started_channel}; gateway address $OT_GATEWAY_ADDRESS on $OT_INTERFACE"

# A signal interrupts `wait` as soon as the trap has forwarded it; wait again
# so the container exits only once the daemon has saved its state and gone.
status=0
wait "$daemon_pid" || status=$?
if kill -0 "$daemon_pid" 2>/dev/null; then
    status=0
    wait "$daemon_pid" || status=$?
fi
log "ot-daemon exited with status $status"
# The loop would end only at its next check, up to 5 s on, after one more pass that calls ip
# again; stop it now, so it changes nothing once the entrypoint has exited. A killed child's
# status (143) is not the daemon's.
if kill "$pin_loop_pid" 2> /dev/null; then
    wait "$pin_loop_pid" 2> /dev/null || :
fi
exit "$status"
