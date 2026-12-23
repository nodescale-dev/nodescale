#!/bin/bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Tests for the openthread container's scripts, with no GPIO and no radio.
#
# rcp-reset.sh runs against fake gpioset/gpiofind binaries on PATH that record
# their arguments, for both libgpiod v2 and v1, so the exact pulse it would
# drive is checked without a gpiochip. The entrypoint's prefix64 function is
# sourced out of the shipped file and checked on the prefix spellings a stored
# dataset and an operator's setting can use; the whole entrypoint runs against
# a fake ot-daemon and ot-ctl to check what it forms and what it refuses.

set -euo pipefail

SCRIPT_DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" && pwd )"
OT_DIR="$( dirname "$SCRIPT_DIR" )/openthread"

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

FAILURES=0
fail() { echo "FAIL: $*"; FAILURES=$((FAILURES + 1)); }
pass() { echo "  ok: $*"; }

# fake_gpiod <dir> <major>: gpioset (and for v1, gpiofind) that log their argv.
fake_gpiod() {
    local dir="$1" major="$2"
    mkdir -p "$dir"
    cat > "$dir/gpioset" <<EOF
#!/bin/bash
if [ "\${1:-}" = --version ]; then echo "gpioset (libgpiod) v${major}.1.0"; exit 0; fi
echo "gpioset \$*" >> "$dir/calls"
EOF
    cat > "$dir/gpiofind" <<EOF
#!/bin/bash
echo "gpiofind \$*" >> "$dir/calls"
[ "\$1" = GPIO23 ] && echo "gpiochip0 23" || exit 1
EOF
    cat > "$dir/sleep" <<EOF
#!/bin/bash
echo "sleep \$*" >> "$dir/calls"
EOF
    chmod +x "$dir/gpioset" "$dir/gpiofind" "$dir/sleep"
}

# --- rcp-reset.sh, libgpiod v2 ---
fake_gpiod "$TMP/v2" 2
if PATH="$TMP/v2:$PATH" bash "$OT_DIR/rcp-reset.sh" > "$TMP/v2.out" 2>&1; then pass "v2: exit 0"; else fail "v2 failed: $(cat "$TMP/v2.out")"; fi
EXPECTED='gpioset --toggle 100ms,0 GPIO23=0
sleep 0.500'
if [ "$(cat "$TMP/v2/calls")" = "$EXPECTED" ]; then pass "v2: GPIO23 low 100 ms by name, then settle"; else fail "v2 calls: $(cat "$TMP/v2/calls")"; fi
if grep -q GPIO25 "$TMP/v2/calls"; then fail "v2 drove GPIO25"; else pass "v2: GPIO25 (boot select) never driven"; fi

# --- rcp-reset.sh, libgpiod v1, with custom timing ---
fake_gpiod "$TMP/v1" 1
if PATH="$TMP/v1:$PATH" RCP_RESET_HOLD_MS=250 RCP_RESET_SETTLE_MS=1500 bash "$OT_DIR/rcp-reset.sh" > "$TMP/v1.out" 2>&1; then
    pass "v1: exit 0"
else
    fail "v1 failed: $(cat "$TMP/v1.out")"
fi
EXPECTED='gpiofind GPIO23
gpioset --mode=time --usec=250000 gpiochip0 23=0
sleep 1.500'
if [ "$(cat "$TMP/v1/calls")" = "$EXPECTED" ]; then pass "v1: line found by name, pulsed by chip+offset"; else fail "v1 calls: $(cat "$TMP/v1/calls")"; fi

# --- a missing line fails loudly (v1 names lines through gpiofind) ---
if PATH="$TMP/v1:$PATH" RCP_RESET_LINE=GPIO99 bash "$OT_DIR/rcp-reset.sh" > "$TMP/noline.out" 2>&1; then
    fail "unknown line accepted"
else
    pass "unknown line: non-zero exit"
fi

# --- --dry-run drives nothing ---
fake_gpiod "$TMP/dry" 2
if PATH="$TMP/dry:$PATH" bash "$OT_DIR/rcp-reset.sh" --dry-run > "$TMP/dry.out" 2>&1; then pass "dry run: exit 0"; else fail "dry run failed"; fi
if [ -e "$TMP/dry/calls" ]; then fail "dry run ran: $(cat "$TMP/dry/calls")"; else pass "dry run: no gpioset, no sleep"; fi
if grep -q 'dry-run: gpioset --toggle 100ms,0 GPIO23=0' "$TMP/dry.out"; then pass "dry run: prints the pulse"; else fail "dry run output: $(cat "$TMP/dry.out")"; fi

