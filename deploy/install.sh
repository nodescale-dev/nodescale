#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# install.sh — turn a stock Raspberry Pi OS (64-bit) or Debian 13 host into a running gateway.
#
#   sudo deploy/install.sh [--bundle DIR | --registry REGISTRY --manifest URL]
#                          [--radio wisun|thread|zigbee] [--release-key PEM | --unsigned]
#                          [--ntp "SERVER ..."]
#
#   --bundle DIR      take the images from a release bundle (build-images.sh --bundle): DIR's
#                     images.tar is loaded, with no registry and no network
#   --registry R --manifest URL
#                     pull the release the manifest at URL names (https:// or file://; the
#                     gateway-release/1 manifest build-images.sh --push --manifest writes)
#                     from registry R (REGISTRY in .env). The manifest must be signed (URL.sig,
#                     from sign-release) by a trusted release key, as a bundle must: the
#                     owner key, else a release key of the gateway's trust set (the key
#                     statements in release-keys/ beside URL are applied first). With no key
#                     trusted it is refused before any change, unless --unsigned. Each image is
#                     pinned in .env by the digest the manifest gives (<SVC>_IMAGE) and pulled
#                     by it.
#                     With neither --bundle nor --registry, the images built on this host by
#                     build-images.sh (localhost/...) are run.
#   --radio wisun|thread|zigbee
#                     run a border router for a radio: wisun runs the radio profile (wisun-br and
#                     tftpd-hpa) with wsbrd's config, and a network name and credentials (a
#                     site CA, wsbrd/site-ca.sh) of this gateway's own; thread the openthread
#                     overlay with a network name and a random network key of its own. A name,
#                     key or credential already set is kept; the nodes need the same. zigbee
#                     runs the zigbee overlay (Zigbee2MQTT and its broker, pulled from Docker
#                     Hub) on a coordinator at ZIGBEE_SERIAL_PORT, which must be there, with a
#                     radio file saying the 2.4 GHz radio runs Zigbee and a random password of
#                     its own for each of the broker's two users; Zigbee2MQTT makes the
#                     network's key itself.
#                     Without it the gateway runs the reference application's mock fleet, and a
#                     radio set up before is left as it is. The border routers' images come from
#                     build-images.sh --border-routers.
#   --release-key PEM trust PEM, an ECDSA P-256 public key of your own, as the only key releases
#                     are signed with (`nodescale-gateway update trust`, the owner key); another
#                     key given later replaces it. A bundle or a --registry release must be
#                     signed by it. It is the
#                     release.pub.pem `firmware/python/tools/sign.py genkey` writes (README.md,
#                     "Install with install.sh, and the release key"). The project's keys are
#                     then not trusted, and a key already trusted this way is kept on a re-run.
#   --unsigned        trust no key: a bundle, or a --registry release's manifest, is installed
#                     with its signature unchecked (a --registry release is still pinned and
#                     pulled by the manifest's digests), and every update is refused until a key
#                     is trusted. It says so, loudly. A trust set or key already on the gateway
#                     is kept.
#
# By default (neither option) the gateway trusts the project's keys: on the first run, the trust
# set in this tree's keys/ folder is copied to /opt/nodescale/trust (a re-run keeps the one there,
# so it never moves back), then the key statements in keys/statements/, and in the bundle's
# release-keys/ or the release-keys/ beside the --manifest URL, are applied (`nodescale-gateway
# update keys`). It prints every project release key's fingerprint, to compare with SECURITY.md.
# A bundle or a --registry release must be signed by one of them. With no project release key
# to trust (the gateway's trust set, or on a first install this tree's keys/, holds none, and no
# key statement adds one), either install is refused before any change: pass --release-key with
# your own key, or --unsigned. A first install by default also needs this tree's keys/root/ to
# hold at least keys/threshold root keys: a trust set without them refuses every key statement, so
# the first one the project published would leave the gateway refusing every update until it was
# fixed by hand. With fewer, it is refused before any change, naming the same two ways round it.
#   --ntp SERVERS     the time servers systemd-timesyncd asks (default: the distribution's)
#
# The host steps, in order: the packages the gateway's tools need, nftables among them (and,
# on the first run, the host's pending upgrades); Docker Engine with its compose plugin, from Docker's apt repository;
# Docker's default log driver set to journald; log2ram, so /var/log lives in RAM, with a unit
# that retries it until it starts; journald in RAM only; rsyslog masked, so nothing writes the
# log twice to flash; the hardware watchdog fed by systemd (RuntimeWatchdogSec=14), where the
# host has one; and the host clock kept by systemd-timesyncd.
#
# Then the gateway: compose.yml and .env in /opt/nodescale (an existing .env is the owner's and is
# only ever edited, line by line, for the settings these options name), the data folders the
# compose volumes bind, `nodescale-gateway` in /usr/local/bin with its update units, the host
# rule that lets TFTP requests in from the mesh only (host/nodescale-tftp-mesh-only, run at every
# boot before Docker by nodescale-tftp-mesh-only.service), the trusted release keys, the images, and `docker compose up -d`; it waits for /api/health through caddy and
# prints the console's addresses.
#
# Each step checks before it changes anything and says what it did, so a second run changes
# nothing and is the way to repair a host. Nothing here names a hosted service: the images come
# from the bundle or the registry given, and the host talks to no project server.
#
# Exit codes: 0 installed (or nothing to do), 1 a step failed, 2 a usage error, 3 refused
# before any change (an unsupported host, not root, a first install from a tree without the
# project's root keys, a bundle or release no trusted key could check).
#
# Test seam: NODESCALE_TEST_ROOT=<dir> puts every host path under <dir> and skips the root
# check; tests/test_install.sh runs the script that way against stub commands.
set -uo pipefail

PROG=install.sh
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R="${NODESCALE_TEST_ROOT:-}"
SUPPORTED_HOSTS="$HERE/host/supported-hosts.txt"

BUNDLE="" REGISTRY="" MANIFEST_URL="" RADIO="" RELEASE_KEY="" UNSIGNED=0 NTP=""
DIR=/opt/nodescale GW=/usr/local/bin/nodescale-gateway
HEALTH_TIMEOUT_S="${INSTALL_HEALTH_TIMEOUT_S:-300}" POLL_S="${INSTALL_POLL_S:-3}"
CHANGES=0

usage() { sed -n '2,/^set -uo/{/^set -uo/d;s/^# \{0,1\}//;p;}' "$0" >&2; exit 2; }
say() { echo "$PROG: $*"; }
refuse() { echo "$PROG: refused: $*" >&2; exit 3; }
fail() { echo "$PROG: failed: $*" >&2; exit 1; }

parse_args() {
  while [ $# -gt 0 ]; do
    case "$1" in
      --bundle) [ $# -ge 2 ] || usage; BUNDLE="$2"; shift 2 ;;
      --registry) [ $# -ge 2 ] || usage; REGISTRY="$2"; shift 2 ;;
      --manifest) [ $# -ge 2 ] || usage; MANIFEST_URL="$2"; shift 2 ;;
      --radio) [ $# -ge 2 ] || usage; RADIO="$2"; shift 2 ;;
      --release-key) [ $# -ge 2 ] || usage; RELEASE_KEY="$2"; shift 2 ;;
      --unsigned) UNSIGNED=1; shift ;;
      --ntp) [ $# -ge 2 ] || usage; NTP="$2"; shift 2 ;;
      -h | --help) usage ;;
      *) echo "$PROG: unknown argument: $1" >&2; usage ;;
    esac
  done
  [ -n "$BUNDLE" ] && [ -n "$REGISTRY" ] && { echo "$PROG: give --bundle or --registry, not both" >&2; exit 2; }
  [ -z "$MANIFEST_URL" ] || [ -n "$REGISTRY" ] || { echo "$PROG: --manifest goes with --registry" >&2; exit 2; }
  case "$RADIO" in "" | wisun | thread | zigbee) ;; *) echo "$PROG: --radio is wisun, thread or zigbee" >&2; exit 2 ;; esac
  [ -n "$RELEASE_KEY" ] && [ "$UNSIGNED" = 1 ] && { echo "$PROG: give --release-key or --unsigned, not both" >&2; exit 2; }
  return 0
}

# ------------------------------------------------------------------ preflight

# The host as supported-hosts.txt names it: "<ID> <VERSION_ID> <arch>".
host_triple() {
  local id version arch
  id="$(os_value ID)"; version="$(os_value VERSION_ID)"
  arch="$(dpkg --print-architecture 2> /dev/null || echo unknown)"
  echo "${id:-unknown} ${version:-unknown} $arch"
}

