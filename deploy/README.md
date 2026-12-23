<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Running a gateway

This folder builds the gateway's container images and runs them with Docker Compose on a Linux
host: a Raspberry Pi, a small PC, or any machine with Docker. With no radio the gateway runs the
reference application's mock fleet, so the console has nodes to show from the first start.

## Build and run

```bash
deploy/build-images.sh                      # localhost/gateway-server, caddy, tftpd-hpa
sudo mkdir -p /opt/nodescale && sudo chown "$USER" /opt/nodescale
cp deploy/compose.yml /opt/nodescale/
cp deploy/.env.example /opt/nodescale/.env   # then edit it
sudo mkdir -p /var/lib/iot-gateway/data /var/log/iot-gateway /srv/tftp
sudo chown 1000:1000 /var/lib/iot-gateway/data /var/log/iot-gateway /srv/tftp
cd /opt/nodescale && docker compose up -d
```

The console is at `http://<gateway>:8000`. To build on one machine and run on another, write a
release bundle (`deploy/build-images.sh --arch arm64 --bundle OUT`) and `docker load -i
OUT/images.tar` on the gateway; nothing is pulled from a registry.

## Install with install.sh, and the release key

`install.sh` does the steps above on a Raspberry Pi OS (64-bit) or Debian 13 host with systemd,
and sets up the host around them (`install.sh --help` lists every step and option):

```bash
deploy/build-images.sh                       # on the gateway: the images, built here
sudo deploy/install.sh                       # runs them, with the mock fleet
```

By default the gateway trusts the project's keys. On its first run the installer copies the
trust set in `deploy/keys/` (`keys/README.md`) to `/opt/nodescale/trust/`, applies the key
statements there, and prints each project release key's fingerprint: compare them with
`SECURITY.md`, read from the repository's own page. A re-run keeps the trust set the gateway
has, so it never moves back. Images built on the gateway itself have no signature to check.

A bundle built on another machine must be signed by a key the gateway trusts. A bundle the
project's release workflow signed installs with no option. A bundle you build yourself needs
either your own key or `--unsigned`:

```bash
deploy/build-images.sh --arch arm64 --bundle OUT                 # on the build machine
sudo deploy/install.sh --bundle OUT --release-key release.pub.pem    # signed with your key (below)
sudo deploy/install.sh --bundle OUT --unsigned                       # or: checked by nothing
```

With neither, a bundle no trusted key signed is refused before anything is loaded; so is an
`install.sh --registry` release (below). From a tree whose `deploy/keys/` holds no project
release key, `install.sh --bundle` and `install.sh --registry` refuse before they change
anything, and name both options.

`--release-key PEM` is the public half of the key you sign your releases with: a file you make,
not one that comes with this repository. With it, the installer trusts that key alone (the
owner key, as `nodescale-gateway update trust` writes it) before it reads a bundle, installs
only a bundle or a `--registry` release signed by it, and does not install the project's trust
set. A re-run without the
option keeps the owner key. To install a signed bundle:

```bash
firmware/python/tools/sign.py genkey --name release     # once; prints the key's fingerprint
#   -> ~/.config/nodescale/keys/release.pem (keep it there) and release.pub.pem (give it out)
deploy/build-images.sh --arch arm64 --bundle OUT
deploy/sign-release OUT/manifest.json --key ~/.config/nodescale/keys/release.pem --profile production
#   -> OUT/manifest.json.sig
sudo deploy/install.sh --bundle OUT --release-key release.pub.pem   # on the gateway
```

Copy `release.pub.pem` to the gateway beside the bundle, and check the fingerprint the installer
prints against the one `genkey` printed. `sign.py` and `sign-release` need Python with the
`cryptography` package. A key can also be trusted later, or replaced, with
`nodescale-gateway update trust` ("Signing releases" below).

`--unsigned` trusts no key: it installs a bundle, or a `--registry` release, without checking
its signature, says so in capitals, and leaves every update refused until a key is trusted. It
cannot go with `--release-key`. On a gateway that already trusts a key or a trust set, it keeps
them.

To install from a registry, push the images with a release manifest, sign the manifest, and serve
both at an https:// URL (or copy them to the gateway and give a file:// URL):

```bash
deploy/build-images.sh --arch arm64 --registry registry.example.org/gw --push --manifest release.json
deploy/sign-release release.json --key ~/.config/nodescale/keys/release.pem --profile production
#   -> release.json.sig, served beside release.json
sudo deploy/install.sh --registry registry.example.org/gw --manifest https://example.org/gw/release.json \
  --release-key release.pub.pem
```

`--registry` needs `--manifest`, and is refused without it. The manifest must be signed by a key
the gateway trusts, as a bundle must: the owner key (`--release-key`, or one trusted before), else
a release key of the project's trust set; the key statements in `release-keys/` beside the
manifest's URL are applied first, as `nodescale-gateway update` applies them. With no key trusted
it is refused before any change, unless `--unsigned`. The installer checks the manifest's
signature before it reads it, pins each image in `.env` by the digest the manifest gives
(`GATEWAY_SERVER_IMAGE=<repo>@sha256:...`, as `nodescale-gateway update` pins one), and pulls the
images by those digests; with `--unsigned` too.

