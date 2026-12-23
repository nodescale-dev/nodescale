#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# install.sh against stub commands, on a fake host under a temporary folder (NODESCALE_TEST_ROOT).
#
#     bash deploy/tests/test_install.sh
#
# The commands it would run (apt-get, dpkg, docker, systemctl, udevadm, curl, gpg, ip, nft) are the stubs
# in tests/install-stubs/, which log each call; the host's files are written under the folder.
# Covers the supported hosts (read from host/supported-hosts.txt), the refusals, each host step
# on a first run, the apt keys' pinned fingerprints, the gateway's files, command and stack, the
# release keys (the project's trust set by default, an owner key with --release-key, none with
# --unsigned), a bundle's signature, --registry and its signed manifest checked against the same
# keys, a first install refused when the tree holds fewer root keys than its threshold, and a
# second run that changes nothing. The default cases install from a copy of this tree whose keys/
# holds the project's committed public keys plus two root keys made for the run (a default first
# install needs keys/threshold of them); no case needs a private half of a project key. Every
# other key is made for the run in the temporary folder, and the cases about a tree with no
# project key, or with keys made for the run, install from a copy of this tree whose keys/ holds
# those (fixtures/key_statements.sh).
# Each check's condition is a string check() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEPLOY="$(dirname "$TESTS")"
INSTALL="$DEPLOY/install.sh"
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# host <name> <ID> <VERSION_ID> <arch>: a fresh fake host, with systemd running
host() {
  H="$tmp/$1"; rm -rf "$H"; mkdir -p "$H/root/etc" "$H/root/run/systemd/system" "$H/stub"
  printf 'PRETTY_NAME="%s"\nID=%s\nVERSION_ID="%s"\nVERSION_CODENAME=trixie\n' "$1" "$2" "$3" > "$H/root/etc/os-release"
  echo "$4" > "$H/stub/arch"
  : > "$H/stub/calls.log"
  # The images build-images.sh makes on the host itself, which a run with no --bundle and no
  # --registry starts.
  printf 'localhost/gateway-server:latest sha256:1111\nlocalhost/caddy:latest sha256:2222\n' > "$H/stub/images.tsv"
  # The keys Docker's and log2ram's apt repositories are signed with, as their URLs serve them.
  printf '%s\n' "$DOCKER_APT_URL $DOCKER_FPR" "$AZLUX_APT_URL $AZLUX_FPR" > "$H/stub/keys.tsv"
}
DOCKER_APT_URL=https://download.docker.com/linux/debian/gpg DOCKER_FPR=9DC858229FC7DD38854AE2D88D81803C0EBFCD88
AZLUX_APT_URL=https://azlux.fr/repo.gpg AZLUX_FPR=98B824A5FA7D3A10FDB225B7CA548A0A0312D8E6
# run [args...]: install.sh on the current fake host; sets out and code
run() {
  out="$(NODESCALE_TEST_ROOT="$H/root" STUB_DIR="$H/stub" INSTALL_POLL_S=0 PATH="$TESTS/install-stubs:$PATH" bash "$INSTALL" "$@" 2>&1)"
  code=$?
}
changed_nothing() { # only the dpkg architecture query ran, and the root holds only the fixture
  [ "$(grep -cv '^dpkg --print-architecture' "$H/stub/calls.log")" = 0 ] &&
    [ "$(cd "$H/root" && find . -type f | sort | tr '\n' ' ')" = "./etc/os-release " ]
}

# The real tree's keys/ holds the project's committed keys. A case about a tree with no project
# release key runs from a copy of this tree (without its tests) whose keys/ holds only root keys
# made for the run (E); the project-key cases run from copies whose keys/ holds keys made for the
# run.
# shellcheck source-path=SCRIPTDIR source=fixtures/key_statements.sh
. "$TESTS/fixtures/key_statements.sh"
ks_init "$tmp/pkeys"
# tree <dir> [ks_tree's arguments]: the copy, its keys/ laid out by ks_tree (threshold 2).
tree() {
  local dir="$1"
  shift
  rm -rf "$dir"; mkdir -p "$dir"
  tar -C "$DEPLOY" --exclude=./tests -cf - . | tar -C "$dir" -xf -
  rm -rf "$dir/keys"; ks_tree "$dir/keys" 2 "$@"
}
prun() { # prun <tree> [args...]: install.sh from that tree
  local t="$1"
  shift
  out="$(NODESCALE_TEST_ROOT="$H/root" STUB_DIR="$H/stub" INSTALL_POLL_S=0 PATH="$TESTS/install-stubs:$PATH" bash "$t/install.sh" "$@" 2>&1)"
  code=$?
}
E="$tmp/etree"; tree "$E" --root r1 r2 r3
# T: this tree, its keys/ as committed, with root keys made for the run added (rt1 rt2, as many
# as keys/threshold asks); run installs from it.
T="$tmp/ttree"; rm -rf "$T"; mkdir -p "$T"
tar -C "$DEPLOY" --exclude=./tests -cf - . | tar -C "$T" -xf -
ks_key rt1 rt2 && cp "$tmp/pkeys/rt1.pub.pem" "$tmp/pkeys/rt2.pub.pem" "$T/keys/root/"
INSTALL="$T/install.sh"
# The project release key committed in keys/release/ (SECURITY.md lists its fingerprint).
PROJECT_KEY="$DEPLOY/keys/release/nodescale-release-kms-v2.pub.pem"
PROJECT_FP=9afe9665d5a50aaae73830c2c13d8ee022a33a5dab16dd6018286939a97a1b9d
fp() { openssl pkey -pubin -in "$1" -outform DER 2> /dev/null | openssl dgst -sha256 -r | cut -d' ' -f1; }
printed_fps() { sed -n 's/.*  project release key: \([0-9a-f]\{64\}\)$/\1/p' <<< "$out"; }
# only_tree_keys: every release key in this tree's keys/ is in the gateway's trust set byte for
# byte, and every fingerprint printed is a key of that trust set (a key statement in the tree may
# add one), so no key the tree does not hold or add is trusted.
only_tree_keys() {
  local k f trusted
  for k in "$DEPLOY"/keys/release/*.pub.pem; do cmp -s "$k" "$H/root$G/trust/release/${k##*/}" || return 1; done
  trusted="$(for k in "$H/root$G"/trust/release/*.pub.pem; do fp "$k"; done)"
  [ -n "$(printed_fps)" ] || return 1
  for f in $(printed_fps); do grep -qxF "$f" <<< "$trusted" || return 1; done
}

# ------------------------------------------------------------------ the supported hosts

while read -r id version arch name; do
  host "supported-$id-$version-$arch" "$id" "$version" "$arch"; run
  check "$name: accepted" '[ "$code" = 0 ] && grep -qF "host: $name" <<< "$out"'
done < <(grep -v '^#' "$DEPLOY/host/supported-hosts.txt")

# Raspberry Pi OS Lite (64-bit), trixie, as it ships: its os-release says debian, and its apt
# sources name archive.raspberrypi.com.
host pi-os debian 13 arm64
cat > "$H/root/etc/os-release" << 'OS'
PRETTY_NAME="Debian GNU/Linux 13 (trixie)"
NAME="Debian GNU/Linux"
VERSION_ID="13"
VERSION="13 (trixie)"
VERSION_CODENAME=trixie
DEBIAN_VERSION_FULL=13.1
ID=debian
HOME_URL="https://www.debian.org/"
OS
mkdir -p "$H/root/etc/apt/sources.list.d"
printf 'Types: deb\nURIs: http://archive.raspberrypi.com/debian/\nSuites: trixie\nComponents: main\n' \
  > "$H/root/etc/apt/sources.list.d/raspi.sources"
run
check "Raspberry Pi OS (64-bit), as it ships: accepted" '[ "$code" = 0 ]'

# ------------------------------------------------------------------ refusals

refused() { # refused <label> <ID> <VERSION_ID> <arch>
  triple="$2 $3 $4"
  host "refused-$2-$3-$4" "$2" "$3" "$4"; run
  check "$1: refused before any change" \
    '[ "$code" = 3 ] && grep -qF "this host is $triple" <<< "$out" && changed_nothing'
}
refused "Ubuntu 24.04" ubuntu 24.04 amd64
refused "Debian 12" debian 12 arm64
refused "Debian 13 with a 32-bit userland" debian 13 armhf
refused "Raspberry Pi OS (32-bit)" raspbian 12 armhf
check "a refusal lists the supported hosts" 'grep -qF "debian 13 amd64" <<< "$out"'

host no-systemd debian 13 arm64; rmdir "$H/root/run/systemd/system"; run
check "a host without systemd: refused" '[ "$code" = 3 ] && grep -q "systemd is not running" <<< "$out"'

host no-os-release debian 13 arm64; rm "$H/root/etc/os-release"; run
check "a host with no os-release: refused" '[ "$code" = 3 ] && grep -qF "this host is unknown unknown arm64" <<< "$out"'

if [ "$(id -u)" != 0 ]; then
  out="$(PATH="$TESTS/install-stubs:$PATH" STUB_DIR="$tmp" bash "$INSTALL" 2>&1)"; code=$?
  check "not root: refused" '[ "$code" = 3 ] && grep -q "run it as root" <<< "$out"'
fi

# ------------------------------------------------------------------ the host steps

calls() { grep -c "$1" "$H/stub/calls.log"; }
file_mode() { stat -c '%a' "$1" 2> /dev/null || stat -f '%Lp' "$1"; }
f() { cat "$H/root$1" 2> /dev/null; }
all_installed() { local p; for p in "$@"; do grep -qx "$p" "$H/stub/installed" || return 1; done; }

