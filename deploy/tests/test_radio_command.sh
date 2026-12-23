#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# `nodescale-gateway radio` against a stand-in docker and nodescale-radio: it names the running
# services that hold the radio's UART in radio-stopped, stops them, runs the tool under its
# supervisor, then one restore step (nodescale-radio restore, the services started again,
# radio-stopped removed), however the tool ended: a failure, Ctrl-C, a hangup. A KILL leaves
# radio-stopped, and the next radio command restores first.
#
#     bash deploy/tests/test_radio_command.sh
# Each check's condition is a string expect() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
DEPLOY="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CMD="$DEPLOY/host/nodescale-gateway"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fails=0
ok() { echo "  ok: $*"; }
bad() { echo "FAIL: $*"; fails=$((fails + 1)); }
expect() { if eval "$2"; then ok "$1"; else bad "$1"; sed 's/^/      | /' "$TMP/log" "$TMP/err" 2> /dev/null; fi; }

G="$TMP/gw"
mkdir -p "$G" "$TMP/bin"
touch "$G/.env"
cat > "$TMP/bin/docker" <<'STUB'
#!/usr/bin/env bash
# docker compose --ansi never --project-directory D <verb> ..., or docker inspect -f F <id>
if [ "$1" = inspect ]; then
    [ ! -e "$RADIO_TEST/inspectfail" ] || { echo "No such container: $4" >&2; exit 1; }
    [ -e "$RADIO_TEST/nomount-$4" ] && echo /config || echo /run/nodescale-radio-busy
    exit 0
fi
shift 5
case "$1" in
    ps) [ ! -e "$RADIO_TEST/composefail" ] || { echo "compose: failed" >&2; exit 1; }
        if [ "$2" = -a ]; then [ -z "${4:-}" ] || echo "c-$4"; exit 0; fi
        ls "$NODESCALE_DIR/radio-busy" 2> /dev/null | tr '\n' ' ' > "$RADIO_TEST/busy-at-ps"; cat "$RADIO_TEST/running" ;;
    *) echo "docker $*" >> "$RADIO_TEST/log"
       [ "$*" != "stop openthread" ] || [ ! -e "$RADIO_TEST/slow" ] || sleep 1 ;;
esac
STUB
# The tool: logs its command; with $RADIO_TEST/hold, waits (up to 5 s) for a TERM, which it
# handles as nodescale-radio does. Python, as the real one is: a bash script cannot handle a
# signal ignored when it started.
cat > "$TMP/bin/nodescale-radio" <<'STUB'
#!/usr/bin/env python3
import os, signal, sys, time
t = os.environ["RADIO_TEST"]
def log(line):
    with open(f"{t}/log", "a") as f:
        f.write(line + "\n")
log("radio " + " ".join(sys.argv[1:]))
def term(*_):
    log("radio got TERM")
    sys.exit(1)
signal.signal(signal.SIGTERM, term)
if sys.argv[1] == "restore" and os.path.exists(f"{t}/slowrestore"):
    open(f"{t}/started", "w").close()
    time.sleep(1)
    log("radio restore done")
if sys.argv[1] != "restore" and os.path.exists(f"{t}/hold"):
    open(f"{t}/started", "w").close()
    for _ in range(50):
        time.sleep(0.1)
if sys.argv[1] == "restore":
    sys.exit(1 if os.path.exists(f"{t}/restorefail") else 0)
sys.exit(int(open(f"{t}/rc").read()))
STUB
# The command only looks for these: the tool above stands in for what drives them.
printf '#!/bin/sh\n' | tee "$TMP/bin/gpioset" > "$TMP/bin/gpioget"
chmod +x "$TMP/bin/docker" "$TMP/bin/nodescale-radio" "$TMP/bin/gpioset" "$TMP/bin/gpioget"
export RADIO_TEST="$TMP" NODESCALE_DIR="$G" NODESCALE_RADIO="$TMP/bin/nodescale-radio"
PATH="$TMP/bin:$PATH"
unset NODESCALE_RADIO_GPIOSET NODESCALE_RADIO_GPIOGET