## Dev defaults

Out of the box the gateway is set up for a bench, not a site:

- **HTTP, not HTTPS.** The console and its sign-in cookie travel in clear on :8000, readable by
  anything on the same network. A new gateway has no certificate of its own to serve.
- **No owner.** The gateway starts with an empty users file (`AUTH_USERS_FILE`, on the data
  volume). Until someone claims it with the one-time setup code `nodescale-gateway setup-code`
  prints, nobody can sign in. No code is ever written to a log or to `install.sh`'s output.
- **The mock fleet.** With `COMPOSE_PROFILES` empty there is no radio and no border router.
- **A published Thread key.** The Thread border router falls back to a key anyone can look up,
  with a warning in its log, so a bench network forms with no setup. Anyone in radio range can
  join a network formed with it. Replace it before a network carries anything:

| Default | Value | Set in | Replace it with |
|---|---|---|---|
| `OT_DEV_NETWORK_KEY` | `6ba0785efbf6c9a9156e2d153ba2faab` | `openthread/entrypoint.sh` | `OT_NETWORK_KEY` in `.env` (32 hex digits), and the same key on the nodes |

`OT_DEV_NETWORK_KEY` is the key node firmware built with the framework's defaults carries.
`install.sh --radio thread` sets a random `OT_NETWORK_KEY` of the gateway's own.

- **No Wi-SUN credentials in the image.** The Wi-SUN border router has no fallback: with no
  `br_key.pem`, `br_cert.pem` and `ca_cert.pem` in `wsbrd/config/` it logs which are missing and
  idles. `install.sh --radio wisun` makes them with `wsbrd/site-ca.sh`: a site CA of the
  gateway's own in `wsbrd/site-ca/` (its key `ca.key`, 0600), and the border router's
  certificate under it. A node built with secure firmware carries no network credential: it
  makes its own key, which never leaves it, and joins once it is enrolled under the site CA (see
  "Enrolling a Wi-SUN node" below). Node firmware built with the framework's defaults carries the
  Wi-SUN stack's published demonstration chain, which this network does not trust. Keep
  `wsbrd/site-ca/` as safe as `.env`: whoever holds `ca.key` can admit any node. To use an
  authority of your own instead, put its three files in `wsbrd/config/` before installing; they
  are kept, and `nodescale-gateway enrol` then needs that authority's `ca.pem` and `ca.key` in
  `wsbrd/site-ca/`, marked for per-node enrolment ("Rotating the site CA" below).
- **No open broker (Zigbee).** The Zigbee overlay's Mosquitto listens on 127.0.0.1 only and
  takes no anonymous client: only Zigbee2MQTT and gateway-server, each by its password in `.env`
  (`ZIGBEE_MQTT_PASSWORD`, `ZIGBEE_MQTT_GATEWAY_PASSWORD`), and gateway-server may publish only
  Zigbee2MQTT's requests. Without both passwords it idles rather than run open.
  `install.sh --radio zigbee` sets a random one for each. The credentials hold while the broker
  runs: a process that takes 127.0.0.1:1883 while it is down could pose as the broker to both
  clients, which have no way to tell without TLS.

### HTTPS with your own certificate

`tls/compose.tls.yml` adds an HTTPS site on port 8443 (`TLS_PORT` in `.env`) with a certificate
you provide; HTTP on :8000 stays. Caddy obtains no certificate itself, so it works on a site
network with no way to the internet.

```bash
mkdir -p /opt/nodescale/tls/certs
cp deploy/tls/compose.tls.yml deploy/tls/tls.caddy /opt/nodescale/tls/
cp fullchain.pem /opt/nodescale/tls/certs/cert.pem    # the certificate, then any intermediates
cp privkey.pem /opt/nodescale/tls/certs/key.pem
chmod 600 /opt/nodescale/tls/certs/key.pem
cd /opt/nodescale && docker compose -f compose.yml -f tls/compose.tls.yml up -d
```

Over HTTPS the session cookie is marked `Secure`, so the browser never sends it back over
plain HTTP; over HTTP it is not, or no one could stay signed in. gateway-server decides from the
request's scheme, which the HTTPS site passes on as `X-Forwarded-Proto` and which gateway-server
believes only from a proxy on the loopback. `TLS_CERT_DIR` in `.env` points at another folder of
`cert.pem` and `key.pem`.

### AI assistants (MCP)

`agent/compose.agent.yml` adds the agent host: an MCP endpoint at `/mcp`, through caddy, for an
AI assistant's client. Each person makes their own agent key in the console (Connect an Agent),
choosing viewer (reads only) or operator (writes too, such as commissioning a node), and pastes
the line the page shows, which holds the URL and the key; rotating or turning off the key in the
same place ends its session at once. The key acts as its person, never above their role now. It
goes only to gateway-server's exchange route; every other call carries the session it maps to.

```bash
cp -r deploy/agent /opt/nodescale/
cd /opt/nodescale && docker compose -f compose.yml -f agent/compose.agent.yml up -d
```

Then paste the line Connect an Agent shows into a terminal on the assistant's computer. For
Claude Code it has this form:

```bash
claude mcp remove -s user nodescale-<site> 2>/dev/null; claude mcp add --transport http -s user nodescale-<site> http://<gateway>:8000/mcp --header "Authorization: Bearer <agent key>"
```

`nodescale-<site>` is the name the gateway gives itself: the `AGENT_SERVER_PREFIX` setting
(`nodescale` by default) and its site name, else its host name, at most 32 characters. The line
removes an entry of that name first, so pasting it again replaces the entry.

The agent host serves `/mcp` only by a name of the gateway's own: a loopback name, an IP
address, or a name in `AGENT_HOST_ALLOWED_HOSTS` in `.env`, which `install.sh` sets to the
host's name and `<name>.local`. A request by any other Host, or from a browser page on another
site (its Origin), is refused 403 before its key is read, so a page cannot rebind its own name to
the gateway's address and use a key the browser holds. Reach the gateway by another name (a DNS
name of your own, say) and add it to the setting, comma-separated.

### Reporting to a receiver

The gateway's outbound connector (experimental) sends a heartbeat and every alarm transition
to a receiver you run, set by an owner through `PUT /api/v1/connector/settings`. It is off
until then. Its settings, the bearer token included, are stored unencrypted in
`/data/connector.json`, mode 0600, on the data volume. The receiver's URL must be `https://`;
`CONNECTOR_ALLOW_HTTP=true` in `.env` accepts `http://`, for a development receiver only.
[`docs/connector/`](../docs/connector/README.md) has what is sent, the settings and an example
receiver.

### The radio

The border routers are built with `deploy/build-images.sh --border-routers`. Each builds an
upstream project from source: wisun-br-linux, under its own licence,
the Silicon Labs Master Software License Agreement, not this repository's; and OpenThread. Each takes
minutes on its own architecture and about an hour under emulation.

**Wi-SUN.** Set `COMPOSE_PROFILES=radio` and `BORDER_ROUTER=wsbrd` in `.env`, which starts
wisun-br and tftpd-hpa beside the rest, and copy `deploy/wsbrd/` to `wsbrd/` beside
compose.yml. Give the network its name in `wsbrd/config/wsbrd.conf` (`network_name`) and its
certificates in `wsbrd/config/` (above). The radio co-processor is on `/dev/ttyACM0`
(`uart_device`). tftpd-hpa starts only once the host rule that keeps TFTP to the mesh is loaded
("TFTP from the mesh only", below; `install.sh` loads it).

**Enrolling a Wi-SUN node.** A node with secure firmware joins only once it holds a certificate
from the site CA, and it makes the key for that certificate itself: the key never leaves the
node, so no person or tool ever handles it, and one node's key admits no other. With the node on
a USB cable, type `cred csr` at its console; it prints one line, `csr <base64>`, its certificate
request. On the gateway, as root:

```bash
nodescale-gateway enrol --eui <the node's EUI-64> < reply.txt
```

