#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# install.sh on a stock Debian 13 host: from nothing to a running gateway, and a second run that
# changes nothing.
#
#     bash deploy/tests/it_install.sh BUNDLE_DIR [--keep]
#
# BUNDLE_DIR is a release bundle from `deploy/build-images.sh --bundle` for this machine's
# architecture. The host is a container (tests/stock-host/Dockerfile): Debian 13 booting
# systemd, with no Docker, run privileged with its own volumes for /var/lib/docker and
# /var/lib/containerd. Its /dev/watchdog nodes are removed before the install, since a
# privileged container's /dev is the machine's and systemd inside would arm the machine's own
# watchdog. The test signs the bundle's manifest with a key made for the run (deleted with it)
# and runs `install.sh --bundle /bundle --release-key <its public half>`, which downloads Docker
# Engine, log2ram and the host's upgrades. Then it checks:
#
#   - install.sh exits 0 and prints the console's address and the command for a setup code,
#     never a code;
#   - `nodescale-gateway setup-code` prints a code that is not in the gateway-server's log, and
#     it claims the gateway through caddy once (the owner is signed in), and the same code is
#     refused the second time;
#   - /api/health through caddy answers 200, and the console's page is served;
#   - only the base services run (caddy, docker-proxy, gateway-server), and `nodescale-gateway
#     status` exits 0;
#   - the run's key is the trusted release key; the update timer and recover unit are enabled;
#   - the TFTP rule's unit is enabled and has loaded it: nft lists table inet tftp_mesh_only, and
#     its marker for tftpd-hpa is written;
#     journald keeps the log in RAM; log2ram is installed;
#   - the loopback check: gateway-server's 8080 and docker-proxy's 2375 on 127.0.0.1 only, and
#     nothing but caddy's :8000 beyond the loopback;
#   - a second run exits 0, says "no change", issues no code (the gateway has an owner), and
#     every container keeps its id.
#
# EVIDENCE=<dir> keeps both runs' output and `nodescale-gateway status`. Everything it creates
# (the host image, its container and its volumes) carries the labels in NODESCALE_LABELS
# (default: --label nodescale-test=1) and is removed at the end; --keep leaves the container
# running for a look. Needs a Linux Docker engine (Linux, or Docker Desktop on a Mac) that can
# run privileged containers, and openssl.
# Each check's condition is a string check() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
DEPLOY="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
bundle="${1:?usage: it_install.sh BUNDLE_DIR [--keep]}"
keep="${2:-}"
[ -f "$bundle/images.tar" ] && [ -f "$bundle/manifest.json" ] || { echo "FAIL $bundle is not a release bundle"; exit 2; }
bundle="$(cd "$bundle" && pwd)"
# The host container needs a Linux Docker engine, which Docker Desktop on a Mac also is.
[ "$(docker info --format '{{.OSType}}' 2> /dev/null)" = linux ] || { echo "SKIP: it_install.sh needs a Linux Docker engine"; exit 0; }
read -r -a labels <<< "${NODESCALE_LABELS:---label nodescale-test=1}"
name="nodescale-stock-${NODESCALE_RUN:-$$}"
image="localhost/nodescale-test-stock-host:latest"
ev="${EVIDENCE:-}"
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
inside() { docker exec "$name" bash -c "$1"; }
tmp="$(mktemp -d)"

cleanup() {
  rm -rf "$tmp"
  [ "$keep" = --keep ] && { echo "kept $name"; return; }
  docker rm -f "$name" > /dev/null 2>&1
  docker volume rm -f "$name-docker" "$name-containerd" > /dev/null 2>&1
  docker image rm -f "$image" > /dev/null 2>&1
}
trap cleanup EXIT

# The run's release key, and the bundle's manifest signed with it.
if ! { openssl ecparam -name prime256v1 -genkey -noout -out "$tmp/release.pem" 2> /dev/null &&
  openssl pkey -in "$tmp/release.pem" -pubout -out "$tmp/release.pub.pem" 2> /dev/null &&
  openssl dgst -sha256 -sign "$tmp/release.pem" -out "$bundle/manifest.json.sig" "$bundle/manifest.json"; }; then
  echo "FAIL could not make and sign with the run's key"; exit 1
