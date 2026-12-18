<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Security policy

## Reporting a vulnerability

Report a vulnerability privately, through **Report a vulnerability** on this repository's
Security tab (a private security advisory). If you cannot use GitHub, email
**security@nodescale.org**. Do not open a public issue, pull request or discussion about it.

Say what is affected (the gateway, the node firmware, the console, the tools), the version or
commit, how to reproduce it, and what an attacker gains. We reply in the advisory, or by email to
a report sent that way, and open an advisory for it ourselves.

## What to expect

NodeScale is maintained by a small team. We:

- acknowledge your report within 3 business days;
- tell you within 10 business days whether we accept it, and how severe we judge it;
- update you at least every 14 days until it is fixed;
- release a fix and publish an advisory within 90 days of your report, sooner for a critical
  issue, and within 7 days of learning that a vulnerability is exploited in the wild. If we need
  longer, we say why and agree a date with you;
- credit you in the advisory, unless you ask us not to.

## How we fix and disclose

Every vulnerability follows the same steps, whether it was reported to us or found by a
maintainer:

1. A draft security advisory on this repository records it.
2. We develop and test the fix privately, and ship it in a new release. The release notes say in
   their first line that the release fixes a security issue, and link the advisory.
3. We publish the advisory the day the release ships: what is affected, the impact, its severity
   (CVSS), the fixed version and how to update.
4. A vulnerability of medium severity or above gets a CVE, which we request through GitHub.
   Waiting for a CVE never holds a release back.

We may tell operators we know run NodeScale a few days before we release a fix for a high or
critical issue, so they can plan the update.

## Supported versions

| Version | Security fixes |
|---|---|
| The latest release | Yes |
| Older releases | No: update to the latest release |

Security fixes are released in the latest release, free of charge, and the latest release runs on
the hardware the earlier ones did. Fixes backported to older releases are a paid service from
Firia.

## Hearing about fixes

- This repository's security advisories:
  <https://github.com/nodescale-dev/nodescale/security/advisories>
- The release notes, also as a feed: <https://github.com/nodescale-dev/nodescale/releases.atom>

To hear of a new advisory from GitHub itself, watch this repository with **All Activity**.

## Good-faith research

We will not pursue legal action against research done in good faith under this policy: testing
gateways and nodes you own or have permission to test, reporting privately, and giving us the
time above to fix. Do not access data or devices that are not yours, and do not degrade a network
or service other people use.

## What the node firmware protects against

`firmware/docs/Security.md` is the threat model for the node firmware: what a secure
build covers, what it does not (a captured node, a compromised gateway, the published dev
defaults), and the test behind each claim. In a secure build the bootloaders install only images
signed with the firmware key and start only a core whose secure-boot signature verifies (its
section 2). A report that something it says is covered is not is in scope.

A secure node installs only application bundles signed by its site's **site key**, which the
gateway holds. `docs/site-key.md` says where the key is, how to back it up and restore it, and
what a lost or leaked key costs.

## Release keys

A gateway installs and updates only a release whose manifest one of its trusted release keys
signed. The project's keys and how they rotate are in `docs/release-signing.md`; the files are in
`deploy/keys/`. A fingerprint is the SHA-256 of the public key's DER form, in lowercase hex.

| Key | Role | File | Fingerprint |
|---|---|---|---|
| Project release key | Signs releases, in Google Cloud KMS, used only by the release workflow | `deploy/keys/release/nodescale-release-kms-v2.pub.pem` | `9afe9665d5a50aaae73830c2c13d8ee022a33a5dab16dd6018286939a97a1b9d` |
| Spare release key | Signs releases if the project key is lost or leaks; offline | `deploy/keys/release/nodescale-spare-1.pub.pem` | `a2bd29500283bda669f36bac8967b6ee020df875e628d3aa5095b64b02646fad` |
| Root key 1 | Signs key statements (2 of the 3 root keys); offline | `deploy/keys/root/nodescale-root-1.pub.pem` | `db41233049c9d428ba27ea414a35428e6efce8367fd0d5d426a57b16dfd03f9f` |
| Root key 2 | Signs key statements (2 of the 3 root keys); offline | `deploy/keys/root/nodescale-root-2.pub.pem` | `4038294f0ee1e422f74d12c4435ca2d79e99940e08322593b21a665dbb5f5e22` |
| Root key 3 | Signs key statements (2 of the 3 root keys); offline | `deploy/keys/root/nodescale-root-3.pub.pem` | `5539f5d363638d11752546ffbcd67e2bdf003efca872525abd484b85bcdc51cd` |

The project publishes no prebuilt firmware images, so it has no firmware signing key: a secure
node trusts the key its maker provisioned (`docs/release-signing.md`).

To check a key, compare its fingerprint with this table, read from this repository's page and
not from a download:

- `install.sh` prints each project release key's fingerprint as it installs them.
- On a gateway, `nodescale-gateway update keys` prints every release and root key it trusts.
- For a key file, `deploy/sign-keys fingerprint <key>.pub.pem`, or
  `openssl pkey -pubin -in <key>.pub.pem -outform DER | sha256sum`.
- Each release's notes give the fingerprint of the key that signed it, and its
  `signing-record.json` records it.

If a fingerprint differs, do not install the release; report it as a vulnerability (above).

## Known limits

These are the limits we know of in the current release. A report that one of them is worse than
written here, or that a fix named here does not hold, is in scope.