where `reply.txt` holds the node's reply (the whole console output is fine, with one `csr`
line). `cred` at the node's console shows its EUI-64. It checks the request (its signature, a
P-256 key, and a subject that is the node's EUI-64, which `--eui` must match), signs it, records
it in `wsbrd/site-ca/issued.txt` (the date, the EUI-64, the certificate's serial number and the
SHA-256 of the node's public key), and prints the lines to type back at the node's console:
`cred put ca ...` and `cred put cert ...` pieces, then `cred apply`. A node the record already
holds is refused unless `--force` is given: its earlier certificate stays valid, so a second one
is a choice to make knowingly.
The node checks that the certificate is for its own key and chains to the CA, stores both, and
rejoins. `cred` at its console shows `state=enrolled`. The credential stays through restarts and
firmware updates; `cred wipe` and `nv reset` remove it, and the node is then enrolled again.
Enrolling again replaces it, under any CA: whoever holds a node's USB cable can do that, as they
can set its site key, so the cable is the trust boundary. Neither the request nor the lines carry
a secret: the certificate and the CA are public, and only `ca.key` must stay on the gateway.

**Rotating the site CA.** A certificate the site CA signed stays valid until the CA is replaced:
there is no revocation. Rotate the CA when its key may have left the gateway, when a node with a
certificate is lost, or when `nodescale-gateway enrol` refuses the CA. It signs nodes only under
a CA marked for per-node enrolment (`per-node-only` in `wsbrd/site-ca/`, holding the SHA-256 of
that CA's certificate), which `install.sh` and `rotate-ca` write into each CA they make. A CA
without it may be one that issued a device certificate and key for every node of the network to
share (`wsbrd/site-ca/node/`), built into the node images; any image built with it still joins under that CA, so it is rotated before any
node is enrolled (`install.sh` warns). As root:

```bash
nodescale-gateway rotate-ca
cd /opt/nodescale && docker compose restart wisun-br
```

`rotate-ca` moves the old CA and the border router's credentials to
`wsbrd/site-ca.retired-<time>/` and makes a new CA and border router certificate; a failure on
the way puts the old ones back. It does not restart `wisun-br`, since that re-forms the mesh:
until you restart it, the running border router still trusts the old CA and keeps every node it
admitted. wsbrd keeps each joined node's keys in `wsbrd/storage/`, so a node it knows would
rejoin without showing a certificate; when `wisun-br` restarts under a different CA (or on
storage not yet stamped with one), its entrypoint clears that storage first. The mesh then
re-forms under the new CA, and no node is admitted until it is enrolled again. A node that was
joined before the restart may not notice it for a long while: it goes on routing for the old
network, and a node enrolling within its reach can try to authenticate through it and stall
there (on the bench, until that node was restarted). So restart or power-cycle every node once
`wisun-br` is back, then enrol each node as above. Then delete the retired folder, which holds
the old CA's key (and the shared device key, if there was one).

`rotate-ca` and `enrol` refuse when `wsbrd/config/ca_cert.pem` is not the CA in
`wsbrd/site-ca/`, or when `wsbrd.conf` names its own `key`, `certificate` or `authority`: wsbrd
then trusts that authority, not the site CA, and it is yours to rotate. To enrol nodes under an
authority of your own, put its `ca.pem` and `ca.key` in `wsbrd/site-ca/` and, once you are sure
it never issued a key that nodes share, mark it with its certificate's SHA-256 (the marker names
the CA it marks, so a CA put in its place later is not marked):

```bash
cd /opt/nodescale/wsbrd/site-ca
openssl x509 -in ca.pem -outform DER | openssl dgst -sha256 -r | cut -d' ' -f1 > per-node-only
```

**Thread.** Add `openthread/compose.thread.yml`, with `BORDER_ROUTER=openthread` and the
network's `OT_NETWORK_NAME` and `OT_NETWORK_KEY` in `.env`, and copy `deploy/openthread/` to
`openthread/` beside compose.yml:

```bash
docker compose -f compose.yml -f openthread/compose.thread.yml up -d
```

The channel is chosen once, when the network is formed; a stored network keeps its channel.
`OT_CHANNEL` wins: set, the network forms on exactly that channel, with no scan, whether or not
it is in `OT_CHANNELS`. Unset, the entrypoint takes the quietest of `OT_CHANNELS` (default
`15 20 25`) by an energy scan. Either way it reads the channel back from the daemon before Thread
starts and refuses a network on any other (it clears the storage and exits, and the restart forms
again), and its `Thread started on channel N` line is the channel the daemon holds. The control
socket opens to gateway-server only once Thread has started: ot-daemon serves one session at a
time, and gateway-server's polls would cut the forming commands short.

**Zigbee.** Zigbee runs with no mesh of the gateway's: Zigbee2MQTT drives the coordinator, and
the zigbee pack's API and console page read its devices over MQTT
([`packs/zigbee/README.md`](../packs/zigbee/README.md)). Add `zigbee/compose.zigbee.yml`, copy
`deploy/zigbee/` to `zigbee/` beside compose.yml, and write the 2.4 GHz radio's file
(`/opt/nodescale/radio/2p4ghz.conf` on an installed gateway), owned by uid 1000 since
gateway-server rewrites it from the console, and set the broker's two passwords,
`ZIGBEE_MQTT_PASSWORD` and `ZIGBEE_MQTT_GATEWAY_PASSWORD`, in `.env` to two random values of
letters and digits (`openssl rand -hex 24` makes one):

```bash
printf 'PROTOCOL=zigbee\nCHANNEL=25\n' > radio/2p4ghz.conf
docker compose -f compose.yml -f zigbee/compose.zigbee.yml up -d
```

`install.sh --radio zigbee` does all of it. The coordinator's port, adapter type, baud rate and
flow control are `ZIGBEE_SERIAL_PORT`, `ZIGBEE_ADAPTER`, `ZIGBEE_BAUD` and `ZIGBEE_RTSCTS` in
`.env` (default: an `ember` coordinator on `/dev/ttyACM0` at 115200, no flow control). The two
images, Zigbee2MQTT (GPL-3.0) and Eclipse Mosquitto, are their projects' own, pulled from Docker
Hub and pinned by digest (`THIRD-PARTY.md`), so the first start needs the network. Pick
`CHANNEL` once, clear of the site's Wi-Fi: a new channel makes every device join again. The
overlay runs no Thread border router, so the console's switch of the 2.4 GHz radio to Thread
needs the Thread overlay given as well.

zigbee2mqtt is given the coordinator's device and no other device of the host's, so it cannot
open the gateway's other radios. Docker looks the device up each time it starts the container:
with no coordinator at `ZIGBEE_SERIAL_PORT`, every other service starts and zigbee2mqtt does
not, and Docker does not try again. So `install.sh --radio zigbee` adds a udev rule,
`/etc/udev/rules.d/99-nodescale-zigbee.rules`, that names the coordinator (by its kernel name,
or by its `/dev/serial/by-id/` link when `ZIGBEE_SERIAL_PORT` is one) and, each time it appears,
runs `nodescale-gateway zigbee-coordinator` through `nodescale-zigbee-coordinator.service`. That
starts zigbee2mqtt if it is down, and restarts it if the device it holds is no longer the
coordinator's (a replug under new device numbers). It runs at boot too, after Docker, so a
coordinator that shows up after Docker started its containers still gets zigbee2mqtt. Name a
USB coordinator by its `/dev/serial/by-id/` link: replugged while zigbee2mqtt still holds it, it
comes back under a new kernel name (`ttyACM1` for `ttyACM0`), which only the link follows;
`install.sh` names the link when `ZIGBEE_SERIAL_PORT` is a kernel name that has one. The rule
names the port `.env` gave as `install.sh` ran, and nothing rewrites it later: after changing
`ZIGBEE_SERIAL_PORT`, run `install.sh --radio zigbee` again. Until then `nodescale-gateway
status`, and the hook in the journal, warn that the rule names another port. The hook starts a
zigbee2mqtt stopped by hand too, since Docker cannot tell that from one that could not start. It
reads the device zigbee2mqtt holds with the image's `stat`; when it cannot, it leaves a running
zigbee2mqtt running and says so in the journal, rather than restart it at every event. A paused
zigbee2mqtt it leaves paused, and one restarting under its restart policy it leaves to Docker,
which gives it the device as it starts; the journal says which.
`install.sh --radio zigbee` stops before any of it when no coordinator is there at all.

With no radio device at the configured path, the border routers log `no radio device at <path>;
idle` and wait, rather than restart in a loop. A gateway with more than one radio can
name each one's settings in a radio file (`radio/radio-config.sh` says how) and give the
service its radio's name in `RADIO`.

### TFTP from the mesh only

tftpd-hpa shares the host's network and listens on UDP 69 on every address, and nodes fetch
firmware images from it by file name. A host rule, loaded by `host/nodescale-tftp-mesh-only`, lets
TFTP requests in only from the mesh and the loopback. A request from any other interface (the
LAN, a VPN, a routed IPv6 address) is dropped, over IPv4 and IPv6. The mesh interfaces are the
border routers':

| Interface | Name | Where it is set |
|---|---|---|
| Wi-SUN | `tun0` | `tun_device` in `wsbrd/config/wsbrd.conf` |
| Thread | `wpan0` | `OT_INTERFACE` in `openthread/entrypoint.sh` (its default; compose does not set it) |

Both names are fixed: wisun-br's entrypoint and gateway-server expect them too, so a change to
either means changing the script's `MESH_IFACES` as well (`tests/test_tftp_mesh_only.sh` fails
when they disagree). `sudo nodescale-tftp-mesh-only --print` shows the rule it loads.