fi
fingerprint="$(openssl pkey -pubin -in "$tmp/release.pub.pem" -outform DER | openssl dgst -sha256 -r | cut -d' ' -f1)"

docker buildx build --load -q "${labels[@]}" -t "$image" "$DEPLOY/tests/stock-host" > /dev/null ||
  { echo "FAIL the stock host image did not build"; exit 1; }
docker volume create "${labels[@]}" "$name-docker" > /dev/null
docker volume create "${labels[@]}" "$name-containerd" > /dev/null
docker run -d --name "$name" --privileged "${labels[@]}" \
  --tmpfs /run --tmpfs /run/lock \
  -v "$name-docker:/var/lib/docker" -v "$name-containerd:/var/lib/containerd" \
  -v "$bundle:/bundle:ro" -v "$DEPLOY:/src:ro" \
  "$image" > /dev/null || { echo "FAIL the host container did not start"; exit 1; }
docker cp "$tmp/release.pub.pem" "$name:/root/release.pub.pem" > /dev/null

deadline=$((SECONDS + 120))
until inside 'systemctl is-system-running 2> /dev/null | grep -Eqx "running|degraded"' || ((SECONDS > deadline)); do sleep 2; done
check "the stock host boots systemd, with no Docker" 'inside "systemctl is-system-running" | grep -Eqx "running|degraded" && ! inside "command -v docker"'
inside 'rm -f /dev/watchdog /dev/watchdog[0-9]*'
check "the machine's watchdog is out of the host's reach" '! inside "ls /dev/watchdog* 2> /dev/null | grep -q ."'

inside 'bash /src/install.sh --bundle /bundle --release-key /root/release.pub.pem' > "$tmp/install-1.txt" 2>&1
rc=$?
tail -n 25 "$tmp/install-1.txt" | sed 's/^/     /'
check "install.sh exits 0 and prints the console's address" '[ "$rc" = 0 ] && grep -q "the console is up:" "$tmp/install-1.txt" && grep -Eq "http://[0-9.]+:8000" "$tmp/install-1.txt"'
check "/api/health through caddy answers 200" '[ "$(inside "curl -s -o /dev/null -w %{http_code} http://127.0.0.1:8000/api/health")" = 200 ]'
check "the console's page is served" 'inside "curl -s http://127.0.0.1:8000/" | grep -qi "<!doctype html"'
check "only the base services run" '[ "$(inside "docker ps --format {{.Names}}" | sort | tr "\n" " ")" = "caddy docker-proxy gateway-server " ]'
inside 'nodescale-gateway status' > "$tmp/status.txt" 2>&1
src=$?
sed 's/^/     /' "$tmp/status.txt"
check "nodescale-gateway status exits 0" '[ "$src" = 0 ]'
check "the run's key is the trusted release key, the owner key" 'grep -qx "release keys: $fingerprint (owner key)" "$tmp/status.txt"'
check "the update timer and the recover unit are enabled" \
  '[ "$(inside "systemctl is-enabled nodescale-update.timer nodescale-update-recover.service" | sort -u)" = enabled ]'
tftp_table="$(inside "nft list table inet tftp_mesh_only" 2>&1)"
check "the TFTP rule's unit is enabled and active, and the rule loaded" \
  'inside "systemctl is-enabled --quiet nodescale-tftp-mesh-only.service && systemctl is-active --quiet nodescale-tftp-mesh-only.service" &&
   grep -qF "udp dport 69 iifname != { \"lo\", \"tun0\", \"wpan0\" } drop" <<< "$tftp_table" &&
   inside "test -s /run/nodescale-tftp/loaded"'
check "journald keeps the log in RAM; log2ram is installed" \
  'inside "grep -qx Storage=volatile /etc/systemd/journald.conf.d/volatile.conf && dpkg -s log2ram > /dev/null"'

