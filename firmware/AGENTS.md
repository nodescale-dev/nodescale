<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Firmware

Guidance for working in the node firmware, for people and coding agents. Read the repository's
root `AGENTS.md` first; this file adds what is particular to `firmware/`, and to the board
projects and mesh node code beside it in `ports/`, which build with it.

## Prove a change without a board

- `make -C firmware/core/tests` runs the core's host tests (C compiled for the host) and the
  firmware's lints. Run it after any change under `firmware/` or `ports/`;
  `make -C ports/wisun/node/tests` runs the Wi-SUN node code's.
- `make -C firmware/core/tests fuzz-transit FUZZ_ROUNDS=<n>` feeds the decoders of a bundle in
  transit and of a delta changed files for as long as asked (a million by default). Run it for an
  hour or more after a change to `node/bundle_z.c`, `core/ota/bundle.c` or the slot's checks.
- CI also builds the coprocessor's, the one-chip dev kit's and the main SoC's applications (the
  `firmware` job in `.github/workflows/ci.yml`), so a check only the port's compiler can make,
  such as a static assertion against the SDK's configuration, fails a pull request rather than a
  developer's build.
- A board-only claim (a bootloader refusing an image, a chip's crypto, radio timing) is never
  marked done in a commit or a doc: write it down as a hardware test the board run will execute,
  next to the feature, in the same commit.
- A change that should not alter the dev images is checked by building the images before and
  after it and comparing them byte for byte.

## The SDK

No vendor SDK file is kept here: the reference port's SDK licence does not let its source, or what
its generator writes from it, be published (`scripts/release/check_silabs_files.py` fails on one,
and on a file marked with that licence). A project folder holds only its project description, its
code and its CMake entry point; before a project builds, `build.sh` links the SDK `pkg.slt` pins
(or `SISDK_DIR`) and generates the rest (`tools/slc_generate.sh`). Change a setting in the project
description, never in a generated header. Where a project needs the SDK to behave differently, a
file of ours does it:

- `sdk_source_include` (`cmake/sdk_source_include.cmake`) gives one SDK source a header of ours,
  included first: a declaration an SDK setting needs, or a value or function that takes the
  place of the stock one (`ports/wisun/node/ws_evt_stack.h`, `boot/btl_gpio_input.h`).
- A folder ahead of the SDK's on the include path wraps a stock header with `#include_next`
  (`wp2_mg24_boot_app/app_base/`).
- A hook written against a stock file's text pins that file with `sdk_pin`
  (`cmake/sdk_pin.cmake`), so a configure against a different file fails until the hook has been
  checked against it.

### On the reference implementation

The EFR32 port builds with the Silicon Labs toolchain: the Simplicity SDK, slc and Commander. A
project folder holds its `.slcp` (its components, and every setting changed from the SDK's
defaults), its `slc_inputs.toml`, its GATT database (`config/btconf/*.btconf`), its code, and
`<project>_cmake/CMakeLists.txt` and `CMakePresets.json`. `build.sh` links the project's
`simplicity_sdk_<version>` to the pinned SDK and makes the rest with `slc generate`. The Wi-SUN,
radio and radio-priority configurations slc reads start as copies of the SDK's: slc copies one a
project leaves as it is, and `slc_inputs.toml` lists what a project changes in one (a key's value,
a channel group added), from which the build writes it (`tools/slc_inputs.py`). To change one,
change `slc_inputs.toml`: a file made with a Silicon Labs configurator is compared with the SDK's
and only the difference written there. slc uses only an SDK it trusts: the build trusts the SDK it
fetched itself, and for one you installed or set, run `slc signature trust --sdk <dir>` once.

## Flash margin

**The debug wp2_fg25_app image is the first to run out of flash.** It has about 26 KB left, and only
because it leaves out MicroPython's own `assert`s (`docs/TheoryOfOps.md` 6.1). No further reserve of
that size is known, so read the figure on main before you add much node code.

`build.sh` prints per-section flash and static-RAM sizes on every build. Its `flash` figure leaves
out what is stored in flash and copied to RAM at boot (`.data`, 5.7 KB on wp2_fg25_app), so the
next line, `flash region (all loaded)`, is the one to read: the bytes left in the project's FLASH
region. A project with a stated margin (`flash_margin_min` in `build.sh`: wp2_fg25_app, 2 KB)
fails the build when less is left, and when the figure cannot be measured (no objdump, `.out`,
`.map` or FLASH region, or nothing loaded into it). `FLASH_MARGIN_MIN` is decimal digits, or the
build fails. With `--require-margin`, as CI's debug build runs it, a build that did not hold the
project's own margin fails too: a project with no margin or a lower `FLASH_MARGIN_MIN` (0
included) fails before it builds, and a build that never reached the check fails after. The
figure is the same for every build of one commit: an image built from a tree with changes names
itself `-dirty` (the build ID and MicroPython's `os.uname()`), a few bytes longer, and the fetch
puts back `pkg.lock` when slt's install only reorders its `[dependency]` table
(`tools/sdk_fetch.sh`), so a build that changes no pin leaves its tree as it was.
The debug wp2_fg25_app image runs closest to full: MicroPython
(the interpreter, extmod and its libraries; `py/vm.c` alone stays at `-O3`), the SDK, the VM's
port (`mp/*.c`), QCBOR, the portable OTA modules (`core/ota/`, stepped through on the host under
their tests), the shared core's and the node's own C (the header port's `node/port_core.c` among
it, stepped through on the host under its test), the runtime's services (its lock included),
network port selection, the USB DFU receiver and the USB driver under it, and both meshes'
node code are built at `-Os` even in debug (`cmake/nodescale_core.cmake` and the project's
`CMakeLists.txt` list them). So is its glue: the runtime's app loop, core port and UART driver,
`app_init.c`, `main.c`, and the project's target, mesh and Wi-SUN region tables. The other
images (the dev kits) keep that glue and each mesh's node code at `-Og`. When a change crosses
the margin, find room (or move more to `-Os`) rather than lower it; `FLASH_MARGIN_MIN=0
./build.sh ...` builds anyway, for a local experiment only.

## Secure builds

What a secure build protects against, what it does not, and the test behind each claim are in
`docs/Security.md`. A change that adds, weakens or removes a protection updates that
page in the same change; `tools/check_security_claims.py` (in make test) fails on a test the page
names that no longer exists.

One switch turns a build into a secure build: `NODESCALE_SECURE_BUILD`, read by
`cmake/secure_profile.cmake` from the CMake variable or the environment at every configure.
There are three profiles:

| Profile | What it is for | Bootloader |
|---|---|---|
| `dev` (unset) | development and the default images, unchanged | no signature checks |
| `test-key` | tests on dev kits | signed upgrade, secure boot and write-protect on; may fall back to the erasable public key in the top flash page |
| `production` | boards whose Secure Engine already holds the signing key | the same, with that fallback off |

- Make a secure image only with `tools/secure_build.sh <project> --profile <test-key|production>`.
  It always builds clean and in release, and fails unless the image carries the profile's
  marker, so a dev build folder can never produce an image labelled secure. The marker is the
  fixed `NODESCALE-SECURE-PROFILE:<profile>`; the signing key is `--key`, else
  `NODESCALE_SIGNING_KEY`.
- Code tests `NODESCALE_SECURE_BUILD` (defined to 1 in both secure profiles) for behaviour a
  secure build changes, and `NODESCALE_SECURE_PROFILE` (1 test-key, 2 production) only where the
  two differ. A dev build defines neither, so its images stay byte for byte the same.
- A secure profile names `boot/btl_secure_cfg.h` as each node bootloader's `BTL_CONFIG_FILE`: it
  includes the generated `config/btl_core_cfg.h` and overrides the security settings, so no
  generated file is edited. `tools/check_secure_profile.py` (in make test) holds every bootloader,
  in every profile, to its table, and fails on a node bootloader that `build.sh` builds but the
  table does not list. Add a new bootloader to that table in the same change.
- Never flash a production-profile bootloader onto a chip whose Secure Engine has no key: it
  refuses every image and only a debugger brings the chip back.
- Certificate-based secure boot, anti-rollback and encrypted upgrades are off in every profile.

## Signing

`secure_build.sh` signs every secure image but a bootloader's with `python/tools/sign.py`: the
core for secure boot, then the GBL that carries it, both through Commander's external-signing
flow, and `python/tools/gbl.py` (which shares no code with it) checks the result.

- Images are signed only through `sign.py`'s signer interface (`Signer`: `public_key()` and
  `sign_digest()`), never by handing a key to Commander. A cloud KMS or HSM signer implements
  the same two methods.