The rule fails closed. The script writes a marker, `/run/nodescale-tftp/loaded`, only once nft
has loaded the rule, and the unit removes it when it stops or fails. compose.yml mounts that folder into tftpd-hpa and sets
`TFTP_RULE_MARKER`, and tftpd-hpa refuses to start without the marker, so a rule that failed to
load at boot means no TFTP rather than TFTP on every interface. Docker's restart policy tries
again, so tftpd-hpa starts within a minute of the rule loading. A tftpd-hpa already running when
the marker goes turns unhealthy. The refusal needs both this compose.yml and a tftpd-hpa image
built from this tree: an older image ignores `TFTP_RULE_MARKER`, so a `TFTPD_IMAGE` or
`TFTPD_HPA_DIGEST` in `.env` pinning one runs unguarded if the rule fails.

`install.sh` installs nftables and the script (`/usr/local/sbin/nodescale-tftp-mesh-only`), and
runs it with `nodescale-tftp-mesh-only.service` before the stack starts, at every boot before
Docker, and whenever `nftables.service` starts, restarts or reloads (its ruleset flushes every
table). A re-run of `install.sh` loads it again if it is gone or its marker is missing.
`nodescale-gateway status` says whether it is loaded, and exits 1 when it is not. Without
the installer, do the same by hand before the radio profile starts tftpd-hpa:

```bash
sudo apt-get install -y nftables
sudo install -m 755 deploy/host/nodescale-tftp-mesh-only /usr/local/sbin/
sudo install -m 644 deploy/host/systemd/nodescale-tftp-mesh-only.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now nodescale-tftp-mesh-only.service
sudo nft list table inet tftp_mesh_only       # shows the rule
```

The rule matches interfaces by name, so it holds before the mesh interface exists and across a
border router restart or a new mesh prefix. It filters only the request port: tftpd answers each
request from a port of its own, and a transfer starts only from a request that got through. Its
table is its own, so an accept in another table (Docker's, a VPN's) never lets a request past it.

The rule trusts both mesh names on every gateway, whether or not that border router runs. A VPN
on the gateway must use another device name: OpenVPN's default `tun` device takes `tun0` when it
is free, which on a gateway without Wi-SUN would let every VPN peer reach TFTP. Set `dev tun1`
(or a name of your own) in its configuration.

## The host command

`host/nodescale-gateway` (installed as `/usr/local/bin/nodescale-gateway`) reads the gateway's
`compose.yml` and `.env` in `/opt/nodescale` (another folder: `NODESCALE_DIR`).

