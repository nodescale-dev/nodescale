<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale security: what a secure build covers, and what it does not

This is the threat model for NodeScale nodes and the guide to a secure build. For each protection it
says what it covers, what it does not, and which test proves it. A claim only a real board can
settle is named as a board claim (`board:<name>`, listed at the end) and is not marked proven
here.

`tools/check_security_claims.py`, run by `make -C firmware/core/tests`, fails when a test this
page names does not exist, so a renamed or deleted test breaks the build rather than the page.
Each **Proof:** line names tests as `path::name`, the path from the repository root; a path alone
names a whole test file.

## Who and what this is about

- **The owner** runs a site: a gateway and its nodes. They hold the USB cables, the network's
  credentials and the gateway.
- **Someone in radio range** can hear and send on the mesh's radio but holds none of the
  network's credentials.
- **Someone on the mesh** holds a network credential: they took one from a node, or the network
  still uses a published default.
- **Someone with the gateway** controls the gateway's software and files.
- **The firmware signing key** signs node images. It lives outside every repository and off the
  gateway (`sign.py genkey`, the firmware `AGENTS.md`), and the product's maker holds it.

A **dev build** (the default) has none of these protections and is for benches only: it takes any
image, runs any code, answers every console line over the mesh and joins with the published
defaults. Everything below is about a secure build, made only with
`tools/secure_build.sh <project> --profile test-key|production`.

A node's **main SoC** runs the core and the application. A node may also carry a **coprocessor**
that serves other radios (Thread, BLE) over a UART link (`core/coproc_link/`); on Thread the
coprocessor is the node's radio. Sections 3 and 7's coprocessor cases apply only to such a node.

### On the reference implementation

The reference node's main SoC is a Silicon Labs EFR32FG25 and its coprocessor an EFR32MG24.
Their bootloaders are Gecko bootloaders, whose update image files are `.gbl` (`gbl.py`), and the
parts' secure hardware is the Secure Engine. The image targets are `main` for the main SoC and
`coproc` for the coprocessor; the board claims' names keep the chips' names, `fg25` and `mg24`.

## 1. One switch makes a build secure

- **Covers:** `NODESCALE_SECURE_BUILD` turns on every protection below at once, and a dev build
  defines nothing new, so a dev image is byte for byte what it is without the switch. `secure_build.sh` always builds
  clean, in release, and refuses an image that lacks its profile's marker, so a dev build folder
  never produces an image labelled secure. Every bootloader in the secure-profile table
  (`tools/check_secure_profile.py`) is held to its security settings in both secure profiles.
- **Does not cover:** a build made by hand with CMake and the variable set, which skips the
  marker check, the signing and the credential scan. Only `secure_build.sh`'s images count.
- **Proof:** `firmware/tools/check_secure_profile.py::self_test`, `firmware/tools/secure_build.test.sh`

## 2. Signed images: the bootloaders and secure boot

- **Covers:** a secure bootloader, on either chip, installs only an image file signed by the firmware key,
  and starts only a core whose own secure-boot signature verifies. Images are signed only through
  `sign.py`'s signer interface, and `gbl.py`, which shares no code with it, checks the result the
  way the bootloader does. A key whose private half is public is denylisted, and the production
  profile refuses it.
- **Does not cover:** an older image that was signed with the same key. There is no
  anti-rollback, so a signed image stays installable after a newer one replaces it (see 9). The
  test-key profile's bootloader takes its key from an erasable flash page, so anyone with a debug
  cable can replace it; only the production profile, on parts whose secure hardware holds the key
  in one-time memory, closes that, and only with debug locked.
- **Proof:** `firmware/python/tests/test_gbl_oracle.py::test_rejects_another_key`,
  `firmware/python/tests/test_gbl_oracle.py::test_rejects_a_core_signed_by_another_key`,
  `firmware/python/tests/test_gbl_oracle.py::test_rejects_one_flipped_byte`,
  `firmware/python/tests/test_sign.py::test_the_local_signer_signs_digests_the_oracle_accepts`