- A signing key lives outside every repository: `sign.py genkey` writes one to
  `~/.config/nodescale/keys/` (mode 0600) and refuses a folder inside a repository. The only
  private keys in this repository are the test key in `python/tests/vectors/gbl/` and the keys
  of the SDK's Wi-SUN demonstration certificates.
- A key whose private half has been public goes in `python/tools/signing-denylist.txt`; the
  production profile refuses it.
- A secure main SoC checks a coprocessor image's GBL signature in its slot before any DFU, against the
  key it was itself signed with: `secure_build.sh` writes that key with `sign.py pubkey`, and a
  secure configure without it fails. The check is `core/ota/gbl_verify.c`, behind
  `core/crypto_port.h` (OpenSSL on the host, PSA on the main SoC); its host tests hold its verdicts
  to `gbl.py`'s. A step reads at most 256 bytes, so it runs inside the slot check's slices.
- `test_gbl_oracle.py` checks the oracle on committed vectors with no Commander;
  `test_sign.py --commander` drives Commander and fails without it.

## Default credentials

A secure build never embeds a credential this repository ships: the default Thread key
(`COPROC_LINK_THREAD_DEFAULT_KEY`, or a build's own from `NODESCALE_THREAD_DEFAULT_KEY`) or the
Wi-SUN demonstration chain the SDK's Wi-SUN template carries into each project's configuration
and the port's build generates into `sl_wisun_config.c`. `tools/check_no_default_creds.py`, run
by `secure_build.sh` on every secure image, is the proof: it fails on those bytes and on the
Thread join by name's text, and it fails on every dev image, which shows it can see them.

- A secure Thread node joins only with the dataset typed at its USB (`thread join`). Code that
  joins by name, or builds a dataset with the default key, stays behind
  `#if !defined(NODESCALE_SECURE_BUILD)`.
- A secure Wi-SUN image carries no Wi-SUN credential, so it is no secret and one image serves
  every site. Each node makes its own key, which never leaves it, and is enrolled over its USB
  (`ports/wisun/node/net_wisun_cred.h`): `cred csr` prints a signing request for its EUI-64,
  the gateway signs it with its site CA (`nodescale-gateway enrol`), and `cred put` and
  `cred apply` give the node its certificate and the CA. Until then it does not join. The
  demonstration chain stays behind `#if !defined(NODESCALE_SECURE_BUILD)` (`wisun_creds.h`), and
  `net_wisun_cred.c` is compiled into secure builds only.
- `cred`'s status line and the `cred` subcommands are a contract with the gateway's enrolment
  tool: change them only with it. Every subcommand but the status line stays usb-only in
  `shared/mesh_commands.py`: a credential the mesh could set would let whoever holds the gateway
  replace a node's.
- The scan and the build refusals prove the secure join has no default path; `gw-site-join`'s
  tests prove only that the gateway prints its own network's dataset, and the enrolment's pure
  rules (`net_wisun_cred_policy.h`) have host tests. That the stack takes the key and the node
  joins after `cred apply` is `board:wisun-enrolment` in `docs/Security.md`.

## Bundle signatures

A secure build installs only a bundle signed by the site key it was given over USB, and refuses
every bundle while it holds none (`core/ota/bundle_sig.h`; `docs/FirmwareUpdate.md`
§4.2).

- The bundle format has one description, `core/ota/bundle.h`. A change to it changes every
  parser in the same commit (`bundle.c`, `python/tools/bundle.py`, the gateway's
  `bundle_rules.py`) and remakes `shared/bundle/vectors/` (`make_vectors.py`); each parser's
  tests hold it to `vectors.txt`, so one that drifts fails its own test.
- `site key <hex>` stays usb-only in `shared/mesh_commands.py`: a key the mesh could set would
  let whoever holds the gateway install code.

## Self-recovery

A committed core is on trial until the coprocessor link and the gateway's registration confirm it; one that
does not puts the previous core back by itself (`core/ota/fw_trial.h`;
`docs/FirmwareUpdate.md` §2.3).

- `fw_trial_port_init()` stays the first thing `app_start()` does after the boot record: a
  boot-path change goes after it, so a core that hangs in that change still has its boot counted.
- A change to the policy keeps `core/tests/test_fw_trial.c` passing: it injects a reset after
  every step, and fails on a state or an action no run reaches.

## What a secure build runs

A secure build runs only the signed application's code: `firmware/node/mp/modules/_paths.py`
gives it an import path of the installed application's folder, its `lib/` and the frozen modules,
never `/apps/dev`, `/lib` or the current folder; native `.mpy` loading is compiled out (with an
`#error` in `mp/mpconfigport.h` if it is ever on); and `core/ota/bundle.c` refuses a bundle that
declares native code. `_boot.py` learns the profile from `_profile.py`, which
`cmake/secure_profile.cmake` writes and the port's manifest freezes.

- A new place Python code is imported from goes in `_paths.py` with an entry for each profile,
  and a case in `python/tests/test_boot_paths.py`, in the same change.

## The mesh command lockdown

The gateway runs console commands on a node through the node protocol's `cmd` request. A secure
build answers that way only the lines `shared/mesh_commands.py` classes mesh-read (read-only
status), and refuses everything else with one reply; USB is never filtered, and a dev build answers
every line. An application's `nodescale.cli.run()` is held to the same lines. The filter is
`core/cli_policy.h`, called from `core/node_proto.c`'s `cmd` branch and from `node/cli.c`'s
`cli_vm_post()`, and nowhere else.

- A new command or subcommand gets a class in `shared/mesh_commands.py` in the same change, and
  `core/mesh_commands.h` is regenerated (`python3 shared/mesh_commands.py --generate
  firmware/core/mesh_commands.h`). Make test fails on a stale header and, through
  `tools/check_mesh_classes.py`, on a registered command the table does not name, and on more
  registered commands than the console's table (`MAX_COMMANDS` in `node/cli.c`) holds. It counts
  registrations in headers too, and not those in comments; a tree that outgrows the table raises
  `MAX_COMMANDS` in `node/cli.c`, as the check reads it there, not with `-D`.
- Class a line mesh-read only if it changes nothing on the node. Anything that runs code,
  erases, renames, rejoins, reboots or writes is usb-only.
- Commands an application registers at run time are refused over the mesh on a secure build.
- `core/tests/test_cli_vm.c` holds `nodescale.cli.run()` to the mesh's answer for every line of
  the table, in both builds.
- The SDK's fake `nodescale.cli.run()` on a `Node(secure=True)` refuses the same lines, from a
  copy of the table's command names and mesh-read lines in
  `python/sdk/src/nodescale_sdk/_abi.py`: a change to the table regenerates it too
  (`python3 firmware/python/tools/gen_sdk_abi.py`), and `python/tests/test_sdk_abi.py` fails on
  a stale copy.