supported_name() { # the name supported-hosts.txt gives "<ID> <VERSION_ID> <arch>", or nothing
  awk -v id="$1" -v v="$2" -v a="$3" '!/^#/ && NF >= 3 && $1 == id && $2 == v && $3 == a {
    $1 = $2 = $3 = ""; sub(/^ +/, ""); print; exit }' "$SUPPORTED_HOSTS"
}

# key_could_check: whether a trusted key could check a bundle or a --registry release once the
# trust step has run: an owner key, a release key in the gateway's trust set or this tree's, or a
# key statement to apply (in this tree, the bundle's release-keys/, or release-keys/ beside the
# manifest's URL). verify_release makes the real check.
key_could_check() {
  local v=0 f
  [ -f "$R$DIR/release-key.pub.pem" ] && return 0
  if [ -d "$R$DIR/trust" ]; then
    for f in "$R$DIR"/trust/release/*.pub.pem; do [ -f "$f" ] && return 0; done
    v="$(head -n 1 "$R$DIR/trust/version" 2> /dev/null)"
    [[ "$v" =~ ^[0-9]+$ ]] || v=0
  else
    for f in "$HERE"/keys/release/*.pub.pem; do [ -f "$f" ] && return 0; done
  fi
  [ -f "$HERE/keys/statements/$((v + 1)).json" ] && return 0
  if [ -n "$BUNDLE" ]; then
    [ -f "$BUNDLE/release-keys/$((v + 1)).json" ]
  elif [ -n "$MANIFEST_URL" ]; then
    curl -fsS --max-time 60 --proto '=https,file' --proto-redir '=https' -o /dev/null \
      "${MANIFEST_URL%/*}/release-keys/$((v + 1)).json" 2> /dev/null
  else
    return 1
  fi
}

# trust_on_gateway: the gateway already has a trust set (or an owner key), which install.sh keeps:
# /opt/nodescale/trust, the one an interrupted key update left aside (nodescale-gateway puts it
# back), or release-key.pub.pem.
trust_on_gateway() {
  local d
  [ -d "$R$DIR/trust" ] || [ -f "$R$DIR/release-key.pub.pem" ] && return 0
  for d in "$R$DIR"/trust.new.* "$R$DIR"/trust.old.*; do
    [ -f "$d/threshold" ] && [ -f "$d/version" ] && return 0
  done
  return 1
}

# tree_roots_enough: this tree's keys/root/ holds at least keys/threshold distinct root keys,
# each one fingerprint() reads. Sets ROOTS_HELD and ROOTS_NEED. A key statement needs that many
# root signatures, so a trust set with fewer would refuse every one.
ROOTS_HELD=0 ROOTS_NEED=""
tree_roots_enough() {
  local f fp seen=" "
  ROOTS_HELD=0
  ROOTS_NEED="$(head -n 1 "$HERE/keys/threshold" 2> /dev/null | tr -d '[:space:]')"
  for f in "$HERE"/keys/root/*.pub.pem; do
    if [ ! -f "$f" ] || grep -q "PRIVATE KEY" "$f" || ! fp="$(fingerprint "$f")"; then continue; fi
    [[ "$seen" == *" $fp "* ]] || { seen="$seen$fp "; ROOTS_HELD=$((ROOTS_HELD + 1)); }
  done
  [[ "$ROOTS_NEED" =~ ^[1-9][0-9]*$ ]] || { ROOTS_NEED="a positive number (it holds '${ROOTS_NEED}')"; return 1; }
  [ "$ROOTS_HELD" -ge "$ROOTS_NEED" ]
}

preflight() {
  if [ -z "$R" ] && [ "$(id -u)" != 0 ]; then refuse "run it as root (sudo $0 ...)"; fi
  local triple name
  triple="$(host_triple)"
  # shellcheck disable=SC2086
  name="$(supported_name $triple)"
  if [ -z "$name" ]; then
    {
      echo "$PROG: refused: this host is $triple (os-release ID, VERSION_ID, architecture)."
      echo "  install.sh installs on:"
      awk '!/^#/ && NF >= 3 { printf "    %s %s %s  ", $1, $2, $3; $1 = $2 = $3 = ""; sub(/^ +/, ""); print }' "$SUPPORTED_HOSTS"
    } >&2
    exit 3
  fi
  [ -d "$R/run/systemd/system" ] || refuse "systemd is not running here; the gateway's services and its watchdog need it"
  if [ -z "$RELEASE_KEY" ] && [ "$UNSIGNED" = 0 ] && ! trust_on_gateway && ! tree_roots_enough; then
    {
      echo "$PROG: refused: this tree's deploy/keys/root/ holds $ROOTS_HELD valid root key(s), and its"
      echo "  keys/threshold asks for $ROOTS_NEED. The project's trust set needs them: without them the gateway"
      echo "  refuses every key statement, so the first one the project publishes beside a release would"
      echo "  leave it refusing every update until it is fixed by hand. Either:"
      echo "    install from a tree whose deploy/keys/root/ holds the project's root keys (SECURITY.md lists them)"
      echo "    --release-key PEM  trust a key of your own instead, and sign what you install with it"
      echo "                       (README.md, \"Install with install.sh, and the release key\")"
      echo "    --unsigned         trust no key; every update is then refused until a key is trusted"
    } >&2
    exit 3
  fi
  if [ -n "$BUNDLE" ]; then
    [ -f "$BUNDLE/manifest.json" ] && [ -f "$BUNDLE/images.tar" ] || refuse "$BUNDLE holds no manifest.json and images.tar (build-images.sh --bundle writes them)"
  elif [ -z "$REGISTRY" ]; then
    local image
    for image in localhost/gateway-server:latest localhost/caddy:latest; do
      docker image inspect "$image" > /dev/null 2>&1 || refuse "no $image here: give --bundle DIR, or --registry REGISTRY --manifest URL"
    done
  fi
  if [ -n "$RELEASE_KEY" ]; then
    [ -f "$RELEASE_KEY" ] || refuse "no release key at $RELEASE_KEY"
    ! grep -q "PRIVATE KEY" "$RELEASE_KEY" || refuse "$RELEASE_KEY holds a private key: give the public half (<key>.pub.pem)"
    if ! { [ "$(grep -c -e '-----BEGIN ' "$RELEASE_KEY")" = 1 ] && fingerprint "$RELEASE_KEY" > /dev/null; }; then
      refuse "--release-key $RELEASE_KEY is $NOT_UNCOMPRESSED"
    fi
  fi
  if [ -n "$REGISTRY" ]; then
    # A pull is checked as `nodescale-gateway update` checks one: only what the release's
    # manifest names, by digest, and that manifest signed by a trusted key unless --unsigned.
    [ -n "$MANIFEST_URL" ] ||
      refuse "--registry needs the release's signed manifest: give --manifest URL (build-images.sh --push --manifest writes it, sign-release its URL.sig)"
    case "$MANIFEST_URL" in https://* | file://*) ;; *) refuse "the manifest URL must be https:// or file://: $MANIFEST_URL" ;; esac
  fi
  if { [ -n "$BUNDLE" ] || [ -n "$REGISTRY" ]; } && [ -z "$RELEASE_KEY" ] && [ "$UNSIGNED" = 0 ] && ! key_could_check; then
    local what="the bundle's" how="sign the bundle"
    [ -z "$REGISTRY" ] || what="the release manifest's" how="sign the manifest"
    {
      echo "$PROG: refused: no release key is trusted to check $what signature: the gateway's"
      echo "  trust set (on a first install, this tree's deploy/keys/) holds no project release key,"
      echo "  and no key statement adds one. Either:"
      echo "    --release-key PEM  $how with a key of your own (deploy/sign-release) and"
      echo "                       give its public half (README.md, \"Install with install.sh, and the release key\")"
      echo "    --unsigned         install it unchecked; every update is then refused until a key is trusted"
    } >&2
    exit 3
  fi
  say "host: $name"
}

# ------------------------------------------------------------------ helpers for the steps

changed() { CHANGES=$((CHANGES + 1)); say "  changed: $*"; }
ok() { say "  ok: $*"; }
installed() { dpkg -s "$1" > /dev/null 2>&1; }
apt_install() { DEBIAN_FRONTEND=noninteractive apt-get install -y -q "$@" || fail "apt-get install $*"; }
os_value() { [ -r "$R/etc/os-release" ] && sed -n "s/^$1=//p" "$R/etc/os-release" | head -n 1 | tr -d "\"'"; }

# put_file <path> <mode>: the file's content from stdin; written only when it differs. Returns 0
# when it wrote, 1 when the file was already so.
put_file() {
  local path="$R$1" mode="$2" new
  new="$(mktemp)"; cat > "$new"
  if [ -f "$path" ] && cmp -s "$new" "$path"; then rm -f "$new"; return 1; fi
  mkdir -p "$(dirname "$path")"
  install -m "$mode" "$new" "$path" || fail "write $1"
  rm -f "$new"; changed "$1"; return 0
}

unit_enabled() { [ "$(systemctl is-enabled "$1" 2> /dev/null)" = "${2:-enabled}" ]; }

# scratch: SCRATCH_DIR, a new temporary folder, removed when install.sh exits, however it exits.
# Called directly, never in $(...), whose subshell would keep the folder from the list.
SCRATCH=() SCRATCH_DIR=""
scratch() { SCRATCH_DIR="$(mktemp -d)" || fail "mktemp -d"; SCRATCH+=("$SCRATCH_DIR"); }
trap 'rm -rf ${SCRATCH[@]+"${SCRATCH[@]}"}' EXIT

# The package-signing keys of the two apt repositories install.sh adds, each pinned to its
# primary key's fingerprint. Docker's is the one Docker's install guide for Debian gives. log2ram's
# is the key its author serves at https://azlux.fr/repo.gpg, the URL log2ram's README names
# ("Azlux <github@azlux.fr>"); its author publishes no fingerprint to check it against. When
# either key is replaced, check the new fingerprint at its source and change the pin here.
DOCKER_APT_FPR=9DC858229FC7DD38854AE2D88D81803C0EBFCD88
AZLUX_APT_FPR=98B824A5FA7D3A10FDB225B7CA548A0A0312D8E6

# fetch_apt_key <url> <keyring> <fingerprint> <who> [dearmor]: the key at <url> written to
# <keyring>, only when it holds exactly one primary key and that key has <fingerprint>. With
# dearmor, an ASCII-armoured key is written as the binary keyring apt reads.
fetch_apt_key() {
  local url="$1" key="$2" want="$3" who="$4" tmp got
  scratch; tmp="$SCRATCH_DIR"
  curl -fsSL "$url" -o "$tmp/key" || fail "cannot fetch the apt key at $url"
  got="$(gpg --homedir "$tmp" --batch --show-keys --with-colons "$tmp/key" 2> /dev/null |
    awk -F: '$1 == "pub" { p = 1; next } $1 == "fpr" && p { print $10; p = 0 }')"
  [ "$got" = "$want" ] ||
    fail "the apt key at $url is not the one install.sh pins for $who ($want) but ${got:-nothing gpg can read}, so it is not trusted. If $who has replaced the key, check the new fingerprint at its source and change the pin in install.sh"
  mkdir -p "$(dirname "$R$key")"
  if [ "${5:-}" = dearmor ]; then
    gpg --homedir "$tmp" --batch --dearmor --yes -o "$R$key" "$tmp/key" || fail "gpg --dearmor the apt key at $url"
  else
    cp "$tmp/key" "$R$key" || fail "write $key"
  fi
  chmod a+r "$R$key"; changed "$key (fingerprint $want)"
}

# ------------------------------------------------------------------ host steps

step_packages() {
  say "packages"
  local need=() p
  for p in ca-certificates curl gnupg jq nftables openssl systemd-timesyncd; do installed "$p" || need+=("$p"); done
  if [ ! -e "$R/var/lib/nodescale/host-upgraded" ]; then
    # The first run brings the host up to date, as a fresh image needs; a re-run leaves upgrades
    # to the owner.
    apt-get update -q || fail "apt-get update"
    DEBIAN_FRONTEND=noninteractive apt-get full-upgrade -y -q || fail "apt-get full-upgrade"
    mkdir -p "$R/var/lib/nodescale" && date -u +%Y-%m-%dT%H:%M:%SZ > "$R/var/lib/nodescale/host-upgraded"
    changed "the host's packages upgraded"
  elif [ ${#need[@]} -gt 0 ]; then
    apt-get update -q || fail "apt-get update"
  fi
  if [ ${#need[@]} -gt 0 ]; then apt_install "${need[@]}"; changed "installed ${need[*]}"; else ok "ca-certificates curl gnupg jq nftables openssl systemd-timesyncd"; fi
}

step_docker() {
  say "Docker Engine"
  local p need=()
  for p in docker-ce docker-ce-cli containerd.io docker-compose-plugin; do installed "$p" || need+=("$p"); done
  if [ ${#need[@]} -eq 0 ]; then ok "docker-ce, its CLI, containerd and the compose plugin"; else
    # Raspberry Pi OS (64-bit) identifies as debian, and Docker's debian repository carries
    # arm64 and trixie.
    local key=/etc/apt/keyrings/docker.gpg codename arch
    codename="$(os_value VERSION_CODENAME)"; arch="$(dpkg --print-architecture)"
    [ -n "$codename" ] || fail "no VERSION_CODENAME in /etc/os-release"
    [ -s "$R$key" ] || fetch_apt_key https://download.docker.com/linux/debian/gpg "$key" "$DOCKER_APT_FPR" Docker dearmor
    echo "deb [arch=$arch signed-by=$key] https://download.docker.com/linux/debian $codename stable" |
      put_file /etc/apt/sources.list.d/docker.list 644
    apt-get update -q || fail "apt-get update"
    apt_install "${need[@]}"; changed "installed ${need[*]}"
  fi
  # Every container's output goes to journald, so it lands in the RAM journal with the host's.
  local daemon=/etc/docker/daemon.json
  if [ -f "$R$daemon" ] && ! grep -q '"log-driver": *"journald"' "$R$daemon"; then
    say "  left as it is: $daemon is the owner's (its log driver is not journald)"
  elif printf '{\n  "log-driver": "journald",\n  "log-opts": {\n    "tag": "{{.Name}}"\n  }\n}\n' | put_file "$daemon" 644; then
    systemctl restart docker || fail "restart docker"
  else ok "$daemon"; fi
  if unit_enabled docker; then ok "docker.service enabled"; else systemctl enable --now docker || fail "enable docker"; changed "docker.service enabled"; fi
}

step_log2ram() {
  say "log2ram"
  if installed log2ram; then ok "log2ram"; else
    # log2ram is not in Debian's archive; its author's repository carries it.
    local key=/usr/share/keyrings/azlux-archive-keyring.gpg
    [ -s "$R$key" ] || fetch_apt_key https://azlux.fr/repo.gpg "$key" "$AZLUX_APT_FPR" "log2ram's author"
    echo "deb [signed-by=$key] http://packages.azlux.fr/debian/ $(os_value VERSION_CODENAME) main" |
      put_file /etc/apt/sources.list.d/azlux.list 644
    apt-get update -q || fail "apt-get update"
    apt_install log2ram; changed "installed log2ram"
  fi
  # log2ram is a oneshot that fails, once and for good, when /var/log has outgrown its RAM
  # disk; this retries it every 30 s instead. The retry unit has no default dependencies: with
  # them, each OnFailure transaction pulled sysinit.target in again and re-queued log2ram.
  local reload=0
  printf '[Unit]\nStartLimitIntervalSec=0\nOnFailure=log2ram-retry.service\n' |
    put_file /etc/systemd/system/log2ram.service.d/override.conf 644 && reload=1
  put_file /etc/systemd/system/log2ram-retry.service 644 << 'UNIT' && reload=1
[Unit]
Description=Retry log2ram until it starts
DefaultDependencies=no
Conflicts=shutdown.target
Before=shutdown.target
StartLimitIntervalSec=0

[Service]
Type=oneshot
TimeoutStartSec=infinity
ExecStart=/bin/sh -c 'sleep 30; while ! systemctl restart log2ram.service; do sleep 30; done'
UNIT
  if [ "$reload" = 1 ]; then systemctl daemon-reload; else ok "log2ram's retry unit"; fi
}

step_journald() {
  say "journald in RAM"
  # Rate limits are per unit, and every container's output arrives through docker.service, so
  # one container's burst would drop the others' lines; the ceiling only stops a crash loop.
  if put_file /etc/systemd/journald.conf.d/volatile.conf 644 << 'CONF'
[Journal]
Storage=volatile
RuntimeMaxUse=128M
ForwardToSyslog=no
RateLimitIntervalSec=30s
RateLimitBurst=20000
CONF
  then systemctl restart systemd-journald || true; else ok "journald.conf.d/volatile.conf"; fi
  if ! installed rsyslog || unit_enabled rsyslog masked; then ok "rsyslog absent or masked"; else
    # rsyslog writes the whole journal again to /var/log on flash. Its old files go too, since
    # log2ram cannot start while /var/log is larger than its RAM disk.
    systemctl disable --now rsyslog > /dev/null 2>&1 || true
    systemctl mask rsyslog || fail "mask rsyslog"
    local base f
    for base in syslog daemon.log user.log kern.log messages debug auth.log mail.info mail.warn mail.err mail.log; do
      for f in "$R/var/log/$base" "$R/var/log/$base".*; do
        [ -f "$f" ] || continue
        case "$f" in *.[0-9] | *.[0-9][0-9] | *.gz) rm -f "$f" ;; *) : > "$f" ;; esac
      done
    done
    changed "rsyslog masked, its files in /var/log cleared"
  fi
}

step_watchdog() {
  say "hardware watchdog"
  if [ ! -e "$R/dev/watchdog" ]; then ok "this host has no hardware watchdog (/dev/watchdog); skipped"; return; fi
  # systemd feeds the watchdog every half period; if systemd itself wedges, the board resets.
  # 14 s stays under the Raspberry Pi's 15 s maximum. Named 90- to sort after Raspberry Pi
  # OS's own 40-rpi-enable-watchdog.conf, since the last drop-in wins.
  if printf '[Manager]\nRuntimeWatchdogSec=14\n' | put_file /etc/systemd/system.conf.d/90-hardware-watchdog.conf 644; then
    systemctl daemon-reexec || fail "systemctl daemon-reexec"
  else ok "RuntimeWatchdogSec=14"; fi
}

step_time() {
  say "host clock"
  if [ -n "$NTP" ]; then
    printf '[Time]\nNTP=%s\n' "$NTP" | put_file /etc/systemd/timesyncd.conf.d/nodescale.conf 644 &&
      { systemctl restart systemd-timesyncd || true; }
  elif [ -e "$R/etc/systemd/timesyncd.conf.d/nodescale.conf" ]; then
    rm -f "$R/etc/systemd/timesyncd.conf.d/nodescale.conf"; changed "the time servers back to the distribution's"
    systemctl restart systemd-timesyncd || true
  fi
  if unit_enabled systemd-timesyncd; then ok "systemd-timesyncd enabled"; else
    systemctl enable --now systemd-timesyncd || fail "enable systemd-timesyncd"; changed "systemd-timesyncd enabled"
  fi
}

# ------------------------------------------------------------------ the gateway

compose() { (cd "$R$DIR" && docker compose --ansi never --project-directory "$R$DIR" "$@"); }
# fingerprint <public-key.pem>: the SHA-256 of the key's DER SubjectPublicKeyInfo, as
# nodescale-gateway's key_fingerprint has it: only for a P-256 key whose PEM holds the 91 bytes of
# the uncompressed point (OpenSSL keeps a compressed one compressed, a second fingerprint for the
# same key); prints nothing and fails for any other key.
fingerprint() {
  local der written
  der="$(openssl pkey -pubin -in "$1" -outform DER 2> /dev/null | od -An -v -tx1 | tr -d ' \n')"
  written="$(sed -n '/-----BEGIN PUBLIC KEY-----/,/-----END PUBLIC KEY-----/{/-----/d;p;}' "$1" 2> /dev/null |
    tr -d ' \t\r\n' | openssl base64 -d -A 2> /dev/null | od -An -v -tx1 | tr -d ' \n')"
  [ "${#der}" = 182 ] && [ "${der:0:54}" = 3059301306072a8648ce3d020106082a8648ce3d03010703420004 ] &&
    [ "$written" = "$der" ] || return 1
  openssl pkey -pubin -in "$1" -outform DER 2> /dev/null | openssl dgst -sha256 -r | cut -d' ' -f1
}
NOT_UNCOMPRESSED="not an uncompressed ECDSA P-256 public key in PEM (its DER SubjectPublicKeyInfo must be the 91 bytes of the uncompressed point; 'openssl ec -pubin -in KEY -conv_form uncompressed' writes the same key uncompressed)"

# env_set <KEY> <value> [secret]: the .env line KEY=value, edited or added only when it differs.
# Returns 0 when it changed .env. With "secret" the value is not printed.
env_set() {
  local f="$R$DIR/.env" tmp
  if grep -q "^$1=" "$f"; then
    [ "$(sed -n "s/^$1=//p" "$f" | head -n 1)" = "$2" ] && return 1
    tmp="$(mktemp)"
    awk -v k="$1" -v v="$2" 'index($0, k "=") == 1 && !done { print k "=" v; done = 1; next } { print }' "$f" > "$tmp"
    cat "$tmp" > "$f"; rm -f "$tmp"   # in place, keeping the file's mode
  else
    echo "$1=$2" >> "$f"
  fi
  if [ "${3:-}" = secret ]; then changed ".env: $1 (set)"; else changed ".env: $1=$2"; fi
}

step_files() {
  say "the gateway's files"
  mkdir -p "$R$DIR/wsbrd/config" "$R$DIR/wsbrd/storage" "$R$DIR/wsbrd/backup"
  put_file "$DIR/compose.yml" 644 < "$HERE/compose.yml" || ok "$DIR/compose.yml"
  # docker-proxy's allow-list, which compose.yml mounts. Without it Docker would make an empty
  # folder in its place, and the proxy would not start.
  put_file "$DIR/proxy/haproxy.cfg" 644 < "$HERE/proxy/haproxy.cfg" || ok "$DIR/proxy/haproxy.cfg"
  if [ -f "$R$DIR/.env" ]; then ok "$DIR/.env kept"; else
    install -m 640 "$HERE/.env.example" "$R$DIR/.env" || fail "write $DIR/.env"; changed "$DIR/.env"
  fi
  # The names the agent host serves /mcp by (agent/compose.agent.yml), beside loopback names and
  # IP addresses: this host's name and its .local name. A request by any other name is refused,
  # so a page on another site cannot rebind its own name to this gateway and reach /mcp.
  local name
  name="$(host_name)"
  if [ -n "$name" ] && [ -z "$(env_get AGENT_HOST_ALLOWED_HOSTS)" ]; then
    env_set AGENT_HOST_ALLOWED_HOSTS "$name,$name.local"
  fi
  # The folders compose.yml's volumes bind. gateway-server runs as uid 1000.
  local d
  for d in /var/lib/iot-gateway/data /var/log/iot-gateway /srv/tftp; do
    if [ -d "$R$d" ]; then ok "$d"; else mkdir -p "$R$d" || fail "mkdir $d"; changed "$d"; fi
    if [ -z "$R" ] && [ "$(stat -c %u:%g "$d")" != 1000:1000 ]; then chown 1000:1000 "$d" || fail "chown $d"; changed "$d owned by 1000:1000"; fi
  done
}

step_command() {
  say "nodescale-gateway and its update units"
  put_file "$GW" 755 < "$HERE/host/nodescale-gateway" || ok "$GW"
  # nodescale-gateway radio runs it to flash the HAT's radios.
  put_file "${GW%/*}/nodescale-radio" 755 < "$HERE/host/nodescale-radio" || ok "${GW%/*}/nodescale-radio"
  local u reload=0
  for u in nodescale-update.service nodescale-update.timer nodescale-update-recover.service; do
    put_file "/etc/systemd/system/$u" 644 < "$HERE/host/systemd/$u" && reload=1
  done
  [ "$reload" = 1 ] && systemctl daemon-reload
  if [ -f "$R$DIR/update.conf" ]; then ok "$DIR/update.conf kept"; else
    install -m 644 "$HERE/host/update.conf.example" "$R$DIR/update.conf" || fail "write $DIR/update.conf"; changed "$DIR/update.conf"
  fi
  # At boot, recover finishes or rolls back an update a power cut interrupted; the timer checks
  # daily, and applies only when update.conf says so.
  if unit_enabled nodescale-update-recover.service; then ok "nodescale-update-recover.service enabled"; else
    systemctl enable nodescale-update-recover.service || fail "enable nodescale-update-recover.service"; changed "nodescale-update-recover.service enabled"
  fi
  if unit_enabled nodescale-update.timer; then ok "nodescale-update.timer enabled"; else
    systemctl enable --now nodescale-update.timer || fail "enable nodescale-update.timer"; changed "nodescale-update.timer enabled"
  fi
}

# tftpd-hpa listens on every address; this rule lets TFTP requests in from the mesh interfaces
# only (host/nodescale-tftp-mesh-only says why). Every gateway gets it, so a radio added later is
# guarded from its first start; on one without the radio it changes nothing. It is loaded before
# the stack starts, and a load that fails stops the install; tftpd-hpa refuses to start without
# it in any case.
step_tftp() {
  say "TFTP from the mesh only"
  local unit=nodescale-tftp-mesh-only.service script=/usr/local/sbin/nodescale-tftp-mesh-only load=0
  if put_file "$script" 755 < "$HERE/host/nodescale-tftp-mesh-only"; then load=1; else ok "$script"; fi
  if put_file "/etc/systemd/system/$unit" 644 < "$HERE/host/systemd/$unit"; then
    systemctl daemon-reload; load=1
  else ok "/etc/systemd/system/$unit"; fi
  if unit_enabled "$unit"; then ok "$unit enabled"; else
    systemctl enable "$unit" || fail "enable $unit"; changed "$unit enabled"; load=1
  fi
  # A rule that is gone (flushed by hand, or a load that failed at boot), or whose marker is
  # missing or records another rule, is loaded again, so a re-run repairs it.
  if [ "$load" = 0 ]; then
    if ! nft list table inet tftp_mesh_only > /dev/null 2>&1 ||
      ! "$R$script" --print 2> /dev/null | cmp -s - "$R/run/nodescale-tftp/loaded"; then
      load=1
    fi
  fi
  if [ "$load" = 1 ]; then
    systemctl restart "$unit" ||
      fail "load the TFTP rule ($unit; journalctl -u $unit): tftpd-hpa refuses to start until it loads"
    changed "TFTP answers on the mesh only"
  else ok "the TFTP rule is loaded"; fi
}

THREAD_FILE=compose.yml:openthread/compose.thread.yml
ZIGBEE_FILE=compose.yml:zigbee/compose.zigbee.yml

# host_name: this host's name, lowercased, from /etc/hostname (uname -n without one); empty when
# it is not a plain DNS name.
host_name() {
  local n=""
  if [ -f "$R/etc/hostname" ]; then n="$(head -n 1 "$R/etc/hostname")"; elif [ -z "$R" ]; then n="$(uname -n)"; fi
  n="$(printf %s "$n" | tr -d '[:space:]' | tr 'A-Z' 'a-z')"
  [[ "$n" =~ ^[a-z0-9]([a-z0-9.-]*[a-z0-9])?$ ]] && printf %s "$n"
}
env_get() { sed -n "s/^$1=//p" "$R$DIR/.env" | head -n 1; }

# The udev rule that starts zigbee2mqtt when its coordinator appears, and the unit it wants.
ZIGBEE_RULE=/etc/udev/rules.d/99-nodescale-zigbee.rules
ZIGBEE_UNIT=nodescale-zigbee-coordinator.service

# zigbee_udev_rule <port>: the rule for the coordinator at <port>, a path under /dev: by its
# kernel name, or by its link (a /dev/serial/by-id/ name) when <port> is a link udev makes.
# Fails on a path the rule could not hold as it is.
zigbee_udev_rule() {
  local name="${1#/dev/}" match
  case "$1" in /dev/?*) ;; *) return 1 ;; esac
  [[ "$name" =~ ^[A-Za-z0-9._:+-]+(/[A-Za-z0-9._:+-]+)*$ ]] || return 1
  if [ -L "$R$1" ]; then match="SYMLINK==\"$name\""; else match="KERNEL==\"$name\""; fi
  printf '# The Zigbee coordinator, ZIGBEE_SERIAL_PORT=%s: each time it appears, at boot too,\n' "$1"
  printf '# start zigbee2mqtt on it (nodescale-gateway zigbee-coordinator). Written by install.sh.\n'
  printf 'ACTION=="add", SUBSYSTEM=="tty", %s, TAG+="systemd", ENV{SYSTEMD_WANTS}+="%s"\n' "$match" "$ZIGBEE_UNIT"
}

# zigbee_rule_off: the radio no longer runs Zigbee, so its coordinator's rule goes.
zigbee_rule_off() {
  [ -f "$R$ZIGBEE_RULE" ] || return 0
  rm -f "$R$ZIGBEE_RULE" || fail "remove $ZIGBEE_RULE"
  udevadm control --reload || fail "udevadm control --reload"
  changed "$ZIGBEE_RULE removed"
}

step_radio() {
  [ -n "$RADIO" ] || return 0
  say "the radio: $RADIO"
  local name f port rule
  case "$RADIO" in
    wisun)
      put_file "$DIR/wsbrd/entrypoint.sh" 755 < "$HERE/wsbrd/entrypoint.sh" || ok "$DIR/wsbrd/entrypoint.sh"
      # nodescale-gateway enrol signs nodes' requests with it, under the site CA beside it.
      put_file "$DIR/wsbrd/site-ca.sh" 755 < "$HERE/wsbrd/site-ca.sh" || ok "$DIR/wsbrd/site-ca.sh"
      if [ -f "$R$DIR/wsbrd/config/wsbrd.conf" ]; then ok "wsbrd.conf kept"; else
        name="nodescale-$(openssl rand -hex 2)"
        sed "s/^network_name = UNCONFIGURED\$/network_name = $name/" "$HERE/wsbrd/config/wsbrd.conf" |
          put_file "$DIR/wsbrd/config/wsbrd.conf" 644
      fi
      name="$(sed -n 's/^network_name = //p' "$R$DIR/wsbrd/config/wsbrd.conf")"
      # The network's own credentials, under a site CA of its own; an owner's are kept.
      if [ -e "$R$DIR/wsbrd/config/br_key.pem" ] && [ -e "$R$DIR/wsbrd/config/br_cert.pem" ] &&
        [ -e "$R$DIR/wsbrd/config/ca_cert.pem" ]; then ok "the Wi-SUN network's credentials kept"; else
        bash "$HERE/wsbrd/site-ca.sh" "$R$DIR/wsbrd/config" "$R$DIR/wsbrd/site-ca" > /dev/null ||
          fail "the Wi-SUN network's credentials: $DIR/wsbrd/config holds only some of br_key.pem, br_cert.pem and ca_cert.pem"
        changed "the Wi-SUN network's credentials, under a site CA of its own ($DIR/wsbrd/site-ca; nodes enrol under it with nodescale-gateway enrol)"
      fi
      if [ -e "$R$DIR/wsbrd/site-ca/node" ]; then
        say "  WARNING: $DIR/wsbrd/site-ca/node holds the device key this site CA once gave every node; node images built with it still join."
        say "  WARNING: rotate the CA (nodescale-gateway rotate-ca), then enrol each node; nodescale-gateway enrol refuses until then."
      elif [ -e "$R$DIR/wsbrd/site-ca/ca.pem" ] &&
        [ "$(head -n 1 "$R$DIR/wsbrd/site-ca/per-node-only" 2> /dev/null)" != \
          "$(openssl x509 -in "$R$DIR/wsbrd/site-ca/ca.pem" -outform DER 2> /dev/null | openssl dgst -sha256 -r | cut -d' ' -f1)" ]; then
        say "  WARNING: the site CA in $DIR/wsbrd/site-ca is not marked for per-node enrolment, so nodescale-gateway enrol refuses it."
        say "  WARNING: rotate it (nodescale-gateway rotate-ca), or for an authority of your own see deploy/README.md, \"Rotating the site CA\"."
      fi
      env_set COMPOSE_PROFILES radio || ok "COMPOSE_PROFILES=radio"
      env_set BORDER_ROUTER wsbrd || ok "BORDER_ROUTER=wsbrd"
      case "$(env_get COMPOSE_FILE)" in "$THREAD_FILE" | "$ZIGBEE_FILE") env_set COMPOSE_FILE "" ;; esac
      zigbee_rule_off
      say "  the Wi-SUN network is $name (network_name in $DIR/wsbrd/config/wsbrd.conf): the nodes need the same name"
      ;;
    thread)
      mkdir -p "$R$DIR/openthread/storage"
      put_file "$DIR/openthread/compose.thread.yml" 644 < "$HERE/openthread/compose.thread.yml" || ok "$DIR/openthread/compose.thread.yml"
      for f in entrypoint.sh rcp-reset.sh; do put_file "$DIR/openthread/$f" 755 < "$HERE/openthread/$f" || ok "$DIR/openthread/$f"; done
      env_set COMPOSE_FILE "$THREAD_FILE" || ok "COMPOSE_FILE=$THREAD_FILE"
      zigbee_rule_off
      env_set BORDER_ROUTER openthread || ok "BORDER_ROUTER=openthread"
      [ "$(env_get COMPOSE_PROFILES)" != radio ] || env_set COMPOSE_PROFILES ""
      # A name of at most 16 characters, and a key of this gateway's own: with none, the border
      # router would use the published dev key.
      [ -n "$(env_get OT_NETWORK_NAME)" ] || env_set OT_NETWORK_NAME "nodescale-$(openssl rand -hex 2)"
      [ -n "$(env_get OT_NETWORK_KEY)" ] || env_set OT_NETWORK_KEY "$(openssl rand -hex 16)" secret
      say "  the Thread network is $(env_get OT_NETWORK_NAME), its key OT_NETWORK_KEY in $DIR/.env: the nodes need both"
      ;;
    zigbee)
      put_file "$DIR/zigbee/compose.zigbee.yml" 644 < "$HERE/zigbee/compose.zigbee.yml" || ok "$DIR/zigbee/compose.zigbee.yml"
      for f in entrypoint.sh mosquitto-entrypoint.sh; do put_file "$DIR/zigbee/$f" 755 < "$HERE/zigbee/$f" || ok "$DIR/zigbee/$f"; done
      for f in configuration.yaml mosquitto.conf; do put_file "$DIR/zigbee/$f" 644 < "$HERE/zigbee/$f" || ok "$DIR/zigbee/$f"; done
      # Zigbee2MQTT's data holds the network key: root's alone, like the Thread storage.
      mkdir -p "$R$DIR/zigbee/data"; chmod 700 "$R$DIR/zigbee/data"
      # The radio files are gateway-server's (uid 1000), which rewrites them from the console.
      mkdir -p "$R$DIR/radio"
      if [ -f "$R$DIR/radio/2p4ghz.conf" ]; then ok "$DIR/radio/2p4ghz.conf kept"; else
        printf 'PROTOCOL=zigbee\nCHANNEL=25\n' | put_file "$DIR/radio/2p4ghz.conf" 644
      fi
      if [ -z "$R" ] && [ -n "$(find "$DIR/radio" \( ! -uid 1000 -o ! -gid 1000 \) -print -quit)" ]; then
        chown -R 1000:1000 "$DIR/radio" || fail "chown $DIR/radio"; changed "$DIR/radio owned by 1000:1000"
      fi
      # The broker takes only Zigbee2MQTT and gateway-server, each by a password of this gateway's
      # own; an owner's are kept.
      [ -n "$(env_get ZIGBEE_MQTT_PASSWORD)" ] || env_set ZIGBEE_MQTT_PASSWORD "$(openssl rand -hex 24)" secret
      [ -n "$(env_get ZIGBEE_MQTT_GATEWAY_PASSWORD)" ] || env_set ZIGBEE_MQTT_GATEWAY_PASSWORD "$(openssl rand -hex 24)" secret
      # zigbee2mqtt is given the coordinator's device and no other, which Docker must find each
      # time it starts the container.
      port="$(env_get ZIGBEE_SERIAL_PORT)"
      port="${port:-/dev/ttyACM0}"
      [ -e "$R$port" ] || fail "no Zigbee coordinator at $port: plug it in, or set ZIGBEE_SERIAL_PORT in $DIR/.env to where it is, and run install.sh again"
      # A kernel name (ttyACM0) can come back as another (ttyACM1) on a replug; the coordinator's
      # /dev/serial/by-id/ link follows it, so name the link when there is one the rule can hold.
      if [ ! -L "$R$port" ]; then
        for f in "$R"/dev/serial/by-id/*; do
          [ -L "$f" ] && [ "$(readlink -f "$f")" = "$(readlink -f "$R$port")" ] || continue
          zigbee_udev_rule "${f#"$R"}" > /dev/null || continue
          say "  the coordinator's $port can change on a replug, and its link does not: set ZIGBEE_SERIAL_PORT=${f#"$R"} in $DIR/.env and run install.sh --radio zigbee again"
          break
        done
      fi
      # Docker does not start it again when the device was missing as it started (a
      # coordinator that appears late at boot, or a replug), so udev starts it each time the
      # coordinator appears.
      rule="$(zigbee_udev_rule "$port")" ||
        fail "ZIGBEE_SERIAL_PORT=$port: a path under /dev of letters, digits and . _ : + - is needed"
      if put_file "/etc/systemd/system/$ZIGBEE_UNIT" 644 < "$HERE/host/systemd/$ZIGBEE_UNIT"; then
        systemctl daemon-reload || fail "systemctl daemon-reload"
      else
        ok "$ZIGBEE_UNIT"
      fi
      if printf '%s\n' "$rule" | put_file "$ZIGBEE_RULE" 644; then
        udevadm control --reload || fail "udevadm control --reload"
      else
        ok "$ZIGBEE_RULE"
      fi
      env_set COMPOSE_FILE "$ZIGBEE_FILE" || ok "COMPOSE_FILE=$ZIGBEE_FILE"
      # The radio file names the protocol; gateway-server reads it, and runs no mesh for Zigbee.
      [ -z "$(env_get BORDER_ROUTER)" ] || env_set BORDER_ROUTER ""
      [ "$(env_get COMPOSE_PROFILES)" != radio ] || env_set COMPOSE_PROFILES ""
      say "  the 2.4 GHz radio runs $(sed -n 's/^PROTOCOL=//p' "$R$DIR/radio/2p4ghz.conf" | tail -n 1) ($DIR/radio/2p4ghz.conf); the coordinator is at $(env_get ZIGBEE_SERIAL_PORT | grep . || echo /dev/ttyACM0) (ZIGBEE_SERIAL_PORT in $DIR/.env)"
      ;;
  esac
}

step_release_key() {
  say "the release keys"
  local key="$R$DIR/release-key.pub.pem" trust="$R$DIR/trust" before after out fp n=0
  if [ -n "$RELEASE_KEY" ]; then
    if [ -f "$key" ] && [ "$(fingerprint "$key")" = "$(fingerprint "$RELEASE_KEY")" ]; then ok "trusted: $(fingerprint "$key")"; else
      NODESCALE_DIR="$R$DIR" "$R$GW" update trust "$RELEASE_KEY" || fail "nodescale-gateway update trust $RELEASE_KEY"
      changed "the release key $(fingerprint "$key") is the trusted one"
    fi
    return
  fi
  if [ -f "$key" ]; then
    ok "the owner key is kept, the only key trusted: $(fingerprint "$key")"
    return
  fi
  if [ "$UNSIGNED" = 1 ]; then
    if [ -d "$trust" ]; then
      say "  --unsigned: the trust set in $DIR/trust is kept, and every update is still checked against it"
    else
      say "  WARNING: --unsigned: this gateway trusts no release key."
      say "  WARNING: every update is refused until one is (install.sh --release-key PEM, or nodescale-gateway update trust PEM)."
    fi
    return
  fi
  # update keys (a read) first puts back a trust set an interrupted key update left aside.
  NODESCALE_DIR="$R$DIR" "$R$GW" update keys > /dev/null 2>&1 || true
  if [ -d "$trust" ]; then ok "the trust set in $DIR/trust kept (version $(head -n 1 "$trust/version" 2> /dev/null))"; else
    install_trust || fail "write $DIR/trust"
    changed "the project's trust set ($HERE/keys, version 0) in $DIR/trust"
  fi
  before="$(head -n 1 "$trust/version" 2> /dev/null)"
  out="$(NODESCALE_DIR="$R$DIR" "$R$GW" update keys --from "$HERE/keys" 2>&1)" ||
    fail "nodescale-gateway update keys --from $HERE/keys: $(tail -n 1 <<< "$out")"
  if [ -n "$BUNDLE" ] && [ -d "$BUNDLE/release-keys" ]; then
    out="$(NODESCALE_DIR="$R$DIR" "$R$GW" update keys --bundle "$BUNDLE" 2>&1)" ||
      fail "nodescale-gateway update keys --bundle $BUNDLE: $(tail -n 1 <<< "$out")"
  elif [ -n "$REGISTRY" ]; then
    out="$(NODESCALE_DIR="$R$DIR" "$R$GW" update keys --manifest "$MANIFEST_URL" 2>&1)" ||
      fail "nodescale-gateway update keys --manifest $MANIFEST_URL: $(tail -n 1 <<< "$out")"
  fi
  after="$(head -n 1 "$trust/version" 2> /dev/null)"
  [ "$before" = "$after" ] || changed "key statements applied: the trust set is at version $after"
  for fp in $(project_release_fps); do say "  project release key: $fp"; n=$((n + 1)); done
  if [ "$n" = 0 ]; then
    say "  the trust set holds no project release key: every update is refused until a key statement"
    say "  adds one, or until you trust a key of your own (install.sh --release-key PEM, or"
    say "  nodescale-gateway update trust PEM)"
  else
    say "  compare each fingerprint with SECURITY.md, read from the repository's own page, not a download"
  fi
}

# install_trust: this tree's keys/ (its release and root keys, threshold and refused list) as
# the gateway's trust set at version 0, written whole and moved into place by a rename.
install_trust() {
  local new="$R$DIR/trust.new.$$" f d
  if ! tree_roots_enough; then
    echo "$PROG: $HERE/keys/root holds $ROOTS_HELD valid root key(s) and keys/threshold asks for $ROOTS_NEED: a trust set without them would refuse every key statement" >&2
    return 1
  fi
  rm -rf "${new:?}"
  mkdir -p "$new/release" "$new/root" || return 1
  for d in release root; do
    for f in "$HERE/keys/$d"/*.pub.pem; do
      [ -f "$f" ] || continue
      if grep -q "PRIVATE KEY" "$f"; then echo "$PROG: $f holds a private key" >&2; rm -rf "${new:?}"; return 1; fi
      if ! fingerprint "$f" > /dev/null; then echo "$PROG: $f is $NOT_UNCOMPRESSED" >&2; rm -rf "${new:?}"; return 1; fi
      cp "$f" "$new/$d/" || return 1
    done
  done
  cp "$HERE/keys/threshold" "$HERE/keys/refused.txt" "$new/" && echo 0 > "$new/version" &&
    find "$new" -type d -exec chmod 755 {} + && find "$new" -type f -exec chmod 644 {} + &&
    mv "$new" "$R$DIR/trust"
}

# project_release_fps: the release keys the gateway's trust set holds, refused ones left out, as
# nodescale-gateway reads them.
project_release_fps() {
  NODESCALE_DIR="$R$DIR" "$R$GW" update keys 2> /dev/null | sed -n 's/^release key: \([0-9a-f]\{64\}\)$/\1/p'
}

# verify_release <manifest> <signature> <bundle|release> <where the signature is>: the signature
# over the manifest's exact bytes verifies with a trusted key, before anything reads the manifest:
# the owner key when there is one, else any release key of the gateway's trust set that is not
# refused (as `nodescale-gateway update` checks one); with none trusted it fails. With --unsigned
# it checks nothing and says so. Both a bundle and a --registry release are checked here.
verify_release() {
  local man="$1" sig="$2" what="$3" where="$4" key="$R$DIR/release-key.pub.pem" fps fp f signer=""
  if [ "$UNSIGNED" = 1 ]; then
    say "  WARNING: --unsigned: the $what's signature is not checked"
    return 0
  fi
  if [ -f "$key" ]; then
    fp="$(fingerprint "$key")" ||
      fail "the owner key $DIR/release-key.pub.pem is $NOT_UNCOMPRESSED; trust it again with --release-key PEM"
    [ -s "$sig" ] || fail "no signature at $where, and this gateway trusts a release key: only a signed $what is installed"
    openssl dgst -sha256 -verify "$key" -signature "$sig" "$man" > /dev/null 2>&1 ||
      fail "the $what manifest does not verify with the trusted key $fp: it was changed after signing, or signed by another key"
    ok "the $what manifest is signed by the trusted key $fp"
    return 0
  fi
  fps="$(project_release_fps)"
  [ -n "$fps" ] || fail "no release key is trusted to check the $what's signature: pass --release-key with a key of your own, or --unsigned"
  [ -s "$sig" ] || fail "no signature at $where, and this gateway trusts the project's release keys: only a signed $what is installed"
  for f in "$R$DIR"/trust/release/*.pub.pem; do
    fp="$(fingerprint "$f")" || continue
    grep -qxF "$fp" <<< "$fps" || continue
    if openssl dgst -sha256 -verify "$f" -signature "$sig" "$man" > /dev/null 2>&1; then signer="$fp"; break; fi
  done
  [ -n "$signer" ] ||
    fail "the $what manifest does not verify with any trusted release key ($(paste -sd ' ' - <<< "$fps")): it was changed after signing, or signed by another key"
  ok "the $what manifest is signed by the trusted project release key $signer"
}

# image_id <ref>: the id this host knows <ref> by, or nothing
image_id() { docker image inspect --format '{{.Id}}' "$1" 2> /dev/null; }
# bundle_ids <ref>: the two ids images.tar gives the image saved as <ref>, as an image store may
# know it: its config digest (the classic store's id) and its manifest digest (the containerd
# store's). A bundle built under one store installs under the other.
bundle_ids() {
  tar -xOf "$BUNDLE/images.tar" manifest.json 2> /dev/null |
    jq -r --arg r "$1" '.[] | select((.RepoTags // []) | index($r)) | .Config | sub("^blobs/sha256/"; "sha256:")'
  tar -xOf "$BUNDLE/images.tar" index.json 2> /dev/null |
    jq -r --arg r "$1" '.manifests[]? | select(.annotations["io.containerd.image.name"] == $r) | .digest'
}
one_of() { [ -n "$1" ] && grep -qxF "$1" <<< "$2"; }

step_images() {
  say "images"
  if [ -n "$BUNDLE" ]; then
    local man sig arch name ref digest ids missing=()
    # The manifest is checked and read from a private copy, so the bytes the signature covers are
    # the bytes every later step reads, whatever happens to the bundle's folder meanwhile.
    scratch; man="$SCRATCH_DIR/manifest.json" sig="$SCRATCH_DIR/manifest.json.sig"
    cp "$BUNDLE/manifest.json" "$man" || fail "read $BUNDLE/manifest.json"
    [ ! -f "$BUNDLE/manifest.json.sig" ] || cp "$BUNDLE/manifest.json.sig" "$sig" || fail "read $BUNDLE/manifest.json.sig"
    verify_release "$man" "$sig" bundle "$BUNDLE/manifest.json.sig"
    jq -e '.format == "gateway-release-bundle/1" and (.images | type == "array" and length > 0)' "$man" > /dev/null 2>&1 ||
      fail "$BUNDLE/manifest.json is not a gateway-release-bundle/1 manifest"
    arch="$(jq -r '.arch // empty' "$man")"
    [ -z "$arch" ] || [ "$arch" = "$(dpkg --print-architecture)" ] || fail "the bundle is for $arch; this host is $(dpkg --print-architecture)"
    # The signature covers manifest.json; its images_sha256 extends it to images.tar, which is
    # read only once it matches.
    [[ "$(jq -r '.images_sha256 // empty' "$man")" =~ ^[0-9a-f]{64}$ ]] ||
      fail "$BUNDLE/manifest.json gives no images_sha256, so its signature does not cover images.tar"
    [ "$(openssl dgst -sha256 -r "$BUNDLE/images.tar" | cut -d' ' -f1)" = "$(jq -r .images_sha256 "$man")" ] ||
      fail "$BUNDLE/images.tar is not the one its manifest was made with: it was changed or cut short"
    ok "images.tar matches its manifest"
    while read -r name ref digest; do
      ids="$(bundle_ids "$ref")"
      one_of "$digest" "$ids" || fail "$name: the manifest's digest $digest is not an id images.tar gives $ref"
      one_of "$(image_id "$ref")" "$ids" || missing+=("$name")
    done < <(jq -r '.images[] | "\(.name) \(.ref) \(.digest)"' "$man")
    if [ ${#missing[@]} -eq 0 ]; then ok "the bundle's images ($(jq -r .version "$man")) are here"; else
      docker load -q -i "$BUNDLE/images.tar" > /dev/null || fail "docker load -i $BUNDLE/images.tar"
      while read -r name ref digest; do
        one_of "$(image_id "$ref")" "$(bundle_ids "$ref")" || fail "$name: after docker load, $ref is not the image the manifest's $digest names"
      done < <(jq -r '.images[] | "\(.name) \(.ref) \(.digest)"' "$man")
      changed "loaded ${missing[*]} from the bundle ($(jq -r .version "$man"))"
    fi
  elif [ -n "$REGISTRY" ]; then
    env_set REGISTRY "$REGISTRY" || ok "REGISTRY=$REGISTRY"
    registry_release
  else
    ok "the images built on this host (localhost/gateway-server, localhost/caddy)"
  fi
  # The border routers' images are built apart (build-images.sh --border-routers).
  # Each named as compose.yml names it: a pinned <SVC>_IMAGE, else <registry>/<image>:<tag>.
  local reg img pin tag
  reg="$(env_get REGISTRY)"; reg="${reg:-localhost}"
  for img in $(radio_images); do
    case "$img" in
      wisun-br) pin="$(env_get WISUN_BR_IMAGE)" tag="$(env_get WSBRD_TAG)" ;;
      tftpd-hpa) pin="$(env_get TFTPD_IMAGE)" tag="" ;;
      openthread) pin="$(env_get OPENTHREAD_IMAGE)" tag="$(env_get OPENTHREAD_TAG)" ;;
    esac
    [ -n "$pin" ] || [ -n "$(image_id "$reg/$img:${tag:-latest}")" ] ||
      fail "no $reg/$img:${tag:-latest} for --radio $RADIO: build the border routers (build-images.sh --border-routers), or install a bundle or release that has them"
  done
}

radio_images() { case "$RADIO" in wisun) echo wisun-br tftpd-hpa ;; thread) echo openthread ;; esac; }

# pin_var <image>: the .env variable that pins the service running <image> (compose.yml and its
# overlays name each service after its image), or nothing for an image no service runs.
pin_var() {
  case "$1" in
    gateway-server) echo GATEWAY_SERVER_IMAGE ;; caddy) echo CADDY_IMAGE ;; tftpd-hpa) echo TFTPD_IMAGE ;;
    agent-host) echo AGENT_HOST_IMAGE ;; wisun-br) echo WISUN_BR_IMAGE ;; openthread) echo OPENTHREAD_IMAGE ;;
    *) return 1 ;;
  esac
}
# repo_of <ref>: the reference without its tag or digest (a registry's port is not a tag).
repo_of() { local r="${1%%@*}"; case "${r##*/}" in *:*) echo "${r%:*}" ;; *) echo "$r" ;; esac; }

