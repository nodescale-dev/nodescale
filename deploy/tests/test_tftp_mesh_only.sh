#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# TFTP from the mesh only, offline: host/nodescale-tftp-mesh-only, the rule it loads and the marker
# it writes; tftpd/entrypoint.sh, which refuses to start tftpd without that marker; and the
# names that tie them together (the unit's runtime folder, compose.yml's mount and variable).
# nft, in.tftpd and socat are stubs that log their calls. it_tftp_mesh_only.sh runs the same
# script and image on real packets.
#
#     bash deploy/tests/test_tftp_mesh_only.sh
#
# Each check's condition is a string check() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEPLOY="$(dirname "$TESTS")"
SCRIPT="$DEPLOY/host/nodescale-tftp-mesh-only"
ENTRY="$DEPLOY/tftpd/entrypoint.sh"
UNIT="$DEPLOY/host/systemd/nodescale-tftp-mesh-only.service"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }

# Stubs: nft logs its arguments and stdin, and fails when $T/nft-fails exists; in.tftpd and socat
# log their arguments.
mkdir -p "$T/bin"
cat > "$T/bin/nft" << 'EOF'
#!/usr/bin/env bash
echo "nft $*" >> "$STUB/calls"; cat > "$STUB/nft-input"
[ ! -e "$STUB/nft-fails" ]
EOF
cat > "$T/bin/in.tftpd" << 'EOF'
#!/usr/bin/env bash
echo "in.tftpd $*" >> "$STUB/calls"
EOF
cat > "$T/bin/socat" << 'EOF'
#!/usr/bin/env bash
echo "socat $*" >> "$STUB/calls"
EOF
chmod +x "$T/bin/"*

M="$T/run/nodescale-tftp/loaded"
rule() { TFTP_RULE_MARKER="$M" STUB="$T" PATH="$T/bin:$PATH" bash "$SCRIPT" "$@" 2>&1; }
reset() { rm -rf "$T/calls" "$T/nft-input" "$T/nft-fails" "$T/run"; }
allow() { grep -qx "        udp dport 69 iifname != { $1 } drop" <<< "$out"; }

# --- the rule ----------------------------------------------------------------------------------
reset; out="$(rule --print)"; code=$?
check "TFTP from lo, tun0 and wpan0 only" '[ "$code" = 0 ] && allow "\"lo\", \"tun0\", \"wpan0\""'
check "in a table of its own, declared, deleted and declared again: one transaction that replaces it" \
  '[ "$(grep -c "^table inet tftp_mesh_only" <<< "$out")" = 2 ] && [ "$(sed -n 2p <<< "$out")" = "delete table inet tftp_mesh_only" ] &&
   grep -qx "        type filter hook input priority 0; policy accept;" <<< "$out"'
check "--print changes nothing" '[ ! -e "$T/calls" ] && [ ! -e "$M" ]'

# The names are fixed, and the components that make or use each interface agree with the rule.
GW_SRC="$(dirname "$DEPLOY")/gateway/gateway-server/src"
check "Wi-SUN is tun0: wsbrd.conf's tun_device, what wisun-br's entrypoint waits for, gateway-server's name" \
  'grep -Eqx "tun_device *= *tun0" "$DEPLOY/wsbrd/config/wsbrd.conf" && grep -qF "/sys/class/net/tun0" "$DEPLOY/wsbrd/entrypoint.sh" &&
   grep -qx "WSBRD_INTERFACE = \"tun0\"" "$GW_SRC/mesh/border_router/wsbrd.py"'
check "Thread is wpan0: openthread's OT_INTERFACE default, unset by compose, gateway-server's name and socket" \
  'grep -qx "OT_INTERFACE=\"\${OT_INTERFACE:-wpan0}\"" "$DEPLOY/openthread/entrypoint.sh" &&
   ! grep -q "OT_INTERFACE" "$DEPLOY/openthread/compose.thread.yml" &&
   grep -qx "DEFAULT_INTERFACE = \"wpan0\"" "$GW_SRC/mesh/border_router/openthread.py" &&
   grep -qF "OPENTHREAD_CTL_SOCKET: str = \"/run/openthread/openthread-wpan0.sock\"" "$GW_SRC/infrastructure/config/settings.py"'

reset; out="$(rule)"; code=$?
check "a load: nft reads the ruleset --print prints, exit 0" \
  '[ "$code" = 0 ] && [ "$(cat "$T/calls")" = "nft -f -" ] && [ "$(cat "$T/nft-input")" = "$(rule --print)" ]'