- **The console uses HTTP by default.** The console, its sign-in cookie and an agent's key
  travel in clear on port 8000, readable by anyone on the gateway's network.
  `deploy/tls/compose.tls.yml` adds HTTPS on port 8443 with a certificate you provide, and the
  cookie is then sent only over HTTPS. Use it on any network you do not control.
- **Development node firmware trusts any mesh peer.** A node built without the secure options
  runs every console line, image and application bundle a peer on its mesh sends it. A secure
  build answers only read-only console lines over the mesh and installs only signed images and
  bundles (`firmware/docs/Security.md`, sections 1, 2, 5 and 6).
- **The Docker socket proxy is narrowed, not removed.** gateway-server controls the radio
  containers through docker-socket-proxy on 127.0.0.1:2375. Its HAProxy configuration
  (`deploy/proxy/haproxy.cfg`) allows only the calls gateway-server makes: listing containers,
  reading the Wi-SUN border router's state and both border routers' logs, and stopping, starting
  or restarting them. A process on the gateway that can reach the loopback can still stop the
  mesh. It cannot create a container or read another container's settings.
- **No anti-rollback.** A node, an application bundle or a gateway installs an older signed
  version after a newer one has replaced it. A gateway refuses an older gateway-server image
  only when its database is newer than the image, which protects the database, not the version.
  Downgrade protection is not built yet.
- **One maintainer holds all three root keys.** The root keys and the spare release key were
  made offline and are held offline, and their public halves are in `deploy/keys/` (above).
  While one person holds every root key, that person can sign a key statement alone: the 2-of-3
  rule protects against a lost key but not against its holder. A key statement moves a root key
  to a new holder.
- **A gateway keeps the trust set it was installed with.** A re-run of `install.sh` repairs a
  host but never replaces `/opt/nodescale/trust`. A gateway is moved off keys a statement cannot
  replace by hand: remove `/opt/nodescale/trust` and run `install.sh` again from a tree that
  holds the new keys, or trust a key of the owner's own with `nodescale-gateway update trust`,
  which leaves the project's keys and their statements behind (`docs/release-signing.md`, "When
  a key leaks").
- **`--unsigned` installs what it is given.** With `--unsigned`, `install.sh` does not check a
  bundle's or a `--registry` manifest's signature: it says so, and runs whatever images the
  bundle or the manifest names. Anyone who can change the bundle or the manifest on its way to
  the gateway chooses what the gateway runs. Without it, a bundle or a manifest that is unsigned,
  signed by a key the gateway does not trust or changed after signing is refused, and
  `install.sh --registry` pins and pulls each image by the digest the manifest gives, with or
  without `--unsigned`.
- **Docker's and log2ram's package repositories are trusted on their keys.** `install.sh` adds
  both apt repositories, and checks each signing key it fetches against a fingerprint pinned in
  the script before apt trusts it. log2ram's repository is its author's own, and its key is
  checked only against the key that repository served when it was pinned: its author publishes
  no fingerprint. Whoever holds either key can ship the gateway host a package.
- **The site key has no backup, rotation or revocation command.** An owner copies it by hand,
  replaces it by hand, and gives each secure node the new key over its USB cable; a node that
  still holds a leaked key installs whatever that key signs (`docs/site-key.md`).
- **The dev defaults are published.** They make a bench work and protect nothing:
  - the default Thread network key. The Thread border router falls back to it, with a warning in
    its log, when `OT_NETWORK_KEY` is unset, and anyone in radio range can join a network formed
    with it. `install.sh --radio thread` sets a random key of the gateway's own;
  - the Wi-SUN stack's published demonstration chain, which node firmware built with the framework's
    defaults carries. The Wi-SUN border router has no fallback: `install.sh --radio wisun` makes
    each network its own site certificate authority (`deploy/wsbrd/site-ca.sh`), the image holds
    no certificate or key, and a border router without its network's own says so and idles.

  `deploy/README.md` ("Dev defaults") and `Security.md` (section 10) list each default and
  what replaces it.
- **The mesh ports listen on every interface.** UDP 2113 (registration) and CoAP 5683 bind `::`
  so a node on any mesh can reach them. The gateway accepts a registration only from an address
  on one of its meshes' prefixes, so a host on the site network cannot take over a node's record,
  and it reads no mesh request larger than 1280 bytes (the IPv6 minimum MTU).
- **No browser security headers.** The console sends no Content-Security-Policy and no HSTS
  header.
- **The connector's token is stored unencrypted.** The bearer token the gateway sends to its
  owner's receiver is kept in clear in `/data/connector.json`, at mode 0600, on the data volume.
  Anyone who can read that volume, or a backup of it, can send to the receiver as that gateway
  ([`docs/connector/README.md`](docs/connector/README.md)).

## Agents

An assistant connected to a gateway (`docs/agents/`) acts with its person's agent key, and the
gateway, not the tools, decides what that key may do.

- **Text from a node or an operator can steer an agent.** Node names, alarm text, application
  specs and notes are written by whoever controls a node or holds an operator login, and an agent
  reads them as part of the site. That text is data from that person and should be safeguarded
  against prompt injection.
- Read tools are marked read-only and write tools destructive, so a client asks the person before
  a write; a host can run with no write tools at all.
- A key acts as its person, at no more than their role now and never above operator. It works
  for a year and stops after 90 days unused. Give an agent the lowest role that does the job: a
  viewer's key cannot write.

## Scope

This repository's code: the node firmware, the gateway server, the on-site console, the data
model, the mock mesh, the SDK and the reference application. A vulnerability in a third-party
component this repository includes (see `THIRD-PARTY.md`) is in scope when it affects NodeScale.

## Last review

The last full security review of this repository was on 2026-11-19.