```bash
nodescale-gateway status                 # each service's state and health, the console, the version, the release keys, the last update
nodescale-gateway logs                   # every service's last 200 lines
nodescale-gateway logs gateway-server -f # one service's, following
nodescale-gateway setup-code             # a new one-time code to claim the gateway, or recover its owner
nodescale-gateway setup-code status      # whether it has an owner and a code waits to be used
nodescale-gateway zigbee-coordinator     # start zigbee2mqtt on its coordinator (udev runs it when the coordinator appears)
nodescale-gateway enrol --eui EUI64 < reply.txt  # sign a Wi-SUN node's cred csr reply under the site CA (as root)
nodescale-gateway rotate-ca              # a new Wi-SUN site CA; then restart wisun-br and enrol every node (as root)
nodescale-gateway radio probe 2p4ghz     # whether a HAT radio's bootloader answers
nodescale-gateway radio flash subghz <image.gbl>  # write an image to a HAT radio
```

`status` exits 0 when every service is running (and healthy, where it has a healthcheck) and the
console answers `/api/health` through caddy, and 1 otherwise, so a monitor can run it.

### Flashing the HAT's radios

A WP2 HAT on the gateway has two radios, each with its own UART to the Raspberry Pi, a reset
line and a boot line, and each runs a radio co-processor (RCP) behind an XMODEM bootloader:
`subghz`, the FG25 (Wi-SUN), and `2p4ghz`, the MG24 (Thread or Zigbee). `nodescale-gateway
radio` flashes them from the gateway with no debug probe. It stops the services that hold the
radio's UART (wisun-br for `subghz`; openthread and zigbee2mqtt for `2p4ghz`) and runs
`nodescale-radio` (installed beside it by `install.sh`; it needs python3 and libgpiod v2's
`gpioset` and `gpioget`, the `gpiod` package on Debian 13 and Raspberry Pi OS).

```bash
nodescale-gateway radio probe 2p4ghz                      # the bootloader's version, then the RCP again
nodescale-gateway radio flash 2p4ghz wp2_mg24_rcp_ot.gbl  # switch the MG24 to a Thread RCP
nodescale-gateway radio flash subghz wp2_fg25_rcp_wisun.gbl
```

The images are built with `firmware/build.sh <project>` and made into GBL files with Simplicity
Commander:

```bash
commander gbl create wp2_mg24_rcp_ot.gbl --app wp2_mg24_rcp_ot.s37              # an RCP, or the relay
commander gbl create wp2_mg24_boot_rcp-bootloader.gbl --bootloader wp2_mg24_boot_rcp-crc.s37
```

`flash` writes any GBL the radio's bootloader takes, so it switches a radio between RCPs (Thread
and Zigbee on the MG24) and puts a newer build on either. A gateway with the secure profile
needs images signed with its key, and its bootloaders refuse others. A refused or interrupted
image leaves the radio in its bootloader with no image to run, since the bootloader writes the
image as it receives it: flash a good one.

An MG24 that runs the standalone node image (`wp2_mg24_app` over `wp2_mg24_boot_app`, as a WP2
node is built) has no bootloader the Pi can reach: that one listens only on the link to the
FG25. `convert` puts an RCP bootloader and an RCP on it from the gateway, through the FG25:

```bash
nodescale-gateway radio convert --relay wp2_fg25_hat_relay.gbl \
    --bootloader wp2_mg24_boot_rcp-bootloader.gbl --rcp wp2_mg24_rcp_ot.gbl \
    --subghz wp2_fg25_rcp_wisun.gbl
```

