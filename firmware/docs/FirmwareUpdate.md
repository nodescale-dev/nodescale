<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale firmware update

How a NodeScale node's software is updated. A node with a coprocessor runs three things that
update apart: the **core image** on the main SoC (the core, the MicroPython VM and, where
the main SoC carries it, the mesh radio), the **coprocessor image**, and the **application
bundle** the core runs. A node without a coprocessor has no coprocessor image. The gateway drives
all three over the mesh, by unicast TFTP or by multicast, through goals in the data model; an
operator can install any of them over the node's USB port (§7). How the platform works is
[`TheoryOfOps.md`](TheoryOfOps.md), whose 6.1 is the flash map these updates write into. The
multicast receiver and its wire format, application bundles (target 3) among them, are
[`MulticastUpdate.md`](MulticastUpdate.md); the gateway's side of a rollout is
`gateway/gateway-server/src/core/firmware/`. A board on the node's header with its own
microcontroller is updated by the application, not the core (§9).

Each of the three is a different case, and everything below follows from it:

| | Core image | Coprocessor image | Application bundle |
|---|---|---|---|
| What it is | `main-v<M>_<m>.gbl`, LZMA-compressed | `coproc-v<M>_<m>.gbl` | `<app>-<version>.fpk` (§4.2) |
| How often | rarely: a core release | rarely: an SDK, stack or hardware change | whenever the application changes |
| Installed by | the main SoC's bootloader, from the slot | the coprocessor's serial bootloader, fed from the slot by the core | the frozen installer (`_install.py`), into the application's image at the slot's top |
| Staged in | the main SoC's one storage slot (`TheoryOfOps.md` 6.1) | the same slot | the same slot |
| What the node loses | a reboot; on Wi-SUN a rejoin | the coprocessor for a while (about 13 s on the reference node); on Thread, where the coprocessor carries the mesh, the node is off the mesh for it | a VM restart; the node stays on the mesh |
| If the new one is bad | a new core is on trial, and one that never proves itself is replaced by the core before it (§2.3) | the bootloader keeps control and the next attempt finds it (§3) | the trial rolls back to the rollback copy, or to no application without one (§4.3) |

### On the reference implementation

The reference node is two Silicon Labs EFR32 parts: the main SoC is an FG25 (`wp2_fg25_app`,
its bootloader `wp2_fg25_boot_app`) and the coprocessor an MG24 (`wp2_mg24_app`, its serial
bootloader `wp2_mg24_boot_app`). Image files are `.gbl`, the Gecko Bootloader's format, made
with the vendor toolchain's Commander; the main SoC's bootloader is the Gecko application bootloader with one
storage slot of 640 KB (80 pages of 8 KB), and NV is the vendor's NVM3. Figures in this document
(page counts, transfer times, rates) are this node's.

- **The image check** reads the product ID in the image file's application tag
  (`SL_APPLICATION_PRODUCT_ID`); the core's ends in the flash layout's number, and the
  coprocessor's is `Firia WP2 MG24`. A core built for another board on the same chips would run
  on this node's main SoC and drive its pins wrongly, the coprocessor's boot inputs among them; the
  product ID keeps it out (§2.1).
- **The coprocessor DFU** runs at the link's 921600 baud. The serial bootloader must be version
  -102 or later, which runs at 921600 on the coprocessor's crystal (§3).
- **Signing**: `tools/secure_build.sh` signs through Commander's external-signing flow, and
  writes `<project>-<profile>-secureboot.s37` for a debug probe. A production board holds the
  bootloader's key in the Secure Engine (§2.4). The core checks signatures through PSA Crypto
  (`ports/wp2/wp2_fg25_app/crypto_psa.c`).
- **The USB console** (§7) enumerates as VID/PID `544d:5750`, by which a host can find the
  node's port.

---

## 1. Versions and goals

The firmware twins are `node`'s (`fwMain*` the core image, `fwCoproc*` the coprocessor image):

| Property | Meaning |
|---|---|
| `node.fwMainCur` / `fwCoprocCur` | The running core / coprocessor version. `fwCoprocCur` comes from the coprocessor link's `hello` at each session (`coproc_core.c`) and is 0 until the first |
| `node.fwMainSet` / `fwCoprocSet` | The goal (RW_NV), the gateway's. Positive: install this version, downloading it if the slot does not hold it. Negative: enrolled in a multicast campaign for that version ([`MulticastUpdate.md`](MulticastUpdate.md)). Zero: no goal |
| `node.fwMainPct` / `fwCoprocPct` | Progress percent |
| `node.fwMainSta` / `fwCoprocSta` | `fw_ota_state_t`: IDLE, DOWNLOADING, ARMED, COMMITTING, ERROR |
| `node.fwMainErr` / `fwCoprocErr` | Why, while the state is ERROR (`fw_ota_err_t`) |
| `node.fwMainArm` | The core image held armed in the slot (0.0 = none) |
| `node.fwMainCmt` | The gateway's commit signal for the armed core image (RW, not NV) |

The bundle's twins are the `app` feature set's, `app.set` the goal (§4.4).

`firmware/node/ota_mgr.c` runs the firmware goals once a second (and the boot re-check of the
slot, §2.1). Its `mfota` command shows the enrollment, the image in progress, the slot, the last
download and the coprocessor DFU. It takes the goals in this order:

1. **Drop a stale goal** (`drop_stale_goal()`, the one place the firmware writes `fw*set`). The
   last version seen running on each chip is kept in NV (`NV_KEY_LAST_MAIN_FW`,
   `NV_KEY_LAST_COPROC_FW`). When the running version changes to anything but the goal (a debug-probe
   flash, a board swap), the goal drops to 0, so it can never download a downgrade nobody asked
   for. A negative goal whose version runs is an enrollment met, and is cleared. A missing record
   counts as a change; a version of 0 or below is never recorded or acted on.
2. **The core commit**, if `fwMainCmt` names the armed image (§2.2). It wins over anything else.
3. **The coprocessor goal**, before the core's, whose commit reboots the node (§3).
4. **The core goal**: a positive goal the slot does not hold armed or checking is downloaded
   (§2.1).

A goal met or withdrawn returns its `fw*sta` to IDLE. The firmware never acknowledges a goal by
clearing it. A terminal error holds that goal off for 300 s; a changed goal releases the holdoff at
once. Attempts are 5 s apart. Retry policy beyond that (counts, giving up) is the gateway's, which
judges completion on `fw*cur`.

**Firmware before the application.** `bundle_mgr.c` installs a bundle goal only while
`ota_mgr_busy()` is false: no download, coprocessor DFU, slot check or multicast image under way,
no core image armed or committing, no coprocessor apply in its grace, and no positive firmware
goal unmet. A release that changes the core and the application together lands in that order.

**A gateway to download from.** A download starts only once the node knows the gateway's address
from the gateway protocol (`net_core_gateway()`); until then it logs `OTA: waiting for a gateway to
download from` once and waits.

---

## 2. The core image: download, check, commit

A core update stages in two phases so a rollout does not disturb the mesh: the image is
downloaded and held, and the node reboots into it only on the gateway's commit.

### 2.1 Download and check

The image reaches the slot one of two ways, and both end in the same check and the same hold:

- **The unicast download** (`core/ota/fw_fetch.c` over `core/ota/tftp_get.c`, a TFTP read on
  `net_port`, so on Thread as on Wi-SUN), when a positive goal finds the image not staged. It reads the
  image by its file name (`main-v<M>_<m>.gbl`, `coproc-v<M>_<m>.gbl`) from the gateway's
  tftpd-hpa in 1228-byte blocks, with `tsize`, so `fwMainPct` is the true fraction. A failed
  transfer, a slot taken by another writer or one that reads back wrong is tried three times,
  then reported ERROR (`TFTP` or `SLOT_BUSY`) with the holdoff; a file the gateway does not have
  is ERROR at once. A goal withdrawn or changed mid-transfer ends it.
- **A multicast campaign** the node is enrolled in by a negative goal (§6).

The check (`firmware/node/fw_slot.c`) runs on AppMain in 20 ms slices: the CRC-32, then the
image's product ID, which must be this image's own and ends in the flash layout's number
(`TheoryOfOps.md` 6.1), then the bootloader's verify. An image built for another board or another
layout fails as `ERROR`/`VERIFY`, "built for another board", so a core for another board on the
same chip, which would run and drive the wrong pins, is never installed.

A checked image is **armed**: `fwMainArm` names it and `fwMainSta` is ARMED, and the node holds it
without rebooting. The hold survives a reboot: a staged record in NV (`NV_KEY_FW_STAGED_IMAGE`)
names the image, and 5 s after boot the slot is checked again and the image re-armed
(`fw_slot_restore_staged()`). One exception is a commit cut short on a core that takes its
trial back (§2.3), whose boot deletes the staged record first. A check that cannot be scheduled
(the event queue full and its timer refused) leaves the record holding the slot, and
`fw_slot_poll()` checks it again each second until the check runs; a core delta whose check
stalled after its base is refused, so that restore drops it and the goal fetches the GBL.