# --- no gpioset: a real run fails, a dry run still explains itself ---
mkdir -p "$TMP/nogpio"
ln -s "$(command -v bash)" "$TMP/nogpio/bash"
for tool in grep sed printf; do
    if command -v "$tool" > /dev/null 2>&1 && [ -x "$(command -v "$tool")" ]; then ln -s "$(command -v "$tool")" "$TMP/nogpio/$tool"; fi
done
if PATH="$TMP/nogpio" bash "$OT_DIR/rcp-reset.sh" > "$TMP/nogpio.out" 2>&1; then
    fail "reset without gpioset reported success"
else
    if grep -q "gpioset not found" "$TMP/nogpio.out"; then pass "no gpioset: fails and says why"; else fail "no gpioset output: $(cat "$TMP/nogpio.out")"; fi
fi
if PATH="$TMP/nogpio" bash "$OT_DIR/rcp-reset.sh" --dry-run > /dev/null 2>&1; then pass "no gpioset: dry run still works"; else fail "no gpioset dry run failed"; fi

# --- bad arguments ---
if bash "$OT_DIR/rcp-reset.sh" --bogus > /dev/null 2>&1; then fail "unknown flag accepted"; else pass "unknown flag refused"; fi
if RCP_RESET_HOLD_MS=0.1 bash "$OT_DIR/rcp-reset.sh" --dry-run > /dev/null 2>&1; then fail "fractional hold accepted"; else pass "non-integer timing refused"; fi

# --- entrypoint prefix64: the stored-network check compares /64s, not strings ---
sed -n '/^prefix64() {/,/^}/p' "$OT_DIR/entrypoint.sh" > "$TMP/prefix64.sh"
if ! grep -q 'printf' "$TMP/prefix64.sh"; then
    fail "could not extract prefix64 from entrypoint.sh"
else
    # shellcheck disable=SC1091
    source "$TMP/prefix64.sh"
    check_prefix() {
        local got
        got="$(prefix64 "$1")"
        if [ "$got" = "$2" ]; then pass "prefix64 $1 -> $2"; else fail "prefix64 $1 -> $got, want $2"; fi
    }
    check_prefix "fdde:ad00:beef:0::/64" "fdde:ad00:beef:0000"
    check_prefix "fdde:ad00:beef::" "fdde:ad00:beef:0000"
    check_prefix "fdde:ad00:beef:0:0:0:0:0" "fdde:ad00:beef:0000"
    check_prefix "FD12:3::" "fd12:0003:0000:0000"
    check_prefix "fd00:1:2:3:4::/64" "fd00:0001:0002:0003"
    if [ "$(prefix64 "fdde:ad00:beef:0::")" != "$(prefix64 "fdde:ad00:beef:1::")" ]; then
        pass "different /64s differ"
    else
        fail "different /64s compared equal"
    fi
fi

# --- entrypoint ctl_or_die: a failed command never logs the network key ---
{
    sed -n '/^log() {/p' "$OT_DIR/entrypoint.sh"
    sed -n '/^ctl() {/,/^}/p' "$OT_DIR/entrypoint.sh"
    sed -n '/^ctl_or_die() {/,/^}/p' "$OT_DIR/entrypoint.sh"
} > "$TMP/ctl.sh"
mkdir -p "$TMP/failctl"
printf '#!/bin/bash\necho "Error 7: InvalidArgs"\n' > "$TMP/failctl/ot-ctl"
chmod +x "$TMP/failctl/ot-ctl"
KEY=00112233445566778899aabbccddeeff
if ! grep -q '^ctl_or_die() {' "$TMP/ctl.sh"; then
    fail "could not extract ctl_or_die from entrypoint.sh"
else
    # ctl_or_die exits on failure, so run it in a child shell.
    PATH="$TMP/failctl:$PATH" OT_INTERFACE=wpan0 bash -c \
        "source '$TMP/ctl.sh'; ctl_or_die dataset networkkey $KEY" > "$TMP/ctl.out" 2>&1 || true
    if grep -q "$KEY" "$TMP/ctl.out"; then
        fail "a failed networkkey command logged the key: $(cat "$TMP/ctl.out")"
    elif grep -q "dataset networkkey" "$TMP/ctl.out"; then
        pass "failed networkkey: says which command, not the key"
    else
        fail "failed networkkey: no log line: $(cat "$TMP/ctl.out")"
    fi
    PATH="$TMP/failctl:$PATH" OT_INTERFACE=wpan0 bash -c \
        "source '$TMP/ctl.sh'; ctl_or_die txpower 20" > "$TMP/ctl2.out" 2>&1 || true
    if grep -q "ot-ctl txpower 20 failed" "$TMP/ctl2.out"; then pass "other failures log in full"; else fail "other failure: $(cat "$TMP/ctl2.out")"; fi
    # Another command's late "Done" ahead of this one's error is not success.
    mkdir -p "$TMP/lateDone"
    printf '#!/bin/bash\necho Done\necho "Error 13: InvalidState"\n' > "$TMP/lateDone/ot-ctl"
    chmod +x "$TMP/lateDone/ot-ctl"
    if PATH="$TMP/lateDone:$PATH" OT_INTERFACE=wpan0 bash -c "source '$TMP/ctl.sh'; ctl dataset channel 25" > /dev/null 2>&1; then
        fail "a late Done followed by an error read as success"
    else
        pass "a late Done followed by an error is a failure"
    fi