host steps debian 13 arm64
mkdir -p "$H/root/dev" && : > "$H/root/dev/watchdog"
echo rsyslog > "$H/stub/installed"; mkdir -p "$H/stub/units" "$H/root/var/log"; echo enabled > "$H/stub/units/rsyslog"
echo old > "$H/root/var/log/syslog"; echo old > "$H/root/var/log/syslog.1"; echo old > "$H/root/var/log/auth.log.2.gz"
run
check "a first run: exit 0, with changes" '[ "$code" = 0 ] && grep -q "change(s)" <<< "$out"'
check "the host is upgraded once, on the first run" '[ "$(calls "^apt-get full-upgrade")" = 1 ] && [ -s "$H/root/var/lib/nodescale/host-upgraded" ]'
check "the tools the gateway's commands need are installed" \
  'all_installed ca-certificates curl gnupg jq openssl systemd-timesyncd'
check "Docker Engine and compose from Docker's debian repository, for this codename and architecture" \
  '[ "$(f /etc/apt/sources.list.d/docker.list)" = "deb [arch=arm64 signed-by=/etc/apt/keyrings/docker.gpg] https://download.docker.com/linux/debian trixie stable" ] &&
   all_installed docker-ce docker-ce-cli containerd.io docker-compose-plugin'
check "Docker logs to journald, and is enabled" \
  'grep -q "\"log-driver\": \"journald\"" "$H/root/etc/docker/daemon.json" && [ "$(cat "$H/stub/units/docker")" = enabled ]'
check "log2ram, with the unit that retries it" \
  'grep -qx log2ram "$H/stub/installed" && grep -qx "OnFailure=log2ram-retry.service" "$H/root/etc/systemd/system/log2ram.service.d/override.conf" &&
   grep -qx "DefaultDependencies=no" "$H/root/etc/systemd/system/log2ram-retry.service"'
check "each apt key is trusted with the fingerprint install.sh pins for it" \
  '[ -e "$H/root/etc/apt/keyrings/docker.gpg" ] && grep -qF "docker.gpg (fingerprint $DOCKER_FPR)" <<< "$out" &&
   [ -s "$H/root/usr/share/keyrings/azlux-archive-keyring.gpg" ] && grep -qF "azlux-archive-keyring.gpg (fingerprint $AZLUX_FPR)" <<< "$out"'
check "journald keeps the log in RAM only" 'grep -qx "Storage=volatile" "$H/root/etc/systemd/journald.conf.d/volatile.conf"'
check "rsyslog masked, its old files cleared" \
  '[ "$(cat "$H/stub/units/rsyslog")" = masked ] && [ ! -s "$H/root/var/log/syslog" ] && [ ! -e "$H/root/var/log/syslog.1" ] && [ ! -e "$H/root/var/log/auth.log.2.gz" ]'
check "systemd feeds the hardware watchdog" \
  'grep -qx "RuntimeWatchdogSec=14" "$H/root/etc/systemd/system.conf.d/90-hardware-watchdog.conf" && [ "$(calls "^systemctl daemon-reexec")" = 1 ]'
check "systemd-timesyncd keeps the clock, with the distribution's servers" \
  '[ "$(cat "$H/stub/units/systemd-timesyncd")" = enabled ] && [ ! -e "$H/root/etc/systemd/timesyncd.conf.d/nodescale.conf" ]'
# Example hosted services (test_no_hosted_defaults.sh's examples and common cloud
# container registries), split so this file passes that scan.
hosted="tail""scale|pkg"".dev|g""cloud|gcr\.io|amazonaws|azurecr"
check "no call names a hosted service" '! grep -Eiq "$hosted" "$H/stub/calls.log"'

: > "$H/stub/calls.log"; before="$(cd "$H/root" && find . -type f -exec cksum {} + | sort)"
run
check "a second run: no change" '[ "$code" = 0 ] && grep -q "no change: this host was already set up" <<< "$out"'
check "a second run installs, downloads, writes, restarts and enables nothing" \
  '! grep -Eq "^apt-get|^systemctl (enable|disable|mask|restart|daemon)|^curl -fsSL|^gpg|^docker (load|compose .* pull)" "$H/stub/calls.log" &&
   [ "$(cd "$H/root" && find . -type f -exec cksum {} + | sort)" = "$before" ]'

run --ntp "ntp1.example ntp2.example"
check "--ntp names the time servers" 'grep -qx "NTP=ntp1.example ntp2.example" "$H/root/etc/systemd/timesyncd.conf.d/nodescale.conf"'
run
check "and a run without it puts the distribution's back" '[ ! -e "$H/root/etc/systemd/timesyncd.conf.d/nodescale.conf" ]'

# ------------------------------------------------------------------ the gateway (same host)

host docker-key-swapped debian 13 arm64; echo "$DOCKER_APT_URL 0123456789ABCDEF0123456789ABCDEF01234567" > "$H/stub/keys.tsv"; run
check "Docker's apt key with another fingerprint: exit 1, saying so, and neither the key nor the repository trusted" \
  '[ "$code" = 1 ] && grep -qF "not the one install.sh pins for Docker ($DOCKER_FPR)" <<< "$out" &&
   [ ! -e "$H/root/etc/apt/keyrings/docker.gpg" ] && [ ! -e "$H/root/etc/apt/sources.list.d/docker.list" ]'
host azlux-key-unreadable debian 13 arm64; echo "$DOCKER_APT_URL $DOCKER_FPR" > "$H/stub/keys.tsv"; run
check "log2ram's apt key not one gpg reads: exit 1, and neither the key nor the repository trusted" \
  '[ "$code" = 1 ] && grep -qF "pins for log2ram'"'"'s author ($AZLUX_FPR) but nothing gpg can read" <<< "$out" &&
   [ ! -e "$H/root/usr/share/keyrings/azlux-archive-keyring.gpg" ] && [ ! -e "$H/root/etc/apt/sources.list.d/azlux.list" ]'

host gw debian 13 arm64
echo GW-Lab > "$H/root/etc/hostname"
run
G=/opt/nodescale
check "compose.yml is the repository's, .env starts from .env.example (mode 640)" \
  'cmp -s "$H/root$G/compose.yml" "$DEPLOY/compose.yml" && [ "$(file_mode "$H/root$G/.env")" = 640 ] &&
   [ "$(grep -Ev "^AGENT_HOST_ALLOWED_HOSTS=" "$H/root$G/.env")" = "$(grep -Ev "^AGENT_HOST_ALLOWED_HOSTS=" "$DEPLOY/.env.example")" ]'
check "the agent host's names are this host's name and its .local name, lowercased" \
  'grep -qx "AGENT_HOST_ALLOWED_HOSTS=gw-lab,gw-lab.local" "$H/root$G/.env"'
check "docker-proxy's allow-list beside compose.yml, where compose.yml mounts it (mode 644)" \
  'cmp -s "$H/root$G/proxy/haproxy.cfg" "$DEPLOY/proxy/haproxy.cfg" && [ "$(file_mode "$H/root$G/proxy/haproxy.cfg")" = 644 ]'
check "the folders the volumes bind, and wsbrd's" \
  'for d in var/lib/iot-gateway/data var/log/iot-gateway srv/tftp opt/nodescale/wsbrd/config; do [ -d "$H/root/$d" ] || false; done'
check "nodescale-gateway and nodescale-radio in /usr/local/bin, its units, update.conf" \
  'cmp -s "$H/root/usr/local/bin/nodescale-gateway" "$DEPLOY/host/nodescale-gateway" && [ "$(file_mode "$H/root/usr/local/bin/nodescale-gateway")" = 755 ] &&
   cmp -s "$H/root/usr/local/bin/nodescale-radio" "$DEPLOY/host/nodescale-radio" && [ "$(file_mode "$H/root/usr/local/bin/nodescale-radio")" = 755 ] &&
   cmp -s "$H/root/etc/systemd/system/nodescale-update.timer" "$DEPLOY/host/systemd/nodescale-update.timer" && [ -f "$H/root$G/update.conf" ]'
check "the recover unit and the daily timer are enabled" \
  '[ "$(cat "$H/stub/units/nodescale-update-recover.service")" = enabled ] && [ "$(cat "$H/stub/units/nodescale-update.timer")" = enabled ]'
TU=nodescale-tftp-mesh-only.service
check "nftables is installed" 'all_installed nftables'
TS=/usr/local/sbin/nodescale-tftp-mesh-only
check "the TFTP rule's script (mode 755) and its unit, as the repository has them" \
  'cmp -s "$H/root$TS" "$DEPLOY/host/nodescale-tftp-mesh-only" && [ "$(file_mode "$H/root$TS")" = 755 ] &&
   cmp -s "$H/root/etc/systemd/system/$TU" "$DEPLOY/host/systemd/$TU"'
check "the unit runs the script, once, at boot before Docker" \
  'grep -qx "ExecStart=$TS" "$DEPLOY/host/systemd/$TU" && grep -qx "Type=oneshot" "$DEPLOY/host/systemd/$TU" &&
   grep -qx "Before=docker.service" "$DEPLOY/host/systemd/$TU" && grep -qx "WantedBy=multi-user.target nftables.service" "$DEPLOY/host/systemd/$TU"'
check "the marker's folder is the unit's runtime folder, kept until the next boot; the marker goes when the unit stops or fails" \
  'grep -qx "RuntimeDirectory=nodescale-tftp" "$DEPLOY/host/systemd/$TU" && grep -qx "RuntimeDirectoryPreserve=yes" "$DEPLOY/host/systemd/$TU" &&
   grep -qx "ExecStopPost=/bin/rm -f /run/nodescale-tftp/loaded" "$DEPLOY/host/systemd/$TU"'
check "and again whenever nftables.service, whose ruleset flushes every table, starts, restarts or reloads" \
  'grep -qx "After=nftables.service" "$DEPLOY/host/systemd/$TU" && grep -qx "PartOf=nftables.service" "$DEPLOY/host/systemd/$TU" &&
   grep -qx "ReloadPropagatedFrom=nftables.service" "$DEPLOY/host/systemd/$TU" && grep -qx "ExecReload=$TS" "$DEPLOY/host/systemd/$TU"'
