<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale application partitions: running an application from flash

An application's bytecode on the node runs in place from flash, not from the VM's 96 KB GC heap.
The installed application is a ROMFS image (MicroPython's read-only, memory-mapped file system)
at the top of the image slot, with the application it replaced kept below it as the rollback
copy; a safe-hold application runs from RAM when the application cannot (§10). Bundles are
installed and updated over the air apart from the core: the bundle format, the gateway and
`app.set` know nothing of images, and the node turns a bundle into an image as it installs it.

This page is how the application's area works: where the image lives in the slot (§10), how it
shares the slot with downloads (10.1 to 10.3), the safe hold (10.4, 10.8), the application
directory and its limits (10.5, 10.6), and the code that keeps the area (10.7). The flash map is
`TheoryOfOps.md` 6.1; install, trial and rollback are `FirmwareUpdate.md` §4; what an application
sees is `AppGuide.md`.

### On the reference implementation

The figures and addresses here are the reference node's: its main SoC is a Silicon Labs EFR32
FG25, with 512 KB of RAM and flash in 8 KB pages from `0x08000000`, and its bootloader the Gecko
application bootloader, whose one storage slot is the image slot (`btl_storage_slot_cfg.h`). The
port's build compresses core images with LZMA (`commander gbl create --compress lzma`), which the
bootloader decompresses (`bootloader_compression_lzma`); firmware image files are in the
bootloader's format (`.gbl`). `dk_fg25_app` is the FG25 dev kit's image, built from the same sources. Another port's
numbers differ; the layouts and the rules do not.

## Running bytecode from flash

Imported from LittleFS, MicroPython copies everything in an `.mpy` into the heap: every
function's bytecode, every new qstr's text, every string and bytes constant, and the structures
that point at them. A large application's code alone would take more than the application's share
of the heap before it made one object of its own. Imported from a memory-mapped ROMFS file,
MicroPython points at the file instead: bytecode, qstr text and str/bytes constants stay in flash
(`py/persistentcode.c`, `mp_reader_try_read_rom`), and only the function records, qstr pool
entries and constant tables go in the heap.

ROMFS needs its image whole and contiguous in flash, so the application's area is a run of whole
pages outside LittleFS, never a file inside it (a LittleFS file is not contiguous). The bundle
format carries files, not an image: the gateway reads a bundle's files at upload, and the node
builds the image from the bundle as it installs it (`_romfs.py`, `_install.py`), byte for byte
what MicroPython's own builder (`mpremote romfs build`) makes of the same files.

## 10. The application in the image slot, with a safe hold

The application lives at the top of the 640 KB image slot, and LittleFS has the whole 344 KB
between the core and the slot. A core update that needs the application's pages takes them, and
the gateway sends the application again (its `app.set` goal is unchanged). For an application
that cannot leave its hardware unattended, a small **safe-hold application**, sized to run from
RAM, keeps the hardware safe while the application cannot run.

### 10.1 What the slot holds

The slot is 655,360 B, 80 pages of 8 KB, at `0x08136000`. It stages three kinds of download, one
at a time, each written from offset 0: a core image, a coprocessor image, an application bundle.
`fw_slot.c` erases a page the first time a write touches it and refuses any write past the size
the download declared at its start, so a download touches only the pages its own size reaches;
nothing erases the whole slot.

The application's image sits at the slot's top, sized to each install in whole pages, with the
rollback copy below it. A download and the application share the slot only when their pages add
up to no more than 80. Core images are LZMA-compressed, and the bootloader decompresses them as it
installs; uncompressed, a core image file would not fit the slot at all. On the reference node:

| Download | Pages | Left at the slot's top |
|---|---|---|
| Release core image | about 65 | about 15 |
| Debug core image | about 69 | about 11 |
| Coprocessor image | about 21 | about 59 |

A large application's image is about 13 pages. So a release core image and such an application
fit together; a debug core image takes the application's place (debug cores are for development,
where an outage costs nothing); a coprocessor image always fits beside it. The image file grows
about two-thirds of a byte for each byte of core, so core growth spends the room at the slot's
top. `app` prints the area (`TheoryOfOps.md` 6.1).

### 10.2 Downloading apart from installing

**The running application keeps running while a bundle downloads.** The bundle is staged at the
slot's offset 0, the application at its top, and they meet only if their sizes add up past 80
pages (a large application: 14 pages of bundle and 13 of image, 27 of 80). Only the install stops
the application: erase its pages and write the new image from the staged bundle, a few seconds.
LittleFS is not needed for staging.

**A core download** that fits beside the application costs it nothing until the reboot into the
new core, after which the same application runs on (if its `api` is still supported). One that
does not fit is written up to the application's pages with the application running; before the
first write that would reach them, the application is given up and the VM restarts without it,
the safe hold in its place, and then those pages are written (`slot_plan.h`). Unicast TFTP writes
in order, so the application runs for all but the tail of the download; a multicast image
([`MulticastUpdate.md`](MulticastUpdate.md)) arrives in any order and can reach those pages early, so a multicast core campaign larger than
the free pages means the safe hold for most of the campaign.