fi

# --- the whole entrypoint, against a fake daemon: form or restore ---
# ot-ctl answers from a stored dataset file (none = no network yet) and
# energy.<channel> files (none = no reading), refuses `diag antenna` as an RCP
# older than the command does when a file `noantenna` exists, and logs every
# command; ot-daemon runs until `ip` has pinned the gateway address,
# which is the entrypoint's last step; mkdir and chmod stand in for the
# container's writable /run and /var/lib.
fake_ot() {
    local dir="$1"
    rm -rf "$dir"
    mkdir -p "$dir"
    cat > "$dir/ot-ctl" <<EOF
#!/bin/bash
shift 2  # -I wpan0
echo "\$*" >> "$dir/ctl"
case "\$*" in
    "dataset active")
        # A file 'noreadback' makes every read of it fail.
        if [ -f "$dir/stored" ] && [ ! -f "$dir/noreadback" ]; then cat "$dir/stored"; echo Done; else echo "Error 23: NotFound"; fi ;;
    "dataset init new")
        echo 18 > "$dir/buffer.channel"; echo Done ;;  # its "random" channel
    "dataset channel "*)
        # A file 'stuck' makes the channel not take.
        [ -f "$dir/stuck" ] || echo "\${!#}" > "$dir/buffer.channel"; echo Done ;;
    "dataset commit active")  # stored, as the real daemon stores it
        printf 'Active Timestamp: 1\nChannel: %s\n' "\$(cat "$dir/buffer.channel")" > "$dir/stored"
        touch "$dir/storage/0_new.data"; echo Done ;;
    "scan energy "*)
        ch="\${!#}"
        if [ -f "$dir/energy.\$ch" ]; then
            printf '| Ch | RSSI |\n+----+------+\n| %s |  %s |\n' "\$ch" "\$(cat "$dir/energy.\$ch")"
        fi
        echo Done ;;
    "diag antenna "*)
        if [ -f "$dir/noantenna" ]; then
            echo "diag feature 'antenna' is not supported"; echo "Error 35: InvalidCommand"
        else
            echo "antenna \${!#}"; echo Done
        fi ;;
    *) echo Done ;;
esac
EOF
    cat > "$dir/ot-daemon" <<EOF
#!/bin/bash
echo "ot-daemon \$*" >> "$dir/daemon"
while [ ! -e "$dir/stop" ]; do sleep 0.1; done
EOF
    cat > "$dir/ip" <<EOF
#!/bin/bash
echo "ip \$*" >> "$dir/ip.log"
[ -e "$dir/hold" ] || touch "$dir/stop"
EOF
    # The radio's serial device: present, unless a test removes it.
    : > "$dir/rcp"
    printf '#!/bin/bash\n' > "$dir/mkdir"
    # chmod logs to its own file and, in order, among the ot-ctl commands.
    printf '#!/bin/bash\necho "chmod $*" >> "%s/chmod.log"\necho "chmod $*" >> "%s/ctl"\n' "$dir" "$dir" > "$dir/chmod"
    chmod +x "$dir/ot-ctl" "$dir/ot-daemon" "$dir/ip" "$dir/mkdir" "$dir/chmod"
    mkdir -p "$dir/storage"
}
run_entrypoint() { # run_entrypoint <dir> [VAR=value ...]
    local dir="$1"
    shift
    env PATH="$dir:$PATH" OT_RCP_RESET=0 OT_STORAGE="$dir/storage" RADIO_DIR="$dir/radio" \
        OT_RADIO_URL="spinel+hdlc+uart://$dir/rcp?uart-baudrate=460800&uart-flow-control" \
        RADIO_CONFIG="$(dirname "$OT_DIR")/radio/radio-config.sh" "$@" \
        "$SCRIPT_DIR/run_timeout.sh" 20 bash "$OT_DIR/entrypoint.sh" > "$dir/out" 2>&1
}
# radio_file <dir> <line>...: the 2p4ghz radio file (the shipped reader is RADIO_CONFIG).
radio_file() {
    local dir="$1"
    shift
    mkdir -p "$dir/radio"
    printf '%s\n' "$@" > "$dir/radio/2p4ghz.conf"
}
STORED='Active Timestamp: 1
Channel: 20
Mesh Local Prefix: fdde:ad00:beef:0::/64
Network Name: Lab-Net-1
PAN ID: 0x1234'
DEFAULT_KEY=6ba0785efbf6c9a9156e2d153ba2faab