setup() { # setup <running services, one per line> <tool rc>
    printf '%s\n' "$1" > "$TMP/running"; echo "$2" > "$TMP/rc"
    : > "$TMP/log"; rm -f "$TMP/hold" "$TMP/started" "$TMP/slow" "$TMP/slowrestore" "$TMP/restorefail"
}
run() { # run <running services> <tool rc> <args...>
    setup "$1" "$2"; shift 2
    "$CMD" radio "$@" 2> "$TMP/err"; RC=$?
    LOG="$(cat "$TMP/log")"
}
# Starts the command in the background, as its own job (job control on: else it starts with
# SIGINT ignored), once the tool has started. PID is the command's.
start_held() {
    touch "$TMP/hold"
    set -m
    "$CMD" radio "$@" 2> "$TMP/err" &
    PID=$!
    set +m
    for _ in $(seq 50); do [ -e "$TMP/started" ] && break; sleep 0.1; done
}
settled() { for _ in $(seq 100); do [ -e "$G/radio-stopped" ] || return 0; sleep 0.1; done; return 1; }

run $'wisun-br\nopenthread\ncaddy' 0 flash subghz /x.gbl
expect "subghz: wisun-br stopped, the tool, the restore, wisun-br started again" \
    '[ $RC = 0 ] && [ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio restore subghz\ndocker start wisun-br'"'"' ] && [ ! -e "$G/radio-stopped" ]'

run $'openthread\nzigbee2mqtt' 1 probe 2p4ghz
expect "2p4ghz: openthread and zigbee2mqtt, restored after a failure too" \
    '[ $RC = 1 ] && [ "$LOG" = $'"'"'docker stop openthread\ndocker stop zigbee2mqtt\nradio probe 2p4ghz\nradio restore 2p4ghz\ndocker start openthread\ndocker start zigbee2mqtt'"'"' ]'

run $'openthread\nwisun-br' 0 convert --relay r.gbl
expect "convert stops every radio service that runs, and only those" \
    '[ $RC = 0 ] && [ "$LOG" = $'"'"'docker stop wisun-br\ndocker stop openthread\nradio convert --relay r.gbl\nradio restore both\ndocker start wisun-br\ndocker start openthread'"'"' ]'

setup 'wisun-br' 0
start_held flash subghz /x.gbl
kill -INT "$PID"; wait "$PID"; RC=$?; settled
LOG="$(cat "$TMP/log")"
expect "Ctrl-C: the tool gets a TERM, then the restore runs" \
    '[ $RC != 0 ] && [ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio got TERM\nradio restore subghz\ndocker start wisun-br'"'"' ]'

setup 'wisun-br' 1
touch "$TMP/slowrestore"
set -m
"$CMD" radio flash subghz /x.gbl 2> "$TMP/err" &
PID=$!
set +m
for _ in $(seq 50); do [ -e "$TMP/started" ] && break; sleep 0.1; done
kill -INT "$PID"; sleep 0.1; kill -INT "$PID"; wait "$PID"; settled
LOG="$(cat "$TMP/log")"
expect "Ctrl-C during the restore: nothing signals it, and it finishes" \
    '[ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio restore subghz\nradio restore done\ndocker start wisun-br'"'"' ]'

setup $'wisun-br\nopenthread' 0
run $'wisun-br\nopenthread' 0 flash subghz /x.gbl
expect "subghz leaves the 2.4 GHz radio and its service alone" \
    '[[ "$LOG" != *2p4ghz* && "$LOG" != *both* && "$LOG" != *openthread* ]]'

expect "_supervise is refused when not run by the command" \
    '"$CMD" radio _supervise flash subghz /x.gbl 2> /dev/null; [ $? = 2 ]'

setup 'wisun-br' 0
start_held flash subghz /x.gbl
kill -HUP "$PID"; wait "$PID"; settled
LOG="$(cat "$TMP/log")"
expect "a hangup ends only the wait: the tool finishes, then the restore runs" \
    '[ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio restore subghz\ndocker start wisun-br'"'"' ]'

