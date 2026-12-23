<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo/logo-dark.svg">
    <img src="docs/assets/logo/logo-light.svg" alt="NodeScale" width="360">
  </picture>
</p>

<h3 align="center">Secure, multi-protocol, vendor-agnostic IoT framework</h3>

<p align="center">
  <a href="LICENSE"><img alt="License: Apache-2.0, no CLA" src="https://img.shields.io/badge/Apache--2.0-no%20CLA-007ec6"></a>
  <a href="#status"><img alt="Status: active" src="https://img.shields.io/badge/status-active-2ea44f"></a>
  <a href="#ports-today"><img alt="First ports: Wi-SUN, Thread" src="https://img.shields.io/badge/first%20ports-Wi--SUN%20%C2%B7%20Thread-555"></a>
  <a href="docs/agents/tools.md"><img alt="MCP: 8 tools" src="https://img.shields.io/badge/MCP-8%20tools-d97757"></a>
</p>

<p align="center">
  <a href="#run-it-in-two-commands">Run it</a> ·
  <a href="#for-ai-agents">For AI agents</a> ·
  <a href="#write-a-node-app">Write a node app</a> ·
  <a href="docs/architecture.md">Architecture</a> ·
  <a href="SECURITY.md">Security</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

NodeScale is a secure, multi-protocol, and vendor-agnostic IoT framework. It scales to thousands of
nodes, with edge gateways supporting offline or cloud-connected operation, and is built for agentic
development from top to bottom. It is battle-tested on large utility-scale networks, with thousands
of hours of field test time.