check "the TFTP unit is enabled and loaded, before the stack starts" \
  '[ "$(cat "$H/stub/units/$TU")" = enabled ] && load_at="$(grep -n "^systemctl restart $TU" "$H/stub/calls.log" | cut -d: -f1)" &&
   up_at="$(grep -n "^docker compose .* up -d" "$H/stub/calls.log" | cut -d: -f1)" && [ -n "$load_at" ] && [ -n "$up_at" ] && [ "$load_at" -lt "$up_at" ]'
check "by default, the project's trust set from keys/, at version 0, 0644 files in 0755 folders" \
  '[ "$(cat "$H/root$G/trust/version")" = 0 ] && cmp -s "$H/root$G/trust/threshold" "$DEPLOY/keys/threshold" &&
   cmp -s "$H/root$G/trust/refused.txt" "$DEPLOY/keys/refused.txt" && [ -d "$H/root$G/trust/root" ] &&
   [ "$(file_mode "$H/root$G/trust")" = 755 ] && [ "$(file_mode "$H/root$G/trust/version")" = 644 ] && [ ! -e "$H/root$G/release-key.pub.pem" ]'
check "by default, the committed project release key is trusted, and its fingerprint printed" \
  '[ "$(fp "$PROJECT_KEY")" = "$PROJECT_FP" ] &&
   cmp -s "$H/root$G/trust/release/${PROJECT_KEY##*/}" "$PROJECT_KEY" && grep -q "  project release key: $PROJECT_FP$" <<< "$out" &&
   grep -q "compare each fingerprint with SECURITY.md" <<< "$out"'
check "and only this tree's project keys, no key made for a test" 'only_tree_keys'
check "it starts the stack, waits for /api/health and prints the console's addresses" \
  'grep -q "^docker compose .* up -d" "$H/stub/calls.log" && grep -qF "http://192.0.2.10:8000" <<< "$out" && grep -qF "http://[2001:db8::10]:8000" <<< "$out"'
check "and not those of Docker's bridges or the mesh's tunnel" '! grep -Eq "172\.1[78]\.|fd12:" <<< "$out"'
check "with no owner yet, it prints the command for a setup code, last, and issues no code" \
  'grep -q "claim the gateway: run nodescale-gateway setup-code" <<< "$out" &&
   ! grep -q "gw-setup-code new" "$H/stub/calls.log" && ! grep -q "ABCD-EFGH-JKMN" <<< "$out"'
ids="$(cat "$H/stub/containers")"
sed -i.bak 's/^LOG_LEVEL=.*/LOG_LEVEL=DEBUG/' "$H/root$G/.env" && rm -f "$H/root$G/.env.bak"
run
check "a re-run: no change, the containers keep their ids, the owner's .env is kept" \
  'grep -q "no change" <<< "$out" && [ "$(cat "$H/stub/containers")" = "$ids" ] && grep -qx "LOG_LEVEL=DEBUG" "$H/root$G/.env"'
echo "# an older rule" >> "$H/root$TS"; : > "$H/stub/calls.log"; run
check "a TFTP rule script that differs: replaced and loaded again, and nothing else restarted" \
  '[ "$code" = 0 ] && cmp -s "$H/root$TS" "$DEPLOY/host/nodescale-tftp-mesh-only" &&
   [ "$(grep -Ec "^systemctl (restart|enable|daemon)" "$H/stub/calls.log")" = 1 ] && [ "$(calls "^systemctl restart $TU")" = 1 ]'
echo "# an older rule" >> "$H/root/run/nodescale-tftp/loaded"; : > "$H/stub/calls.log"; run
check "a marker for another rule (an older script's): loaded again, and nothing else restarted" \
  '[ "$code" = 0 ] && [ "$(grep -Ec "^systemctl (restart|enable|daemon)" "$H/stub/calls.log")" = 1 ] && [ "$(calls "^systemctl restart $TU")" = 1 ] &&
   cmp -s "$H/root/run/nodescale-tftp/loaded" <("$DEPLOY/host/nodescale-tftp-mesh-only" --print)'
rm -f "$H/root/run/nodescale-tftp/loaded"; : > "$H/stub/calls.log"; run
check "no marker (the unit stopped, or its load failed at boot): loaded again, and nothing else restarted" \
  '[ "$code" = 0 ] && [ "$(grep -Ec "^systemctl (restart|enable|daemon)" "$H/stub/calls.log")" = 1 ] && [ "$(calls "^systemctl restart $TU")" = 1 ] &&
   [ -s "$H/root/run/nodescale-tftp/loaded" ]'
mkdir -p "$H/stub/fail"; : > "$H/stub/fail/nft-list-table"; : > "$H/stub/calls.log"; run
check "a TFTP rule that is gone (its table not loaded): loaded again, and nothing else restarted" \
  '[ "$code" = 0 ] && [ "$(grep -Ec "^systemctl (restart|enable|daemon)" "$H/stub/calls.log")" = 1 ] && [ "$(calls "^systemctl restart $TU")" = 1 ]'
rm -f "$H/stub/fail/nft-list-table"
host tftp-load-fails debian 13 arm64; mkdir -p "$H/stub/fail"; : > "$H/stub/fail/systemctl-restart-$TU"; run
check "a TFTP rule that fails to load: exit 1, saying so, and the stack not started" \
  '[ "$code" = 1 ] && grep -qF "load the TFTP rule" <<< "$out" && ! grep -q "^docker compose .* up -d" "$H/stub/calls.log"'
rm -f "$H/stub/fail/systemctl-restart-$TU"
sed -i.bak -e 's/^AGENT_HOST_ALLOWED_HOSTS=.*/AGENT_HOST_ALLOWED_HOSTS=gw.example.com/' "$H/root$G/.env" && rm -f "$H/root$G/.env.bak"
run
check "a re-run keeps the owner's own agent host names" 'grep -qx "AGENT_HOST_ALLOWED_HOSTS=gw.example.com" "$H/root$G/.env"'
echo ENCRYPTION_KEY=left-from-an-older-install >> "$H/root$G/.env"; : > "$H/stub/calls.log"; run
check "a .env from an older install, with its ENCRYPTION_KEY: kept as it is, no change" \
  '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && grep -qx "ENCRYPTION_KEY=left-from-an-older-install" "$H/root$G/.env"'
touch "$H/stub/owner"; : > "$H/stub/calls.log"; run
check "once the gateway has an owner, a re-run issues no code (never a recovery code)" \
  'grep -q "the gateway has an owner" <<< "$out" && ! grep -q "claim the gateway:" <<< "$out" && ! grep -q "gw-setup-code new" "$H/stub/calls.log"'

host gw-no-key debian 13 arm64; prun "$E"
check "from a tree whose keys/ holds no release key: it says every update is refused, and how to trust one" \
  '[ "$code" = 0 ] && grep -q "the trust set holds no project release key: every update is refused" <<< "$out" &&
   grep -q "install.sh --release-key PEM" <<< "$out" && [ -z "$(printed_fps)" ]'

host no-images debian 13 arm64; : > "$H/stub/images.tsv"; run
check "no images here and no --bundle or --registry: refused before any change" \
  '[ "$code" = 3 ] && grep -q "give --bundle DIR, or --registry REGISTRY --manifest URL" <<< "$out" && [ ! -e "$H/root/opt" ]'

host unhealthy debian 13 arm64; echo 503 > "$H/stub/health"
out="$(NODESCALE_TEST_ROOT="$H/root" STUB_DIR="$H/stub" INSTALL_POLL_S=0 INSTALL_HEALTH_TIMEOUT_S=0 PATH="$TESTS/install-stubs:$PATH" bash "$INSTALL" 2>&1)"; code=$?
check "a console that never answers /api/health: exit 1, saying so" '[ "$code" = 1 ] && grep -q "did not answer /api/health" <<< "$out"'

# ------------------------------------------------------------------ the radio

radio_images() { printf 'localhost/wisun-br:latest sha256:7777\nlocalhost/tftpd-hpa:latest sha256:8888\nlocalhost/openthread:latest sha256:9999\n' >> "$H/stub/images.tsv"; }
host wisun debian 13 arm64; radio_images; run --radio wisun
net="$(sed -n 's/^network_name = //p' "$H/root$G/wsbrd/config/wsbrd.conf")"
check "--radio wisun: the radio profile, wsbrd as the border router" \
  '[ "$code" = 0 ] && grep -qx COMPOSE_PROFILES=radio "$H/root$G/.env" && grep -qx BORDER_ROUTER=wsbrd "$H/root$G/.env"'
check "wsbrd's config and entrypoint beside compose.yml, with a network name of this gateway's own" \
  '[[ "$net" =~ ^nodescale-[0-9a-f]{4}$ ]] && cmp -s "$H/root$G/wsbrd/entrypoint.sh" "$DEPLOY/wsbrd/entrypoint.sh" && grep -qF "the Wi-SUN network is $net" <<< "$out"'
W="$H/root$G/wsbrd"
check "the Wi-SUN network's own credentials: br_key.pem 0600 under a site CA, and no node key" \
  'openssl verify -CAfile "$W/config/ca_cert.pem" "$W/config/br_cert.pem" > /dev/null &&
   cmp -s "$W/config/ca_cert.pem" "$W/site-ca/ca.pem" && [ "$(file_mode "$W/config/br_key.pem")" = 600 ] &&
   [ "$(file_mode "$W/site-ca")" = 700 ] && [ "$(file_mode "$W/site-ca/ca.key")" = 600 ] && [ ! -e "$W/site-ca/node" ] &&
   ! grep -q "PRIVATE KEY" <<< "$out"'
check "site-ca.sh beside the site CA, for nodescale-gateway enrol" \
  'cmp -s "$W/site-ca.sh" "$DEPLOY/wsbrd/site-ca.sh" && [ "$(file_mode "$W/site-ca.sh")" = 755 ]'
