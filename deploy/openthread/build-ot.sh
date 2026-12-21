#!/usr/bin/env bash
# SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
# SPDX-License-Identifier: Apache-2.0

# Build the OpenThread host binaries inside the image builder stage.
#
#   build-ot.sh host        -> /out/bin/ot-daemon, /out/bin/ot-ctl
#   build-ot.sh simulation  -> /out/bin/ot-rcp, /out/bin/ot-cli-ftd  (test image only)
#
# Runs from the root of an OpenThread checkout. Kept as a script, not inline
# Dockerfile RUN lines, because the daemon socket path is a C string define and
# the quoting survives a bash array but not a Dockerfile.
#
# Why these options:
#   OT_DAEMON              ot-daemon + ot-ctl: the daemon owns the radio, ot-ctl
#                          (and gateway-server, which speaks ot-ctl's socket
#                          protocol) drive it over a UNIX socket.
#   OT_MESH_DIAG           `meshdiag topology` — the one-shot sweep of every
#                          router and its children. Off by default in a bare
#                          posix build.
#   OT_NETDIAG_CLIENT      `networkdiagnostic get` — the only way to learn a
#                          node's factory EUI-64 (TLV 23) and each router's next
#                          hop toward the gateway (TLV 37). Off by default.
#   OT_DIAGNOSTIC          `diag ...`: factory diagnostics for range and RF
#                          tests. The RCP keeps the radio half (channel, power,
#                          cw, stream); send, repeat and stats run here. Needs
#                          an RCP built with ot_diags (wp2_mg24_rcp_ot is).
#   OT_COMMISSIONER        `commissioner ...`: the gateway is the network's
#                          on-mesh commissioner, so a new node joins with its
#                          own joining code (PSKd) over MeshCoP and the network
#                          key never leaves the mesh. On the mesh already, it
#                          needs no Border Agent; the daemon itself never joins,
#                          so no OT_JOINER.
#   joiner entries         16 joiners pending at once, not 2.
#   CLI input/output log   off: the CLI would otherwise log every command line
#                          and its answer at debug level, and some carry a
#                          secret (a joiner's joining code, the active dataset).
#   OT_POSIX_RCP_HDLC_BUS  the spinel+hdlc+uart radio URL (the RCP on the Pi UART)
#                          and spinel+hdlc+forkpty (the simulated RCP).
#   OT_RCP_RESTORATION_MAX_COUNT
#                          when the RCP resets underneath the daemon (a GPIO
#                          reset pulse, a brown-out) the daemon restores it
#                          instead of exiting. After this many failures it exits
#                          and the container restart policy takes over.
#   OT_POSIX_SETTINGS_PATH the dataset, keys and frame counters live here; the
#                          compose file puts it on a host volume so a container
#                          restart keeps the network.
#   address cache entries  1024 EID-to-RLOC entries, not the 32 a build without
#                          OT_BORDER_ROUTER gets. gateway-server polls each node
#                          at its ML-EID, so a site with more nodes than entries
#                          misses on every poll and each miss is an Address
#                          Query flooded to every router in the partition (MPL,
#                          two copies a router). A few tens of KB of the Pi's RAM.
#   socket basename        /run/openthread/openthread-wpan0.sock instead of
#                          /run/openthread-wpan0.sock, so the socket sits in a
#                          directory the compose file can share with
#                          gateway-server without sharing all of /run.

set -euo pipefail

target="${1:?usage: build-ot.sh host|simulation}"
out=/out/bin
mkdir -p "$out"

# CMAKE_*_FLAGS reach the compiler through a shell, so the string's quotes
# are escaped for that shell; compile definitions (the settings path below)
# are escaped by CMake itself and take plain quotes.
socket_define='-DOPENTHREAD_POSIX_CONFIG_DAEMON_SOCKET_BASENAME=\"/run/openthread/openthread-%s\"'
host_defines="${socket_define} -DOPENTHREAD_CONFIG_TMF_ADDRESS_CACHE_ENTRIES=1024"
host_defines+=" -DOPENTHREAD_CONFIG_COMMISSIONER_MAX_JOINER_ENTRIES=16"
host_defines+=" -DOPENTHREAD_CONFIG_CLI_LOG_INPUT_OUTPUT_ENABLE=0"

common=(
    -GNinja
    -DCMAKE_BUILD_TYPE=Release
    -DOT_COMPILE_WARNING_AS_ERROR=OFF
    -DOT_FTD=ON
    -DOT_MTD=OFF
    -DOT_SLAAC=ON
    -DOT_PING_SENDER=ON
)

case "$target" in
    host)
        cmake -S . -B build/host "${common[@]}" \
            -DOT_PLATFORM=posix \
            -DOT_RCP=OFF \
            -DOT_DAEMON=ON \
            -DOT_MESH_DIAG=ON \
            -DOT_NETDIAG_CLIENT=ON \
            -DOT_DIAGNOSTIC=ON \
            -DOT_COMMISSIONER=ON \
            -DOT_POSIX_RCP_HDLC_BUS=ON \
            -DOT_RCP_RESTORATION_MAX_COUNT=2 \
            -DOT_LOG_OUTPUT=PLATFORM_DEFINED \
            -DOT_POSIX_SETTINGS_PATH='"/var/lib/openthread"' \
            -DCMAKE_C_FLAGS="${host_defines}" \
            -DCMAKE_CXX_FLAGS="${host_defines}"
        ninja -C build/host ot-daemon ot-ctl
        install -m 0755 build/host/src/posix/ot-daemon build/host/src/posix/ot-ctl "$out"/
        ;;
    simulation)
        # The simulated radio and a simulated Thread node, for the sim test
        # only. The node is a full Thread device, the kind the gateway expects
        # to see: router-eligible, radio always on. The radio carries the
        # diagnostics, as wp2_mg24_rcp_ot does: the entrypoint sets the antenna
        # in diagnostics mode at every start, and against an RCP without them
        # `diag start` answers Done without entering the mode, `diag stop` then
        # fails, and the daemon refuses `thread start`. The node carries a
        # joiner, so the sim test can join it with a joining code, as a new
        # node joins the gateway's commissioner.
        cmake -S . -B build/sim "${common[@]}" \
            -DOT_PLATFORM=simulation \
            -DOT_RCP=ON \
            -DOT_DIAGNOSTIC=ON \
            -DOT_JOINER=ON
        ninja -C build/sim ot-rcp ot-cli-ftd
        install -m 0755 build/sim/examples/apps/ncp/ot-rcp build/sim/examples/apps/cli/ot-cli-ftd "$out"/
        ;;
    *)
        echo "build-ot.sh: unknown target '$target' (host|simulation)" >&2
        exit 2
        ;;
esac