check "and the marker holds that ruleset, written after nft" '[ "$(cat "$M")" = "$(rule --print)" ]'

touch "$T/nft-fails"; out="$(rule)"; code=$?
check "nft fails: exit 1, saying TFTP stays closed, and the last load's marker removed" \
  '[ "$code" = 1 ] && grep -qF "TFTP stays closed" <<< "$out" && [ ! -e "$M" ]'
out="$(rule --bogus)"; code=$?
check "an unknown argument: usage, exit 2" '[ "$code" = 2 ] && grep -qF "usage:" <<< "$out"'

# --- tftpd refuses to start without the marker -------------------------------------------------
tftpd() { STUB="$T" TFTPD_SYSLOG="$T/log.sock" PATH="$T/bin:$PATH" "$@" sh "$ENTRY" 2>&1; }
reset; out="$(tftpd env TFTP_RULE_MARKER="$M")"; code=$?
check "TFTP_RULE_MARKER set, its file missing: tftpd refuses, exit 1, and says which unit to look at" \
  '[ "$code" = 1 ] && grep -qF "refusing to start" <<< "$out" && grep -qF "nodescale-tftp-mesh-only" <<< "$out" &&
   ! grep -q "^in.tftpd" "$T/calls" 2> /dev/null'
reset; rule > /dev/null; out="$(tftpd env TFTP_RULE_MARKER="$M")"; code=$?
check "with the marker: in.tftpd serves /srv/tftp, read-only, as tftp, in the foreground" \
  '[ "$code" = 0 ] && grep -qx "in.tftpd --foreground --verbose --retransmit 5000000 --user tftp --secure /srv/tftp" "$T/calls"'
reset; out="$(tftpd env -u TFTP_RULE_MARKER)"; code=$?
check "TFTP_RULE_MARKER unset (a compose file from before the rule): tftpd starts as it did" \
  '[ "$code" = 0 ] && grep -q "^in.tftpd " "$T/calls"'

# --- the names that tie them together ----------------------------------------------------------
svc="$(awk '/^  tftpd-hpa:/ { on = 1; next } on && /^  [a-z]/ { exit } on' "$DEPLOY/compose.yml")"
check "compose.yml's tftpd-hpa names the marker the script writes, in the folder it mounts read-only" \
  'grep -qx "      - TFTP_RULE_MARKER=/run/nodescale-tftp/loaded" <<< "$svc" &&
   grep -qx "      - /run/nodescale-tftp:/run/nodescale-tftp:ro" <<< "$svc" &&
   grep -qF "TFTP_RULE_MARKER:-/run/nodescale-tftp/loaded}" "$SCRIPT"'
check "the folder is the unit's runtime folder, kept until the next boot; the unit removes the marker when it stops or fails" \
  'grep -qx "RuntimeDirectory=nodescale-tftp" "$UNIT" && grep -qx "RuntimeDirectoryPreserve=yes" "$UNIT" &&
   grep -qx "ExecStopPost=/bin/rm -f /run/nodescale-tftp/loaded" "$UNIT"'
# The healthcheck's command, run as Docker runs it (sh -c), with the port check left out.
health="$(sed -n "s/^  CMD grep -q .:0045 . \/proc\/net\/udp6 && //p" "$DEPLOY/tftpd/Dockerfile")"
check "tftpd-hpa turns unhealthy once the marker goes, and ignores it when TFTP_RULE_MARKER is unset" \
  '[ -n "$health" ] && mkdir -p "$(dirname "$M")" && : > "$M" && TFTP_RULE_MARKER="$M" sh -c "$health" && rm -f "$M" &&
   ! TFTP_RULE_MARKER="$M" sh -c "$health" && env -u TFTP_RULE_MARKER sh -c "$health"'
check "the tftpd-hpa image runs entrypoint.sh, the one file its build context lets in" \
  'grep -qx "COPY --chmod=755 deploy/tftpd/entrypoint.sh /usr/local/bin/tftpd-entrypoint" "$DEPLOY/tftpd/Dockerfile" &&
   grep -qx "ENTRYPOINT \[\"/usr/local/bin/tftpd-entrypoint\"\]" "$DEPLOY/tftpd/Dockerfile" &&
   grep -qx "!deploy/tftpd/entrypoint.sh" "$DEPLOY/tftpd/Dockerfile.dockerignore"'

[ "$fails" = 0 ] || { echo "test_tftp_mesh_only: $fails failed"; exit 1; }
echo "test_tftp_mesh_only: 0 failed"
