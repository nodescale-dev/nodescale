<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# NodeScale Application Guide

How to write, test and ship a MicroPython application for a NodeScale node. A node runs a
fixed C core with a MicroPython VM inside it. This guide is for whoever is
about to write or change an application, a person or an AI agent, and often both together.

The guide opens with a **quick start** that builds the reference application, `envsensor`, step
by step, from its files to a bundle deployed from the gateway. Each step links to a numbered
**reference section** that says everything about its subject; the reference sections are written
to be read alone, and code and other documents cite them by number.

Three things go together:

- **This guide**: what an application is, its lifecycle and failures, the data model from its
  side, native code, how it is built, shipped and tested, how it uses memory, and the rules it
  lives by.
- **[AppRules.md](AppRules.md)**: the rules alone, short, for an AI agent to read before it
  writes or changes an application, each pointing back here.
- **[The API reference](html/api/index.html)**: every module an application imports (`nodescale.*`,
  `board`, `machine`, `time`), generated from the stubs in `firmware/python/stubs/`. This guide
  links to it rather than restating the calls (1.4).
- **[EnvSensor.md](EnvSensor.md)**: the reference application, `envsensor`, as a worked example
  and as a specification of what it does.
- **[Actuator.md](Actuator.md)**: `actuator`, an application that drives a valve, damper, gate or
  other actuator: a worked example of an application's own *feature set* (3.6), safe outputs
  (1.9), commands, validated writes (3.4) and a fault latch.

How the core works inside (tasks, the data model engine, the network, flash) is
[TheoryOfOps.md](../../docs/TheoryOfOps.md), and how it installs firmware and
bundles is [FirmwareUpdate.md](../../docs/FirmwareUpdate.md); this guide links to
them rather than restating them. The boards and how to set one up are under
[ports/](../../../ports/README.md).
Paths are relative to the repository root unless a link says otherwise.

## Quick start: the reference application

`envsensor` reads a temperature and humidity sensor on the board's I2C bus, reports the
readings to the gateway, raises alarms on thresholds the gateway sets, and answers a console
command. It is small, complete, and the template for the next application. The steps below are
its real code, shortened.

### Step 1. The files

```text
packs/demo/apps/envsensor/
  app.json        name, version, its pack, the API it needs, its networks, the libraries it carries
  main.py         the entry point: register, wire up, say ready, run forever
  envalarms.py    which alarms are active: plain Python, tested on the host
firmware/python/lib/sht4x.py         the sensor's driver, shared by any application
firmware/python/lib/tags.py          the tagctl set's BLE half, shared by any application whose role has tagctl
firmware/python/lib/tagsel.py        which tags to report: plain Python, tested on the host
packs/demo/features_demo.py          its feature set, envsns, in the demo pack's fragment
```

```json
{
  "name": "envsensor",
  "version": "0.1.0",
  "api": 18,
  "pack": "demo",
  "networks": ["wisun", "thread"],
  "lib": ["sht4x.py"]
}
```

More: the files (1.3), where code goes (1.2), `app.json` (5).

### Step 2. Its *feature set*

What the node reports and what the gateway sets live in a *feature set*, defined once in
`shared/` and shared by the node, the gateway and the web app. `envsns` is in the demo pack's
fragment:

```python
ENVSNS_FEATURE = FeatureSet(
    name="envsns",
    key=FEATURE_KEY_ENVSNS,                        # 64, permanent
    properties=[
        PropDescriptor("air_temp", 1, PropType.FLOAT, PropAccess.READ,
                       change_detect=ChangeDetect.DEADBAND_1_0, init_value=float('nan')),
        PropDescriptor("temp_high", 6, PropType.FLOAT, PropAccess.RW_NV, init_value=60.0),
        # ... the readings, the thresholds, the alarm quartet
    ],
)
```

A generator turns it into the module the application imports, `nodescale_features.envsns`, which
carries the schema the core builds the *feature set* from:

```bash
python3 shared/features_desc.py --generate-mpy --output-dir firmware/python/gen/nodescale_features
```

More: how a *feature set* reaches a node, and what today's core accepts (3.6); the generated
modules (3.2); the rules for changing one (3.7).

### Step 3. The shape of `main.py`

Set up, register, wire the callbacks, say ready, then run forever:

```python
import asyncio, board, machine
from nodescale import cli, dm, sys
from nodescale_features import envsns
from sht4x import SHT4x

dm.register(envsns)                              # first: restores the gateway's RW_NV values
sensor = SHT4x(machine.I2C(board.MB1_I2C, freq=400_000))
active = dm.get(envsns, envsns.ALARMS_ACTIVE)    # kept across a soft restart

# ... sample(), run(), env() below ...

dm.on_written(envsns, written)
cli.register("env", env, "envsensor: last reading and alarms")
sys.ready()                                      # the trial's quiet window starts here
asyncio.run(main())                              # never returns
```

More: the shape of `main.py` (2.2), boot (2.1), the API's modules (1.4).

### Step 4. Read the sensor, write the values

The node writes only its readings (`READ` properties), and writes values that belong together in
one batch, so a gateway poll never sees them half-updated:

```python
async def sample():
    try:
        t, rh = await sensor.read()
        ok = True
    except OSError:                              # the sensor did not answer
        t, rh, ok = NAN, NAN, False
    with dm.batch():
        dm.set(envsns, envsns.AIR_TEMP, t)
        dm.set(envsns, envsns.HUMIDITY, rh)
        dm.set(envsns, envsns.SENSOR_OK, ok)
```

The core reports what moved past the deadband at the gateway's next poll; the application never
sends anything itself. More: what an application may write (3.3), `machine` and `board`
([the API reference](html/api/autoapi/machine/index.html)).

### Step 5. Alarms

The application decides only whether each alarm is active; the core keeps the rest of the alarm
quartet and applies the gateway's acknowledgement. In `sample()`, in the same batch as the
readings:

```python
now = envalarms.evaluate(active, ok, t, rh, limits())    # plain Python, tested on the host
with dm.batch():
    # ... the readings, as in step 4 ...
    changed = now ^ active
    for bit in range(envalarms.BRD_ABSENT + 1):
        if changed & (1 << bit):
            dm.alarm_set(envsns, bit, bool(now & (1 << bit)))
```

More: alarms (3.5); `envsensor`'s alarm rules ([EnvSensor.md 2.2](EnvSensor.md#22-alarms-and-thresholds)).

### Step 6. A gateway write

When the gateway writes a threshold or the interval, the core commits it and calls the
*feature set*'s `on_written` callback. Keep the callback short and idempotent: here it only wakes
the sampling loop, through an `asyncio.ThreadSafeFlag`:

```python
wake = asyncio.ThreadSafeFlag()

def written(s):
    wake.set()

async def run():
    while True:
        await sample()
        try:
            await asyncio.wait_for(wake.wait(), max(1, dm.get(envsns, envsns.SAMPLE_INTERVAL)))
        except asyncio.TimeoutError:
            pass
```

More: gateway writes (3.4).

### Step 7. Say ready

`sys.ready()` tells the core the application is up. After an install, a new application that
does not call it within its trial (60 s unless `app.json` says otherwise), or that crashes
first, is rolled back to the previous one. Call it once everything that can fail at start-up
has run.

More: the trial and rollback (2.3); what happens when an application fails, and whether it comes
back by itself (2.5).

### Step 8. A console command

A command the application registers answers on the USB console, and on a dev build over the
mesh's `cmd` too. A secure build answers it over USB only (8.1), so whatever the gateway or an
agent needs from the application belongs in a data-model property, not in a command:

```python
def env(line):
    t, rh = sensor.last
    return "T=%.2f C RH=%.2f %% ok=%s alarms=%#x" % (
        t, rh, dm.get(envsns, envsns.SENSOR_OK), dm.get(envsns, envsns.ALARMS_ACTIVE))

cli.register("env", env, "envsensor: last reading and alarms")
```

More: the console (8.1), [`nodescale.cli`](html/api/autoapi/nodescale/cli/index.html).

### Step 9. Test it on the host

The logic that decides things lives in plain modules that import nothing from `nodescale` or
`machine`, so it runs under pytest on the host:

```python
import envalarms as ea

LIMITS = (30.0, 0.0, 80.0, 20.0, 2.0)   # temp_high, temp_low, hum_high, hum_low, hyst

def test_high_latches_above_and_clears_below_the_hysteresis():
    a = ea.evaluate(0, True, 30.5, 50.0, LIMITS)
    assert a == 1 << ea.TEMP_HIGH
    assert ea.evaluate(a, True, 27.9, 50.0, LIMITS) == 0
```

```bash
python3 -m pytest firmware/python/tests
```

More: host tests (8.4).

### Step 10. Run it on a board

With the node on USB, copy the application to the board as source and restart it there:

```bash
cd firmware/python/bench
python3 install_app.py envsensor --apps ../../../packs/demo/apps --port PORT
```

`PORT` is the node's console, a serial device such as `/dev/ttyACM0`. Then at the board's console (`node> `), act as the gateway would:

```text
app                          the application: running, its directory
env                          the application's own command
dm envsns                    its feature set's values
dm envsns temp_high 20       a write exactly as the gateway makes one; on_written runs
mem                          the GC heap
```

Without the sensor, `--substitute sht4x.py=sht4x_sim.py` runs the application on a simulated
driver. More: the development install (7.1), the console and the REPL (8.1), and a simulated
driver (8.3).

### Step 11. Build a bundle

A node in service runs a **bundle**: one file holding the application's bytecode, its libraries
and its generated modules.

```bash
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps  # envsensor-0.1.0.fpk
python3 firmware/python/tools/bundle.py show envsensor-0.1.0.fpk                 # verify and list
```

With the SDK (`firmware/python/sdk`), `nodescale app check envsensor` first reports everything
that would stop the bundle on a node: the files against their schemas, an API newer than the
core, a module that does not compile, a limit (6), and a property key whose name or type
changed since an earlier bundle (3.6). More: bundles (6).

### Step 12. Deploy it

Three ways, each ending in the same install, trial and rollback on the node:

- **From the console**, with the `.fpk` in the gateway's TFTP root: `app install envsensor 0.1.0`
  (7.2).
- **From the gateway**: upload the `.fpk` to its firmware library and roll it out as the `app`
  target; the gateway writes `app.set = "envsensor@0.1.0"` and the node does the rest (7.3).
- **By multicast** to many nodes at once, from the reference web app's Firmware pages (7.4).

Watch `app` at the console, or `app.sta` and `app.err` from the gateway (3.9). Then follow the
checklist for a new application (11).

## 1. What an application is

### 1.1 The core and the application

A node runs a fixed **core image** (C) with a MicroPython VM inside it that runs one
**application** (Python). The core and the application run on the node's main SoC; a node with a
coprocessor can serve Thread and BLE from it, and the coprocessor runs no Python.

| The core does | The application does |
|---|---|
| The mesh (Wi-SUN or Thread), the gateway protocol, polls and their answers | Nothing for the network: the same application runs on either mesh |
| The data model engine: encoding, deadbands, change detection, NV, the alarm quartet's rules | Registers its *feature sets*, writes their readings, raises and clears alarms |
| Firmware and application updates, the trial and rollback | Calls `nodescale.sys.ready()` once it is up |
| The USB console: the CLI and the REPL | Adds its own CLI commands (`nodescale.cli`) |
| The supervisor: heartbeat, crash and fault handling | Yields often, so the heartbeat keeps beating |
| Bus and pin primitives (`machine`), BLE (`nodescale.ble`) | Drives its sensor or actuator through them |

A core update is expensive once units are in the field, so the core changes rarely. An
application changes freely: a new version is a bundle the gateway sends, with no core change.

### 1.2 Where the code goes

For an application:

- **The application is pack code.** It lives in its pack's folder, `packs/<pack>/apps/<app>/`
  (`packs/demo/apps/envsensor/` for `envsensor`), and `--apps` names that folder to the tools. An application
  kept outside this tree lives with its own pack, wherever that pack is kept.
- **A chip driver any product could use** is framework code: `firmware/python/lib/` (as
  `sht4x.py`). A driver only one application wants can live in its own directory.
- **Its *feature sets*** are declared in its own directory, `sets/<name>.json`, or, for a pack whose
  sets the gateway compiles in (`envsns`), in its pack's fragment, `shared/features_<pack>.py` (3.6).
- **Code that needs the speed** of compiled code is still the application's: `@micropython.native`
  and `@micropython.viper` functions, and native modules written in C, ship in its bundle (1.8).
- **What only the core can do** is a core release: an output that must hold a safe default
  through a crash, networking, interrupt-level protocols, DMA, an interpreter feature, a new
  `nodescale` service (1.8, "What still needs the core"). Everything else is in a bundle.

```text
firmware/python/
  apps/<app>/            the application: main.py, its modules, app.json, sets/, any data files
  lib/                   shared drivers (sht4x.py) and their simulators (sht4x_sim.py)
  gen/nodescale_features/    generated from shared/features_desc.py; committed; never edit
  stubs/                 the API's .pyi stubs, from which the API reference is generated
  tests/                 host tests (pytest) of the applications' plain-Python modules
  tools/bundle.py        builds and shows bundles
  bench/install_app.py   copies an application to a USB-attached board, for development
  docs/                  this guide, EnvSensor.md, and html/ generated from them
```

### 1.3 The files of an application

| File | What it is |
|---|---|
| `main.py` | The entry point. Required; the VM runs it as a file |
| other `*.py` | The application's modules, imported from `main.py` |
| `*.mpy` | Native modules built from C (1.8), carried as they are |
| `app.json` | Its name, version, the API it needs, the libraries it carries, its trial (5) |
| `sets/<name>.json` (optional) | A *feature set* the application declares itself (3.6) |
| `spec.json` (optional) | How the gateway shows its *feature sets*: labels, units, ranges, alarm bits (6.1) |
| any other file | Data the application reads with `open()` (JSON, CBOR, CSV, binary), shipped in the bundle |
| `boot.py` (optional) | Runs before `main.py` on every VM start. Rarely needed |

Keep the logic that decides things (thresholds, selection, parsing) in plain modules that import
nothing from `nodescale` or `machine`, as `envsensor`'s `envalarms.py` and the library's `tagsel.py` do. They then
run on the host under pytest (8.4); `main.py` only wires them to the hardware and the data
model.

### 1.4 The API and its reference

An application imports the core's services and the standard MicroPython modules the core
carries. Each module's calls, arguments, limits and errors are in the API reference, generated
from the stubs in `firmware/python/stubs/`:

| Module | What it is | Reference |
|---|---|---|
| `nodescale` | `API_VERSION` (1.5) and the core's services below | [nodescale](html/api/autoapi/nodescale/index.html) |
| `nodescale.sys` | the application's lifecycle (`ready()`, `restart_app()`), clock, identity, reset cause | [nodescale.sys](html/api/autoapi/nodescale/sys/index.html) |
| `nodescale.dm` | the data model: `register`, `get`, `set`, `batch`, `alarm_set`, `on_written` | [nodescale.dm](html/api/autoapi/nodescale/dm/index.html) |
| `nodescale.cli` | commands on the core's console | [nodescale.cli](html/api/autoapi/nodescale/cli/index.html) |
| `nodescale.ble` | BLE scanning and advertising | [nodescale.ble](html/api/autoapi/nodescale/ble/index.html) |
| `nodescale.nv` | the application's own NV records, which outlive a format (4.3) | [nodescale.nv](html/api/autoapi/nodescale/nv/index.html) |
| `nodescale.net` | the node's network, read-only: `state`, `kind`, `registered`, `on_change` (2.7) | [nodescale.net](html/api/autoapi/nodescale/net/index.html) |
| `nodescale.led` | the board's LED | [nodescale.led](html/api/autoapi/nodescale/led/index.html) |
| `nodescale.safe` | outputs the core keeps safe (a lease, pulses, ramps), and keepalives for an external watchdog (1.9) | [nodescale.safe](html/api/autoapi/nodescale/safe/index.html) |
| `nodescale.port` | a board on the node's expansion header, through the coprocessor: `call`, `call_into` (into the application's buffers), `call_async` (awaited), `on_event` | [nodescale.port](html/api/autoapi/nodescale/port/index.html) |
| `board` | the names of the pins and buses an application may drive | [board](html/api/autoapi/board/index.html) |
| `machine` | `Pin`, `I2C`, `SoftI2C`, `SPI`, `UART` (with RS-485 direction), `ADC`, `PWM`, `Counter`, `time_pulse_us` on those pins | [machine](html/api/autoapi/machine/index.html) |
| `time` | the boot clock and the gateway's clock | [time](html/api/autoapi/time/index.html) |
| `nodescale_features.<name>` | one generated module per *feature set* (3.2) | this guide |