ca="$(cat "$W/config/ca_cert.pem")"
run --radio wisun
check "and again: no change, the same name" '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && grep -qx "network_name = $net" "$H/root$G/wsbrd/config/wsbrd.conf"'
check "and the same credentials" '[ "$(cat "$W/config/ca_cert.pem")" = "$ca" ] && grep -q "credentials kept" <<< "$out"'
rm "$W/config/br_key.pem" "$W/config/br_cert.pem" "$W/config/ca_cert.pem"
run --radio wisun
check "credentials removed: new border router ones under the same site CA, so the nodes still trust it" \
  '[ "$code" = 0 ] && [ "$(cat "$W/config/ca_cert.pem")" = "$ca" ] && openssl verify -CAfile "$W/config/ca_cert.pem" "$W/config/br_cert.pem" > /dev/null'
rm "$W/config/br_key.pem"
run --radio wisun
check "only some credentials: exit 1, saying which, and nothing replaced" \
  '[ "$code" = 1 ] && grep -q "holds only some of br_key.pem" <<< "$out" && [ ! -e "$W/config/br_key.pem" ] && [ "$(cat "$W/config/ca_cert.pem")" = "$ca" ]'
rm "$W/config/br_cert.pem" "$W/config/ca_cert.pem"
run --radio wisun
sed -i.bak 's/^network_name = .*/network_name = north-field/' "$H/root$G/wsbrd/config/wsbrd.conf" && rm -f "$H/root$G/wsbrd/config/wsbrd.conf.bak"
run --radio wisun
check "an owner's wsbrd.conf is kept" 'grep -qx "network_name = north-field" "$H/root$G/wsbrd/config/wsbrd.conf"'
check "a site CA with no shared device key: no warning" '! grep -q "WARNING" <<< "$out"'
mkdir "$W/site-ca/node"
run --radio wisun
check "a site CA that once issued the shared device key: a warning to rotate it, and the install goes on" \
  '[ "$code" = 0 ] && grep -q "WARNING: .*site-ca/node holds the device key" <<< "$out" && grep -q "WARNING: rotate the CA (nodescale-gateway rotate-ca)" <<< "$out"'
rmdir "$W/site-ca/node"
mv "$W/site-ca/per-node-only" "$W/site-ca/marker.bak"
run --radio wisun
check "a site CA not marked for per-node enrolment: a warning to rotate it, and the install goes on" \
  '[ "$code" = 0 ] && grep -q "WARNING: the site CA in .* is not marked for per-node enrolment" <<< "$out"'
echo 0000 > "$W/site-ca/per-node-only"
run --radio wisun
check "a marker that is not this CA's: the same warning" '[ "$code" = 0 ] && grep -q "is not marked for per-node enrolment" <<< "$out"'
mv "$W/site-ca/marker.bak" "$W/site-ca/per-node-only"
run --radio wisun
check "the CA's own marker: no warning" '[ "$code" = 0 ] && ! grep -q "WARNING" <<< "$out"'
run --radio thread
check "from wisun to thread: the radio profile is turned off" '[ "$code" = 0 ] && grep -qx COMPOSE_PROFILES= "$H/root$G/.env"'

host thread debian 13 arm64; radio_images; run --radio thread
key="$(sed -n 's/^OT_NETWORK_KEY=//p' "$H/root$G/.env")"
check "--radio thread: the openthread overlay and its files, openthread as the border router" \
  '[ "$code" = 0 ] && grep -qx "COMPOSE_FILE=compose.yml:openthread/compose.thread.yml" "$H/root$G/.env" && grep -qx BORDER_ROUTER=openthread "$H/root$G/.env" &&
   cmp -s "$H/root$G/openthread/compose.thread.yml" "$DEPLOY/openthread/compose.thread.yml" && [ -x "$H/root$G/openthread/entrypoint.sh" ] && [ -d "$H/root$G/openthread/storage" ]'
check "a random network key (32 hex digits) of its own, never printed, and a name of at most 16 characters" \
  '[[ "$key" =~ ^[0-9a-f]{32}$ ]] && ! grep -qF "$key" <<< "$out" && grep -Eqx "OT_NETWORK_NAME=nodescale-[0-9a-f]{4}" "$H/root$G/.env"'
run --radio thread
check "and again: no change, the same key" '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && grep -qx "OT_NETWORK_KEY=$key" "$H/root$G/.env"'
host thread-2 debian 13 arm64; radio_images; run --radio thread
check "another gateway gets another key" '! grep -qx "OT_NETWORK_KEY=$key" "$H/root$G/.env"'
run
check "a re-run without --radio leaves the radio as it was" 'grep -qx BORDER_ROUTER=openthread "$H/root$G/.env" && grep -q "no change" <<< "$out"'

host zigbee-absent debian 13 arm64; run --radio zigbee
check "--radio zigbee with no coordinator at ZIGBEE_SERIAL_PORT: exit 1, saying where it looked and what to do" \
  '[ "$code" = 1 ] && grep -q "no Zigbee coordinator at /dev/ttyACM0: plug it in, or set ZIGBEE_SERIAL_PORT" <<< "$out"'

host zigbee debian 13 arm64
mkdir -p "$H/root/dev" && : > "$H/root/dev/ttyACM0"
run --radio zigbee
Z="$H/root$G/zigbee"
zpw="$(sed -n 's/^ZIGBEE_MQTT_PASSWORD=//p' "$H/root$G/.env")"
gpw="$(sed -n 's/^ZIGBEE_MQTT_GATEWAY_PASSWORD=//p' "$H/root$G/.env")"
check "--radio zigbee: the zigbee overlay and its files, no border router, no radio profile" \
  '[ "$code" = 0 ] && grep -qx "COMPOSE_FILE=compose.yml:zigbee/compose.zigbee.yml" "$H/root$G/.env" && grep -qx BORDER_ROUTER= "$H/root$G/.env" &&
   grep -qx COMPOSE_PROFILES= "$H/root$G/.env" && cmp -s "$Z/compose.zigbee.yml" "$DEPLOY/zigbee/compose.zigbee.yml" && [ -x "$Z/entrypoint.sh" ] &&
   [ -x "$Z/mosquitto-entrypoint.sh" ] && cmp -s "$Z/mosquitto-entrypoint.sh" "$DEPLOY/zigbee/mosquitto-entrypoint.sh" &&
   cmp -s "$Z/configuration.yaml" "$DEPLOY/zigbee/configuration.yaml" && cmp -s "$Z/mosquitto.conf" "$DEPLOY/zigbee/mosquitto.conf"'
check "the broker passwords: random (48 hex digits), different, in .env only, never printed" \
  '[[ "$zpw" =~ ^[0-9a-f]{48}$ ]] && [[ "$gpw" =~ ^[0-9a-f]{48}$ ]] && [ "$zpw" != "$gpw" ] &&
   ! grep -qF -e "$zpw" -e "$gpw" <<< "$out" && ! grep -rqF -e "$zpw" -e "$gpw" "$Z"'
check "Zigbee2MQTT's data folder, which will hold the network key, is root's alone" '[ "$(file_mode "$Z/data")" = 700 ]'
check "a radio file: the 2.4 GHz radio runs Zigbee on channel 25" \
  '[ "$(cat "$H/root$G/radio/2p4ghz.conf")" = "$(printf "PROTOCOL=zigbee\nCHANNEL=25")" ] && grep -q "the 2.4 GHz radio runs zigbee" <<< "$out"'
check "the seed leaves the network key and PAN IDs for Zigbee2MQTT to generate" \
  '[ "$(grep -cE "^  (network_key|pan_id|ext_pan_id): GENERATE$" "$Z/configuration.yaml")" = 3 ]'
RULE="$H/root/etc/udev/rules.d/99-nodescale-zigbee.rules"
check "no by-id link to suggest: none suggested" '! grep -q "can change on a replug" <<< "$out"'
check "a udev rule starts zigbee2mqtt each time the coordinator appears, by its kernel name" \
  'grep -qx "ACTION==\"add\", SUBSYSTEM==\"tty\", KERNEL==\"ttyACM0\", TAG+=\"systemd\", ENV{SYSTEMD_WANTS}+=\"nodescale-zigbee-coordinator.service\"" "$RULE" &&
   [ "$(file_mode "$RULE")" = 644 ] && [ "$(calls "^udevadm control --reload")" = 1 ]'
check "and the unit it wants, which runs nodescale-gateway zigbee-coordinator after Docker" \
  'cmp -s "$H/root/etc/systemd/system/nodescale-zigbee-coordinator.service" "$DEPLOY/host/systemd/nodescale-zigbee-coordinator.service" &&
   grep -qx "ExecStart=/usr/local/bin/nodescale-gateway zigbee-coordinator" "$DEPLOY/host/systemd/nodescale-zigbee-coordinator.service" &&
   grep -qx "After=docker.service" "$DEPLOY/host/systemd/nodescale-zigbee-coordinator.service"'
run --radio zigbee
check "and again: no change, the same passwords" \
  '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && grep -qx "ZIGBEE_MQTT_PASSWORD=$zpw" "$H/root$G/.env" &&
   grep -qx "ZIGBEE_MQTT_GATEWAY_PASSWORD=$gpw" "$H/root$G/.env"'
printf 'PROTOCOL=thread\n' > "$H/root$G/radio/2p4ghz.conf"
run --radio zigbee
check "a radio file already there is kept" '[ "$code" = 0 ] && grep -qx PROTOCOL=thread "$H/root$G/radio/2p4ghz.conf"'
radio_images; run --radio thread
check "from zigbee to thread: the thread overlay in its place, the coordinator's rule gone" \
  '[ "$code" = 0 ] && grep -qx "COMPOSE_FILE=compose.yml:openthread/compose.thread.yml" "$H/root$G/.env" && grep -qx BORDER_ROUTER=openthread "$H/root$G/.env" &&
   [ ! -e "$RULE" ]'