fake_ot "$TMP/form"
printf '%s\n' -35 > "$TMP/form/energy.15"
printf '%s\n' -73 > "$TMP/form/energy.20"
printf '%s\n' -80 > "$TMP/form/energy.25"
if run_entrypoint "$TMP/form" OT_NETWORK_NAME=Lab-Net-1; then pass "form: exit 0"; else fail "form: $(cat "$TMP/form/out")"; fi
for want in "dataset init new" "dataset networkname Lab-Net-1" "dataset networkkey $DEFAULT_KEY" \
    "dataset commit active" "ifconfig up" "thread start"; do
    if grep -qx "$want" "$TMP/form/ctl"; then pass "form: ot-ctl $want"; else fail "form: no '$want' in $(tr '\n' ';' < "$TMP/form/ctl")"; fi
done
if [ "$(sed -n 's/^dataset channel //p' "$TMP/form/ctl")" = 25 ]; then
    pass "form: the quietest candidate, 25 at -80 dBm"
else
    fail "form: channel $(sed -n 's/^dataset channel //p' "$TMP/form/ctl"), want 25"
fi
if [ "$(grep '^scan energy' "$TMP/form/ctl" | tr '\n' ';')" = "scan energy 1000 15;scan energy 1000 20;scan energy 1000 25;" ]; then
    pass "form: scans each candidate for 1 s, nothing else"
else
    fail "form scans: $(grep '^scan energy' "$TMP/form/ctl" | tr '\n' ';')"
fi
if grep -q "energy scan: 15:-35dBm 20:-73dBm 25:-80dBm" "$TMP/form/out"; then pass "form: logs the readings"; else fail "form: readings not logged: $(cat "$TMP/form/out")"; fi
if grep -q "Thread started on channel 25;" "$TMP/form/out"; then
    pass "form: the started line names the channel the daemon holds"
else
    fail "form: started line: $(grep 'Thread started' "$TMP/form/out")"
fi
# ot-daemon serves one session at a time; gateway-server's polls must not cut
# the forming commands short, so its socket opens only once Thread is up.
if [ "$(grep -n '^chmod 0666' "$TMP/form/ctl" | cut -d: -f1)" -gt "$(grep -nx 'thread start' "$TMP/form/ctl" | cut -d: -f1)" ] 2> /dev/null; then
    pass "form: the control socket opens to gateway-server only after thread start"
else
    fail "form: socket opened before the network was up: $(tr '\n' ';' < "$TMP/form/ctl")"
fi

# A `dataset channel` that does not take leaves the network on the random
# channel of `dataset init new` (18) while the log says 25: refused.
fake_ot "$TMP/stuck"
printf '%s\n' -35 > "$TMP/stuck/energy.15"
printf '%s\n' -80 > "$TMP/stuck/energy.25"
touch "$TMP/stuck/stuck"
if run_entrypoint "$TMP/stuck" OT_NETWORK_NAME=n; then
    fail "stuck channel: started on a channel nobody chose: $(cat "$TMP/stuck/out")"
else
    if grep -qx "thread start" "$TMP/stuck/ctl"; then fail "stuck channel: thread started"; else pass "stuck channel: refused, thread not started"; fi
    if grep -q "asked to form on channel 25, but the active dataset says channel '18'" "$TMP/stuck/out"; then
        pass "stuck channel: logs both channels"
    else
        fail "stuck channel: log: $(cat "$TMP/stuck/out")"
    fi
    if [ -z "$(ls -A "$TMP/stuck/storage")" ]; then pass "stuck channel: storage cleared, the restart forms again"; else fail "stuck channel: storage left: $(ls -A "$TMP/stuck/storage")"; fi
fi
# A read-back that fails is refused like a wrong channel, never left stored.
fake_ot "$TMP/noread"
printf '%s\n' -35 > "$TMP/noread/energy.15"
printf '%s\n' -80 > "$TMP/noread/energy.25"
touch "$TMP/noread/noreadback"
if run_entrypoint "$TMP/noread" OT_NETWORK_NAME=n; then
    fail "failed read-back: started: $(cat "$TMP/noread/out")"
