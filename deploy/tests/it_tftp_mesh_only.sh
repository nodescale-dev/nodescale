#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# TFTP from the mesh only, on real packets.
#
#     RUN_TFTP_IT=1 bash deploy/tests/it_tftp_mesh_only.sh
#
# Off by default (it needs a Linux Docker engine, and pulls the Debian 13 image tftpd/Dockerfile
# pins, then nftables, iproute2 and Python from Debian, and builds the tftpd-hpa image); without
# the variable it prints SKIP and exits 0.
#
# A container with its own network namespace (NET_ADMIN and /dev/net/tun, no other privilege)
# runs host/nodescale-tftp-mesh-only, as nodescale-tftp-mesh-only.service does on a gateway.
# tests/it/tftp_probe.py then makes tun devices named as a gateway's interfaces (tun0 for Wi-SUN,
# wpan0 for Thread, eth0x and vpn0 for the rest), sends a TFTP read request in on each, over IPv4
# and IPv6, to port 69 and to port 70, and reports which ones a socket on every address receives:
#   1. with no rule, every request arrives (the probe sees what it sends);
#   2. with the rule, port 69 arrives on tun0 and wpan0 only, and port 70 everywhere, and the
#      marker is written;
#   3. loaded a second time, there is one rule, not two, and the same result;
#   4. an accept for vpn0 in another table, placed first, does not let a request past it.
# Then the tftpd-hpa image, built from tftpd/Dockerfile, with the marker's folder mounted as
# compose.yml mounts it and its restart policy:
#   5. without the marker (its host folder missing, as after a boot whose rule failed) it refuses
#      to start, says why, and is retried;
#   6. once the marker is written it starts and turns healthy;
#   7. when the marker goes while it runs, it turns unhealthy.
#
# The containers and the image carry the run's name and are removed on exit.
# Each check's condition is a string check() evaluates, so its $ expands there.
# shellcheck disable=SC2016,SC2034
set -uo pipefail
if [ "${RUN_TFTP_IT:-}" != 1 ]; then echo "SKIP: it_tftp_mesh_only.sh runs with RUN_TFTP_IT=1 (needs Docker)"; exit 0; fi
TESTS="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEPLOY="$(dirname "$TESTS")"
IMAGE="$(sed -n 's/^FROM //p' "$DEPLOY/tftpd/Dockerfile" | head -n 1)"
name="nodescale-tftp-it-${NODESCALE_RUN:-$$}" image="localhost/nodescale-tftp-it:${NODESCALE_RUN:-$$}"
run_parent="$(mktemp -d)" && run_dir="$run_parent/nodescale-tftp"
ifaces=(tun0 wpan0 eth0x vpn0)
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }
die() { echo "FAIL $*"; exit 1; }

[ "$(docker info --format '{{.OSType}}' 2> /dev/null)" = linux ] || die "needs a Linux Docker engine"
[ -n "$IMAGE" ] || die "no FROM line in tftpd/Dockerfile"
trap 'docker rm -f "$name" "$name-tftpd" > /dev/null 2>&1; docker rmi "$image" > /dev/null 2>&1; rm -rf "$run_parent"' EXIT

docker run -d --name "$name" --cap-add NET_ADMIN --device /dev/net/tun --entrypoint sleep "$IMAGE" 600 > /dev/null ||
  die "docker run $IMAGE"
docker cp "$DEPLOY/host/nodescale-tftp-mesh-only" "$name:/nodescale-tftp-mesh-only" > /dev/null || die "docker cp into $name"
docker cp "$TESTS/it/tftp_probe.py" "$name:/tftp_probe.py" > /dev/null || die "docker cp into $name"
docker exec "$name" sh -c 'apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends nftables iproute2 python3' \
  > /dev/null 2>&1 || die "apt-get install in $name"