listen="$(inside 'ss -ltnH')"
check "gateway-server's 8080 is on 127.0.0.1 only" \
  '[ "$(echo "$listen" | awk '"'"'$4 ~ /:8080$/ {print $4}'"'"' | sort -u)" = "127.0.0.1:8080" ]'
check "docker-proxy's 2375 is on 127.0.0.1 only" \
  '[ "$(echo "$listen" | awk '"'"'$4 ~ /:2375$/ {print $4}'"'"' | sort -u)" = "127.0.0.1:2375" ]'
open="$(echo "$listen" | awk '$4 !~ /^(127\.0\.0\.[0-9]+|\[::1\]):/ && $4 !~ /:8000$/ {print $4}')"
check "nothing but caddy's :8000 listens beyond the loopback" '[ -z "$open" ] || { echo "     also open: $open"; false; }'

# The setup code: install.sh prints the command, never a code; the command's code is claimed
# through caddy as a browser would, and is in neither the install's output nor the server's log.
check "install.sh prints how to get a setup code, and no code" \
  'grep -q "nodescale-gateway setup-code" "$tmp/install-1.txt" && ! grep -Eq "[2-9A-Z]{4}-[2-9A-Z]{4}-[2-9A-Z]{4}" "$tmp/install-1.txt"'
code="$(inside 'nodescale-gateway setup-code 2> /dev/null')"
check "nodescale-gateway setup-code prints a setup code" '[[ "$code" =~ ^[2-9A-Z]{4}-[2-9A-Z]{4}-[2-9A-Z]{4}$ ]]'
check "the gateway-server's log holds no setup code" \
  '! inside "nodescale-gateway logs gateway-server --tail all" 2>&1 | grep -Fq -e "$code" -e "${code//-/}"'
claim() {
  inside "curl -s -o /tmp/claim.json -w %{http_code} -H content-type:application/json \
    -d '{\"code\": \"$code\", \"username\": \"owner\", \"password\": \"owner-pass-1\"}' \
    http://127.0.0.1:8000/api/v1/setup/claim; echo; cat /tmp/claim.json"
}
claim > "$tmp/claim-1.txt" 2>&1
check "the code claims the gateway once: 200, the owner signed in" \
  '[ "$(head -n 1 "$tmp/claim-1.txt")" = 200 ] && grep -q "\"username\":\"owner\"" "$tmp/claim-1.txt"'
claim > "$tmp/claim-2.txt" 2>&1
check "the same code a second time is refused" \
  '[ "$(head -n 1 "$tmp/claim-2.txt")" -ge 400 ] && grep -q "urn:problem-type:setup-" "$tmp/claim-2.txt"'
sed 's/^/     /' "$tmp/claim-2.txt"; echo

ids="$(inside 'docker ps -q --no-trunc' | sort)"
inside 'bash /src/install.sh --bundle /bundle --release-key /root/release.pub.pem' > "$tmp/install-2.txt" 2>&1
rc=$?
tail -n 6 "$tmp/install-2.txt" | sed 's/^/     /'
check "a second run exits 0 and changes nothing" '[ "$rc" = 0 ] && grep -q "no change: this host was already set up" "$tmp/install-2.txt"'
check "every container keeps its id" '[ "$(inside "docker ps -q --no-trunc" | sort)" = "$ids" ]'
check "and issues no code, since the gateway has an owner" \
  'grep -q "the gateway has an owner" "$tmp/install-2.txt" && ! grep -q "enter the setup code" "$tmp/install-2.txt"'

if [ -n "$ev" ]; then
  mkdir -p "$ev" && cp "$tmp/install-1.txt" "$tmp/install-2.txt" "$tmp/status.txt" "$tmp/claim-1.txt" "$tmp/claim-2.txt" "$ev/"
  echo "$listen" > "$ev/listening.txt"
fi
echo "it_install: $fails failed"
[ "$fails" -eq 0 ]