run --radio zigbee; run --radio wisun
check "from zigbee to wisun: the zigbee overlay dropped, the radio profile on" \
  '[ "$code" = 0 ] && grep -qx COMPOSE_FILE= "$H/root$G/.env" && grep -qx COMPOSE_PROFILES=radio "$H/root$G/.env" && grep -qx BORDER_ROUTER=wsbrd "$H/root$G/.env"'
run --radio zigbee
check "from wisun to zigbee: the radio profile off, wsbrd no longer the border router" \
  '[ "$code" = 0 ] && grep -qx COMPOSE_PROFILES= "$H/root$G/.env" && grep -qx BORDER_ROUTER= "$H/root$G/.env"'

host zigbee-by-id debian 13 arm64
mkdir -p "$H/root/dev/serial/by-id" && : > "$H/root/dev/ttyUSB0" && ln -s ../../ttyUSB0 "$H/root/dev/serial/by-id/usb-Example_Coordinator_01-if00-port0"
run --radio zigbee
printf 'ZIGBEE_SERIAL_PORT=/dev/serial/by-id/usb-Example_Coordinator_01-if00-port0\n' >> "$H/root$G/.env"
sed -i.bak '/^ZIGBEE_SERIAL_PORT=$/d' "$H/root$G/.env" && rm -f "$H/root$G/.env.bak"
run --radio zigbee
check "a coordinator named by its by-id link: the rule matches that link" \
  '[ "$code" = 0 ] && grep -q "SYMLINK==\"serial/by-id/usb-Example_Coordinator_01-if00-port0\"" "$H/root/etc/udev/rules.d/99-nodescale-zigbee.rules"'
check "and named by its link, no link is suggested" '! grep -q "can change on a replug" <<< "$out"'
sed -i.bak 's|^ZIGBEE_SERIAL_PORT=.*|ZIGBEE_SERIAL_PORT=/dev/tty*|' "$H/root$G/.env" && rm -f "$H/root$G/.env.bak"
: > "$H/root/dev/tty*"
run --radio zigbee
check "a port the rule could not hold as it is: exit 1, saying so" \
  '[ "$code" = 1 ] && grep -q "ZIGBEE_SERIAL_PORT=/dev/tty\*: a path under /dev" <<< "$out"'

host zigbee-hint debian 13 arm64
mkdir -p "$H/root/dev/serial/by-id" && : > "$H/root/dev/ttyACM0" && : > "$H/root/dev/ttyACM1"
# Another device's link sorts first, so only the comparison of where each link leads picks the
# coordinator's.
ln -s ../../ttyACM1 "$H/root/dev/serial/by-id/usb-Example_A_Other-if00" && ln -s ../../ttyACM0 "$H/root/dev/serial/by-id/usb-Example_Coordinator_01-if00"
run --radio zigbee
check "a coordinator named by its kernel name, with a by-id link: that link suggested, .env and the rule as they were" \
  '[ "$code" = 0 ] && grep -q "the coordinator.s /dev/ttyACM0 can change on a replug, and its link does not: set ZIGBEE_SERIAL_PORT=/dev/serial/by-id/usb-Example_Coordinator_01-if00 in" <<< "$out" &&
   ! grep -q Example_A_Other <<< "$out" && grep -qx ZIGBEE_SERIAL_PORT= "$H/root$G/.env" && grep -q "KERNEL==\"ttyACM0\"" "$H/root/etc/udev/rules.d/99-nodescale-zigbee.rules"'
rm "$H/root/dev/serial/by-id/usb-Example_Coordinator_01-if00" && ln -s ../../ttyACM0 "$H/root/dev/serial/by-id/usb-Example_#01-if00"
run --radio zigbee
check "links only to another device, or one the rule could not hold: none suggested" \
  '[ "$code" = 0 ] && ! grep -q "can change on a replug" <<< "$out"'

host no-br debian 13 arm64; run --radio wisun
check "--radio with no border router image: exit 1, saying how to build one" '[ "$code" = 1 ] && grep -q "build-images.sh --border-routers" <<< "$out"'

# ------------------------------------------------------------------ release key and bundle

keys="$tmp/keys"; mkdir -p "$keys"
for k in k1 k2; do
  openssl ecparam -name prime256v1 -genkey -noout -out "$keys/$k.pem" 2> /dev/null
  openssl pkey -in "$keys/$k.pem" -pubout -out "$keys/$k.pub.pem" 2> /dev/null
done
hex() { printf "$1%.0s" $(seq 64); }
# A and C are the images' config digests (a classic image store's ids), MA and MC their manifest
# digests (a containerd store's); the manifest gives the ids of the store the bundle was built in.
A="sha256:$(hex a)" C="sha256:$(hex c)" MA="sha256:$(hex d)" MC="sha256:$(hex e)"
# bundle <dir> <signing key or ""> [arch]: images.tar holds only the two indexes install.sh reads.
bundle() {
  mkdir -p "$1/tar"
  printf '[{"Config": "blobs/sha256/%s", "RepoTags": ["localhost/gateway-server:0.7.0"]},
    {"Config": "blobs/sha256/%s", "RepoTags": ["localhost/caddy:0.7.0"]}]\n' "$(hex a)" "$(hex c)" > "$1/tar/manifest.json"
  printf '{"manifests": [{"digest": "%s", "annotations": {"io.containerd.image.name": "localhost/gateway-server:0.7.0"}},
    {"digest": "%s", "annotations": {"io.containerd.image.name": "localhost/caddy:0.7.0"}}]}\n' "$MA" "$MC" > "$1/tar/index.json"
  tar -cf "$1/images.tar" -C "$1/tar" manifest.json index.json
  printf '{"format": "gateway-release-bundle/1", "version": "0.7.0", "arch": "%s", "images_sha256": "%s", "images": [
    {"name": "gateway-server", "ref": "localhost/gateway-server:0.7.0", "digest": "%s"},
    {"name": "caddy", "ref": "localhost/caddy:0.7.0", "digest": "%s"}]}\n' \
    "${3:-arm64}" "$(openssl dgst -sha256 -r "$1/images.tar" | cut -d' ' -f1)" "$A" "$C" > "$1/manifest.json"
  [ -z "$2" ] || openssl dgst -sha256 -sign "$keys/$2.pem" -out "$1/manifest.json.sig" "$1/manifest.json"
}
bundle "$tmp/b1" k1; bundle "$tmp/b2" k2; bundle "$tmp/unsigned" ""; bundle "$tmp/amd64" k1 amd64
cp -R "$tmp/b1" "$tmp/changed"; sed -i.bak 's/0.7.0/0.7.1/' "$tmp/changed/manifest.json"
loads() { printf 'localhost/gateway-server:0.7.0 %s\nlocalhost/caddy:0.7.0 %s\n' "${1:-$A}" "${2:-$C}" > "$H/stub/load.tsv"; }

host bundle debian 13 arm64; loads; run --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "--release-key: the key is trusted through nodescale-gateway" \
  '[ "$code" = 0 ] && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k1.pub.pem")" ]'
check "--bundle signed by it: verified, loaded, started" \
  'grep -q "signed by the trusted key" <<< "$out" && [ "$(calls "^docker load")" = 1 ] && grep -q "loaded gateway-server caddy" <<< "$out"'
: > "$H/stub/calls.log"; run --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "the same again: no change, nothing loaded" '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
run --bundle "$tmp/b2" --release-key "$keys/k2.pub.pem"
check "another key replaces it" '[ "$code" = 0 ] && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k2.pub.pem")" ]'
: > "$H/stub/calls.log"; run --bundle "$tmp/b1"
check "with a key trusted, a bundle signed by another key: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "does not verify with the trusted key" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
run --bundle "$tmp/changed"
check "a manifest changed after signing: exit 1" '[ "$code" = 1 ] && grep -q "does not verify" <<< "$out"'
run --bundle "$tmp/unsigned"
check "an unsigned bundle where a key is trusted: exit 1" '[ "$code" = 1 ] && grep -q "only a signed bundle is installed" <<< "$out"'
run --release-key "$keys/k1.pem"
check "a private key is never trusted: refused before any change" '[ "$code" = 3 ] && grep -q "holds a private key" <<< "$out" && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k2.pub.pem")" ]'
openssl ec -pubin -in "$keys/k1.pub.pem" -pubout -conv_form compressed -out "$keys/k1c.pub.pem" 2> /dev/null
run --release-key "$keys/k1c.pub.pem"
check "a key written compressed (a second fingerprint to OpenSSL): refused before any change" \
  '[ "$code" = 3 ] && grep -q "not an uncompressed ECDSA P-256 public key" <<< "$out" && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k2.pub.pem")" ]'

host other-store debian 13 arm64; loads "$MA" "$MC"; run --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "a bundle built under the classic image store loads under the containerd store" \
  '[ "$code" = 0 ] && grep -q "images.tar matches its manifest" <<< "$out" && grep -q "loaded gateway-server caddy" <<< "$out"'
: > "$H/stub/calls.log"; run --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "and again: its images are here, nothing loaded" '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'

host tar-changed debian 13 arm64; loads; cp -R "$tmp/b1" "$tmp/b-tar-changed"
sed -i.bak "s/$(hex d)/$(hex f)/" "$tmp/b-tar-changed/tar/index.json"
tar -cf "$tmp/b-tar-changed/images.tar" -C "$tmp/b-tar-changed/tar" manifest.json index.json
run --bundle "$tmp/b-tar-changed" --release-key "$keys/k1.pub.pem"
check "images.tar changed after signing: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "images.tar is not the one its manifest was made with" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
host no-tar-hash debian 13 arm64; loads; cp -R "$tmp/b1" "$tmp/b-no-tar-hash"
jq -c 'del(.images_sha256)' "$tmp/b1/manifest.json" > "$tmp/b-no-tar-hash/manifest.json"
openssl dgst -sha256 -sign "$keys/k1.pem" -out "$tmp/b-no-tar-hash/manifest.json.sig" "$tmp/b-no-tar-hash/manifest.json"
run --bundle "$tmp/b-no-tar-hash" --release-key "$keys/k1.pub.pem"
check "a signed manifest without images.tar's SHA-256: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "gives no images_sha256" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
host digest-not-in-tar debian 13 arm64; loads; cp -R "$tmp/b1" "$tmp/b-digest-not-in-tar"
sed -i.bak "s/$(hex a)/$(hex b)/" "$tmp/b-digest-not-in-tar/manifest.json"
openssl dgst -sha256 -sign "$keys/k1.pem" -out "$tmp/b-digest-not-in-tar/manifest.json.sig" "$tmp/b-digest-not-in-tar/manifest.json"
run --bundle "$tmp/b-digest-not-in-tar" --release-key "$keys/k1.pub.pem"
check "a manifest digest images.tar does not give: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "is not an id images.tar gives" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'