- **Board:** `board:fg25-signed-upgrade`, `board:fg25-secure-boot`, `board:bootloader-write-protect`,
  `board:production-parts`, `board:otp-provisioning`, `board:certificate-secure-boot`,
  `board:debug-lock`, `board:fielded-secure-bootloader`

## 3. The coprocessor's image is checked before it is sent

- **Covers:** a secure main SoC checks a coprocessor image's signature in its slot, with the key its
  own image is signed with, before any DFU, so a tampered image never overwrites the coprocessor.
  The check agrees with `gbl.py` on every vector and on every one-bit change and truncation.
- **Does not cover:** a coprocessor image that is validly signed but faulty. On Thread the
  coprocessor is the node's radio, so such an image takes the node off the mesh, and
  self-recovery (7) cannot reach the gateway to undo it: the node needs a cable. A Wi-SUN node
  keeps its mesh, since the main SoC is its radio.
- **Proof:** `firmware/core/tests/test_gbl_verify.c::test_vectors`,
  `firmware/core/tests/test_gbl_verify.c::test_every_change`
- **Board:** `board:mg24-dfu-refusal`, `board:fg25-verify-on-chip`

## 4. Multicast carries only what a node would accept by unicast

- **Covers:** an image file reassembled from multicast fragments passes the slot's CRC and then the same
  signature checks as one fetched by TFTP. A fragment changed in flight fails the CRC; an image
  changed with its CRCs recomputed fails the signature. A bundle goes out as the signed `.sfpk` the
  gateway wrote at upload, or in transit as the `.fpz` made from that `.sfpk` when every enrolled
  core expands one, so a secure node checks the signature of the bundle it holds at install as it
  checks one fetched. A gateway that holds a site key refuses to send a bundle with no signed form,
  and never sends a transit file of the unsigned form in its place.
- **Does not cover:** who may start a campaign. Enrolling a node in one is a data-model write
  (`fwMainSet < 0`), gated only by the mesh credential (9).
- **Proof:** `firmware/core/tests/test_mfota_asm.c::test_changed_in_flight`,
  `firmware/core/tests/test_mfota_asm.c::test_repaired`,
  `gateway/gateway-server/tests/unit/core/mfota/test_campaign_signed_bundles.py::test_the_sent_bytes_read_as_signed_by_the_site_key_in_the_firmwares_own_parser`,
  `gateway/gateway-server/tests/unit/core/mfota/test_campaign_signed_bundles.py::test_a_gateway_with_a_site_key_refuses_a_bundle_it_has_no_signed_form_of`,
  `gateway/gateway-server/tests/unit/core/mfota/test_campaign_signed_bundles.py::test_a_transit_file_of_the_unsigned_form_is_never_sent_for_a_signed_bundle`
- **Board:** `board:signed-multicast`

## 5. The mesh can read the console but not change the node

- **Covers:** the gateway runs console lines on a node through the node protocol's `cmd` request.
  A secure build answers only the lines `shared/mesh_commands.py` classes mesh-read (read-only
  status) and refuses everything else with one reply. Every registered command has a class, so a
  new one cannot slip through unclassed; the site key, the network's credentials, renames,
  reboots and code all stay USB-only. An application's `nodescale.cli.run()` runs the same
  mesh-read lines and no others, and refuses whole a line it would run cut short (a NUL, or
  528 bytes or more). USB is never filtered.
- **Does not cover:** data-model writes. They ride the `get` and `fget` requests' desired
  properties, not `cmd`, and are gated only by the mesh credential (9). Commands an application
  registers at run time are refused over the mesh, not classed.
- **Proof:** `firmware/core/tests/test_node_proto.c::test_mesh_classes`,
  `firmware/core/tests/test_node_proto.c::test_dev_answers_every_line`,
  `firmware/tools/check_mesh_classes.py::self_test`, `firmware/core/tests/test_cli_vm.c`,
  `gateway/gateway-server/tests/unit/simulation/mock/core/test_secure_node.py::test_a_secure_node_answers_mesh_read_lines_and_refuses_the_rest`