else
    if grep -q "asked to form on channel 25, but the active dataset says channel ''" "$TMP/noread/out"; then
        pass "failed read-back: refused and logged"
    else
        fail "failed read-back: log: $(cat "$TMP/noread/out")"
    fi
    if [ -z "$(ls -A "$TMP/noread/storage")" ]; then pass "failed read-back: storage cleared"; else fail "failed read-back: storage left: $(ls -A "$TMP/noread/storage")"; fi
fi
# gateway-server is unprivileged and must be able to connect.
if grep -qx "chmod 0666 /run/openthread/openthread-wpan0.sock" "$TMP/form/chmod.log" 2>/dev/null; then
    pass "form: the control socket is opened to gateway-server"
else
    fail "form: control socket left root-only: $(cat "$TMP/form/chmod.log" 2>/dev/null)"
fi

fake_ot "$TMP/tie"
printf '%s\n' -70 > "$TMP/tie/energy.20"
printf '%s\n' -70 > "$TMP/tie/energy.25"
run_entrypoint "$TMP/tie" OT_NETWORK_NAME=n || true
if grep -qx "dataset channel 20" "$TMP/tie/ctl"; then
    pass "a tie goes to the first listed; a channel with no reading is skipped"
else
    fail "tie: $(grep '^dataset channel' "$TMP/tie/ctl")"
fi
if grep -q "$DEFAULT_KEY" "$TMP/form/out"; then fail "form: the key was logged"; else pass "form: the key is not logged"; fi
if grep -q "ip -6 addr replace fdde:ad00:beef:0::1/64 dev wpan0 nodad" "$TMP/form/ip.log"; then
    pass "form: gateway address pinned"
else
    fail "form: ip calls $(cat "$TMP/form/ip.log" 2> /dev/null)"
fi

# The entrypoint stops its own loop before it exits: the loop that re-pins the mesh route
# every 5 s while ot-daemon runs calls ip no more once the entrypoint has returned. With
# `hold`, ip leaves the daemon running, and the test stops it once the loop has started.
fake_ot "$TMP/linger"
touch "$TMP/linger/hold"
( sleep 2; touch "$TMP/linger/stop" ) &
stopper=$!
run_entrypoint "$TMP/linger" OT_NETWORK_NAME=n OT_CHANNELS="11 26" || fail "linger: $(cat "$TMP/linger/out")"
wait "$stopper"
calls="$(wc -l < "$TMP/linger/ip.log")"
sleep 6
if [ "$(wc -l < "$TMP/linger/ip.log")" = "$calls" ]; then
    pass "the route-pinning loop stops with the entrypoint: no ip call after it returns"
else
    fail "linger: ip was called after the entrypoint returned: $(sed -n "$((calls + 1)),\$p" "$TMP/linger/ip.log" | tr '\n' ';')"
fi

# With no reading at all, a random candidate: every one comes up, only those.
seen=""
for _ in $(seq 1 30); do
    fake_ot "$TMP/pick"
    run_entrypoint "$TMP/pick" OT_NETWORK_NAME=n OT_CHANNELS="11 26" || true
    seen="$seen $(sed -n 's/^dataset channel //p' "$TMP/pick/ctl")"
done
if [ "$(tr ' ' '\n' <<< "$seen" | sed '/^$/d' | sort -u | tr '\n' ' ')" = "11 26 " ]; then
    pass "no energy reading: draws from OT_CHANNELS, each one"
else
    fail "OT_CHANNELS 11 26 drew:$seen"
fi

fake_ot "$TMP/fixed"
run_entrypoint "$TMP/fixed" OT_NETWORK_NAME=n OT_CHANNEL=12 OT_NETWORK_KEY=ffeeddccbbaa99887766554433221100 || true
if grep -q "^scan energy" "$TMP/fixed/ctl"; then
    fail "OT_CHANNEL set, but scanned anyway"
elif grep -qx "dataset channel 12" "$TMP/fixed/ctl" && grep -qx "dataset networkkey ffeeddccbbaa99887766554433221100" "$TMP/fixed/ctl"; then
    pass "OT_CHANNEL and OT_NETWORK_KEY override the defaults"
else
    fail "overrides: $(tr '\n' ';' < "$TMP/fixed/ctl")"
fi

fake_ot "$TMP/restore"
printf '%s\n' "$STORED" > "$TMP/restore/stored"
if run_entrypoint "$TMP/restore" OT_NETWORK_NAME=Lab-Net-1; then pass "restore: exit 0"; else fail "restore: $(cat "$TMP/restore/out")"; fi
if grep -q "^dataset init\|networkkey\|^dataset channel\|^scan" "$TMP/restore/ctl"; then
    fail "restore: re-formed: $(tr '\n' ';' < "$TMP/restore/ctl")"
