<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# deploy/

How a gateway is built and run from this repository: the container images, the compose file
and its overlays, the installer and the updater. Read this before changing anything
here or the gateway-server image's `gateway/gateway-server/Dockerfile`.

## Rules

- **No hosted service by default.** Nothing here names a cloud project, a container registry,
  a VPN or a cloud command-line tool as a default. A registry, a cloud or a remote is something
  the person running the script passes in. `tests/test_no_hosted_defaults.sh` fails on the
  common ones; it is a floor, not the whole rule.
- **Local unless told otherwise.** `build-images.sh` builds into the local Docker, naming each
  image `localhost/<image>`. It pushes only with both `--registry` and `--push`, and there is no
  default registry. Never name an image without a registry part: `caddy` alone is Docker Hub's
  image, and a pull would fetch it.
- **Nothing reads outside this repository.** Every image is built with the repository root as
  its context, and copies only from it. A build from a `git archive` of this tree, with nothing
  beside it, must work.
- **compose.yml is every gateway's.** A service, mount, variable or route that only some
  gateways need goes in an overlay compose file the operator gives after compose.yml, or in a Caddy file under `routes.d/`, `errors.d/` or `sites.d/`; never in
  compose.yml or the Caddyfile.
- **The console makes no request off the host unless the owner sets one.** Its fonts are
  bundled, and the site map has no base layer until a pack or the owner supplies one
  (`MapTileLayersProvider`), so a gateway with no route out serves a whole console.
  `gateway/scripts/check-external-assets.mjs` fails on an external font, tile or stylesheet
  in the console's code; `tests/test_no_egress.sh` loads every console page from built images on
  a network with no route out and fails on any request to another host.
- **Loopback unless it must be reached.** Only caddy listens beyond the loopback; gateway-server
  (8080) and docker-proxy (2375) listen on 127.0.0.1, which `tests/test_base_on_linux.sh` checks,
  and so does the Zigbee overlay's mosquitto (1883, `zigbee/mosquitto.conf`).
  tftpd-hpa listens for the mesh, and `host/nodescale-tftp-mesh-only`, which install.sh runs at
  boot before Docker, drops TFTP requests from every interface but the mesh's (`tun0`, `wpan0`);
  a new mesh interface joins its `MESH_IFACES`. tftpd-hpa refuses to start
  without the rule's marker, so the rule fails closed. `tests/test_tftp_mesh_only.sh` checks it
  offline, and `tests/it_tftp_mesh_only.sh` sends real requests through it.
- **Insecure defaults are named and loud.** A default that weakens security (a published key or
  certificate) is named with `DEV_`, logs a warning whenever it is used, and has a row in
  README.md's dev-defaults table. `tests/test_dev_defaults.sh` fails on one that has no row.
- **Pinned inputs.** Base images are pinned by digest, tools by exact version, and the apt
  repositories' signing keys `install.sh` fetches by fingerprint. Move a pin on purpose, in its
  own change.
- **Every installer step is idempotent and has a stub test.** `install.sh` checks before it
  changes anything, so a second run changes nothing and is the repair path; each step has cases
  in `tests/test_install.sh` (stub commands, a fake host), and `tests/it_install.sh` runs the
  whole install twice on a stock Debian 13 host in a container. The hosts it installs on are
  listed once, in `host/supported-hosts.txt`, which the refusal tests read.
- **The updater never touches a mesh-forming service.** `host/nodescale-gateway update` refuses
  wisun-br, its container wsbrd, and openthread, by name and by container: replacing a border
  router re-forms the mesh. The refusals are cases of `tests/test_update.sh`, and the IT lane
  checks wsbrd is never restarted. A new mesh-forming service joins `is_mesh` and those tests.
- **The updater verifies before it pulls.** `nodescale-gateway update` first applies the key
  statements beside the release, then checks the manifest's signature against the trusted
  release keys before it parses the manifest: the owner key when there is one, else any
  release key of the gateway's trust set that is not refused, and with none it refuses. So
  nothing in an unsigned, changed or other-key release is acted on; `tests/test_update.sh` and
  the IT lane refuse each kind, and `tests/test_key_statements.sh` holds every rule of a key
  statement (and checks `sign-keys verify` agrees). No option skips the check.