host no-key debian 13 arm64; loads; prun "$E" --bundle "$tmp/unsigned"
check "from a tree whose keys/ holds no release key, no key could check the bundle: refused before any change, naming both ways on" \
  '[ "$code" = 3 ] && grep -q "no release key is trusted" <<< "$out" && grep -q -- "--release-key PEM" <<< "$out" && grep -q -- "--unsigned" <<< "$out" &&
   [ ! -e "$H/root/opt" ] && [ "$(calls "^docker load")" = 0 ]'
prun "$E" --bundle "$tmp/b1"
check "the same for a signed bundle: nothing trusted can check it" '[ "$code" = 3 ] && [ ! -e "$H/root/opt" ]'
prun "$E" --unsigned --bundle "$tmp/unsigned"
check "--unsigned: the bundle is loaded unchecked, loudly, and no key is trusted" \
  '[ "$code" = 0 ] && grep -q "WARNING: --unsigned: the bundle.s signature is not checked" <<< "$out" &&
   grep -q "WARNING: --unsigned: this gateway trusts no release key" <<< "$out" && grep -q "every update is refused" <<< "$out" &&
   [ "$(calls "^docker load")" = 1 ] && [ ! -e "$H/root$G/trust" ] && [ ! -e "$H/root$G/release-key.pub.pem" ]'
: > "$H/stub/calls.log"; prun "$E" --unsigned --bundle "$tmp/unsigned"
check "--unsigned again: no change" '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
host wrong-arch debian 13 arm64; loads; run --bundle "$tmp/amd64" --release-key "$keys/k1.pub.pem"
check "a bundle for another architecture: exit 1" '[ "$code" = 1 ] && grep -q "the bundle is for amd64" <<< "$out"'
host no-bundle debian 13 arm64; run --bundle "$tmp/nothing-here"
check "a --bundle folder without a bundle: refused before any change" '[ "$code" = 3 ] && [ ! -e "$H/root/opt" ]'
host no-key-file debian 13 arm64; run --release-key "$tmp/missing.pem"
check "a --release-key that is not there: refused before any change" '[ "$code" = 3 ] && [ ! -e "$H/root/opt" ]'

# A gateway-release/1 manifest (build-images.sh --push --manifest), served at a file:// URL with
# its .sig beside it; RD and CD are the digests the registry gave gateway-server and caddy.
RD="sha256:$(hex 1)" CD="sha256:$(hex 2)" TD="sha256:$(hex 3)"
# release <file> <signing key or ""> [registry] [gateway-server's digest]
release() {
  printf '{"format": "gateway-release/1", "version": "0.7.0", "arch": "amd64", "images": [
    {"name": "gateway-server", "ref": "%s/gateway-server:0.7.0", "digest": "%s"},
    {"name": "caddy", "ref": "%s/caddy:0.7.0", "digest": "%s"},
    {"name": "tftpd-hpa", "ref": "%s/tftpd-hpa:0.7.0", "digest": "%s"}]}\n' \
    "${3:-registry.example}" "${4:-$RD}" "${3:-registry.example}" "$CD" "${3:-registry.example}" "$TD" > "$1"
  [ -z "$2" ] || openssl dgst -sha256 -sign "$keys/$2.pem" -out "$1.sig" "$1"
}
rel="$tmp/rel"; mkdir -p "$rel"
release "$rel/ok.json" k1; release "$rel/k2.json" k2; release "$rel/unsigned.json" ""
release "$rel/elsewhere.json" k1 other.example; release "$rel/tag.json" k1 registry.example latest
cp "$rel/ok.json" "$rel/changed.json"; cp "$rel/ok.json.sig" "$rel/changed.json.sig"; sed -i.bak 's/0.7.0/0.7.1/' "$rel/changed.json"
pulls() { grep -c "^docker compose .* pull" "$H/stub/calls.log"; }

host registry-no-key debian 13 amd64; : > "$H/stub/images.tsv"; prun "$E" --registry registry.example --manifest "file://$rel/ok.json"
check "--registry from a tree whose keys/ holds no release key: refused before any change, naming both ways on" \
  '[ "$code" = 3 ] && grep -q "no release key is trusted to check the release manifest.s signature" <<< "$out" &&
   grep -q -- "--release-key PEM" <<< "$out" && grep -q -- "--unsigned" <<< "$out" && [ ! -e "$H/root/opt" ]'
printf 'registry.example/gateway-server@%s sha256:5555\nregistry.example/caddy@%s sha256:6666\n' "$RD" "$CD" > "$H/stub/registry.tsv"
prun "$E" --unsigned --registry registry.example --manifest "file://$rel/unsigned.json"
check "--registry --unsigned: the manifest's signature unchecked, loudly, no key trusted, the images still pinned and pulled by digest" \
  '[ "$code" = 0 ] && grep -q "WARNING: --unsigned: the release.s signature is not checked" <<< "$out" &&
   grep -q "WARNING: --unsigned: this gateway trusts no release key" <<< "$out" && [ ! -e "$H/root$G/trust" ] && [ ! -e "$H/root$G/release-key.pub.pem" ] &&
   grep -qx "GATEWAY_SERVER_IMAGE=registry.example/gateway-server@$RD" "$H/root$G/.env" && [ "$(pulls)" = 1 ]'
cp "$H/root$G/.env" "$tmp/env.before"; : > "$H/stub/calls.log"; prun "$E" --unsigned --registry registry.example --manifest "file://$rel/tag.json"
check "--registry --unsigned, a tag-only manifest: still exit 1, nothing pinned or pulled" \
  '[ "$code" = 1 ] && grep -qF "a tag is not a digest" <<< "$out" && [ "$(pulls)" = 0 ] && cmp -s "$tmp/env.before" "$H/root$G/.env"'
host registry-no-manifest debian 13 amd64; : > "$H/stub/images.tsv"; run --registry registry.example --release-key "$keys/k1.pub.pem"
check "--registry with no --manifest: refused before any change" \
  '[ "$code" = 3 ] && grep -q "give --manifest URL" <<< "$out" && [ ! -e "$H/root/opt" ]'
run --registry registry.example --release-key "$keys/k1.pub.pem" --manifest "http://registry.example/release.json"
check "a manifest URL that is not https:// or file://: refused before any change" \
  '[ "$code" = 3 ] && grep -q "must be https:// or file://" <<< "$out" && [ ! -e "$H/root/opt" ]'

host registry debian 13 amd64; : > "$H/stub/images.tsv"
printf 'registry.example/gateway-server@%s sha256:5555\nregistry.example/caddy@%s sha256:6666\n' "$RD" "$CD" > "$H/stub/registry.tsv"
run --registry registry.example --manifest "file://$rel/ok.json" --release-key "$keys/k1.pub.pem"
check "--registry: the signed manifest verified, each image pinned in .env by its digest" \
  '[ "$code" = 0 ] && grep -q "release manifest is signed by the trusted key" <<< "$out" && grep -qx "REGISTRY=registry.example" "$H/root$G/.env" &&
   grep -qx "GATEWAY_SERVER_IMAGE=registry.example/gateway-server@$RD" "$H/root$G/.env" && grep -qx "CADDY_IMAGE=registry.example/caddy@$CD" "$H/root$G/.env" &&
   grep -qx "TFTPD_IMAGE=registry.example/tftpd-hpa@$TD" "$H/root$G/.env"'
check "and only the services that run here pulled, by those digests" \
  'grep -q "^docker compose .* pull -q gateway-server caddy$" "$H/stub/calls.log" && [ "$(pulls)" = 1 ] &&
   grep -q "pulled release 0.7.0 from registry.example by digest: gateway-server caddy" <<< "$out"'
: > "$H/stub/registry.tsv"; run --registry registry.example --manifest "file://$rel/ok.json"
check "and again: here by digest, no change" '[ "$code" = 0 ] && grep -q "here, by digest" <<< "$out" && grep -q "no change" <<< "$out"'
for bad in "unsigned|no signature at" "k2|does not verify with the trusted key" "changed|does not verify with the trusted key" \
  "elsewhere|is not in registry.example" "tag|a tag is not a digest"; do
  : > "$H/stub/calls.log"; cp "$H/root$G/.env" "$tmp/env.before"
  run --registry registry.example --manifest "file://$rel/${bad%%|*}.json"
  check "--registry, manifest ${bad%%|*}: exit 1, saying so, nothing pinned or pulled" \
    '[ "$code" = 1 ] && grep -qF "${bad#*|}" <<< "$out" && [ "$(pulls)" = 0 ] && cmp -s "$tmp/env.before" "$H/root$G/.env"'
done
run --registry registry.example --manifest "file://$rel/missing.json"
check "--registry, no manifest at the URL: exit 1" '[ "$code" = 1 ] && grep -q "cannot fetch the release manifest" <<< "$out"'

# ------------------------------------------------------------------ the committed project key