**Nothing writes the slot while an image is armed or committing**, the next core image included:
the bootloader installs from it, and installs from it again after a power cut mid-install when it
finds no core it can start (§2.2).
`fw_slot_begin()` refuses every writer (`SLOT_BUSY`), and a USB update's `fg_init` is refused
with `a core image is armed: commit it, or change the goal` (§7). An `fwMainSet` naming another
version, an install's or a multicast enrollment's, disarms the image (`fw_slot_disarm_for()`, from
`ota_mgr.c`, before anything else the goal starts): `fwMainArm` returns to 0, the staged record is
deleted, and the new goal's download may begin. A committing image is never disarmed, nor the
previous core a revert holds armed for its install (§2.3), whatever the goal names.

### 2.2 Commit

The gateway writes `fwMainCmt = <version>`. `fw_slot_commit_if_armed()` accepts only the armed
version with no check pending; it reports COMMITTING, sets the image to bootload and reboots
into the bootloader (`bootloader_rebootAndInstall()`) through the runtime's one reset path,
0.2 to 1.2 s after its log line, which names the cause. The update manager's one-second
tick makes it (`fw_slot_poll()`), in the main loop, so a tick lost to a full event queue only
delays it.
`fwMainCmt` is not NV, so it is 0 again in the image that boots. The bootloader installs the image
only at that reboot: setting it to bootload writes nothing, so any other reset before it boots
the running core again, and so does a power loss before the bootloader starts to write the core. The
bootloader writes the core's start address last, so after a reset once it has started, it finds no
core to start and installs the image again, in an ordinary build as in a secure one. Two moments are
exceptions: while it erases the core's first page, and while it writes the start address. What a
power loss then can leave is in `Security.md` §7. The staged record
is deleted once the new version runs. The application and `/data` survive in LittleFS, unless the
new core took the file system's room (§4.5).

A commit refused before its reboot, because the bootloader does not take the image or the trial's
record does not write (§2.3), leaves the running core running: the node reports `ERROR` with the
reason (`VERIFY` or `WRITE`) and sets `fwMainCmt` and `fwMainArm` back to 0. The image is still in the
slot, so 60 s later the node checks it from its staged record, as at a boot, arms it and reports
ARMED, with no reboot, and the gateway's next commit tries again. A refusal that lasts is therefore
paced by the gateway's own retries. In those 60 s the slot takes any writer but a data file,
which ends the wait: what it held is gone. The goal itself does not fetch the image again meanwhile,
as an error waits 5 minutes. A goal that has moved on disarms the image as soon as it is armed again, and
an image that no longer checks is fetched again.

### 2.3 Self-recovery: a new core on trial

A new core is on trial until it proves it can be updated again: until the coprocessor has
answered on the link (its version arrives in the link's `hello`) and the gateway has acknowledged
its registration. One that does not, within 3 boots or 10 minutes of one boot, is replaced by the
core it replaced. The coprocessor's answer is required on every node: one without a coprocessor
(`dk_fg25`) never confirms a new core, which goes the way of one that does not prove itself. The
policy is `core/ota/fw_trial.c`, pure and host-tested; the port's half is
`firmware/node/fw_trial_port.c`. Dev and secure builds alike.

- **At commit** (`fw_slot.c`, after the image is set to bootload, before the reboot), the port
  writes a trial record to NV (`NV_KEY_FW_TRIAL`): the new version and the running one, the
  previous core. A core on trial that commits another keeps the last confirmed one as the
  previous, and its own boot count until the new core first runs; one that commits itself again keeps
  its trial, its boots included; so does a core putting the
  previous one back (reverting or awaiting it), its boot count then the full one, so it reverts
  again at its next boot if the new core never runs. A reset before the commit's reboot, or an
  install the bootloader refuses, boots the running core again (§2.2). Its boot drops a record
  naming a core that never ran or, when the committing core was on trial or putting the previous
  one back, takes its own trial back and counts this boot after its earlier ones, so it is still
  replaced if it is bad. Taking it back, the boot deletes the staged record of the commit that
  never installed, then saves the record, both before the boot's restore (§2.1) would arm that
  image again: the slot takes no fetch while it holds an armed image, so the revert could not
  fetch the previous core. In that order a reset between the two takes the trial back again. Both
  steps are the policy's (`fw_trial_boot_steps()`), which the port runs with its drop and save
  named in one table. A drop that fails (an NV read or the delete) holds the save, and the tick
  runs the same steps again; the drop deletes the record only while it is still the commit's (a
  core image of that version, with nothing staged since the boot), and otherwise gives up and
  keeps it, as does a commit or a confirm made meanwhile. The boot's
  restore waits while a drop is owed, so a late one leaves nothing armed. One that never lands holds
  the trial before its window: a known limit, which needs an NV that takes no delete, and such an NV
  would not take the trial's record either. A goal that still names that core downloads and arms it again while the
  core is on trial, and the gateway's commit of it installs it on trial against the last confirmed
  core. If the revert starts first (the window passes, or a reset takes the bad core past its
  boots), that image blocks the revert's fetches as any image the gateway armed does, until the
  gateway commits it: it does while the node reverts, and a commit that never installs then takes
  the trial back again, but not once the node awaits the previous core and reports its revert
  pending. The revert then waits behind that image until the goal changes, a known limit.
- **A record that does not write** refuses the commit: no reboot into a core with no trial to
  replace it. The running core stays, its trial as it was, and the node reports `FW_OTA_ERROR`
  with `FW_OTA_ERR_WRITE`, then arms the image again for the gateway's next commit (§2.2). A
  core delta's commit gives back the application's place it took. The exception is a commit made
  while a take-back's drop is still owed: a refused one leaves that drop owed, so the tick's next try
  deletes the staged record and a reboot arms nothing from it. A revert's own install refused this way
  is asked for again by the trial each time the slot arms its image, about once a minute, or once the
  trial's own backoff has fetched it again. That has no limit, but it reboots nothing.
- **At boot**, before the coprocessor link and the network (`app_init.c`), the record counts the
  boot of a core on trial. The fourth boot starts the revert. A record that does not read in 3 tries is
  kept for the next boot, and this one runs with no trial.
- **The confirm** clears the record. A confirm that comes late, while the revert is still
  fetching, also cancels it: a core that reaches the gateway is good. From a commit to its
  reboot (0.2 to 1.2 s) the trial does nothing but finish writing its record: the tick that runs then is the outgoing core's, whose
  registration and uptime say nothing about the new one, so it neither confirms nor starts a revert.
- **The revert** fetches the previous core by TFTP (`main-v<M>_<m>.gbl`, §2.1) from the gateway
  the node knows, and once the slot holds it checked and armed, commits it as in §2.2. The goal
  often still names the core that failed; it does not disarm the previous core the revert holds
  (`fw_trial_keeps_armed()`, which matches by version), so the install follows the fetch. The trial
  drops no image another writer armed but a take-back's own cut-short commit (above), and keeps no
  other armed: one armed over USB (§7) or by the gateway waits for its commit only while the goal
  is 0 or names it, since a goal naming another version disarms it (§2.1). While a node awaits,
  the goal often still names the core that failed, so a core armed over USB then is disarmed
  before its commit, a known limit. Once committed, it is that commit's: if a reset in the reboot
  delay or a refused install cuts it short, the take-back drops it, and it is written again. A
  revert's fetch tried meanwhile fails and counts as one. Each attempt is counted in NV before it
  starts, so one a reset cuts short still counts. A boot's first attempt starts at once, so a core
  that crashes soon after boot still gets a whole fetch in; later attempts in the same boot wait
  30 s doubling to an hour.
- **Awaiting the previous core.** After 3 attempts without success the node stays on the new core
  and reports `ERROR`/`REVERT_PENDING` on `fwMainSta`/`fwMainErr`. It counts no more boots toward a
  revert, so it never boot-loops, and it keeps fetching: within a boot on the backoff, and across
  the boots of a core that keeps crashing, at once on one boot in 1, 2, 4 ... up to 64. A gateway
  outage that clears still recovers it.
- **A previous core the bootloader refuses.** Each install of the previous core is counted in NV
  as the node reboots into it, so a reset before that uses up no try. When 5 have booted the new core again, the bootloader does not take that image:
  the boot deletes its staged record, so that nothing arms and installs it again, and the node stays
  on the new core, reporting `ERROR`/`REVERT_PENDING`, with no more fetches or installs of its own
  (`trial: awaiting-previous ... given up` in the console). As with any node awaiting, no core goal is
  acted on and the gateway holds its target, which it cannot tell from one still fetching: a known
  limit. A confirm still clears the record, and a core written over USB (§7) or a cable still replaces
  it. If that core's own commit is cut short, or its install refused, the take-back (above) starts the
  revert again, with 5 more installs.
- **Reinstalled.** With the previous core running again, the node reports `ERROR`/`REVERTED`, and
  the goal is dropped (§1: the running version changed to one the goal does not name). While the
  goal is 0 or names the reverted version, no core goal is acted on, so a gateway that sends it
  again cannot install it again; a goal for any other version releases the record.

What this cannot recover: a core that never reaches the network (no IP, no fetch), and on Thread a
core whose coprocessor link is broken, since the coprocessor is then the node's radio. Both still
need a cable. The thresholds are `FW_TRIAL_*` in `core/ota/fw_trial.h`.