elif grep -qx "thread start" "$TMP/restore/ctl"; then
    pass "restore: starts the stored network, forms nothing"
else
    fail "restore: no thread start"
fi

fake_ot "$TMP/renamed"
printf '%s\n' "$STORED" > "$TMP/renamed/stored"
if run_entrypoint "$TMP/renamed" OT_NETWORK_NAME=Lab-Net-2; then
    fail "a stored network under another name was started"
else
    if grep -qx "thread start" "$TMP/renamed/ctl"; then fail "renamed: thread started"; else pass "renamed: refused, thread not started"; fi
    if grep -q "stored network is 'Lab-Net-1', not OT_NETWORK_NAME 'Lab-Net-2'" "$TMP/renamed/out"; then
        pass "renamed: says which names differ"
    else
        fail "renamed output: $(cat "$TMP/renamed/out")"
    fi
fi

fake_ot "$TMP/long"
if run_entrypoint "$TMP/long" OT_NETWORK_NAME=seventeen-bytes-x; then
    fail "a 17-byte name was accepted"
elif [ -e "$TMP/long/daemon" ]; then
    fail "long name: the daemon was started first"
else
    pass "17-byte name refused before the daemon starts"
fi

# --- the radio file: the radio's protocol and the network's settings ---
fake_ot "$TMP/radio-off"
radio_file "$TMP/radio-off" PROTOCOL=wisun
run_entrypoint "$TMP/radio-off" RADIO=2p4ghz & pid=$!
sleep 1
kill -TERM "$pid" 2> /dev/null || true
wait "$pid" 2> /dev/null || true
if [ -e "$TMP/radio-off/daemon" ]; then
    fail "radio on wisun: ot-daemon started"
elif grep -q "radio 2p4ghz runs 'wisun', not thread; idle" "$TMP/radio-off/out"; then
    pass "radio on another protocol: idles, no daemon, says why"
else
    fail "radio on wisun: $(cat "$TMP/radio-off/out")"
fi

fake_ot "$TMP/radio-none"
mkdir -p "$TMP/radio-none/radio"
run_entrypoint "$TMP/radio-none" RADIO=2p4ghz & pid=$!
sleep 1
kill -TERM "$pid" 2> /dev/null || true
wait "$pid" 2> /dev/null || true
if [ ! -e "$TMP/radio-none/daemon" ] && grep -q "runs 'off'" "$TMP/radio-none/out"; then
    pass "no radio file: off"
else
    fail "no radio file: $(cat "$TMP/radio-none/out")"
fi

# The name is a command substitution in single quotes on purpose: it must
# reach ot-ctl as text, never run.
fake_ot "$TMP/radio-on"
# shellcheck disable=SC2016
radio_file "$TMP/radio-on" '# written by gateway-server' PROTOCOL=thread NETWORK_NAME='Net $(x)' \
    CHANNEL=11 NETWORK_KEY=ffeeddccbbaa99887766554433221100 'not a setting'
if run_entrypoint "$TMP/radio-on" RADIO=2p4ghz OT_NETWORK_NAME=ignored; then pass "radio file: exit 0"; else fail "radio file: $(cat "$TMP/radio-on/out")"; fi
# shellcheck disable=SC2016
if grep -qx 'dataset networkname Net $(x)' "$TMP/radio-on/ctl" && grep -qx "dataset channel 11" "$TMP/radio-on/ctl" \
    && grep -qx "dataset networkkey ffeeddccbbaa99887766554433221100" "$TMP/radio-on/ctl"; then
    pass "radio file: its name (taken literally), channel and key form the network"
else
    fail "radio file: $(tr '\n' ';' < "$TMP/radio-on/ctl")"
fi
# shellcheck disable=SC2016
if [ "$(cat "$TMP/radio-on/storage/network-name")" = 'Net $(x)' ]; then pass "radio file: storage stamped with the name"; else fail "no name stamp"; fi
if grep -q "ignoring malformed line" "$TMP/radio-on/out"; then pass "radio file: a malformed line is named and skipped"; else fail "malformed line not reported"; fi

