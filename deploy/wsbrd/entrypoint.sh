#!/bin/bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# The wisun-br container's entrypoint: start wsbrd, wait for its tun0 interface, then add the
# multicast routes the mesh needs. compose.yml mounts this file over the image's copy, so a
# change to it ships with the compose files rather than an image rebuild.
#
# Arguments are wsbrd's own (compose.yml passes `-F /config/wsbrd.conf`); settings given as
# `-o name=value` win over the file's.
#
# Three things happen before wsbrd starts. The first two let a gateway with no radio, or one not
# yet given its own certificates, still run:
#
#   - No radio. When the serial device wsbrd would open (uart_device) does not exist, the
#     container logs "no radio device at <path>; idle" and waits for a stop signal, exiting 0,
#     instead of starting a wsbrd that would die at once and be restarted in a loop.
#   - Credentials. config/wsbrd.conf names no key, certificate or authority file, because wsbrd
#     reads the -F file before any -o and stops at a path that does not exist. For each one the
#     configuration does not name, the entrypoint passes the config folder's own file
#     (br_key.pem, br_cert.pem, ca_cert.pem beside the -F file). When one is not there, the
#     container logs which and idles: the image holds no credentials of its own, since any it
#     shipped would be everyone's. install.sh --radio wisun makes the network's own with
#     wsbrd/site-ca.sh (README.md). One the configuration names is left to wsbrd.
#   - A new CA. The storage (WSBRD_STORAGE) is stamped with the CA's SHA-256, and a different CA,
#     or anything but the network name in storage with no stamp, clears it, so no node rejoins on
#     keys it got under another CA.

set -euo pipefail

# While `nodescale-gateway radio` drives the HAT radio this service uses, it keeps a file named
# for that radio in HAT_BUSY_DIR. Wait for it to go before touching the radio, so a start from
# the console, gateway-server or udev during a flash takes no serial port and pulses no reset.
HAT_BUSY_DIR="${HAT_BUSY_DIR:-/run/nodescale-radio-busy}"
if [ -e "$HAT_BUSY_DIR/subghz" ]; then
    echo "wisun-br: a radio command is driving the HAT's subghz radio; waiting for it to end"
    trap 'exit 0' TERM INT
    while [ -e "$HAT_BUSY_DIR/subghz" ]; do sleep 1 & wait $! || true; done
    trap - TERM INT
fi

# RADIO, when set, names a radio file (RADIO_DIR/<RADIO>.conf) whose settings reach wsbrd as
# -o overrides: an optional hook for a gateway with more than one radio. RADIO_CONFIG is the
# shell library that reads it, mounted by the deployment that uses the hook.
RADIO_DIR="${RADIO_DIR:-/radio}"
WSBRD_STORAGE="${WSBRD_STORAGE:-/var/lib/wsbrd}"

log() { echo "wsbrd-entrypoint: $*"; }

# The -F file among the arguments.
conf_file() {
    local conf="" arg prev=""
    for arg in "$@"; do
        [ "$prev" = -F ] && conf="$arg"
        prev="$arg"
    done
    printf '%s' "$conf"
}

# The value wsbrd will use for one setting: the last `-o name=value` in the arguments, else the
# last `name = value` line of the -F file (wsbrd's own order; text after # is a comment).
setting() {
    local name="$1" conf value="" arg prev=""
    conf="$(conf_file "$@")"
    for arg in "$@"; do
        [ "$prev" = -o ] && case "$arg" in "$name="*) value="${arg#*=}" ;; esac
        prev="$arg"
    done
    if [ -z "$value" ] && [ -n "$conf" ] && [ -r "$conf" ]; then
        value="$(sed -n "s/#.*//; s/^[[:space:]]*${name}[[:space:]]*=[[:space:]]*\([^[:space:]]*\).*/\1/p" "$conf" | tail -n 1)"
    fi
    printf '%s' "$value"
}

# Waits for a stop signal and exits 0, so `restart: unless-stopped` leaves the container be.
idle() {
    log "$1; idle"
    trap 'exit 0' TERM INT
    while :; do sleep 3600 & wait $!; done
}