setup 'wisun-br' 0
start_held flash subghz /x.gbl
kill -KILL -- "-$(ps -o pid= --ppid "$PID" | tr -d ' ')"   # the supervisor's session, the tool with it
wait "$PID"
expect "a KILL leaves radio-stopped behind" '[ -e "$G/radio-stopped" ]'
run 'caddy' 0 probe subghz
expect "and the next radio command restores first" \
    '[ $RC = 0 ] && [ "$LOG" = $'"'"'radio restore subghz\ndocker start wisun-br\nradio probe subghz\nradio restore subghz'"'"' ] && [ ! -e "$G/radio-stopped" ]'

setup $'wisun-br\nopenthread' 0
touch "$TMP/slow"
set -m
"$CMD" radio convert --relay r.gbl 2> /dev/null &
PID=$!
set +m
sleep 0.4; kill -INT "$PID"; wait "$PID"; RC=$?
LOG="$(cat "$TMP/log")"
expect "Ctrl-C while stopping: no tool, the restore, both started again" \
    '[ $RC != 0 ] && [ "$LOG" = $'"'"'docker stop wisun-br\ndocker stop openthread\nradio restore both\ndocker start wisun-br\ndocker start openthread'"'"' ]'

setup 'wisun-br' 0
{ "$CMD" radio flash subghz /x.gbl 2>&1 > /dev/null; echo $? > "$TMP/piperc"; } | true
LOG="$(cat "$TMP/log")"
expect "a closed stderr pipe: the restore still runs" \
    '[ "$(cat "$TMP/piperc")" = 0 ] && [ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio restore subghz\ndocker start wisun-br'"'"' ]'

setup 'wisun-br' 0
start_held flash subghz /x.gbl
"$CMD" radio probe subghz 2> "$TMP/err2"; RC2=$?
kill -INT "$PID"; wait "$PID"; settled
expect "one radio command at a time" '[ $RC2 = 1 ] && grep -q "another radio command is running" "$TMP/err2"'

run '' 0 restore
expect "restore with nothing to restore does nothing" '[ $RC = 0 ] && [ -z "$LOG" ] && grep -q "nothing to restore" "$TMP/err"'
run '' 0 flash
expect "a missing radio is usage, and nothing is stopped" '[ $RC = 2 ] && [ -z "$LOG" ]'
run '' 0 flash lora /x.gbl
expect "an unknown radio is usage" '[ $RC = 2 ] && [ -z "$LOG" ]'

setup 'wisun-br' 0
touch "$TMP/restorefail"
"$CMD" radio flash subghz /x.gbl 2> "$TMP/err"; RC=$?
LOG="$(cat "$TMP/log")"
expect "a failed restore keeps that radio's services stopped, and radio-stopped" \
    '[ $RC = 1 ] && [ "$LOG" = $'"'"'docker stop wisun-br\nradio flash subghz /x.gbl\nradio restore subghz'"'"' ] && [ -e "$G/radio-stopped" ]'
run '' 0 restore
expect "and the next restore resets it with them still stopped, then starts them" \
    '[ $RC = 0 ] && [ "$LOG" = $'"'"'radio restore subghz\ndocker start wisun-br'"'"' ] && [ ! -e "$G/radio-stopped" ]'

sleep 30 &
STALE=$!
echo "$STALE" > "$G/radio.pid"
run '' 0 restore
expect "a radio.pid left by a killed supervisor is cleared before anything can signal it" \
    '[ ! -e "$G/radio.pid" ] && kill -0 "$STALE"'
kill "$STALE"

run 'wisun-br' 0 convert --relay r.gbl
expect "the busy files are there before the services are listed, and gone after the restore" \
    '[ "$(cat "$TMP/busy-at-ps")" = "2p4ghz subghz " ] && [ -z "$(ls "$G/radio-busy")" ]'

setup 'wisun-br' 0
touch "$TMP/restorefail"
"$CMD" radio flash subghz /x.gbl 2> /dev/null
expect "a failed restore keeps its radio's busy file" '[ -e "$G/radio-busy/subghz" ]'
run '' 0 restore
expect "and the next restore removes it" '[ ! -e "$G/radio-busy/subghz" ]'

mkdir -p "$G/radio-busy"; touch "$G/radio-busy/2p4ghz"
run '' 0 restore
expect "a busy file with no radio-stopped is cleared under the lock" '[ ! -e "$G/radio-busy/2p4ghz" ]'