The whole reference starts at [html/api/index.html](html/api/index.html). Where the reference and
the core's C source differ, the source wins: `firmware/node/mp/` (`modnodescale*.c`,
`machine_*.c`, `mpconfigport.h`), with the board's pins and buses in its port
(`ports/wp2/wp2_fg25_app/machine_board.h` and `board.py` on a WP2). Why the core is built this way is
[TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.10 and 8.3.

### 1.5 Versions: what an application may count on

`nodescale.API_VERSION` is an integer that grows when the API grows. This core's is **19**.

| `API_VERSION` | Added |
|---|---|
| 1 | `nodescale.sys` (but `unique_id()` and `utc()`), `nodescale.led`, `nodescale.cli` |
| 2 | `nodescale.dm`; then `machine.I2C` and the frozen `board` module, with no change of number |
| 3 | `nodescale.ble`; `nodescale.sys.unique_id()` |
| 4 | `nodescale.sys.utc()`; `time.time()`, `gmtime()`, `localtime()`, `mktime()` on the gateway's clock; `machine.Pin` (with `irq()`), `SoftI2C`, `SPI`, `UART`, `ADC`, `PWM`, `time_pulse_us`, and `_onewire` |
| 5 | `nodescale.sys.log()` works: on 4 and below it raises `ValueError` for every level |
| 6 | `sys.atexit()`: its handler runs at a soft restart (2.6) |
| 7 | `nodescale.nv`: the application's own NV records (4.3) |
| 8 | `nodescale.net` (2.7); `nodescale.cli.run()` (8.1) |
| 9 | `machine.I2C` clears a held bus after a timeout or a bus error; `I2C.recover()` and `I2C.stats()` |
| 10 | `nodescale.safe`: outputs the core keeps safe, with leases, pulses, ramps and keepalives (1.9); `machine.Counter`; `machine.UART`'s `de=` for RS-485, and its transmit ring |
| 11 | `nodescale.sys.log(level, fmt, *args)`: arguments, and at WARNING and above a record in the node's tokenized log (8.2) |
| 12 | `nodescale.port`: requests to a board on the node's expansion header, through the coprocessor, and their replies |
| 13 | `nodescale.net.gateway_status()` and `nodescale.net.contact()`: the gateway's status word and both contact clocks (2.7); `dm.set()` resets an `RW` command property of the application's own *feature set* (3.3) |
| 14 | `nodescale.port.call_async()`: a request to the header board that the application awaits, its other tasks running meanwhile, where `call()` holds the VM for the round trip |
| 15 | `nodescale.dm.validate()`: the application approves a gateway write to a group of `RW_NV` properties as a whole before it applies (3.4); `app.wrRefused` reports a refusal to the gateway |
| 16 | `nodescale.port.call_into()`: a reply decoded into the application's own lists and bytearrays, so a steady state that calls the header board allocates nothing. Floats are in the object word: float arithmetic allocates nothing, and a float keeps 21 bits of mantissa (relative precision 2.4e-7), so reduce a value that grows without bound (a day count, a running total) before a float holds it. `nodescale.sys.utc_s()`: UTC in seconds since 2026-01-01, a small int, so a loop reads the clock without allocating. The core's 64-bit values (`uptime_ms()`, a reply's ints) are small ints while they fit. `nodescale.net.gateway_status(out)` and `contact(out)` fill a list the application keeps; called with no `out`, as API 13 to 15 call them, each still returns a new tuple (2.7). `math.erf()`, `erfc()`, `gamma()` and `lgamma()` are removed, for the release image's flash |
| 17 | A trial passes after `ready()` and then the bundle's trial seconds with no failure, not at `ready()` (2.3). An application of another *pack* on trial reads and writes `nodescale.nv` records of its own, empty at its trial's start and kept if a power loss starts the trial again; they become the node's records only when the trial passes, and a failed trial leaves the installed pack's as they were (4.3). Before 17, `nodescale.nv` raised `EACCES` in such a trial until `ready()` |
| 18 | The module is named `nodescale`, and the generated modules `nodescale_features` |
| 19 | `nodescale.capture`, added in 10, is removed. An application that used it declares 10 to 18 and runs only on those cores |
| 20 | `firia`, the module's former name, is removed |

An application declares the lowest version it needs as `api` in its `app.json`. The bundle
carries it, and a core whose `API_VERSION` is lower refuses the bundle, at install and at every
VM start after a core update (`app.err` `incompatible`). A core with a higher one runs it.
Declare the lowest version that has everything the application calls, so it runs on as many
cores as possible. An application that imports `nodescale` declares 18 or more, the first core
with that name; `envsensor` declares 18.

A newer core keeps what an older version offered working: an API 17 core runs an application
written for 13 to 16 unchanged, `gateway_status()` and `contact()` with no `out` included. The
exceptions are `math.erf()`, `erfc()`, `gamma()` and `lgamma()`, which API 16 removes (an
application that calls one gets `AttributeError` on a 16 or later core), the trial's `nodescale.nv`
(an application of another pack that counted on reading the old pack's records on trial, or on
`EACCES` before `ready()`, finds its own records instead on a 17 or later core), and the module's
former name, which API 20 removes (an application that imports it fails at the import).

A bytecode bundle also depends on the core's MicroPython `.mpy` version (6), and one with native
code on its native architecture too (1.8).

### 1.6 Conventions of the API

- **A *feature set*** is named by its generated module (`from nodescale_features import envsns`),
  **a property** by its key constant (`envsns.AIR_TEMP`), **an alarm** by its ID constant
  (`envsns.ENVSNS_ALM_TEMP_HIGH`).
- **Errors.** A bad argument raises `ValueError` (out of range, unknown property, refused by a
  rule) or `TypeError` (wrong type). Hardware that does not answer raises `OSError`: `ETIMEDOUT`
  or `EIO`. A `machine` object used after the VM restarted under it raises `OSError(EPERM)`.
- **Callbacks** (`on_written`, `on_beacon`, `net.on_change`, `Pin.irq`, CLI handlers) run in the VM task between
  the application's own code, scheduled when the VM next waits; never in an interrupt. An
  exception in one is reported, and the application keeps running (2.5).
- **Everything is released at a soft restart**: callbacks, CLI commands, BLE scan and
  advertisement, `machine` objects and their pins. Registered *feature sets* and their values are
  kept (2.6).

### 1.7 The MicroPython configuration

The core runs **MicroPython v1.29.0** at its extra-features level with single-precision floats
(`firmware/node/mp/mpconfigport.h`; the choices and their flash cost are
[TheoryOfOps.md](../../docs/TheoryOfOps.md) 8.3).

| | |
|---|---|
| Heap | 96 KB GC heap; 16 KB VM stack; 8 scheduled callbacks pending at most |
| Floats | single precision (`float32`, about 7 digits); integers arbitrary precision, those over 30 bits allocate |
| Modules present | `array`, `asyncio` (frozen), `binascii` (with `crc32`), `collections` (`deque`, `OrderedDict`), `deflate` (decompression), `errno`, `gc`, `heapq`, `io`, `json`, `machine`, `math`, `micropython`, `os`, `platform`, `random` (seeded from the hardware TRNG), `re`, `select`, `struct`, `sys`, `time`, `vfs`, `_onewire`, `board` (frozen), `nodescale` |
| Modules absent | `_thread`, `network`, `socket`, `ssl`, `bluetooth` (use `nodescale.ble`), `framebuf`, `uctypes`, `cmath`, `hashlib` |
| `machine` absent | `Timer`, `WDT`, `RTC`, `reset()`, `reset_cause()`, `bootloader()`, `freq()`, `unique_id()`, `lightsleep()`, `deepsleep()`, `mem8`, `mem16`, `mem32`, `SoftSPI`, `Signal`, `disable_irq()`: the core owns the chip; use `nodescale.sys.reset_cause()` and `unique_id()` |
| Language | f-strings, `memoryview`, `bytes.hex()`, `str.partition()`, `math.isclose()` (not `math.erf`, `erfc`, `gamma` or `lgamma`, removed in API 16), the special methods and descriptors |
| Native code | from the host only: `@micropython.native`, `@micropython.viper` and native modules in `.mpy` files; no emitter or inline assembler on the node (1.8) |
| File system | LittleFS at `/`, 344 KB; `open()`, `os.listdir()`, `os.stat()`, `os.remove()` as usual. The application directory is read-only (ROMFS, 3) |

### 1.8 Native code

An application can run compiled code without a core release. The core's VM has no native
emitter and no inline assembler compiled in (`mpconfigport.h`), but it loads native code from a
`.mpy` file (`MICROPY_PERSISTENT_CODE_LOAD_NATIVE`) into the GC heap and runs it from there.
So native code is always compiled on the host and ships in the bundle.

#### The ways in

| Way | Written in | Built by | Ships as |
|---|---|---|---|
| `@micropython.native` | Python, compiled to Thumb-2 with the VM's calling convention | `mpy-cross` for the main SoC's MicroPython arch (`-march=armv7emsp` on the reference node), which `bundle.py` runs on every `.py` it compiles | the module's `.mpy` in a bytecode bundle (6) |
| `@micropython.viper` | Python with typed integers and raw pointers (`ptr8`, `ptr32`), compiled to Thumb-2 | the same | the same |
| A native module | C, against MicroPython's dynamic runtime (`py/dynruntime.h`) | MicroPython's natmod tooling: a Makefile that includes `py/dynruntime.mk`, with `ARCH` the main SoC's MicroPython arch (`armv7emsp` on the reference node) | a `.mpy` file in the application's directory, carried as it is and imported like any module |
| `@micropython.asm_thumb` | inline assembler | | refused: a `.mpy` carrying it fails at import (`ValueError: incompatible .mpy file`; `firmware/patches/micropython-v1.29.0/`) |

The decorators work only in a `.mpy`: in `.py` source the node's compiler rejects them
(`SyntaxError: invalid micropython decorator`). A module that uses them therefore runs from a
bytecode bundle, never from a `--source` bundle or a development install in `/apps/dev`
(`install_app.py` copies source).

#### Building a native module

A native module is C that reaches the VM only through MicroPython's function table: it creates
Python objects, calls Python callables (including `nodescale` services, through the objects Python
hands it), and is called from Python, but it never links against the core's own C. To build one:

1. A Makefile that sets `MPY_DIR` to `firmware/micropython`, `MOD` (the module's name), `SRC`
   (its `.c` files) and `ARCH`, the main SoC's MicroPython arch (`armv7emsp` on the reference
   node, a Cortex-M33 with single-precision floats; the architecture `bundle.py` gives `mpy-cross`), then `include $(MPY_DIR)/py/dynruntime.mk`.
2. C that includes `py/dynruntime.h` and defines `mpy_init()`, which registers the module's
   functions between `MP_DYNRUNTIME_INIT_ENTRY` and `MP_DYNRUNTIME_INIT_EXIT`.
3. `make` builds `<MOD>.mpy` with `arm-none-eabi-gcc` (the firmware toolchain's, 14.2.rel1: put its
   `bin/` on `PATH`), `mpy-cross` (`bundle.py` builds it on
   first use) and `firmware/micropython/tools/mpy_ld.py`, which needs `pyelftools` on the host.
4. Put `<MOD>.mpy` in `packs/<pack>/apps/<app>/`; the bundle carries it, and `import <MOD>`
   finds it in the application directory.

The vendored MicroPython carries the tooling (`py/dynruntime.mk`, `py/dynruntime.h`,
`tools/mpy_ld.py`) but not upstream's `examples/natmod/` or its natmod guide; those are in the
MicroPython v1.29.0 source.

`bundle.py` records in the bundle's `mpy` header the version of the modules it compiles, not of
a `.mpy` it carries as it is. A native module built against another MicroPython is therefore
caught only when it is imported (`ValueError: incompatible .mpy file`), which after an install
is a crash in the trial and a rollback (2.3).

#### What still needs the core

Native code in a bundle is fast, but it is still part of the application: it runs only when
Python calls it, in the VM task, and it is freed at every soft restart. These stay the core's,
and a core release:

- **An output with a safe default** that must hold through a crash, a soft restart or a reboot.
  At a soft restart every `machine` pin goes back to disabled and the heap, native code included,
  is swept. Declare such an output with `nodescale.safe` (1.9), and the core holds it safe itself.
- **Networking.** The core owns the mesh; there is no `network` or `socket`.
- **Interrupt-level protocols and DMA.** A native module has no supported way to own an interrupt
  or a DMA channel, and the VM task runs below the core's AppMain and console tasks, so code in it
  can be preempted at any point. A protocol that `machine` (`Pin.irq`, `UART`'s rings and
  RS-485 direction, `Counter`, `time_pulse_us`), `nodescale.safe`'s core-timed pulses, ramps and
  keepalives and native code in the VM cannot meet needs a core native.
- **Interpreter features**: a module compiled into the VM, a frozen module, a configuration
  change (`mpconfigport.h`).
- **A new `nodescale` service**, such as one over the core's own C (its SHA-256, for example).

A change that needs the core is a core change: plan it ahead of a core release.

#### What native code costs

- **It has the run of the chip.** Python cannot reach a register `board` does not name; native
  code can write anywhere, the core's peripherals and memory included, and the core cannot
  protect itself from it.
- **A fault resets the node.** A bad pointer is a processor fault: the chip resets at once,
  drops off the mesh until it rejoins, and records the fault (`app.fault`, `app.faultCnt`,
  `nodescale.sys.reset_cause()`; a PC in RAM is native code). See 2.5.
- **A loop that never returns to the VM** stops the heartbeat; if the interrupt cannot stop it,
  the supervisor reboots the chip after 35 s (2.4).
- **It runs from the GC heap**: its code takes heap the application would otherwise have, and a
  large module needs a large free block when it is imported.
- **It ties the bundle to the core** more tightly than bytecode: a native `.mpy` must match the
  core's `.mpy` version, its native sub-version and its architecture, so a core with another
  MicroPython refuses the bundle (or, for a native module, the import) until it is rebuilt.

Keep native code for what needs the speed (bit timing, checksums, signal processing), small,
and behind a plain-Python fallback where one is cheap.

### 1.9 Outputs the core keeps safe, and what it times

Python can stall (a long collection, a callback that loops, a native that never returns), and an
application can crash or be restarted. An output that must not stay energised meanwhile, such as
a load's enable, is declared with `nodescale.safe` (`API_VERSION` 10), and only
the core drives it from then on. The reference is
[nodescale.safe](html/api/autoapi/nodescale/safe/index.html); the design is
[TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.12.

```python
import board
from nodescale import safe

# A load switch: its enable on the PWM pin, its disable bit in an expander behind MB1_CS.
off = safe.SPIFrame(board.MB1_CS, b"\x08\x12\x20")         # set the disable bit
en = safe.Output(board.MB1_PWM, safe=0, freq=20000, frames=(off,))
safe.settle_ms(1500)                # a reboot waits this long for the load to stop

en.ramp(65535, 1000, 1500)          # soft start over 1 s, held for the rest of 1.5 s
en.drive(65535, 500)                # in the control loop: renewed every 100 ms or so
en.pulse(150)                       # a pulse of exactly 150 ms
en.ramp(0, 500, 600)                # a soft stop; safe at 0, the disable frame sent
```

- **The safe state** is the pin at its safe level and the declared frames sent, in order. The
  core applies it at boot (from NV, before any task runs), at a soft restart (after `atexit`'s
  handler), when the supervisor interrupts a hung VM, before every reset it makes on purpose
  (then it waits `settle_ms()`), at the end of a pulse or of a ramp to 0, and when a lease runs
  out. At a processor fault only the pin is set: there is no bus from a fault handler.
- **A lease.** `drive(value, lease_ms)` energises the output until `lease_ms` from now; calling
  it again renews it. Choose the lease from the hazard, not the run: a VM that stalls stops the
  output within the lease, where the supervisor would take 30 s. A lease that runs out is logged
  and counted (`stats()["expired"]`): in a healthy application it never happens.
- **The declaration outlives the application.** The core keeps it in NV and applies it at every
  boot, whatever application runs or none. The next start's `Output(...)` with the same
  arguments writes nothing; `forget()` (or `safe clear` at the console) drops it.
- **The pin is the core's.** `machine.Pin(board.MB1_PWM)` raises `ValueError` once it is
  declared. From reset until the core's boot code runs (well under a second) the pin is
  disabled: a board whose output would float energised needs a pull to its safe level.
- **Frames share the bus.** The core's frames go only between the application's transfers and
  while every chip select it knows of is high; name the bus's other chip selects with
  `safe.chip_selects(...)`. A safe-state frame waits at most 10 ms for a chip select, then
  raises it and goes. Energising cancels a frame still waiting: set the expander up for driving
  yourself (clear the disable bit over `machine.SPI`) before `drive()`.

**A keepalive** kicks an external watchdog from the core's 1 ms tick: a pin toggled, or SPI
frames alternated, every `period_ms`, while the application renews it within `lease_ms`. A
device with a 30 ms watchdog is kicked on time however busy the VM is, and still drops to its own
fail-safe within the lease when the application is gone:

```python
ka = safe.Keepalive(20, frames=(socr_a, socr_b), lease_ms=500)   # a watchdog bit, toggled
ka.renew()               # from the application's own loop, well inside 500 ms
ka.frames(new_a, new_b)  # the channels changed
status = ka.reply()      # the status byte the last frame clocked back
```

The `actuator` application drives every line that energises its actuator this way, on a lease
renewed each tick ([Actuator.md 2](Actuator.md#2-wiring)).

**Counting.** Edges a `Pin.irq()` would miss go to `machine.Counter` (a flow meter, any
pulse-output meter). An RS-485 transceiver is
`machine.UART(0, ..., de=board.MB1_RST)`: the core drops DE from the transmit-complete interrupt,
so a device that answers 1.8 ms after a request is heard; framing, parity per transaction and a
turnaround glitch byte stay the application's.

## 2. Lifecycle

### 2.1 Boot

At power-up the core starts its network from NV before any Python runs, then starts the VM task.
Every VM start (the first, and every soft restart) then goes:

1. **Mount.** The frozen `_boot.py` mounts the LittleFS file system (344 KB on internal flash) at
   `/`. One that does not mount, one a core update took the room of, or one `fs format` asked to
   clear, is formatted first: the application and `/data` go with it, `app.fsFmt` counts it and
   `app.err` says `fs_formatted`; the goal in `app.set` brings the application back. Then the
   application's image, a read-only ROMFS image at the top of the core's image slot in flash, at
   `/apps/app`, and the rollback copy of the application that ran before, when there is one, at
   `/apps/prev`. An application imported from flash runs its bytecode there: only the structures
   that point at it take heap, which leaves most of the 96 KB to the application's objects.
2. **Install.** If a bundle is staged to install, the frozen `_install.py` writes it as the new
   image, keeping the one it replaces as the rollback copy when that one passed its trial, and
   marks the trial with `/apps/next` (7).
3. **Check the application.** A trial that ended without `ready()` brings the rollback copy back
   first (2.3). Then `/apps/app`'s `bundle.json` is checked: the bundle's `api` and `mpy`
   against this core, and every file's CRC-32. A bundle that fails is not run, and `app.err`
   says why (`incompatible` or `damaged`); the rollback copy runs in its place when it passes
   the same check.
4. **Set the path.** `sys.path` is `/apps/dev` (only if it exists), `""` (the application
   directory), `/apps/app/lib`, `/lib`, `.frozen`. The working directory is the application
   directory, `/apps/app`, or `/apps/dev` when no bundle is installed. The application directory is
   read-only and holds the bundle's code; the bundle's other files are in LittleFS beside it,
   `os.getcwd() + ".files/"`. A file the application writes goes in `/data/<app>/`.
5. **Run.** `boot.py` if there is one, then `main.py`. Then the REPL waits for the console.

`/apps/dev` is first on the path, so files there shadow the bundle's modules. That is how a
development install works (7.1), and why it must be removed before a bundle is tested on the
same board. While it is there `app.dev` is true, so the gateway shows a node left with one.
Its `app.json` sets the pack: one that names no pack runs as the installed pack, whose
`nodescale.nv` records and *feature sets* stay, and the core logs a `WARNING` saying so. One that
names another pack switches to it, as a developer means, with no trial: the installed pack's
records and sets are deleted, and a `WARNING` names both packs.

The `networks` in the application's `app.json` (5), `/apps/dev`'s when it is there, are checked
against the node's own: one on a mesh the application does not name runs it anyway, logs it, and
reports `app.wrongNet`.

### 2.2 The shape of `main.py`

Every application's `main.py` ends the same way: set up, register, say ready, then run forever.

```python
import asyncio
from nodescale import cli, dm, sys
from nodescale_features import envsns

dm.register(envsns)                      # 1. the feature sets, first: restores RW_NV values
# ... construct drivers, read starting state from the data model ...
dm.on_written(envsns, written)           # 2. callbacks
cli.register("env", env, "envsensor: last reading and alarms")
sys.ready()                              # 3. the trial's quiet window starts here
asyncio.run(main())                      # 4. never returns
```

- Register *feature sets* before reading them: registration restores the gateway's `RW_NV`
  values.
- Call `sys.ready()` once everything that can fail at start-up has run. After an install it starts
  the trial's quiet window (2.3); at other starts it costs nothing.
- `main.py` must not return. A `main.py` that ends is a failure (2.5): the application is
  `exited` and restarted after the backoff, and during a trial the trial fails. `asyncio.run()` of a task that loops
  forever is the usual end.

### 2.3 The trial and rollback

After an install the new application runs **on trial**. It must call `nodescale.sys.ready()` within
the bundle's `trial` seconds (60 unless `app.json` says otherwise, 5 to 600), and then run that
long again with no failure: the quiet window. Only then has it passed, and the node reports it as
installed. It fails, and the VM restarts on the application that ran before (its rollback copy,
written back as the image; with no copy, no application), when:

| Failure | `app.err` |
|---|---|
| `main.py` raised, before `ready()` or in the window; it stopped responding; or the GC heap stayed low in the window | `trial_crash` (7) |
| `main.py` ended, or was stopped, before `ready()` or in the window; or `main.py` did not start within 5 s | `trial_exit` (8) |
| no `ready()` within the trial | `trial_timeout` (9) |
| the node reset during the install or the trial, other than by a power loss; or power was lost a fourth time in one trial | `trial_reset` (10) |

A power loss (a power-on or brownout reset) before `ready()` or in the window is the supply's,
not the application's: the trial starts again from the beginning at the next boot, with the new
application kept, up to three times for one trial. The count is kept in NV with the trial and
logged. The fourth fails the trial, since an application whose start-up draw browns the board out
is the one to roll back.

A failure that is the bundle's own is latched in NV against the goal: the node does not try that
bundle again, even after a reboot, until `app.set` changes. The gateway retries by writing `set`
empty and then the goal again. The node stays on the mesh through all of it; only the VM
restarts. The full state machine is
[FirmwareUpdate.md](../../docs/FirmwareUpdate.md) 4.3 to 4.5.

**Writing an application that passes its trial** (API 17; a large application's first install on
every node is such a trial):

- **`ready()` means up, not started.** Call it once everything that can fail at start-up has run:
  the *feature sets* registered, the drivers built, the stored state read, the callbacks and
  console commands registered: on the line before `asyncio.run(main())`, say.
  The quiet window catches a crash only for the trial's seconds after `ready()`: what fails
  later is a crash loop in the field, with no rollback.
- **What the field may lack is retried, not raised.** Hardware that can be slow or absent at
  start (a board that answers late, a sensor not fitted) is a task that tries again, never an
  exception before `ready()` or in the window. Start such a board in a supervising task that
  tries again every 5 s or so, logging the failure once an episode, so a board that answers late
  costs no rollback. A bug, by contrast, should
  fail where the trial sees it.
- **The window should run what runs all the time.** Every loop that runs each second or faster
  runs dozens of times in 60 s, so a crash, a hang or a leak there fails the trial. An hourly or
  daily path (a record saved each hour, a report sent once a day) does not run in the window: prove it
  on the host instead (9.6).
- **The heap counts in the window.** A heap-low restart in it fails the trial (9.1). The guard
  waits 60 s of low heap before it acts, so a `trial` shorter than 60 s gives it no time to act
  in the window; a heap that is low at `ready()` then fails only after the install has passed.
  Keep `trial` at 60 or more, and the heap at `ready()` well under the guard (9.2).
- **`nodescale.nv` can refuse a write on trial.** A trial of another pack's application writes its
  own staged records, and a `put()` that would take the room the trial's pass needs raises
  `EIO`, for up to an hour (4.3). An application that lets that `OSError` escape crashes its own
  trial.

### 2.4 The heartbeat

The VM bumps a heartbeat whenever it waits: in `time.sleep()`, an `asyncio` wait, a blocking
read, or at the REPL prompt. The supervisor (`firmware/node/supervisor.c`) checks it
every second:

- **30 s without a beat:** it raises `KeyboardInterrupt` in the VM. An application that it
  unwinds ends `stopped`, and is not restarted by itself (2.5).
- **5 s after that, still none** (stuck inside native code): it reboots the chip, which drops
  the node off the mesh until it rejoins.

The same waits are where the VM picks up gateway writes, CLI commands, BLE windows and pin
interrupts. A loop that computes for a long time without waiting delays all of them, and a
`while True: pass` stops the heartbeat. Yield often (10).

### 2.5 When the application fails

**The supervisor restarts an application that fails.** An application that raises out of
`main.py`, returns from it or stops answering the heartbeat is soft-restarted (2.6) while the core
stays on the mesh: at once the first time, then after 5 s, 10 s, 20 s and so on, doubling to a
cap of 5 minutes, and it never gives up. Ten minutes of running without a failure resets the
interval to the start. A failure while a REPL has the console waits until it is handed back
(Ctrl-X). Only `app stop` keeps a failed or running application down, until `app restart`, an
install or a reboot. `app` at the console shows the next restart and the failures in a row.

**Every failure is reported.** The node counts them in `app.crashCnt`, kept across reboots, and
keeps the last in `app.exc`: the innermost frame's file and line, then the exception
(`/apps/app/sensor.py:42 OSError: [Errno 19] ENODEV`), or `hung`, or `main.py returned`, cut to 63
characters. The full traceback is on the console. `app` shows both, at the console and over the
mesh's `cmd`. When `crashCnt` rises the gateway raises an **App Failure** alarm for the node,
already returned to normal (the application is back, or will be), for an operator to acknowledge;
another failure before then counts as another occurrence of it. Failures while the gateway was
down are counted on the node but not alarmed.

| What fails | What happens | `app` at the console, `app.sta` | Comes back by itself? |
|---|---|---|---|
| An uncaught exception out of `main.py` (a `MemoryError` included) | The traceback is printed on the console; the application ends | `crashed`, `crashed` (7) | **Yes**, by a soft restart after the backoff |
| The GC heap stays low: after a collection, under 8 KB free or no free block of 1 KB, and nothing since showing more, for 60 s (or the backoff, when longer) | The supervisor logs it and soft-restarts the application, which sweeps the heap: the backstop for a leak or a fragmented heap (9.1). `app.exc` is `heap low: <free>, largest block <bytes>` | `running` throughout | **Yes**: the restart is the remedy. A leak that keeps coming back restarts no faster than a crash loop |
| `main.py` returns | The application ends | `exited`, `stopped` (8) | **Yes**, as above: an application that ends has failed |
| The heartbeat stalls for 30 s | The supervisor logs it and raises `KeyboardInterrupt` in the VM, which unwinds `main.py` | `hung`, `crashed` (7) | **Yes**, as above |
| Still no heartbeat 5 s later (stuck in native code) | The supervisor reboots the chip (`VM stuck`): the node drops off the mesh until it rejoins, and `RO` values start again from their init values | after the reboot, `running` | **Yes**, by the reboot: the same application starts again. If it sticks again, the node reboots again, every 35 s or so |
| A processor fault (a bad pointer in native code) | The fault is recorded and the chip resets at once; the next boot names it in `nodescale.sys.reset_cause()`, `app.fault` and `app.faultCnt` | after the reboot, `running` | **Yes**, by the reset. A fault at every start resets at every start |
| An exception in an `on_written` or `on_beacon` callback | Printed and counted in the log; the other callbacks still run | unchanged | Never stopped |
| An exception in a CLI handler | Its text is the command's reply | unchanged | Never stopped |
| An exception in a `Pin.irq()` handler or another scheduled callback | Printed on the console and dropped | unchanged | Never stopped |
| An exception in an `asyncio` task other than the one `asyncio.run()` waits on | asyncio prints it and that task ends; the others go on, and the application looks healthy without it | unchanged | **No**, for that task. Guard a long-lived background task with `try`/`except` that reports what it caught |
| Any of the above in a trial (before `ready()` or in the quiet window after it), no `ready()` in time, or a reset during the trial other than a power loss | The trial fails: the VM restarts on the rollback copy (or no application without one), and the goal is latched failed (2.3) | `app.sta` `failed` (6), `app.err` names why | **Yes**, as the previous version when there is a rollback copy. The new one is not tried again until `app.set` changes |

Notes:

- **The node keeps reporting.** A *feature set* outlives the VM, so between a crash and the
  restart its last values are still reported, and look current. `app.sta` (3.9) says the
  application is down, and the App Failure alarm says it failed.
- **`app stop`** at the console raises the same `KeyboardInterrupt` as the heartbeat, on purpose,
  and leaves the application `stopped`, not restarted. So does `repl` (and Ctrl-C) while it runs,
  until Ctrl-D or `app restart`.
- **Catching the interrupt.** `KeyboardInterrupt` is not an `Exception`, so `except Exception`
  lets it through. A bare `except:` or `except BaseException` catches it and keeps the
  application running; then only the reboot 5 s later ends a stall. A stall inside a callback
  (`on_written`, `on_beacon`, a `Pin` or `nodescale.cli` handler) interrupts that callback alone,
  which is reported as its exception; meanwhile the application and its other callbacks waited
  30 s, so keep callbacks short and hand long work to a task (`ThreadSafeFlag`, as `envsensor`
  does). A swallowed interrupt
  leaves nothing behind: a later exception out of `main.py` is still `crashed`.
- **What restarts it by hand:** `app restart` at the console or, on a dev build, over the mesh's
  `cmd`, Ctrl-D in
  the REPL, a reboot, or an install (a new goal in `app.set`, `app install`).

### 2.6 Soft restart and reboot

A **soft restart** restarts the VM only: `app restart` at the console, Ctrl-D in the REPL,
`nodescale.sys.restart_app()`, `SystemExit` out of `main.py` (`sys.exit()`, `machine.soft_reset()`, as
on MicroPython's other ports; not a failure), an install, a rollback. The node stays on the mesh. A **reboot** resets
the chip: `sys reboot`, a fault, the supervisor's last resort, a core update.

| | Soft restart | Reboot |
|---|---|---|
| Python state: modules, objects, tasks | gone | gone |
| CLI commands, `on_written`, `on_beacon` and `net.on_change` callbacks | released | released |
| `machine` objects: buses, pins, PWM, interrupts | released, pins back to disabled | released |
| BLE scan and advertisement | stopped | stopped |
| LED | back to the network's indication | back to the network's indication |
| Registered *feature sets* and every value in them | **kept**: re-registering returns `"same"`, and the gateway sees no gap | cleared: `RO` values start from their init values; `RW_NV` values are restored at registration |
| Files: the application directory, `/data/<app>/` | kept | kept |
| The mesh link | kept | dropped until it rejoins |

So an application can read its own last state back after a soft restart (`envsensor` reads
`alarms_active` at start), but must not count on `RO` values across a reboot.

**`sys.atexit(handler)`** (API 6): at a soft restart, after `main.py` is stopped and before
anything above is released, the handler runs, with 2 s to put an output in a safe state or close a
file; then it is aborted and the restart goes on. It runs whatever caused the restart, a failure's
included, and an exception in it is printed and logged. There is one handler: a second call
replaces the first (and returns it), so an application with several chains them. It is not run at
a reboot, a processor fault or a power loss, so an output that must be safe through those is a
`nodescale.safe.Output` (1.9), which the core makes safe itself.

```python
import sys
sys.atexit(lambda: out.value(0))        # the soft restart is about to release the pin
```

### 2.7 The network

The network is the core's: chosen over the CLI (`net use`), started before Python runs, and kept
whatever the application does, so the same application runs on Wi-SUN and Thread and never
joins, leaves or configures a mesh. `nodescale.net` reads it (API 8):

- `net.state()`: the link, `"down"`, `"joining"`, `"routing"` or `"up"`, the words `net` prints;
- `net.kind()`: `"wisun"`, `"thread"` or `"none"`;
- `net.registered()`: the gateway has the node's registration and is polling it. It follows the
  link, and lapses when contact with the gateway is lost even while the link is up;
- `net.on_change(callback)`: `callback(state, rejoined)` on a change of the link or the
  registration, or a rejoin. Changes the VM has not yet got to are merged into one call;
- `net.gateway_status([out])` (API 13; API 16 fills `out`): `out`, a list of 2 the application
  keeps, filled with `[word, age_ms]` and returned: the status word the gateway's last
  advertisement carried and the time since it arrived; `None`, `out` untouched, before the first.
  With no `out`, a new tuple `(word, age_ms)`, as before API 16. `out` must be a list: a tuple
  is refused with `TypeError`. The core does not interpret the word; its bits are agreed between
  the application and its gateway, and a word past 2**30 is a long int, a heap allocation at
  each read;
- `net.contact([out])` (API 13; API 16 fills `out`): `out` filled with
  `[advertisement_age_ms, request_age_ms]` and returned, the time since the gateway was last heard
  on each of its two paths, counted from boot until each first is. The paths fail independently,
  and advertisements are routinely lost for minutes deep in a mesh, so a decision about lost
  contact reads both: with `buf = [0, 0]` made once, `min(net.contact(buf))` is the time since the
  gateway was heard at all.

  Both fill a list the application keeps rather than return a new tuple (API 13 did), so a loop
  that reads them every tick allocates nothing (9.4); the list holds the latest answer, so copy
  what must outlast the next call. Each age is held at 2**30 - 1 ms (12.4 days), a small int.

An application needs none of this to report: the core answers the gateway's polls from the data
model whenever they come. It is for behaviour that should follow the network: `envsensor` takes a
fresh reading once it is registered again, so the gateway's first poll after an outage is not
answered with a reading from before it ([EnvSensor.md 2.4](EnvSensor.md#24-the-network)).

```python
from nodescale import net

def network(state, rejoined):
    if net.registered():
        wake.set()   # sample now: the gateway is polling again

net.on_change(network)
```

## 3. The data model from the application's side

### 3.1 *Feature sets*

Everything a node reports and everything the gateway sets lives in *feature sets* defined in
`shared/`: `shared/features_core.py` for the framework's, `shared/features_<pack>.py` for a
pack's. Each *feature set* has a permanent integer key, unique within the core and its pack;
each property a permanent key, a type and an access. `shared/feature_allocation.lock.yaml`
records every key ever handed out. The gateway decodes every node with the same files, reading a
node's keys in its pack's namespace beside the core's, which is why a property not in `shared/`
cannot be sent.

The model in depth is [TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.3 to 5.5.

### 3.2 The generated modules

An application names a *feature set* by its generated module, `nodescale_features.<name>`, and a
property by its constant:

```python
from nodescale_features import envsns
dm.set(envsns, envsns.AIR_TEMP, 21.5)
if dm.get(envsns, envsns.ALARMS_ACTIVE) & (1 << envsns.ENVSNS_ALM_TEMP_HIGH): ...
```

Each module holds:

| Name | What it is |
|---|---|
| `NAME` | the *feature set*'s name, `"envsns"` |
| `KEY` | its feature key, `64` |
| `SCHEMA` | the blob `dm.register()` builds the *feature set* from; `None` for a core *feature set* only the core can build (`node`) |
| one constant per property | its key: `AIR_TEMP = const(1)` |
| its enums and alarm IDs | `ENVSNS_ALM_TEMP_HIGH = const(0)`, `ALARM_STATE_ALARM = const(1)` |
| its constants | `TAG_MAX_TAGS = const(8)` in `tagctl` |

Committed modules exist for every *feature set* of the required packs (core and demo):
`node`, `pwr`, `thrdnet`, `app`, `tagctl`, `envsns` and `blesns`. Of these an application
registers its own (`envsns`, `tagctl`, `blesns`) and may take over `pwr`; the others are the core's, and their modules
serve to read their keys (3.9). Another pack's modules are not
committed: `bundle.py` generates them from `shared/` into the bundle. The committed ones are
regenerated after any edit in `shared/`, from the repository root:

```bash
python3 shared/features_desc.py --generate-mpy --output-dir firmware/python/gen/nodescale_features
```

`gateway/gateway-server/tests/unit/mesh/test_feature_runtime_sets.py` fails if the committed
modules are stale. Never edit them by hand. A bundle carries the ones its code imports
(`bundle.py` finds them by scanning for `from nodescale_features import ...`), and refuses one of
another pack than its `app.json` names.

### 3.3 What an application may write

| Access | Who writes it | From Python |
|---|---|---|
| `READ` (RO) | the node | `dm.set()` |
| `RW` | the gateway: a command | `dm.set()` only to reset it once acted on (API 13; on 12 it raises `ValueError`) |
| `RW_NV` | the gateway; the core persists it | read only; `dm.set()` raises `ValueError`; `dm.validate()` may refuse a write to a group (API 15, 3.4) |

The rule is the gateway's contract: firmware never writes the gateway's configuration, `RW_NV`
(the "twin wins"). An application holds configuration the gateway gave it, and reports what it
measured. An `RW` property is a command, and an application may reset one it has finished with
(one that starts a one-off action, a self-test say, is cleared once the action has run), so the gateway
and the web read the command as done. The gateway sends an `RW` write once and never re-sends it
(it expects the node to reset it), so reset only the value acted on, compared and cleared in one
`with dm.batch():` block, where no gateway write can land between the two. It writes only *feature sets*
it owns: a core *feature set* raises `ValueError` (`pwr` can be taken over, 3.9). It reads any,
the core's `node` included (`commissioned`, `lat`, `lon`).

Write related values in one `with dm.batch():` block, so a poll never sees them half-updated. Keep
the block short and never wait inside it: a poll that arrives meanwhile is answered busy and
retried.

### 3.4 Gateway writes

When the gateway writes any property of a *feature set*, the core commits it (to NV for
`RW_NV`) and then calls the *feature set*'s `on_written` callback in the VM. Two rules:

- **Idempotent.** The gateway re-sends a desired value on every poll until the node reports it
  back, so the callback runs again for values it already has. Make it re-read the
  *feature set* and converge, never count or toggle.
- **Short.** It runs between the application's own code. To make a task act on it, set an
  `asyncio.ThreadSafeFlag` the task waits on. An `asyncio.Event` set from a callback takes effect
  only when asyncio's current wait times out, which looks like a write ignored for a whole sample
  interval.

```python
wake = asyncio.ThreadSafeFlag()
dm.on_written(envsns, lambda s: wake.set())

async def run():
    while True:
        await sample()
        try:
            await asyncio.wait_for(wake.wait(), interval())
        except asyncio.TimeoutError:
            pass
```

`alarms_ack` is applied by the core before the callback runs; the application never handles it.

**Writes the application approves first** (API 15). Some `RW_NV` values mean something only
together: an alarm band is a low and a high threshold, and a write that moves one alone past
the other leaves a band that no reading can be inside. `dm.validate()` makes such a group
whole or nothing. A gateway write that touches the group is held aside; the core calls the
callback with two `dict`s of the whole group by property key, the values the group would have
and the values it has, and applies the write only when the callback returns `None`:

```python
def check_band(candidate, current):
    if candidate[envsns.TEMP_LOW] >= candidate[envsns.TEMP_HIGH]:
        return 1          # refused: an empty band; 1 to 239 are the application's codes
    return None           # accepted: the whole group applies, then on_written runs

with dm.batch():
    dm.register(envsns)
    dm.validate(envsns, check_band, (envsns.TEMP_LOW, envsns.TEMP_HIGH))
```

- **Register and validate in one `with dm.batch():`.** A write that lands between them applies
  unchecked; inside the batch a poll is answered busy and retried.
- **A refusal keeps the old values** and is reported: the core logs it with the code, and
  `app.wrRefused` carries the *feature set*'s key, the code and a sequence number for the
  gateway. The gateway re-sends its desired value every poll; the same values are refused again
  without asking, and different ones are asked about. A refusal is forgotten once the group
  accepts a write or is validated again.
- **After a soft restart** writes to a group are refused `dm.REFUSED_NO_APP` until the
  application registers the *feature set* again; `dm.register()` then drops any group the
  application does not validate again in the same batch, so a version that no longer guards it
  gets plain writes.
- **The core's own refusals:** `dm.REFUSED_ERROR` (253) when the callback raises or returns
  anything but `None` or 1 to 239, remembered like the application's; `dm.REFUSED_BUSY` (254)
  when it has not answered after 2 s, and `dm.REFUSED_NO_APP` (255) when no application has
  validated the group since it started. Those two are not remembered: the next poll asks again.
- **Short, like `on_written`:** no waiting, no `dm.set()` or `dm.batch()` inside it.
- Writes outside every group apply at once, in the same poll. A write that leaves the group as it
  is applies without asking. A group is up to 16 `RW_NV` scalars of one *feature set*, and a node
  holds up to 4 groups.

### 3.5 Alarms

A *feature set* with alarms carries the standard quartet: `alarm` (the overall state),
`alarms_active`, `alarms_rtn` (returned to normal, awaiting acknowledgement) and `alarms_ack`
(the gateway's acknowledgement). The application decides only whether each alarm is active:

```python
dm.alarm_set(envsns, envsns.ENVSNS_ALM_TEMP_HIGH, True)    # or False
```

The core keeps the rest: an alarm that clears moves to `alarms_rtn`, one that rises again leaves
it, `alarm` follows (`ALARM` if any is active, else `RETURNED_TO_NORMAL` if any is in `rtn`, else
`NO_ALARM`), and the gateway's `alarms_ack` clears its bits from `rtn`. Call it on a change, inside
the same `dm.batch()` as the readings that caused it. Alarm IDs are bit positions, 0 to 63, from
the *feature set*'s alarm enum. The gateway keys an alarm by node, *feature set* and ID, so two
*feature sets* on one node may both use bit 0.

### 3.6 How an application's *feature sets* reach a node

An application defines its own *feature sets*, one or more, in one of two places:

- **Declared in the application**, `sets/<name>.json`, the way for an application whose sets no
  gateway compiles in. Adding a property is a change to the application alone: no change to
  `shared/`, no core release and no gateway release, since the gateway learns the set when the
  bundle is uploaded to it. The format is `shared/spec/set_v1.py`:

  ```json
  {"key": 80,
   "description": "Readings from the climate board",
   "props": {
     "1": {"name": "air_temp", "type": "float", "access": "read", "change": "deadband_1_0"},
     "4": {"name": "sample_interval", "type": "uint16", "access": "rw_nv", "init": 10}}}
  ```

  The file's name is the set's. Its key is in `[32, 0xEF]`, unique among the application's sets
  and its pack's; its name may be no other pack's. Each property has a key (1 to 255, its wire
  identity, never reused), a `name`, a `type` (`bool`, `uint8` to `uint64`, `int32`, `int64`,
  `float`, the three arrays, `byte_string`, `text`), an `access` (`read`, `write`, `rw`, `rw_nv`,
  `read_vol`), and optionally `change` (`exact`, `deadband_default`, `deadband_1_0`), `count` (an
  array's elements, a text's bytes), `count_prop`, `init` and `description`. `bundle.py`
  writes the module from it (step 2) and leaves the declaration out of the bundle.
- **In its pack's fragment**, for a pack the gateway compiles in (the demo pack's `envsns`).

From there to a node that reports them:

1. **The fragment.** The pack's `shared/features_<pack>.py` defines each *feature set*
   (`FeatureSet(name=..., key=..., properties=[...])`), its enums and alarm IDs, and its roles
   (`Role(name=..., features=[...])`), which are the gateway's. `shared/features_desc.py`
   assembles the model from the framework's fragments (core and demo) and each pack fragment
   registered with `features_desc.register_fragment()`, which the pack's gateway package does
   when it is imported (`packages/<pack>/__init__.py`). The key comes from the
   pack's range in `shared/feature_allocation.lock.yaml`, in `[32, 0xEF]`; it need only be
   unique within the core and the pack. A new *feature set* takes no enable-mask position.
2. **The generated module.** `nodescale_features/<name>.py`, carrying the *feature set*'s `SCHEMA`
   (3.2): committed for the core and demo packs, generated into the bundle for any other, and for
   a declared set written from its declaration.
3. **The bundle.** `bundle.py` carries the modules the application imports, under
   `lib/nodescale_features/` (6), and the pack and core sets its `app.json` names, in the header (with no pack named, the
   application's own name).
4. **The start.** Before `main.py` runs, the core sets the node up for the application's pack
   (`app.pack`), enables the core sets it needs, and, if the last application was of another
   pack, drops that pack's *feature sets*: a key may mean another set in another pack.
5. **Registration.** At every start, `dm.register(<module>)` hands the schema to the core, which
   checks it, builds the *feature set* in its 8 KB data-model pool (up to 8 registered
   *feature sets*), and restores its `RW_NV` values from NV
   ([TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.3).
6. **Reporting.** A registered *feature set* is reported at once: it takes no bit in the node's
   feature mask, which names only the core's own sets. `node.featSets` names the *feature sets*
   present. The gateway decodes it with the pack's fragment when its image compiles the pack
   in, and otherwise with the set's `SCHEMA` from the bundle the node runs, which it learned
   when the bundle was uploaded to it (7.3).

**The core need not know the *feature set*.** The schema blob is its identity: the core refuses
only a compiled set's key (`pwr` can be taken over, 3.9), a name another present *feature set*
holds, and an `RW_NV` property beyond the NV layout (`check_identity()` in
`firmware/core/data_model.c`; `dm.register()` raises `ValueError` saying which). So a new
property, a new *feature set*, a new role or a new pack needs no core release: edit the fragment,
regenerate (3.7), update the application, and ship a gateway image to gateways and then the
bundle to nodes. On an update the core builds the new layout from the schema (`dm.register()`
returns `"updated"` and keeps the values whose key, type and length are unchanged).

**Saved values belong to the pack.** The `RW_NV` values of registered *feature sets* are kept for
the pack installed last. An application of another pack on trial neither reads nor writes them;
once it passes, the old pack's are deleted and its own committed. A rollback finds the old pack's
values intact.

### 3.7 Rules for changing a *feature set*

1. **Keys are permanent.** Never move a key (change its name or owner) and never reuse a retired
   one. A feature key is unique within the core and its pack; two packs may use one key, but no
   pack may take a key in the core's range, and *feature set* names are unique across every
   pack. Mask positions belong to the core's sets (and to the pack sets that already hold
   one); a new *feature set* takes none.
2. **Removing a property is a tombstone.** Add its key to `retired_keys` on the `FeatureSet`
   (for example `retired_keys={5: "heater_en"}`) and to `retired_properties` in the lock. `validate()`
   in `shared/feature_encoder.py` refuses a new property on a retired key, because a deployed
   node can still send it.
3. **Regenerate, never hand-edit.** From the repository root, the `--generate-mpy`
   command in 3.2. The images regenerate their own `features.{h,c}`, and the generator refuses
   a model whose fget reply could pass 1024 bytes. Each lock's `property_inventory` regenerates
   from `gateway/gateway-server` with
   `UPDATE_ALLOCATION_LOCK=1 uv run pytest tests/unit/architecture/test_allocation_lock.py`;
   review the diff and commit it. The command refuses while a recorded key means something new.
4. **Check**, from `gateway/gateway-server`: `uv run pytest`. Its unit run includes the
   allocation-lock check, `tests/unit/architecture/test_allocation_lock.py`, which compares the
   core's lock and each lock under `packs/` with the fragments and fails, with the lines to
   change, on a key that moved or changed owner, a retired key in use, a tombstone missing from
   either side, a mask position that moved, or an inventory out of date.
5. **A deadband** is one of the existing modes (`EXACT`, `DEADBAND_DEFAULT` 0.1, `DEADBAND_1_0`
   1.0). A new width needs a new mode in `shared/feature_encoder.py` and a case in
   `firmware/core/data_model.c`: a core release.
6. **An NV property must fit the NV layout**: feature key at most `0xEF` (4.2).
7. **An alarm bit change** needs the gateway's alarm catalog
   (`gateway/gateway-server/src/core/alarms/catalog.py`, whose completeness check fails on
   drift), and a label and severity for the bit in the set's spec: the application's
   `spec.json` (6.1) and, for a set the gateway compiles in, its fragment's spec under
   `shared/spec/sets/`. A property change needs its label there too. `git grep` the property
   name under `gateway/` for the rest: the mock
   node, scenarios, web cards, the golden corpus.

### 3.8 What the gateway and web side need

An application on its own is a node the gateway polls but shows only generically. For a new
kind of device, the pack also needs, each through the framework's contracts:

- **A role** in the fragment (`Role(name=..., features=[...])`): the discriminator the gateway
  classifies the node by (`gateway/gateway-server/src/core/devices/rules/device_classification.py`).
  The node knows no roles: its application is its role.
- **A `PackRegistration`** in the product's composition root (as `demo_registration()` in
  `src/composition/demo.py`): its view-model variant, routes, alarm types,
  and its multicast update role.
- **A device kind** in the product's web registry (as
  `packs/demo/web/src/app/device-registry.ts`), and its pages and cards.
- **A mock node** (`gateway/gateway-server/src/simulation/mock/nodes/`) if the product demos
  without hardware: it is also the executable reference for what the gateway expects.

### 3.9 The core's own *feature sets*

Four *feature sets* are compiled into the core and filled by it, not by the application
(`node`, `pwr` and `app` in every core build, and `thrdnet` unless the build leaves it out
with `NODESCALE_OPTIONAL_SETS`, `firmware/cmake/optional_sets.cmake`; their definitions are in
`shared/features_core.py`). They are present without registering, so an application may read
any of them with `dm.get()`, using its generated module for the keys. It may not write them:
`dm.set()` and `dm.alarm_set()` on a core *feature set* raise `ValueError` ("the core owns ..."),
and `dm.register()` refuses them, except `pwr` with `take_over=True`.

| *Feature set* | Key | Reported when | What the core reports in it |
|---|---|---|---|
| `node` | 1 | always (always on) | the node itself: uptime, temperature, the LEDs, the core's and the coprocessor's firmware versions and their update goals and progress, the clock's sync, location, its alarm quartet, `featureMask` and `featSets` |
| `pwr` | 6 | always (always on) | power and battery, generically: charging, full, a fault, not measured. On a node that measures no battery, such as a USB-powered one, the core reports `batSoc` as `PWR_BATSOC_NOT_MEASURED` (0xFF) and the gateway shows no battery. The heater properties (keys 15, 16 and 18 to 22) are retired: they stay on the wire for deployed nodes, and the core fills none of them |
| `thrdnet` | 12 | on a Thread node whose image compiles it (an optional set): the core enables it whatever the stored mask (`net_core_sets()` in `firmware/node/net_core.c`); the `thread_envnode` role names it too | on Thread, the node's RLOC16, extended address and role, and its uplink toward the border router (parent or next hop, path cost, average RSSI, link margin), from the Thread stack's link state ([TheoryOfOps.md](../../docs/TheoryOfOps.md) 7.2). The gateway draws the mesh from it |
| `app` | 13 | always: the core enables it whatever the stored mask (`app_init.c`) | the application bundle: `cur` running, `set` the gateway's goal (its one `RW_NV` property), `sta` and `err` (2.3, 2.5), `pct`, `hash`, `fsFmt`, `faultCnt` and `fault`, `crashCnt` and `exc` (2.5), `dev` and `wrongNet` (2.1) |

**Taking over `pwr`.** `dm.register(pwr, take_over=True)` returns `"taken"` and hands `pwr` to
an application that measures the node's power itself; from then the core writes none of it.
The schema must match the core's property for property (build both from one data model). It is
the only core *feature set* an application may take over.

The application does nothing for `node`, `thrdnet` or `app`: they are the same under every
application, and report whether an application runs or not.

## 4. Persistence

### 4.1 Where state can live

| State | Where | Survives |
|---|---|---|
| Configuration the gateway gives | `RW_NV` properties | soft restart, reboot, reinstall, core update, format. Restored when the *feature set* registers |
| What the node measured, its current alarms | `RO` properties | soft restart only |
| Data the node writes for itself (calibration, learned state, logs) | files in `/data/<app>/` | soft restart, reboot, reinstall, rollback, core update. Lost on a format |
| Data shipped with the code (tables, defaults) | small files in the bundle, read with `open()` from `os.getcwd() + ".files/"`; never a large one, such as another board's firmware image (6.2) | replaced by each install, restored by a rollback |
| Small values that must outlive a format (a calibration, a counter) | `nodescale.nv` keys 0 to 255, up to 254 bytes each (4.3) | soft restart, reboot, reinstall of the same pack, rollback, core update, format. Deleted when another pack's application is installed |

The installer creates `/data/<app>/`, and no install or rollback touches it. A format (a file
system that does not mount, a core that took its room, `fs format`) loses it, so keep only what
the node can rebuild or the gateway can resend there.

### 4.2 The NV layout

The core uses the **extended** NV layout (`NV_LAYOUTS` in `shared/feature_encoder.py`;
[TheoryOfOps.md](../../docs/TheoryOfOps.md) 6.4): an `RW_NV` property persists in
NVM3 at key `(feature_key << 8) | prop_key`, feature keys up to `0xEF` are allowed, and the core's
own records start at `0xF000`. `envsns` (key 64) therefore lands at `0x4004` to `0x400A`. On a
Thread build every such key stays below OpenThread's NVM3 settings at `0x20000`, so no property
can overwrite the node's Thread credentials. A record of another size than the property's
belongs to another schema and is not restored.

### 4.3 `nodescale.nv`

`nodescale.nv` (`API_VERSION` 7) gives the application 256 keys of its own, `0` to `255`, at NVM3
keys `0xF800` to `0xF8FF`. A key holds 1 to 254 bytes; pack numbers with `struct`:

```python
import struct
from nodescale import nv

CAL = 0
raw = nv.get(CAL)                       # bytes, or None
offset, gain = struct.unpack("<ff", raw) if raw else (0.0, 1.0)
...
nv.put(CAL, struct.pack("<ff", offset, gain))
```

`nv.delete(key)` forgets a key and `nv.keys()` lists those holding a value. A `put()` is in flash
when it returns.

- **Flash wears.** The core's own records (the network's name and credentials among them) share
  the 40 KB. A `put()` of the value a key already holds writes nothing, so writing on every pass
  is harmless when the value rarely changes; a value that changes every pass should go to flash
  at most once a minute or so, on average. A counter of events is better kept in RAM and written
  on a timer.
- **The node has one write budget, shared by every pack's application.** The core counts what
  `put()` and `delete()` write to flash: a record's bytes rounded up to 4, plus 8 for its header; 8 for a `delete()`, and nothing for an
  unchanged `put()` or the `delete()` of a key with no record. The budget refills at 900 B an hour
  and holds up to 8 KB, the start-up burst, which is what keeps the store's pages for 20 years at
  a store kept full. An 8-byte record once a minute is 960 B an hour, just over it; a 254-byte
  record fits once every 18 minutes. An application that saves a small record hourly and a few
  latched events writes a few hundred bytes an hour at most. Past the budget, `put()` and `delete()` raise `EIO`, as a full store
  does; the log line says which, and `app.nvBudgetRefused` counts the budget's refusals for the
  gateway. A reset keeps what is left of the budget, with no refill for the time across it, so
  restarting does not refill it; only power-on starts it full.
- **The keys are the pack's,** like `RW_NV` properties (3.6): another pack's application may give
  a key another meaning. An application of another pack, on its trial after an install, starts
  with an empty store and reads and writes it from its first second as usual; the core keeps
  those records apart until the trial passes, then deletes the old pack's and makes the trial's
  the keys' records. A trial that fails drops them, so a rollback finds the old records as they
  were. Such a trial keeps about 1 KB of NVM3 free for its pass to move its records in: a
  `put()` that would take it raises `EIO`, as a full store does. A rewrite no larger than the
  record it replaces, or a record written back after its `delete()`, never takes it, unless the
  core's own records grew meanwhile. An upgrade of the same pack's application reads and writes them on trial as usual, and a
  rollback does not undo what it wrote: keep a record's format readable by the version before.
  A safe hold reads its pack's records, those of a pass not yet moved in among them; a hold of
  another pack sees none, and its `put()` and `delete()` raise `EACCES`.
- **A `put()` can fail, so handle `EIO`.** A full store or a write past the budget (above) raises
  it at any time, from `delete()` too, and on another pack's trial a `put()` that would grow the
  records into the trial's reserve raises it (above). Keep the
  value in RAM, carry on, and write it again on the next pass: a write that failed stored
  nothing, so the next `put()` of the same value is not skipped. A value that must not be lost
  when the write fails (a safety latch, a calibration) is written where the application decides
  something, so that a failure there is a choice, not an uncaught exception. Mind which task a `put()` runs in: an `EIO` out of a background task ends that task
  alone (2.5). An application that writes a latch in its control task, say, stops controlling
  on a full store while it looks alive. Write every record through one function like `save()`
  below, and let each record's owner carry on from RAM and write it again: a latch or a
  calibration's fallback once a minute, an hourly gauge at the next hour. A refused write is tried no more often than that: each try spends nothing, but the
  core logs the first refusal and then one line a minute with the count.

```python
import errno
from nodescale import nv

def save(key, value):
    """True when value is in flash; False when the store refused it."""
    try:
        nv.put(key, value)
        return True
    except OSError as e:
        if e.args[0] != errno.EIO:
            raise
        return False          # the caller keeps value and tries again on its next pass
```

The caller logs a refusal once an episode, when `save()` first returns `False` after a `True`,
not at every pass (9.5).

## 5. `app.json`

```json
{
  "name": "envsensor",
  "version": "0.1.0",
  "api": 18,
  "pack": "demo",
  "core": [],
  "networks": ["wisun", "thread"],
  "lib": ["sht4x.py"],
  "trial": 60
}
```

| Field | Read by | Meaning |
|---|---|---|
| `name` | `bundle.py`, `install_app.py` | Must equal the directory name. `[a-z0-9_]`, 1 to 23 characters (`bundle.py` refuses any other length at build), no `-` (the bundle's file name splits at its first `-`) |
| `version` | `bundle.py` (`--version` overrides it), `install_app.py` | `[0-9A-Za-z.+-]`, 1 to 15 characters; `bundle.py` refuses any other length at build. Goes into `<app>-<version>.fpk` and `<app>@<version>` |
| `api` | `bundle.py`; the core at install and every VM start | The lowest `nodescale.API_VERSION` the application needs (1.5). A core with a lower one refuses the bundle (`incompatible`) |
| `lib` | `bundle.py`, `install_app.py` | Files from `firmware/python/lib/` to carry, as `lib/<name>` in the bundle (on `sys.path`), or in `/lib` for a development install |
| `trial` | `bundle.py` | Seconds to call `ready()` after an install, 5 to 600. Absent: 60 |
| `pack` | `bundle.py`; the core at every VM start, from the bundle, or from `/apps/dev/app.json` | The application's pack, `[a-z0-9_]`, 1 to 23 characters: the namespace of its *feature set* keys (3.6). It imports only the core's *feature sets* and its pack's. Absent from `app.json`: `bundle.py` uses the application's name, so each application's data is its own; `"pack": null` builds a bundle with none. Absent from a bundle or from `/apps/dev/app.json`: none, so a hand-placed application names its pack to match its bundle |
| `core` | `bundle.py`; the core at install and every VM start | The core's *feature sets* it needs enabled, up to 8 names; the core enables them while it runs, and refuses a bundle naming one it does not have (`incompatible`). Absent: none |
| `networks` | `bundle.py`; the core at every VM start, from the bundle's copy of `app.json` or from `/apps/dev/app.json` | The meshes the application supports, `wisun` and `thread`. A node on another runs it anyway, logs it and reports `app.wrongNet` (2.1); a node on no network is not checked. Absent: not checked |

`envsensor`'s `app.json` has no `trial`.

## 6. Bundles

A bundle is one file, `<app>-<version>.fpk`, holding everything the application runs with, so a
rollback restores code and libraries that belong together. The format is
`firmware/core/ota/bundle.h`:

```text
0        "FPK1"
4        header length H, 32-bit little-endian
8        CBOR header: app, version, api, mpy, trial, files [[path, length], ...]
8 + H    the files' bodies, in order
N - 32   SHA-256 over everything before it
```

Build one with `firmware/python/tools/bundle.py`:

```bash
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps            # bytecode, version from app.json
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps --source   # .py source
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps --version 0.2.0-test --out /tmp
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps --substitute sht4x.py=sht4x_sim.py
python3 firmware/python/tools/bundle.py show envsensor-0.1.0.fpk                           # verify and list
```

`bundle.py` compiles with PyPI's `mpy-cross` when the Python running it has the pinned version
(`firmware/python/tools/requirements.txt`), so a bundle builds with no C compiler:
`uv run --no-project --with-requirements firmware/python/tools/requirements.txt python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps`.
Otherwise it builds the vendored MicroPython's `mpy-cross` with `make` on first use. Both give
the same bytes (`firmware/python/tests/test_mpy_cross_parity.py`); `NODESCALE_MPY_CROSS=pypi` or
`=vendored` picks one.

- **What goes in:** every file under `apps/<app>/` but dot files, `app.json` included (the node
  reads its `networks`); the `lib`
  files as `lib/<name>`; the `nodescale_features` modules the code imports, as
  `lib/nodescale_features/`. `--substitute LIB=REPLACEMENT` carries `lib/REPLACEMENT` under `LIB`'s
  name (a simulated driver, 8.3).
- **Bytecode by default.** `.py` files are compiled with the vendored `mpy-cross`
  (for the main SoC's MicroPython arch, `-march=armv7emsp` on the reference node; built on first
  use). `main.py` must stay a file, so its code becomes
  `app_main.mpy` and `main.py` is `import app_main`. Bytecode loads with little RAM; source
  compiles on the node at every import, which costs heap. Use `--source` to read or edit the
  code on a node. Bytecode ties the bundle to the core's MicroPython `.mpy` version, recorded in
  the header's `mpy`; a core with another refuses it.
- **Native code** (`@micropython.native`, `@micropython.viper`, native modules) needs a bytecode
  bundle, and has costs of its own (1.8).
- **Limits:** 64 files (an older core takes 32), paths of `[A-Za-z0-9_.-]` segments
  up to 47 characters (no `.` or `..`), a 4 KB header, `main.py` required, `bundle.json` reserved
  (the installer writes it). The code (`.py`, `.mpy`, `app.json`, with a few bytes per file for
  the ROMFS records) goes in the image slot (640 KB, in 8 KB pages, beside the application it
  replaces, kept as the rollback copy, and what the slot stages). Other files go in LittleFS
  (344 KB, shared by the application's and the rollback copy's files and `/data`), and none of
  them is a `.bin` over 8 KB. What each costs, and how large an application may grow, is 6.2.
  `envsensor` is about 6 KB as bytecode; an image of 100 KB takes 13 of the slot's
  pages.
- **Signature.** The SHA-256 guards integrity; a signature of it by the site key (the header's
  `sig`, `bundle.py build --sign <key>`) guards origin, and a secure build installs only a bundle
  its site key signed ([FirmwareUpdate.md](../../docs/FirmwareUpdate.md) §4.2).
- **The gateway checks** what it can without running it (that it is a bundle, its hash, its
  sizes, its name and version) when it is uploaded
  (`gateway/gateway-server/src/core/firmware/rules/bundle_rules.py`). The `api` and `mpy` are
  the node's to judge.

### 6.1 Display hints: `spec.json`

The node reads a *feature set*'s shape from its `SCHEMA` and nothing else. How a person sees it,
on the gateway's console, comes from `spec.json` beside `main.py`, which `bundle.py` checks and
compiles into the bundle's `spec.cbor`. Hints are keyed by property key, not name, so they bind
to what goes on the wire. `packs/demo/apps/envsensor/spec.json` is a complete one:

```json
{"v": 1,
 "sets": {"envsns": {
   "label": "Environment",
   "alarms": {"state": 20, "active": 21, "rtn": 22, "ack": 23,
              "bits": {"0": {"label": "Temperature high", "severity": "warning"}}},
   "props": {
     "1": {"label": "Air temperature", "unit": "°C", "decimals": 1, "min": -40, "max": 125,
           "kind": "measurement"},
     "4": {"label": "Sample interval", "unit": "s", "min": 1, "max": 3600, "kind": "setting",
           "writable": true}}}}}
```

| Field | Meaning |
|---|---|
| `label`, `help` | The set's or property's name and a sentence about it |
| `unit`, `decimals`, `min`, `max` | How a number is shown, and the range an operator may enter |
| `enum` | A label for each value, `{"0": "Off", "1": "On"}` |
| `kind` | `measurement`, `setting`, `state`, `alarm_state`, `alarm_bits`, `alarm_ack`, `counter`, `diagnostic` or `command`; or `mac48`, a MAC address in a `uint64`'s (or `uint64_array` element's) low six bytes, which the gateway shows as `aa:bb:cc:dd:ee:ff` |
| `writable` | Whether an operator may write it. Only narrows the `SCHEMA`'s write flag: `true` on a read-only property fails the build |
| `alarms` | Which properties are the set's alarm state, active and returned-to-normal bits and acknowledge, and a label and severity (`info`, `warning`, `critical`) per bit |

A *feature set* the gateway learned from a bundle raises its alarms from the `alarms` block
alone, with no gateway release: each bit set in the `active` property raises an alarm under its
label and severity (an undescribed bit raises as "<set label> alarm <bit>", a warning), each bit
in `rtn` returns it to normal, and an operator's acknowledgement writes the bit to the `ack`
property, whatever the set calls it. A set whose block names no `ack` takes no acknowledgement
from the gateway, and a set whose block names no `active` raises no alarms. A learned set never
takes a compiled set's name: on a name both use, the compiled set and its alarm code win.

The build fails, naming the place, on a field it does not know, a set the bundle does not carry,
or a property key the set does not have. The format is `shared/spec/spec_v1.py`, one module for
`bundle.py` and the gateway, with golden vectors in `shared/spec/vectors/`.

### 6.2 What a bundle costs in flash

Every install keeps the application it replaces as the rollback copy, so a bundle is paid for
twice: its code in the image slot, and its other files in LittleFS, once in the running
bundle's files and once in the rollback copy's.

- **Large data never rides in a bundle.** `bundle.py` refuses a `.bin` over 8 KB in an
  application directory. A board's firmware image is uploaded to the gateway on its own and
  fetched into the image slot when it is needed, never kept in LittleFS
  ([FirmwareUpdate.md](../../docs/FirmwareUpdate.md) 9): the gateway keeps it as a
  firmware-library kind a pack registers, which the library stores and serves by name and never
  rolls out. Data the gateway pushes
  into `/data/<app>/` without a release is not built yet (12).
- **LittleFS counts in 8 KB blocks, and it has 43.** A file over 1,022 bytes takes whole blocks
  of its own (8,193 bytes takes two; 55 KB takes seven). A file of up to 1,022 bytes is kept in
  its directory's metadata instead, but that holds only about 4 KB of such files before it splits
  into two more blocks, and each directory takes two blocks of its own. Small files are not free:
  carry few data files, and fewer, larger ones rather than many small ones. Code is not counted
  here: it is in the image slot.
- **Code is counted in 8 KB pages of the slot's 80.** The larger of the new image and the old,
  plus the old one kept as the copy, plus the bundle as the slot stages it, must fit.
  With a predecessor of the same size that is twice the image plus the staged bundle. A large
  application's image of 13 pages (99,754 B) stages as a bundle of 14, and such an image may grow
  to 26 pages before an install is refused;
  `bundle.py` fails the build of a bundle past the limit and says why
  (`firmware/python/tests/test_bundle_slot.py`).
- **An install writes before it deletes.** It writes the new bundle's files while the running
  application's and the old rollback copy's are still there; when LittleFS runs out of room and
  the old copy's files would make it, it drops that copy and tries once more, else it leaves
  everything as it was and refuses the install. The application that ran becomes the new
  rollback copy either way. So the file system holds two applications' files at rest, and an
  install wants room for a third's.

## 7. Deploying

### 7.1 On a board, over USB, for development

```bash
cd firmware/python/bench
python3 install_app.py envsensor --apps ../../../packs/demo/apps --port PORT [--substitute sht4x.py=sht4x_sim.py]
```

It copies the application's top-level `*.py` files and its `app.json` to `/apps/dev` (the core
reads its `pack`, `core` and `networks` there), its `lib` files to `/lib`, and the generated `nodescale_features`
package to `/lib/nodescale_features` (with its own pack's modules, generated if they are not
committed), then runs `app restart`. This is not a bundle install:

- no bundle, no trial, no `bundle.json` CRC check, no `app.cur`; `app` says `running /apps/dev`
  (or `/apps/dev too` beside a bundle), and `app.dev` tells the gateway;
- only top-level `.py` files, as source: no subdirectories, no data files, no `.mpy`, no
  compilation, so no native code (1.8);
- `/apps/dev` shadows an installed bundle's modules (2.1). Remove it before testing a bundle on
  the same board: `python3 -m mpremote connect PORT fs rm -r :/apps/dev`, then `app restart`.

### 7.2 A bundle, from the console

`app install <app> <version>` downloads the bundle from the gateway's TFTP root in the first form
the gateway has, as a goal does: as a delta from the bundle that runs, in transit (`.fpz`), signed
(`<app>-<version>.sfpk`, the form a gateway signed), or as uploaded (`.fpk`, never on a secure
build, which stops at the signed form). It installs it as a
gateway goal would, outside the goal: a failure is not latched. `app install`
with no arguments installs the bundle already staged in the slot.

### 7.3 A bundle, from the gateway

The node's `app` *feature set* (key 13, 3.9) carries the goal and the report:

- Upload the `.fpk` to the gateway's firmware library: the reference web app's Firmware pages,
  `nodescale app deploy <bundle> --gateway <URL> --user <owner>` from the SDK, or
  `POST /api/v1/firmware/upload` (`src/api/routers/firmware_upload_routes.py`). `app deploy --rollout
  <node>,...` also starts the rollout below.
- Roll it out as the `app` target (`firmwareTargets: {"app": "<app>@<version>"}`): the gateway
  writes `app.set = "<app>@<version>"`, and the node downloads, checks, installs and trials it by
  itself, after any firmware goal.
- Watch `app.sta` (downloading, verifying, installing, trial, active, failed, ...), `app.err`,
  `app.pct`, `app.cur` and `app.hash`. The enums are in `shared/features_core.py`, and
  [FirmwareUpdate.md](../../docs/FirmwareUpdate.md) 4.4 has the whole table.

### 7.4 A bundle, by multicast

A bundle can be broadcast to many nodes at once as target 3 of the multicast update
([MulticastUpdate.md](../../docs/MulticastUpdate.md)): the gateway writes
`app.set = "-<app>@<version>"` to enroll each node, the broadcast stages the bundle in the slot
(`app.sta` `staged`), and the apply writes the plain goal, which installs it with no download.
The reference web app's Firmware pages drive it.

## 8. Development workflow

### 8.1 The console

The node's USB console (`/dev/serial/by-id/usb-Firia_WP2_*-if00` on the reference node) opens on
the core's CLI, `node> `. The commands an application developer uses most:

| Command | What it does |
|---|---|
| `app` | the application's state, directory, version, soft restarts, the last install's outcome, the rollback copy (`previous`), the file system, the application's place in the image slot |
| `app restart`, `app stop` | soft restart; stop (`KeyboardInterrupt`) |
| `app install [<app> <version>]` | install a bundle (7.2) |
| `app rollback` | back to the bundle that ran before the last install (`app` names it as `previous`); the one it replaces is gone, so there is no rolling forward and no second rollback |
| `py <statement>` | run one Python statement beside the running application; also over the mesh on a dev build |
| `repl` | stop the application; the Python REPL on this console (USB only) |
| `dm`, `dm <set>`, `dm <set> <prop> [<value>]` | the data model: the *feature sets*, their values, and a write exactly as the gateway makes one (it reaches `on_written`) |
| `features` | the core's sets and their mask bits (the core enables them itself), and the *feature sets* registered (which take none) |
| `mem` | the GC heap's free bytes and largest block, the VM stack |
| `fault`, `fs`, `fs format` | the last processor fault; the file system; erase it |
| `help` | every command, the application's included |

**Over the mesh on a secure build.** A dev build answers every command over the mesh's `cmd` as it
does on USB. A secure build answers only status reads there: `dm`, one property's
`dm <set> <prop>`, `app` and `log`. Every other line, a write, `py`, `app restart` and every
command an application registers included, gets `refused: USB only in a secure build`. USB is
never filtered. The table is `shared/mesh_commands.py`; a command added later stays closed over
the mesh until it is classed there. So keep what the gateway, an operator or an agent needs to
know in data-model properties: they reach the gateway on every build.

**Python beside the application.** `py <statement>` runs one statement in the running VM, between
the application's own steps, and replies with what it printed; the application keeps running.
On a dev build it answers the same way over the mesh, so the gateway's terminal page reaches a
node in the field; a secure build refuses it there. Names it binds stay for the next `py` until a soft restart. An application from a bundle
runs as the module `app_main`, so its globals are one import away:

```
node> py import app_main as a; a.sensor, a.dm.get(a.envsns, a.envsns.AIR_TEMP)
(<SHT4x object at 2001fff0>, 23.400474)
node> py for i in range(3): print(i)
0
1
2
```

The application waits while the statement runs, so keep it short: one that never yields is
interrupted by the heartbeat after 30 s (2.4), and one that sleeps holds the application as long
as it sleeps. Nothing stops a statement from doing what the application could: that is the
point. `TheoryOfOps.md` 5.9 has the detail.

**The core's commands from Python.** `nodescale.cli.run(line)` (API 8) runs one of the core's own
commands as the gateway's `cmd` does and returns what it printed, so an application can read
something no `nodescale` call gives yet:

```python
from nodescale import cli
neighbours = cli.run("nb").splitlines()   # the neighbour table, as the console prints it
```

A secure build runs only the lines the gateway may run over the mesh (`shared/mesh_commands.py`):
read-only status such as `nb`, `version`, `sys` or `dm <set> <prop>`, its words matched exactly,
case included. Any other line of a core command raises `OSError` (`EPERM`): OpenThread's CLI
(`ot <line>`), `repl`, bare `dfu`, a data-model write, and the commands that restart the
application or reboot the node. A line it would run cut short (one holding a NUL, or of 528 bytes
or more) raises `ValueError`, as in either build do an unknown command, a Python command,
`py <statement>` and a line of more than 16 words. So an application meant for secure nodes uses
only mesh-read lines, and `Node(secure=True)` in the SDK's tests holds it to them.

A dev build runs every C command. On Thread, `cli.run("ot <line>")` reaches the OpenThread CLI.
`repl` and `dfu` refuse, and their refusal is the text returned; a command that restarts the
application or reboots the node does just that.

It is an escape hatch: a command's wording may change with the core, so parse loosely and ask for
a proper call. The VM waits for the answer (15 s at most) with the application's callbacks held,
so do not call it in a tight loop. It refuses a Python command and `py` (call the Python
directly) and is refused inside `dm.batch()`.

**The REPL.** `repl` hands the USB console to the VM; over the mesh it is refused. If `main.py` is
running, entering the REPL stops it, as Ctrl-C would. Then:

- **Ctrl-D** soft-restarts: the application runs again from `boot.py` and `main.py`.
- **Ctrl-X** returns to the CLI, leaving the REPL waiting for the next `repl`. The application
  stays stopped until Ctrl-D or `app restart`.
- **Ctrl-C** interrupts what the REPL is running.
- While the REPL owns the console the core's log is dropped (the CLI counts the drops), and the
  mesh's `cmd` still works.

**The raw REPL and `mpremote`.** Ctrl-A at an empty CLI prompt enters MicroPython's raw REPL,
which is what `mpremote` sends, so the vendored copy works unmodified (it needs `pyserial` and
`platformdirs`):

```bash
export PYTHONPATH=firmware/micropython/tools/mpremote
python3 -m mpremote connect /dev/serial/by-id/usb-Firia_WP2_*-if00 fs ls :/apps
python3 -m mpremote connect /dev/serial/by-id/usb-Firia_WP2_*-if00 exec "import gc; print(gc.mem_free())"
```

`main.py` does not run while raw mode is on, so after `mpremote` run `app restart`.

### 8.2 Logging

`print()` goes to the USB console. `nodescale.sys.log(level, fmt, *args)` writes `py: ` and
`fmt % args` to the core's log (`fmt` as it is when there are no arguments), which is the same
console, with the level's prefix (`[I]`, `[W]`, `[E]`, `[C]`), so the application's lines sit
among the core's ([nodescale.sys](html/api/autoapi/nodescale/sys/index.html)). The core is built to print
INFO and above: `nodescale.sys.log(nodescale.sys.DEBUG, ...)` prints nothing. On a core whose
`API_VERSION` is below 5 every call raises `ValueError`, so an application that logs declares
`api` 5 (1.5); one that passes arguments declares 11.

At WARNING and above the line is also a record in the node's tokenized log: a ring in RAM,
which survives a reset, that the gateway reads over the mesh (`GatewayProtocol.md` 4.6). A record
carries the hash of `fmt` and the arguments, not the text: the gateway learns `fmt` from the
bundle's own string constants when the bundle is uploaded, and puts the two back together. So
**pass a literal format and the values as arguments**:

```python
nodescale.sys.log(nodescale.sys.WARNING, "sensor %s: no answer (%d tries)", name, tries)   # one token
nodescale.sys.log(nodescale.sys.WARNING, f"sensor {name}: no answer ({tries} tries)")      # a new token each call
```

The second is a different string at every call, so no bundle holds it and the gateway shows the
record as an unknown token. A string argument keeps its first 32 bytes; a record holds 96 bytes of
arguments, and the rest are dropped. A bundle installed by hand in `/apps/dev` never reaches the
gateway, so its records stay unknown tokens: read its lines on the console. What the gateway must
act on still goes in a *feature set*: the log is for people.

### 8.3 Running without the hardware: a simulated driver

A driver for a part the board may not have gets a simulated twin in `firmware/python/lib/` with
the same interface: `sht4x_sim.py` is `sht4x.py`'s, returning slowly drifting readings and
reacting to the heater. Installed in the real driver's place, the application runs unchanged:

```bash
python3 install_app.py envsensor --apps ../../../packs/demo/apps --port PORT --substitute sht4x.py=sht4x_sim.py
python3 firmware/python/tools/bundle.py build envsensor --apps packs/demo/apps --substitute sht4x.py=sht4x_sim.py
```

That is how `envsensor` runs on a development kit with no sensor (`dk_fg25_app`, whose console
is the kit's own serial port).

### 8.4 Host tests

Plain-Python modules run on the host under pytest:

```bash
python3 -m pytest firmware/python/tests
```

A test puts the application's directory (or `lib/`) on `sys.path` and imports the module
(`tests/test_envalarms.py`, `tests/test_tagsel.py`). Code that imports `nodescale`, `machine` or
`board` runs on the host on the SDK's fakes of them, under `nodescale app test`
(`firmware/python/sdk/README.md`). Use
only what MicroPython also has: no f-string features beyond its own, no `dataclasses`, no
`typing` at run time.

## 9. Memory

An application has the 96 KB GC heap to itself, and MicroPython's collector does not compact
it, so how an application uses the heap matters as much as how much of it. The rules here are
measured on large applications. Without them, such an application can hold most of the heap
at `ready()`, churn garbage for the collector every second, and be restarted by the core's heap
guard every minute or so; with them, it holds less and its steady state leaves nothing to
collect. The core's side is
[TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.8 and 5.11.

### 9.1 The budget and the guard

The application's code does not take the heap: the VM imports it in place from the
application's image in flash, so bytecode and its strings stay there. The heap holds what
importing builds (about 100 B for each function, a dictionary entry for each module global,
class objects, the pools of interned names), what set-up makes, and what running churns.

| Where a large application's heap goes on the reference node, before the cuts in 9.3 | |
|---|---|
| The core's own, before `main.py`'s first line | about 8 KB |
| Importing its modules | most of the rest |
| Its set-up | a few KB to tens of KB |
| Running | a few KB more than at `ready()` |

Two limits end an application that runs out (2.5), and both fail a trial in its window (2.3):

- **`MemoryError`**, when an allocation finds no free block big enough.
- **The heap guard**, when for 60 s every collection leaves under 8 KB free or no free block of
  1 KB (`firmware/node/heap_guard.h`): a soft restart, the backstop for a leak or a fragmented
  heap.

**Free bytes are not enough; the largest block matters.** A large application with 18 KB free
can have its heap cut into pieces smaller than 2 KB often enough that a 2 KB floor would restart
it every minute or so. The floor is 1 KB, four times the largest request
a careful application makes (about 250 B). So keep the largest allocation a running application
makes under a quarter of the floor, 256 B, and the guard sees a heap in pieces only when it really is one. A
call's frame counts: MicroPython puts a frame of more than 11 words (its locals, its stack, a
`for` loop's iterator) on the heap for the length of the call, and a function with many locals
is often the largest request.

### 9.2 Measure the heap at `ready()`, and hold it in CI

The heap at `ready()` is the number to watch: what start-up keeps, which the running state
then adds to. Measure it (`mem` at the console, or `gc.mem_free()` in a `py` statement just
after `ready()`), set a ceiling, and make a host test fail past it, so growth is caught in a
pull request and not by the guard in the field.

A large application holds it in CI on the **heap twin**: MicroPython built for the host with the
node's heap layout, collector and float representation (`tools/unix_port.sh --twin`). The test
runs `main.py` from the bundle's image on stand-ins for the core, and reads within about 1% of the
node at `ready()`. It sets a ceiling a little above what the application holds (65 KB against
about 64.6 KB, say), holds every collection over a 600-second run to the guard's thresholds, and
reports the worst free heap of that run (about 27 KB): the margin the application has.

A small application measures the same thing on the bench with `mem`. A large one holds it in
CI on the twin.

**Load what only the console uses when the command first runs**, never at start. Import a
console command's module inside the command, and have the heap test fail if a module loaded at
start imports one at its top.

### 9.3 Cutting what start-up holds

What a module's constants hold is built when its `.mpy` loads, whether or not the code that uses
them ever runs. Each cut below names what it saved in one large application on the twin:

- **Words stay out of what ships.** A table of rules that carries each row's conditions, reason
  and notes as strings keeps them all in the heap. Keep the words in a source module the node
  never imports, and generate the module the node runs from it as one flat tuple of numbers a
  table (7.1 KB to 1.6 KB).
- **A tunable no other module reads is a private `const()`**: `_RETRY_LIMIT = const(3)`.
  MicroPython 1.29 folds it, floats too, so it holds neither a global nor a float object (76 of
  them, 1.1 KB).
- **A *feature set*'s module carries only what the application reads.** `bundle.py` makes private
  every constant of a generated module the application's sources cannot reach (6.4 KB to 3.5 KB).
  It finds a name by its spelling in the sources, as a string a table looks up, by its upper
  case, or under a prefix a string spells ending in `_`; a lookup built any other way finds
  nothing on the node
  ([TheoryOfOps.md](../../docs/TheoryOfOps.md) 5.4). Test the lookups through the
  bundle (`bundle.used_names()` and `bundle.strip_unused()` over the bundle the application
  ships).
- **Pack small records into ints, and names into one string.** A property table that packs a
  key, a type and an access in one int, where a tuple a property held about 32 B, went from
  6.4 KB to 2.6 KB. Alarm names kept as one string, sliced when an alarm is logged, went from
  1,056 B to 304 B.
- **A new name can cost a pool.** Every name the modules use is interned at load, in pools that
  grow by a chunk at a time. An application just under a boundary pays about 930 B for one more
  name. Reuse a name already in use where it reads as well.
- **A dictionary grows in steps, and a few names past one cost the whole step.** A module's
  globals, a class's methods and an instance's attributes are each a hash table of 8 B slots that
  grows only when full, by a quarter to a third (`py/map.c`: 37, 47, 59, 73, 97 slots). A module
  of a little over 73 globals takes 97 slots; making its flag bits private `const()`s and
  publishing the group as one constant can bring it under 59. Count a table's names before adding one, and look for a table a name or two past a
  step before cutting elsewhere.
- **A name found by its spelling at run time stays public.** Code that finds constants with
  `dir()` or by a prefix finds none once they are private, and nothing fails: a group of alarm
  bits found by an `ALM_` prefix reads as empty. Publish such a group as one value, and test
  that it is not empty.

### 9.4 A steady state that leaves nothing to collect

A loop that runs all the time (a control tick ten times a second, a sensor reading each second)
can make no garbage at all once it has warmed up, and should. Garbage drives collections, each
one pauses every task in the VM, and a heap that churns is a heap in pieces (9.1). Each
technique below is measured on a large application on the twin.

**Keep and refill; never build in the loop.** A request the loop sends again and again is made
once and kept, with its values filled in place. A board link can keep each request it has sent
with its reply, and decode each new reply into the old one's lists and bytearrays:

```python
def run(self, ops):
    for k in self._kept:
        if k[0] is ops:                                  # the same tuple as before
            port.call_into(k[2], "sock_xfer", k[1], _TIMEOUT_MS)   # its reply, in place
            return k[2][0]
    # ... else build the request once, keep it with its reply, and send it
```

A value that changes, such as a drive's duty, is a byte in a `bytearray` that belongs to the
kept request, written before each send.

**A fixed set, warmed at start.** Keep the board's requests a fixed set, and send each once
before the loops run, writing what is already set. A request first met mid-run would be built
then, on the heap, and would push out a kept one that a loop needs next. Have the host test fail
if any request is built after the warm-up.

**Read the core through the forms that fill the caller's objects**: `nodescale.port.call_into()`
(API 16), `nodescale.net.gateway_status(out)` and `contact(out)`, `nodescale.sys.utc_s()`. `port.call()`
decodes a map reply into a new dict every time: a board's measurements read as a map cost 160 B
a second, where the same values answered as one array, which `call_into()` fills in place, cost
nothing.

**Give functions an `out`.** A function the loop calls that returns a tuple builds it. Have it
take an `out` list from its caller and fill it.

**Numbers that stay small.** Floats are in the object word and their arithmetic allocates
nothing, but they keep 21 bits of mantissa: reduce a value that grows without bound (a day
count, a running total) before a float holds it, with integers first. An integer past 2**30
is a long int on the heap: count time spans in `time.ticks_ms()` with `ticks_diff()`, read the
calendar with `utc_s()` (rule 11), and keep a counter that grows without bound modulo 2**30,
working on wrapped differences. A pulse counter, for one, can pass 2**30 within days;
received modulo 2**30, it stays a small int.

**Pack into a kept buffer.** `struct.pack_into(fmt, buf, 0, ...)` into a `bytearray` the object
keeps, not `struct.pack()`, which builds a new `bytes`. An hourly record saved that way costs
nothing, and `nodescale.nv.put()` takes the buffer.

**The builders that hide in a line:**

- a tuple of names in an expression (`state in (RUNNING, STARTING)` where the names are not
  `const()`) is built at every evaluation: build it once, at module level;
- `enumerate()`, a generator, a list comprehension, `"%d" % n`, an f-string, slicing a `bytes`;
- a dict that grows: make it at its full size;
- **a closure**: a comprehension, `lambda` or nested `def` that reads a local of the function
  around it makes that local a cell, built each time the function is entered, whether or not the
  line that needs it runs. A function the loop calls holds no closure; build what needs one in a
  helper of its own;
- **`asyncio.wait_for()`** builds a task and its timeout at each call, and waiting on a
  `ThreadSafeFlag` registers it with the poller: a BLE loop that waits this way makes about
  0.8 KB a second from the wait alone. A loop that wakes every few seconds can afford it (`envsensor`, Step 6). One that runs
  several times a second has the callback set a plain flag, and checks it after an
  `await asyncio.sleep_ms()`, which allocates nothing.

### 9.5 Log only what is abnormal

On the node a `nodescale.sys.log()` call builds its arguments' tuple and the formatted line on the
heap, so a line logged every tick is garbage every tick. Log an operation that ends in a fault;
one that ends as planned logs nothing, and its end is kept for a console command instead. A
condition that persists (a board that does not answer) is logged once an episode, when it
starts, not at every try. What is routine goes in a *feature set* or behind a console command
that reads the kept state.

### 9.6 Prove it under the heap lock

`micropython.heap_lock()` makes any allocation raise `MemoryError` at its line. Run one step of a
loop under it, after the warm-up, and the step is proved to allocate nothing:

```python
import micropython

def locked(step, *args):
    micropython.heap_lock()
    try:
        step(*args)
    finally:
        micropython.heap_unlock()
```

On the node that is a quick check from `py`. In CI an application does it on the heap twin:
after the warm-up every call of each loop's step runs locked, and any allocation fails the test
with its traceback. What makes such a proof worth having:

- **The stand-ins box what the node boxes.** The test's `nodescale` returns a long int for a `dm`
  value past 2**30 and for a reply's integers, and its `sys.log` builds the tuple and the line,
  as the C does.
- **It runs the field's configuration, not a development one.** An idle node on a desk never runs
  the paths a deployed one does. Commission the twin's node as the field does (a site whose
  coordinates in 1e-7 degrees pass 2**30 makes a long int from `dm.get()`), and drive it through
  what it does there.
- **It reaches what minutes do not.** The twin starts the uptime just short of 2**31 ms, so every
  run crosses a ticks wrap. Jump the clock to the hours a daily path runs (the end of one day, the
  start of the next), and run a second day of the hourly and daily paths locked.
- **It asserts that the path ran.** A lock over code that never ran proves nothing, so the test
  asserts each path it locks did run. (Mutating the code is how such gaps show up.)
- **The core's C is outside it.** The twin's `nodescale` is Python, so the test proves nothing
  of the core's decoding or configuration; only a node runs those under the lock.

Under the lock a call's frame that would go on the heap (9.1) goes on the C stack instead
(`firmware/micropython/py/objfun.c`), so the lock does not see frames. A frame makes no garbage,
freed as the call returns, but it needs a free block: the twin's largest-request bound is what
watches it.

### 9.7 What may still allocate

Not every path need be zero. These may allocate when they happen, each with a log line or a
console reply: a gateway write (the properties refresh), a board that is silent or failing (the
`OSError` raised), an operation that ends in a fault, an alarm raised or returned to normal, a
change of mode, and anything at the console. They are events: rare, bounded, and collected long
before the guard's 60 s. The collector is not the enemy; a steady stream is. The rule is that
the paths that run every tick, every second and every minute leave nothing, and that what
happens only when something changes allocates a bounded amount, in requests under 256 B.

## 10. Rules and pitfalls

1. **Yield often.** Wait (`await asyncio.sleep()`, a stream read, `time.sleep()`) at least every
   few hundred milliseconds. The VM handles gateway writes, CLI commands (which time out after
   10 s), BLE windows and pin interrupts only while it waits, and 30 s without a wait stops the
   application (2.4).
2. **Wake a task from a callback with `asyncio.ThreadSafeFlag`,** never an `Event` (3.4). A loop
   that runs several times a second checks a plain flag after `asyncio.sleep_ms()` instead:
   `wait_for()` allocates at every call (9.4).
3. **Callbacks run in the VM**, between the application's own code, never in an interrupt. Keep
   them short: record what happened, set a flag, return. Do I/O and computation in a task.
4. **`on_written` is idempotent** (3.4). It also runs for values already applied.
5. **Write only `RO` properties,** in `dm.batch()` for values that belong together; never wait
   inside a batch (3.3).
6. **Memory** (9). The GC heap is 96 KB and the VM stack 16 KB. Measure the heap at `ready()`
   and hold it in a test (9.2). A loop that runs all the time allocates nothing once warmed up:
   keep its requests and buffers and fill them in place, read the core through the forms that
   fill the caller's objects, keep closures and `asyncio.wait_for()` out of it, and prove it
   under `micropython.heap_lock()` (9.4, 9.6). Log only what is abnormal (9.5). Keep any one
   allocation under 256 B (9.1). Prefer bytecode bundles: compiling source on the node peaks the
   heap.
7. **Floats are in the object word** (21 bits of mantissa, about 6 digits), and their arithmetic
   allocates nothing. Integers are arbitrary precision, but those over 30 bits allocate: `utc()`
   always, and `nodescale.sys.uptime_ms()` after 12.4 days.
8. **Pins.** Only the mikroBUS socket's twelve pins are the application's, named by the frozen
   `board` module. Every other pin is the core's and `machine` refuses it.
9. **Not available:** `_thread`, `network` and `socket` (the core owns the network),
   `machine.Timer`, `WDT`, `RTC`, `reset`, `sleep`, `lightsleep`, `deepsleep`, `mem32`, `freq`,
   `SoftSPI`, `Signal`, `framebuf`, `uctypes`, `cmath`, `hashlib` (1.7). Periodic work is an
   `asyncio` task; the supervisor is the watchdog.
10. **`main.py` never returns** (2.2), and calls `nodescale.sys.ready()` once it is truly up (2.3).
    An application that ends has failed: it is restarted after the backoff, and on trial it is
    rolled back (2.5).
11. **Time.** `time.time()` and `nodescale.sys.utc()` are the gateway's clock once the node has heard
    an advertisement; before that `utc()` is `None` and `time.time()` counts from boot. A loop
    that runs all the time reads `nodescale.sys.utc_s()` (seconds since 2026-01-01, a small int) and
    times its intervals with `time.ticks_ms()`, `ticks_diff()` and `ticks_add()`: ticks wrap every
    2**30 ms, so never compare them with `<` or subtract them, and a span that can exceed 2**29
    ms (6.2 days) is counted from the ticks' differences instead.
12. **An I2C error can mean the device lost its state.** After a timeout or a bus error
    (`ETIMEDOUT`, `EIO`) `machine.I2C` has already cleared the bus, so the next transfer can
    succeed, but the clear ends whatever every device on the bus was doing. A driver keeps
    `i2c.stats()["clears"]` from its own init and sets its device up again when the count moves;
    `ENODEV` (no acknowledge) clears nothing. `i2c.recover()` clears on demand (`API_VERSION` 9).
    A transfer that finds a line held low fails with `EIO`, but a line can drop mid-transfer, and
    the controller reads SDA held low as an ACK and zeros: check what the chip offers (a CRC, an ID,
    a plausible range), as `sht4x.py` checks its CRCs.
13. **No `machine` output has a safe default.** Whatever an application drives through
    `machine` stops at a soft restart (pins go back to disabled), native code included. An output
    that must hold a safe state through a crash, a restart or a reboot is a `nodescale.safe.Output`
    (1.9).
14. **`nodescale.nv.put()` can raise `EIO`**, on another pack's trial above all: catch it, keep the
    value and write it again later (4.3).
15. **No large data in a bundle.** A `.bin` over 8 KB is refused, and every data file is kept
    twice in LittleFS; a board's firmware image is fetched from the gateway (6.2).

## 11. Checklist for a new application

1. Decide placement: the pack, and whether any driver belongs in `lib/` (1.2). An application
   kept outside this tree goes with its own pack.
2. Its *feature sets*: a new *feature set* in the pack's fragment with a key from the pack's
   range and the lock, plus a role for the gateway; or properties added to an existing
   *feature set* (3.6, 3.7). `pack` in its `app.json`, and `core` if it needs a core set enabled.
   No core release (3.6).
3. Regenerate the lock inventory and `firmware/python/gen/nodescale_features`
   (3.7), and run the gateway's unit tests.
4. Create `packs/<pack>/apps/<app>/` with `app.json` (5) and `main.py` in the shape of 2.2,
   the logic in plain modules.
5. Host tests for those modules in `firmware/python/tests/`; `python3 -m pytest firmware/python/tests`.
6. A simulated driver in `lib/` if the part may be absent (8.3).
7. On a board: `install_app.py <app> --port PORT`, then `dm <set>`, the application's own
   CLI command, and `dm <set> <prop> <value>` to act as the gateway. Check `mem` just after
   `ready()` and after it has run a while; for a loop that runs all the time, run a step under
   `micropython.heap_lock()` (9.2, 9.6).
8. Build the bundle, remove `/apps/dev`, `app install` it, and see it pass its trial; then a
   bundle that raises before `ready()`, to see the rollback.
9. The gateway and web side (3.8), and a mock node if the product demos without hardware.
10. Document the application as [EnvSensor.md](EnvSensor.md) does: what it reads and reports, its
    alarms, its configuration, what is open.

## 12. Not yet

Specified or wanted, and not built:

| What | Where it stands |
|---|---|
| A data file pushed into `/data/<app>/` by the gateway, without a release | not built |
| A type check against the stubs | not built |
| A development install over USB from the `nodescale` tool, and `./build.sh python <app> [--flash]` | not built: `nodescale app` builds, checks, tests and deploys a bundle (`firmware/python/sdk/README.md`); `install_app.py` makes a development install (7.1) |
| A new property in a pack's compiled set without a gateway image | not built: the gateway decodes a compiled set from its fragment (3.1). A set the application declares needs none: the gateway learns it from the bundle (3.6) |
| Differential application updates | deferred: whole bundles |

## 13. For AI agents

**Read [AppRules.md](AppRules.md) first**: the rules an application must follow, short, each
with the section of this guide that explains it.

**Sources of truth.** The C source wins over any document, this one included:

| Question | Read |
|---|---|
| What a `nodescale` call does | `firmware/node/mp/modnodescale.c`, `modnodescale_dm.c`, `modnodescale_ble.c`, `modnodescale_nv.c`, `modnodescale_net.c`; the stubs in `firmware/python/stubs/` and [the API reference](html/api/index.html) |
| What `machine` and the modules allow | `firmware/node/mp/mpconfigport.h`, `machine_*.c`; the board's `machine_board.h` and `board.py` (`ports/wp2/wp2_fg25_app/` on a WP2) |
| Boot, install, rollback, failures | `firmware/node/mp/modules/_boot.py`, `_install.py`; `firmware/node/bundle_mgr.c`, `supervisor.c`, `mp/vm.c` |
| The data model | `shared/features_<pack>.py`, `shared/feature_allocation.lock.yaml`; `firmware/core/data_model.c` |
| The bundle format | `firmware/core/ota/bundle.h`, `firmware/python/tools/bundle.py` |
| A worked application | `packs/demo/apps/envsensor/`, [EnvSensor.md](EnvSensor.md); one that declares its own set and drives an output, `packs/actuator/apps/actuator/`, [Actuator.md](Actuator.md) |

**Never edit:** `firmware/python/gen/nodescale_features/` (regenerate it, 3.2), `features.h` and
`features.c` anywhere, the symlinked copies of `shared/` files, the vendored
`firmware/micropython/`, or the core (`firmware/core/`, `runtime/`, `net/`, `wp2_*`) as part of
an application change. A change that seems to need the core is a core change: say so and stop.

**Verify a change** with what runs without hardware:

```bash
python3 -m pytest firmware/python/tests                                     # host tests
python3 firmware/python/tools/bundle.py build <app> --out /tmp && \
  python3 firmware/python/tools/bundle.py show /tmp/<app>-<version>.fpk     # it builds and fits
python3 shared/features_desc.py --generate-mpy --output-dir firmware/python/gen/nodescale_features
git diff --exit-code firmware/python/gen                                    # modules current
(cd gateway/gateway-server && uv run pytest tests/unit/mesh tests/unit/architecture)   # after a data-model change
python3 firmware/python/tools/render_docs.py                                # after editing these docs
```

**On hardware**, only with a board attached and the user's go-ahead: install with
`install_app.py` (7.1), then check `app` (running, not crashed), the application's own CLI
command, `dm <set>` for its values, `dm <set> <prop> <value>` for its reaction to a gateway write,
and `mem` for the heap. For a bundle, remove `/apps/dev` first, install it with `app install`, and
confirm `app` shows it active after the trial.

**These docs** are Markdown, rendered into one page,
`firmware/python/docs/html/index.html`, by `python3 firmware/python/tools/render_docs.py`.
Edit the Markdown, rerun the script, commit both; `firmware/python/tests/test_docs_html.py` fails
if the HTML is stale. The API reference under `html/api/` is generated separately, from the
stubs.
