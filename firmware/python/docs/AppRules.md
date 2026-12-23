<!-- SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Rules for a NodeScale application

Read this before you write or change a MicroPython application for a NodeScale node
(`packs/<pack>/apps/<app>/`). Each rule is one the platform enforces or one an application
must keep to for the node to stay up. The numbers in brackets are sections of
[AppGuide.md](AppGuide.md), which explains each rule and gives the measurements behind it.
Where this file and the guide disagree, the guide wins; where the guide and the C source
disagree, the source wins (AppGuide 13).

## Scope

- Change only the application, its pack's fragment in `shared/` and its drivers in
  `firmware/python/lib/`. Never the core (`firmware/core/`, `runtime/`, `net/`, `wp2_*`), the
  vendored `firmware/micropython/`, `firmware/python/gen/` or any `features.{h,c}`. A change that
  needs the core is a core change: say so and stop. [1.2, 1.8, 13]
- Logic that decides things goes in plain modules that import nothing from `nodescale`, `machine` or
  `board`, tested on the host. `main.py` only wires them up. [1.3, 8.4]
- Declare the lowest `api` that has every call you use. [1.5]

## Start-up and the trial

- `main.py`: register the *feature sets* first, build drivers, register callbacks and console
  commands, then `nodescale.sys.ready()`, then `asyncio.run(main())`. It never returns. [2.2]
- Call `ready()` only once the application is truly up. After an install the trial then needs
  the bundle's `trial` seconds (60 by default) more with no crash, exit, hang, reset or heap-low
  restart; any of them rolls it back. [2.3]
- Hardware that may be slow or absent at start is retried by a task, never raised out of
  `main.py`. [2.3]
- Keep `trial` at 60 s or more: the heap guard needs 60 s to act, so a shorter window cannot see
  a low heap. [2.3]
- Guard every long-lived background task with `try`/`except` that logs what it caught: one that
  dies leaves the application looking healthy. [2.5]
- A bare `except:` or `except BaseException` swallows the supervisor's `KeyboardInterrupt`; use
  `except Exception`. [2.5]

## Memory: the 96 KB heap

- Measure the heap at `ready()` and hold it in a host test; keep the worst free heap over a run
  far above the guard's 8 KB, with free blocks of 1 KB. [9.1, 9.2]
- No single allocation over 256 B in a running application, a call's frame included (a function
  with many locals). [9.1]
- A loop that runs every tick, second or minute allocates nothing once warmed up: [9.4]
  - keep each request, buffer, list and dict, and fill it in place; warm the whole fixed set at
    start;
  - read the core with `nodescale.port.call_into()`, `net.gateway_status(out)`, `net.contact(out)`,
    `sys.utc_s()`; never `port.call()` for a map reply in a loop;
  - give helper functions an `out` list instead of returning a tuple;
  - keep integers under 2**30: spans in `time.ticks_ms()` and `ticks_diff()`, counters modulo
    2**30; reduce a growing value before a float holds it (21 bits of mantissa);
  - `struct.pack_into()` into a kept `bytearray`, not `struct.pack()`;
  - no closures, comprehensions, `lambda`, generators, `enumerate()`, string formatting,
    slicing or tuples of non-`const()` names in the loop's functions;
  - no `asyncio.wait_for()` in a fast loop: a callback sets a plain flag, the loop checks it after
    `await asyncio.sleep_ms()`.
- Prove it: run each loop's step under `micropython.heap_lock()` after the warm-up, on the
  configuration the field runs, across a ticks wrap, and through the hourly and daily paths;
  assert that each path actually ran. [9.6]
- Log only abnormal events, once an episode: a log line allocates. [9.5]
- Cut what start-up holds: no prose in shipped modules, private `const()` for tunables, console
  modules imported inside their command, names reused rather than added. [9.2, 9.3]
- Look up a *feature set*'s constants only by a name spelled in the source, by its upper case,
  or by a prefix ending in `_`: `bundle.py` makes every other constant private. [9.3]

## Data model

- Write only `READ` properties, related values in one short `with dm.batch():`, never waiting
  inside it. Never write `RW_NV`; reset an `RW` command only once acted on, in a batch. [3.3]
- `on_written` is short and idempotent: it sets a `ThreadSafeFlag` and returns. A
  `dm.validate()` callback only decides: no waiting, no `dm.set()`, no batch. [3.4]
- Keys are permanent; removing a property is a tombstone; regenerate, never hand-edit. [3.7]

## Persistence

- `nodescale.nv.put()` and `delete()` can raise `EIO` (a full store; a write past the node's write
  budget, which every pack's application shares; on another pack's trial, a write that would grow
  the records into its reserve). Catch it, keep the value, write it again later. [4.3]
- Whichever pack's application runs, its `nodescale.nv` writes come to at most 900 B of flash an
  hour on average (a record's bytes plus 8), with 8 KB for the start-up. A value that changes
  every pass goes to `nodescale.nv` at most about once every few minutes. [4.3]
- Keep a record's format readable by the version before: a rollback does not undo a same-pack
  trial's writes. [4.3]

## Bundles

- No `.bin` over 8 KB, and no large data file: every bundle file is kept twice in LittleFS (the
  application's and its rollback copy's). A board's firmware image is fetched from the gateway.
  [6.1]
- LittleFS has 43 blocks of 8 KB; a file over 1,022 bytes takes whole blocks, and small files
  and directories cost blocks too. Carry few data files. [6.1]
- `bundle.py build` must pass: it fails a bundle that cannot fit the slot beside its rollback
  copy. [6, 6.1]

## Other rules

- Yield at least every few hundred milliseconds; 30 s without a wait stops the application.
  [2.4, 10]
- Only the mikroBUS socket's pins are the application's; an output that must stay safe through
  a crash is a `nodescale.safe.Output`. [1.9, 10]
- After an I2C timeout or bus error, set the device up again. [10]

## Verify

```bash
python3 -m pytest firmware/python/tests                                     # host tests
python3 firmware/python/tools/bundle.py build <app> --out /tmp              # it builds and fits
python3 firmware/python/tools/render_docs.py --check                        # after editing the guide
```

On hardware only with a board attached and the user's go-ahead (AppGuide 13).