- **Board:** `board:lockdown-radio-path`

## 6. A secure node runs only signed application code

- **Covers:** a secure node installs only a bundle signed by the site key it was given over USB,
  and installs none while it holds no key. It imports Python only from the installed
  application's folder, its `lib/` and the frozen modules, never from `/apps/dev`, `/lib` or the
  current folder, and loads no native code: native `.mpy` loading is compiled out and a bundle
  that declares native code is refused. The gateway writes a signed form of every bundle uploaded
  beside the original, and makes the bundle's delta and transit file from that signed form. A node
  checks a bundle it rebuilt from either exactly as a `.sfpk` fetched whole, signature included,
  and one that fails that check is fetched as the `.sfpk`, never unsigned; so is a bundle found
  staged after a reset or a campaign. A secure node never fetches the unsigned `.fpk`.
- **Does not cover:** what a signed application does. The site key's holder, the gateway (8),
  decides what is signed. An application that is signed but faulty is rolled back by the
  bundle's own trial, not by its signature. Which signed bundle installs: a node installs only the
  `app@version` its goal names, and the signature has no version floor. The bytes of a delta or a
  transit file before its signature is checked: a secure node runs the LZMA decoder and the patcher
  on what the mesh delivered, bounded by the file's header (a dictionary of at most 64 KB, the
  bundle's size, the base's length, a patch of at most 16 bytes a bundle byte) and writing only
  the slot, and installs nothing from them that
  fails the check above. The decoder and the patcher are code an attacker on the mesh can feed;
  their seeded random-change tests run under the sanitizers. Those tests build the LZMA SDK's
  decoder from its 19.00 release (`firmware/core/tests/host/lzma/`) with `_LZMA_SIZE_OPT`; a port
  links its own copy, which may be another release of it.
- **Proof:** `firmware/core/tests/test_bundle.c::test_vectors`,
  `firmware/core/tests/test_bundle.c::test_native`,
  `firmware/python/tests/test_boot_paths.py::test_a_secure_build_imports_only_the_installed_application`,
  `firmware/python/tests/test_bundle_signature.py::test_sign_then_read_back`,
  `gateway/gateway-server/tests/unit/core/signing/test_signing.py::test_the_signed_vector_verifies_and_the_wrong_key_one_does_not`,
  `gateway/gateway-server/tests/unit/core/firmware/commands/test_upload_firmware.py::test_the_signed_form_is_written_beside_the_original`,
  `gateway/gateway-server/tests/unit/simulation/mock/nodes/test_schema_app_signatures.py::test_a_secure_node_refuses_with_the_named_error`,
  `firmware/core/tests/test_bundle_mgr.c::an_unsigned_bundle_in_transit_is_refused_then_fetched_signed`,
  `firmware/core/tests/test_bundle_mgr.c::a_bundle_signed_by_another_key_ends_at_the_signed_form`,
  `firmware/core/tests/test_app_area.c::random_changes_stay_in_bounds`,
  `gateway/gateway-server/tests/unit/infrastructure/providers/firmware/test_firmware_provider.py::test_the_transit_file_is_made_from_the_signed_form`
- **Board:** `board:bundle-signature-on-chip`, `board:no-side-folders`, `board:signed-bundle-in-transit`

## 7. A core that cannot be updated again puts the previous one back

- **Covers:** a newly committed core is on trial until the gateway acknowledges its registration
  and the coprocessor answers on its link (a node without a coprocessor, `dk_fg25`, never
  confirms a new core). One that does not,
  within 3 boots or 10 minutes, fetches and reinstalls the core it replaced, and the gateway does
  not send it again. A fetch that keeps failing waits on the new core without boot-looping, and
  recovers when the gateway returns. This holds in dev and secure builds alike
  (`FirmwareUpdate.md` 2.3).