It flashes the FG25 with a relay between the Pi's UART and the MG24's, asks the MG24's
application through it to enter its bootloader, sends that bootloader `wp2_mg24_boot_rcp` as an
upgrade (made with `commander gbl create --bootloader`, of a higher version than the node
bootloader's; `convert` checks the file first), flashes the RCP through the new bootloader,
and flashes the FG25 back with `--subghz`, after a failure too. It takes a few minutes and stops the
Wi-SUN network meanwhile. An MG24 that is blank, or whose application does not answer the FG25, cannot
be reached from the Pi, since the HAT takes neither chip's SWD to the header: it needs
`wp2_mg24_boot_rcp` flashed once with a debug probe on its Tag-Connect (J9), and `flash` after
that.

**Putting things back.** After every radio command, however it ended, one restore step puts the
HAT and the gateway back: the reset and boot lines of the radios the command drove are inputs
again (to the HAT's pull resistors; a `gpioset` left holding one is ended first), each of those
radios is reset to run its image, and the services the command stopped are started again. The
command names those radios and services in `radio-stopped` beside `.env`, synced to disk,
before it stops any, and runs the work and the restore in a supervisor in a session of its own:
a dropped SSH session ends neither (the output is lost; to keep it, run the command detached
with its output in a file), unless logind is set to end a closed session's processes
(`KillUserProcesses=yes`, off by default). Ctrl-C sends a TERM to the tool alone while it runs:
`probe` and `flash` stop, `convert` runs on to its end, since one stopped part-way could leave
an MG24 that needs a probe, and nothing interrupts the restore (a Ctrl-C in the moment before
the tool starts is lost, and the work runs on). A KILL or a power cut can stop the restore from
running and leave `radio-stopped` behind, which `nodescale-gateway status` reports: the next
radio command restores first, or run `nodescale-gateway radio restore`. A radio whose restore
fails keeps its services stopped, so the next restore can reset it. Only one radio command runs
at a time. Nothing else can take a radio meanwhile: before it lists the services to stop, the
command puts a busy file for each radio it drives in `radio-busy/` beside `.env`, which the
three radio services see, and their entrypoints wait while their radio's file is there. A
start from the console ("Start mesh radio"), gateway-server, `zigbee-coordinator` or a reboot
gives a container that waits, holding no serial port and pulsing no reset, and goes on once
the restore has reset its radio and removed the file. A radio whose restore fails keeps its
file, as do its services their wait, until `nodescale-gateway radio restore` succeeds, and a
command killed just after it wrote the files leaves them too; `nodescale-gateway status`
reports either. A radio service container created before `radio-busy/` was added to the
compose files would not wait, so the command refuses to run until it is recreated (`docker
compose up -d --force-recreate <service>` in the gateway's folder, or install.sh again).

The restore puts back the lines and the services, not an image. A flash cut short leaves the
radio in its bootloader with part of an image, and flashing it again recovers it. A `convert`
cut short is recovered by the step it stopped at: `flash subghz` if the FG25 was left on the
relay, `flash 2p4ghz` if the MG24 has its new bootloader but no RCP, and `convert` again if the
node bootloader still answers.

A line that libgpiod's `gpioset` set and then released stays an output at its last level, and a
boot line left high sends its radio to its bootloader at every reset (wsbrd: "RCP is not
responding"). After driving one by hand, make it an input again with `gpioget <line>`.

## The site key, and what to back up

The gateway signs every application bundle uploaded to it with its **site key**, and a secure
node installs only bundles that key signed. The key is
`/var/lib/iot-gateway/data/keys/site.key` (0600, uid 1000), made at the first upload. Nothing
backs it up for you: `update` copies `.env` and the database, not the key folder. Lose it with no
copy, and every secure node needs a new key typed at its USB console.
[`docs/site-key.md`](../docs/site-key.md) has the backup and restore commands, what a lost key
costs, and how to replace one. Keep a copy of `.env`, `wsbrd/site-ca/` (Wi-SUN) and the key
folder off the gateway.

## Updating

`host/nodescale-gateway update` moves the gateway to a release, one service at a time, with no
hosted service involved. Install it as `/usr/local/bin/nodescale-gateway`, with the gateway's
`compose.yml` and `.env` in `/opt/nodescale` (another folder: `NODESCALE_DIR`).

```bash
nodescale-gateway update check --manifest https://example.org/gateway/release.json
nodescale-gateway update apply --manifest https://example.org/gateway/release.json
nodescale-gateway update apply --bundle /media/usb/release     # offline: manifest.json + images.tar
nodescale-gateway update status                                 # the newest job's record
```

A release is a signed manifest: `build-images.sh --registry R --push --manifest release.json` writes
one (`gateway-release/1`: the version, the architecture, and each image's reference and
registry digest) for you to serve at an https:// URL, and `--bundle` writes the offline kind,
a folder of `manifest.json` and `images.tar`. For each service the release changes, apply:

1. applies the key statements beside the release, then checks the manifest's signature with
   the gateway's trusted release keys ("Signing releases" below), before it reads anything from
   it: an unsigned manifest, one changed after signing, or one signed by a key the gateway does
   not trust is refused (exit 3) and nothing is pulled or loaded. A bundle's manifest gives
   `images.tar`'s SHA-256, so the signature covers the images too: a changed `images.tar` is
   refused the same way;

2. checks there is room (`UPDATE_MIN_FREE_MB`, 1024) and that every container matches the
   compose files (a hand edit since the last `docker compose up` is drift, and stops it);
3. pulls the image by digest, or loads the bundle (no tag the gateway already has moves);
4. for gateway-server, reads the database's migration heads and the new image's: an image older
   than the database is refused, since it would not start on it, unless `--restore-from <job>`
   names an update whose database backup is at that image's head. It then backs the database up;
5. pins the image in `.env` (`<SVC>_IMAGE`), and checks with a dry run that only that one
   container would change;
6. recreates the container and waits for its healthcheck (`UPDATE_VERIFY_TIMEOUT_S`, 420 s).

If anything fails after the pin, `.env` goes back byte for byte, the previous image is started
again, and the database is restored if the new image migrated it. It stops at the first
service that fails. It never touches wisun-br or openthread: replacing a border router
re-forms the mesh, so those move with their radio, by hand. It updates agent-host only on a
gateway that runs the agent overlay (`agent/compose.agent.yml`); elsewhere it leaves it alone.

Each job's record is in `/opt/nodescale/updates/<job>/` (`state.json`, `job.log`, the `.env`
and database backups), and every state any job passed through in `updates/history.jsonl`.
`updates/` and each job's folder are 0700 and every file in them 0600, whatever `.env`'s own
mode: the backups hold `.env`'s secrets and the database.
Exit codes: 0 done or nothing to do, 1 a job failed (rolled back where it had started), 2 a
usage error, 3 refused before any change, 4 no such job.

### Signing releases, and which key a gateway trusts

A release is signed with `deploy/sign-release` (needs Python with `cryptography`), after the
manifest is final:

```bash
firmware/python/tools/sign.py genkey --name release        # once: a P-256 key outside the repository
deploy/sign-release release.json --key ~/.config/nodescale/keys/release.pem --profile production
#   -> release.json.sig: serve it beside release.json (<URL>.sig), or keep it beside a bundle's
#      manifest.json as manifest.json.sig
```

The signature is ECDSA P-256 over the manifest's bytes. `--key` goes through the same signer
as firmware signing: a local key file, or a Cloud KMS key version (`gcpkms:...`), which the
project's release workflow uses. The production profile refuses any key whose private half has
been published.

A gateway trusts one of two things:

- **An owner key**, the public half of your own release key, at
  `/opt/nodescale/release-key.pub.pem` (`UPDATE_TRUSTED_KEY` in `update.conf` names another
  file). When it is there it is the only trusted key, and the project's keys are not used.
  To trust one, or replace it:

  ```bash
  nodescale-gateway update trust release.pub.pem    # prints the key's fingerprint; compare it
  ```

  It refuses anything that is not a P-256 public key, a private key included, and a key on the
  trust set's refused list. Check the fingerprint it prints against the one `sign.py genkey` or
  `sign-release` printed for the key.
- **The project trust set** in `/opt/nodescale/trust/`, which `install.sh` copies from
  `deploy/keys/`: up to four release keys, any of which may sign a release, and three root keys,
  held offline by different people, which sign only key statements. A release must verify with
  one of the release keys not on the refused list; with none, every update is refused.

The project trust set changes by **key statements**: `release-keys/<N>.json`, the set's next
version, with its signatures in `<N>.json.sigs`. A statement is valid when it is exactly the next
version and 2 of the root keys the gateway holds signed it; one that changes the root keys or the
threshold also needs its own new threshold of its new root keys. A release carries the project's
statements beside it (in a bundle's `release-keys/`, or `release-keys/` beside the manifest's
URL), and `update check` and `update apply` apply them, in order, before they check the
manifest's signature, so a release signed by a newly added key verifies. A statement that is
there but not valid refuses the update (`bad_key_statement`, exit 3), and nothing changes: the
whole chain applies, or none of it. The maintainers make and sign statements with
`deploy/sign-keys` (`deploy/keys/README.md`).

```bash
nodescale-gateway update keys                           # which keys this gateway trusts, and why
nodescale-gateway update keys --bundle /media/usb/release   # apply the statements beside a release
nodescale-gateway update keys --manifest https://example.org/gateway/release.json
```

A gateway that never receives a statement keeps trusting the keys it has; one with an owner key
ignores statements altogether.

Five systemd units in `host/systemd/` go in `/etc/systemd/system/`:

| Unit | What it does |
|---|---|
| `nodescale-update-recover.service` | At boot, `update recover`: an update a shutdown or power cut interrupted is finished if its new image turns healthy, and rolled back if not |
| `nodescale-update.timer` | Daily, `nodescale-update.service`: `update scheduled` |
| `nodescale-update.service` | Checks the release `UPDATE_MANIFEST_URL` names, and applies it only when `UPDATE_AUTO_APPLY=true` |
| `nodescale-tftp-mesh-only.service` | At boot, before Docker, runs `nodescale-tftp-mesh-only`: TFTP from the mesh only, and tftpd-hpa refuses to start until it has ("TFTP from the mesh only", above) |
| `nodescale-zigbee-coordinator.service` | Run by `99-nodescale-zigbee.rules` each time the Zigbee coordinator appears, and at boot after Docker: `nodescale-gateway zigbee-coordinator` ("Zigbee", above) |

Both settings are in `update.conf` beside compose.yml (`host/update.conf.example`), not in
`.env`, because gateway-server reads all of `.env`. Out of the box the timer checks nothing;
with a URL set it checks and logs what it found (`journalctl -u nodescale-update`), and applies
only once you turn that on.

## What runs

| Service | Listens on | What it does |
|---|---|---|
| caddy | :8000 (and :8443 with TLS) | The reverse proxy; the maintenance page while gateway-server is down |
| gateway-server | 127.0.0.1:8080 | The gateway server, its API and its console |
| docker-proxy | 127.0.0.1:2375 | The narrow Docker API gateway-server restarts wisun-br through |
| agent-host | 127.0.0.1:8090 (agent overlay) | The MCP endpoint for AI assistants, at /mcp through caddy |
| wisun-br | (radio) | The Wi-SUN border router |
| openthread | (Thread overlay) | The Thread border router |
| zigbee2mqtt | (Zigbee overlay) | Zigbee2MQTT, on the Zigbee coordinator |
| mosquitto | 127.0.0.1:1883 (Zigbee overlay) | The MQTT broker between Zigbee2MQTT and gateway-server |
| tftpd-hpa | UDP 69, from the mesh only (radio) | Firmware images for nodes |

Every service is host-networked and logs to journald (`journalctl CONTAINER_NAME=caddy`).
AGENTS.md has the rules for changing anything here.