Each node runs the NodeScale core over Wi-SUN or Thread. On a board with the MicroPython VM, your app
runs on top of the core, and where the board also provides BLE, an app can hear nearby BLE sensors
and tags ([what each board runs today](#on-the-reference-implementation)). The gateway keeps a live
twin of every node, raises alarms and ships signed firmware updates, and people and AI agents work
with it through its web console and its MCP server. The gateway can also run Zigbee in place of
Thread, for off-the-shelf devices that are not NodeScale nodes
([`packs/zigbee/`](packs/zigbee/README.md)). To try NodeScale on real radios, see
[Firia's evaluation kit](https://firia.com/hardware/evaluation-kit).

<p align="center">
  <img src="docs/assets/architecture-stack.svg" alt="NodeScale architecture: nodes in a radio mesh, an edge gateway on site, people and agents over LAN, SCADA or the internet" width="880">
</p>

## Run it in two commands

No hardware needed. The reference application is a temperature and humidity sensor, on ten
simulated nodes that speak the same protocol a real node does. Want it on real hardware? [Firia's
evaluation kit](https://firia.com/hardware/evaluation-kit), a gateway and a node with this sensor,
runs the same demo out of the box: the quickest way to try NodeScale on real radios, even if you
will port it to your own hardware later.

You need Linux or macOS with git, make, a C compiler, the OpenSSL development headers
(`libssl-dev` on Debian and Ubuntu, `openssl@3` from Homebrew on macOS; the firmware's host tests
link against them), [uv](https://docs.astral.sh/uv/) and Node 22.14 or later; run
`corepack enable` once so the repository's own pnpm is used. Then:

```bash
git clone https://github.com/nodescale-dev/nodescale && cd nodescale
make setup   # install the web workspace and the gateway server's environment from their locks
make demo    # build, then serve the console and the agent endpoint on http://localhost:8000
```

The gateway software ships with no user. While it runs, claim it from a second terminal:

```bash
cd gateway/gateway-server && uv run gw-setup-code new
```

That prints a one-time code. Open `http://localhost:8000`, enter it, and choose the owner's name
and password. All ten nodes appear within about twenty seconds of the gateway server starting.
`make demo DEMO_PORT=9000` moves it to another port, and
[`packs/demo/docs/walkthrough.md`](packs/demo/docs/walkthrough.md) follows one reading from the
sensor to the console.

## Why NodeScale

- **Writes that report back.** The console and the MCP endpoint change nodes through the gateway
  software, and the `landed` tool reports each write as landed, pending, stuck, offline or failed.
- **The whole system on your laptop.** `make demo` runs the gateway software, the console, the
  agent endpoint and a simulated mesh, with no hardware.
- **Fleet updates built in.** Firmware and app bundles go to one node or to many at once over
  multicast. A secure build installs only signed images, and a node whose new core never
  confirms itself goes back to the one before it
  ([`MulticastUpdate.md`](firmware/docs/MulticastUpdate.md),
  [`Security.md`](firmware/docs/Security.md)).
- **One data model.** [`shared/features_desc.py`](shared/features_desc.py) generates the node's
  C tables and the modules an app imports, and is the gateway software's decoder. An app bundle carries
  its own feature sets, so a new reading reaches the console with no release of the gateway software.
  The core's `pwr` set reports a battery generically, and a pack brings a device's own charging
  and power behavior.
- **Ports, not assumptions.** The core reaches its chip and its network only through port
  headers, and the gateway software reaches nodes over plain IPv6, UDP and CoAP.
- **Local first.** The gateway software needs no hosted service, and the console loads no fonts
  or map tiles from off the gateway ([`check-external-assets.mjs`](gateway/scripts/check-external-assets.mjs)).
- **Open for good.** Apache-2.0 with no contributor license agreement, so what you contribute
  stays under the license you gave it, and a written promise never to relicense
  ([`GOVERNANCE.md`](GOVERNANCE.md)).

## For AI agents

There is no hosted instance. Run the demo and point any MCP client that speaks Streamable HTTP at
`http://localhost:8000/mcp`. On a gateway, the agent overlay
(`deploy/agent/compose.agent.yml`, [`deploy/README.md`](deploy/README.md)) adds `/mcp`.

- **The gateway software decides what a key can do.** An agent key is a person's own key. It acts at the
  lowest of their role now, the cap chosen when the key was made (viewer or operator) and
  operator. A write the role refuses comes back as the tool's error.
- **Writes are marked destructive.** `set` and `invoke` carry MCP's `destructiveHint`, so a
  client that honors it asks the person before each write; the gateway software does not wait
  for that confirmation itself. One call reaches at most 50 nodes.
- **Every write is tracked to its node** with `landed`.

| Read | Write |
|---|---|
| `start` (call it first) · `guide` · `nodes` · `landed` · `alarms` · `history` | `set` property values · `invoke` an operation: `identify`, `acknowledge-alarms`, `clear-returned-alarms`, `rename`, `put-in-service` |

**Connect Claude Code.** Sign in to the console, open **Connect an Agent**, choose **Look only**
or **Look and make changes**, press **Create my key**, and paste the line the page shows. It
removes any entry of the same name, then adds this one:

```sh
claude mcp add --transport http -s user nodescale-<site> http://localhost:8000/mcp --header "Authorization: Bearer <agent key>"
```

**Without a browser**, on the demo: claim the gateway software with the code from `gw-setup-code new`,
then make a key from that session. The key is `data.token` in the reply.

```bash
curl -c jar -H 'content-type: application/json' http://localhost:8000/api/v1/setup/claim \
  -d '{"code":"<code>","username":"owner","password":"<password>"}'
curl -b jar -H 'content-type: application/json' http://localhost:8000/api/v1/me/agent-key \
  -d '{"cap":"viewer"}'
```

Then ask: "Which sensors are reading warmest?", "Are any alarms active, and on which nodes?",
"Set the sample interval on one sensor to 30 seconds and tell me when it lands." The Claude Code
plugin in [`agent-plugin/`](agent-plugin/README.md) adds a skill that starts with `start`, reads
before it writes and confirms every write. [`docs/agents/README.md`](docs/agents/README.md)
covers keys and roles, and [`docs/agents/tools.md`](docs/agents/tools.md) every tool, operation
and guide topic.

<details>
<summary><b>Are you an agent reading this file? Start here.</b></summary>

```yaml
nodescale:
  is: an open-source platform for fleets of mesh-connected microcontroller nodes, run from an on-site gateway
  license: Apache-2.0
  hosted_instance: none
  run_the_reference_application: [make setup, make demo]   # serves http://localhost:8000
  claim_the_gateway: cd gateway/gateway-server && uv run gw-setup-code new
  mcp:
    url: http://localhost:8000/mcp        # on a gateway: add deploy/agent/compose.agent.yml
    transport: streamable-http
    auth: "Bearer <agent key: the console's Connect an Agent page, or POST /api/v1/me/agent-key from a signed-in session>"
    key_caps: [viewer, operator]          # a key never acts above its person's role now
  tools:
    read: [start, guide, nodes, landed, alarms, history]
    write: [set, invoke]                  # destructiveHint; at most 50 nodes per call
  rules:
    - call start first
    - read the guide topic writing-and-landing before the first write
    - confirm every write with landed
  change_the_code:
    - read AGENTS.md, and the AGENTS.md of the folder you change
    - keep make test passing
    - write for a reader who has only this repository
  add_a_reading_to_a_node: docs/adding-a-property.md
```

</details>

## Write a node app

An app is MicroPython: `main.py`, an `app.json`, a `spec.json` with each reading's label and
unit, and the feature sets it declares in `sets/<name>.json`. The SDK makes one, tests it on your
laptop against fakes of the node's modules on a virtual clock, checks it against the node's
limits and builds the bundle the gateway software installs:

```bash
uv venv && . .venv/bin/activate
uv pip install "./firmware/python/sdk[test]"
nodescale app new climate      # a new app in ./climate, with a test
nodescale app test climate     # its tests, on a virtual clock
nodescale app check climate    # everything that would stop it on a node
nodescale app build climate    # ./climate-0.1.0.fpk
```

Upload the bundle on the console's firmware page, or with `nodescale app deploy`. The gateway
software learns the app's feature sets from the bundle, and the console shows each new reading with its
label and unit.

<details>
<summary>The code in the <code>main.py</code> that <code>app new</code> writes</summary>

```python
import asyncio

from nodescale import dm, sys
from nodescale_features import climate

dm.register(climate)


async def run():
    while True:
        dm.set(climate, climate.SAMPLES, dm.get(climate, climate.SAMPLES) + 1)
        await asyncio.sleep(max(1, dm.get(climate, climate.SAMPLE_INTERVAL)))


sys.ready()
asyncio.run(run())
```

</details>

The [SDK README](firmware/python/sdk/README.md) covers testing, checks, deploying and packs, and
the [Application Guide](firmware/python/docs/AppGuide.md) the node's API.

## Add a port

A port is what NodeScale needs to run on one kind of hardware over one kind of network: a chip
family, a board and a mesh, each a separate seam. On a node, a port fills in the core's seams
(`core_port.h`, `net_port.h`, `crypto_port.h` and the update headers). In the gateway software, a
mesh is one `BorderRouterAdapter` class
([`contract.py`](gateway/gateway-server/src/mesh/border_router/contract.py)). The
[porting guide](ports/README.md) has the checklist for a new board or a new mesh.

## Ports today

The ports in this repository are a first set: a two-chip node board and two one-chip dev kits,
over Wi-SUN and Thread. [`FirmwareDevGuide.md`](firmware/docs/FirmwareDevGuide.md) covers
building and flashing them; on Linux x64 the firmware build installs the vendor toolchain itself.

| Mesh | Node adapter | Gateway's border router |
|---|---|---|
| Wi-SUN | [`ports/wisun/node/`](ports/wisun/node/) | wsbrd, from wisun-br-linux ([`deploy/wsbrd/`](deploy/wsbrd/)) |
| Thread | [`ports/thread/node/`](ports/thread/node/) | the OpenThread border router ([`deploy/openthread/`](deploy/openthread/)) |

### On the reference implementation

| Board | Chips | Meshes | MicroPython apps | Build |
|---|---|---|---|---|
| Firia WP2 | Silicon Labs EFR32FG25 + EFR32MG24 | Wi-SUN, Thread | Yes, with BLE | `ports/wp2/wp2_*`, `./build.sh wp2_fg25_app` (and the rest) in `firmware/` |
| Silicon Labs xG25 radio board BRD4270B | EFR32FG25 | Wi-SUN | Yes, without BLE | `./build.sh dk_fg25_app` in `firmware/` |
| Silicon Labs xG24 dev kit BRD2606A | EFR32MG24 | Thread | No: its image runs a built-in simulated sensor, in C | `./build.sh dk_mg24_app` in `firmware/` |

## Run it on site

A gateway is a Raspberry Pi running Raspberry Pi OS (64-bit), or any arm64 or amd64 machine
running Debian 13, with systemd. One command installs Docker Engine, the hardware watchdog, the
gateway software's services and its update units, and running it again repairs a host:

```bash
deploy/build-images.sh        # the images, built on the gateway
sudo deploy/install.sh        # runs them, with the mock fleet; prints the console's address
```

By default the gateway trusts the project's keys: the release key that signs releases and the
root keys that sign changes to those keys, all in [`deploy/keys/`](deploy/keys/README.md).
`install.sh` refuses a default install from a tree that does not hold the root keys; this one
holds them. Give `--release-key` with a key of your own, or `--unsigned`, to trust something
else.

`nodescale-gateway setup-code` on the gateway prints the code that claims it. Connect a radio
co-processor and run the installer with `--radio wisun` or `--radio thread`;
`deploy/tls/compose.tls.yml` serves the console over HTTPS on 8443 with a certificate you
provide; `--release-key` makes the gateway software install only releases signed with your key.
[`deploy/README.md`](deploy/README.md) covers building elsewhere, the agent endpoint, the
defaults to replace before a site depends on the gateway, and updates.

The gateway software can also report its heartbeat and every alarm transition to a receiver you run, with
no hosted service in between (experimental): [`docs/connector/`](docs/connector/README.md).

## Status

NodeScale is ready to use, and its interfaces may still change before 1.0 (the version is in
[`VERSION`](VERSION)). The pack contract labels each field stable or experimental
([`pack-contract.md`](firmware/python/sdk/src/nodescale_sdk/pack-contract.md)), and
[`contract_snapshot.json`](gateway/gateway-server/src/composition/contract_snapshot.json) holds
the stable ones in place.

Known limits today, all in [`SECURITY.md`](SECURITY.md): the console and agent keys use plain
HTTP unless you add the HTTPS overlay; there is no downgrade protection yet, so a node, an app
bundle or the gateway software installs an older signed version; and a gateway keeps the trust set
it was installed with, so moving it off a lost or leaked project key is done by hand.

## Work in this repository

[`AGENTS.md`](AGENTS.md) is the guide for coding agents and people alike (`CLAUDE.md` is a
symlink to it), and a folder with its own rules has its own `AGENTS.md`. `make test` runs the
gateway server, web, firmware host and node Python suites, and `make build` builds the web packages
([`CONTRIBUTING.md`](CONTRIBUTING.md) lists every test). No commit trailer is required: the person
who opens a change answers for all of it.

<details>
<summary>What is where</summary>

| Folder | What it holds |
|---|---|
| `firmware/` | Node firmware: the C core, the MicroPython runtime, the mesh adapters, the board projects, bootloaders and radio co-processor images, and the Python app tools and SDK (`firmware/python/`) |
| `gateway/gateway-server/` | The gateway server (Python, FastAPI): mesh, devices, twins, alarms, firmware updates, users, the mock mesh |
| `gateway/packages/`, `gateway/shared/` | The console's web packages and the agent core |
| `gateway/apps/` | The agent host |
| `gateway/mesh-condition/` | The mesh condition tool |
| `shared/` | The data model shared by the firmware and the gateway software: feature sets, properties, keys |
| `packs/` | Packs this repository carries: the reference application's, whose console is `packs/demo/web/`, and Zigbee (`packs/zigbee/`) |
| `deploy/` | The gateway software's container images, its installer and its Compose services |
| `docs/` | The architecture, adding a property, the site key (`docs/site-key.md`), release signing (`docs/release-signing.md`), connecting an AI assistant (`docs/agents/`), reporting to a receiver of your own (`docs/connector/`), and the logo (`docs/assets/logo/`) |
| `agent-plugin/` | The Claude Code plugin for a gateway's agent endpoint |
| `scripts/` | Repository checks |

</details>

## Open source, and what Firia adds

Everything in this repository is free. NodeScale's own code is under the Apache License 2.0, and
[`GOVERNANCE.md`](GOVERNANCE.md) holds the promise not to relicense it; third-party code keeps its
own license ([`THIRD-PARTY.md`](THIRD-PARTY.md)). Firia, which builds NodeScale, offers the
services below by arrangement.

| Free, under the Apache License 2.0 | From Firia, by arrangement |
|---|---|
| The ports for a node board and two dev kits, over Wi-SUN and Thread, and the [porting guide](ports/README.md) to add your own | Ports to other chips and meshes |
| The node core, the MicroPython runtime and the app SDK | Node boards as pilot kits |
| The gateway software, the console, the MCP endpoint for AI agents, the mock fleet and the installer | Firia IoT Cloud, hosted fleet management for gateways Firia connects to it: every site's gateways on one page, the alarms active across them, and each gateway's console reached from anywhere |
| Security fixes in the latest release, made as time allows and noted in its release notes ([`SECURITY.md`](SECURITY.md)) | Security fixes backported to older releases |
| Issues and pull requests on this repository, with no promise of a reply ([`GOVERNANCE.md`](GOVERNANCE.md), [`CONTRIBUTING.md`](CONTRIBUTING.md)) | Support subscriptions, with response times agreed per contract |

Firia IoT Cloud is optional: the NodeScale gateway software runs without any hosted service. To ask about any
of these, say which one, and for what hardware or site, at
[firia.com/contact](https://firia.com/contact) or info@firia.com.

## Who builds NodeScale

NodeScale is built and maintained by [Firia, Inc.](https://firia.com), which also designs the
node board and the ports that ship here. [`GOVERNANCE.md`](GOVERNANCE.md) names the
maintainers.

## License and policies

- Licensed under the [Apache License 2.0](LICENSE). Third-party code keeps its own license:
  [`THIRD-PARTY.md`](THIRD-PARTY.md) lists it, [`REUSE.toml`](REUSE.toml) maps every file to its
  license, and [`LICENSES/`](LICENSES) holds the texts.
- Export: NodeScale is publicly available under EAR §742.15(b) and §734.3(b)(3), ECCN 5D002. We are not aware of non-standard encryption that is implemented, provided or performed by the project.
- [`SECURITY.md`](SECURITY.md): how to report a vulnerability privately, and the limits we know of.
- [`CONTRIBUTING.md`](CONTRIBUTING.md): how a change comes in, running the tests.
- [`GOVERNANCE.md`](GOVERNANCE.md): how a change merges, and the promise not to relicense.
- [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md): how we expect people to treat each other, and how to report it when they don't.
- Trademarks: the NodeScale name and logo are trademarks of Firia, Inc. The Apache License 2.0
  covers the files, the logo files included, but grants no right to use the marks.