- **The installer verifies as the updater does.** `install.sh --bundle` and
  `install.sh --registry` check a release's manifest with one function, `verify_release`,
  against the same trusted keys, after the same key statements, before they load, pin or pull
  anything. With no
  key trusted they refuse before any change; only `--unsigned` skips the signature check, and
  says so. `--registry` pins and pulls each image by the manifest's digest whether or not it is
  signed. `tests/test_install.sh` refuses each kind of bad release on both paths.
- **No private key is committed.** The only keys here are the project's public keys under
  `keys/`, and they change only by a key statement the root keys sign (`keys/README.md`), never
  by an edit. Test keys are made per run in a temporary folder (`tests/fixtures/key_statements.sh`).
- **Every pin variable is blanked in gateway-server's environment.** env_file hands it the whole
  `.env`, so a pin variable that reaches it would make pinning any service recreate
  gateway-server. A new `<SVC>_IMAGE` or `<SVC>_DIGEST` gets an empty entry there;
  `tests/test_update.sh`'s dry run fails without it.

## Images

| Image | Dockerfile | What it is |
|---|---|---|
| `gateway-server` | `gateway/gateway-server/Dockerfile` | The gateway server with the reference application, its pack and its console |
| `caddy` | `deploy/caddy/Dockerfile` | The reverse proxy on :8000, with the maintenance page and the `routes.d/` and `errors.d/` import folders |
| `tftpd-hpa` | `deploy/tftpd/Dockerfile` | TFTP for nodes' firmware images, under the radio profile |
| `wisun-br` | `deploy/wsbrd/Dockerfile` | `--border-routers` only: wisun-br-linux at a pinned tag and commit, with the entrypoint |
| `openthread` | `deploy/openthread/Dockerfile` | `--border-routers` only: OpenThread's ot-daemon and ot-ctl at a pinned commit, with the entrypoint |

Each image is tagged with the version in `VERSION` and with `latest`, and carries the version
as its OCI version label.

## Compose

`compose.yml` runs the gateway from the images: gateway-server, caddy and docker-proxy, and under
the `radio` profile wisun-br and tftpd-hpa. `.env.example` is its `.env`, with no registry (the
images are `localhost/<image>`). Everything is host-networked and logs to journald, as on a
gateway; see the file's header. Overlays given after it:

| File | What it adds |
|---|---|
| `tls/compose.tls.yml` | HTTPS with the owner's certificate (README.md) |
| `openthread/compose.thread.yml` | The Thread border router, and gateway-server's share of its control socket |
| `zigbee/compose.zigbee.yml` | Zigbee2MQTT and its loopback broker, both their projects' own images pinned by digest (Zigbee2MQTT is GPL-3.0, so it is never built into an image here), and gateway-server's radio files and broker URL |
| `agent/compose.agent.yml` | The agent host (MCP at `/mcp`; the token's role decides its writes) and caddy's route to it. Kept out of `compose.yml` so a product composed from the base has it only by asking |
| `tests/compose.mac-test.yml` | Test only: runs the stack on Docker Desktop, which has no host networking or journald. Every change is named in its header |
| `tests/compose.agent.mac-test.yml` | Test only: the same for the agent overlay, given after both |

The Caddyfile imports `routes.d/*.caddy` into its site, `errors.d/*.caddy` into
`handle_errors` and `sites.d/*.caddy` beside the site; empty folders leave the site as written.

## The host

`host/` is what runs on the gateway itself, outside the containers: `nodescale-gateway` (the
host command; `update` is README.md's "Updating"), its systemd units in `host/systemd/`, and
`update.conf.example`. It needs bash, docker with compose v2, jq, curl and openssl, and nothing
else from this repository. `sign-release`, beside build-images.sh, signs a release manifest on
the release machine through the firmware signer (`firmware/python/tools/sign.py`); `sign-keys`
makes and signs the key statements in `keys/statements/`, by the same rules
`nodescale-gateway update keys` applies them.

## Release manifests

`build-images.sh --registry R --push --manifest FILE` writes the release manifest an updater
pulls by: `format` (`gateway-release/1`), `version`, `arch`, and per image its `name`, `ref`
(the pushed tag) and `digest` (the registry's manifest digest for it).

## Release bundles

`build-images.sh --bundle OUT` writes a release bundle, which an installer or an updater reads
instead of a registry, so a gateway can be installed and updated offline:

- `images.tar`: `docker save` of every image, under its version tag and `latest`; `docker load -i
  images.tar` restores them.
- `manifest.json`: `format` (`gateway-release-bundle/1`), `version`, `arch`, `images_sha256`
  (`images.tar`'s SHA-256, so a signature over the manifest covers the images), and per image
  its `name`, `ref` (the tag it was saved under) and `digest` (`docker image inspect`'s `.Id`).
- The `.Id` depends on the image store: the config digest in Docker's classic store, the
  manifest digest in the containerd store. A bundle built under one is installed under the
  other (Docker Desktop on a Mac and a fresh Docker Engine on Debian differ), so the installer
  and the updater accept either id `images.tar`'s own indexes give the image, and read those
  indexes only after `images.tar` matches `images_sha256`.

## Tests

```bash
bash deploy/tests/run.sh                                   # everything below that needs no daemon
bash deploy/tests/test_no_hosted_defaults.sh               # the tree
bash deploy/tests/test_no_hosted_defaults.sh --self-test   # the scan catches each word
bash deploy/tests/test_build_images.sh                     # the script, with a stub docker
bash deploy/tests/test_compose_base.sh --self-test         # config, and the Mac overlay's guard
bash deploy/tests/test_compose_base.sh --boot              # the stack on this Docker, HTTPS and /mcp included
bash deploy/tests/test_base_on_linux.sh BUNDLE             # compose.yml unchanged, on Linux
bash deploy/tests/test_image_boot.sh IMAGE                 # one gateway-server image
bash deploy/tests/test_bundle_roundtrip.sh BUNDLE          # a bundle loads with its digests
bash deploy/tests/test_update.sh                           # the updater, with a stub docker
bash deploy/tests/test_key_statements.sh                   # key statements' rules, and sign-keys agreeing
bash deploy/tests/test_install.sh                          # install.sh, with stub commands
RUN_UPDATE_IT=1 bash deploy/tests/it_update.sh             # the updater on real Docker, a few minutes
RUN_TFTP_IT=1 bash deploy/tests/it_tftp_mesh_only.sh      # TFTP from the mesh only, on real packets
```

When compose.yml gains a host-only setting (a host path, a host network, journald), the Mac
overlay must account for it or `test_compose_base.sh` fails: drop or replace it there, and name
the change in the overlay's header.

## Seccomp

wisun-br, gateway-server and tftpd-hpa run with `seccomp:unconfined`, and compose.yml says why
beside each. A service loses the line only once it has done its whole job without it, on each
architecture build-images.sh builds, with a radio:

1. In the install folder, delete the service's `seccomp:unconfined` line and run
   `docker compose up -d <service>`. wisun-br has no seccomp filter while it is privileged, so
   its line goes with `privileged: true`, not alone.
2. `docker inspect -f '{{.HostConfig.SecurityOpt}}' <container>` does not list it, and
   `grep Seccomp: /proc/$(docker inspect -f '{{.State.Pid}}' <container>)/status` says 2.
3. The service does its job. gateway-server: healthy, sign-in and the console, nodes polled
   over the radio, the Wi-SUN and clock panels read over D-Bus, a radio container restarted
   from the console. tftpd-hpa: a node takes a firmware update to the end.
4. `journalctl CONTAINER_NAME=<container> --since -1h | grep -i 'operation not permitted'`
   finds nothing.

`tests/test_base_on_linux.sh` boots compose.yml as it is in the tree, so run with the line
deleted it checks gateway-server's boot on the mock fleet (step 3 without the radio).