# This tree's own keys/: k1 is a key made for the run, never a project key.
host committed debian 13 arm64; loads; run --bundle "$tmp/b1"
check "default, a bundle signed by a key that is not the project's: exit 1, nothing loaded, the project key trusted" \
  '[ "$code" = 1 ] && grep -q "does not verify with any trusted release key" <<< "$out" && [ "$(calls "^docker load")" = 0 ] &&
   grep -q "  project release key: $PROJECT_FP$" <<< "$out" && cmp -s "$H/root$G/trust/release/${PROJECT_KEY##*/}" "$PROJECT_KEY"'
: > "$H/stub/calls.log"; run --bundle "$tmp/unsigned"
check "default, an unsigned bundle: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "only a signed bundle is installed" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
host committed-registry debian 13 amd64; : > "$H/stub/images.tsv"; run --registry registry.example --manifest "file://$rel/ok.json"
check "default --registry, a release signed by a key that is not the project's: exit 1, nothing pinned or pulled" \
  '[ "$code" = 1 ] && grep -q "does not verify with any trusted release key" <<< "$out" && [ "$(pulls)" = 0 ] &&
   ! grep -q "^GATEWAY_SERVER_IMAGE=registry" "$H/root$G/.env"'
host committed-owner debian 13 arm64; loads; run --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "--release-key wins over the committed project key: the owner key only, its bundle installed" \
  '[ "$code" = 0 ] && grep -q "signed by the trusted key $(fp "$keys/k1.pub.pem")" <<< "$out" && [ "$(calls "^docker load")" = 1 ] &&
   [ ! -e "$H/root$G/trust" ] && [ -z "$(printed_fps)" ]'

host owners-docker debian 13 amd64
mkdir -p "$H/root/etc/docker"; echo '{"data-root": "/srv/docker"}' > "$H/root/etc/docker/daemon.json"
run
check "an owner's own daemon.json is left as it is, and said so" \
  '[ "$code" = 0 ] && [ "$(cat "$H/root/etc/docker/daemon.json")" = "{\"data-root\": \"/srv/docker\"}" ] && grep -q "is the owner" <<< "$out"'
check "with no hardware watchdog, none is set" '[ ! -e "$H/root/etc/systemd/system.conf.d/90-hardware-watchdog.conf" ] && grep -q "no hardware watchdog" <<< "$out"'
check "Docker's repository for amd64" 'grep -q "arch=amd64" "$H/root/etc/apt/sources.list.d/docker.list"'
check "without rsyslog, nothing is masked" '! grep -q "^systemctl mask" "$H/stub/calls.log"'

host apt-fails debian 13 arm64; mkdir -p "$H/stub/fail"; : > "$H/stub/fail/apt-get"; run
check "a failed apt-get stops the install with exit 1" '[ "$code" = 1 ] && grep -q "failed: apt-get" <<< "$out"'

# ------------------------------------------------------------------ the project's keys

# The project keys made for the run (p1 p2 p3, r1 r2 r3) are in the trees the section builds.
psign() { openssl dgst -sha256 -sign "$tmp/pkeys/$2.pem" -out "$1/manifest.json.sig" "$1/manifest.json"; } # psign <bundle> <key>
pbundle() { rm -rf "$1"; cp -R "$tmp/unsigned" "$1"; [ -z "${2:-}" ] || psign "$1" "$2"; } # pbundle <dir> [key]
tv() { cat "$H/root$G/trust/version" 2> /dev/null; }
ks_key p1 p2 p3 r1 r2 r3
P="$tmp/ptree"; tree "$P" --release p1 p2 --root r1 r2 r3
pbundle "$tmp/pb2" p2; pbundle "$tmp/pb3" p3; pbundle "$tmp/pbk1" # pbk1: signed by k1, not a project key
openssl dgst -sha256 -sign "$keys/k1.pem" -out "$tmp/pbk1/manifest.json.sig" "$tmp/pbk1/manifest.json"

host proj debian 13 arm64; loads; prun "$P" --bundle "$tmp/pb2"
check "default: a bundle signed by the second of two project release keys is installed" \
  '[ "$code" = 0 ] && grep -q "signed by the trusted project release key $(ks_fp p2)" <<< "$out" && [ "$(calls "^docker load")" = 1 ]'
check "it prints every project release key's fingerprint, and says to compare them with SECURITY.md" \
  'grep -q "project release key: $(ks_fp p1)" <<< "$out" && grep -q "project release key: $(ks_fp p2)" <<< "$out" && grep -q "compare each fingerprint with SECURITY.md" <<< "$out"'
check "the trust set holds the tree's keys, version 0, and no owner key" \
  '[ "$(tv)" = 0 ] && cmp -s "$H/root$G/trust/release/p1.pub.pem" "$P/keys/release/p1.pub.pem" && [ -f "$H/root$G/trust/root/r3.pub.pem" ] && [ ! -e "$H/root$G/release-key.pub.pem" ]'
: > "$H/stub/calls.log"; before="$(cd "$H/root" && find . -type f -exec cksum {} + | sort)"; prun "$P" --bundle "$tmp/pb2"
check "again: no change, the trust set byte for byte" \
  '[ "$code" = 0 ] && grep -q "no change" <<< "$out" && [ "$(cd "$H/root" && find . -type f -exec cksum {} + | sort)" = "$before" ]'
: > "$H/stub/calls.log"; prun "$P" --bundle "$tmp/pbk1"
check "a bundle signed by a key that is not the project's: exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "does not verify with any trusted release key" <<< "$out" && [ "$(calls "^docker load")" = 0 ]'
prun "$P" --bundle "$tmp/unsigned"
check "an unsigned bundle: exit 1" '[ "$code" = 1 ] && grep -q "only a signed bundle is installed" <<< "$out"'

# A statement in the tree: the release keys become p3 alone.
ks_statement "$P/keys/statements/1.json" 1 2 --release p3 --root r1 r2 r3 --note "p3 replaces p1 and p2"
ks_sign "$P/keys/statements/1.json" r1 r2
: > "$H/stub/calls.log"; prun "$P" --bundle "$tmp/pb3"
check "a re-run applies the tree's key statement before it checks the bundle: version 1, p3 signs it" \
  '[ "$code" = 0 ] && [ "$(tv)" = 1 ] && grep -q "key statements applied" <<< "$out" && grep -q "signed by the trusted project release key $(ks_fp p3)" <<< "$out" &&
   ! grep -q "project release key: $(ks_fp p1)" <<< "$out"'
P0="$tmp/ptree0"; tree "$P0" --release p1 p2 --root r1 r2 r3
prun "$P0" --bundle "$tmp/pb3"
check "a repair run from an older tree keeps the gateway's trust set: still version 1, p3" \
  '[ "$code" = 0 ] && [ "$(tv)" = 1 ] && grep -q "trust set in $G/trust kept (version 1)" <<< "$out" && grep -q "project release key: $(ks_fp p3)" <<< "$out"'

host proj-bad-statement debian 13 arm64; loads
PB="$tmp/ptree-bad"; tree "$PB" --release p1 --root r1 r2 r3
ks_statement "$PB/keys/statements/1.json" 1 2 --release p3 --root r1 r2 r3; ks_sign "$PB/keys/statements/1.json" r1
prun "$PB" --bundle "$tmp/pb3"
check "a tree statement signed by 1 of 3 roots: exit 1, the trust set at version 0, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "bad_key_statement" <<< "$out" && [ "$(tv)" = 0 ] && [ "$(calls "^docker load")" = 0 ]'

host proj-bundle-statement debian 13 arm64; loads
PE="$tmp/ptree-empty"; tree "$PE" --root r1 r2 r3
pbundle "$tmp/pb3s" p3; mkdir -p "$tmp/pb3s/release-keys"
ks_statement "$tmp/pb3s/release-keys/1.json" 1 2 --release p3 --root r1 r2 r3; ks_sign "$tmp/pb3s/release-keys/1.json" r2 r3
prun "$PE" --bundle "$tmp/pb3s"
check "a tree with no release key, and a bundle whose release-keys/ adds the key that signed it: installed" \
  '[ "$code" = 0 ] && [ "$(tv)" = 1 ] && grep -q "signed by the trusted project release key $(ks_fp p3)" <<< "$out"'

host proj-refused debian 13 arm64; loads
PR="$tmp/ptree-refused"; tree "$PR" --release p1 p2 --root r1 r2 r3 --refused "$(ks_fp p2)"
prun "$PR" --bundle "$tmp/pb2"
check "a release key on the tree's refused list is not trusted: its bundle is refused, its fingerprint not printed" \
  '[ "$code" = 1 ] && ! grep -q "project release key: $(ks_fp p2)" <<< "$out" && grep -q "project release key: $(ks_fp p1)" <<< "$out"'

host proj-compressed debian 13 arm64; loads
PC="$tmp/ptree-compressed"; tree "$PC" --release p1 --root r1 r2 r3
openssl ec -pubin -in "$PC/keys/release/p1.pub.pem" -pubout -conv_form compressed -out "$PC/keys/release/p2.pub.pem" 2> /dev/null
prun "$PC" --bundle "$tmp/pb2"
check "a tree key written compressed: the trust set is not written, exit 1, nothing loaded" \
  '[ "$code" = 1 ] && grep -q "p2.pub.pem is not an uncompressed ECDSA P-256 public key" <<< "$out" && [ ! -e "$H/root$G/trust" ] &&
   [ -z "$(ls -d "$H/root$G"/trust.* 2> /dev/null)" ] && [ "$(calls "^docker load")" = 0 ]'

host proj-owner debian 13 arm64; loads; prun "$P0" --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "--release-key: the owner key only; the project's trust set is not installed" \
  '[ "$code" = 0 ] && [ ! -e "$H/root$G/trust" ] && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k1.pub.pem")" ]'
prun "$P0" --bundle "$tmp/pb2"
check "a re-run without it keeps the owner key, the only key trusted: a project-signed bundle is refused" \
  '[ "$code" = 1 ] && grep -q "owner key is kept" <<< "$out" && grep -q "does not verify with the trusted key" <<< "$out" && [ ! -e "$H/root$G/trust" ]'

