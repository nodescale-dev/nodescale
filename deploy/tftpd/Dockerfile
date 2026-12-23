# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# TFTP for the mesh: nodes fetch firmware images from /srv/tftp, which gateway-server writes.
# Built by deploy/build-images.sh with the repository root as its context.
FROM debian:13-slim@sha256:a72b4433de1cf7d6bae0c4cee74d0547f58601a643b3375f070c51600d63b6b2

ARG VERSION=0.0.0
ARG REVISION=unknown
LABEL org.opencontainers.image.title="tftpd-hpa" \
      org.opencontainers.image.version="${VERSION}" \
      org.opencontainers.image.revision="${REVISION}" \
      org.opencontainers.image.licenses="Apache-2.0"

RUN apt-get update && apt-get install -y --no-install-recommends tftpd-hpa socat \
    && rm -rf /var/lib/apt/lists/* \
    && mkdir -p /srv/tftp

# Healthy when tftpd is bound to UDP port 69 (0x0045 in /proc/net/udp6) and, where
# TFTP_RULE_MARKER is set, the host rule's marker is still there: a rule whose load failed while
# tftpd runs (an nftables reload) makes it unhealthy, and `nodescale-gateway status` exit 1.
HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
  CMD grep -q ':0045 ' /proc/net/udp6 && { [ -z "${TFTP_RULE_MARKER:-}" ] || [ -e "$TFTP_RULE_MARKER" ]; }

# in.tftpd serving /srv/tftp read-only, and refusing to start while the host rule that keeps
# TFTP to the mesh is not loaded (entrypoint.sh says how).
COPY --chmod=755 deploy/tftpd/entrypoint.sh /usr/local/bin/tftpd-entrypoint
ENTRYPOINT ["/usr/local/bin/tftpd-entrypoint"]