probe() { docker exec "$name" python3 -I /tftp_probe.py "${ifaces[@]}" | sort; }
load() { docker exec "$name" bash /nodescale-tftp-mesh-only > /dev/null; }
expected="$(for i in "${ifaces[@]}"; do for port in 69 70; do for fam in v4 v6; do
  if [ "$port" = 70 ] || [ "$i" = tun0 ] || [ "$i" = wpan0 ]; then echo "$i $fam $port arrived"; else echo "$i $fam $port dropped"; fi
done; done; done | sort)"
open="${expected//dropped/arrived}"

got="$(probe)"
check "with no rule, every request arrives" '[ "$got" = "$open" ] || diff <(echo "$open") <(echo "$got")'
check "the rule loads, and the marker is written" 'load && docker exec "$name" test -s /run/nodescale-tftp/loaded'
got="$(probe)"
check "with the rule, UDP 69 arrives on tun0 and wpan0 only (IPv4 and IPv6); port 70 everywhere" \
  '[ "$got" = "$expected" ] || diff <(echo "$expected") <(echo "$got")'
check "loaded again: one rule" \
  'load && [ "$(docker exec "$name" nft list ruleset | grep -c "udp dport 69")" = 1 ]'
got="$(probe)"
check "and the same result" '[ "$got" = "$expected" ] || diff <(echo "$expected") <(echo "$got")'
docker exec "$name" sh -c 'nft add table inet other && nft add chain inet other input "{ type filter hook input priority -300; policy accept; }" && nft add rule inet other input iifname vpn0 accept' ||
  die "could not add the other table's accept"
got="$(probe)"
check "an accept for vpn0 in another table, placed first, lets no request past" \
  '[ "$got" = "$expected" ] || diff <(echo "$expected") <(echo "$got")'
# The tftpd-hpa image, as build-images.sh builds it (the repository root as its context), run as
# compose.yml runs it: the restart policy, and the marker's folder bound in (Docker creates it,
# empty, when it is missing).
docker build -q -t "$image" -f "$DEPLOY/tftpd/Dockerfile" "$(dirname "$DEPLOY")" > /dev/null || die "docker build tftpd-hpa"
docker run -d --name "$name-tftpd" --restart unless-stopped -e TFTP_RULE_MARKER=/run/nodescale-tftp/loaded \
  -v "$run_dir:/run/nodescale-tftp:ro" "$image" > /dev/null || die "docker run $image"
state() { docker inspect -f '{{.State.Running}} {{.RestartCount}} {{if .State.Health}}{{.State.Health.Status}}{{end}}' "$name-tftpd"; }
for _ in $(seq 1 20); do [ "$(state | cut -d' ' -f2)" -ge 1 ] && break; sleep 0.5; done
check "without the marker (its folder missing), tftpd-hpa refuses to start, says why, and is retried" \
  '[ "$(state | cut -d" " -f2)" -ge 1 ] && [ -d "$run_dir" ] && docker logs "$name-tftpd" 2>&1 | grep -qF "refusing to start"'
# Docker made the folder, owned by its own user: the marker is written and removed from a
# container, as root there, whatever user runs this test.
marker() { docker run --rm -v "$run_dir:/m" --entrypoint sh "$image" -c "$1"; }
marker ': > /m/loaded' || die "could not write the marker"
for _ in $(seq 1 60); do [ "$(state | cut -d' ' -f3)" = healthy ] && break; sleep 2; done
check "once the marker is written, tftpd-hpa starts under the restart policy and turns healthy" \
  '[ "$(state | cut -d" " -f1,3)" = "true healthy" ] && docker logs "$name-tftpd" 2>&1 | grep -qF "tftpd-hpa starting"'
marker 'rm -f /m/loaded' || die "could not remove the marker"
for _ in $(seq 1 75); do [ "$(state | cut -d' ' -f3)" = unhealthy ] && break; sleep 2; done
check "when the marker goes while it runs, tftpd-hpa turns unhealthy" '[ "$(state | cut -d" " -f3)" = unhealthy ]'

[ "$fails" = 0 ] || { echo "$fails failure(s)"; exit 1; }
echo "all passed"
