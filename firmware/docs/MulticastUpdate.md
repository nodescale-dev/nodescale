<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Multicast firmware update

The receiver is core code (`firmware/core/ota/`) and runs on either mesh, Thread or Wi-SUN. It
stages a **core image** (the main SoC's), a **coprocessor image** (see
[The coprocessor image](#the-coprocessor-image)) or an **application bundle** (see
[Application bundles](#application-bundles-target-3)). What the port supplies is in
[The parts](#the-parts). The gateway side is `src/core/mfota/` and the web's
**Firmware → Multicast** tab. The rest of a node's update, TFTP among it, is
[`FirmwareUpdate.md`](FirmwareUpdate.md).

## What it is

TFTP updates one node at a time and every copy crosses the hops near the border router. Multicast
update is the additive push path beside it: the gateway fragments an image, broadcasts the
fragments to `[ff03::1]:2114`, and every enrolled node assembles the image in its storage slot at
the same time. Airtime is the same for one node or two hundred.

**TFTP stays exactly as it is and is always the fallback.** A node the campaign does not complete
is updated over TFTP by the same Rollout that applies the staged ones. Nothing here touches the
commit, reboot or rejoin logic.

## The node contract

It adds no properties. `fwMainSet`'s sign selects the transport, and the update manager
(`firmware/node/ota_mgr.c`) downloads only for a positive goal, so the two transports cannot
contend for the slot.

| property | TFTP | multicast |
|---|---|---|
| `fwMainSet` | `> 0`: download that version over TFTP | **`< 0`: enrolled for the multicast image `\|v\|`** |
| `fwMainSta` | IDLE / DOWNLOADING / ARMED / COMMITTING / ERROR | IDLE: enrolled, nothing begun · DOWNLOADING: assembling · ARMED: complete, verified, staged · ERROR: see `fwMainErr` |
| `fwMainPct` | bytes / 500000 | `floor(100 × held / K)`, 99 until verified, 100 with ARMED |
| `fwMainArm` | armed version, RAM only | staged version, **survives a reboot** (the staged record) |
| `fwMainErr` | NONE … COPROC_RPC | the same, plus **`SLOT_BUSY` (7)**: the slot was refused (a USB session, a coprocessor DFU or bundle install, an armed core image, or an image that does not fit) |
| `fwMainCmt` | commit | **unchanged: this is how a staged image is applied** |

**Applying** is `fwMainCmt = v` on a node that reports the image armed. The node commits it while
`fwMainSet` is 0, `v` or `-v` (a goal naming another version disarms it first), and on the new image `drop_stale_goal` finds the enrollment met (`|set| == cur`)
and clears it. That is how the gateway's multicast update applies: the commit alone, to the nodes that staged, so nothing can start a download.
A Rollout to `+v` applies too (the firmware's download gate is `set != cur && arm != set`; with
`arm == set` it does not download, the arm barrier passes, and the throttled `fwMainCmt` wave
commits), but a node in it that did not complete TFTPs within the same Rollout.

**Un-enrolling** is `fwMainSet = 0`. The receiver closes its socket and forgets the image in progress;
the update manager reconciles a DOWNLOADING or ERROR state back to IDLE as it does for any cleared goal. A
staged image stays armed; a later goal (positive or negative) for another version disarms it and
deletes the staged record on the next tick, before any download begins, unless it is the previous
core a revert holds for its install (FirmwareUpdate.md §2.3).

**A node without the receiver** treats a negative goal as none. `drop_stale_goal` still retires a
negative goal when the running version changes outside an OTA.

## Wire format v1

One UDP datagram per fragment, 21-byte header, network byte order:

```
'F' | proto:4 kind:4 | target u8 | version f32 | image_id u32 | image_size u32
    | frag_size u16 | index u16 | stride u16
```

- `proto` = 1. `target`: 1 = the core image (`main`), 2 = the coprocessor image (`coproc`), 3 = an
  application bundle. The
  target selects the goal the version must match (`fwMainSet`, `fwCoprocSet`, or `app.set`) and the
  state words the image reports on. For target 3 the four version bytes are not a float: they are
  the CRC-32 of the bundle's `<app>@<version>`, matched against the enrollment's.
- `kind` 0 **data**: fragment `index`; the payload is the fragment, the last one trimmed to the
  image's real length. `stride` = 0.
- `kind` 1 **XOR parity** over the fragments `{i : i mod stride == index}`, the last fragment
  zero-padded; the payload is `frag_size` bytes.
- `image_id` is the CRC-32 of the whole image file (zlib's polynomial; `crc32.c` matches Python's
  `zlib.crc32`). A stopped and restarted campaign resumes where each node left off. **It does not
  tell images apart:** an image file (`.gbl`, the reference port's Gecko Bootloader format) ends
  with a tag holding the CRC-32 of everything
  before it, so the CRC of the whole file is the CRC residue, set only by the 0 to 3 bytes of padding
  after that tag. Every such file's `image_id` is one of `0x2144DF1C`, `0xEB201890`, `0x0FE4B35C` and
  `0x9DD2F96C`. The check at completion still
  proves the image is the file it claims to be, end to end. What is lost is identity: a rebuild of a
  staged version with the same padding reads as already staged (rule 2), and is told apart from
  the image in progress only by its size. Fixing that changes the format.
- `frag_size` is the sender's per-campaign choice: a multiple of 4 (the bootloader's write
  granularity), at most **1208**, and large enough that the image is at most `MFOTA_MAX_FRAGS`
  (1024) fragments, or it never completes (the gateway refuses it). The gateway sends the size its
  firmware settings give the mesh (`multicast_pacing.py` holds the defaults), raised to that floor
  when an image needs it. Both meshes default to **640**, for reliability over speed. On Thread an
  MPL copy arrives only if all its 802.15.4 frames do, so a shorter fragment survives collisions
  better. On Wi-SUN the largest that fits is **1144**: wsbrd tunnels a realm-local multicast inside
  an outer IPv6 header plus an MPL hop-by-hop header (48 to 64 bytes), and 1144 keeps that outer
  packet within 1280 bytes. A large packet is likelier to be lost at each hop past the first, so
  the default is Thread's. The rate counts fragments, so a Wi-SUN pass at 640 takes about 1.8
  times as long as at 1144. 640 also holds a full image slot within the 1024 fragments, so no
  image needs larger.

The reference encoder is `gateway/gateway-server/src/core/mfota/rules/fragments.py`.

## Receive rules (`core/ota/mfota_asm.c`)

In order, for every datagram on port 2114:

1. **Drop** unless the header is well formed, `target` is the core, the coprocessor or a bundle,
   `version` equals
   that target's enrolled version (`|fwMainSet|` or `|fwCoprocSet|` of a negative goal, `fw_version_eq`;
   for a bundle, the CRC-32 of `app.set` less its `-`), the
   kind is known, `frag_size` is a word multiple within the ceiling, the
   index is in range and the payload length is exactly what the header implies. Counted as
   `rejected`. Unknown kinds (a stronger code's parity) are dropped, which makes the format
   forward-compatible.
2. **Drop** if that `(target, image_id, version)` is already staged (`staged_dup`).
3. A **data** fragment of the image in progress: write it at `index × frag_size` if its bit is
   clear, set the bit, update `fwMainPct`.
4. A data fragment of **another** image, or the first after a failure or a slot change: **begin**
   that image through the slot owner. While a check runs, the fragment is dropped silently
   (`slot_busy`); the check's outcome is the report. Any other refusal, a USB session holding the
   slot included, reports `ERROR` / `SLOT_BUSY`. Parity never begins an image.
5. **XOR parity** `(stride, offset)` for the image in progress: if exactly one fragment of the
   group is missing, read the others back from the slot, XOR them with the payload, write the
   result trimmed to the missing fragment's real length, set its bit (`parity_repaired`).
   Otherwise drop it (`parity_dropped`).

**Complete** (every bit set): the CRC-32 over `slot[0, image_size)` must equal `image_id`
(`crc_fail` otherwise → `ERROR`/`VERIFY`); then the slot owner's verify-and-arm, the same call a
finished TFTP download makes; then the staged record. On any failure the bitmap is cleared and the
next data fragment begins the image again.

**The image in progress is one image.** A different `image_id`, `image_size` or `frag_size`, or a
change in the slot generation (a USB session began underneath), restarts it. The bitmap is RAM
only (`MFOTA_MAX_FRAGS` = 1024 bits); a reboot mid-assembly restarts that node's image on the
next pass.

## The slot owner (`core/ota/fw_slot.h`)

All bootloader knowledge stays behind it (the port implements it); `mfota_asm.c` never includes a
bootloader header.

- `fw_slot_begin(target, size)`: shared with the download and USB paths. Invalidates the armed image and the
  staged record, resets the erased-page bitmap, bumps the generation, reports DOWNLOADING on the
  target's state words. Any begin drops a coprocessor staged report. Refused while a check runs,
  while a slot-fed coprocessor DFU or a bundle install leases the slot, while a USB session holds
  it, while a core image is armed or committing (every begin, the core's included), or when the
  image does not fit.
  The receiver drops a refusal during a check silently; any other refusal is `SLOT_BUSY` on the
  target's own words.
- `fw_slot_write_at(offset, buf, len)`: random-order writes. Erases each flash page the first
  time any write touches it, then writes. A
  fragment straddling a boundary erases the second page first; nothing can have been written
  there. The caller's bitmap is the one record of what is written, so no range is written twice
  (flash allows few writes to a word between erases).
- `fw_slot_read_at`: the parity repair.
- `fw_slot_check_start(target, version, size, image_id, done)`: the completion check, shared with
  the download, USB and boot paths: the whole-image CRC-32, then (the core image only) the
  bootloader's verify, in ~20 ms slices
  on AppMain, reporting through `done`. The image stays in progress until then; the fragment
  that completes it starts the check, and datagrams in the gap find every fragment held. A begin
  of another image is dropped silently while any check runs (`slot_busy`), since the check's
  outcome is the report.
- `fw_slot_generation()`: incremented by every begin on every path, the unicast download's
  included.

### The staged record

One NV object (`NV_KEY_FW_STAGED_IMAGE`): `{target, version, image_id, size}`, written only
after the image verifies.

- **At boot** (`fw_slot_restore_staged`): no record →
  nothing. A core record whose version is running → the commit landed, the record is deleted (a
  coprocessor record is retired later, once the node has learned the coprocessor's version).
  Otherwise the slot must still hash to `image_id` and pass the bootloader's verify (the same
  sliced check, in the background), and the image is armed again (`fwMainArm`, `ARMED`, 100 %). A
  slot that does not match was written by
  something that did not know about the record; the record is deleted.
- **Any begin** deletes the record first.
- **The bootload list stays empty until `fwMainCmt`**, so an unplanned reboot boots the old app.

## The coprocessor image

The main SoC is the coprocessor's only network path, and the coprocessor's bootloader writes each
chunk straight to its app flash, so the coprocessor image is staged **in the main SoC's slot** and
the coprocessor's DFU is fed from there. The slot holds one image: a campaign carries one
processor's image. A core begin discards a staged coprocessor image; a coprocessor begin never
erases a core image armed for `fwMainCmt` (the core goal would only download it again, and the two
would trade the slot for as long as both goals stood).

- **Enrolling** is `fwCoprocSet = -v`. The receiver listens while either goal is negative; a
  coprocessor image's progress and failures land on `fwCoprocPct` / `fwCoprocSta` / `fwCoprocErr`.
- **The check** is the CRC-32 (a secure build adds the image's signature, `Security.md` 3). The main
  SoC's bootloader cannot vouch for another chip's image; the coprocessor's bootloader runs its own
  check before it boots the image. A coprocessor image is never
  armed: `fwMainCmt` cannot commit it.
- **Staged** reports `fwCoprocSta = ARMED`, `fwCoprocPct = 100`. There is no `fwCoprocArm`, so ARMED means
  "staged for `|fwCoprocSet|`": it is reported when the enrolled version is the staged one (at staging,
  at the boot restore, and when an enrollment begins or changes, `fw_slot_report_staged`) and drops
  to IDLE when the enrollment moves to another version.
- **Applying** is `fwCoprocSet = +v` on a node that reports it staged: the gateway's multicast update
  writes it to those nodes only, and a Rollout of the `coproc` processor to `+v` does the same for
  every node in it. The update manager sees `v` staged and starts the coprocessor DFU from the
  slot (below): three attempts per goal, the 300 s error holdoff and the 120 s commit grace apply.
  The slot is leased for the attempt: every begin is refused until it ends.
- **Falling back.** A slot that cannot be read, or a check the coprocessor's bootloader fails on a
  slot-fed image, forgets the staged record, so the retry fetches the image over TFTP. A node that
  never staged simply TFTPs, within the same Rollout. The multicast update does not let it: on the
  node's error, or a timeout, it withdraws the goal (`fwCoprocSet = 0`), which ends any download.
- **Retiring.** The record is deleted once `fwCoprocCur` equals its version and the goal is not negative
  (`fw_slot_retire_coproc_if_running`). While still enrolled it is kept, so a node enrolled for the
  version it already runs does not stage the image again on every pass.

**The coprocessor DFU.** On a positive `fwCoprocSet` naming the staged image the main SoC puts the
coprocessor in its bootloader, suspends the link client, feeds it the image in chunks read from
the slot, has the bootloader check it, and reboots it, then gives the link back to the link
client. A chunk is never resent: a lost reply ends the attempt, and the next starts over (three
attempts per goal, then `ERROR`/`COPROC_RPC` and the 300 s holdoff). A coprocessor left in its
bootloader has no link session, so the next attempt goes straight to the probe. A bootloader that
fails the check condemns the staged image. Where the coprocessor carries the mesh, the node is off
the network for the attempt.

## The socket (`core/ota/mfota_rx.c`)

- The receiver opens UDP 2114 (2112 is advertisements, 2113 registration) on `net_port` **only
  while a goal is negative** (`fwMainSet`, `fwCoprocSet` or `app.set`). A node nobody enrolls pays one
  sign check a second.
- When the advertisement socket is rebuilt (a rejoin, or the poll-versus-broadcast health check),
  inbound multicast stops reaching the old sockets; the receiver watches the advertisement
  socket's reopen count and reopens its own on the next tick, and reopens it after a rejoin.
- Per fragment on AppMain: a receive, a copy, at most two page erases the first time a fragment
  touches a page, and one write. No new task.

## The unicast download

The unicast download (`core/ota/fw_fetch.c` over `core/ota/tftp_get.c`, a TFTP read on
`net_port`, so on either mesh) is the fallback a rollout relies on for a node that did not stage
the image: a positive goal the slot does not hold. It reads the library's file names
(`main-v0_7.gbl`, `coproc-v0_5.gbl`) from the gateway's tftpd-hpa, asking for 1228-byte blocks (one
per 1280-byte IPv6 packet), `tsize` and a 10 s server retransmit, and writes each block into the
slot as it arrives through the same `fw_slot_begin`/`write_at`/`check_start` as a campaign. The
slot is begun with the file's own size from `tsize`, so `fw*pct` is the true fraction, and
the CRC-32 the check compares is the one computed over the bytes as they arrived, which is also the
staged record's `image_id`. A checked image is then exactly what a campaign leaves: a core image
armed for `fwMainCmt`, a coprocessor image staged for the DFU from the slot, so the coprocessor is
never fed from the mesh. The coprocessor's image is downloaded and applied before the core's,
whose commit reboots the node. A transfer that fails, or a slot that another writer took or that
reads back wrong, is tried three times, then `ERROR`/`TFTP` (or `SLOT_BUSY`) and the 300 s error
holdoff; a file the gateway does not have is `ERROR`/`TFTP` at once. Loss is the server's to
recover (it resends a block after its timeout, and a duplicate ACK would be the Sorcerer's
Apprentice); the client answers a repeated block with its ACK again and resends only an
unanswered request. A goal withdrawn or changed mid-transfer ends it.

**Only this board's images.** Before an image is armed or fed to the coprocessor, the slot owner
requires the product ID this board's images are built with, and for the core image the flash
layout's number, compared with the running image's own (so an image for another layout is refused
too; `TheoryOfOps.md` 6.1). Images for other boards share the library's file names, so this is
what keeps one from being installed. A refused image reports `ERROR`/`VERIFY` and counts as
`other board` in `mfota`.

**The core image's commit** sets the slot to bootload and reboots through the runtime's one reset
path, naming its cause (`OTA: commit`, the processor and the version), 200 ms after the log
line. The staged record is deleted once the new version runs.

## Application bundles (target 3)

The core stages an application bundle (`.fpk`, `FirmwareUpdate.md` §4) by the same
rules, so one campaign updates a fleet's application as it does its core.

Target 5 is the same bundle in transit (`.fpz`, `FirmwareUpdate.md` §4.7), with the same tag
in the version bytes: the receiver assembles it as it does target 3, and the slot owner expands
it into the bundle before it is staged. A core before 1.7 drops target 5, so the gateway sends it
only when every enrolled node's core takes it.

| | an image | a bundle |
|---|---|---|
| Enroll | `fwMainSet` / `fwCoprocSet` = `-v` | `app.set = "-<app>@<version>"` |
| Header version bytes | the float `v` | CRC-32 of `<app>@<version>` (the enrollment's *tag*) |
| Progress | `fw*pct`, `fw*sta`, `fw*err` | `app.pct`, `app.sta` (`DOWNLOADING`, then `STAGED`), `app.err` |
| Staged record | target, `v`, `image_id`, size | target 3, version 0, `image_id`, size |
| Apply | `fwMainCmt = v` (core) or `fwCoprocSet = +v` (coprocessor), to a node that staged it | `app.set = "<app>@<version>"` to a node that staged it: the goal finds the bundle staged and installs it with no download |
| Un-enroll | `fw*set = 0` | `app.set = ""` |

The receiver is application-blind: `bundle_mgr.c` reads `app.set` and hands `mfota_rx` the tag
(`mfota_rx_set_app_tag`), so a build with no `app` set runs the same receiver.
A bundle's state has no `node` words: `mfota_asm` keeps its percent and last error and
`bundle_mgr.c` reports them in the `app` set, `STAGED` once the slot holds a bundle whose header
names the enrolled application and version. The completion check is the CRC-32 alone (a bundle is
not a `.gbl` image file); its SHA-256, header and, on a secure node, signature are checked when it is installed. Unlike a `.gbl` image file, a bundle's
`image_id` does tell two builds apart: it ends in a SHA-256, not a CRC tag.

A bundle is small (6 KB for `envsensor`: 10 fragments at 640 bytes, 20 s of data at 0.5 packets/s),
so a pass can end before a node's enrollment reaches it on a poll. The gateway holds the first
fragment until every online enrolled node has echoed its enrollment, for at most three of its
mesh's measured poll cycles (`src/core/mfota/use_cases/campaign_service.py`).

## Diagnostics

- **`mfota`** (CLI, remote too): enrolled (the main and coproc versions), socket, image in progress (target,
  `image_id`, size, fragment size, held / K, %), staged image and its target, and every assembler counter: datagrams, rejected, staged dup,
  written, dup; parity rx / repaired / dropped; begins, busy, write fail, complete, CRC fail,
  verify fail. **A repaired fragment that later fails the image CRC shows as `crc_fail > 0` with
  `parity_repaired > 0`**: that is the evidence to run the campaign with parity off.
- **`net`** shows the link state and, on Thread, the coprocessor's dropped datagrams and failed
  sends.

## Tests

- **Host:** `firmware/core/tests/test_mfota_asm.c` drives the real `mfota_asm.c` over a RAM slot
  with a signed image: fragments shuffled and duplicated, fragments lost and repaired by parity,
  and a fragment changed in flight failing the CRC. Every staged image must be byte-identical to
  the image sent. The coprocessor DFU's client is `test_coproc_dfu.c`.
- **Encoder:** `tests/unit/core/mfota/test_fragments.py`.

## Design choices

- **Rate.** Multicast shares airtime with unicast: sent faster than the mesh carries, it leaves
  every node unpolled for the whole burst, and the border router drops the unicast silently. The
  default rate leaves the polls their normal latency through a whole pass, and the cap is where
  an operator is plainly oversubscribing on purpose. On Wi-SUN the default is 0.5 pkt/s and the
  cap 4; on Thread the default is 0.9 and the cap 3.6, the same bytes a second at 640-byte
  fragments (`multicast_pacing.py`). The sender holds for ~2 s after each advertisement, because
  the advertisement is each node's comms-loss clock and half of its registration latch.
- **Fragment size.** The sender defaults to 640 on both meshes: shorter copies survive collisions
  better, and large packets fare worse over several hops. The receiver accepts up to 1208, and
  1144 is the largest that fits Wi-SUN's tunnel (Wire format v1).
- **No broadcast-schedule tuning.** wsbrd reads its broadcast interval and dwell once at start and
  has no D-Bus setter, so send rate is the only control.
- **Enrollment is a negative goal**, not a header mask. The gateway decides who participates, and a
  node erases only on the operator's say-so.
- **Apply is the multicast update's own step**, not a Rollout: it writes only to the nodes that
  staged, by a word that fetches nothing, so a node that did not stage is left not updated with the
  reason rather than quietly downloaded to. It shares the firmware settings' `max_concurrent` and
  rejoin timeout. A Rollout to `+v` still applies a staged image, for a campaign run on its own.
- **One slot, one image per campaign.** Both images would fit, but splitting the slot buys nothing.
- **No signature on the wire.** Fragments carry none; a secure build checks an assembled image's
  signature exactly as it checks one fetched by TFTP (`firmware/docs/Security.md` 4). A bundle is
  sent as the signed `.sfpk` the gateway wrote at upload, or in transit as the `.fpz` made from
  it, the forms TFTP serves, so a secure node checks its signature at install the same way; a gateway that holds a site key refuses to send a
  bundle with no signed form, and does not enroll a node whose core is older than the first
  release that reads a signed bundle (1.3). The mesh's own security gates both transports.
- **The idle guard pauses** a campaign after a pass in which no node gained. A campaign run on its
  own stays paused for the operator; in a multicast update it ends the step's sending, and the
  nodes that staged apply.
- **On-arrival XOR parity.** The tail uses prime strides 37, 31, 23, 17, 13, 11, 7, 5, 3, 2, 1 (150
  packets, ~40 % of a pass). Prime strides regroup the holes on each stride, which gives peeling
  without storage; power-of-two strides nest, so each meets the same holes as the last and
  repairs fewer. Repetition within a pass is never better than more passes.
- **Not built:** stronger FEC (stored parity with peeling, then a linear code), adaptive rate,
  delta images, per-node unicast repair (parity and the TFTP fallback cover it), a time-of-day
  window, and a completion-projection model.

## The parts

| Part | Where it lives |
|---|---|
| Receive rules | `core/ota/mfota_asm.c` |
| Socket | `core/ota/mfota_rx.c` on `net_port` |
| Slot owner | `core/ota/fw_slot.h` (`fw_slot_*`), implemented by the port over the bootloader's storage slot (`TheoryOfOps.md` 6.1) |
| Goals | `firmware/node/ota_mgr.c`: stale goals, the commit, the coprocessor apply, the boot re-check |
| Coprocessor DFU | `firmware/node/coproc_dfu.c`: the link client suspended, the coprocessor's bootloader driven over the link |
| Unicast download | `core/ota/fw_fetch.c` over `core/ota/tftp_get.c` |
| CLI | `mfota`: enrollment, endpoint, image in progress, staged, every counter, the last check's slices, the last download and the coprocessor DFU |

### On the reference implementation

The reference node's core (`wp2_fg25_app`) runs the receiver on an EFR32FG25 main SoC with an
EFR32MG24 coprocessor, and takes campaigns on whichever network the node is on: Thread through
the coprocessor, or Wi-SUN on the main SoC. Image files are `.gbl`, the Gecko Bootloader's format.

- **The slot owner** is `firmware/node/fw_slot.c` over the Gecko bootloader's 640 KB storage slot.
  Its pages are 8 KB, and Series 2 flash takes no more than two writes per word between erases. A
  page erase takes about 25 ms and a fragment's write about 5 ms. The staged record is an NVM3
  object.
- **Only this board's images.** The slot owner reads the image file's application tag (it follows the
  header tag, at offset 16) for `SL_APPLICATION_PRODUCT_ID`: `Firia WP2 FG25` and the flash
  layout's number for the main SoC, and `Firia WP2 MG24` for the coprocessor. The FG25 dev kit's
  images carry `Firia DK FG25` and the MG24 kit's `Firia DK MG24`.
- **The coprocessor DFU** (`firmware/node/coproc_dfu.c`). The main SoC sends `bootloader` on the coprocessor link,
  suspends the link client (its hello would keep the bootloader's 5 s idle timeout alive), probes
  with `get` at the link's 921600 until the bootloader answers with its negative version, refuses
  one older than -102, then `dfu_init`, `dfu_chunk`s of 1024 bytes read from the slot,
  `dfu_check` and `reboot`, and gives the UART back to the link client. A failed attempt starts
  again from `dfu_init`. On Thread the coprocessor is the node's radio.
- **The dev kits.** The MG24 dev kit (`dk_mg24_app`) runs the receiver too, as a second Thread
  receiver. Its serial bootloader has no storage slot, so `fw_slot.c` writes a raw region of its
  own flash instead (`FW_SLOT_RAW_BASE`, 512 KB above the application), checks the CRC and a
  WP2's product IDs, stages and reports exactly as a WP2, and applies nothing; it has no `app`
  set. The FG25 dev kit (`dk_fg25_app`) has the WP2's bootloader and slot, so it stages and
  applies its own images.