touch "$TMP/nomount-c-zigbee2mqtt"
run $'openthread\nzigbee2mqtt' 0 flash 2p4ghz /x.gbl
expect "a radio service container without radio-busy/ is refused, saying how to recreate it" \
    '[ $RC = 1 ] && [ -z "$LOG" ] && grep -q "zigbee2mqtt container predates" "$TMP/err" && grep -q "up -d --force-recreate zigbee2mqtt" "$TMP/err" && [ ! -e "$G/radio-stopped" ] && [ -z "$(ls "$G/radio-busy")" ]'
run 'wisun-br' 0 probe subghz
expect "and a radio whose services all have it is not" '[ $RC = 0 ]'
rm -f "$TMP/nomount-c-zigbee2mqtt"

touch "$TMP/composefail"
run 'wisun-br' 0 flash subghz /x.gbl
expect "a compose that cannot list the containers is refused, not taken for none" \
    '[ $RC = 1 ] && [ -z "$LOG" ] && grep -q "could not list" "$TMP/err" && [ ! -e "$G/radio-stopped" ] && [ -z "$(ls "$G/radio-busy")" ]'
rm -f "$TMP/composefail"

touch "$TMP/inspectfail"
run 'wisun-br' 0 flash subghz /x.gbl
expect "a container that cannot be read is refused, and said so" \
    '[ $RC = 1 ] && [ -z "$LOG" ] && grep -q "could not read the wisun-br container" "$TMP/err"'
rm -f "$TMP/inspectfail"

# A PATH with everything this host has but gpioset and gpioget, which it may have.
mkdir "$TMP/nogpio"
ln -sf /usr/bin/* /bin/* "$TMP/nogpio/" 2> /dev/null
# The stand-in docker, never the host's; and what a host may keep elsewhere.
ln -sf "$TMP/bin/docker" "$(command -v flock)" "$(command -v setsid)" "$(command -v python3)" "$(command -v bash)" "$TMP/nogpio/"
rm -f "$TMP/nogpio/gpioset" "$TMP/nogpio/gpioget"
expect "the PATH without them still has the stand-in docker" '[ "$(readlink "$TMP/nogpio/docker")" = "$TMP/bin/docker" ]'
SAVED_PATH="$PATH"
for missing in "gpioset gpioget" gpioset gpioget; do
    PATH="$TMP/nogpio"
    for c in gpioset gpioget; do [[ " $missing " == *" $c "* ]] || ln -sf "$TMP/bin/$c" "$TMP/nogpio/$c"; done
    run $'wisun-br\nopenthread' 0 flash subghz /x.gbl
    expect "no $missing: refused with the install line, nothing stopped or flashed" \
        '[ $RC = 1 ] && [ -z "$LOG" ] && grep -q "not found: $missing\..*sudo apt install gpiod" "$TMP/err" && [ ! -e "$G/radio-stopped" ] && [ -z "$(ls "$G/radio-busy")" ]'
    rm -f "$TMP/nogpio/gpioset" "$TMP/nogpio/gpioget"
done
run '' 0 restore
expect "and a restore with nothing to restore needs neither" '[ $RC = 0 ] && grep -q "nothing to restore" "$TMP/err"'
printf 'radio subghz\nservice wisun-br\n' > "$G/radio-stopped"
run '' 0 restore
expect "a restore that is needed is refused the same way, and kept for later" \
    '[ $RC = 1 ] && [ -z "$LOG" ] && grep -q "sudo apt install gpiod" "$TMP/err" && grep -q "stays stopped until you then run" "$TMP/err" && [ -e "$G/radio-stopped" ]'
PATH="$SAVED_PATH"
run '' 0 restore
expect "and runs once they are installed" \
    '[ $RC = 0 ] && [ "$LOG" = $'"'"'radio restore subghz\ndocker start wisun-br'"'"' ] && [ ! -e "$G/radio-stopped" ]'

if [ "$fails" = 0 ]; then echo "test_radio_command: all passed"; else echo "test_radio_command: $fails failed"; exit 1; fi