host proj-unsigned debian 13 arm64; loads; prun "$P0" --bundle "$tmp/pb2"
prun "$P0" --unsigned --bundle "$tmp/unsigned"
check "--unsigned on a gateway with a trust set: kept, said so, the bundle not checked" \
  '[ "$code" = 0 ] && grep -q "trust set in $G/trust is kept" <<< "$out" && grep -q "WARNING: --unsigned" <<< "$out" && [ "$(tv)" = 0 ] && [ -f "$H/root$G/trust/release/p1.pub.pem" ]'

# A --registry release checked against the same trust set: rel-p2 signed by a project key, rel-k1
# by a key that is not the project's; pr3s has release-keys/ beside it adding p3, which signs it.
prelease() { release "$1" ""; [ -z "${2:-}" ] || openssl dgst -sha256 -sign "$tmp/pkeys/$2.pem" -out "$1.sig" "$1"; } # prelease <file> [key]
prelease "$rel/rel-p2.json" p2; release "$rel/rel-k1.json" k1
mkdir -p "$rel/pr3s/release-keys"; prelease "$rel/pr3s/release.json" p3
ks_statement "$rel/pr3s/release-keys/1.json" 1 2 --release p3 --root r1 r2 r3; ks_sign "$rel/pr3s/release-keys/1.json" r1 r3
regs() { printf 'registry.example/gateway-server@%s sha256:5555\nregistry.example/caddy@%s sha256:6666\n' "$RD" "$CD" > "$H/stub/registry.tsv"; }

host proj-registry debian 13 amd64; : > "$H/stub/images.tsv"; regs; prun "$P0" --registry registry.example --manifest "file://$rel/rel-p2.json"
check "default --registry: a release signed by a project release key is pinned and pulled, the trust set installed" \
  '[ "$code" = 0 ] && grep -q "release manifest is signed by the trusted project release key $(ks_fp p2)" <<< "$out" && [ "$(tv)" = 0 ] &&
   grep -qx "GATEWAY_SERVER_IMAGE=registry.example/gateway-server@$RD" "$H/root$G/.env" && [ "$(pulls)" = 1 ] && [ ! -e "$H/root$G/release-key.pub.pem" ]'
for bad in "rel-k1|does not verify with any trusted release key" "unsigned|only a signed release is installed"; do
  : > "$H/stub/calls.log"; cp "$H/root$G/.env" "$tmp/env.before"
  prun "$P0" --registry registry.example --manifest "file://$rel/${bad%%|*}.json"
  check "default --registry, manifest ${bad%%|*}: exit 1, saying so, nothing pinned or pulled" \
    '[ "$code" = 1 ] && grep -qF "${bad#*|}" <<< "$out" && [ "$(pulls)" = 0 ] && cmp -s "$tmp/env.before" "$H/root$G/.env"'
done

host proj-registry-statement debian 13 amd64; : > "$H/stub/images.tsv"; regs; prun "$PE" --registry registry.example --manifest "file://$rel/pr3s/release.json"
check "a tree with no release key, and a release whose release-keys/ beside its manifest adds the key that signed it: installed" \
  '[ "$code" = 0 ] && [ "$(tv)" = 1 ] && grep -q "signed by the trusted project release key $(ks_fp p3)" <<< "$out" && [ "$(pulls)" = 1 ]'
host proj-registry-none debian 13 amd64; : > "$H/stub/images.tsv"; prun "$PE" --registry registry.example --manifest "file://$rel/rel-p2.json"
check "a tree with no release key and no statement beside the manifest: --registry refused before any change" \
  '[ "$code" = 3 ] && grep -q "no release key is trusted to check the release manifest.s signature" <<< "$out" && [ ! -e "$H/root/opt" ]'

host proj-registry-owner debian 13 amd64; : > "$H/stub/images.tsv"; regs; prun "$P0" --registry registry.example --manifest "file://$rel/ok.json" --release-key "$keys/k1.pub.pem"
check "--registry --release-key: the owner key checks the release, the project's trust set is not installed" \
  '[ "$code" = 0 ] && grep -q "release manifest is signed by the trusted key $(fp "$keys/k1.pub.pem")" <<< "$out" && [ ! -e "$H/root$G/trust" ]'
: > "$H/stub/calls.log"; prun "$P0" --registry registry.example --manifest "file://$rel/rel-p2.json"
check "and a re-run without it: the owner key wins, a project-signed release is refused" \
  '[ "$code" = 1 ] && grep -q "does not verify with the trusted key" <<< "$out" && [ "$(pulls)" = 0 ]'

host proj-no-bundle debian 13 arm64; prun "$P0"
check "images built on the host: nothing to check, the trust set installed all the same" \
  '[ "$code" = 0 ] && [ "$(tv)" = 0 ] && grep -q "project release key: $(ks_fp p1)" <<< "$out"'

# ------------------------------------------------------------------ the root keys

# A first install by default needs keys/threshold (2) distinct root keys in the tree's keys/root/:
# without them every key statement is refused, and the first one published would strand the
# gateway. RT0 holds release keys and no root key, RT1 one, RTD one key under two names, RT2 two.
RT0="$tmp/rtree0"; tree "$RT0" --release p1 p2
RT1="$tmp/rtree1"; tree "$RT1" --release p1 p2 --root r1
RTD="$tmp/rtree-dup"; tree "$RTD" --release p1 p2 --root r1; cp "$RTD/keys/root/r1.pub.pem" "$RTD/keys/root/r1-again.pub.pem"
RT2="$tmp/rtree2"; tree "$RT2" --release p1 p2 --root r1 r2

host roots-none debian 13 arm64; loads; prun "$RT0"
check "default, a tree with no root key: refused before any change, naming the root keys and both ways round" \
  '[ "$code" = 3 ] && grep -qF "deploy/keys/root/ holds 0 valid root key(s)" <<< "$out" && grep -qF "asks for 2" <<< "$out" &&
   grep -q -- "--release-key PEM" <<< "$out" && grep -q -- "--unsigned" <<< "$out" && changed_nothing'
prun "$RT0" --bundle "$tmp/pb2"
check "the same with a bundle a project release key signed: refused before any change" '[ "$code" = 3 ] && changed_nothing'
host roots-one debian 13 arm64; prun "$RT1"
check "a tree with one root key, below the threshold of 2: refused before any change" \
  '[ "$code" = 3 ] && grep -qF "holds 1 valid root key(s)" <<< "$out" && changed_nothing'
host roots-dup debian 13 arm64; prun "$RTD"
check "one root key under two names counts once: refused before any change" \
  '[ "$code" = 3 ] && grep -qF "holds 1 valid root key(s)" <<< "$out" && changed_nothing'
host roots-two debian 13 arm64; loads; prun "$RT2" --bundle "$tmp/pb2"
check "a tree with as many root keys as the threshold: installed, both roots in the trust set" \
  '[ "$code" = 0 ] && [ "$(tv)" = 0 ] && [ -f "$H/root$G/trust/root/r1.pub.pem" ] && [ -f "$H/root$G/trust/root/r2.pub.pem" ]'

host roots-owner debian 13 arm64; loads; prun "$RT0" --bundle "$tmp/b1" --release-key "$keys/k1.pub.pem"
check "--release-key from a tree with no root key: installed, the owner key only" \
  '[ "$code" = 0 ] && [ ! -e "$H/root$G/trust" ] && [ "$(fp "$H/root$G/release-key.pub.pem")" = "$(fp "$keys/k1.pub.pem")" ]'
prun "$RT0" --bundle "$tmp/b1"
check "and a re-run without it: the owner key is kept, not refused" '[ "$code" = 0 ] && grep -q "owner key is kept" <<< "$out"'
host roots-unsigned debian 13 arm64; loads; prun "$RT0" --unsigned --bundle "$tmp/unsigned"
check "--unsigned from a tree with no root key: installed, no key trusted" \
  '[ "$code" = 0 ] && grep -q "WARNING: --unsigned: this gateway trusts no release key" <<< "$out" && [ ! -e "$H/root$G/trust" ]'

host roots-repair debian 13 arm64; loads; prun "$P0" --bundle "$tmp/pb2"
: > "$H/stub/calls.log"; prun "$RT0" --bundle "$tmp/pb2"
check "a repair run from a tree with no root key, on a gateway with a trust set: not refused, the set kept" \
  '[ "$code" = 0 ] && grep -qF "the trust set in $G/trust kept" <<< "$out" && [ -f "$H/root$G/trust/root/r3.pub.pem" ]'
mv "$H/root$G/trust" "$H/root$G/trust.old.999999"
prun "$RT0" --bundle "$tmp/pb2"
check "a trust set an interrupted key update left aside: not refused, the set put back" \
  '[ "$code" = 0 ] && [ -f "$H/root$G/trust/root/r3.pub.pem" ] && [ ! -e "$H/root$G/trust.old.999999" ]'
mv "$H/root$G/trust" "$H/root$G/trust.old.$$"
prun "$RT0" --bundle "$tmp/pb2"
check "one a live run holds aside: the tree's root-less set is still never written" \
  '[ "$code" = 1 ] && grep -qF "a trust set without them would refuse every key statement" <<< "$out" && [ ! -e "$H/root$G/trust" ] &&
   [ -z "$(ls -d "$H/root$G"/trust.new.* 2> /dev/null)" ]'

# ------------------------------------------------------------------ usage

host usage debian 13 arm64
for args in "--bundle a --registry b" "--manifest file:///r.json" "--bundle a --manifest file:///r.json" "--radio lora" \
  "--frobnicate" "--bundle" "--release-key" "--release-key $keys/k1.pub.pem --unsigned" "--unsigned --release-key $keys/k1.pub.pem"; do
  # shellcheck disable=SC2086
  run $args
  check "usage error: $args" '[ "$code" = 2 ] && changed_nothing'
done

echo "test_install: $fails failed"
[ "$fails" -eq 0 ]