# pinned_ids <service>...: the ids this host knows each service's pinned image by
pinned_ids() { local s; for s in "$@"; do image_id "$(env_get "$(pin_var "$s")")"; echo; done; }

# registry_release: the release MANIFEST_URL names, checked as `nodescale-gateway update` checks
# one. Its signature must verify with a trusted key (verify_release, as a bundle's) before anything
# is read from it, unless --unsigned; then each
# image is pinned in .env as <repo>@<digest> (<SVC>_IMAGE, as the updater pins it) and pulled by
# that digest, which Docker checks the image against. Only the pinned services are pulled.
registry_release() {
  local tmp man sig arch name ref digest var want before
  local pinned=() pull=() svc
  scratch; tmp="$SCRATCH_DIR"; man="$tmp/manifest.json" sig="$tmp/manifest.json.sig"
  curl -fsSL --max-time 60 --proto '=https,file' -o "$man" "$MANIFEST_URL" ||
    fail "cannot fetch the release manifest from $MANIFEST_URL"
  curl -fsSL --max-time 60 --proto '=https,file' -o "$sig" "$MANIFEST_URL.sig" 2> /dev/null || rm -f "$sig"
  verify_release "$man" "$sig" release "$MANIFEST_URL.sig"
  jq -e '.format == "gateway-release/1" and (.version | type == "string" and length > 0)
    and (.images | type == "array" and length > 0)
    and all(.images[];
      (.name | type == "string" and test("^[a-z][a-z0-9-]{0,63}$"))
      and (.ref | type == "string" and test("^[A-Za-z0-9][A-Za-z0-9._/:@-]{0,254}$"))
      and (.digest | type == "string" and test("^sha256:[0-9a-f]{64}$")))
    and any(.images[]; .name == "gateway-server") and any(.images[]; .name == "caddy")' "$man" > /dev/null 2>&1 ||
    fail "$MANIFEST_URL is not a gateway-release/1 manifest with gateway-server, caddy, and a name, ref and sha256 digest for every image (a tag is not a digest)"
  arch="$(jq -r '.arch // empty' "$man")"
  [ -z "$arch" ] || [ "$arch" = "$(dpkg --print-architecture)" ] || fail "the release is for $arch; this host is $(dpkg --print-architecture)"
  while read -r name ref; do
    case "$(repo_of "$ref")" in "$REGISTRY"/*) ;; *) fail "$name: the manifest's $ref is not in $REGISTRY" ;; esac
  done < <(jq -r '.images[] | "\(.name) \(.ref)"' "$man")
  while read -r name ref digest; do
    var="$(pin_var "$name")" || { say "  skipped: $name, which no service here runs"; continue; }
    want="$(repo_of "$ref")@$digest"
    env_set "$var" "$want" || ok "$var=$want"
    pinned+=("$name")
  done < <(jq -r '.images[] | "\(.name) \(.ref) \(.digest)"' "$man")
  # The services compose runs here (the profiles and overlays .env names), of those pinned.
  for svc in $(compose config --services 2> /dev/null); do
    for name in "${pinned[@]}"; do [ "$svc" != "$name" ] || pull+=("$svc"); done
  done
  [ ${#pull[@]} -gt 0 ] || fail "docker compose config names none of the release's services (in $DIR)"
  before="$(pinned_ids "${pull[@]}")"
  compose pull -q "${pull[@]}" || fail "docker compose pull ${pull[*]}, by digest from $REGISTRY"
  if [ "$before" = "$(pinned_ids "${pull[@]}")" ]; then ok "release $(jq -r .version "$man") from $REGISTRY: ${pull[*]} here, by digest"; else
    changed "pulled release $(jq -r .version "$man") from $REGISTRY by digest: ${pull[*]}"
  fi
}

# The host's own addresses, without those of Docker's bridges, container links and the mesh's
# tunnel, which nobody browses from.
console_addresses() {
  ip -o addr show scope global 2> /dev/null |
    awk '$2 !~ /^(docker|br-|veth|tun|wpan|wfan)/ { split($4, a, "/"); print a[1] }'
}

step_start() {
  say "the stack"
  local before after deadline addr
  before="$(compose ps -q 2> /dev/null | sort)"
  compose up -d > /dev/null || fail "docker compose up -d (in $DIR)"
  after="$(compose ps -q | sort)"
  if [ -n "$before" ] && [ "$before" = "$after" ]; then ok "running; no container changed"; else changed "started"; fi
  deadline=$((SECONDS + HEALTH_TIMEOUT_S))
  until [ "$(curl -s -o /dev/null -w '%{http_code}' --max-time 5 http://127.0.0.1:8000/api/health)" = 200 ]; do
    [ "$SECONDS" -lt "$deadline" ] || fail "the console did not answer /api/health within ${HEALTH_TIMEOUT_S} s (docker compose logs, in $DIR)"
    sleep "$POLL_S"
  done
  say "the console is up:"
  for addr in $(console_addresses); do
    case "$addr" in *:*) say "  http://[$addr]:8000" ;; *) say "  http://$addr:8000" ;; esac
  done
}

# How to claim the gateway in its console. It prints the command that issues the one-time setup
# code, never a code: an install's output is often kept (a terminal log, a CI job, a ticket), and
# a code in it would claim the gateway for whoever read it. A gateway with an owner gets neither,
# so a re-run never points at a recovery code.
step_setup_code() {
  say "the setup code"
  local st
  st="$(compose exec -T gateway-server gw-setup-code status 2> /dev/null)" \
    || fail "gw-setup-code status, in the gateway-server container (nodescale-gateway logs gateway-server)"
  if grep -q '^owner: yes' <<< "$st"; then
    ok "the gateway has an owner"
    return
  fi
  say "claim the gateway: run nodescale-gateway setup-code for its one-time setup code,"
  say "  then open the console and enter it (it works once; a new code replaces the last)"
}

main() {
  parse_args "$@"
  preflight
  step_packages
  step_docker
  step_log2ram
  step_journald
  step_watchdog
  step_time
  step_files
  step_radio
  step_command
  step_tftp
  step_release_key
  step_images
  step_start
  step_setup_code
  if [ "$CHANGES" = 0 ]; then say "no change: this host was already set up"; else say "$CHANGES change(s)"; fi
}

main "$@"
