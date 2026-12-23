#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# The deploy folder's tests that need no Docker daemon: the hosted-defaults scan
# (and its self-test), build-images.sh against a stub docker, compose.yml's
# config and overlay guard (which needs the docker CLI with compose, and skips
# without it), the dev-defaults table, the border routers' scripts against
# fakes, the Zigbee entrypoint against a stand-in for Zigbee2MQTT's own,
# wsbrd/Dockerfile (no certificate or key left in the image), the Wi-SUN
# site CA (test_site_ca.sh, with openssl), the installer against stub commands
# (test_install.sh), key statements against their rules (test_key_statements.sh, which
# also checks deploy/sign-keys agrees where python3 has cryptography), the updater against a
# stub docker (its real-Docker
# lane, it_update.sh, runs with RUN_UPDATE_IT=1 and skips here), the host rule that keeps TFTP
# to the mesh and tftpd's refusal to start without it (test_tftp_mesh_only.sh; its lane on real
# packets, it_tftp_mesh_only.sh, runs with RUN_TFTP_IT=1 and skips here), and
# docker-proxy's allow-list (test_socket_proxy.sh, whose live part runs when a
# Docker daemon answers and has the proxy's image, and skips otherwise), the client address
# gateway-server sees through Caddy over HTTP and HTTPS (test_client_address.sh, whose live
# part runs when a Docker daemon answers and has the caddy and gateway-server images, and
# skips otherwise). The image tests
# (test_image_boot.sh, test_bundle_roundtrip.sh, test_compose_base.sh --boot,
# test_base_on_linux.sh, test_border_routers.sh, test_no_egress.sh) need built
# images and run where they are built.
# it_install.sh (a release bundle installed on a stock Debian 13 host) needs a bundle
# and a Linux Docker that runs privileged containers.
#
#     bash deploy/tests/run.sh
set -uo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
status=0
for t in "test_no_hosted_defaults.sh" "test_no_hosted_defaults.sh --self-test" "test_build_images.sh" \
  "test_compose_base.sh --self-test" "test_dev_defaults.sh" "test_wsbrd_entrypoint.sh" "test_wsbrd_dockerfile.sh" \
  "test_wsbrd_dockerfile.sh --self-test" "test_site_ca.sh" \
  "test_entrypoint_filter.sh" "test_openthread_scripts.sh" "test_zigbee_entrypoint.sh" "test_mosquitto_entrypoint.sh" "test_zigbee_coordinator.sh" "test_radio_command.sh" "test_radio_busy_wait.sh" "test_nodescale_radio.sh" "test_key_statements.sh" "test_update.sh" "it_update.sh" \
  "test_tftp_mesh_only.sh" "it_tftp_mesh_only.sh" \
  "test_install.sh" "test_socket_proxy.sh" "test_client_address.sh"; do
  echo "== $t"
  # shellcheck disable=SC2086
  bash "$here"/$t || status=1
done
exit $status
