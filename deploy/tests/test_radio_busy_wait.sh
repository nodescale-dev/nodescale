#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# The three HAT radio services' entrypoints wait while `nodescale-gateway radio` keeps their
# radio's busy file, touching nothing, and go on when it is removed. A stop signal while waiting
# exits 0. Each runs against stand-ins that record whether they were called.
#
#     bash deploy/tests/test_radio_busy_wait.sh
set -uo pipefail
DEPLOY="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0
ok() { echo "  ok: $*"; }
bad() { echo "FAIL: $*"; fails=$((fails + 1)); }
if command -v busybox > /dev/null 2>&1; then SH="busybox sh"; else SH="sh"; fi

mkdir -p "$TMP/bin" "$TMP/busy" "$TMP/dev" "$TMP/config" "$TMP/data" "$TMP/radio"
for tool in rcp-reset.sh ot-daemon ot-ctl wsbrd z2m; do
    printf '#!/bin/sh\necho %s >> "%s/calls"\n' "$tool" "$TMP" > "$TMP/bin/$tool"
done
chmod +x "$TMP/bin"/*
: > "$TMP/dev/tty"
: > "$TMP/config/br_key.pem"; : > "$TMP/config/br_cert.pem"; : > "$TMP/config/ca_cert.pem"
echo "uart_device = $TMP/dev/tty" > "$TMP/config/wsbrd.conf"

# check <name> <radio> <whether it goes on when the file goes> <command...>
check() {
    local name="$1" radio="$2" goes_on="$3" pid status=0
    shift 3
    : > "$TMP/calls"; : > "$TMP/out"; touch "$TMP/busy/$radio"
    env PATH="$TMP/bin:$PATH" HAT_BUSY_DIR="$TMP/busy" "$@" > "$TMP/out" 2>&1 &
    pid=$!
    for _ in $(seq 30); do grep -q "waiting for it to end" "$TMP/out" && break; sleep 0.1; done
    sleep 1.2
    if grep -q "driving the HAT's $radio radio; waiting" "$TMP/out" && [ ! -s "$TMP/calls" ]; then
        ok "$name: waits on the $radio busy file, touching nothing"
    else
        bad "$name: did not wait: $(cat "$TMP/out" "$TMP/calls")"
    fi
    if [ "$goes_on" = yes ]; then
        rm -f "$TMP/busy/$radio"
        for _ in $(seq 30); do [ -s "$TMP/calls" ] && break; sleep 0.1; done
        if [ -s "$TMP/calls" ]; then ok "$name: goes on once the file is gone"; else bad "$name: still waiting: $(cat "$TMP/out")"; fi
        kill -TERM "$pid" 2> /dev/null; wait "$pid" 2> /dev/null
    else
        kill -TERM "$pid"; wait "$pid" || status=$?
        if [ "$status" = 0 ]; then ok "$name: a stop while waiting exits 0"; else bad "$name: exit $status on TERM"; fi
    fi
    rm -f "$TMP/busy/$radio"
}

check wisun-br subghz yes bash "$DEPLOY/wsbrd/entrypoint.sh" -F "$TMP/config/wsbrd.conf"
check wisun-br subghz no bash "$DEPLOY/wsbrd/entrypoint.sh" -F "$TMP/config/wsbrd.conf"
# With a radio device there, so that without the wait it would reach its RCP reset.
check openthread 2p4ghz yes env OT_RADIO_URL="spinel+hdlc+uart://$TMP/dev/tty?uart-flow-control" bash "$DEPLOY/openthread/entrypoint.sh"
check openthread 2p4ghz no bash "$DEPLOY/openthread/entrypoint.sh"
# shellcheck disable=SC2086
check zigbee2mqtt 2p4ghz yes env RADIO_DIR="$TMP/radio" ZIGBEE2MQTT_DATA="$TMP/data" \
    ZIGBEE_SEED_CONFIG="$DEPLOY/zigbee/configuration.yaml" ZIGBEE2MQTT_ENTRYPOINT="$TMP/bin/z2m" \
    ZIGBEE_SERIAL_PORT="$TMP/dev/tty" $SH "$DEPLOY/zigbee/entrypoint.sh"

# A subghz file does not hold the 2.4 GHz services back, nor the reverse.
touch "$TMP/busy/subghz"
: > "$TMP/calls"
# shellcheck disable=SC2086
env PATH="$TMP/bin:$PATH" HAT_BUSY_DIR="$TMP/busy" RADIO_DIR="$TMP/radio" ZIGBEE2MQTT_DATA="$TMP/data" \
    ZIGBEE_SEED_CONFIG="$DEPLOY/zigbee/configuration.yaml" ZIGBEE2MQTT_ENTRYPOINT="$TMP/bin/z2m" \
    ZIGBEE_SERIAL_PORT="$TMP/dev/tty" "$DEPLOY/tests/run_timeout.sh" 3 $SH "$DEPLOY/zigbee/entrypoint.sh" > "$TMP/out" 2>&1
if grep -q z2m "$TMP/calls"; then ok "zigbee2mqtt: the subghz file does not hold it"; else bad "zigbee2mqtt held by the subghz file: $(cat "$TMP/out")"; fi
rm -f "$TMP/busy/subghz"

if [ "$fails" = 0 ]; then echo "test_radio_busy_wait: all passed"; else echo "test_radio_busy_wait: $fails failed"; exit 1; fi