### 2.4 Signed images

A dev build's bootloader takes any well-formed image. A secure build's (`NODESCALE_SECURE_BUILD`,
the firmware `AGENTS.md`) takes only an image signed by its key, and starts only a core whose own
secure-boot signature verifies. `tools/secure_build.sh` makes both signatures with
`python/tools/sign.py` and writes `<project>-<profile>.gbl` (what the gateway sends) and an image
for a debug probe beside the build. `python/tools/gbl.py verify <image> --key <public key>` checks
a file the way the bootloader does. A test board's bootloader learns the key from the token file
`sign.py genkey` writes, flashed to its top page; a production board holds it in the chip's
secure key storage.

### 2.5 As a delta from the running core

A core update reaches the node as a delta when one serves: `<prefix>-v<goal>.v<cur>.gbd`, the new
core as a patch from the one the node runs (`core/ota/core_delta.h`). The node rebuilds the new
core's program bytes from its running core, read in place, compresses them again with its own
LZMA encoder (`core/ota/lzma_enc.c`: the bootloader's 8 KB dictionary, `lc1 lp1 pb2`, an end
mark), and writes an ordinary LZMA GBL into the slot: the target GBL's header and application
tags, which the delta carries verbatim, one LZMA program tag and the end tag. The bootloader
installs it as any GBL, through the same checks and the same commit (§2.2).

**The fetch.** `ota_mgr.c` asks for the delta first while the core's own target's `cur` property
(`fwMainCur` on the reference node) names a version, the
bootloader enforces neither signed nor encrypted upgrades (the node writes no signature), and the
goal is not refused as a delta. A failure that says nothing of the delta (the network's, a slot busy
or taken, a slot that does not read back what arrived) is tried again as a delta while the goal's
attempts last. Any other (no such file, a header refused at its first block, a check that fails, a slot
page that does not erase or write), or
a slot's that outlasts them, refuses it, in NV (`NV_KEY_CORE_DELTA`), and the goal fetches the GBL with
the GBL's own attempts. The refusal is kept until the goal changes or is met.

**The gateway** keeps each GBL of a self-applied target (the pack's `ImageApply.SELF`) in `bases/`
by version, so the version a node reports names its base, and before it writes the goal writes the
delta from that base (`gateway/gateway-server/src/core/firmware/rules/core_delta.py`). It sends
none, and the node fetches the GBL, when it has no copy of the node's core, when the delta comes to
more than half the GBL, when the delta's pages and the rebuilt GBL's (the GBL's size and 5%) would
not fit the slot's pages together (80 on the reference node), or when the GBL holds a tag the node does not write (a signature,
encryption, metadata, a bootloader or SE upgrade).

**The check** (`fw_slot.c`, `firmware/node/core_z.c`) runs in the slot's 20 ms slices, as any
image's. The delta lies where a bundle in transit lies, at the top of the pages below the
application's area. After its CRC-32:

1. the first bytes of the running core hash to the delta's base (the first 8 bytes of a
   SHA-256), or the delta is for another core;
2. the refusal is written to NV, so a fault or a watchdog reset in what follows leaves the goal
   fetching the GBL (a staged delta record is not restored while its version is refused); if NV
   does not take it, the delta is not used;
3. the dry run: the whole rebuild, nothing written. A second decoder with the bootloader's own
   limits (10 KB of probabilities, an 8 KB dictionary) expands the encoder's stream as it comes,
   and both the image and its expansion must hash to the delta's SHA-256. It yields the stream's
   length and CRC-32, and the GBL and the delta must fit the slot together.

Then the refusal is deleted and the delta is armed like the core's own image: its `arm` property,
ARMED, and a
staged record that names it and where it lies, so a reboot checks it again.

**The commit.** The commit property first runs a preflight that changes nothing: the rebuild's
memory from the C heap, and, when the GBL and the delta do not fit together below the application's
area, an application area with
no install, trial or restart in progress (a running application is released by the take). A refusal leaves the image armed, and the gateway's
next commit tries again. Then, in the same slices, with the core's state COMMITTING and the goals
waiting:

1. the refusal is written to NV again (if NV does not take it, the delta is disarmed and the
   goal fetches the GBL);
2. the application's place is taken, as a core download takes it (§4.5), when the GBL and the
   delta do not fit together below the application's area: the application is released, and the commit waits for the VM to start again without
   it;
3. the delta moves to the slot's top, page by page from the top down, and its CRC-32 is read
   back;
4. the GBL's pages are erased, one a slice;
5. the rebuild writes the GBL from the slot's start, all but its end tag;
6. the GBL is read back from flash and expanded by the bootloader-limited decoder, which must end
   on its end mark and hash to the image;
7. the end tag is written: only now does the slot hold a GBL the bootloader would take;
8. the GBL's CRC-32 is learned, then its product ID and the bootloader's verify, as for any GBL.

It installs as §2.2 from an ordinary staged record of the core's own image, unless the goal moved
meanwhile: then the rebuilt GBL stays armed as any such image, which the changed goal disarms.

**A failure installs nothing.** Any step that fails erases the slot's first page once writing has
begun, so no GBL header is left, ends the take of the application's place, clears the `arm` and
commit properties and reports DOWNLOADING; the refusal in NV fetches the GBL. A reset in the middle (a
fault, the watchdog, a power cut) leaves no staged record, and an end tag only after the read-back
passed; the bootloader installs only on a commit's reset. The core region is never written by the
node. If the application's place was taken, the application is restored as after any core
download (§4.5).

**The bootloader's checks are its own.** The GBL is checked exactly as a downloaded one: the
structure and CRC-32 of its tags, the product ID, `bootloader_verifyImage()`, and at the install
the bootloader's own parse. A bootloader that enforces signed upgrades is never sent a delta.

**The slices.** Every step of the check and the commit is a few ms: 4 KB of the base
hashed, 256 B of the image rebuilt (`bundle_z_step` decodes no more of the patch than the step
has left to make), 512 B of the delta moved, 512 B of stream read back and at most 512 B of image
expanded from it. A slice takes another step of the same phase only while half again its
longest step so far still fits its 20 ms; a new phase starts a slice, and so do a page's erase,
the stream's end and `core_z_begin`, each slower than the steps around it.

**The cost.** The rebuild's memory, about 112 KB, comes from the C heap only while a delta is
checked or committed; none of it is the VM's. The node's own LZMA makes the rebuilt GBL a few
percent larger than the uploaded one, which the gateway's fit allows for. A debug GBL is larger
than a release one, so a debug core takes only a smaller delta beside it in the slot.

**On a board.** The host tests run the rebuild against the SDK's decoder, not the bootloader, so
what only the bootloader and the flash decide is a board test, run on a node with the release
core:

1. a core delta from the running release core to the next is fetched, checked, committed, and
   the bootloader installs the rebuilt GBL and the node boots the goal's version;
2. a reset at each phase of the commit (preflight, refusal written, the application's place
   taken, the delta moved, the rebuild, the read-back, before and after the end tag) leaves a
   node that boots its old core or the new one, never neither, and a goal that fetches the GBL
   after any reset before the end tag;
3. a slot holding a rebuilt GBL with no end tag is never installed, at a commit or at a reset
   with a bad application;
4. every slice of the dry run and the commit ends inside its 20 ms, read from the core's own
   slice log.

---

## 3. The coprocessor: a DFU through the core

The coprocessor has no storage slot. Its image is staged in the main SoC's slot like any other,
by the unicast download or a campaign, and checked there (the CRC-32 and the coprocessor's product
ID). A secure build also checks the image's signature there, before any DFU (§3.1). A positive
`fwCoprocSet` naming the staged image starts the DFU (`firmware/node/coproc_dfu.c`):

1. The core sends `bootloader` on the link; the coprocessor's application reboots into its serial
   bootloader (`bootloader_rebootAndInstall()`, a system reset).
2. The core suspends the link client and probes with `get`, every 250 ms and for up to 8 s, at the
   link's baud rate, each probe after a lone frame delimiter, until the bootloader answers with its
   negative version. A bootloader older than the one the core requires is refused (the attempt
   ends as refused and the staged image is kept), and one that runs at another rate never answers
   (no link). Changing the bootloader is a debug-probe flash.
3. `dfu_init`, then `dfu_chunk`s of 1024 bytes read from the slot, `dfu_check` and `reboot`.
   `fwCoprocPct` rises with the bytes sent.
4. The link client takes the UART back, and its `hello` to the new image reports its version.
   The goal allows 120 s for that before an unmet goal counts as a failed apply.

An attempt that loses a reply, or a bootloader that refuses a chunk, ends the attempt; the next
starts over from `dfu_init`. Three attempts per goal, then `ERROR`/`COPROC_RPC` and the 300 s holdoff.
A bootloader that fails `dfu_check` condemns the staged image, and the goal downloads it again. On
Thread the coprocessor is the node's radio, so the node is off the mesh for the attempt: a 310 KB
image takes about 14 s on the reference node, bound by the coprocessor's flash writes.

**The DFU invariants.** These hold for the coprocessor's serial bootloader:

- **A `dfu_chunk` is never sent twice.** The bootloader ignores the offset and writes each chunk
  where the last ended. Recovery from any lost reply is a fresh attempt from `dfu_init`.
- **The bootloader keeps control of an application it could not complete**, so a coprocessor left
  in its bootloader has no link session, and the next attempt goes straight to the probe.
- **`fwCoprocPct` is monotonic within one attempt**; a decrease means an attempt restarted.
- **The coprocessor's watchdog is armed but never locked** (`runtime/reset.c`), and the entry to
  the bootloader is a system reset, so the bootloader never inherits a running watchdog.

The core feeds the coprocessor from a checked image in flash, never by relaying a mesh download.

### 3.1 The signature, before the DFU

On a secure build the coprocessor's bootloader takes only an image signed by its key, but it
learns that only at `dfu_check`, after the DFU has overwritten the coprocessor's application: a
tampered image leaves the coprocessor in its bootloader until a good one is sent, and on Thread
the node is off the mesh until then. So a secure core checks the image's signature itself while
the image is staged, and refuses a bad one before the DFU starts (`FW_OTA_ERROR`/`VERIFY` on
`fwCoprocSta`, and `mfota`'s `verify fail` count).

The check is `core/ota/gbl_verify.c`, run as a phase of the slot check (`firmware/node/fw_slot.c`):
each AppMain slice steps it until its 20 ms is spent, and each step reads at most 256 bytes of the
slot or runs the ECDSA P-256 verify, which reads nothing. It walks the image file's tags (`.gbl`, the reference port's Gecko Bootloader format) the way the
bootloader does (format version 3, not encrypted, the header's signed bit, the end tag's CRC-32,
nothing after the end tag but 0xFF padding) and verifies the signature tag over the SHA-256 of
every byte before it. The key is the one the core image itself is signed with:
`tools/secure_build.sh` writes it with `sign.py pubkey` and the build compiles it in
(`cmake/secure_profile.cmake`, `secure_profile_radio_check`), so a core and the coprocessor images
it accepts are always signed by one key. A dev build compiles none of this.

The check does not judge the core inside a coprocessor image; that is the coprocessor
bootloader's secure boot. The core's host tests (`core/tests/test_gbl_verify.c`) run it through
OpenSSL behind `core/crypto_port.h` and hold its verdicts to `python/tools/gbl.py`'s
(`host/gbl_agree.py`); the node runs it through the port's crypto. How long the verify takes on
the node is a board measurement.

---

## 4. Application bundles

### 4.1 What a bundle holds, and the application directories

The installed bundle's code lives as a ROMFS image at the top of the image slot
(`TheoryOfOps.md` 6.1, `app_area.h`), sized to each install in whole pages, and the VM mounts
it read-only at `/apps/app` inside LittleFS's tree: the **application directory**, which the
application runs from. The VM imports the bundle's modules from flash in place, so their bytecode
takes no heap. Below the image can sit the **rollback copy**, a copy of the image that ran before
the last install, mounted at `/apps/prev`. `/apps/active` marks an application that passed its
trial, and `/apps/next` one on trial, naming it by the first 16 digits of its bundle's SHA-256.

A bundle holds everything the application runs with, so a rollback restores code and libraries
that belong together:

- **Code**, `.mpy` bytecode by default or `.py` source when the bundle is built `--source`
  (`TheoryOfOps.md` 8.2). The VM runs `main.py` as a file, so with bytecode `main.py`'s code
  is `app_main.mpy` and `main.py` is `import app_main`.
- **Its libraries**, under `lib/` in the directory, on `sys.path` after the directory itself:
  those `app.json`'s `lib` names, and the generated `nodescale_features` modules the code imports.
  The shared `/lib` is for development.
- **Shipped data** of any format (JSON, CBOR, CSV, binary tables): every file in the
  application's source directory is carried, and read with `open()` from `/apps/app.files/` in
  LittleFS (only code goes in the image; the rollback copy's are in `/apps/prev.files/`). It
  changes with each version and rolls back with the code. The code, with its `app.json` and
  `bundle.json`, must fit the slot beside what the slot stages.
- **Its `app.json`**, which the node reads at every start for the application's `networks`
  (`TheoryOfOps.md` 5.8 item 1). A bundle without one names none.
- **Its safe hold**, optionally: a `hold/` directory that runs from RAM when the application
  cannot ([`AppPartitions.md`](AppPartitions.md) 10.4).

**The device's own data** (calibration, learned state, site settings) lives in `/data/<app>/`,
which the installer creates and no install or rollback touches. A gateway push of a data file
there without a release is not built.

### 4.2 Format

The format is `firmware/core/ota/bundle.h`: one file, `<app>-<version>.fpk`, of `FPK1`, a CBOR
header (`app`, `version`, `api`, `mpy`, `trial`, `files` as path and length, and the optional
`pack`, `core` and `sig`), the files' bodies in order, a SHA-256 over all of it, and, when `sig`
names one, a signature of that hash. The header is at most 4 KB, with 1 to 64 files and paths of
at most 47 characters; `main.py` is required. Other unknown header keys are ignored. Paths are
relative, of `[A-Za-z0-9_.-]` segments, never `.` or `..`, and `bundle.json` is the installer's
own. `pack` names the application's pack, the namespace of its feature-set keys beside the
core's, and `core` the core sets it needs enabled (`TheoryOfOps.md` 5.3); a bundle without them
has no pack and needs none. `firmware/python/tools/bundle.py` builds a bundle from an
application's folder (`--apps` names the pack's `apps/`) and `show`s one; how is
[`AppGuide.md`](../python/docs/AppGuide.md).

**Signatures.** `sig` 1 is an ECDSA P-256 signature of the bundle's hash by the site key, r then
s, 64 bytes after the hash; absent or 0, the bundle is unsigned. The signature follows the hash
rather than sitting in the header because the hash covers the header, and so the scheme it names
is signed too: removing the signature changes the header, the hash and the bundle's identity.
Signing adds 69 bytes (the header's `sig` entry and the signature). Every core refuses a scheme it
does not know. A gateway that signs serves the signed form as `<app>-<version>.sfpk` beside the
unsigned `.fpk`, and makes its delta and transit file (§4.7) from the `.sfpk`: the core asks for
the delta, then the transit file, then the `.sfpk` and, if the gateway has none, the `.fpk`. A
secure build never asks for the `.fpk`, which it would refuse: with no `.sfpk` on the gateway
(an upload still being signed) the attempt ends as `NOT_FOUND`, and the next, after the hold-off,
starts again from the delta; if a delta or transit file was there but served nothing the node
installs (it did not stage, or what it rebuilt failed its check, as from a gateway that does not
sign), the next asks for the `.sfpk` alone. The slot refusing a form itself (too big, no room
beneath a transit file for its bundle, a first block it does not take) falls back the same way. A
transfer that fails without saying anything about the form (no answer, the slot busy or taken by
another writer, a write that failed, a read-back that does not match what arrived) ends the
attempt instead, and the next asks for the same form again. Each form rebuilds the same signed
bytes, which the node checks as one fetched whole.
`bundle.py build --sign <key>` signs with `sign.py`'s signers, and `show --site-key <pem>` checks a
signature.

A secure build (`NODESCALE_SECURE_BUILD`) installs only a bundle signed by its **site key**, the
public key of whoever runs the site, which it holds in NV and is given only over USB
(`site key <128 hex digits>`, X then Y; usb-only in `shared/mesh_commands.py`, so the gateway
can neither set nor change it). It refuses, with a named `app.err`, an unsigned bundle
(`UNSIGNED`), one whose signature is not the site key's (`BAD_SIGNATURE`: a byte changed and
rehashed, or another key), and every bundle while no site key is stored (`NO_SITE_KEY`: it fails
closed). A dev build checks no signature and installs signed and unsigned bundles alike. The
check is `core/ota/bundle_sig.c`, through `core/crypto_port.h`.

The gateway holds a site key of its own: a P-256 key it makes at the first upload (or when an
owner reads `GET /api/v1/firmware/site-key`), keeps in its key store readable by it alone, and
never serves. It signs every bundle its owner uploads into the `.sfpk`. The owner gives each
secure node that key's public half: the route returns the line to type at the node's USB, and
`gw-site-join` prints it with the `thread join` line. A bundle copied into the gateway's
library by hand has no `.sfpk`, so a secure node refuses it as `UNSIGNED`, and a gateway that
holds a site key will not send it by multicast.

Every parser of the format (the builder, the gateway's upload check, the node's) reads the
vectors in `shared/bundle/vectors/` and reaches the verdict its `vectors.txt` gives for each.

### 4.3 Install, trial and rollback

A bundle is staged in the image slot as its third target, beside the core and coprocessor images,
so it arrives the way they do and survives a reboot staged; an armed core image outranks it, and
staging an image displaces it (§5).

