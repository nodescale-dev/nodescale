#!/bin/sh
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Entrypoint for the zigbee2mqtt container: run Zigbee2MQTT on the radio its
# file names, or idle.
#
# compose.zigbee.yml mounts this file over the image's entrypoint, as the
# openthread overlay mounts its own, so start-up logic ships with the compose
# files.
#
# The radio's file. RADIO names it (RADIO_DIR/<RADIO>.conf), and this service
# runs Zigbee2MQTT only while the file says PROTOCOL=zigbee; otherwise it idles
# holding no serial port, so the radio is driven by one service at a time. With
# RADIO unset it reads no file and runs on its own settings. The Zigbee2MQTT
# image has no bash, so this reads the file in POSIX sh by radio-config.sh's
# rules rather than sourcing it: KEY=VALUE lines, # comments, values taken
# literally and never evaluated, the last line for a key wins, a missing file is
# off. Its Zigbee settings:
#
#   CHANNEL   The Zigbee channel, 11 to 26. Read when the network is formed:
#             changing it later makes every device join again, so set it once.
#   TX_POWER  Transmit power in dBm.
#
# Settings (environment, all optional):
#   ZIGBEE_SERIAL_PORT  The coordinator's serial device. Default /dev/ttyACM0;
#                       compose.zigbee.yml gives the container the host's
#                       coordinator as /dev/zigbee-coordinator and names that.
#                       When it does not exist, the container logs "no radio
#                       device at <path>; idle" and waits, rather than restart
#                       in a loop.
#   ZIGBEE_ADAPTER      Zigbee2MQTT's adapter type for the coordinator: ember
#                       (the default), zstack, deconz, zigate or zboss.
#   ZIGBEE_BAUD         The serial port's baud rate. Default 115200.
#   ZIGBEE_RTSCTS       true or false: hardware flow control. Default false.
#   ZIGBEE_BASE_TOPIC   The MQTT topic Zigbee2MQTT publishes under. Default
#                       zigbee2mqtt; gateway-server reads the same setting.
#
# Each reaches Zigbee2MQTT as one of its ZIGBEE2MQTT_CONFIG_* overrides of
# /app/data/configuration.yaml. That file is seeded from this overlay's
# configuration.yaml on the first start and is Zigbee2MQTT's own after that: it
# writes the generated network key and PAN IDs into it.

set -eu

RADIO_DIR="${RADIO_DIR:-/radio}"
DATA="${ZIGBEE2MQTT_DATA:-/app/data}"
SEED="${ZIGBEE_SEED_CONFIG:-/usr/local/share/zigbee/configuration.yaml}"
PORT="${ZIGBEE_SERIAL_PORT:-/dev/ttyACM0}"

# radio_value <key>: the key's value in the radio's file, or nothing.
radio_value() {
    [ -n "${RADIO:-}" ] && [ -f "$RADIO_DIR/$RADIO.conf" ] || return 0
    found=""
    while IFS= read -r line || [ -n "$line" ]; do
        line="$(printf '%s' "$line" | tr -d '\r')"
        case "$line" in
            '' | '#'*) continue ;;
            "$1="*) found="${line#*=}" ;;
        esac
    done < "$RADIO_DIR/$RADIO.conf"
    printf '%s' "$found"
}

# idle <reason>: park the service without touching the radio, until it is
# stopped. A restart reads the file again.
idle() {
    echo "zigbee: $1; idle"
    trap 'exit 0' TERM INT
    while :; do
        sleep 3600 &
        wait $! || true
    done
}

# While `nodescale-gateway radio` drives the HAT radio this service uses, it keeps a file named
# for that radio in HAT_BUSY_DIR. Wait for it to go before touching the radio, so a start from
# the console, gateway-server or udev during a flash takes no serial port and pulses no reset.
HAT_BUSY_DIR="${HAT_BUSY_DIR:-/run/nodescale-radio-busy}"
if [ -e "$HAT_BUSY_DIR/2p4ghz" ]; then
    echo "zigbee: a radio command is driving the HAT's 2p4ghz radio; waiting for it to end"
    trap 'exit 0' TERM INT
    while [ -e "$HAT_BUSY_DIR/2p4ghz" ]; do sleep 1 & wait $! || true; done
    trap - TERM INT
fi

if [ -n "${RADIO:-}" ]; then
    protocol="$(radio_value PROTOCOL)"
    protocol="${protocol:-off}"
    [ "$protocol" = zigbee ] || idle "radio $RADIO runs '$protocol', not zigbee"
fi
[ -e "$PORT" ] || idle "no radio device at $PORT"

if [ ! -f "$DATA/configuration.yaml" ]; then
    cp "$SEED" "$DATA/configuration.yaml"
    echo "zigbee: seeded $DATA/configuration.yaml"
fi

export ZIGBEE2MQTT_CONFIG_SERIAL_PORT="$PORT"
export ZIGBEE2MQTT_CONFIG_SERIAL_ADAPTER="${ZIGBEE_ADAPTER:-ember}"
export ZIGBEE2MQTT_CONFIG_SERIAL_BAUDRATE="${ZIGBEE_BAUD:-115200}"
export ZIGBEE2MQTT_CONFIG_SERIAL_RTSCTS="${ZIGBEE_RTSCTS:-false}"
export ZIGBEE2MQTT_CONFIG_MQTT_BASE_TOPIC="${ZIGBEE_BASE_TOPIC:-zigbee2mqtt}"
channel="$(radio_value CHANNEL)"
if [ -n "$channel" ]; then
    export ZIGBEE2MQTT_CONFIG_ADVANCED_CHANNEL="$channel"
fi
tx_power="$(radio_value TX_POWER)"
if [ -n "$tx_power" ]; then
    export ZIGBEE2MQTT_CONFIG_ADVANCED_TRANSMIT_POWER="$tx_power"
fi

coordinator="$ZIGBEE2MQTT_CONFIG_SERIAL_ADAPTER coordinator at $PORT"
echo "zigbee: ${RADIO:+radio $RADIO runs zigbee, }$coordinator${channel:+, channel $channel}"
exec "${ZIGBEE2MQTT_ENTRYPOINT:-docker-entrypoint.sh}" /sbin/tini -- node index.js