**After a core update that took the application**, nothing new is needed at the gateway:
`app.set` still names the bundle, `app.cur` is empty, and `bundle_mgr.c` fetches any goal that is
not `cur`. A combined image (core and bundle in one download) would save that second download;
it is not built.

### 10.3 The bootloader and the slot

The bootloader installs a core from the slot at a reset whose reason is a bootload request
(the commit's `bootloader_rebootAndInstall()`) or a bad application: it takes whatever GBL at the
slot's offset 0 passes its parse and CRC. `bootloader_setImageToBootload()` changes nothing with
one storage slot, so what keeps an image from installing is that the core requests the install
only for an image it verified and armed, and that no other GBL with a valid end tag is left in the
slot (a core rebuilt from its delta writes its end tag last, `FirmwareUpdate.md` 2.5). It
parses a GBL from offset 0 and stops at the GBL's end tag; it never reads past it, never erases
the slot, and decompresses straight into the core region. So:

- **An application image is never taken for a firmware image.** It sits at the slot's top, never
  at offset 0, and a ROMFS image does not start with the bootloader's header tag; a parse of one would fail its checks.
- **An interrupted core download is safe** with the application already overwritten: the core
  region is untouched until an armed install, so the node boots its current core, finds no
  application, runs the safe hold, and the download starts again.
- **The bootloader knows nothing of the application.** The core keeps one rule: no slot writer while a core
  image is armed or committing (an install interrupted by a power cut is finished at the next
  boot from the slot's image, so that image stays whole until the core confirms). `fw_slot.c`
  refuses every new download then (`slot_plan.h`).

### 10.4 The safe-hold application

**One mechanism for every application**: a bundle may carry a `hold/` directory with its own
`main.py` and modules. The installer writes it to LittleFS (`/apps/hold/`), replaced once each
new bundle passes its trial (a bundle without one removes it then), and kept when the
application is lost, which is when it runs. It runs from RAM, loaded like `/apps/dev`, and is
self-contained: when it runs, the application's image may be gone, so it cannot import from it.

**What starts it**, instead of the application:

| Moment | Without a hold | With the safe hold |
|---|---|---|
| A core download reaches the application's pages | nothing runs | the hold, until the core is installed and the application sent again |
| An install is writing the image | nothing runs, a few seconds | nothing runs: the installer uses the VM, and seconds are within what the hardware holds on its own |
| No application installed, or its image invalid | nothing runs | the hold, if `/apps/hold/` exists |
| A failed trial with no rollback copy | nothing runs | the hold |
| A crash loop | restarts with backoff, indefinitely | after five failures in a row, the hold, reported; every hour it gives the application another run (10.8) |

**Heap**: held to a budget by a host test against its `.mpy`, loaded from RAM: 24 KB of the
96 KB leaves room for any hold that only drives outputs to a safe state and reports them.

**It does not replace the rollback copy.** Both keep the hardware safe; only the copy keeps it
in service: a rolled-back application runs, a held one only holds. The copy takes slot space
alone (about 13 pages for a large application, between the staged bundle and the image), so a
node keeps both. When a core download needs those pages, the copy goes first, then the image.

**What a hold does is the application's.** Hardware with its own safeguards (a board whose
processor drops an output when the node stops renewing a lease on it, say) already stops safely
with no application. A hold asserts that safe state and reports it (`app.sta` hold, with its
reason), and runs no more than that needs. The hold is written for the application's core API,
and the moment it matters most is right after a core update, so its `api` is checked like the
application's, and a hold that the new core refuses means no hold.

### 10.5 The application directory

**Code in the image, everything else in LittleFS.** The image holds a bundle's code (`.py`,
`.mpy`), its `app.json` and `bundle.json` (`_romfs.in_image`), and the VM mounts it read-only at
`/apps/app`, the application directory it runs from; the rollback copy is mounted at
`/apps/prev`. Every other file the bundle carries (shipped data) is written to LittleFS in
`/apps/app.files/`, and the rollback copy's in `/apps/prev.files/`: replaced by each install,
kept with the copy for a rollback. So a bundle stays self-contained, versioned and rolled back
whole, while only its code takes slot pages. `bundle.json`'s CRC-32s cover both halves, and
`_boot.py` checks both at every start (`FirmwareUpdate.md` 4.1).

**What an application sees:** its directory is read-only, and the bundle's files other than code
are in `<directory>.files/`. An application that ships a data file, `table.bin` say, opens
`os.getcwd() + ".files/table.bin"`, or `table.bin` in `/apps/dev` when it runs from there. A file
it writes goes in `/data/<app>/` (`AppGuide.md`), which no install or rollback touches.
`/apps/dev` holds plain files in LittleFS, loaded into the heap: fine for a small application
under development.

### 10.6 Limits

- **A bundle's code must fit the slot beside what the slot stages** (10.1), with its ROMFS records
  (a few bytes a file) and `bundle.json`. An install with no room for the image, or no room to
  keep the running application as the rollback copy when it would be kept, is refused before
  anything is touched (`FirmwareUpdate.md` 4.3).