1. **Into the slot**: the unicast download (`core/ota/fw_fetch.c`) of
   `<app>-<version>.<hash>.fpd`, the bundle as a delta from the one that runs, then
   `<app>-<version>.fpz`, the bundle in transit (§4.7), then `<app>-<version>.sfpk`, the bundle
   signed (§4.2), then `<app>-<version>.fpk` (never on a secure build), from the gateway (the
   goal in `app.set`, or `app install <app> <version>`); ahead of time, a multicast campaign the
   node is enrolled in (§4.6); or over USB (§7). A goal naming the bundle the slot already holds
   skips the download; if that bundle then fails its check, it is fetched as the `.sfpk` (§4.7).
2. **Check**, on AppMain (`firmware/node/bundle_mgr.c`): the CRC as for any image, then the header
   against this core (`api` at most `nodescale.API_VERSION`, `mpy` this MicroPython's `.mpy`
   version and, for a bundle with native code, its native architecture and sub-version,
   `TheoryOfOps.md` 8.2; every set in `core` one this core compiles), then the SHA-256 over the
   slot in 16 KB slices, then, on a secure build, the signature (§4.2).
3. **Install.** The slot is leased and the VM restarted. Before `boot.py`, the frozen installer
   (`mp/modules/_install.py`) lays out a ROMFS image of the bundle's code and `app.json` and a
   `bundle.json` (every file's CRC-32, the bundle's `api`, `mpy`, `pack` and `core`; `_romfs.py`,
   byte for byte what MicroPython's own builder makes). The bundle carries files, not an image:
   the node builds the image. In order:
   - *Room in the slot.* Before anything changes the installer asks the core whether the slot can
     take the image (`_flashbdev.fits()`, the same rule as the placing): with no room for the
     code, or no room to keep the running application as the rollback copy when it would be kept,
     the install is refused and nothing is touched.
   - *Room in LittleFS.* The installer does not predict what LittleFS takes (how a directory
     splits depends on its tags and on when it compacts). It refuses up front only a bundle that
     cannot fit: one needing, at least (each file's CTZ blocks and a pair for each directory),
     more than the free blocks and the most the rollback copy's files could give back.
   - *Files, before the slot is touched.* It writes the bundle's other files to `/apps/new.files`
     and a new safe hold to `/apps/hold.put` (each read back; the hold's steps are
     [`AppPartitions.md`](AppPartitions.md) 10.8), so a full file system or a write that fails
     costs nothing that runs. A write LittleFS finds no room for (ENOSPC) is tried once more as
     it was before anything is given up: LittleFS can report no room while blocks are free (those
     freed since its lookahead last scanned), and the failed write makes it scan again. If it
     still finds no room, what was written goes, with the free blocks as they were. Then, if the
     rollback copy's files surely make the room the install needs (their CTZ blocks and a pair a
     directory), the copy is given up and the write tried once more (the outcome reads "installed;
     the rollback copy was given up for room"); if they do not, the copy is kept and the install
     is refused ("no room in the file system, the rollback copy kept"). Never the running
     application.
   - *Placing* (`app_area_place()`, in the core). When the application in the image passed its
     trial (`/apps/active`, no `/apps/next`) and passes its check, the core copies that image
     below the new image's place first, as the rollback copy; otherwise any copy the new image
     leaves whole is kept. A running application is never placed over without its copy: an image
     that would leave no room for it beside what the slot stages is refused
     (`SLOT_PLACE_NO_COPY_ROOM`), and the bundle build refuses such a bundle first
     (`tools/bundle.py`: an image twice plus the bundle staged must fit the slot), so a field
     refusal is never how an application's growth is found.
   - *Switching.* The installer renames `/apps/new.files` to `/apps/app.files` (the old files move
     to `/apps/prev.files` when they were copied), erases the image's pages at the slot's top, and
     only then writes the trial marker `/apps/next` for the new bundle, so a reset from here on is
     a failed trial. Not before the erase: while the image that ran is whole, `/apps/next` names
     that image's own bundle if it is on trial, or nothing, so a start never takes an untried
     image for a return to the copy and makes it active. It then writes the image from the slot
     (memory-mapped, read through `nodescale._bundle`) in 1 KB pieces, reads it back, and only
     then names the new hold's `hold.json` and mounts the image at `/apps/app`.
   - *A failure after placing* goes back to the rollback copy, which is then the application that
     ran, as a failed trial does: `back()` mounts both images first, since the check finds an
     image only where it is mounted (unmounted, the copy looks missing, and both would be dropped,
     leaving only the safe hold).
4. **Trial.** The VM starts `/apps/app` under the trial (`TheoryOfOps.md` 5.8):
   `nodescale.sys.ready()` within the bundle's `trial` seconds, and then that long again with no
   failure (`main.py` crashing, ending, stopped or hung, or the heap staying low), the quiet
   window. The core keeps the trial in NV (`NV_KEY_APP_TRIAL`) from its start to its end.
5. **Pass or fail.** Pass: once the window has passed, the core has the VM rename `/apps/next` to
   `/apps/active` (atomic in LittleFS), and the bundle is installed. Fail, or a reset other than a
   power loss: the next start removes `/apps/next` and writes the rollback copy back to the top as
   the image (`app_area_restore()`), its files moving back to `/apps/app.files`, and runs it. With
   no copy, the record drops the image and no application runs. A power loss (power-on or
   brownout) before `ready()` or in the window starts the trial again and keeps the new
   application, three times for one trial; the fourth fails it. Just before the rename the core
   marks the trial's record passed, so any reset after it (a power loss or not) ends the trial
   passed at the next start, with no second trial: the VM finds `/apps/active` there already and
   the bundle is installed. A trial whose image fails its check, so that the copy runs in its
   place, fails at once (`damaged`), without a restart, and its pass is refused. The node stays on
   the network throughout; only the VM restarts.

**A reset anywhere** in an install, a return to the copy or `app rollback` leaves one whole
application at the next start, never a mix. The record keeps the copy until the image holding it
is written back, so a return cut short is begun again. A files directory moves only after the
image it belongs to, and the start puts it back with its image when a reset fell between the two
(`settle()` in `_install.py`: each image's files are those that pass its `bundle.json`'s CRC-32s).
`/apps/next` names the bundle on trial, so a start that finds the copy already back at the top
(the image no longer the bundle it names) takes it as returned and marks it `/apps/active`.
`firmware/python/tests/test_app_area.py` cuts the power at every write of each and checks this,
and fails every file-system write of an install in turn (ENOSPC, on a file system that counts
blocks as LittleFS does): the application that ran runs after each, and while the slot was not
yet touched, its copy too. Its `-k micropython` test holds the installer's block count to
LittleFS itself on the unix port.

During a trial, nothing gives up what the trial may return to: a download that would drop the
rollback copy or take the image is refused until the trial ends.

**Rollback by hand.** While the rollback copy holds the bundle that ran before, `app` names it
(`previous:`, reported by `_boot.py` at each VM start from its `bundle.json`). `app rollback`, on
USB or over the mesh's `cmd`, restarts the VM with the request; `_boot.py` checks the copy as it
checks any bundle before running it (its `bundle.json`, this core's API and `.mpy`, each file's
CRC-32), writes it back to the top as the image, moves its files back to `/apps/app.files` and
writes `/apps/active`. No trial: it ran here before. The image it replaces is gone, so there is
no rolling forward and no second rollback. A copy that fails the check, or none, is refused and
the image runs on (`app`: `last: rollback refused: <why>`). A copy is there only after an
install that replaced an application that had passed its trial, and a download that needs its
pages drops it (§5). Rolling back drops a goal naming another bundle (`app.set`), as an install
outside the goal does (§7), or the goal would install it straight back; an enrollment stands.

**Another pack.** A bundle of another pack than the one running starts with no application set
registered (the last pack's keys may mean other sets), and while on trial it neither reads nor
writes the registered sets' NV records, which belong to the pack installed last
(`NV_KEY_APP_PACK`); its `nodescale.nv` records go to a staging range of their own until the trial
passes (`nv_stage.c`, `TheoryOfOps.md` 6.4). Passing the trial makes its pack theirs: the old
pack's records are deleted and its own values committed. A rollback finds the old pack's records
untouched; one to a bundle of another pack takes over the NV records as an install does, so the
pack's sets start from their defaults and the gateway sends its targets again.

What installs is always a whole bundle, named by its SHA-256; it travels whole, compressed or as a
delta from the bundle that runs (§4.7).

### 4.4 From the gateway

The `app` feature set (key 13, `shared/features_core.py`) carries the goal and the report. It is
its own feature set rather than `node` properties because `node` is in every image, including
those that run no application, where five properties never set would cost 116 B of the 1 KB
fget budget. It is opt-in, like `thrdnet`: a core that runs applications names it, and enables it
on every node. Its strings are the data model's `TEXT` type, a CBOR text string kept as a
NUL-terminated buffer, so `set` persists in NV with no length beside it.

| Property | Access | Meaning |
|---|---|---|
| `cur` | RO | the running bundle, `<app>@<version>`, or empty; a bundle on trial shows once it passes |
| `set` | RW_NV | the bundle the gateway wants, `<app>@<version>`; `-<app>@<version>`: enrolled for that bundle by multicast, nothing installed; empty: no goal, the running one stays |
| `sta` | RO | `app_state_t`: idle, downloading, verifying, installing, trial, active, failed, crashed, stopped, staged, hold (the safe hold runs in the application's place; `err` says why: the application is lost, or `CRASH_LOOP`) |
| `err` | RO | `app_err_t`, why installing `set` failed, or why the application was lost |
| `hash` | RO | the first 16 hex digits of the running bundle's SHA-256, so the gateway can see drift |
| `pct` | RO | percent of the bundle held: the download of `set`, or the multicast image an enrollment is receiving; 100 once staged |
| `faultCnt` | RO | processor faults on this node, each recorded and reset from at once (`TheoryOfOps.md` 5.8) |
| `fault` | RO | the last processor fault: its kind, the fault status bits, the task and the PC; empty for none |
| `crashCnt` | RO | application failures on this node (`NV_KEY_APP_CRASHES`): `main.py` raised, returned or hung, or the GC heap stayed low, each restarted by the supervisor; the gateway raises an `app_failure` alarm when it rises (`TheoryOfOps.md` 5.8) |
| `exc` | RO | the last application failure: the innermost frame's `file:line`, then the exception, `hung`, `main.py returned` or `heap low: ...`; empty for none |
| `dev` | RO | `/apps/dev` is present: hand-placed files are found before the bundle's, or run as the application when none is installed |
| `wrongNet` | RO | the application's `app.json` names its `networks`, and this node's mesh is not among them; it runs anyway |
| `pack` | RO | the pack of the application started, from its bundle (`/apps/dev`'s `app.json` for a development application): the namespace the gateway reads its set keys in (`TheoryOfOps.md` 5.3); empty for none |
| `holdTry` | RO | in a crash loop, the runs the safe hold has given the application, one an hour; 0 when there is no loop (`AppPartitions.md` 10.8) |
| `fsFmt` | RO | times the file system was formatted on this node (`NV_KEY_FS_FORMATS`): one that did not mount, a core update that took its room, `fs format`; making a blank one is not counted |

`bundle_mgr.c` drives `set` once a second while no install runs: a goal that is not `cur` is
fetched as in §4.3 (as a delta, then in transit, §4.7, then signed and whole),
after any firmware goal (§1), then checked (the bundle must be the app and version the goal
names) and installed. A failure is latched against the goal:

- One a download again may cure (no answer, a stall, a busy slot) is tried three times, 5 s
  apart, then reported failed and tried again after five minutes. One the gateway does not have
  is reported at once, and tried again after the same five minutes.
- One that is the bundle's own (not a bundle, a bad hash, another API or `.mpy` version, a
  signature a secure build refuses, an unpack that failed, a trial that crashed, ended or never
  called `ready()`) is recorded in NV (`NV_KEY_APP_FAILED`) and **not tried again until `set`
  changes**: installing it again would fail again, after every reboot. The gateway retries by
  writing `set` empty and then the goal.
- Before the VM restarts to install a goal, the record is written as `TRIAL_RESET`, and removed
  when the trial passes: a reset during the install or the trial is a failure the next boot
  knows, not an install begun again forever. The record counts the installs a reset cut short.
  A reset is no fault of the bundle's, so when no application runs in its place (none was
  installed, or there was no rollback copy to return to, as in the re-install after a core
  update), the goal is installed again after five minutes, three installs in all; otherwise the
  node would run nothing until someone wrote `set` again. With an application running, the goal
  stays failed as above.

`sta` is then `failed` with `err`, and the previous application runs, if there is one. Between installs `sta`
follows the VM: `active`, `crashed`, `stopped`, or `idle` with nothing to run. `app install` at
the console installs outside the goal and never latches; a goal it leaves unmet is installed
again.

### 4.5 Faults and core updates

The node can lose the application it had without an install, and says so: `sta` then follows the
VM as ever (`idle`, with nothing to run), `err` says why, and the goal in `set`, held in NV,
brings the application back by itself.

- *A format* (`err` `fs_formatted`, `fsFmt` counts it). `_boot.py` formats the file system when
  it does not mount, when a core update took its room (`TheoryOfOps.md` 6.1), and after
  `fs format`, the core command that asks for a clean file system and restarts the VM at once: the
  remote recovery, over the mesh's `cmd`, for one that mounts but is wrong, and the factory's
  clean slate. A blank file system (its two superblock blocks erased) is made without counting. A
  format remakes the file system: the application's files and `/data/<app>/` go, but its image
  stays in the slot; a code-only application runs again from it, and `app.set` brings back the
  rest.
- *Damage that still mounts* (`err` `damaged`). LittleFS checks its metadata, not what files
  hold. The installer records each file's CRC-32 in `bundle.json`, and every VM start checks
  them (milliseconds for a 6 KB bundle, `binascii.crc32` in 1 KB reads): a file that is missing
  or fails, or a `bundle.json` that does not read or carries no `crc`, means the image is not
  run. The rollback copy comes back in its place when it passes its own check; otherwise no
  bundle is installed. The safe hold's `hold.json` is held to the same rule.
- *A core download that takes the application's pages* (`err` `slot_taken`, §5). `set` is fetched
  again once the core is installed.
- *A core update* keeps the bundle: a core image is installed into the core region, so the
  application and `/data` survive and the node comes back running them, unless the update took
  the file system's room. Every VM start checks `bundle.json`'s `api` and `mpy` against the
  running core as the install does (`err` `incompatible`): a core that raises
  `nodescale.API_VERSION` still runs older bundles, but a MicroPython upgrade that changes the
  `.mpy` version strands every bytecode bundle (source bundles are immune), so such a release is a
  pair, the core and then the bundle rebuilt for it (`TheoryOfOps.md` 11). An incompatible bundle
  that is also the goal is latched failed at once, with no download that would fail the same
  check. The application is not on trial after a core update, so a bad application never rolls
  back a good core.

`err` keeps the loss until a bundle runs again or an install begins (whose own states replace
it); the log line and `app` (`lost: ...`) name it too. What a format or damage cannot bring back
is `/data/<app>/`: configuration the gateway gave the node should come back with a push (not
built, §4.1), small values the node learns belong in NV (`TheoryOfOps.md` 6.4), and bulky
learned data is best effort.

### 4.6 By multicast

`set = "-<app>@<version>"` enrolls the node, as a negative `fwMainSet` does for an image:
`bundle_mgr.c` hands the receiver the CRC-32 of `<app>@<version>` (`mfota_rx_set_app_tag`), which
takes a target-3 campaign carrying that tag, or a target-5 one carrying it in transit (§4.7),
and stages the bundle in the slot (the campaign sends the `.sfpk` when the gateway signed one,
§4.2, as a fetch takes it); nothing is
installed and nothing is latched. The wire format and the receiver's side are
[`MulticastUpdate.md`](MulticastUpdate.md). While enrolled, `sta` is `downloading`
(with `pct`) while the image assembles, `staged` once the slot holds that bundle, `failed` while
its last image failed (`slot` or `bad_bundle`; the next pass begins it again), and otherwise the
running application's. The staged record survives a reboot as an image's does. Applying is the
ordinary goal: `set = "<app>@<version>"` finds the bundle staged and goes straight to the check
and the trial, with no download.

### 4.7 In transit

A bundle crosses the mesh compressed: `<app>-<version>.fpz`, its *transit file*, which the node
expands into the bundle in the slot. Everything after the slot (the CRC, the header check, the
SHA-256, the install, the trial and the rollback) sees the bundle itself, and the SHA-256 is the
bundle's, never the transit file's. A bundle of Python bytecode typically crosses at about half
its size. A gateway that signs bundles (§4.2) compresses the signed form, so the bundle expanded
is the `.sfpk`, signature and all, and the node checks it exactly as a `.sfpk` fetched whole.

The format is `firmware/core/ota/bundle.h`, "A bundle in transit": a 20-byte header (`FPZ1`, the
method, 1 for LZMA, its properties byte, the dictionary's size, and the bundle's size and CRC-32)
and a raw LZMA stream. The gateway writes it
(`gateway/gateway-server/src/core/firmware/rules/bundle_transit.py`) beside each `.fpk` in its
TFTP root, at startup and after each upload, from the form it serves: the `.sfpk` beside the
`.fpk` when it signed the bundle, else the `.fpk`. It writes again one that no longer expands to
that form (a bundle uploaded again, or signed since), writes none while the `.sfpk` beside a
`.fpk` is another upload's signed form, and removes it with its `.fpk`. It writes none when it
would save less than a tenth. The dictionary is the bundle's size, from 4 KB to 64 KB, and the
literal and position bits are 0, so the decoder's tables are about 6 KB.

The node:

1. Fetches `<app>-<version>.fpz` once the gateway has no delta for it, as target 5 (`FW_IMAGE_APP_Z`). The slot places it at
   the top of the pages below the application's area, so the bundle can expand from the slot's
   start beneath it. One that does not fit beside the rollback copy takes the copy's pages, as
   the bundle sent whole would (never during a trial). Its first block names the bundle's size:
   a bundle with no room beneath it, or a header this core does not expand, is refused there,
   before the rest crosses the mesh, and the goal fetches the `.sfpk`, then the `.fpk` (a secure
   build, never the `.fpk`).
2. Checks it on AppMain: the CRC of what arrived, then expands it in 512 B steps of output
   (`firmware/node/bundle_z.c`, over the LZMA SDK's decoder `LzmaDec.c`, which the port
   supplies), in the check's 20 ms slices; a step whose writes reach a page not yet erased
   starts a slice. It then reads the bundle back for its CRC-32 against the header's. The
   decoder's tables and dictionary come from the C heap, never MicroPython's, and are freed
   when it ends.
3. Stages the bundle: the staged record names target 3, the bundle's CRC and size, and keeps the
   transit file's CRC so a campaign that sent it knows the node already holds it. A record with
   no transit file keeps the 16 bytes older cores write and read, so an older core installed
   from this one still reads it.

A goal whose `.fpz` the gateway does not have, or whose `.fpz` did not stage (a corrupt stream,
a CRC that is not the header's, no heap for the dictionary), is fetched as the `.sfpk` at once, in
the same attempt, and as the `.fpk` when the gateway has no `.sfpk` (a secure build ends the
attempt there instead), each from then on until the goal changes. On a secure build, a fallback
reached only because each form before it was missing ends with that attempt (§4.2). A `.sfpk`
the gateway has that does not stage ends the attempt: the bundle unsigned would not serve either.
A transfer that failed is tried again in the form it asked for. Over USB (§7) a bundle goes whole.

A bundle expanded or patched that stages but then fails its check (§4.3: a header this core
cannot read, another application or version, its SHA-256, or its signature on a secure build) is
fetched as the `.sfpk` at once, in the same attempt: the gateway made that transit file or delta
from a form this node does not install, such as the `.fpk` before it signed bundles. This only
moves forward: a `.sfpk` that fails its own check ends the attempt, with its error, and the
bundle is never then fetched unsigned. So is a bundle a goal finds already staged and that fails
its check: one a campaign sent, or one rebuilt whose check a reset cut short. One that fails
before the node has heard a gateway (the first moments after a boot) ends the attempt as a
transfer that failed, never latched, and is fetched once a gateway is heard. A secure node
holding no site key refuses every form, so its `NO_SITE_KEY` ends the attempt at once, gateway
or none, latched until a key is stored.

Nothing in a transit file or a delta is trusted. The node expands and patches it before any
signature check, within the bounds of its header (a dictionary of 4 KB to 64 KB, the bundle's
size, the base's length), into the slot and nowhere else, and installs only what then passes the
check every bundle passes. `firmware/docs/Security.md` says what this adds to a secure build.

**As a delta.** A node running a bundle fetches the next one first as
`<app>-<version>.<hash>.fpd`, where `<hash>` is `app.hash` (the start of the hash the bundle
carries, signed or not): the new bundle as a patch from the one it runs. The application's image already holds that bundle's code, so the patch carries only what
changed: for an application's point releases, typically a few percent of the bundle, against
about half for the `.fpz`. The format is `bundle.h`, "A bundle as a delta": a
transit file of method 2, whose header adds the base (the first 8 bytes of its bundle's hash
and its length) and whose LZMA stream expands to a sequential patch, records of bytes added to
the base's, bytes as they are, and a move of the base offset. The gateway writes it
(`gateway/gateway-server/src/core/firmware/rules/bundle_delta.py`, bsdiff's matching) when it
sets the goal, from its copy of the node's bundle, and only when it is under half the `.fpz`.
It keeps a copy of every bundle its library has held, each form (as uploaded and signed), by the
hash it carries, in its TFTP root's `bases/`, so a version deleted from the library is still a
base for the nodes that run it; deleting a bundle deletes its deltas. A delta rebuilds the form
the gateway serves: the `.sfpk` when it signed the bundle.

The base is what the image holds of the bundle: the image's files in the image's order (each
directory's entries by name), their bytes concatenated, without `bundle.json`, which the
installer writes. Neither the safe hold nor the data files are in it (they are in LittleFS, which
the core does not read); a delta carries them.

The node places and checks the `.fpd` as a `.fpz`, as target 5, and patches in the same 512 B
steps: `bundle_z.c` walks the image's ROMFS records for the base's pieces, read in place, and
rebuilds the bundle from the slot's start, its CRC-32 checked against the header's and then its
SHA-256 as for any bundle. A delta whose header names a base other than the bundle `app.hash`
reports, or any delta while a bundle is on trial, when `app.hash` still names the one before it
(both refused before the expansion erases a page), whose base is not the image (another bundle
runs, none does, or its length is not the header's), or whose bundle's CRC-32 fails, does not stage, and the goal
fetches the `.fpz` at once, in the same attempt, then the `.sfpk` and the `.fpk` as above. One the gateway does
not have (no copy of that base, or not worth sending) costs one request. The base's table (512 B)
comes from the C heap beside the decoder's, while the patch runs. The patcher and the walk add
about 1.4 KB to the core.
A delta fetched, patched, installed and run on a node is a board test, as a bundle in transit is.

A multicast campaign sends the `.fpz` as target 5, with the bundle's tag, only when every node it
enrolls runs a core that expands it (core 1.7 on) and the `.fpz` was made from the form it would
otherwise send (the `.sfpk` when the gateway signed the bundle); one older core in the campaign
means the whole campaign sends the `.sfpk` or the `.fpk` as target 3, since an older core drops a target it does not know
without a word. A node is sized for the `.fpz` at its first block and for the bundle it expands
to only once the header arrives: one whose pages below the application's area hold the bundle
but not the bundle and the `.fpz` together refuses the campaign's first block on every pass,
where by unicast it would fetch the `.sfpk` or the `.fpk`.

**On a board.** The expansion's 20 ms slices, and a bundle in transit fetched,
expanded, installed and run on a node, are board tests.

---

## 5. The slot between them

The slot stages one download at a time, a core image, a coprocessor image or a bundle, written
from its start up, and `firmware/node/fw_slot.c` owns it. At its top lies the application's area:
the installed application's image and its rollback copy (§4.1, `app_area.h`). `slot_plan.h` is
the rule for who may write which pages:

- **A download that fits below the area** runs beside the application.
- **One that needs the rollback copy's pages** drops the copy at its start.
- **Only a core image may take the application's pages.** It is written up to two pages before
  them; then the application is given up (`app.err` `slot_taken`, §4.5), the VM restarts without
  it, and only then are those pages written. Any other download that needs them is refused. On the
  reference node a release core image is 65 pages and a debug one 69: a release core fits beside an
  application image of up to 15 pages, and a debug core beside one of up to 11, or takes its
  place. A coprocessor image (about 21 pages on the reference node) always fits.
- **While an install or a rollback writes the area**, a download that needs its pages is refused.
- **A data file** (§9, a board's image an application sends on) goes only below the area as it
  is, never over a staged or armed image, and is never staged itself: it gives way to every other
  writer.
- **An armed or committing core image holds the slot** (§2.1). Every writer is refused
  (`SLOT_BUSY`), the next core image included, until a changed goal disarms it or the commit's
  reboot installs it. The previous core a revert holds armed is not disarmed by any goal (§2.3).
- **Otherwise the newest write wins.** The first write of anything (`fw_slot_begin()`) forgets
  what the slot staged, so a staged coprocessor image or bundle is displaced by the next image or
  bundle to arrive. The goal that wanted the displaced one downloads it again when its turn comes.
- **Firmware goals go first** (§1, `ota_mgr_busy()`), so in a combined release the coprocessor
  image, then the core, then the bundle take the slot in turn.
- **Nothing writes while the slot is read**: during a check, or while it is leased to the
  coprocessor DFU or to the installer unpacking a bundle.
- **The USB update session holds the slot** (§7) from its start to its end: no other writer
  begins meanwhile.
- **A bundle in transit** (§4.7) is written at the top of the room below the area, taking the
  rollback copy's pages only when it does not fit beside them, and expanded from the slot's
  start; the bundle it expands to must fit beneath it, which its first block shows.
- **The staged record** (`NV_KEY_FW_STAGED_IMAGE`: target, version, `image_id`, size, and the
  transit file's CRC for a bundle that arrived in transit) survives a
  reboot, and the slot is checked against it again 5 s after boot. It is cleared once the image it
  names runs (`fw_slot_retire_coproc_if_running()` for the coprocessor), or at the boot of a core
  that takes its trial back from a commit cut short (§2.3).

The slot sits between LittleFS and NV (`TheoryOfOps.md` 6.1). Only a bootloader update moves
it, and an image built for another layout is refused by its product ID.

---

## 6. Multicast

Multicast is the gateway's second transport for all three: it fragments an image or a bundle and
broadcasts it, and every node enrolled by a negative goal (`fw*set = -v`, `app.set =
"-<app>@<version>"`) assembles it in the slot at once. A core image then arms through the same
check and commits through the same `fwMainCmt` as §2; a coprocessor image stays staged until the
positive `fwCoprocSet` starts the DFU of §3; a bundle stays staged until the positive `app.set`
installs it (§4.6). The unicast download is always the fallback. The receiver
(`core/ota/mfota_rx.c`, `mfota_asm.c`), the wire format and the slot rules are
[`MulticastUpdate.md`](MulticastUpdate.md).

---

## 7. Over USB

`dfu` at the USB console hands the port to a binary session (`wp2_fg25_app/usb_dfu.c`) that fills
the slot with any of four targets, then hands it to the same check, commit, DFU or install
as a mesh download would. Any host program that speaks the session below can drive it; the
images it sends are byte-identical to the ones the gateway serves (`main-v<M>_<m>.gbl`,
`coproc-v<M>_<m>.gbl`, `<app>-<version>.fpk`).

Nothing is installed before `fg_commit`. The image goes into the slot, apart from everything that
runs, and is checked there; a session cut short at any point before the commit leaves the node
running what it ran, and the next session writes the slot again from the start. After the commit
the node finishes on its own, so losing the host then changes nothing. A host drives a session in
order: `fg_get` (what runs and whether the slot is free), `fg_init`, `fg_chunk` from offset 0 to
the end, `fg_verify`, then `fg_commit`, or four empty frames to leave without installing. A
session left after `fg_verify` leaves a core image armed (the gateway's `fwMainCmt` for that version
would still commit it) and a coprocessor image or a bundle staged.

**The wire.** `COBS(CBOR(["cmd", [slot, args...]]) + CRC16-CCITT) + 0x00`, answered by `["ret",
[slot, status, ...]]` with status 0 for success. The five ops are `fg_get`, `fg_init(size,
version, target)`, `fg_chunk(offset, bytes)`, `fg_verify` and `fg_commit(version)`. `fg_init`'s
target is `fw_image_target_t` (1 the core image, 2 the coprocessor image, 3 a bundle, 4 a data
file); absent, it is a core image, so a host that sends no target is still understood; a bundle's
version is 0. A data file (§9, such as another board's image an application sends on) carries
its name as a fifth argument, `fg_init(size, 0, 4, name)`. It is written under a fetch's rules:
refused while a firmware or bundle goal is under way or waiting, while a data fetch is asked for or
running, or while anything is staged or armed, but never by the session's own hold on the slot.
Its check is the CRC-32 alone; once checked it is READY under that name, so the application reads
it with `nodescale._fetch` as it reads a fetched file, and `fg_commit` only ends the session. A
fetch asked for while a session holds the slot fails at once.
The node does not read `fg_init`'s version from the image: a host takes it from the image's file
name, as the gateway does, so a host must not rename an image.
`fg_get` answers the slot, the status, `fwMainCur`, `fwMainSta`, `fwMainArm`, the slot's size and the
protocol version, then the coprocessor's version, state and error, the staged image, `app.cur`,
`app.sta`, `app.err`, the last install's outcome and why the slot is busy, so a host follows a
coprocessor update or a trial through short sessions after the one that started it. The banner
(`DFUFG READY 2 wp2 chunk=240 idle=30 cap=600 targets=fg25,mg24,app,data`) is the last text before the
port goes binary, and a frame delimiter follows it, so what of the banner a host has not yet read
cannot corrupt the first reply.

**The session.** The console's input ring (`console.c`) passes to the session as it passes to the
VM; the log, and Python's output, are dropped while it holds the port. It refuses to start from
the gateway's `cmd` (`cli_capturing()`: nobody would be present to drive or end it) or with no
terminal holding DTR. It ends on one of five exits: DTR dropped, 30 s with no byte either
way (not counted while the check runs), the 10-minute cap, four empty frames (`00 00 00 00`), or
done, after a commit. `dfu status` shows the last session: its exit, target, bytes and frames.

**The slot is held** (`fw_slot_hold()`) from the session's start to its end: `fw_slot_begin()`
refuses every other writer meanwhile, so no download or campaign takes the slot mid-transfer, and
the firmware goals wait (`ota_mgr_busy()`). `fg_init` is refused while anything else uses the
slot: a download, a multicast image being received, a coprocessor DFU, a check, a bundle install,
a core image armed (`a core image is armed: commit it, or change the goal`) or committing. The
image is then written as a download is: in order, each chunk from an event of its own since the
first write into a page erases it, the last chunk of a bundle padded to whole words, the CRC-32
kept as it goes. A chunk whose answer the host lost is acknowledged without writing it again.
`fg_verify` runs the slot's check (§2.1), product ID included, and on success stages the image
with its record as a download does. A check that cannot go on (its next slice could not be
scheduled) is answered as refused, with the image still written, and the host may send
`fg_verify` again.

**The commit** follows the target:

| Target | `fg_commit` |
|---|---|
| Core image | `fw_slot_commit_if_armed()`, answered once the commit has run from AppMain's queue: success when its reboot is set, 0.2 s or more ahead, after which the node reboots and installs (§2.2); `FLASH` (5) when it failed, and no reboot follows. The queue full: `REFUSED`, with the image still armed and the session open for another `fg_commit` |
| Coprocessor image | `ota_mgr_apply_coproc()`: the DFU of §3 from the staged image, with no goal, three attempts five seconds apart, then answered |
| Bundle | `bundle_mgr_install_staged()`: the check, install and trial of §4.3, then answered |

`REFUSED` (1) from a core's `fg_commit` means that the node could not start the commit now: a host
sends it again, a few times at most. (A coprocessor image's or a bundle's says so too, and also when
nothing matching is staged.) Any other status is final for the session: `ARGS` (3) for a version other
than `fg_init`'s, `STATE` (2) when nothing is armed for it any more.

**A local update retires the goal it differs from.** For firmware, `drop_stale_goal()` (§1) does
it once the new version runs; for a bundle, `bundle_mgr.c` drops an `app.set` naming another
bundle when one installed outside the goal (over USB, or by `app install`) passes its trial. An
enrollment stands.

Other paths are for development:

| Path | What it does |
|---|---|
| A debug probe (`build.sh <image> --flash`) | writes any image, bootloaders included, through the board's debug connector; keeps LittleFS and NV unless the chip is mass-erased |
| `mpremote` over the console's raw REPL | copies files to and from LittleFS (`fs cp`), runs a script (`TheoryOfOps.md` 5.7) |
| `firmware/python/bench/install_app.py <app> --port PORT` | copies an application's source, its libraries and its `nodescale_features` modules to `/apps/dev`, which runs ahead of any installed bundle (`TheoryOfOps.md` 5.8) |
| `app install <app> <version>` at the console | installs a bundle outside the goal; the bundle still comes from the gateway over the mesh. `app install` with no arguments installs the bundle staged in the slot |
| `dm app set <app>@<version>` at the console | writes the goal as a gateway poll would, so the node installs it as from a rollout |

A node left with `/apps/dev` in place runs it instead of its bundle; `app` says so.

---

## 9. A board on the header

A board under the node with its own microcontroller has its own firmware, and the node can update
it over the header port that already carries the board's link (`TheoryOfOps.md` 7.4). The core
and the coprocessor take no part beyond relaying frames: the board keeps a serial bootloader that
speaks the link's own frames, and the product's application drives it with `nodescale.port`,
sending an image the core fetches for it (below). What makes an image valid, how the bootloader
decides to stay and which requests it answers are the board's own, documented with its firmware.

What a bootloader on such a board needs, so an update the node sends can always be retried:

| | |
|---|---|
| Staged in | usually nowhere: a small microcontroller has no second slot, so the image is written in place |
| What the node loses | the board, for the update |
| If it is cut short | the bootloader finds the image invalid, stays and waits for the next update |
| If the new one is bad | it is on trial until its link serves a request: the bootloader starts it under the watchdog, stays after a watchdog or lockup reset, and listens 30 s after a power-up, so one that hangs or never answers can still be replaced. A confirmed image that later keeps crashing: after three watchdog or lockup resets in a row the bootloader waits a minute for an update before each try |

**Delivery.** The image does not ride in the application's bundle: there LittleFS would keep it
twice (the running bundle's files and the rollback copy's). The gateway serves it on its own, in
the same TFTP root as the firmware images and bundles, as a firmware-library kind a pack
registers (for example another chip's image), which the library stores and serves by name, checks
on upload by the pack's own rule, and never rolls out. The application asks for it by its file
name:

1. The core fetches the file into the image slot (`firmware/node/data_fetch.c`, `nodescale._fetch`),
   by the same TFTP download as every image, and checks the slot reads back as what arrived. The
   file is the slot's lowest writer (`FW_IMAGE_DATA`, §5): it is refused while a firmware or
   bundle goal is under way or waiting, or anything is staged or armed in the slot, and when it
   would need the rollback copy's pages. It is never staged, so any other download displaces it.
2. The application checks it whole in the slot (what makes the image valid is the board's
   own), before the board is touched, then sends it to the bootloader from the slot and lets the
   slot go. A read that finds the slot taken stops the update; the board waits in its
   bootloader, and the application fetches the file again.
3. A host may write the file into the slot over USB instead (§7, the data target), under the
   same rules; it is then READY under its name exactly as a fetched file is, and `state()`'s sixth
   field names it, so an application can take the file the slot already holds without a fetch.
4. An application may still send a file on the node (in `/apps/dev`, say), checked the same way.

`tools/bundle.py` refuses a `.bin` over 8 KB in an application directory, so a board's image does
not creep back into a bundle. When the update runs is the application's: a console command, a
gateway `cmd`, or a pack property the application compares with what the board reports.