# formed_stamp <name> <key> [<panid> [<extpanid>]]: the stamp the entrypoint
# leaves on storage it formed with these.
formed_stamp() {
    local d
    d="$(printf '%s\n' "$1" "$2" "${3:-}" "${4:-}" | sha256sum)"
    printf '%s\n' "${d%% *}"
}
# stored_network <dir> <radio-file line>...: a radio file, and storage holding
# Lab-Net-1 as the entrypoint formed it with the default key and random PAN IDs.
stored_network() {
    local dir="$1"
    shift
    fake_ot "$dir"
    radio_file "$dir" "$@"
    printf '%s\n' "$STORED" > "$dir/stored"
    printf 'Lab-Net-1\n' > "$dir/storage/network-name"
    formed_stamp Lab-Net-1 "$DEFAULT_KEY" > "$dir/storage/network-formed"
    printf 'settings\n' > "$dir/storage/0_abc.data"
    # The fake daemon's dataset is a file beside the storage; clearing the
    # storage is what a real daemon would see as no network, so drop it with
    # the storage. (-i with an attached suffix is the spelling GNU and BSD sed
    # both take.)
    # A network the fake forms afresh is stored as 0_new.data.
    sed -i.orig "s|if \[ -f \"$dir/stored\" \]|if ls \"$dir/storage\"/0_*.data > /dev/null 2>\&1 \&\& [ -f \"$dir/stored\" ]|" "$dir/ot-ctl"
    rm "$dir/ot-ctl.orig"
}

stored_network "$TMP/radio-rename" PROTOCOL=thread NETWORK_NAME=Lab-Net-2
if run_entrypoint "$TMP/radio-rename" RADIO=2p4ghz; then pass "rename: exit 0"; else fail "rename: $(cat "$TMP/radio-rename/out")"; fi
if [ -e "$TMP/radio-rename/storage/0_abc.data" ]; then fail "rename: storage kept"; else pass "rename: the old network's storage cleared"; fi
if grep -qx "dataset networkname Lab-Net-2" "$TMP/radio-rename/ctl"; then pass "rename: the new name is formed"; else fail "rename: $(tr '\n' ';' < "$TMP/radio-rename/ctl")"; fi
if [ "$(cat "$TMP/radio-rename/storage/network-name")" = Lab-Net-2 ] \
    && [ "$(cat "$TMP/radio-rename/storage/network-formed")" = "$(formed_stamp Lab-Net-2 "$DEFAULT_KEY")" ]; then
    pass "rename: stamps moved"
else
    fail "rename: stamps"
fi

stored_network "$TMP/radio-rekey" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 NETWORK_KEY=ffeeddccbbaa99887766554433221100
run_entrypoint "$TMP/radio-rekey" RADIO=2p4ghz || true
if [ -e "$TMP/radio-rekey/storage/0_abc.data" ]; then fail "new key: storage kept"; else pass "new key: the old network's storage cleared"; fi
if grep -q "has a new key or PAN ID" "$TMP/radio-rekey/out" && ! grep -q ffeeddcc "$TMP/radio-rekey/out"; then
    pass "new key: says so, without the key"
else
    fail "new key output: $(cat "$TMP/radio-rekey/out")"
fi

stored_network "$TMP/radio-repan" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 PANID=0x1234
run_entrypoint "$TMP/radio-repan" RADIO=2p4ghz || true
if grep -qx "dataset panid 0x1234" "$TMP/radio-repan/ctl"; then pass "new PAN ID: formed anew with it"; else fail "new PAN ID: $(tr '\n' ';' < "$TMP/radio-repan/ctl")"; fi

stored_network "$TMP/radio-same" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 TX_POWER=10 CHANNELS="11 12"
run_entrypoint "$TMP/radio-same" RADIO=2p4ghz || true
if [ -e "$TMP/radio-same/storage/0_abc.data" ] && ! grep -q "dataset init new" "$TMP/radio-same/ctl" \
    && grep -qx "txpower 10" "$TMP/radio-same/ctl"; then
    pass "TX power or candidate channels: the stored network is kept"
else
    fail "unchanged identity: $(tr '\n' ';' < "$TMP/radio-same/ctl")"
fi

# --- the antenna: set in diagnostics mode at every start, before ifconfig up ---
# antenna_seq <dir>: the diag commands and the interface's, in the order sent.
antenna_seq() { grep -E '^(diag |ifconfig up)' "$1/ctl" | tr '\n' ';'; }

if [ "$(antenna_seq "$TMP/form")" = "diag start;diag antenna internal;diag stop;ifconfig up;" ]; then
    pass "antenna: none named is the on-board one, set before the interface comes up"
else
    fail "antenna default: $(antenna_seq "$TMP/form")"
fi

stored_network "$TMP/ant-ext" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 ANTENNA=external
run_entrypoint "$TMP/ant-ext" RADIO=2p4ghz || true
if [ "$(antenna_seq "$TMP/ant-ext")" = "diag start;diag antenna external;diag stop;ifconfig up;" ] \
    && grep -q "antenna: external" "$TMP/ant-ext/out" && [ -e "$TMP/ant-ext/storage/0_abc.data" ]; then
    pass "antenna: the radio file's external, and the stored network kept"
