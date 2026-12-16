// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* net_wisun_cred: a secure Wi-SUN node's own credential, enrolled over USB.
 *
 * A secure image carries no Wi-SUN credential. The node makes its own P-256
 * key, which never leaves it, prints a certificate signing request at its USB
 * (`cred csr`), and is given back its certificate and the site CA it trusts
 * (`cred put`, `cred apply`); the gateway signs the request with its site CA
 * (`nodescale-gateway enrol`). The certificate's subject CN is the node's
 * EUI-64. Until it holds a complete credential that checks against its own key
 * and EUI-64, the node does not join.
 *
 * Every `cred` subcommand but the status line is usb-only
 * (shared/mesh_commands.py): the mesh cannot enrol, re-enrol or wipe a node.
 *
 * Compiled into secure builds only (cmake/nodescale_core.cmake); a dev build
 * joins with the vendor SDK's demonstration chain (wisun_creds.h). The rules
 * that need no SDK are in net_wisun_cred_policy.h, with host tests. What only
 * a board proves (the stack takes the key by its id, the node joins after
 * `cred apply`, a reset before the rejoin still clears the stack's credential
 * cache) is the hardware test board:wisun-enrolment in firmware/docs/Security.md.
 */

#ifndef NET_WISUN_CRED_H
#define NET_WISUN_CRED_H

#include <stdbool.h>

/** Register `cred`. Called with the Wi-SUN commands, whichever mesh the node runs. */
void net_wisun_cred_commands(void);

/** Give the stack the stored credential: the site CA and the certificate (PEM),
 *  and the key by its id. The stack takes them only while disconnected. First
 *  clears the stack's credential cache when a change left that pending. True
 *  when the node holds a credential that checks and the stack took it, the
 *  clear included: only then may it join. A stack that refused is asked again
 *  every minute (net_wisun_cred_rejoin()), and `cred` names the refused call.
 *  Application task. */
bool net_wisun_cred_install(void);

/** After a change (`cred apply`, `cred wipe`): disconnect, install what is
 *  stored now, and join if that is a credential. A node not on Wi-SUN this
 *  boot installs it when Wi-SUN next starts. Application task; net_wisun.c. */
void net_wisun_cred_rejoin(void);

#endif /* NET_WISUN_CRED_H */