if [ -n "${RADIO:-}" ]; then
    # shellcheck source=/dev/null
    . "${RADIO_CONFIG:-/usr/local/lib/radio-config.sh}"
    radio_config_load "$RADIO_DIR/${RADIO}.conf"
    if [ "$RADIO_PROTOCOL" != wisun ]; then
        radio_idle "radio $RADIO runs '$RADIO_PROTOCOL', not wisun"
    fi
    if [ -z "${RADIO_NETWORK_NAME:-}" ]; then
        radio_idle "radio $RADIO runs wisun but names no NETWORK_NAME"
    fi
    for setting in NETWORK_NAME:network_name SIZE:size DOMAIN:domain CHAN_PLAN_ID:chan_plan_id \
        PHY_MODE_ID:phy_mode_id TX_POWER:tx_power ENABLE_LFN:enable_lfn; do
        var="RADIO_${setting%%:*}"
        if [ -n "${!var:-}" ]; then
            set -- "$@" -o "${setting#*:}=${!var}"
        fi
    done
    # Nodes join by name, so a renamed network is a new one: its stored keys
    # and node table belong to the old name. The storage is stamped with the
    # name it holds, and a different name clears it before wsbrd starts.
    NAME_STAMP="$WSBRD_STORAGE/network-name"
    if [ -f "$NAME_STAMP" ] && [ "$(cat "$NAME_STAMP")" != "$RADIO_NETWORK_NAME" ]; then
        echo "Network renamed '$(cat "$NAME_STAMP")' -> '$RADIO_NETWORK_NAME': clearing wsbrd's storage."
        find "$WSBRD_STORAGE" -mindepth 1 -delete
    fi
    printf '%s\n' "$RADIO_NETWORK_NAME" > "$NAME_STAMP"
fi

# No radio: idle rather than crash-loop. A CPC instance (cpc_instance) has no device path.
uart="$(setting uart_device "$@")"
if [ -n "$uart" ] && [ ! -e "$uart" ]; then
    idle "no radio device at $uart"
fi

# Credentials the configuration does not name: the config folder's own, or none and idle.
conf_dir="$(dirname "$(conf_file "$@")")"
missing=""
for pair in key:br_key.pem certificate:br_cert.pem authority:ca_cert.pem; do
    [ -z "$(setting "${pair%%:*}" "$@")" ] || continue
    if [ -e "$conf_dir/${pair#*:}" ]; then
        set -- "$@" -o "${pair%%:*}=$conf_dir/${pair#*:}"
    else
        missing="$missing ${pair#*:}"
    fi
done
if [ -n "$missing" ]; then
    idle "no${missing} in $conf_dir: the network has no credentials of its own (make them with site-ca.sh, README.md)"
fi