else
    fail "antenna external: $(antenna_seq "$TMP/ant-ext") / $(cat "$TMP/ant-ext/out")"
fi

stored_network "$TMP/ant-bad" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 ANTENNA=both
run_entrypoint "$TMP/ant-bad" RADIO=2p4ghz || true
if grep -qx "diag antenna internal" "$TMP/ant-bad/ctl" && grep -q "ANTENNA 'both' is neither" "$TMP/ant-bad/out"; then
    pass "antenna: an unknown value is named and the on-board one used"
else
    fail "antenna unknown: $(tr '\n' ';' < "$TMP/ant-bad/ctl") / $(cat "$TMP/ant-bad/out")"
fi

stored_network "$TMP/ant-old" PROTOCOL=thread NETWORK_NAME=Lab-Net-1 ANTENNA=external
touch "$TMP/ant-old/noantenna"
if run_entrypoint "$TMP/ant-old" RADIO=2p4ghz && grep -qx "thread start" "$TMP/ant-old/ctl" \
    && grep -qx "diag stop" "$TMP/ant-old/ctl" && grep -q "ERROR: antenna external asked for" "$TMP/ant-old/out"; then
    pass "antenna: an RCP without the command, asked for external, says so loudly and Thread still starts"
else
    fail "antenna, old RCP: $(tr '\n' ';' < "$TMP/ant-old/ctl") / $(cat "$TMP/ant-old/out")"
fi

stored_network "$TMP/ant-old-int" PROTOCOL=thread NETWORK_NAME=Lab-Net-1
touch "$TMP/ant-old-int/noantenna"
run_entrypoint "$TMP/ant-old-int" RADIO=2p4ghz || true
if grep -q "it runs the on-board antenna" "$TMP/ant-old-int/out" && ! grep -q ERROR "$TMP/ant-old-int/out"; then
    pass "antenna: an RCP without the command, asked for internal, is no error"
else
    fail "antenna, old RCP, internal: $(cat "$TMP/ant-old-int/out")"
fi

# --- no radio: idle, and the dev key's warning ---
fake_ot "$TMP/nodev"
rm "$TMP/nodev/rcp"
# Run directly, not through run_timeout.sh, so TERM reaches the entrypoint itself, as `docker stop`
# sends it to the container's first process.
env PATH="$TMP/nodev:$PATH" OT_RCP_RESET=0 OT_STORAGE="$TMP/nodev/storage" OT_NETWORK_NAME=n \
    OT_RADIO_URL="spinel+hdlc+uart://$TMP/nodev/rcp?uart-baudrate=460800" \
    bash "$OT_DIR/entrypoint.sh" > "$TMP/nodev/out" 2>&1 & pid=$!
for _ in $(seq 1 50); do grep -q "; idle" "$TMP/nodev/out" 2> /dev/null && break; sleep 0.1; done
kill -TERM "$pid" 2> /dev/null || true
status=0
wait "$pid" 2> /dev/null || status=$?
if [ -e "$TMP/nodev/daemon" ]; then
    fail "no radio device: ot-daemon started"
elif grep -q "no radio device at $TMP/nodev/rcp; idle" "$TMP/nodev/out" && [ "$status" = 0 ]; then
    pass "no radio device: idles, no daemon, says which path, exits 0 on TERM"
else
    fail "no radio device ($status): $(cat "$TMP/nodev/out")"
fi
if grep -q "WARNING: OT_NETWORK_KEY is not set; using the insecure dev default OT_DEV_NETWORK_KEY" "$TMP/nodev/out"; then
    pass "no radio device: the dev key's warning is logged before idling"
else
    fail "no dev key warning: $(cat "$TMP/nodev/out")"
fi
if grep -q "insecure dev default" "$TMP/form/out"; then pass "form: the dev key's warning"; else fail "form: no dev key warning"; fi
if grep -q "insecure dev default" "$TMP/fixed/out"; then fail "OT_NETWORK_KEY set, but warned"; else pass "OT_NETWORK_KEY set: no warning"; fi
if grep -q "^OT_DEV_NETWORK_KEY=$DEFAULT_KEY\$" "$OT_DIR/entrypoint.sh"; then
    pass "OT_DEV_NETWORK_KEY is the key nodes carry"
else
    fail "OT_DEV_NETWORK_KEY is not $DEFAULT_KEY"
fi

echo ""
if [ "$FAILURES" -gt 0 ]; then
    echo "$FAILURES FAILURE(S)"
    exit 1
fi
echo "all openthread script checks passed"