- **Does not cover:** a core that never reaches the network (no IP, no fetch), and on Thread a
  core whose link to the coprocessor is broken, since the coprocessor is then the node's radio:
  both need a cable. Nor a faulty coprocessor image (3). Nor, in a dev build, a power loss while
  the bootloader installs a core: a dev core carries no signature, so the bootloader's boot check
  takes a half-written one and starts it, and the node needs a cable. A secure build's check
  refuses it, and the bootloader installs the image again. A node that takes cores over the air
  runs a secure build; on a lab network, the test-key profile (`secure_build.sh --profile
  test-key`) does.
- **Proof:** `firmware/core/tests/test_fw_trial.c::run`,
  `firmware/core/tests/test_fw_trial.c::test_goal_after_revert`,
  `gateway/gateway-server/tests/unit/core/firmware/coordinator/test_self_recovery.py::test_a_reverted_node_fails_the_target_for_good`
- **Board:** `board:self-recovery`, `board:slow-mesh-confirm`

## 8. The network's credentials come from the owner

- **Covers:** a secure image carries none of the credentials this repository ships, all of them
  public: the default Thread network key and the Wi-SUN demonstration certificate chain the
  vendor SDK publishes. A secure Wi-SUN image carries no Wi-SUN credential at all, so an image is
  no secret. A secure Thread node joins only with the dataset typed at its USB (`thread join`) and
  refuses the join by name. A secure Wi-SUN node makes its own P-256 key, which never leaves it,
  prints a certificate signing request for its EUI-64 at its USB (`cred csr`), and takes back the
  certificate the gateway signs with its site CA, and that CA (`cred put`, `cred apply`; the
  gateway's side is `nodescale-gateway enrol`, in `deploy/host/nodescale-gateway`). It takes them
  only when the CA is a CA and signed the certificate, the certificate's key is its own and the
  certificate's CN is its EUI-64, and until it holds such a credential it does not join. So each
  Wi-SUN node has a key and a certificate of its own. Every `cred` subcommand but the status line
  is USB-only: the mesh cannot enrol, re-enrol or wipe a node. `secure_build.sh` scans every
  secure image for the default credentials' bytes and for the join by name's text, and the same
  scan finds them in every dev image. On the gateway, `gw-site-join` prints the lines to type at
  a node's USB, and warns when the network still uses the default key.
- **Does not cover:** a captured node. Its flash holds the Thread network key, or the Wi-SUN
  node's own key and certificate, readable over a debug cable unless debug is locked; with them,
  anyone joins the mesh as that node. Where the part can wrap the Wi-SUN key (see below), its
  flash holds the key only wrapped, but the running node still signs with it. Wi-SUN nodes also share the mesh's group keys, so one node's
  credentials read every node's frames. Nothing on a node revokes a certificate: refusing one
  node's certificate is the border router's to do, and without that, recovering from a captured
  Wi-SUN node means a new site CA and enrolling every node again. There is no way to rotate the
  Thread key across a site: recovering from a captured Thread node means a new key for the whole
  network. `nv reset` erases the Wi-SUN credential with every other record, so the node must be
  enrolled again. A reset during `cred apply`'s writes leaves the old credential, the new one
  or none (from the first record it changes to the last), never a mix; with none, enrol the node again. Whoever holds a node's USB can wipe it or enrol it
  under another CA.
- **Proof:** `firmware/tools/check_no_default_creds.py::self_test`,
  `ports/wisun/node/tests/test_net_wisun_cred_policy.c::test_cn_is_eui`,
  `ports/wisun/node/tests/test_net_wisun_cred_policy.c::test_stage`,
  `ports/wisun/node/tests/test_net_wisun_cred_policy.c::test_pending`,
  `firmware/core/tests/test_wisun_cred_reset.c::cut_everywhere`,
  `firmware/core/tests/test_node_proto.c::test_mesh_classes`,
  `gateway/gateway-server/tests/unit/cli/site/test_join.py::test_the_default_key_is_printed_with_a_warning`
- **Board:** `board:wisun-enrolment`, `board:thread-join-string`

### On the reference implementation

The node's key is a persistent PSA key that the Wi-SUN stack is given by its id
(`sl_wisun_set_device_private_key_id`). Where PSA keeps it depends on the part's Secure Vault
level, which the build reads from the part's device header:

- **Secure Vault Mid** (the WP2's part): a plain NVM3 object, so a debug cable reads it unless
  debug is locked (`board:debug-lock`). Lock debug on every secure node that leaves the owner's
  hands.
- **Secure Vault High** (the dev kit's part): an NVM3 object wrapped by the part's secure engine
  with a key unique to that part, so a debug cable reads only the wrapped form, which no other
  part can use. The stack's key check reads the key's type, size, algorithm and usage, not its
  location, and signs through PSA, so it takes a wrapped key by its id as it takes a plain one.
  The node counts a key stored in the other form as no key, and `cred csr` makes it again. A
  plain key a Vault High part kept from earlier firmware is destroyed through PSA, but its bytes
  stay in the NVM3 page until NVM3 reclaims it, so a debug cable may still read them for a time.

## 9. What holds the gateway, or the mesh, can still do

Someone with the gateway holds the site key and the network's credentials, the Wi-SUN site CA
included. They can install any application on every node (signed bytecode, no native code), write
any data-model property, point a node at any firmware image signed by the firmware key, including
an older one, and sign a certificate for any EUI-64 to join the Wi-SUN mesh as a node. They
cannot install a core or radio image the firmware key did not sign, run a USB-only command, or
set a node's site key or credentials, since those take a cable.

Someone on the mesh, with a node's credentials or a published default, can do the same
data-model writes: a write is gated only by the mesh's own link security. That includes
`fwMainSet`, so they can make a node install an older signed image until anti-rollback exists, and
`do_id` and `rebootTmo`. They cannot get code signed.

Either of them, and an operator on the gateway's API, can turn a node's radios down remotely:
`txPwrMain` (Wi-SUN, from the node's next restart) and `txPwrCoproc` (Thread, at once) take any
power from -20 dBm up to the radio's default (20 and 10 dBm), low enough to take a node off the
mesh. Neither can be turned above its default, so no write runs a radio above the power the
device is certified at. The node finds its way back with no cable: out of gateway contact for
30 minutes (on Wi-SUN, with its mesh link down too), it runs each radio turned below its default
at the default until it next restarts (Wi-SUN by restarting into it, after up to 30 minutes more
of a per-node offset), and so does every boot after the rejoin escalation's restart; on Thread a
setting of another value also ends it. It never writes the stored settings, so the same writer
can turn it down again once it is back, by writing another value (Thread) or at the next restart;
the fallback bounds how long one write keeps a node off the mesh, it does not stop the write.
`txPwrFallback` tells the gateway which radios run a fallback.

The fallback counts time out of contact within one boot, so it does not reach a node that also
restarts on its own more often than every 30 minutes (a crash, a watchdog) with a radio turned
down: each boot runs the stored power and starts the count again. Such a node needs its console,
or the self-recovery of section 7 when the crash is in a new core.

- **Proof:** `firmware/core/tests/test_node_proto.c::test_mesh_classes`,
  `gateway/gateway-server/tests/snapshots/test_secret_fields.py::test_no_response_in_the_snapshot_carries_a_secret`,
  `firmware/core/tests/test_tx_power.c::test_the_fallback_is_due`,
  `firmware/core/tests/test_tx_power.c::test_a_fallback_boot`,
  `firmware/core/tests/test_tx_power.c::test_a_fallback_boot_lowers_nothing`
- **Board:** `board:tx-power-fallback`

## 10. Dev defaults

NodeScale ships with defaults that work on a bench and protect nothing. Each is published,
named, and warned about where it is used:

| Default | Where | What replaces it |
|---|---|---|
| The default Thread network key | dev node builds; the Thread border router when `OT_NETWORK_KEY` is unset | the owner's key, typed at each node's USB (8) |
| The Wi-SUN demonstration chain | dev node builds (the Wi-SUN border router has no default: it idles until it has its network's own certificates, which `install.sh --radio wisun` makes under a site CA of the gateway's own) | each node's own key and a certificate the gateway's site CA signs, enrolled over USB (8) |
| HTTP for the console | the gateway, until the owner adds a certificate | `deploy/tls/compose.tls.yml` with the owner's certificate |
| The test signing key | the `.gbl` test vectors | a key from `sign.py genkey`; the production profile refuses the test key |

The gateway's dev defaults are listed with their replacements in `deploy/README.md`, "Dev
defaults". No private key but the test key and the demonstration chain's is in this repository.

- **Proof:** `firmware/python/tests/test_no_private_keys.py::test_no_private_keys_but_the_test_key`,
  `firmware/python/tests/test_sign.py::test_genkey_refuses_a_folder_inside_a_repository`

## What only a board can prove

Each of these has a test written and run against fakes today; it is proven only when it passes on
the board it names. None is marked done anywhere until then.

- `board:fg25-signed-upgrade`: the main SoC's bootloader with signed upgrade on refuses an
  unsigned or wrong-key image file and installs a good one, using the top-page flash key.
- `board:fg25-secure-boot`: core secure boot on the main SoC refuses a core with one flipped byte,
  and the slot check's boot delay is measured on a full-size core.
- `board:mg24-dfu-refusal`: the coprocessor's bootloader with signing on rejects a bad image
  sent over the main SoC's DFU and recovers on the next good attempt.
- `board:fg25-verify-on-chip`: the main SoC's on-chip ECDSA verify of a coprocessor image
  agrees with the host's, and each check step stays inside its time slice.
- `board:otp-provisioning`: provisioning writes the signing key and the secure-boot configuration
  into the production parts' one-time memory; the secure hardware then refuses an unsigned
  bootloader and ignores the flash key.
- `board:certificate-secure-boot`: certificate-based secure boot, if it is chosen, accepts a
  delegated key and refuses a revoked certificate version.
- `board:debug-lock`: secure debug or debug lock on the production parts, and how a locked part is
  recovered.
- `board:bootloader-write-protect`: with bootloader write-protect on, a bootloader image upgrade
  still installs.
- `board:self-recovery`: a deliberately broken core that fails registration reinstalls the
  previous core by itself, on Wi-SUN and on Thread; a broken link between the chips on Thread is
  shown to need a cable.
- `board:slow-mesh-confirm`: a good core committed shortly before a site power cycle is kept when
  the whole mesh takes longer to rejoin than the trial window: it confirms once the gateway hears
  it, and the node does not reinstall the core it replaced (and with it the fix it carried).
- `board:signed-multicast`: multicast updates of signed images complete on both meshes.
- `board:wisun-enrolment`: on a secure Wi-SUN node (a WP2 on the test-key profile) with no
  credential, `cred` shows `state=none`, the node logs once that it needs enrolling and does not
  join. `cred csr` prints one `csr` line that `nodescale-gateway enrol` signs; after the lines it
  prints are typed, `cred apply` answers `cred: applied, rejoining`, the stack takes the key by
  its id (`cred` shows `state=enrolled` and `stack=ok`), and the node joins a border router that
  trusts the site CA. A reset between `cred apply` and the rejoin still clears the stack's
  credential cache, so the node presents the new certificate; a true power cut during `cred apply`'s
  writes leaves the old credential, the new one or `state=none`, and with none the node is enrolled
  again. Re-enrolling a node already joined, with a
  single parent in reach, rejoins through that parent (the SDK warns that clearing the cache may
  delay a reconnect to the same parent): note how long it takes. `cred apply` refuses a certificate
  for another EUI-64, for another key, or signed by another CA. A border router that trusts only
  its site CA refuses a node on the demonstration chain. `cred wipe` takes the node off the mesh,
  `cred` then shows `state=none key=no`, and `nv reset` leaves `state=none` too. A stack that
  refuses the cache clear or the credential keeps the node off the mesh, `cred` shows
  `stack=cache:` or the refused call, and the install is tried again every minute. An enrolled
  node given another CA (`cred put ca` and `cred put cert` for a certificate under that CA, then
  `cred apply`) does not rejoin the network that trusts only the old CA, and stays off it. On a
  dev kit (Secure Vault High) the node makes its key wrapped, the stack takes it, and the node
  enrols and joins as the WP2 does. After `nodescale-gateway rotate-ca` and a restart of `wisun-br`, a node that
  had joined under the old CA does not rejoin until it is enrolled under the new one.
- `board:thread-join-string`: a Thread node joins with the dataset typed at its USB, and a node
  with the default key cannot join.
- `board:lockdown-radio-path`: on the real radio path, a secure build refuses code-changing
  commands over the mesh and still answers the read-only ones.
- `board:production-parts`: every claim above on the parts' secure hardware holds on the
  production parts, not only on the dev kits'.
- `board:fielded-secure-bootloader`: nodes already in the field take the secure bootloader by a
  bootloader image.
- `board:bundle-signature-on-chip`: the chip's bundle-signature check agrees with the host's, and
  a secure node installs a gateway-signed bundle and refuses an unsigned one.
- `board:no-side-folders`: a secure node does not run Python files copied to `/apps/dev` or `/lib`.
- `board:signed-bundle-in-transit`: a secure node installs a gateway-signed bundle that crossed
  as its `.fpz` and as its `.fpd`, reports the same `app.hash` as for the `.sfpk` fetched whole,
  and, given a `.fpz` made from the unsigned `.fpk`, refuses it as `UNSIGNED` and installs the
  `.sfpk` in the same attempt.
- `board:tx-power-fallback`: a node turned down off the mesh comes back with no cable. On a WP2
  on Wi-SUN, with the border router out of reach at -20 dBm (`dm node txPwrMain -20`, restart):
  within an hour the node restarts with the reason `transmit power fallback`, `wisun` shows
  20 dBm in use and "fallback: the default until the next restart, -20 dBm stored", the node
  rejoins, and `dm node txPwrMain` still reads -20. On Thread (a WP2 on `net use thread`, and a
  dk_mg24 kit), with `dm node txPwrCoproc -20` and the border router out of reach at that power:
  30 minutes after contact is lost `coproc` (on the kit, `radio`) shows 10 dBm in use and the
  fallback line, the node rejoins without restarting, and the setting still reads -20. A restart forced by the rejoin
  escalation, on Wi-SUN, also boots into the fallback; a restart by `rebootTmo` runs the stored
  settings again.

Board claims that are not about security, kept here so one list holds every node claim a board
must settle:

- `board:core-boards`: the NodeScale core runs on the reference port's dev kits.
- `board:property-write`: a property written from the gateway reaches a real node, takes effect,
  and the gateway reports the write's outcome.
- `board:identify-reboot`: a real node acts on identify (it blinks) and on reboot.
- `board:tx-power-wisun`: on a WP2 on Wi-SUN, `dm node txPwrMain 0` leaves `wisun` showing
  20 dBm in use and "0 dBm stored, applied at the next restart"; after a restart `wisun` shows
  0 dBm in use, the parent's received signal at the node's neighbour drops by about 20 dB, and the
  setting survives a power cycle. A node on Thread (`net use thread`, or a dk_mg24 kit) stores the
  setting and its Thread power does not move.
- `board:tx-power-thread`: on a WP2 on Thread, `dm node txPwrCoproc -6` makes `coproc` show
  "-6 dBm in use" within a second, with `ot txpower` reading -6, and no restart; after
  `coproc reboot` the new session sends it again and `ot txpower` reads -6 again; it survives a
  power cycle. On a dk_mg24 kit, which runs Thread on its one chip, `radio` shows "-6 dBm in use"
  within a second, and again after a power cycle.
- `board:tx-power-clamp`: each radio holds a setting to its ceiling and to what its part
  delivers. `dm node txPwrCoproc 20` (stored past the gateway's check) reads back 20, but the
  coprocessor is sent 10 and `ot txpower` reads 10 at most; -20 on either radio reads back the
  least power the part transmits, and `coproc` shows it. A gateway write of 11 to `txPwrCoproc`, or
  21 to `txPwrMain`, is refused, naming the range.