- **LittleFS is 344 KB** for `/data`, `/apps/dev`, the markers, the safe hold and each installed
  bundle's other files. Both the running bundle and the rollback copy keep theirs, so a large
  data file counts twice. An install counts the blocks it needs first: with room only once the
  rollback copy's files go, it gives up the copy; with none even then it is refused, and the
  running bundle runs on (`FirmwareUpdate.md` 4.3, step 3).
- **A bundle holds at most 64 files** (`bundle.h`).
- **An application's own heap** is its own: importing modules used only by console commands when
  their command runs, and preferring fewer, larger modules, are the application's to do
  (`AppGuide.md` 9).

### 10.7 The application's area

`slot_plan.h` is the policy, in pages, of who may write which pages of the slot, and
`app_area.c` keeps it: the application's image at the slot's top, the rollback copy below it,
and their place in one NV record (`NV_KEY_APP_AREA`). The rules are `FirmwareUpdate.md` §5; the
boundary is a refusal, and every page a download writes is asked first. Host tests hold both to
it: `core/tests/test_slot_plan.c`, `core/tests/test_app_area.c` and
`python/tests/test_app_area.py`. LittleFS is 344 KB. Each way an install, a return to the copy or
a rollback could lose a node's application has a host test, among them a power cut at every
write of each (`FirmwareUpdate.md` 4.3).

### 10.8 The safe hold as built

**The bundle.** An application's `hold/` directory is its hold: its `main.py` and what
`app.json`'s `"hold"` names (`"modules"` from the application, `"lib"` from `python/lib`), with
the feature modules its sources import, compiled like the application's. None of it goes in the
image. A hold carries a `hold.json` (its API, `.mpy` version, sets and each file's CRC-32),
always written last.

**How an install writes it** (`_install.py`, within step 3 of `FirmwareUpdate.md` §4.3):

- *The same hold again.* A hold whose `hold.json` would be the one `/apps/hold` already has (most
  bundles carry the last one's) is not written again, if every file of it reads back at its
  length and CRC-32.
- *A damaged hold.* One that does not read back is the hold `/apps/hold` already is, damaged.
  Before anything else it is written whole to `/apps/hold.fix` (its `hold.json` last) and swapped
  in by renames, replacing the damaged one at once, whatever the trial and whether the install
  then goes on or is refused; the outcome says "the safe hold was damaged and is written again".
  The hold is the safety net, so a repair with no room gives up the rollback copy and tries once
  more, by the same rule as the install (and the outcome says so). The repair never touches
  `/apps/hold.new`, which may be a bundle on trial's.
- *A new hold* is written to `/apps/hold.put` (each file read back) with the bundle's other files,
  before the slot is touched. A refused install leaves `/apps/hold.new` as it was.
- *Swapped in*, by renames, once every file of the install is written: a `hold.new` already there
  (a bundle's on trial) is set aside as `/apps/hold.prev`, with `/apps/hold.trial` naming its
  trial (a copy of `/apps/next`), and `hold.put` becomes `hold.new`. Its `hold.json` is named only
  once the new image is written and read back, so a reset before then drops the new hold rather
  than settle one whose application was never written.

**At each start**, `_boot.py` finishes a repair a reset cut short, whatever the trial, and drops a
part of one. It puts a set-aside hold back while `/apps/next` still names its trial, and drops it
otherwise (a hold whose bundle never passed its trial is never settled); it drops what is left of
`hold.put`. The set-aside hold goes for good once the image that ran is erased. `_boot.py` moves
`hold.new` to `/apps/hold` once the trial passes, at the next VM start, and always before it
installs another bundle, so a bundle that passed keeps its hold when the next one fails its
trial. A failed trial keeps the hold before it, or the failed bundle's when there was none. A
power cut at any write leaves one whole hold (`python/tests/test_safe_hold.py`, a reset at every
step beside a trial).

**What runs.** `/apps/dev` first, then the application, then the hold, which runs from RAM with
nothing on its path but `/apps/hold` and the frozen modules. It runs only if it passes its check
against this core, as the application's image must. `app.sta` is `hold` and `app.err` says why.

**The crash loop** (`hold_plan.h`, `core/tests/test_hold_plan.c`). Five failures in a row
(`main.py` raised, returned or hung) start the hold after the usual backoff; a heap-low restart
is not one, nor a failed trial or install, which have their own handling. `app.err` is
`CRASH_LOOP`, and `app.cur` still names the application, so its goal is met and not fetched
again. Every hour (`HOLD_RETRY_S`, a constant) the hold gives the application a fresh run with
its count at zero, counted in `app.holdTry`; five more failures return to the hold. Ten minutes
of clean running ends the loop, as do an install, `app restart`, `app rollback` and a new goal.
An install, as `app rollback` does, clears the core's request for the hold before it restarts the
VM, and `_boot.py` never runs the hold over a bundle on trial, so a fix sent to a crash-looping
node runs. Nothing is kept across a reboot: the application gets a fresh run there too. Asked for
the hold when none passes its check, the core restarts the application as it would with no hold.

**An application's hold** is its own: what it asserts and what it reports. A hold's heap is held
to 24 KB under the unix port, loading its `.mpy` files from a directory as the node does.
