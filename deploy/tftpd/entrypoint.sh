#!/bin/sh
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# tftpd-hpa's entrypoint: in.tftpd in the foreground, serving /srv/tftp read-only (--secure),
# as the tftp user, with its log on stdout.
#
# TFTP_RULE_MARKER names a file that exists only while the host rule keeping TFTP to the mesh
# is loaded (deploy/host/nodescale-tftp-mesh-only writes it; compose.yml mounts its folder).
# When it is set and the file is missing, tftpd refuses to start: with host networking it would
# answer on every interface. Docker's restart policy tries again, so tftpd starts once the rule
# is loaded. Unset (a compose file from before the rule), tftpd starts as it always did.
#
# TFTPD_SYSLOG is the syslog socket socat bridges to stdout (default /dev/log; a test seam).

if [ -n "${TFTP_RULE_MARKER:-}" ] && [ ! -e "$TFTP_RULE_MARKER" ]; then
    echo "tftpd-hpa: refusing to start: the host rule that keeps TFTP to the mesh is not loaded" \
        "($TFTP_RULE_MARKER is missing; systemctl status nodescale-tftp-mesh-only on the host)" >&2
    exit 1
fi

log="${TFTPD_SYSLOG:-/dev/log}"
# socat bridges syslog to stdout so tftpd's verbose log reaches `docker logs`; exec makes tftpd
# PID 1, for signals.
rm -f "$log" && socat -u "UNIX-RECVFROM:$log,mode=777,fork" /proc/1/fd/1 &
sleep 1
echo "tftpd-hpa starting on UDP port 69"
exec in.tftpd --foreground --verbose --retransmit 5000000 --user tftp --secure /srv/tftp