# The storage holds each joined node's keys (PMK, PTK) and the mesh's group keys, so a node in it
# rejoins without showing a certificate again. Under a new CA that would let in every node the
# old one admitted, so the storage is stamped with the SHA-256 of the CA file wsbrd is given,
# and a different one clears it before wsbrd starts; every node then joins again with a
# certificate the new CA signed. Storage with no stamp (made before stamping, or restored from
# such a backup) is under an unknown CA, and is cleared the same way when it holds anything but
# the network name.
CA_STAMP="$WSBRD_STORAGE/ca-cert-sha256"
ca="$(setting authority "$@")"
prefix="$(setting storage_prefix "$@")"
case "$prefix" in
    "" | "${WSBRD_STORAGE%/}" | "${WSBRD_STORAGE%/}"/*) ;;
    *) log "WARNING: wsbrd stores node keys under storage_prefix $prefix, not $WSBRD_STORAGE: they are not cleared when the CA changes" ;;
esac
if [ ! -r "$ca" ]; then
    log "WARNING: cannot read the CA ($ca): the stored node keys are not checked against it"
elif [ ! -d "$WSBRD_STORAGE" ]; then
    log "no storage folder at $WSBRD_STORAGE: no stored node keys to check against the CA"
else
    ca_sum="$(sha256sum < "$ca" | cut -d' ' -f1)"
    if { [ -f "$CA_STAMP" ] && [ "$(cat "$CA_STAMP")" != "$ca_sum" ]; } ||
        { [ ! -f "$CA_STAMP" ] && [ -n "$(find "$WSBRD_STORAGE" -mindepth 1 -maxdepth 1 ! -name network-name -print -quit)" ]; }; then
        log "the CA ($ca) is not known to be the one the stored node keys were made under: clearing wsbrd's storage"
        find "$WSBRD_STORAGE" -mindepth 1 -maxdepth 1 ! -name network-name -exec rm -rf {} +
    fi
    printf '%s\n' "$ca_sum" > "$CA_STAMP"
fi

echo "Starting wsbrd in background..."

# wsbrd's debug lines ("[DBG ]...", per-packet [rout]/[ipv6]/[iphc]) are unconditional, not
# controlled by `trace =`. They pass by default, because they are what diagnoses a mesh. On a
# stable site, `touch wsbrd/config/quiet-logs` drops them; the flag is read per line, so it
# takes effect at once, with no restart.
QUIET_FLAG_FILE=/config/quiet-logs

# One INFO line, byte-identical every time and with no payload, can run at about 11 a minute on
# an idle mesh and fill the journal. It is counted, not dropped: one summary line per
# FLOOD_COALESCE occurrences (and one at exit), so the interval between summaries still gives
# the rate. The tally is flushed only at the threshold, never because another line arrived,
# or a busy log would print every occurrence again.
FLOOD_LINE="[INFO][ipv6]: ipv6_forwarding route fail"
FLOOD_COALESCE=50
FLOOD_N=0
flush_flood() {
    if [ "$FLOOD_N" -gt 0 ]; then
        printf '%s (x%s)\n' "$FLOOD_LINE" "$FLOOD_N"
        FLOOD_N=0
    fi
}
filter_dbg() {
    # Builtins only (read/case/test/printf): no per-line process forks.
    while IFS= read -r line; do
        case "$line" in
            # Quoted: unquoted, "[INFO]" would be a glob character class.
            "$FLOOD_LINE")
                FLOOD_N=$((FLOOD_N + 1))
                if [ "$FLOOD_N" -ge "$FLOOD_COALESCE" ]; then
                    flush_flood
                fi
                ;;
            '[DBG '*)
                if [ ! -e "$QUIET_FLAG_FILE" ]; then
                    printf '%s\n' "$line"
                fi
                ;;
            *)
                printf '%s\n' "$line"
                ;;
        esac
    done
    # wsbrd's stdout closed: emit whatever is still pending rather than losing it.
    flush_flood
}

# The filter is attached by process substitution, not a pipeline, so $! is wsbrd itself.
wsbrd "$@" > >(filter_dbg) 2>&1 &
WSBRD_PID=$!

# Function to cleanup on exit
cleanup() {
    echo "Shutting down wsbrd (PID: $WSBRD_PID)..."
    kill -TERM "$WSBRD_PID" 2>/dev/null || true
    wait "$WSBRD_PID" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

# Wait for tun0 interface to appear (max 30 seconds)
echo "Waiting for tun0 interface to appear..."
for _ in {1..30}; do
    if [ -e /sys/class/net/tun0 ]; then
        echo "tun0 interface detected!"
        break
    fi
    if ! kill -0 "$WSBRD_PID" 2>/dev/null; then
        echo "Error: wsbrd process died before tun0 appeared"
        exit 1
    fi
    sleep 1
done

if [ ! -e /sys/class/net/tun0 ]; then
    echo "Error: tun0 interface did not appear within 30 seconds"
    exit 1
fi

# Configure multicast routes
echo "Configuring multicast routes on tun0..."
/usr/local/bin/tun0-mcast-routes.sh

echo "wsbrd container fully initialized (PID: $WSBRD_PID)"

# Wait for wsbrd process to complete
wait "$WSBRD_PID"
